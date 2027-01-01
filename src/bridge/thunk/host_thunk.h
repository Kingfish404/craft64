#ifndef C64_HOST_THUNK_H
#define C64_HOST_THUNK_H
#include "core/abi/rv64_abi.h"
#include "core/vm/vm.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reserved guest regions inside the Direct-VA aperture below the vDSO page:
	- C64_THUNK_STUB_BASE: 64 KiB RX page region for dynamically resolved
	GetProcAddress trampolines and the reverse-callback return sentinel.
	- C64_THUNK_ARENA_BASE: 512 KiB RW string/metadata mirror arena for host
	read-only C strings (glGetString, eglQueryString, etc.). */
#define C64_THUNK_STUB_SIZE (64u * 1024u)
#define C64_THUNK_STUB_BASE (UINT64_C(0x1ff7fd000) - C64_THUNK_STUB_SIZE)
#define C64_THUNK_CB_RET_PC (C64_THUNK_STUB_BASE)
#define C64_THUNK_STUB_FIRST (C64_THUNK_STUB_BASE + 16u)
#define C64_THUNK_ARENA_SIZE (512u * 1024u)
#define C64_THUNK_ARENA_BASE (C64_THUNK_STUB_BASE - C64_THUNK_ARENA_SIZE - C64_PAGE_SIZE)

typedef uint64_t (*c64_host_thunk_fn)(c64_native_frame *f, void *host_sym);

enum {
	C64_HOST_EXACT_VA = 1u, /* Nested guest pointers require bias == 0. */
	C64_HOST_FULL = 2u,     /* Sync the full context for callbacks or VM remaps. */
	C64_HOST_OBSERVER = 4u  /* Custom observer hook: no host symbol needed, falls back on 0. */
};

enum {
	C64_GL_DOMAIN_NONE = 0,
	C64_GL_DOMAIN_HOST_EGL = 1,
	C64_GL_DOMAIN_GUEST_GLX = 2
};

void c64_thunk_set_tls_gl_domain(int domain);
int c64_thunk_get_tls_gl_domain(void);

typedef struct {
	const char *name;
	const char *sig;          /* Compact signature ("ret:args") when custom == nullptr. */
	c64_host_thunk_fn custom; /* Optional specialized marshaller. */
	unsigned flags;           /* Existing false/true initializers select 0/EXACT_VA. */
} c64_host_sym_desc;

typedef struct {
	const char *soname_prefix; /* Matched against guest ELF DT_SONAME. */
	const char *const *host_names;
	const c64_host_sym_desc *syms;
	size_t sym_count;
} c64_host_lib_desc;

/* Return true if soname matches a supported host-thunk library. */
bool c64_host_thunk_matches_soname(const char *soname);

/* Register dynamic symbols from a guest ELF into vm's host-thunk table when
	DT_SONAME matches a known host library. */
bool c64_host_thunk_register_elf(c64_vm *vm, const char *soname, uint64_t load_bias,
								uint64_t map_addr, uint64_t map_size, const uint8_t *symbuf,
								uint64_t sym_sz, uint64_t sym_ent, const char *strbuf,
								uint64_t str_sz);

/* Dispatch a registered host-library thunk (kind >= C64_THUNK_HOST_BASE).
	Returns 1 on success (results written into f->ctx), 0 to fall back to guest code. */
uint64_t c64_host_thunk_dispatch(c64_native_frame *f, uint16_t kind);

/* Helper utilities shared between host_thunk.c and graphics_thunk.c. */
void *c64_thunk_g2h(c64_native_frame *f, uint64_t guest_addr, size_t len, bool write);
uint64_t c64_thunk_read_arg(c64_native_frame *f, unsigned idx);
uint64_t c64_thunk_mirror_cstr(c64_vm *vm, const char *host_str);
uint64_t c64_thunk_alloc_dynamic_stub(c64_vm *vm, void *host_sym, const c64_host_sym_desc *desc);
c64_status c64_thunk_vm_map_host(c64_vm *vm, void *host_ptr, size_t size, unsigned perm,
								uint64_t *guest_va_out, size_t *mapped_size_out);
c64_status c64_thunk_vm_unmap_host(c64_vm *vm, uint64_t guest_va, size_t mapped_size);

/* Reverse-callback bridge: wraps a guest AArch64 function PC into a native
	host C function pointer that re-entrantly executes guest code on the calling
	thread's engine. */
void *c64_thunk_callback_alloc(c64_vm *vm, uint64_t guest_pc);
void *c64_thunk_callback_alloc_u32(c64_vm *vm, uint64_t guest_pc);
uint64_t c64_thunk_invoke_guest(uint64_t expected_vm_id, uint64_t guest_pc, uint64_t a0,
								uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
								uint64_t a5, uint64_t a6, uint64_t a7);
uint64_t c64_thunk_guest_x11_sync_pc(c64_vm *vm);

/* Release VM-scoped host thunk arenas, dynamic stubs, and reverse-callback slots. */
void c64_host_thunk_vm_cleanup(c64_vm *vm);

/* CPU library descriptors provided by cpu_thunk.c; additional host library
	providers (e.g. graphics) register via c64_host_thunk_register_provider(). */
typedef const c64_host_lib_desc *(*c64_host_lib_provider_fn)(size_t *count);
const c64_host_lib_desc *c64_cpu_lib_descs(size_t *count);
void c64_host_thunk_register_provider(c64_host_lib_provider_fn provider, bool graphics_gated);
void c64_host_thunk_register_custom_provider(c64_host_lib_provider_fn provider,
											bool (*enabled)(void), void (*cleanup)(c64_vm *));
bool c64_thunk_env_bool(const char *name, bool *out);
bool c64_graphics_thunks_enabled(void);
bool c64_video_thunks_enabled(void);

/* Optional OS personality hooks (execution gate upgrade for host mappings and
	re-entrant syscall handling inside reverse callbacks). */
typedef struct c64_thunk_os_hooks {
	bool (*gate_upgrade_enter)(void);
	void (*gate_upgrade_leave)(void);
	c64_engine *(*current_engine)(void);
	bool (*handle_syscall)(c64_engine *engine, uint16_t svc_immediate);
	int (*dup_guest_fd)(int guest_fd);
	int (*install_host_fd)(int host_fd);
	int (*close_guest_fd)(int guest_fd);
	int (*install_host_fd_flags)(int host_fd, bool cloexec);
	int (*open_guest_file)(uint64_t path, bool write);
	int (*v4l2_open)(uint64_t path, unsigned flags, int (*invoke)(const char *, int, ...));
	int64_t (*v4l2_ioctl)(int, unsigned long, uint64_t, int (*)(int, unsigned long, ...));
} c64_thunk_os_hooks;
void c64_host_thunk_set_os_hooks(const c64_thunk_os_hooks *hooks);
int c64_thunk_dup_guest_fd(int guest_fd);
int c64_thunk_install_host_fd(int host_fd);
int c64_thunk_close_guest_fd(int guest_fd);
int c64_thunk_install_host_fd_flags(int host_fd, bool cloexec);
int c64_thunk_v4l2_open(uint64_t path, unsigned flags, int (*invoke)(const char *, int, ...));
int64_t c64_thunk_v4l2_ioctl(int fd, unsigned long op, uint64_t arg, int (*invoke)(int, unsigned long, ...));

/* Host dynamic loader wrapper (dl.c for dynamic builds, dl_static.c for -static). */
void *c64_dlopen(const char *path);
void *c64_dlsym(void *handle, const char *name);
void c64_dlclose(void *handle);

#endif
