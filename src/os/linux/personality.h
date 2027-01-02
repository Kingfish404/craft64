#ifndef C64_PERSONALITY_H
#define C64_PERSONALITY_H
#include "core/abi/stats_types.h"
#include "craft64/thunk.h"
#include "os/linux/extensions.h"
#include <dirent.h>
#include <pthread.h>

#define C64_IO_LIMIT (16u * 1024u * 1024u)
#define C64_CAPTURE_LIMIT (64u * 1024u * 1024u)
#define C64_VM_LIMIT_PAGES 2097152u
#define C64_PATH_LIMIT 4096u
#define C64_AT_FDCWD ((uint64_t)(int64_t)-100)
#define C64_REPLAY_SEED UINT64_C(0x633634d1a57e5eed)

enum {
	C64_EPERM = 1,
	C64_ENOENT = 2,
	C64_ESRCH = 3,
	C64_EINTR = 4,
	C64_EIO = 5,
	C64_EBADF = 9,
	C64_EAGAIN = 11,
	C64_ENOMEM = 12,
	C64_EACCES = 13,
	C64_EFAULT = 14,
	C64_EEXIST = 17,
	C64_ENOTDIR = 20,
	C64_EISDIR = 21,
	C64_EINVAL = 22,
	C64_EMFILE = 24,
	C64_ENOTTY = 25,
	C64_EFBIG = 27,
	C64_ENOSPC = 28,
	C64_ESPIPE = 29,
	C64_EROFS = 30,
	C64_EPIPE = 32,
	C64_ERANGE = 34,
	C64_ENAMETOOLONG = 36,
	C64_ENOSYS = 38,
	C64_ELOOP = 40,
	C64_EOVERFLOW = 75,
	C64_EOPNOTSUPP = 95,
	C64_ETIMEDOUT = 110
};

typedef struct {
	uint8_t *data;
	size_t size, capacity;
} c64_buffer;
enum { C64_FD_LIMIT = 4096, C64_SCRATCH_LIMIT = 64, C64_PIPE_SIZE = 4096 };
typedef struct {
	uint8_t data[C64_PIPE_SIZE];
	size_t size, head;
	unsigned ends;
} c64_pipe;
typedef enum { C64_REGULAR, C64_INPUT, C64_OUTPUT, C64_ERROR, C64_PIPE_R, C64_PIPE_W, C64_HOST_FD } c64_fd_kind;
typedef struct c64_file {
	int host;
	uint64_t offset;
	c64_fd_kind kind;
	unsigned refs, flags;
	c64_pipe *pipe;
	DIR *directory; /* DIR stream with a retained entry when the guest buffer fills. */
	struct dirent *pending;
	unsigned scratch_cursor;
	bool scratch_dir, proc_fd_dir, fanotify_fd;
	uint8_t proc_maps_kind;
	uint32_t epoll_gfd_plus1;
	pid_t proc_maps_pid;
	uint64_t proc_maps_epoch;
	const c64_mount *mount;
	struct c64_file *retire_next;
} c64_file;
typedef struct {
	c64_file *file;
	bool cloexec;
	bool reserved;
} c64_fd_slot;
typedef struct {
	c64_fd_slot slots[C64_FD_LIMIT];
	unsigned users;
} c64_fd_table;
typedef struct {
	char name[256];
	int host;
} c64_scratch;

typedef struct {
	int fd;
	unsigned refs;
} c64_sparse_file;

enum {
	C64_FORK_DONTFORK = 1u,
	C64_FORK_WIPEONFORK = 2u,
	C64_VMA_GROWSDOWN = 4u
};

typedef struct {
	uint64_t start, end;
	uint8_t perm;
	uint8_t fork_flags;
	c64_sparse_file *file;
	uint64_t file_offset;
	uint8_t *anon_host;
} c64_sparse_extent;

struct c64_vma;

struct c64_process {
	c64_sparse_extent *sparse;
	size_t sparse_count, sparse_capacity;
	uint64_t sparse_epoch;
	struct c64_vma *vmas;
	size_t vma_count, vma_capacity;
	uint64_t vma_next_id, vma_total_bytes, vma_epoch;
	uint64_t sparse_last_end;
	unsigned sparse_seq_shift;
	bool desktop, locks_ready, fork_child, fork_keep_slice, fork_pool_stale;
	c64_run_config run;
	const char *rootfs_path;
	char *launcher_path;
	int launcher_fd;
	char *x86_64_runner_path, *i386_runner_path;
	int x86_64_runner_fd, i386_runner_fd;
	c64_file *initial_stdio[3];
	c64_file *retired_files;
	unsigned retired_file_count;
	bool destroying_fds;
	pthread_mutex_t fd_lock, thread_lock, futex_wait_lock;
	struct c64_thread *futex_waiters;
	/* Asymmetric execution gate: guest threads publish their own in_gate flag
		and read the read-mostly gate_writers counter (zero shared cacheline
		writes on the fast path). Structural VM changes and fork take it
		exclusively via gate_writer_lock + gate_writers. */
	pthread_mutex_t gate_writer_lock;
	pthread_cond_t gate_cond;
	uint8_t gate_pad0[64];
	uint32_t gate_writers;
	uint8_t gate_pad1[60];
	uint32_t gate_drain_seq;
	pthread_cond_t thread_cond;
	unsigned live_threads;
	c64_jit_totals worker_stats;
	uint64_t worker_reactivated, worker_cold, worker_source, worker_epoch;
	struct c64_jit *jit_pool[16];
	uint64_t jit_pool_idle_ns[16];
	unsigned jit_pool_count;
	uint64_t last_idle_trim_ns;
	uint64_t sigreturn_pc;
	uint32_t personality;
	struct c64_thread *threads;
	c64_report_view thread_failure;
	c64_engine *engine;
	c64_vm *vm;
	void *vm_meta;
	int root;        /* Borrowed root directory descriptor or -1. */
	int exe_fd;      /* Borrowed read-only executable descriptor or -1. */
	const char *exe_path;
	int cmdline_fd;
	int vfork_pipe_fd;
	bool vfork_share_vm;
	uint64_t vfork_base_mut;
	bool owns_exe_fd, owns_exe_path;
	c64_fd_table *fd_table;
	c64_file stdio[3];
	c64_scratch *scratch;
	char name[16];
	uint8_t actions[64][32], altstack[24];
	uint64_t sigmask, robust_head;
	c64_buffer streams[2];
	uint64_t heap_floor, brk, brk_anon_id, mmap_floor, mmap_cursor, random;
	uint8_t *auxv_data;
	size_t auxv_size;
	uint64_t mdwe_flags;
	bool sandbox_sve_vl_inherit;
	uint64_t rlimit_as_cur, rlimit_as_max;
	uint64_t rlimit_nofile_cur, rlimit_nofile_max;
	bool rlimit_as_set, rlimit_nofile_set;
	int64_t started_sec;
	uint32_t started_nsec;
	bool started, trace, exited;
	uint8_t exit_status;
	c64_process_services services;
	const c64_thunk_table *thunks;
	const c64_linux_extensions *extensions;
};

struct c64_run_report {
	c64_jit_totals stats;
	c64_report_view view;
	c64_buffer streams[2];
};

void c64_process_init(c64_process *p, c64_engine *engine, int root, uint64_t heap,
						const c64_run_config *config);
void c64_desktop_raise_host_nofile(uint64_t min_cur);
void c64_process_capture_auxv(c64_process *p, uint64_t sp);
void c64_process_destroy(c64_process *p);
void c64_process_run(c64_process *p, c64_budget budget, c64_run_report *report);
int64_t c64_syscall(c64_process *p, uint16_t svc, uint64_t number, const uint64_t args[6]);

/* Host descriptors stay private. Resolution errors use the host errno until
	the syscall or loader boundary translates them. */
int c64_root_open(const char *path);
enum {
	C64_O_NONBLOCK = 0x800,
	C64_O_DIRECTORY = 0x4000,
	C64_O_NOFOLLOW = 0x8000,
	C64_O_LARGEFILE = 0x20000,
	C64_O_CLOEXEC = 0x80000,
	C64_STAT_LINK = 0x10000000 /* Internal metadata lookup. */
};
int c64_root_file(int root, const char *path, unsigned flags);
typedef bool (*c64_path_predicate)(const char *path);
bool c64_path_is_guest_overlay(const char *path, bool respect_container_ldso);
bool c64_path_is_guest_system(const char *path);

typedef enum {
	C64_HOST_WALK_HOST_FD = 0,
	C64_HOST_WALK_GUEST_REDIRECT,
	C64_HOST_WALK_ERROR
} c64_host_walk_kind;

typedef struct {
	c64_host_walk_kind kind;
	int fd; /* For c64_host_walk_abs(): caller owns fd >= 0 iff kind == HOST_FD;
			for c64_host_probe_interp(): always -1 (read-only probe). */
	int err;
	unsigned links_used;
	char resolved_path[C64_PATH_LIMIT];
} c64_host_walk_result;

typedef struct {
	int fd;
	bool from_host;
	bool guest_redirected;
	unsigned links_used;
	char resolved_path[C64_PATH_LIMIT];
} c64_interp_open_result;

void c64_host_walk_abs(int host_root_fd, const char *path, int host_leaf_flags,
						c64_path_predicate prefer_guest, bool follow_last,
						c64_host_walk_result *out);
void c64_host_probe_interp(const char *path, c64_host_walk_result *out);
int c64_root_open_interp(int root, const char *interp_path, bool allow_host,
						bool verify_aarch64_dyn, c64_interp_open_result *out);
bool c64_root_has_aarch64_dyn(int root, const char *guest_path, bool allow_dotdot);
int c64_guest_errno(int host_errno);
int c64_guest_path(c64_vm *vm, uint64_t address, char out[C64_PATH_LIMIT]);
c64_fd_slot *c64_fd_slots(c64_process *p);
c64_file *c64_fd_get(c64_process *p, uint64_t guest);
void c64_file_release(c64_process *p, c64_file *f);
void c64_files_drain_retired(c64_process *p);
void c64_fds_destroy(c64_process *p);
unsigned c64_fd_limit(const c64_process *p);
int c64_fd_install(c64_process *p, c64_file *file, unsigned minimum, bool cloexec);
int c64_fd_reserve(c64_process *p, unsigned minimum);
void c64_fd_commit(c64_process *p, unsigned slot, c64_file *file, bool cloexec);
void c64_fd_cancel(c64_process *p, unsigned slot);
int c64_path_open(c64_process *p, uint64_t dirfd, const char *path, unsigned flags, c64_file *opened, bool *writable);
const c64_mount *c64_mount_lookup(c64_process *p, uint64_t dirfd, const char **path, int *directory);
int c64_mount_open(const c64_mount *mount, c64_process *p, int directory, const char *path, unsigned flags);
int64_t c64_openat(c64_process *p, const uint64_t a[6], bool access_only);
int64_t c64_fd_close(c64_process *p, uint64_t guest);
int64_t c64_fd_read(c64_process *p, const uint64_t a[6], bool positioned);
int64_t c64_fd_write(c64_process *p, const uint64_t a[6], bool vector);
int64_t c64_stat(c64_process *p, uint64_t fd, uint64_t address);
int64_t c64_fstatat(c64_process *p, const uint64_t a[6]);
int64_t c64_brk(c64_process *p, uint64_t requested);
int64_t c64_mmap(c64_process *p, const uint64_t a[6]);
int64_t c64_mmap_pinned(c64_process *p, const uint64_t a[6], c64_file *pinned_file);
int64_t c64_page_call(c64_process *p, const uint64_t a[6], bool protect);
uint64_t c64_linux_gmalloc_alloc_unlocked(void *ctx, uint64_t hint, uint64_t limit, size_t size);
void c64_linux_gmalloc_free_unlocked(void *ctx, uint64_t addr, size_t size);
uint64_t c64_desktop_gmalloc_alloc(void *ctx, uint64_t hint, uint64_t limit, size_t size);
void c64_desktop_gmalloc_free(void *ctx, uint64_t addr, size_t size);
int64_t c64_clock_gettime(c64_process *p, const uint64_t a[6]);
int64_t c64_getrandom(c64_process *p, const uint64_t a[6]);
bool c64_random_bytes(c64_process *p, uint8_t *data, size_t size);
const c64_jit_totals *c64_report_totals(const c64_run_report *report);
#endif
