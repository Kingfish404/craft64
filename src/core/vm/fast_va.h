#ifndef C64_VM_FAST_VA_H
#define C64_VM_FAST_VA_H

#include "core/vm/layout.h"

void c64_direct_open(c64_vm *vm, c64_va_mode mode);
void c64_direct_close(c64_vm *vm, bool preserve);
void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions);
bool c64_direct_protect_try(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_nozero(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_map_private(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_zero(c64_vm *vm, c64_guest_range range);

enum { C64_PERM_MAY_BUS = 0x08u };

static inline uint8_t c64_direct_perm_bits(unsigned perm, bool aliased, bool may_bus) {
	if (!(perm & C64_PERM_READ))
		return 0;
	if (may_bus)
		return C64_PERM_MAY_BUS;
	if (aliased)
		perm &= ~(unsigned)C64_PERM_WRITE;
	return (uint8_t)perm;
}

static inline unsigned c64_direct_aperture_bits(const c64_direct_va *d) {
	return d ? c64_aperture_bits_from_flags(d->flags) : C64_APERTURE_BITS;
}

static inline uint64_t c64_direct_aperture(const c64_direct_va *d) {
	return d ? c64_aperture_from_flags(d->flags) : C64_APERTURE;
}

static inline uint64_t c64_direct_aperture_pages(const c64_direct_va *d) {
	return c64_direct_aperture(d) / C64_PAGE_SIZE;
}

#endif
