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
bool c64_direct_map_private_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset);
bool c64_direct_map_anon_try(c64_vm *vm, c64_guest_range range, unsigned permissions);
bool c64_direct_evacuate_borrowed(c64_vm *vm, size_t first, size_t end, bool only_pinned);
void c64_direct_zero(c64_vm *vm, c64_guest_range range);

static inline uint8_t c64_direct_perm_bits(unsigned perm, bool aliased, bool may_bus) {
	if (!(perm & C64_PERM_READ))
		return 0;
	if (aliased)
		perm &= ~(unsigned)C64_PERM_WRITE;
	if (may_bus)
		return (uint8_t)(C64_PERM_MAY_BUS | ((perm & 7u) << 4));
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
