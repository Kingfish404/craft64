#ifndef C64_DESKTOP_INTERNAL_H
#define C64_DESKTOP_INTERNAL_H
#include "os/linux/desktop.h"
#ifdef __linux__
#include <linux/sched.h>
#include <string.h>
#include <sys/uio.h>

/* Categorized desktop syscall handlers dispatched by c64_desktop_syscall(). */
c64_desktop_handler c64_desktop_mount_sys, c64_desktop_sys_misc, c64_desktop_socket;
int64_t c64_desktop_ioctl(c64_desktop_call *c, int fd, const uint64_t a[6]);
int64_t c64_desktop_xattrat(c64_desktop_call *c, uint64_t nr, const uint64_t a[6]);
bool c64_translate_clockid(c64_desktop_call *c, clockid_t guest_clk, clockid_t *host_clk);
int64_t c64_desktop_fanotify_io(c64_desktop_call *c, int fd, uint64_t nr, const uint64_t a[6]);
bool c64_desktop_is_v4l2_ioctl(unsigned long op);
int64_t c64_desktop_v4l2_ioctl(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg);
int c64_linux_v4l2_open(uint64_t path, unsigned flags, int (*invoke)(const char *, int, ...));
int64_t c64_linux_v4l2_ioctl(int fd, unsigned long op, uint64_t arg, int (*invoke)(int, unsigned long, ...));

/* Thread lifecycle & Direct-VA futex waiter tracking (thread.c / vfork.c). */
bool c64_desktop_trace_crash(void);
int64_t c64_desktop_clone_task(c64_process *p, const struct clone_args *cl);
void c64_vfork_flush_exit(c64_process *p);
void c64_vfork_wait_parent(c64_process *p, int read_fd, bool share_vm);
bool c64_desktop_fast_syscall(void *opaque, c64_engine *e, uint16_t svc);
void c64_desktop_maybe_trim_idle(c64_process *p);

/* A futex key must stay unique and stable across the first write, even if
	the guest has so far only read a lazy zero page. */
static inline c64_page *c64_futex_page(c64_vm *vm, uint64_t number, unsigned perm) {
	c64_page *page = c64_translate_page(vm, number);
	if (!page || !(page->permissions & perm))
		return nullptr;
	if (c64_page_needs_backing(vm, page) && !c64_page_materialize(vm, page))
		return nullptr;
	if (perm & C64_PERM_WRITE)
		c64_page_mark_dirty(page);
	return page;
}

static inline void c64_desktop_futex_wait_register(c64_process *p, c64_thread *t,
													uintptr_t host_addr) {
	(void)p;
	if (t && host_addr)
		__atomic_store_n(&t->futex_host_addr, host_addr, __ATOMIC_RELEASE);
}

static inline void c64_desktop_futex_wait_unregister(c64_process *p, c64_thread *t) {
	(void)p;
	if (t)
		__atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELEASE);
}

/* Direct-VA fast-path helpers shared between fast_syscall.c and fast_io.c. */
static inline void *c64_fast_direct_ptr(c64_vm *vm, uint64_t addr, size_t len, bool write) {
	uint64_t ap = c64_vm_aperture(vm);
	if (!addr || !vm->direct.mapping || !vm->direct.permissions ||
		addr >= ap || len > ap - addr)
		return nullptr;
	/* Aliased shared pages already have C64_PERM_WRITE cleared in
		vm->direct.permissions[], so checking perm[pg] is exact per page. */
	const uint8_t *perm = vm->direct.permissions;
	uint64_t first = addr >> 12, last = (addr + len - 1) >> 12;
	if (first == last) {
		uint8_t p = perm[first];
		if (write ? ((p & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
					(C64_PERM_READ | C64_PERM_WRITE))
					: !(p & C64_PERM_READ))
			return nullptr;
		return (void *)(vm->direct.bias + addr);
	}
	uint64_t pg = first;
	if (write) {
		const uint64_t mask8 =
			UINT64_C(0x0101010101010101) * (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC);
		const uint64_t want8 = UINT64_C(0x0101010101010101) * (C64_PERM_READ | C64_PERM_WRITE);
		for (; pg + 7 <= last; pg += 8) {
			uint64_t w;
			memcpy(&w, perm + pg, sizeof(w));
			if ((w & mask8) != want8)
				return nullptr;
		}
		for (; pg <= last; ++pg)
			if ((perm[pg] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
				(C64_PERM_READ | C64_PERM_WRITE))
				return nullptr;
	} else {
		const uint64_t want8 = UINT64_C(0x0101010101010101) * C64_PERM_READ;
		for (; pg + 7 <= last; pg += 8) {
			uint64_t w;
			memcpy(&w, perm + pg, sizeof(w));
			if ((w & want8) != want8)
				return nullptr;
		}
		for (; pg <= last; ++pg)
			if (!(perm[pg] & C64_PERM_READ))
				return nullptr;
	}
	return (void *)(vm->direct.bias + addr);
}

static inline void c64_fast_clear_reservation(c64_vm *vm) {
	if (!__atomic_load_n(&vm->threaded, __ATOMIC_RELAXED) && vm->monitor && vm->monitor->size)
		c64_reservation_clear(vm->monitor);
}

int c64_fast_pin_fd(c64_process *p, c64_thread *t, uint64_t guest, c64_file **out_file);
void c64_fast_unpin_fd(c64_process *p, c64_thread *t, c64_file *f);
bool c64_fast_prepare_iov(c64_vm *vm, uint64_t g_iov, uint64_t g_cnt, bool write,
							struct iovec out[16], size_t *out_cnt);
void c64_fast_yield_check(c64_process *p, c64_thread *t, c64_engine *e);
bool c64_desktop_fast_recvmsg(c64_process *p, c64_thread *t, c64_engine *e);
bool c64_desktop_fast_io(c64_process *p, c64_thread *t, c64_engine *e, uint64_t nr);

/* Procfs & path helpers shared between procfs.c, vfs.c and mount_sys.c. */
bool c64_desktop_parse_proc_leaf(c64_desktop_call *c, uint64_t dir, const char *path,
								const char *leaf, pid_t *out_pid, bool *out_self);
bool c64_desktop_extract_guest_cmdline(const c64_process *p, pid_t pid, char **out_buf,
										size_t *out_len, char out_exe[C64_PATH_LIMIT]);
int c64_desktop_proc_fd_path(c64_desktop_call *c, uint64_t dir, char path[C64_PATH_LIMIT]);
int64_t c64_desktop_proc_fd_entries(c64_process *p, int fd, uint64_t out, size_t capacity);
enum {
	C64_PROC_MAPS_NONE = 0,
	C64_PROC_MAPS = 1,
	C64_PROC_SMAPS = 2,
	C64_PROC_SMAPS_ROLLUP = 3
};

int c64_guest_maps_fd(c64_process *p, uint64_t *epoch_out);
int c64_guest_smaps_fd(c64_process *p, bool rollup, uint64_t *epoch_out);
int c64_peer_maps_fd(pid_t pid, uint8_t kind, uint64_t *epoch_out);
int c64_peer_maps_fill_fd(pid_t pid, uint8_t kind, int fd, uint64_t *epoch_out);
bool c64_peer_vma_epoch_matches(pid_t pid, uint64_t expected_epoch);
void c64_proc_maps_refresh(c64_process *p, c64_file *f);
int c64_guest_limits_fd(c64_process *p);

/* Shared IPC/socket gather-scatter & Direct-VA I/O helpers (ipc.c / socket.c). */
typedef struct {
	uint64_t address, size;
} c64_guest_iov;

typedef struct {
	c64_guest_iov entries[1024];
	size_t count, size;
	char *data;
} c64_ipc_payload;

void *c64_desktop_direct_io_span(c64_process *p, uint64_t addr, size_t len, bool write_guest);
void c64_desktop_direct_io_finish_write(c64_process *p);
bool c64_desktop_direct_iov_prepare(c64_process *p, uint64_t iov_addr, uint64_t iov_cnt,
									bool write_guest, struct iovec out[16], size_t *out_cnt);
int c64_desktop_gather(c64_process *p, c64_ipc_payload *io, uint64_t addr, uint64_t len,
						bool vector, bool input, bool clamp);
int c64_desktop_scatter(c64_process *p, const c64_ipc_payload *io, size_t size);
int64_t c64_desktop_fd_pair(c64_process *p, int fds[2], uint64_t addr, bool cloexec);

/* Cross-process guest VM read/write (peer_vm.c). */
void c64_peer_vm_publish(c64_process *p);
void c64_peer_vm_destroy(c64_process *p);
int64_t c64_desktop_peer_vm_rw(c64_process *p, pid_t target_pid, uint64_t liov_va,
								uint64_t liov_cnt, uint64_t riov_va, uint64_t riov_cnt,
								bool is_write);

/* Heterogeneous x86 runner delegation helpers (x86_dispatch.c). */
typedef enum {
	C64_ELF_OTHER = 0,
	C64_ELF_AARCH64,
	C64_ELF_X86_64,
	C64_ELF_I386
} c64_elf_arch;

typedef struct {
	char **v;
	size_t count;
} c64_x86_env;

c64_elf_arch c64_classify_elf_fd(int fd);
void c64_runner_open(const char *spec, char **out_path, int *out_fd);
bool c64_x86_match_fex(const c64_process *p, const char *path, char *const argv[], size_t argc,
						size_t *out_target_idx, c64_elf_arch *out_arch,
						char resolved_target[C64_PATH_LIMIT]);
int c64_x86_sanitize_env(const c64_process *p, const char *runner_path, char *const envp[],
						size_t envc, bool from_fex, c64_x86_env *out);
void c64_x86_env_destroy(c64_x86_env *env);
#endif
void c64_linux_register_thunk_hooks(void);
#endif
