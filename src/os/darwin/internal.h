#ifndef C64_DARWIN_INTERNAL_H
#define C64_DARWIN_INTERNAL_H

#include "craft64/darwin.h"
#include "runtime/state/session.h"
#include <dirent.h>
#include <stdio.h>

/* Darwin BSD errno values (XNU bsd/sys/errno.h — distinct from Linux!). */
enum {
	C64_DARWIN_EPERM = 1,
	C64_DARWIN_ENOENT = 2,
	C64_DARWIN_ESRCH = 3,
	C64_DARWIN_EINTR = 4,
	C64_DARWIN_EIO = 5,
	C64_DARWIN_EBADF = 9,
	C64_DARWIN_ENOMEM = 12,
	C64_DARWIN_EACCES = 13,
	C64_DARWIN_EFAULT = 14,
	C64_DARWIN_EEXIST = 17,
	C64_DARWIN_ENOTDIR = 20,
	C64_DARWIN_EISDIR = 21,
	C64_DARWIN_EINVAL = 22,
	C64_DARWIN_EMFILE = 24,
	C64_DARWIN_ENOTTY = 25,
	C64_DARWIN_EPIPE = 32,
	C64_DARWIN_ERANGE = 34,
	C64_DARWIN_EAGAIN = 35,
	C64_DARWIN_ENOSYS = 78
};

#define C64_DARWIN_STACK_TOP UINT64_C(0x1ff800000)
#define C64_DARWIN_TSD_ADDR UINT64_C(0x1ff400000)
#define C64_DARWIN_STUB_BASE UINT64_C(0x1fe000000)
#define C64_DARWIN_DATA_BASE UINT64_C(0x1fe100000)
#define C64_DARWIN_HEAP_BASE UINT64_C(0x140000000)
#define C64_DARWIN_MMAP_BASE UINT64_C(0x120000000)

enum {
	C64_DARWIN_STACK_SIZE = 2u * 1024u * 1024u,
	C64_DARWIN_STUB_SIZE = 4u * C64_DARWIN_PAGE_SIZE,
	C64_DARWIN_DATA_SIZE = 4u * C64_DARWIN_PAGE_SIZE,
	C64_DARWIN_FD_LIMIT = 64u,
	C64_DARWIN_FILE_LIMIT = 64u,
	C64_DARWIN_DIR_LIMIT = 32u,
	C64_DARWIN_HEAP_BINS = 13u,
	C64_DARWIN_ATEXIT_LIMIT = 32u
};

/* Fixed offsets inside C64_DARWIN_DATA_BASE (64 KiB RW). */
enum {
	C64_DARWIN_OFF_STACK_GUARD = 0x0000u,
	C64_DARWIN_OFF_ENVIRON = 0x0008u,
	C64_DARWIN_OFF_STDINP = 0x0010u,
	C64_DARWIN_OFF_STDOUTP = 0x0018u,
	C64_DARWIN_OFF_STDERRP = 0x0020u,
	C64_DARWIN_OFF_OPTARG = 0x0028u,
	C64_DARWIN_OFF_OPTIND = 0x0030u,
	C64_DARWIN_OFF_OPTERR = 0x0034u,
	C64_DARWIN_OFF_OPTOPT = 0x0038u,
	C64_DARWIN_OFF_OPTRESET = 0x003cu,
	C64_DARWIN_OFF_ERRNO = 0x0040u,
	C64_DARWIN_OFF_MB_CUR_MAX = 0x0048u,
	C64_DARWIN_OFF_NC_LINES = 0x004cu,
	C64_DARWIN_OFF_NC_COLS = 0x0050u,
	C64_DARWIN_OFF_NC_STDSCR = 0x0058u,
	C64_DARWIN_OFF_LOCALE_C = 0x0060u,
	C64_DARWIN_OFF_CODESET = 0x0070u,
	C64_DARWIN_OFF_TM_SCRATCH = 0x0080u,
	C64_DARWIN_OFF_PW_SCRATCH = 0x00c0u,
	C64_DARWIN_OFF_FILES = 0x0100u,
	C64_DARWIN_OFF_DIRS = 0x0500u,
	C64_DARWIN_OFF_RUNE_LOCALE = 0x9000u,
	C64_DARWIN_OFF_STR_SCRATCH = 0xa000u,
	C64_DARWIN_OFF_ENV_TABLE = 0xc000u
};

/* Fixed slots inside C64_DARWIN_STUB_BASE (16 bytes per slot). */
#define C64_DARWIN_EXIT_TRAMPOLINE C64_DARWIN_STUB_BASE
#define C64_DARWIN_CALL_SENTINEL (C64_DARWIN_STUB_BASE + UINT64_C(8))

enum {
	C64_DARWIN_LIBSYS_TAG = 0x8001u
};

typedef struct {
	uint64_t addr;
	uint64_t size;
	uint8_t bin;
	uint8_t state; /* 0 = empty, 1 = live, 2 = tombstone */
} c64_darwin_alloc;

typedef struct {
	uint64_t *items;
	size_t len;
	size_t cap;
} c64_darwin_freelist;

typedef struct {
	uint64_t mapped_end;
	uint64_t bump_cur;
	uint64_t large_cur;
	c64_darwin_alloc *table;
	size_t table_cap;
	size_t table_len;
	size_t table_used;
	c64_darwin_freelist bins[C64_DARWIN_HEAP_BINS];
} c64_darwin_heap;

typedef struct {
	c64_engine *engine;
	c64_vm *vm;
	c64_darwin_config config;
	uint64_t mmap_cursor;
	uint64_t envp_va;
	uint32_t pid;
	uint32_t next_port;
	bool exited;
	uint8_t exit_status;
	int host_fds[C64_DARWIN_FD_LIMIT];
	bool fd_owned[C64_DARWIN_FD_LIMIT];
	FILE *files[C64_DARWIN_FILE_LIMIT];
	bool file_owned[C64_DARWIN_FILE_LIMIT];
	DIR *dirs[C64_DARWIN_DIR_LIMIT];
	uint64_t strtok_ptr;
	uint64_t getopt_next;
	uint64_t atexit_fns[C64_DARWIN_ATEXIT_LIMIT];
	size_t atexit_len;
	bool running_atexit;
	c64_darwin_heap heap;
	uint8_t *streams[2];
	size_t stream_len[2];
	size_t stream_cap[2];
	void *display;
	bool display_failed;
	void *ncurses;
} c64_darwin_process;

int c64_darwin_errno(int host_errno);
bool c64_darwin_dispatch_svc(c64_darwin_process *p, uint16_t svc_imm);
uint64_t c64_darwin_present_rgba(c64_darwin_process *p, uint64_t guest_rgba, uint32_t width,
								uint32_t height);
void c64_darwin_display_destroy(c64_darwin_process *p);

c64_status c64_darwin_libsystem_init(c64_darwin_process *p, uint64_t envp_va);
void c64_darwin_libsystem_destroy(c64_darwin_process *p);
void c64_darwin_libsystem_call(c64_darwin_process *p, uint16_t sym_id);
bool c64_darwin_write_std(c64_darwin_process *p, unsigned fd, const void *buf, size_t len);
void c64_darwin_set_errno(c64_darwin_process *p, int darwin_err);

char *c64_darwin_read_cstr(c64_vm *vm, uint64_t addr, size_t max_len);
char *c64_darwin_read_path(c64_vm *vm, uint64_t addr);
int c64_darwin_vsnprintf_guest(c64_darwin_process *p, char **out_buf, size_t *out_len,
								uint64_t fmt_va, uint64_t va_addr);
int c64_darwin_vsscanf_guest(c64_darwin_process *p, uint64_t str_va, uint64_t fmt_va,
							uint64_t va_addr);

#endif
