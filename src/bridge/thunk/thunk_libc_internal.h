#ifndef C64_BRIDGE_THUNK_LIBC_INTERNAL_H
#define C64_BRIDGE_THUNK_LIBC_INTERNAL_H
#include "bridge/thunk/host_thunk.h"
#include "core/abi/rv64_abi.h"
#include "core/vm/vm.h"
#include "craft64/thunk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint8_t *host;
	size_t first_idx;
	bool may_bus;
} c64_thunk_range;

const uint8_t *c64_thunk_readable_page_slow(c64_vm *vm, uint64_t addr);
const uint8_t *c64_thunk_readable_page_slow_fill(c64_native_frame *f, c64_vm *vm, uint64_t addr);

static inline const uint8_t *readable_page_ptr(c64_vm *vm, const uint8_t *perm, uintptr_t bias,
												uint64_t addr) {
	if (__builtin_expect(addr < c64_vm_aperture(vm), 1))
		return (perm[addr >> 12] & C64_PERM_READ) ? (const uint8_t *)(bias + addr) : nullptr;
	return c64_thunk_readable_page_slow(vm, addr);
}

static inline const uint8_t *readable_page_ptr_fill(c64_native_frame *f, c64_vm *vm,
													const uint8_t *perm, uintptr_t bias,
													uint64_t addr) {
	if (__builtin_expect(addr < c64_vm_aperture(vm), 1))
		return (perm[addr >> 12] & C64_PERM_READ) ? (const uint8_t *)(bias + addr) : nullptr;
	return c64_thunk_readable_page_slow_fill(f, vm, addr);
}

bool c64_thunk_validate_range(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t n, bool write, c64_thunk_range *out);
bool c64_thunk_guest_cstr_len(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t *len_out);
const c64_libm_fn *c64_native_libm_fast_table(void);
uint64_t c64_thunk_dispatch_libm(c64_guest_context *c, uint64_t x0, c64_libc_kind kind);
bool c64_thunk_dispatch_libmvec(c64_guest_context *ctx, c64_libc_kind kind);
uint64_t c64_thunk_dispatch_sincos_time(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
										uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
										c64_libc_kind kind);
uint64_t c64_thunk_dispatch_string(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
								uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
								c64_libc_kind kind);
uint64_t c64_thunk_dispatch_gmalloc(c64_native_frame *f, c64_vm *vm, uint64_t x0, uint64_t x1,
									uint64_t x2, uint64_t kind);
void c64_gmalloc_grow(c64_vm *vm);
void c64_gmalloc_prepare(c64_vm *vm);
void c64_gmalloc_drain(c64_vm *vm, c64_gm_fast_cache *cache);
void c64_gmalloc_destroy(c64_vm *vm);
void c64_gmalloc_clone(const c64_vm *src, c64_vm *dst);
#endif
