#ifndef C64_RUNTIME_INTERPRETER_INTERNAL_H
#define C64_RUNTIME_INTERPRETER_INTERNAL_H
#include "runtime/interpreter/interpreter.h"
#include <string.h>

static inline bool c64_interp_direct_load(const c64_vm *vm, uint64_t addr, size_t size, void *out) {
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (__builtin_expect((addr & (size - 1u)) == 0, 1)) {
		if (__builtin_expect(addr >= ap, 0))
			return false;
	} else if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12)) {
		return false;
	}
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_RELAXED);
	uint8_t perm;
	if (__builtin_expect(threaded, 0)) {
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		perm = __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE);
	} else {
		perm = vm->direct.permissions[addr >> 12];
	}
	if ((perm & (C64_PERM_READ | C64_PERM_MAY_BUS)) != C64_PERM_READ)
		return false;
	const void *src = (const void *)(vm->direct.bias + addr);
	if (__builtin_expect(threaded, 0)) {
		uintptr_t p = (uintptr_t)src;
		if (size == 1u) {
			uint8_t v = __atomic_load_n((const uint8_t *)p, __ATOMIC_RELAXED);
			memcpy(out, &v, 1u);
		} else if (size == 2u && (p & 1u) == 0) {
			uint16_t v = __atomic_load_n((const uint16_t *)p, __ATOMIC_RELAXED);
			memcpy(out, &v, 2u);
		} else if (size == 4u && (p & 3u) == 0) {
			uint32_t v = __atomic_load_n((const uint32_t *)p, __ATOMIC_RELAXED);
			memcpy(out, &v, 4u);
		} else if ((size & 7u) == 0 && (p & 7u) == 0) {
			uint8_t *dst8 = (uint8_t *)out;
			for (size_t i = 0; i < size; i += 8u) {
				uint64_t v = __atomic_load_n((const uint64_t *)(p + i), __ATOMIC_RELAXED);
				memcpy(dst8 + i, &v, 8u);
			}
		} else {
			for (size_t i = 0; i < size; ++i)
				((uint8_t *)out)[i] = __atomic_load_n((const uint8_t *)(p + i), __ATOMIC_RELAXED);
		}
		return true;
	}
	switch (size) {
	case 8u: memcpy(out, src, 8u); break;
	case 4u: memcpy(out, src, 4u); break;
	case 2u: memcpy(out, src, 2u); break;
	case 1u: memcpy(out, src, 1u); break;
	default: memcpy(out, src, size); break;
	}
	return true;
}

static inline bool c64_interp_direct_store(c64_engine *e, uint64_t addr, size_t size,
										const void *src) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (__builtin_expect((addr & (size - 1u)) == 0, 1)) {
		if (__builtin_expect(addr >= ap, 0))
			return false;
	} else if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12)) {
		return false;
	}
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_RELAXED);
	uint8_t perm;
	if (__builtin_expect(threaded, 0)) {
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		perm = __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE);
	} else {
		perm = vm->direct.permissions[addr >> 12];
	}
	if ((perm & (C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) != C64_PERM_WRITE)
		return false;
	void *dst = (void *)(vm->direct.bias + addr);
	if (__builtin_expect(threaded, 0)) {
		uintptr_t p = (uintptr_t)dst;
		if (size == 1u) {
			uint8_t v;
			memcpy(&v, src, 1u);
			__atomic_store_n((uint8_t *)p, v, __ATOMIC_RELAXED);
		} else if (size == 2u && (p & 1u) == 0) {
			uint16_t v;
			memcpy(&v, src, 2u);
			__atomic_store_n((uint16_t *)p, v, __ATOMIC_RELAXED);
		} else if (size == 4u && (p & 3u) == 0) {
			uint32_t v;
			memcpy(&v, src, 4u);
			__atomic_store_n((uint32_t *)p, v, __ATOMIC_RELAXED);
		} else if ((size & 7u) == 0 && (p & 7u) == 0) {
			const uint8_t *src8 = (const uint8_t *)src;
			for (size_t i = 0; i < size; i += 8u) {
				uint64_t v;
				memcpy(&v, src8 + i, 8u);
				__atomic_store_n((uint64_t *)(p + i), v, __ATOMIC_RELAXED);
			}
		} else {
			for (size_t i = 0; i < size; ++i)
				__atomic_store_n((uint8_t *)(p + i), ((const uint8_t *)src)[i], __ATOMIC_RELAXED);
		}
	} else {
		switch (size) {
		case 8u: memcpy(dst, src, 8u); break;
		case 4u: memcpy(dst, src, 4u); break;
		case 2u: memcpy(dst, src, 2u); break;
		case 1u: memcpy(dst, src, 1u); break;
		default: memcpy(dst, src, size); break;
		}
	}
	if (__builtin_expect(e->reservation.size || e->reservation.epoch, 0))
		c64_reservation_clear(&e->reservation);
	if (__builtin_expect(e->interp_fast_stores, 1)) {
		e->interp_had_store = true;
		return true;
	}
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
bool c64_interp_fast_fp(c64_engine *e, uint64_t pc, uint32_t w, c64_exit_kind *kind_out);
#endif
