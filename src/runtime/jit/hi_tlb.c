#include "runtime/jit/hi_tlb.h"
#include <stdlib.h>
#include <string.h>

/* Each bit covers 1 KiB on RV64. Never touch empty groups on a remap. */
enum { GROUP = C64_HI_TLB_SIZE / 64 };
static_assert(GROUP * 64 == C64_HI_TLB_SIZE);

void c64_hi_tlb_reset(c64_jit *j, uint64_t epoch, bool fast_stores) {
	uint64_t dirty = j->hi_tlb_dirty;
	while (dirty) {
		unsigned group = (unsigned)__builtin_ctzll(dirty);
		memset(j->hi_tlb + group * GROUP, 0, GROUP * sizeof(*j->hi_tlb));
		dirty &= dirty - 1;
	}
	j->hi_tlb_dirty = 0;
	j->hi_tlb_mapping_epoch = epoch;
	j->hi_tlb_fast_stores = fast_stores;
}

void c64_hi_tlb_fill_host(c64_jit *j, const c64_vm *vm, uint64_t page_num, const uint8_t *host_page,
						bool fast_stores, unsigned flags) {
	c64_hi_tlb_sync(j, vm->hi_tlb_epoch, fast_stores);
	if (!j->hi_tlb) {
		j->hi_tlb = calloc(C64_HI_TLB_SIZE, sizeof(*j->hi_tlb));
		if (!j->hi_tlb)
			return;
	}
	unsigned slot = (unsigned)(page_num & (C64_HI_TLB_SIZE - 1u));
	c64_hi_tlb_entry *entry = &j->hi_tlb[slot];
	entry->tag = (page_num << C64_HI_TAG_SHIFT) | flags;
	entry->host = (uintptr_t)host_page - (uintptr_t)(page_num * C64_PAGE_SIZE);
	j->hi_tlb_dirty |= UINT64_C(1) << (slot / GROUP);
}

void c64_hi_tlb_fill(c64_jit *j, const c64_vm *vm, c64_page *p, bool fast_stores, unsigned flags) {
	c64_hi_tlb_fill_host(j, vm, p->number, c64_page_data(vm, p), fast_stores, flags);
}
