#define _GNU_SOURCE
#include "core/base/arena.h"
#include "runtime/jit/shared_rx_internal.h"
#include "compile/backend/rv64/rv64.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
#include "runtime/jit/arena.h"
#include <stdlib.h>
#include <string.h>
#if C64_NATIVE
#include <sys/mman.h>
#endif

#if C64_NATIVE
static inline size_t shared_hot_avail(const c64_shared_arena *a) {
	return a->hot_off ? (a->hot_limit - a->hot_off - a->used)
					: (a->code_bytes - a->used - a->cold_used);
}

static inline size_t shared_cold_avail(const c64_shared_arena *a) {
	if (!a->hot_off)
		return a->code_bytes - a->used - a->cold_used;
	size_t h = a->hot_off + a->used;
	size_t lo_pos = a->hot_off - a->cold_used;
	size_t lo_floor = h > 1048570u ? h - 1048570u : 0;
	size_t lo_max = lo_pos > lo_floor ? lo_pos - lo_floor : 0;
	size_t hi_pos = a->hot_limit + a->cold_hi_used;
	size_t hi_lim = h + 1048570u;
	if (hi_lim > a->code_bytes)
		hi_lim = a->code_bytes;
	size_t hi_max = hi_pos < hi_lim ? hi_lim - hi_pos : 0;
	return lo_max > hi_max ? lo_max : hi_max;
}

static inline uint8_t *shared_split_ptr(uint8_t *hot, uint8_t *cold, size_t hot_n, uint32_t off) {
	return cold && off >= hot_n ? cold + (off - hot_n) : hot + off;
}

static size_t shared_loop_padding(const c64_artifact *a, const uint16_t *off_map, uintptr_t base) {
	for (unsigned i = 0; i < a->reloc_count; ++i) {
		const c64_reloc *r = &a->relocs[i];
		if (r->kind != C64_RELOC_BRANCH || r->target >= r->offset)
			continue;
		uint32_t toff = off_map ? (uint32_t)off_map[r->target / 4u] : r->target;
		uint32_t ooff = off_map ? (uint32_t)off_map[r->offset / 4u] : r->offset;
		if (ooff - toff >= C64_PAGE_SIZE)
			continue;
		uintptr_t head = base + toff, tail = base + ooff;
		size_t pad = 0;
		if ((a->key.flags & C64_ZICOND) && ooff - toff <= 64) {
			pad = (0 - head) & 31u;
			head += pad;
			tail += pad;
		}
		if (head / C64_PAGE_SIZE != tail / C64_PAGE_SIZE)
			pad += (0 - head) & (C64_PAGE_SIZE - 1);
		return pad & ~(size_t)3u;
	}
	return 0;
}

static bool shared_relocate_split(uint32_t word, uint32_t kind, intptr_t delta, uint32_t *out) {
	if (delta < INT32_MIN || delta > INT32_MAX)
		return false;
	unsigned op = word & 127u;
	uint32_t patched = 0;
	if (kind == C64_RELOC_BRANCH && op == RV_BRANCH) {
		unsigned f3 = (word >> 12) & 7u;
		if ((word & UINT32_C(0xfe000f80)) != 0u || f3 == 2u || f3 == 3u)
			return false;
		patched = rv_b(f3, (word >> 15) & 31u, (word >> 20) & 31u, (int)delta);
	} else if (kind == C64_RELOC_JAL && op == RV_JAL) {
		if ((word >> 12) != 0u)
			return false;
		patched = rv_j((word >> 7) & 31u, (int)delta);
	}
	if (!patched)
		return false;
	*out = patched;
	return true;
}

static c64_fault_table *shared_arena_fault_table(c64_shared_arena *sa, unsigned count) {
	if (!sa || count > C64_FAULTS)
		return nullptr;
	size_t need = sizeof(c64_fault_table) + (size_t)count * sizeof(c64_fault_state);
	c64_fault_chunk *c = sa->faults;
	if (!c || c->capacity - c->used < need) {
		size_t min_cap = sizeof(c64_fault_table) + 256u * sizeof(c64_fault_state);
		size_t cap = need > min_cap ? need : min_cap;
		c = malloc(sizeof(*c) + cap);
		if (!c)
			return nullptr;
		c->next = sa->faults;
		c->used = 0;
		c->capacity = cap;
		sa->faults = c;
	}
	c64_fault_table *out = (c64_fault_table *)(void *)(c->data + c->used);
	c->used += need;
	return out;
}

static c64_shared_block *shared_alloc_block(c64_shared_rx *srx) C64_REQUIRES(srx->lock) {
	c64_sblock_chunk *c = srx->block_chunks;
	if (!c || c->used >= C64_SHARED_BLOCK_CHUNK) {
		c = calloc(1, sizeof(*c));
		if (!c)
			return nullptr;
		c->next = srx->block_chunks;
		srx->block_chunks = c;
	}
	return &c->items[c->used++];
}

static void shared_arena_track_page(c64_shared_arena *sa, uint64_t pg) {
	if (pg < C64_APERTURE / C64_PAGE_SIZE) {
		if (pg < sa->low_min_page)
			sa->low_min_page = pg;
		if (pg > sa->low_max_page)
			sa->low_max_page = pg;
	} else {
		if (pg < sa->hi_min_page)
			sa->hi_min_page = pg;
		if (pg > sa->hi_max_page)
			sa->hi_max_page = pg;
	}
	unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
	unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
	sa->page_bloom[b1 >> 6] |= UINT64_C(1) << (b1 & 63u);
	sa->page_bloom[b2 >> 6] |= UINT64_C(1) << (b2 & 63u);
}

static bool shared_arena_overlaps(const c64_shared_arena *sa, uint64_t first, uint64_t last) {
	const uint64_t ap_pages = C64_APERTURE / C64_PAGE_SIZE;
	return (first < ap_pages && sa->low_min_page <= sa->low_max_page &&
			sa->low_max_page >= first && sa->low_min_page <= last) ||
			(last >= ap_pages && sa->hi_min_page <= sa->hi_max_page &&
			sa->hi_max_page >= first && sa->hi_min_page <= last);
}

bool c64_shared_arena_maybe_has_range(const c64_shared_arena *sa, uint64_t first, uint64_t last) {
	if (!shared_arena_overlaps(sa, first, last))
		return false;
	if (last - first <= 8) {
		for (uint64_t pg = first; pg <= last; ++pg) {
			unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
			unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
			if ((sa->page_bloom[b1 >> 6] & (UINT64_C(1) << (b1 & 63u))) &&
				(sa->page_bloom[b2 >> 6] & (UINT64_C(1) << (b2 & 63u))))
				return true;
		}
		return false;
	}
	return true;
}

static inline size_t shared_arena_hash_slot(uint64_t key_2m) {
	return (size_t)((key_2m * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - C64_SHARED_ARENA_HASH_BITS));
}

static void shared_arena_hash_insert_locked(c64_shared_rx *srx, uint64_t key_2m, size_t idx)
	C64_REQUIRES(srx->lock) {
	uint64_t val = (key_2m << 16) | (uint64_t)(idx + 1u);
	size_t pos = shared_arena_hash_slot(key_2m);
	for (unsigned step = 0; step < C64_SHARED_ARENA_HASH_PROBES; ++step) {
		size_t slot = (pos + step) & C64_SHARED_ARENA_HASH_MASK;
		uint64_t cur = __atomic_load_n(&srx->arena_hash[slot], __ATOMIC_RELAXED);
		if (cur == val)
			return;
		if (!cur) {
			__atomic_store_n(&srx->arena_hash[slot], val, __ATOMIC_RELEASE);
			return;
		}
	}
	__atomic_store_n(&srx->arena_hash_overflow, true, __ATOMIC_RELEASE);
}

static const c64_shared_arena *shared_find_arena_for_pc(const c64_shared_rx *srx, uintptr_t pc) {
	uint64_t key_2m = (uint64_t)pc >> 21;
	size_t pos = shared_arena_hash_slot(key_2m);
	bool exhausted = true;
	for (unsigned step = 0; step < C64_SHARED_ARENA_HASH_PROBES; ++step) {
		size_t slot = (pos + step) & C64_SHARED_ARENA_HASH_MASK;
		uint64_t ent = __atomic_load_n(&srx->arena_hash[slot], __ATOMIC_ACQUIRE);
		if (!ent) {
			exhausted = false;
			break;
		}
		if ((ent >> 16) == key_2m) {
			size_t idx = (size_t)((ent & 0xffffu) - 1u);
			if (idx < C64_SHARED_ARENA_MAX) {
				const c64_shared_arena *sa = __atomic_load_n(&srx->arenas[idx], __ATOMIC_ACQUIRE);
				if (sa && pc >= sa->rx_start && pc < sa->rx_limit)
					return sa;
			}
		}
	}
	if (!exhausted && !__atomic_load_n(&srx->arena_hash_overflow, __ATOMIC_ACQUIRE))
		return nullptr;
	size_t na = __atomic_load_n(&srx->arena_count, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < na; ++i) {
		const c64_shared_arena *sa = __atomic_load_n(&srx->arenas[i], __ATOMIC_ACQUIRE);
		if (sa && pc >= sa->rx_start && pc < sa->rx_limit)
			return sa;
	}
	return nullptr;
}

static c64_shared_arena *shared_new_arena(c64_shared_rx *srx, bool is_hot) C64_REQUIRES(srx->lock) {
	size_t idx = __atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED);
	if (idx >= C64_SHARED_ARENA_MAX)
		return nullptr;
	uint8_t *base = nullptr, *rx = nullptr, *rw = nullptr;
	if (!c64_rx_mem_dual_alloc_ex(C64_SHARED_LINK_BYTES, C64_SHARED_CODE_BYTES, is_hot, &base, &rx,
								&rw))
		return nullptr;
	c64_shared_block **blocks =
		mmap(nullptr, C64_SHARED_ARENA_MAX_BLOCKS * sizeof(*blocks), PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (blocks == MAP_FAILED) {
		c64_rx_mem_unmap(rw, C64_SHARED_CODE_BYTES);
		c64_rx_mem_unmap(base, C64_SHARED_LINK_BYTES + C64_SHARED_CODE_BYTES);
		return nullptr;
	}
	c64_shared_arena *sa = calloc(1, sizeof(*sa));
	if (!sa) {
		munmap(blocks, C64_SHARED_ARENA_MAX_BLOCKS * sizeof(*blocks));
		c64_rx_mem_unmap(rw, C64_SHARED_CODE_BYTES);
		c64_rx_mem_unmap(base, C64_SHARED_LINK_BYTES + C64_SHARED_CODE_BYTES);
		return nullptr;
	}
	sa->base = base;
	sa->rx = rx;
	sa->rw = rw;
	sa->rx_start = (uintptr_t)rx;
	sa->rx_limit = (uintptr_t)(rx + C64_SHARED_CODE_BYTES);
	sa->link_bytes = C64_SHARED_LINK_BYTES;
	sa->code_bytes = C64_SHARED_CODE_BYTES;
	sa->hot_off = (640u << 10) + ((idx & 7u) << 12);
	sa->hot_limit = 1408u << 10;
	sa->cold_used = 16u << 10;
	sa->cold_hi_used = 16u << 10;
	sa->max_cells = (unsigned)(C64_SHARED_LINK_BYTES / sizeof(c64_bound_link));
	sa->arena_id = (uint16_t)idx;
	sa->is_hot = is_hot;
	sa->blocks = blocks;
	sa->low_min_page = UINT64_MAX;
	sa->hi_min_page = UINT64_MAX;
	__atomic_store_n(&srx->arenas[idx], sa, __ATOMIC_RELEASE);
	uint64_t k0 = (uint64_t)sa->rx_start >> 21;
	uint64_t k1 = (uint64_t)(sa->rx_limit - 1u) >> 21;
	shared_arena_hash_insert_locked(srx, k0, idx);
	if (k1 != k0)
		shared_arena_hash_insert_locked(srx, k1, idx);
	__atomic_store_n(&srx->arena_count, idx + 1u, __ATOMIC_RELEASE);
	srx->total_bytes += C64_SHARED_LINK_BYTES + C64_SHARED_CODE_BYTES;
	return sa;
}

static inline unsigned shared_mode_mask(bool unguarded) {
	return unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD)) : C64_MODE_MASK;
}

typedef struct c64_shared_defer {
	uint32_t *jump_rw;
	c64_bound_link *link;
	uint32_t word;
} c64_shared_defer;

typedef struct c64_shared_defer_buf {
	c64_shared_defer items[C64_SHARED_DEFER_CAP];
	unsigned count;
} c64_shared_defer_buf;

static bool shared_fits_auipc_jalr(intptr_t delta) {
	return !(delta & 1) && delta >= -(INT64_C(1) << 31) + 4096 &&
		delta <= (INT64_C(1) << 31) - 4096;
}

static void shared_commit_deferred_locked(c64_shared_defer_buf *defer, bool *patched_any) {
	if (!defer || !defer->count)
		return;
	if (c64_icache_flush_global(nullptr, nullptr) == 0) {
		for (unsigned i = 0; i < defer->count; ++i) {
			c64_shared_defer *d = &defer->items[i];
			__atomic_store_n(d->jump_rw, d->word, __ATOMIC_RELEASE);
			d->link->meta |= C64_LINK_PATCHED;
		}
		if (patched_any)
			*patched_any = true;
	}
	defer->count = 0;
}

static bool shared_alloc_island_locked(c64_shared_arena *sa, uintptr_t jump_rx, void *target,
										uint8_t **out_rx) {
	uintptr_t tgt = (uintptr_t)target;
	size_t slot = (size_t)(((tgt >> 2) * UINT64_C(0x9e3779b97f4a7c15)) >> 58);
	if (sa->island_target[slot] == tgt) {
		uint8_t *cand_rx = sa->rx + sa->island_off[slot];
		intptr_t idelta = (intptr_t)((uintptr_t)cand_rx - jump_rx);
		if (idelta >= -1048576 && idelta <= 1048574 && !(idelta & 1)) {
			*out_rx = cand_rx;
			return true;
		}
	}
	if (!sa->hot_off)
		return false;
	size_t lo_used = (sa->cold_used + 3u) & ~(size_t)3u;
	size_t hi_used = (sa->cold_hi_used + 3u) & ~(size_t)3u;
	size_t cands[4] = {
		sa->island_lo_used + 8u <= (16u << 10) ? sa->hot_off - (16u << 10) + sa->island_lo_used : SIZE_MAX,
		sa->island_hi_used + 8u <= (16u << 10) ? sa->hot_limit + sa->island_hi_used : SIZE_MAX,
		lo_used + 8u <= sa->hot_off ? sa->hot_off - lo_used - 8u : SIZE_MAX,
		sa->hot_limit + hi_used + 8u <= sa->code_bytes ? sa->hot_limit + hi_used : SIZE_MAX,
	};
	size_t off = SIZE_MAX;
	unsigned pool_kind = 0;
	for (unsigned k = 0; k < 4u && off == SIZE_MAX; ++k) {
		if (cands[k] == SIZE_MAX)
			continue;
		intptr_t d = (intptr_t)((uintptr_t)(sa->rx + cands[k]) - jump_rx);
		if (d >= -1048576 && d <= 1048574 && !(d & 1)) {
			off = cands[k];
			pool_kind = k + 1u;
		}
	}
	if (off == SIZE_MAX)
		return false;
	uint8_t *island_rx = sa->rx + off;
	intptr_t tdelta = (intptr_t)(tgt - (uintptr_t)island_rx);
	if (!shared_fits_auipc_jalr(tdelta))
		return false;
	int lo = (int)((tdelta + 2048) & 4095) - 2048;
	unsigned hi = (unsigned)((tdelta - lo) / 4096) & 0xfffffu;
	uint32_t *island_rw = (uint32_t *)(void *)(sa->rw + off);
	__atomic_store_n(&island_rw[0], rv_u(RV_AUIPC, R_T1, hi), __ATOMIC_RELEASE);
	__atomic_store_n(&island_rw[1], rv_i(RV_JALR, 0, 0, R_T1, lo), __ATOMIC_RELEASE);
	c64_rx_prefault_range(island_rx, 8u);
	if (pool_kind == 1u)
		sa->island_lo_used += 8u;
	else if (pool_kind == 2u)
		sa->island_hi_used += 8u;
	else if (pool_kind == 3u)
		sa->cold_used = lo_used + 8u;
	else
		sa->cold_hi_used = hi_used + 8u;
	sa->island_target[slot] = tgt;
	sa->island_off[slot] = (uint32_t)off;
	*out_rx = island_rx;
	return true;
}

static void shared_patch_link_locked(const c64_shared_rx *srx, c64_bound_link *l, void *target,
									bool kills_flags, bool *patched_any,
									c64_shared_defer_buf *defer) C64_REQUIRES(srx->lock) {
	void *old_entry = __atomic_load_n(&l->entry, __ATOMIC_RELAXED);
	__atomic_store_n(&l->entry, target, __ATOMIC_RELEASE);
	if ((l->meta & C64_LINK_PATCHED) && old_entry == target)
		return;
	if ((l->meta & C64_LINK_NEEDS_FLAGS) && !kills_flags)
		return;
	if (!(l->meta & C64_LINK_HAS_RW) || l->arena_id == C64_LINK_NO_ARENA ||
		c64_icache_syscall_blocked() || !c64_icache_patch_coherent())
		return;
	c64_shared_arena *sa = srx->arenas[l->arena_id];
	if (!sa || !sa->rw)
		return;
	uint32_t *jump_rx = (uint32_t *)(void *)(sa->rx + l->jump_off);
	uint32_t *jump_rw = (uint32_t *)(void *)(sa->rw + l->jump_off);
	unsigned rd = (l->orig_word & 127u) == RV_JAL ? ((l->orig_word >> 7) & 31u) : 0u;
	intptr_t delta = (intptr_t)((uintptr_t)target - (uintptr_t)jump_rx);
	if (delta >= -1048576 && delta <= 1048574 && !(delta & 1)) {
		uint32_t w = rv_j(rd, (int)delta);
		if (!w)
			return;
		__atomic_store_n(jump_rw, w, __ATOMIC_RELEASE);
		l->meta |= C64_LINK_PATCHED;
		if (patched_any)
			*patched_any = true;
		return;
	}
	uint8_t *island_rx = nullptr;
	if (!shared_alloc_island_locked(sa, (uintptr_t)jump_rx, target, &island_rx))
		return;
	intptr_t idelta = (intptr_t)((uintptr_t)island_rx - (uintptr_t)jump_rx);
	uint32_t w = rv_j(rd, (int)idelta);
	if (!w)
		return;
	if (!defer) {
		__atomic_store_n(jump_rw, w, __ATOMIC_RELEASE);
		l->meta |= C64_LINK_PATCHED;
		if (patched_any)
			*patched_any = true;
		return;
	}
	if (defer->count >= C64_SHARED_DEFER_CAP)
		shared_commit_deferred_locked(defer, patched_any);
	defer->items[defer->count++] = (c64_shared_defer){
		.jump_rw = jump_rw,
		.link = l,
		.word = w,
	};
}

static void shared_unpatch_link_locked(const c64_shared_rx *srx, c64_bound_link *l,
										bool *unpatched_any) C64_REQUIRES(srx->lock) {
	__atomic_store_n(&l->entry, l->miss, __ATOMIC_RELEASE);
	if (l->meta & C64_LINK_IS_PIC) {
		__atomic_store_n(&l->pc, 0u, __ATOMIC_RELEASE);
		return;
	}
	if ((l->meta & C64_LINK_PATCHED) && (l->meta & C64_LINK_HAS_RW) &&
		l->arena_id != C64_LINK_NO_ARENA) {
		c64_shared_arena *sa = srx->arenas[l->arena_id];
		if (sa && sa->rw) {
			uint32_t *jump_rw = (uint32_t *)(void *)(sa->rw + l->jump_off);
			__atomic_store_n(jump_rw, l->orig_word, __ATOMIC_RELEASE);
			l->meta &= ~C64_LINK_PATCHED;
			if (unpatched_any)
				*unpatched_any = true;
		}
	}
}

c64_shared_block *c64_shared_find_pc_locked(const c64_shared_rx *srx, uint64_t pc,
											unsigned mode_flags, bool require_live) C64_REQUIRES(srx->lock) {
	if (!srx->pc_buckets)
		return nullptr;
	for (c64_shared_block *sb = srx->pc_buckets[shared_pc_bucket(pc)]; sb; sb = sb->pc_next) {
		if (require_live && sb->dead)
			continue;
		unsigned mask = shared_mode_mask(sb->unguarded);
		if (sb->key.pc.value == pc && (sb->key.flags & mask) == (mode_flags & mask))
			return sb;
	}
	return nullptr;
}

static void shared_link_target_locked(c64_shared_rx *srx, c64_shared_block *target,
									bool *patched_any, c64_shared_defer_buf *defer)
		C64_REQUIRES(srx->lock) {
	if (!target || target->dead || target->epoch > srx->flushed_epoch || !srx->incoming)
		return;
	uint64_t pc = target->key.pc.value;
	unsigned mask = shared_mode_mask(target->unguarded);
	unsigned target_mode = target->key.flags & mask;
	for (uint32_t ref = srx->incoming[shared_inc_bucket(pc)]; ref;) {
		c64_bound_link *l = shared_link_ptr(srx, ref);
		ref = l->next_ref;
		if (l->pc != pc)
			continue;
		if ((c64_link_unpack_mode(l->meta) & mask) != target_mode)
			continue;
		if (l->meta & C64_LINK_IS_PIC) {
			__atomic_store_n(&l->entry, target->rx.base, __ATOMIC_RELEASE);
			continue;
		}
		shared_patch_link_locked(srx, l, target->rx.base, target->kills_flags, patched_any, defer);
	}
}

static void shared_unlink_target_locked(c64_shared_rx *srx, uint64_t pc, bool *unpatched_any)
		C64_REQUIRES(srx->lock) {
	if (!srx->incoming)
		return;
	for (uint32_t ref = srx->incoming[shared_inc_bucket(pc)]; ref;) {
		c64_bound_link *l = shared_link_ptr(srx, ref);
		ref = l->next_ref;
		if (l->pc != pc)
			continue;
		shared_unpatch_link_locked(srx, l, unpatched_any);
	}
}

static void shared_resolve_outgoing_locked(c64_shared_rx *srx, c64_shared_block *sb,
											bool *patched_any, c64_shared_defer_buf *defer)
		C64_REQUIRES(srx->lock) {
	if (!sb || sb->dead)
		return;
	unsigned mode = sb->link_mode;
	for (unsigned i = 0; i < sb->rx.link_count; ++i) {
		c64_bound_link *l = &sb->rx.links[i];
		if (l->meta & C64_LINK_IS_PIC)
			continue;
		c64_shared_block *dst = c64_shared_find_pc_locked(srx, l->pc, mode, true);
		if (dst && dst->epoch <= srx->flushed_epoch)
			shared_patch_link_locked(srx, l, dst->rx.base, dst->kills_flags, patched_any, defer);
	}
}

void c64_shared_flush_pending_locked(c64_shared_rx *srx) C64_REQUIRES(srx->lock) {
	if (!srx->pending_count && !srx->unpatch_dirty && srx->flushed_epoch >= srx->publish_epoch)
		return;
	if (c64_icache_syscall_blocked())
		return;
	c64_shared_arena *hot = srx->hot_arena;
	if (hot && hot->is_hot && hot->huge_state == 0 && hot->used >= (256u << 10))
		hot->huge_state = c64_rx_mem_collapse_huge(hot->rx, hot->code_bytes) ? 2u : 1u;
	if (c64_icache_flush_global(nullptr, nullptr) != 0)
		return;
	srx->unpatch_dirty = false;
	srx->flushed_epoch = srx->publish_epoch;
	bool patched_any = false;
	c64_shared_defer_buf defer = {0};
	unsigned n = __atomic_load_n(&srx->pending_count, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < n; ++i) {
		c64_shared_block *sb = srx->pending[i];
		if (!sb || sb->dead)
			continue;
		shared_link_target_locked(srx, sb, &patched_any, &defer);
		shared_resolve_outgoing_locked(srx, sb, &patched_any, &defer);
	}
	shared_commit_deferred_locked(&defer, &patched_any);
	if (patched_any)
		(void)c64_icache_flush_global(nullptr, nullptr);
	__atomic_store_n(&srx->pending_polls, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&srx->pending_count, 0u, __ATOMIC_RELEASE);
}

static void fill_local_handle(c64_engine *e, const c64_shared_rx *srx, const c64_shared_block *sb,
							c64_jit_block *out) C64_REQUIRES(srx->lock) {
	*out = (c64_jit_block){
		.key = sb->key,
		.rx = {.base = sb->rx.base,
				.cold_base = sb->rx.cold_base,
				.size = sb->rx.size,
				.cold_size = sb->rx.cold_size},
		.faults = sb->faults,
		.incoming_epoch = (uint32_t)__atomic_load_n(&srx->inval_epoch, __ATOMIC_ACQUIRE),
		.kills_flags = sb->kills_flags,
		.unguarded = sb->unguarded,
		.baseline = sb->baseline,
		.shared = true,
	};
	out->key.page2_delta = sb->page2_delta;
	out->key.mapping_epoch = e->vm->mapping_epoch;
	if (sb->epoch > e->jit->shared_icache_epoch) {
		e->jit->icache_dirty = true;
		e->jit->shared_icache_epoch = sb->epoch;
	}
}

void c64_shared_unlink_block_locked(c64_shared_rx *srx, c64_shared_block *sb,
									bool *unpatched_any) C64_REQUIRES(srx->lock) {
	if (sb->dead)
		return;
	sb->dead = true;
	shared_unlink_target_locked(srx, sb->key.pc.value, unpatched_any);
	for (unsigned k = 0; k < sb->rx.link_count; ++k) {
		c64_bound_link *l = &sb->rx.links[k];
		if (l->prev_ref) {
			if (l->prev_ref & C64_LINK_PREV_HEAD)
				srx->incoming[l->prev_ref & ~C64_LINK_PREV_HEAD] = l->next_ref;
			else
				shared_link_ptr(srx, l->prev_ref)->next_ref = l->next_ref;
			if (l->next_ref)
				shared_link_ptr(srx, l->next_ref)->prev_ref = l->prev_ref;
			l->prev_ref = 0;
			l->next_ref = 0;
		}
		shared_unpatch_link_locked(srx, l, unpatched_any);
	}
}

c64_shared_rx *c64_shared_rx_create(void) {
	c64_shared_rx *srx = calloc(1, sizeof(*srx));
	if (!srx)
		return nullptr;
	pthread_mutex_init(&srx->lock, nullptr);
	srx->refs = 1;
	return srx;
}

c64_shared_rx *c64_shared_rx_retain(c64_shared_rx *srx) {
	if (!srx)
		return nullptr;
	__atomic_fetch_add(&srx->refs, 1u, __ATOMIC_RELAXED);
	return srx;
}

void c64_shared_rx_release(c64_shared_rx *srx) {
	if (!srx)
		return;
	if (__atomic_sub_fetch(&srx->refs, 1u, __ATOMIC_ACQ_REL) != 0)
		return;
	c64_mutex_sole_owner(&srx->lock);
	size_t na = __atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED);
	for (size_t i = 0; i < na; ++i) {
		c64_shared_arena *sa = srx->arenas[i];
		if (!sa)
			continue;
		for (c64_fault_chunk *c = sa->faults; c;) {
			c64_fault_chunk *next = c->next;
			free(c);
			c = next;
		}
		if (sa->blocks)
			munmap(sa->blocks, C64_SHARED_ARENA_MAX_BLOCKS * sizeof(*sa->blocks));
		if (sa->rw)
			c64_rx_mem_unmap(sa->rw, sa->code_bytes);
		c64_rx_mem_unmap(sa->base, sa->link_bytes + sa->code_bytes);
		free(sa);
	}
	for (c64_sblock_chunk *c = srx->block_chunks; c;) {
		c64_sblock_chunk *next = c->next;
		free(c);
		c = next;
	}
	pthread_mutex_destroy(&srx->lock);
	free(srx->pc_buckets);
	free(srx->incoming);
	free(srx);
}

const c64_fault_map *c64_shared_rx_fault_map(const c64_shared_rx *srx, uintptr_t pc) {
	if (!srx || pc == UINTPTR_MAX)
		return nullptr;
	const c64_shared_arena *sa = shared_find_arena_for_pc(srx, pc);
	if (!sa)
		return nullptr;
	size_t nb = __atomic_load_n(&sa->block_count, __ATOMIC_ACQUIRE);
	size_t lo = 0, hi = nb;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const c64_shared_block *sb = __atomic_load_n(&sa->blocks[mid], __ATOMIC_ACQUIRE);
		if ((uintptr_t)sb->rx.base <= pc)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (!lo)
		return nullptr;
	const c64_shared_block *sb = __atomic_load_n(&sa->blocks[lo - 1], __ATOMIC_ACQUIRE);
	return pc - (uintptr_t)sb->rx.base < sb->rx.size ? &sb->faults : nullptr;
}

bool c64_shared_rx_contains(const c64_shared_rx *srx, uintptr_t pc) {
	if (!srx)
		return false;
	return shared_find_arena_for_pc(srx, pc) != nullptr;
}

bool c64_shared_rx_eligible(const c64_engine *e, const c64_frozen *r, const c64_artifact *a) {
	if (!e || !e->jit || !e->jit->shared || e->jit->exact || !r || !a)
		return false;
	if (__atomic_load_n(&e->jit->shared->full, __ATOMIC_RELAXED))
		return false;
	if (!r->static_code)
		return false;
	if (!__atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE))
		return false;
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		if (l.address != l.jump ||
			(l.target.value == UINT64_MAX && (a->key.flags & (C64_OPEN_BUDGET | C64_SINGLE_PIC))))
			return false;
	}
	return true;
}

bool c64_shared_rx_lookup(c64_engine *e, c64_guest_pc pc, uint64_t generation, unsigned flags,
						c64_jit_block *out) {
	if (!e || !e->jit || !e->jit->shared || e->jit->exact || !out)
		return false;
	c64_shared_rx *srx = e->jit->shared;
	c64_mutex_lock(&srx->lock);
	c64_shared_block *sb = c64_shared_find_pc_locked(srx, pc.value, flags, true);
	if (sb && sb->key.generation == generation) {
		fill_local_handle(e, srx, sb, out);
		c64_mutex_unlock(&srx->lock);
		return true;
	}
	c64_mutex_unlock(&srx->lock);
	return false;
}
#else
c64_shared_rx *c64_shared_rx_create(void) { return nullptr; }
c64_shared_rx *c64_shared_rx_retain(c64_shared_rx *s) { (void)s; return nullptr; }
void c64_shared_rx_release(c64_shared_rx *s) { (void)s; }
const c64_fault_map *c64_shared_rx_fault_map(const c64_shared_rx *s, uintptr_t p) { (void)s; (void)p; return nullptr; }
bool c64_shared_rx_contains(const c64_shared_rx *s, uintptr_t p) { (void)s; (void)p; return false; }
bool c64_shared_rx_eligible(const c64_engine *e, const c64_frozen *r, const c64_artifact *a) { (void)e; (void)r; (void)a; return false; }
bool c64_shared_rx_lookup(c64_engine *e, c64_guest_pc p, uint64_t g, unsigned f, c64_jit_block *o) { (void)e; (void)p; (void)g; (void)f; (void)o; return false; }
#endif

c64_status c64_shared_rx_publish(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
								bool locally_compiled, bool check_source, c64_jit_block *out) {
#if C64_NATIVE
	if (!e || !e->jit || !e->jit->shared || !r || !a || !out)
		return C64_ERR_ARGUMENT;
	c64_digest expected;
	unsigned mode_mask = shared_mode_mask(r->unguarded);
	if (r->key.mapping_epoch != e->vm->mapping_epoch ||
		r->key.generation != c64_vm_page_generation(e->vm, r->key.pc.value) ||
		r->key.exact != e->jit->exact ||
		(r->key.flags & mode_mask) != (e->jit->flags & mode_mask) ||
		memcmp(r->key.profile.bytes, e->jit->profile.bytes, 32) ||
		memcmp(r->key.image.bytes, e->jit->image.bytes, 32) ||
		(check_source &&
		(locally_compiled
			? (a->key.abi != r->key.abi || a->key.exact != r->key.exact ||
				a->key.pc.value != r->key.pc.value || a->key.count != r->key.count ||
				a->key.flags != r->key.flags ||
				memcmp(a->key.source, r->key.source, r->key.count * sizeof(r->key.source[0])) != 0)
			: (c64_block_identity(&r->key, &expected) != C64_OK ||
				memcmp(a->identity.bytes, expected.bytes, 32) != 0))))
		return C64_ERR_FORMAT;
	if (!locally_compiled) {
		c64_status valid = c64_artifact_validate(a);
		if (valid != C64_OK)
			return valid;
	}
	if ((a->key.flags & (C64_SCALAR_ISA | C64_RVV | C64_EXT_ISA) & ~e->jit->isa) ||
		(!locally_compiled && !c64_baseline_matches(a)))
		return C64_ERR_FORMAT;

	c64_guest_pc pc = r->key.pc;
	uint64_t p0 = pc.value / C64_PAGE_SIZE;
	int16_t page2_delta = 0;
	uint64_t lr = 0;
	for (uint32_t i = 0; i < r->key.count; ++i) {
		uint32_t word = r->key.source[i];
		if (check_source) {
			uint32_t fetched = 0;
			if (c64_vm_fetch(e->vm, pc.value, &fetched, nullptr) != C64_OK || fetched != word)
				return C64_ERR_FORMAT;
		}
		uint64_t pg = pc.value / C64_PAGE_SIZE;
		if (pg != p0) {
			int64_t delta = (int64_t)pg - (int64_t)p0;
			if (delta >= -32767 && delta <= 32767)
				page2_delta = (int16_t)delta;
		}
		pc = c64_trace_step(pc, word, &lr);
	}

	uint64_t page2_gen = 0;
	if (page2_delta) {
		uint64_t p2_addr = (uint64_t)((int64_t)p0 + page2_delta) * C64_PAGE_SIZE;
		page2_gen = c64_vm_page_generation(e->vm, p2_addr);
	}

	bool use_rvc = !a->is_baseline && rv_rvc_enabled();
	size_t smark = 0;
	uint16_t *comp = nullptr, *off_map = nullptr;
	if (use_rvc) {
		size_t need = ((size_t)a->word_count * 2u + 1u) * sizeof(uint16_t);
		comp = c64_host_scratch_push(need, &smark);
		if (!comp)
			return C64_ERR_NOMEM;
		off_map = comp + a->word_count;
	}
	size_t raw_n = (size_t)a->word_count * 4u;
	size_t n = use_rvc ? (size_t)c64_rvc_plan_artifact(a, true, comp, off_map) : raw_n;
	const uint16_t *omap = use_rvc ? off_map : nullptr;

	c64_shared_rx *srx = e->jit->shared;
	c64_mutex_lock(&srx->lock);
	c64_shared_block *existing = c64_shared_find_pc_locked(srx, r->key.pc.value, r->key.flags, true);
	if (existing && existing->key.generation == r->key.generation &&
		(!r->unguarded || existing->unguarded) && (a->is_baseline || !existing->baseline)) {
		fill_local_handle(e, srx, existing, out);
		c64_mutex_unlock(&srx->lock);
		if (comp)
			c64_host_scratch_pop(comp, smark);
		return C64_OK;
	}
	bool want_hot = !a->is_baseline;
	c64_shared_arena **slot_arena = want_hot ? &srx->hot_arena : &srx->active_arena;
	if (!srx->pc_buckets) {
		srx->pc_buckets = calloc(C64_SHARED_PC_BUCKETS, sizeof(*srx->pc_buckets));
		srx->incoming = calloc(C64_SHARED_INC_BUCKETS, sizeof(*srx->incoming));
		if (!srx->pc_buckets || !srx->incoming) {
			free(srx->pc_buckets);
			free(srx->incoming);
			srx->pc_buckets = nullptr;
			srx->incoming = nullptr;
			c64_mutex_unlock(&srx->lock);
			if (comp)
				c64_host_scratch_pop(comp, smark);
			return C64_ERR_CAPACITY;
		}
	}
	bool split = a->cold_offset && a->cold_offset < raw_n && !(a->cold_offset & 3u);
	uint32_t cold_word = split ? a->cold_offset / 4u : a->word_count;
	size_t mapped_cold_off = split ? (use_rvc ? (size_t)off_map[cold_word] : (size_t)a->cold_offset) : n;
	size_t cold_cand = split ? n - mapped_cold_off : 0;
	c64_shared_arena *sa = *slot_arena;
	bool cold_roll = sa && sa->hot_off && split && cold_cand >= 64u && sa->used > 0 &&
					shared_cold_avail(sa) < (cold_cand > 16384u ? cold_cand : 16384u) &&
					__atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED) < C64_SHARED_ARENA_MAX;
	if (!sa || cold_roll || shared_hot_avail(sa) < n || sa->max_cells - sa->cells < a->link_count ||
		__atomic_load_n(&sa->block_count, __ATOMIC_RELAXED) >= C64_SHARED_ARENA_MAX_BLOCKS) {
		if (sa && sa->is_hot && sa->huge_state < 2u &&
			sa->used + sa->cold_used + sa->cold_hi_used >= (256u << 10)) {
			sa->huge_state = 2u;
			if (c64_rx_mem_collapse_huge(sa->rx, sa->code_bytes))
				srx->unpatch_dirty = true;
		}
		c64_shared_flush_pending_locked(srx);
		*slot_arena = nullptr;
		sa = shared_new_arena(srx, want_hot);
		if (!sa) {
			if (__atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED) >= C64_SHARED_ARENA_MAX)
				__atomic_store_n(&srx->full, true, __ATOMIC_RELAXED);
			c64_mutex_unlock(&srx->lock);
			if (comp)
				c64_host_scratch_pop(comp, smark);
			return C64_ERR_CAPACITY;
		}
		*slot_arena = sa;
	}

	size_t avail = shared_hot_avail(sa);
	if (avail < n || sa->max_cells - sa->cells < a->link_count) {
		c64_mutex_unlock(&srx->lock);
		if (comp)
			c64_host_scratch_pop(comp, smark);
		return C64_ERR_CAPACITY;
	}
	size_t rx_off = sa->hot_off + sa->used;
	uint8_t *rx_base = sa->rx + rx_off;
	uint8_t *rw_base = sa->rw + rx_off;
	size_t padding = shared_loop_padding(a, omap, (uintptr_t)rx_base);
	if (padding <= avail - n) {
		rx_base += padding;
		rw_base += padding;
	} else
		padding = 0;

	bool use_cold_hi = false;
	if (split && sa->hot_off) {
		size_t hot_start = sa->hot_off + sa->used + padding;
		size_t hot_end = hot_start + mapped_cold_off;
		bool lo_ok = cold_cand <= sa->hot_off - sa->cold_used &&
					hot_end - (sa->hot_off - sa->cold_used - cold_cand) <= 1048570u;
		bool hi_ok = !lo_ok && cold_cand <= sa->code_bytes - sa->hot_limit - sa->cold_hi_used &&
					(sa->hot_limit + sa->cold_hi_used + cold_cand) - hot_start <= 1048570u;
		if (hi_ok)
			use_cold_hi = true;
		else if (!lo_ok)
			split = false;
	}
	if (split) {
		for (uint32_t i = 0; i < a->reloc_count; ++i) {
			const c64_reloc *rl = &a->relocs[i];
			if (rl->kind == C64_RELOC_BRANCH &&
				((rl->offset < a->cold_offset) != (rl->target < a->cold_offset))) {
				split = false;
				break;
			}
		}
	}
	size_t hot_n = split ? mapped_cold_off : n;
	size_t cold_n = split ? n - hot_n : 0;
	size_t cold_off = 0;
	if (split)
		cold_off = use_cold_hi ? sa->hot_limit + sa->cold_hi_used
							: sa->hot_off - sa->cold_used - cold_n;
	uint8_t *cold_rx = split ? sa->rx + cold_off : nullptr;
	uint8_t *cold_rw = split ? sa->rw + cold_off : nullptr;

	if (use_rvc) {
		uint32_t split_w = split ? cold_word : a->word_count;
		rv_rvc_emit(a->words, 0, split_w, comp, off_map, rw_base);
		if (cold_n)
			memcpy(cold_rw, a->words + split_w, cold_n);
	} else {
		memcpy(rw_base, a->words, hot_n);
		if (cold_n)
			memcpy(cold_rw, (const uint8_t *)a->words + hot_n, cold_n);
	}

	c64_status st = C64_OK;
	for (uint32_t i = 0; st == C64_OK && i < a->reloc_count; ++i) {
		const c64_reloc *rl = &a->relocs[i];
		uint32_t w;
		if (split || use_rvc) {
			uint32_t m_off = use_rvc ? (uint32_t)off_map[rl->offset / 4u] : rl->offset;
			uint32_t m_tgt = use_rvc ? (uint32_t)off_map[rl->target / 4u] : rl->target;
			uint8_t *src_rx = shared_split_ptr(rx_base, cold_rx, hot_n, m_off);
			uint8_t *dst_rx = shared_split_ptr(rx_base, cold_rx, hot_n, m_tgt);
			intptr_t delta = (intptr_t)((uintptr_t)dst_rx - (uintptr_t)src_rx);
			if (!shared_relocate_split(a->words[rl->offset / 4], rl->kind, delta, &w))
				st = C64_ERR_FORMAT;
			else
				c64_store_le32(shared_split_ptr(rw_base, cold_rw, hot_n, m_off), w);
		} else if (!c64_relocate_word(a->words[rl->offset / 4], rl, &w)) {
			st = C64_ERR_FORMAT;
		} else {
			c64_store_le32(rw_base + rl->offset, w);
		}
	}
	if (st != C64_OK) {
		c64_mutex_unlock(&srx->lock);
		if (comp)
			c64_host_scratch_pop(comp, smark);
		return st;
	}

	c64_bound_link *links = (c64_bound_link *)(void *)sa->base + sa->cells;
	uint32_t link_mode = (uint32_t)(e->jit->flags & C64_MODE_MASK);
	uint32_t packed_mode = c64_link_pack_mode(link_mode);
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		c64_bound_link *cell = &links[i];
		uint32_t m_addr = use_rvc ? (uint32_t)off_map[l.address / 4u] : l.address;
		uint32_t m_jump = use_rvc ? (uint32_t)off_map[l.jump / 4u] : l.jump;
		uint32_t m_check = use_rvc ? (uint32_t)off_map[l.check / 4u] : l.check;
		uint8_t *jump_rx = shared_split_ptr(rx_base, cold_rx, hot_n, m_jump);
		uint8_t *jump_rw = shared_split_ptr(rw_base, cold_rw, hot_n, m_jump);
		if (l.target.value == UINT64_MAX) {
			bool companion = i > 0 && a->links[i - 1u].target.value == UINT64_MAX &&
							a->links[i - 1u].address == l.address;
			*cell = (c64_bound_link){
				.count = UINT64_MAX,
				.entry = nullptr,
				.pc = 1u,
				.miss = nullptr,
				.jump_off = (uint32_t)((uintptr_t)jump_rx - (uintptr_t)sa->rx),
				.arena_id = sa->arena_id,
				.meta = packed_mode | C64_LINK_IS_PIC,
			};
			if (!companion) {
				intptr_t delta = (intptr_t)((uintptr_t)cell - (uintptr_t)jump_rx);
				int low = (int)((delta + 2048) & 4095) - 2048;
				unsigned high = (unsigned)((delta - low) / 4096) & 0xfffff;
				c64_store_le32(jump_rw, rv_u(RV_AUIPC, R_T1, high));
				c64_store_le32(jump_rw + 4, rv_i(RV_IMM, R_T1, 0, R_T1, low));
			}
			continue;
		}
		bool in_place = rv_link_inline(a, l);
		uint8_t *miss = shared_split_ptr(rx_base, cold_rx, hot_n, m_check) + (in_place ? 0 : 12);
		uint32_t meta = packed_mode | ((a->deferred_edges & (1u << i)) ? C64_LINK_NEEDS_FLAGS : 0u);
		*cell = (c64_bound_link){
			.count = UINT64_MAX,
			.entry = miss,
			.pc = l.target.value,
			.miss = miss,
			.jump_off = (uint32_t)((uintptr_t)jump_rx - (uintptr_t)sa->rx),
			.arena_id = sa->arena_id,
			.meta = meta,
		};
		uintptr_t field = (uintptr_t)&cell->entry;
		uint32_t anchor_off = in_place ? m_addr : m_check;
		uint8_t *anchor_rx = shared_split_ptr(rx_base, cold_rx, hot_n, anchor_off);
		uint8_t *anchor_rw = shared_split_ptr(rw_base, cold_rw, hot_n, anchor_off);
		intptr_t delta = (intptr_t)(field - (uintptr_t)anchor_rx);
		int low = (int)((delta + 2048) & 4095) - 2048;
		unsigned high = (unsigned)((delta - low) / 4096) & 0xfffff;
		c64_store_le32(anchor_rw, rv_u(RV_AUIPC, R_T1, high));
		c64_store_le32(anchor_rw + 4, rv_i(RV_LOAD, R_T2, 3, R_T1, low));
		bool is_jal = !in_place && (c64_load_le32(jump_rw) & 127u) == RV_JAL;
		if (c64_icache_patch_coherent() &&
			(in_place || is_jal || (cell->meta & C64_LINK_NEEDS_FLAGS))) {
			cell->meta |= C64_LINK_HAS_RW;
			cell->orig_word = c64_load_le32(jump_rw);
		}
	}

	c64_rx_prefault_range(rx_base, hot_n);
	if (cold_n)
		c64_rx_prefault_range(cold_rx, cold_n);

	c64_shared_block *sb = shared_alloc_block(srx);
	if (!sb) {
		c64_mutex_unlock(&srx->lock);
		if (comp)
			c64_host_scratch_pop(comp, smark);
		return C64_ERR_NOMEM;
	}
	c64_executable rx = {
		.base = rx_base,
		.cold_base = cold_rx,
		.links = links,
		.size = (uint32_t)hot_n,
		.cold_size = (uint32_t)cold_n,
		.link_count = a->link_count,
	};
	unsigned fn = c64_artifact_fault_count(a);
	c64_fault_table *ftab = (fn || a->key.exact) ? shared_arena_fault_table(sa, fn) : nullptr;
	if ((fn || a->key.exact) && !ftab) {
		c64_mutex_unlock(&srx->lock);
		if (comp)
			c64_host_scratch_pop(comp, smark);
		return C64_ERR_NOMEM;
	}
	c64_fault_map fmap = {0};
	uint32_t split_off = rx.cold_base && rx.cold_size ? rx.size : 0;
	st = c64_fault_map_build_mapped(a, (uintptr_t)rx.base, (uintptr_t)rx.cold_base, split_off,
									omap, ftab, true, &fmap);
	if (comp)
		c64_host_scratch_pop(comp, smark);
	if (st != C64_OK) {
		c64_mutex_unlock(&srx->lock);
		return st;
	}

	sa->used += hot_n + padding;
	if (use_cold_hi)
		sa->cold_hi_used += cold_n;
	else
		sa->cold_used += cold_n;
	sa->cells += a->link_count;

	bool kills = a->kills_entry_flags;
	if (!kills && !e->jit->exact && !r->libc_thunk) {
		bool allow_mem = __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE);
		c64_cfg_node dn = {0};
		c64_jit_discover_ex(r, &dn, allow_mem);
		kills = dn.kills_flags;
	}
	*sb = (c64_shared_block){
		.key = c64_block_meta_from_key(&r->key),
		.rx = rx,
		.faults = fmap,
		.epoch = ++srx->publish_epoch,
		.page2_gen = page2_gen,
		.link_mode = link_mode,
		.page2_delta = page2_delta,
		.kills_flags = kills,
		.unguarded = r->unguarded,
		.baseline = a->is_baseline,
	};

	if (existing && !existing->dead) {
		existing->superseded = true;
		existing->dead = true;
		bool unpatched_old = false;
		for (unsigned k = 0; k < existing->rx.link_count; ++k) {
			c64_bound_link *ol = &existing->rx.links[k];
			if (ol->prev_ref) {
				if (ol->prev_ref & C64_LINK_PREV_HEAD)
					srx->incoming[ol->prev_ref & ~C64_LINK_PREV_HEAD] = ol->next_ref;
				else
					shared_link_ptr(srx, ol->prev_ref)->next_ref = ol->next_ref;
				if (ol->next_ref)
					shared_link_ptr(srx, ol->next_ref)->prev_ref = ol->prev_ref;
				ol->prev_ref = 0;
				ol->next_ref = 0;
			}
			shared_unpatch_link_locked(srx, ol, &unpatched_old);
		}
		if (unpatched_old)
			srx->unpatch_dirty = true;
	}

	/* Register outgoing links into shared incoming table and bind already-flushed targets. */
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_bound_link *l = &links[i];
		if (l->meta & C64_LINK_IS_PIC)
			continue;
		uint32_t bi = (uint32_t)shared_inc_bucket(l->pc);
		uint32_t ref = shared_link_ref(sa, l);
		uint32_t old = srx->incoming[bi];
		l->prev_ref = C64_LINK_PREV_HEAD | bi;
		l->next_ref = old;
		if (old)
			shared_link_ptr(srx, old)->prev_ref = ref;
		srx->incoming[bi] = ref;
	}
	shared_resolve_outgoing_locked(srx, sb, nullptr, nullptr);

	/* Ensure all written code bytes reach memory before publishing the block pointer. */
	__atomic_thread_fence(__ATOMIC_RELEASE);

	size_t nb = __atomic_load_n(&sa->block_count, __ATOMIC_RELAXED);
	__atomic_store_n(&sa->blocks[nb], sb, __ATOMIC_RELEASE);
	__atomic_store_n(&sa->block_count, nb + 1u, __ATOMIC_RELEASE);
	shared_arena_track_page(sa, p0);
	if (page2_delta)
		shared_arena_track_page(sa, (uint64_t)((int64_t)p0 + page2_delta));

	size_t pb = shared_pc_bucket(sb->key.pc.value);
	sb->pc_next = srx->pc_buckets[pb];
	srx->pc_buckets[pb] = sb;
	++srx->total_blocks;

	unsigned pn = __atomic_load_n(&srx->pending_count, __ATOMIC_RELAXED);
	if (pn < C64_SHARED_PENDING_FLUSH) {
		srx->pending[pn] = sb;
		if (pn == 0)
			__atomic_store_n(&srx->pending_polls, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&srx->pending_count, pn + 1u, __ATOMIC_RELEASE);
		++pn;
	}
	if (pn >= C64_SHARED_PENDING_FLUSH)
		c64_shared_flush_pending_locked(srx);

	fill_local_handle(e, srx, sb, out);
	c64_mutex_unlock(&srx->lock);
	return C64_OK;
#else
	(void)e;
	(void)r;
	(void)a;
	(void)locally_compiled;
	(void)check_source;
	(void)out;
	return C64_ERR_ENGINE_UNAVAILABLE;
#endif
}
