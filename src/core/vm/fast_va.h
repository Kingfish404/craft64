#ifndef C64_VM_FAST_VA_H
#define C64_VM_FAST_VA_H

#include "core/vm/layout.h"

void c64_direct_open(c64_vm *vm, c64_va_mode mode);
void c64_direct_close(c64_vm *vm, bool preserve);
void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_nozero(c64_vm *vm, c64_guest_range range, unsigned permissions);
void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_map_private(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset);
void c64_direct_zero(c64_vm *vm, c64_guest_range range);

static inline uint8_t c64_direct_perm_bits(unsigned perm, bool aliased) {
	if (!(perm & C64_PERM_READ))
		return 0;
	if (aliased)
		perm &= ~(unsigned)C64_PERM_WRITE;
	return (uint8_t)perm;
}

static inline bool c64_in_aperture(uint64_t page_number) {
	return page_number < C64_APERTURE / C64_PAGE_SIZE;
}

#endif
