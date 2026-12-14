#include "craft64/darwin.h"
#include "core/base/checked.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include <string.h>
#include <unistd.h>

static bool darwin_aligned(uint64_t addr, uint64_t size) {
	return size != 0 && (addr % C64_DARWIN_PAGE_SIZE) == 0 &&
		(size % C64_DARWIN_PAGE_SIZE) == 0;
}

c64_status c64_darwin_vm_map(c64_vm *vm, uint64_t addr, uint64_t size, unsigned permissions) {
	if (!vm || !darwin_aligned(addr, size))
		return C64_ERR_ALIGNMENT;
	return c64_vm_map(vm, (c64_guest_range){{addr}, {size}}, permissions);
}

c64_status c64_darwin_vm_protect(c64_vm *vm, uint64_t addr, uint64_t size, unsigned permissions) {
	if (!vm || !darwin_aligned(addr, size))
		return C64_ERR_ALIGNMENT;
	return c64_vm_protect(vm, (c64_guest_range){{addr}, {size}}, permissions);
}

c64_status c64_darwin_vm_unmap(c64_vm *vm, uint64_t addr, uint64_t size) {
	if (!vm || !darwin_aligned(addr, size))
		return C64_ERR_ALIGNMENT;
	return c64_vm_unmap(vm, (c64_guest_range){{addr}, {size}});
}

/* Populate standard Apple Silicon read-only commpage fields at 0x0000000fffffc000.
	Offsets match XNU arm64/commpage.h (version 14+, 16 KiB logical page shift). */
c64_status c64_darwin_map_commpage(c64_vm *vm) {
	if (!vm)
		return C64_ERR_ARGUMENT;
	c64_vm *staged = nullptr;
	c64_status st = c64_vm_create(48, &staged);
	if (st != C64_OK)
		return st;
	c64_guest_range r = {{C64_DARWIN_COMMPAGE}, {C64_DARWIN_PAGE_SIZE}};
	st = c64_vm_map(staged, r, C64_PERM_READ | C64_PERM_WRITE);
	if (st == C64_OK) {
		uint8_t page[4096] = {0};
		long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
		if (ncpu < 1)
			ncpu = 1;
		if (ncpu > 255)
			ncpu = 255;
		memcpy(page + 0x00, "commpage 64-bit", 15);
		c64_store_le16(page + 0x1e, 14);                      /* _COMM_PAGE_VERSION */
		c64_store_le32(page + 0x20, 0x0000003fu);             /* CPU_CAPABILITIES */
		page[0x22] = (uint8_t)ncpu;                           /* _COMM_PAGE_NCPUS */
		page[0x25] = 14;                                      /* _COMM_PAGE_USER_PAGE_SHIFT_64 */
		page[0x26] = 64;                                      /* _COMM_PAGE_CACHE_LINESIZE */
		c64_store_le16(page + 0x28, (uint16_t)ncpu);          /* _COMM_PAGE_PHYSICAL_CPUS */
		c64_store_le16(page + 0x2a, (uint16_t)ncpu);          /* _COMM_PAGE_LOGICAL_CPUS */
		c64_store_le64(page + 0x38, UINT64_C(4) << 30);       /* _COMM_PAGE_MEMORY_SIZE */
		c64_store_le64(page + 0x48, UINT64_C(0x0000003f));    /* CPU_CAPABILITIES64 */
		c64_store_le32(page + 0x58, C64_DARWIN_PAGE_SIZE);    /* _COMM_PAGE_PAGE_SIZE */
		c64_store_le32(page + 0x70, 1u);                      /* timebase numer */
		c64_store_le32(page + 0x74, 1u);                      /* timebase denom */
		st = c64_vm_write(staged, C64_DARWIN_COMMPAGE, page, sizeof(page), nullptr);
	}
	if (st == C64_OK)
		st = c64_vm_protect(staged, r, C64_PERM_READ);
	if (st == C64_OK)
		st = c64_vm_install(vm, staged, true);
	c64_vm_destroy(staged);
	return st;
}
