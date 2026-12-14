#include "os/darwin/libsystem.h"
#include <stdlib.h>
#include <string.h>

/* ---- Guest Heap Allocator ---- */

static size_t heap_bin_index(uint64_t size) {
	uint64_t cap = 16u;
	for (size_t i = 0; i < C64_DARWIN_HEAP_BINS; ++i) {
		if (size <= cap)
			return i;
		cap <<= 1;
	}
	return C64_DARWIN_HEAP_BINS;
}

static uint64_t heap_bin_size(size_t bin) {
	return UINT64_C(16) << bin;
}

static size_t heap_hash(uint64_t addr, size_t mask) {
	uint64_t h = addr >> 4;
	h ^= h >> 17;
	h *= UINT64_C(0xbf58476d1ce4e5b9);
	h ^= h >> 31;
	return (size_t)(h & mask);
}

static bool heap_table_grow(c64_darwin_heap *h) {
	size_t new_cap = h->table_cap ? h->table_cap * 2u : 256u;
	c64_darwin_alloc *nt = calloc(new_cap, sizeof(*nt));
	if (!nt)
		return false;
	size_t mask = new_cap - 1u;
	for (size_t i = 0; i < h->table_cap; ++i) {
		if (h->table[i].state != 1u)
			continue;
		size_t pos = heap_hash(h->table[i].addr, mask);
		while (nt[pos].state == 1u)
			pos = (pos + 1u) & mask;
		nt[pos] = h->table[i];
	}
	free(h->table);
	h->table = nt;
	h->table_cap = new_cap;
	h->table_used = h->table_len;
	return true;
}

static c64_darwin_alloc *heap_find(const c64_darwin_heap *h, uint64_t addr) {
	if (!h->table_cap || !addr)
		return nullptr;
	size_t mask = h->table_cap - 1u;
	size_t pos = heap_hash(addr, mask);
	for (size_t i = 0; i < h->table_cap; ++i) {
		c64_darwin_alloc *e = &h->table[pos];
		if (e->state == 0u)
			return nullptr;
		if (e->state == 1u && e->addr == addr)
			return e;
		pos = (pos + 1u) & mask;
	}
	return nullptr;
}

static bool heap_insert(c64_darwin_heap *h, uint64_t addr, uint64_t size, uint8_t bin) {
	if (h->table_cap == 0 || (h->table_used + 1u) * 10u >= h->table_cap * 7u) {
		if (!heap_table_grow(h))
			return false;
	}
	size_t mask = h->table_cap - 1u;
	size_t pos = heap_hash(addr, mask);
	size_t first_tomb = h->table_cap;
	for (;;) {
		c64_darwin_alloc *e = &h->table[pos];
		if (e->state == 0u) {
			if (first_tomb != h->table_cap) {
				e = &h->table[first_tomb];
			} else {
				++h->table_used;
			}
			*e = (c64_darwin_alloc){.addr = addr, .size = size, .bin = bin, .state = 1u};
			++h->table_len;
			return true;
		}
		if (e->state == 2u && first_tomb == h->table_cap)
			first_tomb = pos;
		pos = (pos + 1u) & mask;
	}
}

static bool heap_ensure_mapped(c64_darwin_process *p, uint64_t need_end) {
	c64_darwin_heap *h = &p->heap;
	if (need_end <= h->mapped_end)
		return true;
	uint64_t chunk = (need_end - h->mapped_end + 262144u - 1u) & ~UINT64_C(262143);
	if (chunk < 262144u)
		chunk = 262144u;
	if (c64_darwin_vm_map(p->vm, h->mapped_end, chunk, C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
		return false;
	h->mapped_end += chunk;
	return true;
}

static bool heap_zero_guest(c64_vm *vm, uint64_t addr, uint64_t size) {
	static const uint8_t zeros[4096] = {0};
	uint64_t off = 0;
	while (off < size) {
		size_t n = (size - off) > sizeof(zeros) ? sizeof(zeros) : (size_t)(size - off);
		if (c64_vm_write(vm, addr + off, zeros, n, nullptr) != C64_OK)
			return false;
		off += n;
	}
	return true;
}

uint64_t c64_darwin_heap_alloc(c64_darwin_process *p, uint64_t size, bool zero) {
	if (size == 0)
		size = 16u;
	c64_darwin_heap *h = &p->heap;
	size_t bin = heap_bin_index(size);
	uint64_t addr = 0;
	uint64_t alloc_size = size;
	if (bin < C64_DARWIN_HEAP_BINS) {
		alloc_size = heap_bin_size(bin);
		c64_darwin_freelist *fl = &h->bins[bin];
		if (fl->len > 0) {
			addr = fl->items[--fl->len];
			if (zero && !heap_zero_guest(p->vm, addr, alloc_size))
				return 0;
		} else {
			uint64_t aligned = (h->bump_cur + 15u) & ~UINT64_C(15);
			if (!heap_ensure_mapped(p, aligned + alloc_size))
				return 0;
			addr = aligned;
			h->bump_cur = aligned + alloc_size;
		}
	} else {
		uint64_t page_sz = (size + C64_DARWIN_PAGE_SIZE - 1u) &
							~(uint64_t)(C64_DARWIN_PAGE_SIZE - 1u);
		if (page_sz < size)
			return 0;
		addr = h->large_cur;
		if (c64_darwin_vm_map(p->vm, addr, page_sz, C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
			return 0;
		h->large_cur += page_sz + C64_DARWIN_PAGE_SIZE;
		alloc_size = page_sz;
	}
	if (!heap_insert(h, addr, alloc_size, (uint8_t)bin))
		return 0;
	return addr;
}

uint64_t c64_darwin_heap_size(const c64_darwin_process *p, uint64_t ptr) {
	c64_darwin_alloc *e = heap_find(&p->heap, ptr);
	return e ? e->size : 0u;
}

void c64_darwin_heap_free(c64_darwin_process *p, uint64_t ptr) {
	if (!ptr)
		return;
	c64_darwin_heap *h = &p->heap;
	c64_darwin_alloc *e = heap_find(h, ptr);
	if (!e)
		return;
	uint64_t sz = e->size;
	uint8_t bin = e->bin;
	e->state = 2u;
	--h->table_len;
	if (bin < C64_DARWIN_HEAP_BINS) {
		c64_darwin_freelist *fl = &h->bins[bin];
		if (fl->len == fl->cap) {
			size_t nc = fl->cap ? fl->cap * 2u : 64u;
			uint64_t *ni = realloc(fl->items, nc * sizeof(*ni));
			if (!ni)
				return;
			fl->items = ni;
			fl->cap = nc;
		}
		fl->items[fl->len++] = ptr;
	} else {
		(void)c64_darwin_vm_unmap(p->vm, ptr, sz);
	}
}

uint64_t c64_darwin_heap_realloc(c64_darwin_process *p, uint64_t ptr, uint64_t size) {
	if (!ptr)
		return c64_darwin_heap_alloc(p, size, false);
	if (size == 0) {
		c64_darwin_heap_free(p, ptr);
		return 0u;
	}
	c64_darwin_alloc *e = heap_find(&p->heap, ptr);
	if (!e)
		return c64_darwin_heap_alloc(p, size, false);
	if (size <= e->size)
		return ptr;
	uint64_t old_sz = e->size;
	uint64_t np = c64_darwin_heap_alloc(p, size, false);
	if (!np)
		return 0u;
	uint8_t tmp[4096];
	uint64_t off = 0;
	while (off < old_sz) {
		size_t n = (old_sz - off) > sizeof(tmp) ? sizeof(tmp) : (size_t)(old_sz - off);
		if (c64_vm_read(p->vm, ptr + off, tmp, n, nullptr) == C64_OK)
			(void)c64_vm_write(p->vm, np + off, tmp, n, nullptr);
		off += n;
	}
	c64_darwin_heap_free(p, ptr);
	return np;
}

uint64_t c64_darwin_guest_strdup(c64_darwin_process *p, const char *s) {
	if (!s)
		return 0u;
	size_t n = strlen(s) + 1u;
	uint64_t va = c64_darwin_heap_alloc(p, n, false);
	if (!va)
		return 0u;
	if (c64_vm_write(p->vm, va, s, n, nullptr) != C64_OK) {
		c64_darwin_heap_free(p, va);
		return 0u;
	}
	return va;
}
