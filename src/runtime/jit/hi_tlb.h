#ifndef C64_HI_TLB_H
#define C64_HI_TLB_H
#include "runtime/jit/jit.h"

void c64_hi_tlb_reset(c64_jit *j, uint64_t epoch, bool fast_stores);
void c64_hi_tlb_fill(c64_jit *j, const c64_vm *vm, c64_page *p, bool fast_stores, unsigned flags);
void c64_hi_tlb_fill_host(c64_jit *j, const c64_vm *vm, uint64_t page_num, const uint8_t *host_page,
						bool fast_stores, unsigned flags);

static inline c64_hi_tlb_entry *c64_hi_tlb_sync(c64_jit *j, uint64_t epoch, bool fast_stores) {
	if (j->hi_tlb_mapping_epoch != epoch || j->hi_tlb_fast_stores != fast_stores)
		c64_hi_tlb_reset(j, epoch, fast_stores);
	return j->hi_tlb;
}

/* Scalar slow paths can use these permissions even for low addresses and
	when a high-address table could not be allocated. */
static inline unsigned c64_hi_tlb_access(c64_jit *j, const c64_vm *vm, c64_page *p, bool threaded) {
	bool fast = threaded || (j && (j->flags & C64_FAST_STORES));
	if (p->may_bus) {
		unsigned flags = (p->permissions & C64_PERM_READ) ? C64_HI_BUS_READ : 0;
		if (c64_page_needs_backing(vm, p))
			return flags;
		if (fast && (p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
			!c64_page_aliased(p)) {
			flags |= C64_HI_BUS_WRITE;
			c64_page_mark_dirty(p);
		}
		if (flags && !c64_vm_in_aperture(vm, p->number) && j && !j->exact)
			c64_hi_tlb_fill(j, vm, p, fast, flags);
		return flags;
	}
	unsigned flags = (p->permissions & C64_PERM_READ) ? C64_HI_READ : 0;
	/* The shared zero page has no stable translation across first write. */
	if (c64_page_needs_backing(vm, p))
		return flags;
	if (fast && (p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
		!c64_page_aliased(p)) {
		flags |= C64_HI_FAST_WRITE;
		c64_page_mark_dirty(p);
	}
	if (flags && !c64_vm_in_aperture(vm, p->number) && j && !j->exact)
		c64_hi_tlb_fill(j, vm, p, fast, flags);
	return flags;
}
#endif
