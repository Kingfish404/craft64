#ifndef C64_HOST_THUNK_H
#define C64_HOST_THUNK_H
#include "jit/rv64/rv64.h"
#include "vm/vm.h"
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

typedef struct {
    const char *name;
    const char *sig;          /* Compact signature ("ret:args") when custom == nullptr. */
    c64_host_thunk_fn custom; /* Optional specialized marshaller. */
    bool require_exact_va;    /* True when nested pointers inside structs require bias == 0. */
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
uint64_t c64_thunk_h2g(c64_native_frame *f, const void *host_ptr);
uint64_t c64_thunk_read_arg(c64_native_frame *f, unsigned idx);
uint64_t c64_thunk_mirror_cstr(c64_vm *vm, const char *host_str);
uint64_t c64_thunk_alloc_dynamic_stub(c64_vm *vm, void *host_sym, const c64_host_sym_desc *desc);
c64_status c64_thunk_vm_map_host(c64_vm *vm, void *host_ptr, size_t size, unsigned perm,
                                 uint64_t *guest_va_out, size_t *mapped_size_out);
c64_status c64_thunk_vm_unmap_host(c64_vm *vm, uint64_t guest_va, size_t mapped_size);

/* Generic signature-driven marshaller (used directly or from custom wrappers). */
uint64_t c64_thunk_call_sig(c64_native_frame *f, void *host_sym, const char *sig,
                            bool require_exact_va);

/* Reverse-callback bridge: wraps a guest AArch64 function PC into a native
   host C function pointer that re-entrantly executes guest code on the calling
   thread's engine. */
void *c64_thunk_callback_alloc(c64_vm *vm, uint64_t guest_pc);
void c64_thunk_callback_free(void *host_fn);
uint64_t c64_thunk_invoke_guest(uint64_t guest_pc, uint64_t a0, uint64_t a1, uint64_t a2,
                                uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);

/* Graphics library descriptors provided by graphics_thunk.c. */
const c64_host_lib_desc *c64_graphics_lib_descs(size_t *count);
const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name);
const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name);

#endif
