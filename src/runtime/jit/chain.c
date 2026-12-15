#include "runtime/jit/arena.h"
#include "runtime/jit/jit.h"
#include "runtime/jit/shared_rx.h"
#include <string.h>
#include <stdlib.h>

static size_t bucket_lower_bound(const c64_jit *j, uintptr_t start) {
	size_t lo = 0, hi = j->bucket_count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (j->buckets[mid].start < start)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static size_t find_arena_bucket(const c64_jit *j, uintptr_t pc) {
	size_t lo = 0, hi = j->bucket_count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (j->buckets[mid].start <= pc)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo > 0) {
		const c64_host_bucket *bk = &j->buckets[lo - 1];
		if (bk->limit && pc >= bk->start && pc < bk->limit)
			return lo - 1;
	}
	return SIZE_MAX;
}

static size_t block_index(const c64_jit *j, const c64_host_bucket *bk, uintptr_t base) {
	size_t lo = 0, hi = bk->count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if ((uintptr_t)c64_jit_bucket_block(j, bk->block_slots[mid])->rx.base < base)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static const c64_fault_map *lookup_fault_in_bucket(const c64_jit *j, const c64_host_bucket *bk,
													uintptr_t pc) {
	size_t i = block_index(j, bk, pc + 1);
	if (!i)
		return nullptr;
	const c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i - 1]);
	return pc - (uintptr_t)b->rx.base < b->rx.size ? &b->faults : nullptr;
}

const c64_fault_map *c64_chain_fault_map(const c64_jit *j, uintptr_t pc) {
	if (pc == UINTPTR_MAX)
		return nullptr;
	size_t bi = find_arena_bucket(j, pc);
	if (bi != SIZE_MAX) {
		const c64_fault_map *m = lookup_fault_in_bucket(j, &j->buckets[bi], pc);
		if (m)
			return m;
	}
	if (j->bucket_count && j->buckets[0].start == 0) {
		const c64_fault_map *m = lookup_fault_in_bucket(j, &j->buckets[0], pc);
		if (m)
			return m;
	}
	return c64_shared_rx_fault_map(j->shared, pc);
}

static void remove_bucket(c64_jit *j, size_t bi) {
	free(j->buckets[bi].block_slots);
	memmove(j->buckets + bi, j->buckets + bi + 1,
			(j->bucket_count - bi - 1) * sizeof(*j->buckets));
	--j->bucket_count;
}

static inline void bucket_track_page(c64_host_bucket *bk, uint64_t pg) {
	if (pg < C64_APERTURE / C64_PAGE_SIZE) {
		if (pg < bk->low_min_page)
			bk->low_min_page = pg;
		if (pg > bk->low_max_page)
			bk->low_max_page = pg;
	} else {
		if (pg < bk->hi_min_page)
			bk->hi_min_page = pg;
		if (pg > bk->hi_max_page)
			bk->hi_max_page = pg;
	}
	unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
	unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
	bk->page_bloom[b1 >> 6] |= UINT64_C(1) << (b1 & 63u);
	bk->page_bloom[b2 >> 6] |= UINT64_C(1) << (b2 & 63u);
}

static inline bool bucket_overlaps(const c64_host_bucket *bk, uint64_t first, uint64_t last) {
	const uint64_t ap_pages = C64_APERTURE / C64_PAGE_SIZE;
	return (first < ap_pages && bk->low_min_page <= bk->low_max_page &&
			bk->low_max_page >= first && bk->low_min_page <= last) ||
			(last >= ap_pages && bk->hi_min_page <= bk->hi_max_page &&
			bk->hi_max_page >= first && bk->hi_min_page <= last);
}

static inline bool bucket_maybe_has_range(const c64_host_bucket *bk, uint64_t first, uint64_t last) {
	if (!bucket_overlaps(bk, first, last))
		return false;
	if (last - first <= 8) {
		for (uint64_t pg = first; pg <= last; ++pg) {
			unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
			unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
			if ((bk->page_bloom[b1 >> 6] & (UINT64_C(1) << (b1 & 63u))) &&
				(bk->page_bloom[b2 >> 6] & (UINT64_C(1) << (b2 & 63u))))
				return true;
		}
		return false;
	}
	return true;
}

static c64_host_bucket *ensure_bucket(c64_jit *j, uintptr_t start, uintptr_t limit) {
	size_t bi = bucket_lower_bound(j, start);
	if (bi < j->bucket_count && j->buckets[bi].start == start)
		return &j->buckets[bi];
	if (j->bucket_count == j->bucket_cap) {
		size_t next = j->bucket_cap ? j->bucket_cap * 2 : 16;
		c64_host_bucket *grown = realloc(j->buckets, next * sizeof(*grown));
		if (!grown)
			return nullptr;
		j->buckets = grown;
		j->bucket_cap = next;
	}
	memmove(j->buckets + bi + 1, j->buckets + bi,
			(j->bucket_count - bi) * sizeof(*j->buckets));
	j->buckets[bi] = (c64_host_bucket){.start = start,
										.limit = limit,
										.low_min_page = UINT64_MAX,
										.low_max_page = 0,
										.hi_min_page = UINT64_MAX,
										.hi_max_page = 0};
	++j->bucket_count;
	return &j->buckets[bi];
}

static bool bucket_insert(const c64_jit *j, c64_host_bucket *bk, c64_jit_block *b) {
	uintptr_t base = (uintptr_t)b->rx.base;
	uint64_t pg = b->key.pc.value / C64_PAGE_SIZE;
	uint32_t bslot = c64_jit_block_slot(j, b);
	if (bk->count) {
		c64_jit_block *last = c64_jit_bucket_block(j, bk->block_slots[bk->count - 1]);
		if (last == b)
			return false;
		if ((uintptr_t)last->rx.base < base) {
			if (bk->count == bk->capacity) {
				size_t next = bk->capacity ? bk->capacity * 2 : 64;
				uint32_t *grown = realloc(bk->block_slots, next * sizeof(*grown));
				if (!grown)
					return false;
				bk->block_slots = grown;
				bk->capacity = next;
			}
			bk->block_slots[bk->count++] = bslot;
			bucket_track_page(bk, pg);
			if (b->page2_delta)
				bucket_track_page(bk, (uint64_t)((int64_t)pg + b->page2_delta));
			return true;
		}
	}
	size_t i = block_index(j, bk, base);
	if (i < bk->count && bk->block_slots[i] == bslot)
		return false;
	if (bk->count == bk->capacity) {
		size_t next = bk->capacity ? bk->capacity * 2 : 64;
		uint32_t *grown = realloc(bk->block_slots, next * sizeof(*grown));
		if (!grown)
			return false;
		bk->block_slots = grown;
		bk->capacity = next;
	}
	memmove(bk->block_slots + i + 1, bk->block_slots + i,
			(bk->count - i) * sizeof(*bk->block_slots));
	bk->block_slots[i] = bslot;
	++bk->count;
	bucket_track_page(bk, pg);
	if (b->page2_delta)
		bucket_track_page(bk, (uint64_t)((int64_t)pg + b->page2_delta));
	return true;
}

void c64_chain_destroy(c64_jit *j) {
	if (!j)
		return;
	for (size_t bi = 0; bi < j->bucket_count; ++bi)
		free(j->buckets[bi].block_slots);
	free(j->buckets);
	j->buckets = nullptr;
	j->bucket_count = 0;
	j->bucket_cap = 0;
	j->host_count = 0;
	j->pic_head = 0;
	j->pic_log_len = 0;
}

static void clear_pics(c64_jit *j) {
	uint64_t n = j->pic_log_len;
	if (!n)
		return;
	if (n <= C64_PIC_LOG_CAP && j->pic_log) {
		for (uint64_t i = 0; i < n; ++i) {
			j->pic_log[i]->count = 0;
			j->pic_log[i]->pc = 1;
			j->pic_log[i]->miss = (void *)(uintptr_t)1;
		}
	} else {
		for (uint32_t ref = j->pic_head; ref;) {
			c64_bound_link *l = c64_jit_link_ptr(j, ref);
			ref = l->next_ref;
			l->count = 0;
			l->pc = 1;
			l->miss = (void *)(uintptr_t)1;
		}
	}
	j->pic_log_len = 0;
}
static size_t slot(uint64_t pc) {
	return rv_chain_slot(pc);
}

static_assert(RV_CHAIN_TABLE_BYTES == (size_t)RV_CHAIN_PAGE_WORDS * 64u * 4096u);
static inline bool table_page_live(const c64_jit *j, size_t idx) {
	size_t pg = (idx * sizeof(c64_chain_entry)) >> 12;
	return (j->table_pages[pg >> 6] & (UINT64_C(1) << (pg & 63u))) != 0;
}
static inline void table_page_mark(c64_jit *j, size_t idx) {
	size_t pg = (idx * sizeof(c64_chain_entry)) >> 12;
	j->table_pages[pg >> 6] |= UINT64_C(1) << (pg & 63u);
}
static inline size_t table_find_index(const c64_jit *j, uint64_t pc) {
	size_t idx = slot(pc);
	if (!table_page_live(j, idx))
		return SIZE_MAX;
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w) {
		const c64_chain_entry *ce = &j->table[idx + w];
		if (ce->entry && ce->pc == pc)
			return idx + w;
	}
	return SIZE_MAX;
}
static inline void table_insert(c64_jit *j, uint64_t pc, void *entry, uint8_t count,
								bool kills_flags) {
	size_t idx = slot(pc);
	table_page_mark(j, idx);
	c64_chain_entry *set = &j->table[idx];
	c64_chain_meta *meta = rv_chain_meta(j->table) + idx;
	c64_chain_entry ce = {.pc = pc, .entry = entry};
	c64_chain_meta cm = {.count = count, .kills_flags = kills_flags ? 1u : 0u};
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w) {
		if (set[w].pc == pc || !set[w].entry) {
			set[w] = ce;
			meta[w] = cm;
			return;
		}
	}
	for (unsigned w = RV_CHAIN_WAYS - 1u; w > 0; --w) {
		set[w] = set[w - 1u];
		meta[w] = meta[w - 1u];
	}
	set[0] = ce;
	meta[0] = cm;
}
static inline void table_clear_entry(c64_jit *j, uint64_t pc, const void *base) {
	size_t idx = slot(pc);
	if (!table_page_live(j, idx))
		return;
	c64_chain_meta *meta = rv_chain_meta(j->table) + idx;
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w)
		if (j->table[idx + w].entry == base) {
			j->table[idx + w] = (c64_chain_entry){0};
			meta[w] = (c64_chain_meta){0};
		}
}

static unsigned bucket(const c64_jit *j, uint64_t pc) {
	return (unsigned)((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) &
			(j->set_count * C64_INCOMING_SCALE - 1u);
}

static void link_insert_bucket(c64_jit *j, unsigned bi, c64_bound_link *l) {
	if (l->arena_id == C64_LINK_NO_ARENA)
		return;
	uint32_t ref = c64_jit_link_ref(j, l);
	uint32_t old = j->incoming[bi];
	l->prev_ref = C64_LINK_PREV_HEAD | bi;
	l->next_ref = old;
	if (old)
		c64_jit_link_ptr(j, old)->prev_ref = ref;
	j->incoming[bi] = ref;
}

static void link_insert_pic(c64_jit *j, c64_bound_link *l) {
	if (l->arena_id == C64_LINK_NO_ARENA)
		return;
	uint32_t ref = c64_jit_link_ref(j, l);
	uint32_t old = j->pic_head;
	l->prev_ref = C64_LINK_PREV_PIC;
	l->next_ref = old;
	if (old)
		c64_jit_link_ptr(j, old)->prev_ref = ref;
	j->pic_head = ref;
}

static void link_unlink(c64_jit *j, c64_bound_link *l) {
	if (!l->prev_ref)
		return;
	if (l->prev_ref == C64_LINK_PREV_PIC)
		j->pic_head = l->next_ref;
	else if (l->prev_ref & C64_LINK_PREV_HEAD)
		j->incoming[l->prev_ref & ~C64_LINK_PREV_HEAD] = l->next_ref;
	else
		c64_jit_link_ptr(j, l->prev_ref)->next_ref = l->next_ref;
	if (l->next_ref)
		c64_jit_link_ptr(j, l->next_ref)->prev_ref = l->prev_ref;
	l->prev_ref = 0;
	l->next_ref = 0;
}

static void refresh(c64_jit *j, uint64_t pc, const c64_jit_block *b) {
	for (uint32_t ref = j->incoming[bucket(j, pc)]; ref;) {
		c64_bound_link *l = c64_jit_link_ptr(j, ref);
		ref = l->next_ref;
		if (l->pc != pc)
			continue;
		bool valid = b && (!l->fixed_entry || l->fixed_entry == b->rx.base);
		l->count = valid ? b->key.count : UINT64_MAX;
		l->entry = valid ? b->rx.base : l->miss;
		if (l->meta & C64_LINK_HAS_RW)
			c64_link_patch(j, l,
							(valid && (!(l->meta & C64_LINK_NEEDS_FLAGS) || b->kills_flags))
								? b->rx.base
								: nullptr);
	}
}

static void unlink_block(c64_jit *j, const c64_jit_block *b) {
	bool active = b->key.mapping_epoch >= j->rebind_epoch;
	if (b != &j->prefix && active)
		refresh(j, b->key.pc.value, nullptr);
	if (b->incoming_epoch == (uint32_t)j->incoming_epoch) {
		for (unsigned k = 0; k < b->rx.link_count; ++k)
			link_unlink(j, &b->rx.links[k]);
	}
	if (active)
		table_clear_entry(j, b->key.pc.value, b->rx.base);
}

/* A slab occupies one contiguous address range within its arena bucket. Retire
	all its direct-linked members together and compact only that bucket. */
size_t c64_chain_discard_slab(c64_jit *j, c64_jit_block *b) {
	if (!b->rx.base) {
		c64_jit_clear_slot(j, b);
		return 0;
	}
	if (b->shared) {
		unlink_block(j, b);
		c64_jit_clear_slot(j, b);
		return 0;
	}
	clear_pics(j);
	uintptr_t start = 0, limit = 0;
	if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
		start = 0;
		limit = 0;
	}
	size_t bi = bucket_lower_bound(j, start);
	if (bi >= j->bucket_count || j->buckets[bi].start != start) {
		unlink_block(j, b);
		c64_fault_map_destroy(&b->faults);
		c64_unpublish(&b->rx);
		c64_jit_clear_slot(j, b);
		return 0;
	}
	c64_host_bucket *bk = &j->buckets[bi];
	c64_rx_slab *slab = b->rx.slab;
	size_t first = block_index(j, bk, slab ? c64_slab_base(slab) : (uintptr_t)b->rx.base);
	size_t end = first;
	while (end < bk->count &&
			(slab ? c64_jit_bucket_block(j, bk->block_slots[end])->rx.slab == slab
				: c64_jit_bucket_block(j, bk->block_slots[end]) == b))
		++end;
	for (size_t i = first; i < end; ++i) {
		c64_jit_block *member = c64_jit_bucket_block(j, bk->block_slots[i]);
		unlink_block(j, member);
		c64_fault_map_destroy(&member->faults);
		c64_unpublish(&member->rx);
		c64_jit_clear_slot(j, member);
	}
	memmove(bk->block_slots + first, bk->block_slots + end,
			(bk->count - end) * sizeof(*bk->block_slots));
	bk->count -= end - first;
	j->host_count -= end - first;
	if (!bk->count) {
		remove_bucket(j, bi);
		return 0;
	}
	return first;
}

void c64_chain_discard_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
	clear_pics(j);
	size_t bi = 0;
	if (j->bucket_count && j->buckets[0].start != 0)
		bi = bucket_lower_bound(j, start);
	while (bi < j->bucket_count) {
		c64_host_bucket *bk = &j->buckets[bi];
		if (bk->start >= limit && bk->limit != 0)
			break;
		if (bk->limit && bk->limit <= start) {
			++bi;
			continue;
		}
		if (bk->limit && bk->start >= start && bk->limit <= limit) {
			for (size_t i = 0; i < bk->count; ++i) {
				c64_jit_block *member = c64_jit_bucket_block(j, bk->block_slots[i]);
				unlink_block(j, member);
				c64_fault_map_destroy(&member->faults);
				c64_unpublish(&member->rx);
				c64_jit_clear_slot(j, member);
			}
			j->host_count -= bk->count;
			remove_bucket(j, bi);
			continue;
		}
		size_t first = block_index(j, bk, start);
		size_t end = first;
		while (end < bk->count &&
				(uintptr_t)c64_jit_bucket_block(j, bk->block_slots[end])->rx.base < limit)
			++end;
		if (first < end) {
			for (size_t i = first; i < end; ++i) {
				c64_jit_block *member = c64_jit_bucket_block(j, bk->block_slots[i]);
				unlink_block(j, member);
				c64_fault_map_destroy(&member->faults);
				c64_unpublish(&member->rx);
				c64_jit_clear_slot(j, member);
			}
			memmove(bk->block_slots + first, bk->block_slots + end,
					(bk->count - end) * sizeof(*bk->block_slots));
			bk->count -= end - first;
			j->host_count -= end - first;
			if (!bk->count) {
				remove_bucket(j, bi);
				continue;
			}
		}
		++bi;
	}
}

/* Probation-CLOCK unlink: clear chain-table slots and incoming jumps for blocks
	in [start, limit) while leaving RX code and cache slots intact. Any live loop
	re-enters via find() + c64_chain_publish() in O(1) without recompiling and
	promotes the arena back to SEALED. */
void c64_chain_probation_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
	clear_pics(j);
	size_t bi = 0;
	if (j->bucket_count && j->buckets[0].start != 0)
		bi = bucket_lower_bound(j, start);
	for (; bi < j->bucket_count; ++bi) {
		c64_host_bucket *bk = &j->buckets[bi];
		if (bk->start >= limit && bk->limit != 0)
			break;
		if (bk->limit && bk->limit <= start)
			continue;
		for (size_t i = 0; i < bk->count; ++i) {
			c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i]);
			if (b == &j->prefix || b->key.mapping_epoch < j->rebind_epoch)
				continue;
			uintptr_t addr = (uintptr_t)b->rx.base;
			if (addr < start || addr >= limit)
				continue;
			uint64_t pc = b->key.pc.value;
			b->published = false;
			refresh(j, pc, nullptr);
			table_clear_entry(j, pc, b->rx.base);
		}
	}
}

void c64_chain_drop_rw_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
	size_t bi = bucket_lower_bound(j, start);
	if (bi >= j->bucket_count)
		return;
	c64_host_bucket *bk = &j->buckets[bi];
	if (bk->start != start || bk->limit != limit)
		return;
	for (size_t i = 0; i < bk->count; ++i) {
		c64_executable *rx = &c64_jit_bucket_block(j, bk->block_slots[i])->rx;
		for (unsigned k = 0; k < rx->link_count; ++k) {
			c64_bound_link *l = &rx->links[k];
			if (!(l->meta & C64_LINK_HAS_RW))
				continue;
			if (l->meta & C64_LINK_PATCHED)
				c64_link_patch(j, l, nullptr);
			l->meta &= ~C64_LINK_HAS_RW;
		}
	}
}

static void publish_target(c64_jit *j, c64_jit_block *b, c64_page *page) {
	if (page && (!(page->static_code && !(page->permissions & C64_PERM_WRITE)) ||
				!__atomic_load_n(&page->translated, __ATOMIC_ACQUIRE)))
		__atomic_store_n(&page->translated, true, __ATOMIC_RELEASE);
	uint64_t pc = b->key.pc.value;
	refresh(j, pc, b);
	b->published = true;
	table_insert(j, pc, b->rx.base, (uint8_t)b->key.count, b->kills_flags);
}
void c64_chain_publish(c64_engine *e, c64_jit_block *b) {
	if (!b->rx.base)
		return;
	c64_jit *j = e->jit;
	uint64_t pc = b->key.pc.value;
	size_t existing = table_find_index(j, pc);
	if (existing != SIZE_MAX && j->table[existing].entry == b->rx.base)
		return;
	if (b->published && b != &j->prefix) {
		if (!b->shared)
			c64_slab_touch(j, b->rx.slab);
		table_insert(j, pc, b->rx.base, (uint8_t)b->key.count, b->kills_flags);
		return;
	}
	if (b->shared) {
		c64_page *page = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
		publish_target(j, b, page);
		return;
	}
	uintptr_t start = 0, limit = 0;
	if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
		start = 0;
		limit = 0;
	}
	c64_host_bucket *bk = ensure_bucket(j, start, limit);
	if (bk && bucket_insert(j, bk, b)) {
		++j->host_count;
		b->incoming_epoch = (uint32_t)j->incoming_epoch;
		for (unsigned k = 0; k < b->rx.link_count; ++k) {
			c64_bound_link *l = &b->rx.links[k];
			if (l->meta & C64_LINK_IS_PIC) {
				l->pc = 1;
				link_insert_pic(j, l);
				continue;
			}
			link_insert_bucket(j, bucket(j, l->pc), l);
			size_t tidx = table_find_index(j, l->pc);
			if (tidx != SIZE_MAX) {
				const c64_chain_entry *target = &j->table[tidx];
				const c64_chain_meta *tmeta = &rv_chain_meta_const(j->table)[tidx];
				if (!l->fixed_entry || l->fixed_entry == target->entry) {
					l->count = tmeta->count;
					l->entry = target->entry;
					if ((l->meta & C64_LINK_HAS_RW) &&
						(!(l->meta & C64_LINK_NEEDS_FLAGS) || tmeta->kills_flags))
						c64_link_patch(j, l, target->entry);
				}
			}
		}
	}
	if (b == &j->prefix)
		return;
	c64_page *page = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
	publish_target(j, b, page);
}

typedef struct {
	uint64_t first, last;
} code_range;

static int by_first_page(const void *left, const void *right) {
	const code_range *a = left, *b = right;
	return (a->first > b->first) - (a->first < b->first);
}

static unsigned merge_ranges(code_range *ranges, unsigned count) {
	for (unsigned i = 1; i < count; ++i) {
		if (ranges[i].first < ranges[i - 1].first) {
			qsort(ranges, count, sizeof(*ranges), by_first_page);
			break;
		}
	}
	unsigned n = 1;
	for (unsigned i = 1; i < count; ++i) {
		code_range *prev = &ranges[n - 1];
		if (ranges[i].first > prev->last + 1)
			ranges[n++] = ranges[i];
		else if (ranges[i].last > prev->last)
			prev->last = ranges[i].last;
	}
	return n;
}

static bool page_in_ranges(const code_range *ranges, unsigned n, uint64_t page, bool sorted) {
	if (sorted) {
		unsigned lo = 0, hi = n;
		while (lo < hi) {
			unsigned mid = lo + (hi - lo) / 2;
			if (ranges[mid].last < page)
				lo = mid + 1;
			else
				hi = mid;
		}
		return lo < n && ranges[lo].first <= page;
	}
	for (unsigned i = 0; i < n; ++i)
		if (page >= ranges[i].first && page <= ranges[i].last)
			return true;
	return false;
}

/* Snapshot the whole interval before discarding any slab. A missing or
	overwritten ring entry forces the conservative rebuild below. */
static bool invalidate_ranges(c64_jit *j, const c64_vm *vm, unsigned count) {
	code_range ranges[C64_CODE_INVAL_SLOTS];
	code_range bounds = {UINT64_MAX, 0};
	for (unsigned i = 0; i < count; ++i) {
		uint64_t ep = j->code_epoch + i + 1;
		const c64_code_inval *s = &vm->code_inval[ep & (C64_CODE_INVAL_SLOTS - 1u)];
		uint64_t before = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
		uint64_t first = __atomic_load_n(&s->first, __ATOMIC_RELAXED);
		uint64_t last = __atomic_load_n(&s->last, __ATOMIC_RELAXED);
		uint64_t after = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
		if (before != ep || after != ep || last == UINT64_MAX || first > last)
			return false;
		ranges[i] = (code_range){first, last};
		if (first < bounds.first)
			bounds.first = first;
		if (last > bounds.last)
			bounds.last = last;
	}
	/* Delay sorting until a bucket overlaps the envelope. A few direct
		scans cost less than a sort on small working sets. */
	bool sorted = false;
	for (size_t bi = 0; bi < j->bucket_count;) {
		const c64_host_bucket *bk = &j->buckets[bi];
		if (count > 1 && !bucket_overlaps(bk, bounds.first, bounds.last)) {
			++bi;
			continue;
		}
		if (!sorted && count > 4 && (j->bucket_count >= 16 || j->host_count >= 16)) {
			count = merge_ranges(ranges, count);
			sorted = true;
		}
		unsigned r = 0;
		while (r < count && !bucket_maybe_has_range(bk, ranges[r].first, ranges[r].last))
			++r;
		size_t before = j->bucket_count;
		if (r < count) {
			for (size_t i = 0; i < bk->count;) {
				c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i]);
				uint64_t bpg = b->key.pc.value / C64_PAGE_SIZE;
				bool hit = page_in_ranges(ranges, count, bpg, sorted) ||
							(b->page2_delta &&
							page_in_ranges(ranges, count, (uint64_t)((int64_t)bpg + b->page2_delta),
											sorted));
				if (!hit) {
					++i;
					continue;
				}
				++j->stats.invalidations;
				i = c64_chain_discard_slab(j, b);
				if (j->bucket_count < before)
					break;
			}
		}
		if (j->bucket_count == before)
			++bi;
	}
	return true;
}

void c64_chain_sync(c64_engine *e) {
	c64_jit *j = e->jit;
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	bool fast_stores = !j->exact && (j->open_budget || j->async_irq || threaded);
	bool hi_va = !j->exact && __atomic_load_n(&e->vm->has_high_va, __ATOMIC_ACQUIRE);
	bool mode_match =
		((j->flags & C64_OPEN_BUDGET) != 0) == j->open_budget &&
		((j->flags & C64_ASYNC_IRQ) != 0) == j->async_irq &&
		((j->flags & C64_FAST_STORES) != 0) == fast_stores &&
		((j->flags & C64_HI_VA) != 0) == hi_va &&
		(j->flags & (C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_INDEX_GUARD)) == e->vm->direct.flags;
	uint64_t vm_code = __atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE);
	uint64_t srx_inval = c64_shared_rx_inval_epoch(j->shared);
	if (mode_match && j->mapping_epoch == e->vm->mapping_epoch && j->code_epoch == vm_code &&
		j->shared_inval_epoch == srx_inval)
		return;
	/* Pure data-page mmap/munmap/mprotect/brk does not change code_epoch or
		direct-VA mode; skip the O(N) block-table rescan when direct-VA is
		already settled and no new executable pages arrived for suspended slabs. */
	bool suspended_check = j->has_suspended && j->exec_map_epoch != e->vm->exec_map_epoch;
	if (mode_match && j->mapping_epoch != 0 && !suspended_check && j->code_epoch == vm_code &&
		j->shared_inval_epoch == srx_inval &&
		(j->va_mode == C64_VA_PORTABLE || e->vm->direct.mapping != nullptr || threaded)) {
		j->mapping_epoch = e->vm->mapping_epoch;
		return;
	}
	if (j->shared && vm_code != j->code_epoch) {
		c64_shared_rx_sync(j->shared, e->vm);
		srx_inval = c64_shared_rx_inval_epoch(j->shared);
	}
	/* Surgical page-range invalidation: when a guest JIT (e.g. V8) modifies or
		protects a few code pages, discard only overlapping slabs instead of
		clearing and relinking every block in libcef.so. */
	if (mode_match && j->mapping_epoch != 0 && !suspended_check && vm_code > j->code_epoch &&
		j->shared_inval_epoch == srx_inval &&
		vm_code - j->code_epoch <= C64_CODE_INVAL_SLOTS &&
		(j->va_mode == C64_VA_PORTABLE || e->vm->direct.mapping != nullptr || threaded) &&
		invalidate_ranges(j, e->vm, (unsigned)(vm_code - j->code_epoch))) {
		j->mapping_epoch = e->vm->mapping_epoch;
		j->code_epoch = vm_code;
		return;
	}
	/* All mapping changes occur outside native calls. Sweep incoming links in
		O(L) and reset the chain table in one pass before renewing valid blocks. */
	for (size_t bi = 0; bi < j->bucket_count; ++bi) {
		c64_host_bucket *bk = &j->buckets[bi];
		for (size_t i = 0; i < bk->count; ++i) {
			c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i]);
			if (b->key.mapping_epoch >= j->rebind_epoch)
				b->published = false;
		}
	}
	for (unsigned s = 0; s < j->set_count * C64_INCOMING_SCALE; ++s) {
		for (uint32_t ref = j->incoming[s]; ref;) {
			c64_bound_link *l = c64_jit_link_ptr(j, ref);
			ref = l->next_ref;
			l->count = UINT64_MAX;
			l->entry = l->miss;
			if (l->meta & C64_LINK_HAS_RW)
				c64_link_patch(j, l, nullptr);
		}
	}
	clear_pics(j);
	if (j->table) {
		c64_chain_table_reset(j->table);
		memset(j->table_pages, 0, sizeof(j->table_pages));
	}
	/* Opening the aperture is a structural VM change. Once guest threads share
		the VM, only the exclusive holder of the execution gate may open it. */
	if (!threaded)
		c64_direct_open(e->vm, j->va_mode);
	j->flags = C64_CHAIN | j->isa | e->vm->direct.flags | (j->open_budget ? C64_OPEN_BUDGET : 0u) |
				(j->async_irq ? C64_ASYNC_IRQ : 0u) | (fast_stores ? C64_FAST_STORES : 0u) |
				(hi_va ? C64_HI_VA : 0u);
	j->mapping_epoch = e->vm->mapping_epoch;
	j->code_epoch = e->vm->code_epoch;
	j->exec_map_epoch = e->vm->exec_map_epoch;
	j->shared_inval_epoch = srx_inval;
	/* A block contains no host page, TLB or bias pointer. Renew an installed
		block's lease if its source page and code-generation modes match.
		Suspended slabs from an earlier loader run re-verify every member's
		source words together once all member pages are executable, preserving
		intra-slab direct-link soundness across dynamic-library remapping. */
	bool any_suspended = false;
	for (size_t bi = 0; bi < j->bucket_count;) {
		bool removed = false;
		for (size_t i = 0; i < j->buckets[bi].count;) {
			c64_host_bucket *bk = &j->buckets[bi];
			c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i]);
			unsigned mask =
				b->unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
							: C64_MODE_MASK;
			if (b == &j->prefix || b->key.mapping_epoch < j->rebind_epoch ||
				(b->key.flags & mask) != (j->flags & mask)) {
				++i;
				continue;
			}
			if (b->key.mapping_epoch == 0) {
				c64_rx_slab *slab = b->rx.slab;
				size_t end = i + 1;
				while (slab && end < bk->count &&
						c64_jit_bucket_block(j, bk->block_slots[end])->rx.slab == slab)
					++end;
				bool all_mapped = true, mismatch = false;
				for (size_t m = i; m < end; ++m) {
					c64_jit_block *mb = c64_jit_bucket_block(j, bk->block_slots[m]);
					c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
					if (!mp || !(mp->permissions & C64_PERM_EXEC)) {
						all_mapped = false;
						continue;
					}
					c64_guest_pc pc = mb->key.pc;
					uint64_t lr = 0;
					uint64_t h = UINT64_C(14695981039346656037);
					for (unsigned k = 0; k < mb->key.count; ++k) {
						uint32_t word;
						if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK) {
							mismatch = true;
							break;
						}
						h ^= word;
						h *= UINT64_C(1099511628211);
						pc = c64_trace_step(pc, word, &lr);
					}
					if (!mismatch && h != mb->key.source_hash)
						mismatch = true;
					if (mismatch)
						break;
				}
				if (mismatch) {
					size_t prev_buckets = j->bucket_count;
					i = c64_chain_discard_slab(j, b);
					if (j->bucket_count < prev_buckets) {
						removed = true;
						break;
					}
					continue;
				}
				if (all_mapped) {
					for (size_t m = i; m < end; ++m) {
						c64_jit_block *mb = c64_jit_bucket_block(j, bk->block_slots[m]);
						c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
						mb->key.generation = mp->generation;
						mb->key.mapping_epoch = j->mapping_epoch;
						publish_target(j, mb, mp);
					}
				} else {
					any_suspended = true;
				}
				i = end;
				continue;
			}
			c64_page *p = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
			if (!p || !(p->permissions & C64_PERM_EXEC) || p->generation != b->key.generation) {
				++i;
				continue;
			}
			b->key.mapping_epoch = j->mapping_epoch;
			publish_target(j, b, p);
			++i;
		}
		if (!removed)
			++bi;
	}
	j->has_suspended = any_suspended;
}

static c64_reactivate_status reactivate_verify_block(c64_engine *e, c64_jit *j,
													c64_jit_block *mb, bool *mapped) {
	unsigned mask = mb->unguarded
						? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
						: C64_MODE_MASK;
	if ((mb->key.flags & mask) != (j->flags & mask))
		return C64_REACT_EPOCH;
	c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
	if (!mp || !(mp->permissions & C64_PERM_EXEC)) {
		*mapped = false;
		return C64_REACT_OK;
	}
	c64_guest_pc pc = mb->key.pc;
	uint64_t lr = 0;
	uint64_t h = UINT64_C(14695981039346656037);
	for (unsigned k = 0; k < mb->key.count; ++k) {
		uint32_t word;
		if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK)
			return C64_REACT_SOURCE;
		h ^= word;
		h *= UINT64_C(1099511628211);
		pc = c64_trace_step(pc, word, &lr);
	}
	return h == mb->key.source_hash ? C64_REACT_OK : C64_REACT_SOURCE;
}

static void reactivate_wire_links(c64_jit *j, c64_jit_block *mb) {
	for (unsigned k = 0; k < mb->rx.link_count; ++k) {
		c64_bound_link *l = &mb->rx.links[k];
		if (l->meta & C64_LINK_IS_PIC) {
			l->count = 0;
			l->pc = 1;
			l->miss = (void *)(uintptr_t)1;
			link_insert_pic(j, l);
			continue;
		}
		link_insert_bucket(j, bucket(j, l->pc), l);
		size_t tidx = table_find_index(j, l->pc);
		const c64_chain_entry *target = tidx != SIZE_MAX ? &j->table[tidx] : nullptr;
		const c64_chain_meta *tmeta = tidx != SIZE_MAX ? &rv_chain_meta_const(j->table)[tidx] : nullptr;
		bool valid = target && (!l->fixed_entry || l->fixed_entry == target->entry);
		l->count = valid ? tmeta->count : UINT64_MAX;
		l->entry = valid ? target->entry : l->miss;
		if (l->meta & C64_LINK_HAS_RW)
			c64_link_patch(j, l,
							(valid && (!(l->meta & C64_LINK_NEEDS_FLAGS) || tmeta->kills_flags))
								? target->entry
								: nullptr);
	}
}

c64_reactivate_status c64_chain_reactivate(c64_engine *e, c64_jit_block *b) {
	c64_jit *j = e->jit;
	if (!b || !b->rx.base || b == &j->prefix || b->key.mapping_epoch >= j->rebind_epoch)
		return C64_REACT_EPOCH;
	if (c64_slab_is_single(b->rx.slab)) {
		bool mapped = true;
		c64_reactivate_status st = reactivate_verify_block(e, j, b, &mapped);
		if (st != C64_REACT_OK) {
			c64_chain_discard_slab(j, b);
			return st;
		}
		if (!mapped)
			return C64_REACT_EPOCH;
		c64_page *mp = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
		b->key.generation = mp->generation;
		b->key.mapping_epoch = j->mapping_epoch;
		b->incoming_epoch = (uint32_t)j->incoming_epoch;
		b->published = false;
		publish_target(j, b, mp);
		reactivate_wire_links(j, b);
		++j->reactivated_blocks;
		return C64_REACT_OK;
	}
	uintptr_t start = 0, limit = 0;
	if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
		start = 0;
		limit = 0;
	}
	size_t bi = bucket_lower_bound(j, start);
	if (bi >= j->bucket_count || j->buckets[bi].start != start)
		return C64_REACT_EPOCH;
	c64_host_bucket *bk = &j->buckets[bi];
	c64_rx_slab *slab = b->rx.slab;
	size_t first = block_index(j, bk, slab ? c64_slab_base(slab) : (uintptr_t)b->rx.base);
	size_t end = first;
	while (end < bk->count &&
			(slab ? c64_jit_bucket_block(j, bk->block_slots[end])->rx.slab == slab
				: c64_jit_bucket_block(j, bk->block_slots[end]) == b))
		++end;
	if (first >= end)
		return C64_REACT_EPOCH;
	bool all_mapped = true;
	for (size_t m = first; m < end; ++m) {
		c64_reactivate_status st =
			reactivate_verify_block(e, j, c64_jit_bucket_block(j, bk->block_slots[m]), &all_mapped);
		if (st != C64_REACT_OK) {
			c64_chain_discard_slab(j, b);
			return st;
		}
	}
	if (!all_mapped)
		return C64_REACT_EPOCH;
	for (size_t m = first; m < end; ++m) {
		c64_jit_block *mb = c64_jit_bucket_block(j, bk->block_slots[m]);
		c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
		mb->key.generation = mp->generation;
		mb->key.mapping_epoch = j->mapping_epoch;
		mb->incoming_epoch = (uint32_t)j->incoming_epoch;
		mb->published = false;
		publish_target(j, mb, mp);
	}
	for (size_t m = first; m < end; ++m)
		reactivate_wire_links(j, c64_jit_bucket_block(j, bk->block_slots[m]));
	j->reactivated_blocks += (uint64_t)(end - first);
	return C64_REACT_OK;
}

c64_jit_block *c64_chain_source(c64_jit *j, uint64_t pc) {
	size_t index = ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) & (j->set_count - 1u);
	size_t base = index * j->way_count;
	const uint64_t *tags = &j->set_tags[base];
	uint64_t want = pc | UINT64_C(1);
	for (unsigned i = 0; i < j->way_count; ++i) {
		if (tags[i] != want)
			continue;
		c64_jit_block *b = &j->blocks[base + i];
		if (b->rx.base && b->key.pc.value == pc)
			return b;
	}
	if (j->shared && c64_shared_rx_source(j->shared, pc, j->flags, &j->shared_scratch))
		return &j->shared_scratch;
	return nullptr;
}

c64_status c64_chain_prefix(c64_engine *e, c64_jit_block *b, unsigned count, c64_jit_block **out) {
	if (!count || count > C64_BLOCK_INSNS)
		return C64_ERR_ARGUMENT;
	c64_frozen r = {
		.key = {.pc = b->key.pc,
				.mapping_epoch = e->vm->mapping_epoch,
				.generation = b->key.generation,
				.profile = e->jit->profile,
				.image = e->jit->image,
				.abi = C64_NATIVE_ABI,
				.exact = e->jit->exact,
				.count = count,
				.flags = b->key.flags},
		.profile = e->profile,
		.unguarded = b->unguarded,
	};
	c64_guest_pc pc = b->key.pc;
	uint64_t lr = 0;
	for (unsigned k = 0; k < count; ++k) {
		uint32_t word;
		c64_status fst = c64_vm_fetch(e->vm, pc.value, &word, nullptr);
		if (fst != C64_OK)
			return fst;
		r.key.source[k] = word;
		pc = c64_trace_step(pc, word, &lr);
	}
	c64_block_meta meta = c64_block_meta_from_key(&r.key);
	c64_jit_block *p = &e->jit->prefix;
	if (p->rx.base && !memcmp(&meta, &p->key, sizeof(meta))) {
		*out = p;
		return C64_OK;
	}
	c64_chain_discard_slab(e->jit, p);
	c64_artifact a;
	c64_status st = c64_jit_compile_local(e, &r, &a, p);
	if (st == C64_OK) {
		p->unguarded = r.unguarded;
		if (e->jit->perf_map)
			c64_profile_block(e->jit, p);
		c64_chain_publish(e, p);
		*out = p;
	}
	return st;
}
