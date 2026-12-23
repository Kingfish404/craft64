#ifndef C64_CORE_ABI_THUNK_HOOKS_H
#define C64_CORE_ABI_THUNK_HOOKS_H

#include "core/abi/native_frame.h"
#include <stdint.h>

struct c64_vm;

/* Read-only hook table installed on c64_vm by bridge/thunk so runtime/jit and
	runtime/interpreter never depend upward on bridge/thunk. */
typedef struct c64_thunk_hooks {
	uint16_t (*lookup_libc)(const struct c64_vm *vm, uint64_t pc, bool *is_ifunc);
	void (*resolve_ifunc)(struct c64_vm *vm, uint64_t resolver_pc, uint64_t impl_pc);
	uint64_t (*native_libc)(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
							uint64_t kind);
	const c64_libm_fn *(*native_libm_table)(void);
	uint64_t (*dispatch_host)(c64_native_frame *f, uint16_t kind);
	void (*on_vm_destroy)(struct c64_vm *vm);
	void (*clone_thunks)(const struct c64_vm *src, struct c64_vm *dst);
	void (*gmalloc_grow)(struct c64_vm *vm);
	void (*gmalloc_prepare)(struct c64_vm *vm);
	void (*gmalloc_drain)(struct c64_vm *vm, c64_gm_fast_cache *cache);
} c64_thunk_hooks;

static inline uint16_t c64_thunk_lookup(const c64_thunk_hooks *h, const struct c64_vm *vm,
										uint64_t pc, bool *is_ifunc) {
	if (!h || !h->lookup_libc) {
		if (is_ifunc)
			*is_ifunc = false;
		return 0;
	}
	return h->lookup_libc(vm, pc, is_ifunc);
}

static inline void c64_thunk_resolve_ifunc(const c64_thunk_hooks *h, struct c64_vm *vm,
										uint64_t resolver_pc, uint64_t impl_pc) {
	if (h && h->resolve_ifunc)
		h->resolve_ifunc(vm, resolver_pc, impl_pc);
}

static inline uint64_t c64_thunk_dispatch_host(const c64_thunk_hooks *h, c64_native_frame *f,
											uint16_t kind) {
	return (h && h->dispatch_host) ? h->dispatch_host(f, kind) : 0;
}

#endif
