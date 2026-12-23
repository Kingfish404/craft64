#include "core/vm/vm.h"

typedef struct {
	uint64_t vm_id;
	uint64_t epoch;
	uint64_t number;
	c64_page *page;
} c64_local_tlb_entry;

enum { C64_LOCAL_TLB_SIZE = 2048 };
static thread_local c64_local_tlb_entry local_tlb[C64_LOCAL_TLB_SIZE];

/* Callers either hold the VM lock or the desktop execution gate, so the page
	array is stable here. Under Direct-VA, JIT generated code never reads
	vm->tlb[64], so each thread keeps a private 2048-entry (64 KiB) direct-mapped
	cache keyed by (vm->id, mapping_epoch, page_number) with zero cross-thread
	traffic. In portable mode, guest threads share vm->tlb[64] so generated
	portable code can hit directly. A refill invalidates the epoch, stores the
	page and then publishes the epoch with release order. Pages are freed only
	while the execution gate is held exclusively and the epoch advances at the
	same time. */
c64_page *c64_translate_page(c64_vm *vm, uint64_t number) {
	if (vm->direct.mapping) {
		uint64_t epoch = vm->page_free_epoch;
		c64_local_tlb_entry *slot = &local_tlb[(number ^ (number >> 11)) & (C64_LOCAL_TLB_SIZE - 1)];
		if (slot->number == number && slot->epoch == epoch && slot->vm_id == vm->id)
			return slot->page;
		size_t index = c64_page_position(vm, number);
		c64_page *page = index < vm->count ? vm->pages[index] : nullptr;
		if (page && page->number != number)
			page = nullptr;
		if (page) {
			slot->vm_id = vm->id;
			slot->epoch = epoch;
			slot->number = number;
			slot->page = page;
		}
		return page;
	}
	uint64_t epoch = vm->mapping_epoch;
	c64_tlb_entry *entry = &vm->tlb[number % (sizeof(vm->tlb) / sizeof(vm->tlb[0]))];
	if (__atomic_load_n(&entry->epoch, __ATOMIC_ACQUIRE) == epoch) {
		c64_page *cached = __atomic_load_n(&entry->page, __ATOMIC_RELAXED);
		if (cached && cached->number == number)
			return cached;
	}
	size_t index = c64_page_position(vm, number);
	c64_page *page = index < vm->count ? vm->pages[index] : nullptr;
	if (page && page->number != number)
		page = nullptr;
	/* Portable hits address the inline bytes directly and can write without
		calling c64_vm_write. A slim descriptor never has inline bytes. */
	if (!page || (!page->direct_only && !page->shared_host)) {
		if (page && (page->permissions & C64_PERM_WRITE))
			c64_page_mark_dirty(page);
		__atomic_store_n(&entry->epoch, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&entry->page, page, __ATOMIC_RELEASE);
		__atomic_store_n(&entry->epoch, epoch, __ATOMIC_RELEASE);
	}
	return page;
}
