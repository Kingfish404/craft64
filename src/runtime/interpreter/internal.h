#ifndef C64_RUNTIME_INTERPRETER_INTERNAL_H
#define C64_RUNTIME_INTERPRETER_INTERNAL_H
#include "runtime/interpreter/interpreter.h"
#include <string.h>

static inline bool c64_interp_direct_load(const c64_vm *vm, uint64_t addr, size_t size, void *out) {
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12))
		return false;
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_RELAXED);
	uint8_t perm = threaded ? __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE)
							: vm->direct.permissions[addr >> 12];
	if ((perm & (C64_PERM_READ | C64_PERM_MAY_BUS)) != C64_PERM_READ)
		return false;
	memcpy(out, (const void *)(vm->direct.bias + addr), size);
	return true;
}

static inline bool c64_interp_direct_store(c64_engine *e, uint64_t addr, size_t size,
										const void *src) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12))
		return false;
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_RELAXED);
	uint8_t perm = threaded ? __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE)
							: vm->direct.permissions[addr >> 12];
	if ((perm & (C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) != C64_PERM_WRITE)
		return false;
	memcpy((void *)(vm->direct.bias + addr), src, size);
	if (__builtin_expect(e->reservation.size || e->reservation.epoch, 0))
		c64_reservation_clear(&e->reservation);
	if (__builtin_expect(threaded, 0)) {
		uint64_t ver = __atomic_add_fetch(&vm->mutation, 1u, __ATOMIC_RELEASE);
		if (vm->direct.generations)
			__atomic_store_n(&vm->direct.generations[addr >> 12], ver, __ATOMIC_RELEASE);
	} else {
		uint64_t ver = ++vm->mutation;
		if (vm->direct.generations)
			vm->direct.generations[addr >> 12] = ver;
	}
	return true;
}

bool c64_interp_fast_scalar(c64_engine *e, uint64_t pc, uint32_t w, c64_exit_kind *kind_out);
#endif
