#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "bridge/thunk/host_thunk.h"
#ifdef __linux__
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* File-table users and open-file references are protected by fd_lock. */
c64_fd_table *c64_fd_table_copy(c64_fd_table *source) {
	c64_fd_table *copy = malloc(sizeof(*copy));
	if (copy) {
		*copy = *source;
		copy->users = 1;
		for (unsigned i = 0; i < C64_FD_LIMIT; ++i) {
			copy->slots[i].reserved = false;
			if (copy->slots[i].file)
				__atomic_add_fetch(&copy->slots[i].file->refs, 1, __ATOMIC_RELAXED);
		}
	}
	return copy;
}

void c64_fd_table_release(c64_process *p, c64_fd_table *table) {
	if (--table->users)
		return;
	for (unsigned i = 0; i < C64_FD_LIMIT; ++i) {
		if (table->slots[i].file)
			c64_file_release(p, table->slots[i].file);
		table->slots[i] = (c64_fd_slot){0};
	}
	if (table != p->fd_table)
		free(table);
}

static int c64_desktop_errno(int err) {
	return err > 0 && err < 256 ? err : C64_EIO;
}

int64_t c64_host_result(long result) {
	return result == -1 ? -c64_desktop_errno(errno) : result;
}

bool c64_desktop_read(c64_process *p, uint64_t address, void *out, size_t size) {
	c64_status st = c64_vm_read(p->vm, address, out, size, nullptr);
	if (st == C64_ERR_NOT_FOUND && p->desktop &&
		__atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE) &&
		c64_sparse_materialize_range(p, address, size, C64_ACCESS_READ))
		st = c64_vm_read(p->vm, address, out, size, nullptr);
	return st == C64_OK;
}

int c64_desktop_fd(c64_desktop_call *call, uint64_t guest) {
	pthread_mutex_lock(&call->p->fd_lock);
	c64_file *file = c64_fd_get(call->p, guest);
	int host = -1;
	if (file && file->host >= 0 && call->count < C64_FD_LIMIT) {
		if (!call->files) {
			call->files = call->inline_files;
			call->cap = sizeof(call->inline_files) / sizeof(*call->inline_files);
		}
		if (call->count == call->cap) {
			size_t next_cap = call->cap * 2u;
			if (next_cap > C64_FD_LIMIT)
				next_cap = C64_FD_LIMIT;
			c64_file **grown = call->files == call->inline_files
								? malloc(next_cap * sizeof(*grown))
								: realloc(call->files, next_cap * sizeof(*grown));
			if (!grown) {
				pthread_mutex_unlock(&call->p->fd_lock);
				return -1;
			}
			if (call->files == call->inline_files)
				memcpy(grown, call->inline_files, call->count * sizeof(*grown));
			call->files = grown;
			call->cap = next_cap;
		}
		host = file->host;
		__atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
		if (!call->count && c64_current_thread && c64_current_thread->process == call->p)
			__atomic_store_n(&c64_current_thread->active_call, call, __ATOMIC_RELEASE);
		call->files[call->count++] = file;
	}
	pthread_mutex_unlock(&call->p->fd_lock);
	return host;
}

static pid_t proc_fd_pid;
static struct stat proc_fd_stat;
static bool proc_fd_stat_ok;

static void refresh_proc_fd_stat(void) {
	pid_t cur = getpid();
	if (proc_fd_pid != cur) {
		proc_fd_stat_ok = stat("/proc/self/fd", &proc_fd_stat) == 0;
		proc_fd_pid = cur;
	}
}

c64_file *c64_desktop_make_file(int fd) {
	if (fd < 0)
		return nullptr;
	c64_file *file = calloc(1, sizeof(*file));
	if (!file)
		return nullptr;
	struct stat st;
	file->kind =
		fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) ? C64_REGULAR : C64_HOST_FD;
	if (file->kind == C64_REGULAR && S_ISDIR(st.st_mode)) {
		refresh_proc_fd_stat();
		file->proc_fd_dir =
			proc_fd_stat_ok && proc_fd_stat.st_dev == st.st_dev && proc_fd_stat.st_ino == st.st_ino;
	}
	file->host = fd;
	file->flags = c64_guest_flags(fcntl(fd, F_GETFL));
	return file;
}

int c64_desktop_install_locked(c64_process *p, int fd, bool cloexec, unsigned minimum) {
	if (fd < 0)
		return -c64_desktop_errno(errno);
	c64_file *file = c64_desktop_make_file(fd);
	int result = -ENOMEM;
	if (file)
		result = c64_fd_install(p, file, minimum, cloexec);
	if (result < 0) {
		free(file);
		close(fd);
	}
	return result;
}

int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum) {
	if (fd < 0)
		return -c64_desktop_errno(errno);
	pthread_mutex_lock(&p->fd_lock);
	int slot = c64_desktop_install_locked(p, fd, cloexec, minimum);
	pthread_mutex_unlock(&p->fd_lock);
	return slot;
}

void c64_desktop_call_release(c64_desktop_call *call) {
	c64_thread *t = c64_current_thread;
	if (call->count) {
		if (t && t->process == call->p)
			__atomic_store_n(&t->active_call, nullptr, __ATOMIC_RELEASE);
		while (call->count)
			c64_file_release(call->p, call->files[--call->count]);
	}
	if (call->files && call->files != call->inline_files) {
		free(call->files);
		call->files = nullptr;
		call->cap = 0;
	}
	if (call->scratch_fd >= 0) {
		close(call->scratch_fd);
		call->scratch_fd = -1;
	}
}

int64_t c64_desktop_syscall(c64_process *p, uint64_t number, const uint64_t a[6], bool *handled) {
	c64_desktop_call call;
	call.p = p;
	call.files = call.inline_files;
	call.count = 0;
	call.cap = sizeof(call.inline_files) / sizeof(*call.inline_files);
	call.scratch_fd = -1;
	call.proc_maps_kind = C64_PROC_MAPS_NONE;
	call.proc_maps_pid = 0;
	call.proc_maps_epoch = 0;
	static c64_desktop_handler *const handlers[] = {
		c64_desktop_task, c64_desktop_signal, c64_desktop_vfs,    c64_desktop_mount_sys,
		c64_desktop_sys_misc, c64_desktop_ipc, c64_desktop_socket, c64_desktop_shm,
		c64_desktop_exec};

	int64_t result = 0;
	for (unsigned i = 0; i < sizeof(handlers) / sizeof(*handlers); ++i) {
		*handled = true;
		result = handlers[i](&call, number, a, handled);
		if (*handled)
			break;
	}
	c64_desktop_call_release(&call);
	if (!c64_vm_gate_held &&
		__atomic_load_n(&p->retired_file_count, __ATOMIC_RELAXED) >= 512u) {
		c64_gate_exclusive(p);
		c64_gate_release(p);
	}
	return result;
}

static bool linux_thunk_gate_upgrade_enter(void) {
	c64_thread *t = c64_current_thread;
	if (!t || !c64_vm_gate_held)
		return false;
	c64_gate_leave_shared(t);
	c64_gate_exclusive(t->process);
	return true;
}

static void linux_thunk_gate_upgrade_leave(void) {
	c64_thread *t = c64_current_thread;
	if (!t)
		return;
	c64_gate_release(t->process);
	c64_gate_enter_shared(t->process, t);
}

static c64_engine *linux_thunk_current_engine(void) {
	c64_thread *t = c64_current_thread;
	return t ? t->engine : nullptr;
}

static bool linux_thunk_handle_syscall(c64_engine *engine, uint16_t svc_immediate) {
	c64_thread *t = c64_current_thread;
	if (!t || !t->process)
		return false;
	c64_guest_context *ctx = c64_engine_context(engine);
	uint64_t args[6];
	memcpy(args, ctx->x, sizeof(args));
	int64_t rc = c64_syscall(t->process, svc_immediate, ctx->x[8], args);
	ctx->x[0] = (uint64_t)rc;
	return true;
}

static int linux_thunk_dup_guest_fd(int guest_fd) {
	c64_thread *thread = c64_current_thread;
	if (!thread || !thread->process || guest_fd < 0) {
		errno = EBADF;
		return -1;
	}
	c64_process *process = thread->process;
	pthread_mutex_lock(&process->fd_lock);
	c64_file *file = c64_fd_get(process, (unsigned)guest_fd);
	int host_fd = -1;
	if (file && file->host >= 0)
		host_fd = fcntl(file->host, F_DUPFD_CLOEXEC, 0);
	else
		errno = EBADF;
	pthread_mutex_unlock(&process->fd_lock);
	return host_fd;
}

static int linux_thunk_install_host_fd(int host_fd, bool cloexec) {
	c64_thread *thread = c64_current_thread;
	if (!thread || !thread->process || !thread->process->desktop) {
		close(host_fd);
		errno = EBADF;
		return -1;
	}
	if (fcntl(host_fd, F_SETFD, FD_CLOEXEC) < 0) {
		int error = errno;
		close(host_fd);
		errno = error;
		return -1;
	}
	int guest_fd = c64_desktop_install(thread->process, host_fd, cloexec, 0);
	if (guest_fd >= 0)
		return guest_fd;
	errno = -guest_fd;
	return -1;
}

static int linux_thunk_close_guest_fd(int guest_fd) {
	c64_thread *thread = c64_current_thread;
	if (!thread || !thread->process || guest_fd < 0) {
		errno = EBADF;
		return -1;
	}
	c64_process *process = thread->process;
	pthread_mutex_lock(&process->fd_lock);
	int64_t rc = c64_fd_close(process, (unsigned)guest_fd);
	pthread_mutex_unlock(&process->fd_lock);
	if (rc < 0) {
		errno = (int)-rc;
		return -1;
	}
	return 0;
}

/* Apply the same rootfs and descriptor translations as guest openat.
	The codec takes ownership of the host fd, outside the guest fd table. */
static int linux_thunk_open_guest_file(uint64_t address, bool write) {
	c64_thread *t = c64_current_thread;
	if (!t || !t->process || !t->process->desktop)
		return -1;
	c64_desktop_call call = {.p = t->process, .scratch_fd = -1};
	char path[C64_PATH_LIMIT];
	int fd = -1;
	if (!c64_desktop_path(&call, C64_AT_FDCWD, address, true, path)) {
		int flags = write ? O_RDWR | O_CREAT | O_TRUNC : O_RDONLY;
		fd = open(path, flags | O_CLOEXEC, 0666);
	}
	c64_desktop_call_release(&call);
	return fd;
}

static const c64_thunk_os_hooks linux_thunk_os_hooks = {
	.gate_upgrade_enter = linux_thunk_gate_upgrade_enter,
	.gate_upgrade_leave = linux_thunk_gate_upgrade_leave,
	.current_engine = linux_thunk_current_engine,
	.handle_syscall = linux_thunk_handle_syscall,
	.dup_guest_fd = linux_thunk_dup_guest_fd,
	.install_host_fd_flags = linux_thunk_install_host_fd,
	.close_guest_fd = linux_thunk_close_guest_fd,
	.open_guest_file = linux_thunk_open_guest_file,
	.v4l2_open = c64_linux_v4l2_open,
	.v4l2_ioctl = c64_linux_v4l2_ioctl,
};

void c64_linux_register_thunk_hooks(void) {
	c64_host_thunk_set_os_hooks(&linux_thunk_os_hooks);
}
#else
void c64_linux_register_thunk_hooks(void) {}
int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum) {
	(void)p;
	(void)fd;
	(void)cloexec;
	(void)minimum;
	return -C64_ENOSYS;
}
int64_t c64_desktop_syscall(c64_process *p, uint64_t nr, const uint64_t a[6], bool *handled) {
	(void)p;
	(void)nr;
	(void)a;
	*handled = true;
	return -C64_ENOSYS;
}
c64_report_view c64_desktop_run(c64_process *p, c64_budget budget) {
	(void)p;
	(void)budget;
	return (c64_report_view){.kind = C64_EXIT_INTERNAL};
}
#endif
