#define _GNU_SOURCE
#include "core/abi/isa.h"
#include "core/abi/va.h"
#include "core/host/linux/fault.h"
#include "core/vm/direct_va_internal.h"
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
#include <sys/mman.h>
#include <unistd.h>
#endif

static once_flag hi_win_empty_once = ONCE_FLAG_INIT;
static int64_t hi_win_empty_tab[C64_HI_WIN_SLOTS];
#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
static once_flag hi_win_trap_once = ONCE_FLAG_INIT;
static uint8_t *hi_win_trap_host;

static void hi_win_trap_init(void) {
	size_t total = (size_t)C64_APERTURE_HEAD + (size_t)C64_HI_WIN_SIZE + (size_t)C64_APERTURE_HEAD;
	void *raw = mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw != MAP_FAILED) {
#ifdef MADV_DONTDUMP
		(void)madvise(raw, total, MADV_DONTDUMP);
#endif
		hi_win_trap_host = (uint8_t *)raw + C64_APERTURE_HEAD;
	}
}

static int64_t hi_win_trap_bias(uint64_t slot) {
	call_once(&hi_win_trap_once, hi_win_trap_init);
	uintptr_t base = hi_win_trap_host ? (uintptr_t)hi_win_trap_host
									: (uintptr_t)UINT64_C(0xffffffff80000000);
	return (int64_t)(base - (uintptr_t)(slot << C64_HI_WIN_SHIFT));
}
#else
static int64_t hi_win_trap_bias(uint64_t slot) {
	(void)slot;
	return C64_HI_WIN_UNMAPPED;
}
#endif

static void hi_win_empty_init(void) {
	for (size_t i = 0; i < C64_HI_WIN_SLOTS; ++i)
		hi_win_empty_tab[i] = hi_win_trap_bias((uint64_t)i);
}

const int64_t *c64_hi_win_empty_table(void) {
	call_once(&hi_win_empty_once, hi_win_empty_init);
	return hi_win_empty_tab;
}

#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX

enum { HI_WIN_HEAD = C64_APERTURE_HEAD };

static bool hi_win_vm_eligible(const c64_vm *vm) {
	if (!vm || vm->remote || !vm->direct.mapping)
		return false;
	if (!(vm->direct.flags & C64_GUARD))
		return false;
	/* Wide 42-bit (4 TiB) exact aperture already covers [0, 4 TiB) flatly. */
	if (c64_direct_current_tier(&vm->direct) == C64_AP_WIDE)
		return false;
	return true;
}

static bool hi_win_ensure_table(c64_vm *vm) {
	if (!hi_win_vm_eligible(vm))
		return false;
	if (__atomic_load_n(&vm->hi_win_bias, __ATOMIC_RELAXED))
		return true;
	int64_t *bias = malloc((size_t)C64_HI_WIN_SLOTS * sizeof(*bias));
	uint8_t *index = calloc(C64_HI_WIN_SLOTS, sizeof(*index));
	c64_hi_win_slot *slots = calloc(C64_HI_WIN_MAX, sizeof(*slots));
	if (!bias || !index || !slots) {
		free(bias);
		free(index);
		free(slots);
		return false;
	}
	uint64_t low_slots = c64_vm_aperture(vm) >> C64_HI_WIN_SHIFT;
	if (low_slots > C64_HI_WIN_SLOTS)
		low_slots = C64_HI_WIN_SLOTS;
	int64_t low_bias = (int64_t)vm->direct.bias;
	for (uint64_t i = 0; i < low_slots; ++i)
		bias[i] = low_bias;
	for (uint64_t i = low_slots; i < C64_HI_WIN_SLOTS; ++i)
		bias[i] = hi_win_trap_bias(i);
	vm->hi_win_slots = slots;
	vm->hi_win_index = index;
	vm->hi_win_count = 0;
	__atomic_store_n(&vm->hi_win_bias, bias, __ATOMIC_RELEASE);
	return true;
}

static c64_hi_win_slot *hi_win_find_locked(const c64_vm *vm, uint64_t slot) {
	if (!vm || !vm->hi_win_index || !vm->hi_win_slots || slot >= C64_HI_WIN_SLOTS)
		return nullptr;
	uint8_t idx = vm->hi_win_index[slot];
	if (!idx || idx > vm->hi_win_count)
		return nullptr;
	return &vm->hi_win_slots[idx - 1u];
}

static c64_hi_win_slot *hi_win_ensure_slot(c64_vm *vm, uint64_t slot) {
	if (!hi_win_ensure_table(vm))
		return nullptr;
	uint64_t low_slots = c64_vm_aperture(vm) >> C64_HI_WIN_SHIFT;
	if (slot < low_slots || slot >= C64_HI_WIN_SLOTS)
		return nullptr;
	c64_hi_win_slot *existing = hi_win_find_locked(vm, slot);
	if (existing)
		return existing;
	if (vm->hi_win_count >= C64_HI_WIN_MAX)
		return nullptr;
	size_t total = (size_t)HI_WIN_HEAD + (size_t)C64_HI_WIN_SIZE + (size_t)HI_WIN_HEAD;
	void *raw = mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED)
		return nullptr;
#ifdef MADV_DONTDUMP
	(void)madvise(raw, total, MADV_DONTDUMP);
#endif
	void *perm = mmap(nullptr, (size_t)C64_HI_WIN_PAGES, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (perm == MAP_FAILED) {
		munmap(raw, total);
		return nullptr;
	}
#ifdef MADV_DONTDUMP
	(void)madvise(perm, (size_t)C64_HI_WIN_PAGES, MADV_DONTDUMP);
#endif
	uint8_t *host = (uint8_t *)raw + HI_WIN_HEAD;
	int64_t bias = (int64_t)((uintptr_t)host - (uintptr_t)(slot << C64_HI_WIN_SHIFT));
	if ((bias & 1) != 0) {
		munmap(perm, (size_t)C64_HI_WIN_PAGES);
		munmap(raw, total);
		return nullptr;
	}
	unsigned idx = vm->hi_win_count;
	c64_hi_win_slot *win = &vm->hi_win_slots[idx];
	*win = (c64_hi_win_slot){
		.raw_base = raw,
		.host = host,
		.perm = (uint8_t *)perm,
		.slot = (uint32_t)slot,
	};
	vm->hi_win_count = idx + 1u;
	__atomic_store_n(&vm->hi_win_index[slot], (uint8_t)(idx + 1u), __ATOMIC_RELEASE);
	__atomic_store_n(&vm->hi_win_bias[slot], bias, __ATOMIC_RELEASE);
	return win;
}

static void *hi_win_move_vma_out(void *old_base, size_t run_bytes) {
	void *dst = mmap(nullptr, run_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (dst == MAP_FAILED)
		return MAP_FAILED;
	void *moved = mremap(old_base, run_bytes, run_bytes, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
	if (moved == MAP_FAILED) {
		munmap(dst, run_bytes);
		return MAP_FAILED;
	}
	return moved;
}

static void hi_win_reset_host_pages(c64_hi_win_slot *win, uint64_t page_in_win, size_t pages) {
	if (!win || !pages)
		return;
	if (win->perm)
		memset(win->perm + page_in_win, 0, pages);
	uint8_t *dst = win->host + page_in_win * C64_PAGE_SIZE;
	(void)mmap(dst, pages * C64_PAGE_SIZE, PROT_NONE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}

void c64_hi_win_sync_low(c64_vm *vm) {
	int64_t *bias = vm ? __atomic_load_n(&vm->hi_win_bias, __ATOMIC_RELAXED) : nullptr;
	if (!bias || !vm->direct.mapping)
		return;
	uint64_t low_slots = c64_vm_aperture(vm) >> C64_HI_WIN_SHIFT;
	if (low_slots > C64_HI_WIN_SLOTS)
		low_slots = C64_HI_WIN_SLOTS;
	int64_t low_bias = (int64_t)vm->direct.bias;
	for (uint64_t i = 0; i < low_slots; ++i)
		__atomic_store_n(&bias[i], low_bias, __ATOMIC_RELEASE);
}

void c64_hi_win_prepare(c64_vm *vm) {
	if (!vm || __atomic_load_n(&vm->hi_win_bias, __ATOMIC_ACQUIRE))
		return;
	c64_vm_wrlock(vm);
	(void)hi_win_ensure_table(vm);
	c64_vm_unlock(vm);
}

bool c64_hi_win_covers_range(const c64_vm *vm, uint64_t start, uint64_t end) {
	if (!hi_win_vm_eligible(vm) || end <= start)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (start < ap)
		return false;
	uint64_t slot0 = start >> C64_HI_WIN_SHIFT;
	uint64_t slot1 = (end - 1u) >> C64_HI_WIN_SHIFT;
	return slot0 == slot1 && slot0 < C64_HI_WIN_SLOTS;
}

bool c64_hi_win_map_anon_try(c64_vm *vm, c64_guest_range range, unsigned permissions,
							uint8_t **host_out) {
	if (!hi_win_vm_eligible(vm) || !range.size.value || !c64_direct_perm_borrow_ok(permissions))
		return false;
	uint64_t start = range.start.value;
	uint64_t last = start + range.size.value - 1u;
	uint64_t slot = start >> C64_HI_WIN_SHIFT;
	if (slot != (last >> C64_HI_WIN_SHIFT))
		return false;
	c64_hi_win_slot *win = hi_win_ensure_slot(vm, slot);
	if (!win)
		return false;
	uint64_t off = start - (slot << C64_HI_WIN_SHIFT);
	uint8_t *dst = win->host + off;
	int prot = c64_direct_host_protection(permissions);
	if (mmap(dst, range.size.value, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != dst)
		return false;
	uint8_t pbits = c64_direct_perm_bits(permissions, false, false);
	if (win->perm)
		memset(win->perm + (off / C64_PAGE_SIZE), pbits, range.size.value / C64_PAGE_SIZE);
	if (host_out)
		*host_out = dst;
	return true;
}

bool c64_hi_win_map_private_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset, uint8_t **host_out) {
	if (!hi_win_vm_eligible(vm) || fd < 0 || !range.size.value ||
		offset > (uint64_t)INT64_MAX || !c64_direct_perm_borrow_ok(permissions))
		return false;
	uint64_t start = range.start.value;
	uint64_t last = start + range.size.value - 1u;
	uint64_t slot = start >> C64_HI_WIN_SHIFT;
	if (slot != (last >> C64_HI_WIN_SHIFT))
		return false;
	c64_hi_win_slot *win = hi_win_ensure_slot(vm, slot);
	if (!win)
		return false;
	uint64_t off = start - (slot << C64_HI_WIN_SHIFT);
	uint8_t *dst = win->host + off;
	int prot = c64_direct_host_protection(permissions);
	if (mmap(dst, range.size.value, prot, MAP_PRIVATE | MAP_FIXED, fd, (off_t)offset) != dst)
		return false;
	uint8_t pbits = c64_direct_perm_bits(permissions, false, false);
	if (win->perm)
		memset(win->perm + (off / C64_PAGE_SIZE), pbits, range.size.value / C64_PAGE_SIZE);
	if (host_out)
		*host_out = dst;
	return true;
}

bool c64_hi_win_adopt_anon_try(c64_vm *vm, c64_guest_range range, unsigned permissions,
								void *old_host, uint8_t **host_out) {
	if (!old_host || !hi_win_vm_eligible(vm) || !range.size.value ||
		!c64_direct_perm_borrow_ok(permissions))
		return false;
	uint64_t start = range.start.value;
	uint64_t last = start + range.size.value - 1u;
	uint64_t slot = start >> C64_HI_WIN_SHIFT;
	if (slot != (last >> C64_HI_WIN_SHIFT))
		return false;
	c64_hi_win_slot *win = hi_win_ensure_slot(vm, slot);
	if (!win)
		return false;
	uint64_t off = start - (slot << C64_HI_WIN_SHIFT);
	uint8_t *dst = win->host + off;
	void *moved = mremap(old_host, range.size.value, range.size.value,
						MREMAP_MAYMOVE | MREMAP_FIXED, dst);
	if (moved != dst)
		return false;
	int prot = c64_direct_host_protection(permissions);
	if (prot != (PROT_READ | PROT_WRITE) && mprotect(dst, range.size.value, prot) != 0) {
		hi_win_reset_host_pages(win, off / C64_PAGE_SIZE, range.size.value / C64_PAGE_SIZE);
		return false;
	}
	uint8_t pbits = c64_direct_perm_bits(permissions, false, false);
	if (win->perm)
		memset(win->perm + (off / C64_PAGE_SIZE), pbits, range.size.value / C64_PAGE_SIZE);
	if (host_out)
		*host_out = dst;
	return true;
}

bool c64_hi_win_map_shared_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset) {
	if (!hi_win_vm_eligible(vm) || fd < 0 || !range.size.value)
		return false;
	uint64_t start = range.start.value;
	uint64_t last = start + range.size.value - 1u;
	uint64_t slot = start >> C64_HI_WIN_SHIFT;
	if (slot != (last >> C64_HI_WIN_SHIFT))
		return false;
	c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
	if (!win)
		return false;
	uint64_t off = start - (slot << C64_HI_WIN_SHIFT);
	uint8_t *dst = win->host + off;
	int prot = c64_direct_host_protection(permissions);
	if (mmap(dst, range.size.value, prot, MAP_SHARED | MAP_FIXED, fd, (off_t)offset) != dst)
		return false;
	uint8_t pbits = c64_direct_perm_bits(permissions, false, false);
	if (win->perm)
		memset(win->perm + (off / C64_PAGE_SIZE), pbits, range.size.value / C64_PAGE_SIZE);
	return true;
}

void c64_hi_win_protect(c64_vm *vm, c64_guest_range range, unsigned permissions) {
	if (!vm || !vm->hi_win_index || !range.size.value)
		return;
	uint64_t cur = range.start.value;
	uint64_t end = cur + range.size.value;
	int prot = c64_direct_host_protection(permissions);
	uint8_t pbits = c64_direct_perm_bits(permissions, false, false);
	while (cur < end) {
		uint64_t slot = cur >> C64_HI_WIN_SHIFT;
		uint64_t slot_end = (slot + 1u) << C64_HI_WIN_SHIFT;
		uint64_t next = end < slot_end ? end : slot_end;
		c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
		if (win) {
			uint64_t off = cur - (slot << C64_HI_WIN_SHIFT);
			size_t len = (size_t)(next - cur);
			if (mprotect(win->host + off, len, prot) != 0)
				hi_win_reset_host_pages(win, off / C64_PAGE_SIZE, len / C64_PAGE_SIZE);
			else if (win->perm)
				memset(win->perm + (off / C64_PAGE_SIZE), pbits, len / C64_PAGE_SIZE);
		}
		cur = next;
	}
}

void c64_hi_win_set_perm(c64_vm *vm, uint64_t page_num, uint8_t bits) {
	if (!vm || !vm->hi_win_index)
		return;
	uint64_t slot = (page_num * C64_PAGE_SIZE) >> C64_HI_WIN_SHIFT;
	c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
	if (!win || !win->perm)
		return;
	uint64_t idx = page_num - ((slot << C64_HI_WIN_SHIFT) / C64_PAGE_SIZE);
	__atomic_store_n(&win->perm[idx], bits, __ATOMIC_RELEASE);
}

void c64_hi_win_unmap(c64_vm *vm, c64_guest_range range) {
	if (!vm || !vm->hi_win_index || !range.size.value)
		return;
	uint64_t cur = range.start.value;
	uint64_t end = cur + range.size.value;
	while (cur < end) {
		uint64_t slot = cur >> C64_HI_WIN_SHIFT;
		uint64_t slot_end = (slot + 1u) << C64_HI_WIN_SHIFT;
		uint64_t next = end < slot_end ? end : slot_end;
		c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
		if (win) {
			uint64_t off = cur - (slot << C64_HI_WIN_SHIFT);
			hi_win_reset_host_pages(win, off / C64_PAGE_SIZE, (size_t)((next - cur) / C64_PAGE_SIZE));
		}
		cur = next;
	}
}

bool c64_hi_win_evacuate_borrowed(c64_vm *vm, size_t first, size_t end, bool only_pinned) {
	if (!vm || !vm->hi_win_index || first >= end || end > vm->count)
		return true;
	const uint64_t ap_pages = c64_vm_aperture_pages(vm);
	for (size_t i = first; i < end;) {
		c64_page *p = vm->pages[i];
		if (p->number < ap_pages || !p->direct_borrowed || !p->shared_host ||
			(only_pinned && __atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) <= 1u)) {
			++i;
			continue;
		}
		uint64_t slot = (p->number * C64_PAGE_SIZE) >> C64_HI_WIN_SHIFT;
		c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
		size_t j = i + 1u;
		while (j < end && vm->pages[j]->number >= ap_pages && vm->pages[j]->direct_borrowed &&
				vm->pages[j]->private_file == p->private_file &&
				vm->pages[j]->anon_mmap == p->anon_mmap &&
				vm->pages[j]->permissions == p->permissions &&
				vm->pages[j]->anon_id == p->anon_id &&
				vm->pages[j]->number == p->number + (j - i) &&
				((vm->pages[j]->number * C64_PAGE_SIZE) >> C64_HI_WIN_SHIFT) == slot &&
				vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE &&
				(!only_pinned || __atomic_load_n(&vm->pages[j]->refs, __ATOMIC_ACQUIRE) > 1u))
			++j;
		size_t pages = j - i;
		size_t run_bytes = pages * C64_PAGE_SIZE;
		uint8_t *old_base = p->shared_host;
		if (win && vm->before_direct_unmap)
			vm->before_direct_unmap(vm->before_direct_unmap_ctx, (uintptr_t)old_base,
									(uintptr_t)old_base + run_bytes);
		void *moved = hi_win_move_vma_out(old_base, run_bytes);
		if (moved != MAP_FAILED) {
			(void)mprotect(moved, run_bytes, PROT_READ | PROT_WRITE);
			for (size_t k = 0; k < pages; ++k) {
				c64_page *q = vm->pages[i + k];
				__atomic_store_n(&q->shared_host, (uint8_t *)moved + k * C64_PAGE_SIZE,
								__ATOMIC_RELEASE);
				__atomic_store_n(&q->direct_borrowed, false, __ATOMIC_RELEASE);
			}
		} else {
			void *anon = mmap(nullptr, run_bytes, PROT_READ | PROT_WRITE,
							MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (anon == MAP_FAILED)
				return false;
			for (size_t k = 0; k < pages; ++k) {
				c64_page *q = vm->pages[i + k];
				uint8_t *dst = (uint8_t *)anon + k * C64_PAGE_SIZE;
				if (!c64_host_bus_copy(dst, q->shared_host, C64_PAGE_SIZE, q->shared_host,
										C64_PAGE_SIZE, false, false))
					memset(dst, 0, C64_PAGE_SIZE);
				__atomic_store_n(&q->shared_host, dst, __ATOMIC_RELEASE);
				q->private_file = false;
				q->anon_mmap = true;
				__atomic_store_n(&q->direct_borrowed, false, __ATOMIC_RELEASE);
			}
		}
		if (win) {
			uint64_t off_pages = p->number - ((slot << C64_HI_WIN_SHIFT) / C64_PAGE_SIZE);
			hi_win_reset_host_pages(win, off_pages, pages);
		}
		i = j;
	}
	return true;
}

void c64_hi_win_close(c64_vm *vm, bool preserve) {
	if (!vm)
		return;
	if (preserve && vm->hi_win_count > 0)
		(void)c64_hi_win_evacuate_borrowed(vm, 0, vm->count, false);
	if (vm->hi_win_slots) {
		size_t total = (size_t)HI_WIN_HEAD + (size_t)C64_HI_WIN_SIZE + (size_t)HI_WIN_HEAD;
		for (unsigned i = 0; i < vm->hi_win_count; ++i) {
			c64_hi_win_slot *win = &vm->hi_win_slots[i];
			if (win->perm)
				munmap(win->perm, (size_t)C64_HI_WIN_PAGES);
			if (win->raw_base)
				munmap(win->raw_base, total);
		}
		free(vm->hi_win_slots);
		vm->hi_win_slots = nullptr;
	}
	vm->hi_win_count = 0;
	free(vm->hi_win_index);
	vm->hi_win_index = nullptr;
	int64_t *bias = __atomic_exchange_n(&vm->hi_win_bias, nullptr, __ATOMIC_ACQ_REL);
	free(bias);
}

bool c64_hi_win_madvise_dontneed(c64_vm *vm, c64_guest_range range) {
	if (!vm || !vm->hi_win_index || !range.size.value)
		return false;
	uint64_t start = range.start.value;
	uint64_t last = start + range.size.value - 1u;
	uint64_t slot = start >> C64_HI_WIN_SHIFT;
	if (slot != (last >> C64_HI_WIN_SHIFT))
		return false;
	c64_hi_win_slot *win = hi_win_find_locked(vm, slot);
	if (!win)
		return false;
	uint64_t off = start - (slot << C64_HI_WIN_SHIFT);
	return madvise(win->host + off, range.size.value, MADV_DONTNEED) == 0;
}

bool c64_hi_win_lookup_slot(const c64_vm *vm, uint64_t slot, uint8_t **host_out,
							const uint8_t **perm_out) {
	if (!vm || slot >= C64_HI_WIN_SLOTS)
		return false;
	const int64_t *bias_tab = __atomic_load_n(&vm->hi_win_bias, __ATOMIC_ACQUIRE);
	if (!bias_tab)
		return false;
	int64_t bias = __atomic_load_n(&bias_tab[slot], __ATOMIC_ACQUIRE);
	if ((bias & 1) != 0)
		return false;
	const uint8_t *index = vm->hi_win_index;
	const c64_hi_win_slot *slots = vm->hi_win_slots;
	if (!index || !slots)
		return false;
	uint8_t idx = __atomic_load_n(&index[slot], __ATOMIC_ACQUIRE);
	if (!idx)
		return false;
	const c64_hi_win_slot *win = &slots[idx - 1u];
	if (host_out)
		*host_out = win->host;
	if (perm_out)
		*perm_out = win->perm;
	return win->host != nullptr && win->perm != nullptr;
}
#else
void c64_hi_win_sync_low(c64_vm *vm) { (void)vm; }
void c64_hi_win_prepare(c64_vm *vm) { (void)vm; }
bool c64_hi_win_covers_range(const c64_vm *vm, uint64_t start, uint64_t end) {
	(void)vm; (void)start; (void)end;
	return false;
}
bool c64_hi_win_map_anon_try(c64_vm *vm, c64_guest_range range, unsigned permissions,
							uint8_t **host_out) {
	(void)vm; (void)range; (void)permissions; (void)host_out;
	return false;
}
bool c64_hi_win_map_private_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset, uint8_t **host_out) {
	(void)vm; (void)range; (void)permissions; (void)fd; (void)offset; (void)host_out;
	return false;
}
bool c64_hi_win_adopt_anon_try(c64_vm *vm, c64_guest_range range, unsigned permissions,
								void *old_host, uint8_t **host_out) {
	(void)vm; (void)range; (void)permissions; (void)old_host; (void)host_out;
	return false;
}
bool c64_hi_win_map_shared_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset) {
	(void)vm; (void)range; (void)permissions; (void)fd; (void)offset;
	return false;
}
void c64_hi_win_protect(c64_vm *vm, c64_guest_range range, unsigned permissions) {
	(void)vm; (void)range; (void)permissions;
}
void c64_hi_win_set_perm(c64_vm *vm, uint64_t page_num, uint8_t bits) {
	(void)vm; (void)page_num; (void)bits;
}
void c64_hi_win_unmap(c64_vm *vm, c64_guest_range range) { (void)vm; (void)range; }
bool c64_hi_win_evacuate_borrowed(c64_vm *vm, size_t first, size_t end, bool only_pinned) {
	(void)vm; (void)first; (void)end; (void)only_pinned;
	return true;
}
void c64_hi_win_close(c64_vm *vm, bool preserve) { (void)vm; (void)preserve; }
bool c64_hi_win_madvise_dontneed(c64_vm *vm, c64_guest_range range) {
	(void)vm; (void)range;
	return false;
}
bool c64_hi_win_lookup_slot(const c64_vm *vm, uint64_t slot, uint8_t **host_out,
							const uint8_t **perm_out) {
	(void)vm; (void)slot; (void)host_out; (void)perm_out;
	return false;
}
#endif
