#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include "os/format/elf/elf.h"
#include "runtime/jit/jit.h"
#include "bridge/graphics/graphics.h"
#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include "runtime/executor/executor.h"
#include "core/host/linux/host.h"
#include <stdlib.h>
#ifdef __linux__
#include <sys/resource.h>
#endif
#include <unistd.h>

void c64_desktop_raise_host_nofile(uint64_t min_cur) {
#ifdef __linux__
	struct rlimit rl = {0};
	if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
		return;
	rlim_t want = (rlim_t)min_cur;
	if (rl.rlim_max != RLIM_INFINITY && want > rl.rlim_max)
		want = rl.rlim_max;
	if (rl.rlim_cur < want) {
		rl.rlim_cur = want;
		(void)setrlimit(RLIMIT_NOFILE, &rl);
	}
#else
	(void)min_cur;
#endif
}

void c64_gate_init(c64_process *p) {
	pthread_mutex_init(&p->gate_writer_lock, nullptr);
	pthread_cond_init(&p->gate_cond, nullptr);
	__atomic_store_n(&p->gate_writers, 0u, __ATOMIC_RELAXED);
	(void)c64_host_membarrier_init();
}

static void c64_gate_destroy(c64_process *p) {
	pthread_cond_destroy(&p->gate_cond);
	pthread_mutex_destroy(&p->gate_writer_lock);
}

void c64_process_capture_auxv(c64_process *p, uint64_t sp) {
	free(p->auxv_data);
	p->auxv_data = nullptr;
	p->auxv_size = 0;
	if (!p->vm || !sp || (sp & 7u))
		return;
	uint64_t argc = 0;
	if (c64_vm_read(p->vm, sp, &argc, sizeof(argc), nullptr) != C64_OK || argc > 65536u)
		return;
	uint64_t pos = sp + (argc + 2u) * 8u;
	for (unsigned n = 0; n < 65536u; ++n) {
		uint64_t envp = 0;
		if (c64_vm_read(p->vm, pos, &envp, sizeof(envp), nullptr) != C64_OK)
			return;
		pos += 8u;
		if (!envp)
			break;
		if (n == 65535u)
			return;
	}
	uint64_t start = pos;
	size_t count = 0;
	for (; count < 256u; ++count) {
		uint64_t pair[2];
		if (c64_vm_read(p->vm, pos + count * 16u, pair, sizeof(pair), nullptr) != C64_OK)
			return;
		if (pair[0] == 0u) {
			++count;
			break;
		}
	}
	if (!count)
		return;
	size_t bytes = count * 16u;
	uint8_t *copy = malloc(bytes);
	if (!copy)
		return;
	if (c64_vm_read(p->vm, start, copy, bytes, nullptr) != C64_OK) {
		free(copy);
		return;
	}
	p->auxv_data = copy;
	p->auxv_size = bytes;
}

void c64_process_init(c64_process *p, c64_engine *engine, int root, uint64_t heap,
						const c64_run_config *config) {
	uint64_t mmap_base = c64_elf_mmap_base(heap, 0);
	*p = (c64_process){.engine = engine,
						.vm = c64_engine_memory(engine),
						.root = root,
						.exe_fd = -1,
						.cmdline_fd = -1,
						.vfork_pipe_fd = -1,
						.launcher_fd = -1,
						.x86_64_runner_fd = -1,
						.i386_runner_fd = -1,
						.heap_floor = heap,
						.brk = heap,
						.mmap_floor = mmap_base,
						.mmap_cursor = mmap_base,
						.random = C64_REPLAY_SEED,
						.name = "craft64",
						.altstack = {[8] = 2},
						.services = config->services,
						.desktop = config->desktop,
						.run = *config,
						.trace = config->syscall_trace};
	pthread_mutex_init(&p->fd_lock, nullptr);
	c64_gate_init(p);
	pthread_mutex_init(&p->thread_lock, nullptr);
	pthread_mutex_init(&p->futex_wait_lock, nullptr);
	pthread_cond_init(&p->thread_cond, nullptr);
	p->locks_ready = true;
	(void)c64_engine_set_zva(engine, 64u);
	if (p->vm) {
		__atomic_store_n(&p->vm->no_fault_sig, true, __ATOMIC_RELEASE);
		const char *ldp = getenv("LD_PRELOAD");
		if (ldp && *ldp)
			p->vm->custom_malloc = true;
		p->vm->anon_alloc = p->desktop ? c64_desktop_gmalloc_alloc : c64_linux_gmalloc_alloc_unlocked;
		p->vm->anon_free = p->desktop ? c64_desktop_gmalloc_free : c64_linux_gmalloc_free_unlocked;
		p->vm->anon_ctx = p;
	}
	p->fd_table = calloc(1, sizeof(*p->fd_table));
	if (p->fd_table)
		p->fd_table->users = 1;
	c64_linux_register_thunk_hooks();
	c64_graphics_register_thunks();
	for (unsigned i = 0; i < 3; ++i) {
		if (p->desktop && (!i || (!p->services.output && config->loader_repeat <= 1))) {
			int fd = fcntl((int)i, F_GETFD) == 0 ? fcntl((int)i, F_DUPFD_CLOEXEC, 3) : -1;
			if (fd >= 0) {
				if (c64_desktop_install(p, fd, false, i) >= 0)
					p->initial_stdio[i] = p->fd_table->slots[i].file;
				else
					close(fd);
			}
			continue;
		}
		p->stdio[i] = (c64_file){.host = -1, .refs = 1, .flags = i ? 1u : 0u,
								.kind = i == 0 ? C64_INPUT : i == 1 ? C64_OUTPUT : C64_ERROR};
		if (p->fd_table)
			p->fd_table->slots[i].file = &p->stdio[i];
	}
	c64_process_capture_auxv(p, c64_engine_context(engine)->sp);
	if (p->desktop) {
		c64_desktop_raise_host_nofile((uint64_t)C64_FD_LIMIT * 4u);
#ifdef __linux__
		c64_peer_vm_publish(p);
#endif
		/* Keep one read-only zeroed page above C64_STACK_TOP so aligned 16-byte
			string scans over argv/envp never fault past the end of the stack. */
		(void)c64_vm_map(p->vm, (c64_guest_range){{C64_STACK_TOP}, {C64_PAGE_SIZE}}, C64_PERM_READ);
		const char *ht = getenv("CRAFT64_HOST_THUNKS");
		bool vdso_thunks = !(ht && (!strcmp(ht, "0") || !strcmp(ht, "off") || !strcmp(ht, "false")));
		if (!p->services.clock && vdso_thunks) {
			c64_vm_register_thunk_pc(p->vm, C64_VDSO_BASE + C64_VDSO_CLOCK_GETTIME_OFF,
									C64_LIBC_CLOCK_GETTIME, false);
			c64_vm_register_thunk_pc(p->vm, C64_VDSO_BASE + C64_VDSO_GETTIMEOFDAY_OFF,
									C64_LIBC_GETTIMEOFDAY, false);
			c64_vm_register_thunk_pc(p->vm, C64_VDSO_BASE + C64_VDSO_CLOCK_GETRES_OFF,
									C64_LIBC_CLOCK_GETRES, false);
		}
		if (config->launcher_path && *config->launcher_path) {
			p->launcher_path = strdup(config->launcher_path);
		} else {
			char path[C64_PATH_LIMIT];
			ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1u);
			if (n > 0) {
				path[n] = '\0';
				p->launcher_path = strdup(path);
			}
		}
		int self_fd = p->launcher_path ? open(p->launcher_path, O_RDONLY | O_CLOEXEC) : -1;
		if (self_fd < 0)
			self_fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
		if (self_fd >= 0) {
			int high = fcntl(self_fd, F_DUPFD_CLOEXEC, C64_FD_LIMIT);
			if (high >= 0) {
				close(self_fd);
				p->launcher_fd = high;
			} else
				p->launcher_fd = self_fd;
		}
#ifdef __linux__
		c64_runner_open(config->x86_64_runner, &p->x86_64_runner_path, &p->x86_64_runner_fd);
		c64_runner_open(config->i386_runner, &p->i386_runner_path, &p->i386_runner_fd);
#endif
		DIR *fddir = opendir("/proc/self/fd");
		if (fddir) {
			int dfd = dirfd(fddir);
			struct dirent *de;
			while ((de = readdir(fddir))) {
				if (de->d_name[0] < '0' || de->d_name[0] > '9')
					continue;
				char *end = nullptr;
				long v = strtol(de->d_name, &end, 10);
				if (!end || *end || v < 3 || v >= C64_FD_LIMIT || v == dfd)
					continue;
				int fd = (int)v;
				if (fcntl(fd, F_GETFD) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0)
					(void)c64_desktop_install(p, fd, false, (unsigned)fd);
			}
			closedir(fddir);
		} else {
			for (unsigned i = 3; i < C64_FD_LIMIT; ++i)
				if (fcntl((int)i, F_GETFD) == 0 && fcntl((int)i, F_SETFD, FD_CLOEXEC) == 0)
					(void)c64_desktop_install(p, (int)i, false, i);
		}
	}
	c64_vma_seed_from_vm(p);
	if (!p->services.clock)
		p->started = c64_host_time(1, &p->started_sec, &p->started_nsec);
}

void c64_process_destroy(c64_process *p) {
#ifdef __linux__
	c64_peer_vm_destroy(p);
#endif
	c64_vma_destroy_all(p);
	for (unsigned i = 0; i < p->jit_pool_count; ++i) {
		if (p->fork_pool_stale)
			c64_jit_destroy_detached(p->jit_pool[i]);
		else
			c64_jit_destroy(p->jit_pool[i]);
		p->jit_pool[i] = nullptr;
	}
	p->jit_pool_count = 0;
	c64_fds_destroy(p);
	free(p->fd_table);
	p->fd_table = nullptr;
	c64_sparse_destroy(p);
	if (p->owns_exe_fd && p->exe_fd >= 0) {
		close(p->exe_fd);
		p->exe_fd = -1;
	}
	if (p->cmdline_fd >= 0) {
		close(p->cmdline_fd);
		p->cmdline_fd = -1;
	}
	if (p->owns_exe_path) {
		free((void *)p->exe_path);
		p->exe_path = nullptr;
	}
	if (p->vfork_pipe_fd >= 0) {
		close(p->vfork_pipe_fd);
		p->vfork_pipe_fd = -1;
	}
	free(p->auxv_data);
	p->auxv_data = nullptr;
	p->auxv_size = 0;
	free(p->launcher_path);
	if (p->launcher_fd >= 0) {
		close(p->launcher_fd);
		p->launcher_fd = -1;
	}
	free(p->x86_64_runner_path);
	p->x86_64_runner_path = nullptr;
	if (p->x86_64_runner_fd >= 0) {
		close(p->x86_64_runner_fd);
		p->x86_64_runner_fd = -1;
	}
	free(p->i386_runner_path);
	p->i386_runner_path = nullptr;
	if (p->i386_runner_fd >= 0) {
		close(p->i386_runner_fd);
		p->i386_runner_fd = -1;
	}
	if (p->locks_ready) {
		pthread_cond_destroy(&p->thread_cond);
		pthread_mutex_destroy(&p->futex_wait_lock);
		pthread_mutex_destroy(&p->thread_lock);
		c64_gate_destroy(p);
		pthread_mutex_destroy(&p->fd_lock);
	}
	for (size_t i = 0; i < 2; ++i)
		free(p->streams[i].data);
}

static c64_report_view sandbox_run(c64_process *p, c64_budget budget) {
	uint64_t total = 0;
	c64_report_view view;
	c64_guest_context *ctx = c64_engine_context(p->engine);
	for (;;) {
		view = p->vm->remote ? c64_remote_run(p->vm->remote, p->engine, budget) : c64_engine_run(p->engine, budget);
		total += view.instructions;
		if (budget.present)
			budget.instructions -= view.instructions;
		if (view.kind == C64_EXIT_LIMIT &&
			__atomic_load_n(&p->vm->gmalloc_grow_pending, __ATOMIC_ACQUIRE)) {
			const c64_thunk_hooks *th = __atomic_load_n(&p->vm->thunk_hooks, __ATOMIC_ACQUIRE);
			if (th && th->gmalloc_grow)
				th->gmalloc_grow(p->vm);
			if (!budget.present || budget.instructions)
				continue;
		}
		if (view.kind != C64_EXIT_SYSCALL)
			break;
		ctx->x[0] = (uint64_t)c64_syscall(p, view.svc_immediate, ctx->x[8], ctx->x);
		if (p->exited) {
			view.kind = C64_EXIT_PROCESS;
			view.process_status = p->exit_status;
			break;
		}
	}
	view.instructions = total;
	return view;
}

void c64_process_run(c64_process *p, c64_budget budget, c64_run_report *report) {
	c64_report_view view = p->desktop ? c64_desktop_run(p, budget) : sandbox_run(p, budget);
	for (size_t i = 0; i < 2; ++i) {
		report->streams[i] = p->streams[i];
		p->streams[i] = (c64_buffer){0};
	}
	view.stdout_bytes = (c64_byte_span){report->streams[0].data, report->streams[0].size};
	view.stderr_bytes = (c64_byte_span){report->streams[1].data, report->streams[1].size};
	report->view = view;
	report->stats = c64_engine_totals(p->engine);
	if (p->desktop)
		c64_jit_add_counters(&report->stats, &p->worker_stats);
}

const c64_jit_totals *c64_report_totals(const c64_run_report *report) {
	return &report->stats;
}

c64_jit_stats c64_run_report_jit_stats(const c64_run_report *report) {
	return report ? report->stats.jit : (c64_jit_stats){0};
}

c64_report_view c64_run_report_view(const c64_run_report *report) {
	return report ? report->view : (c64_report_view){.kind = C64_EXIT_INTERNAL};
}

void c64_run_report_destroy(c64_run_report *report) {
	if (report) {
		free(report->streams[0].data);
		free(report->streams[1].data);
		free(report);
	}
}
