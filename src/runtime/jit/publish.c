#define _GNU_SOURCE
#include "core/base/arena.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
#include "runtime/jit/arena.h"
#include "compile/backend/rv64/rv64.h"
#include <stdlib.h>
#include <string.h>
#if C64_NATIVE
#include <sys/mman.h>
#include <unistd.h>
#endif

#if C64_NATIVE
static c64_status seal(c64_rx_slab *s) {
	if (!s->used)
		return C64_OK;
	if (s->arena) {
		/* The previous owner may have executed this VA on another hart.
			Flush after writing the first replacement batch, before publishing
			any entry. A local fence alone cannot complete this handoff. */
		if (s->arena->recycled) {
			uint8_t *base = s->arena->rx;
			if (c64_icache_flush_global(base, base + s->arena->code_bytes) ||
				c64_icache_syscall_blocked())
				return C64_ERR_INTERNAL;
			s->arena->recycled = false;
		}
		if (s->arena->owner) {
			s->arena->owner->icache_dirty = true;
			return C64_OK;
		}
		uint8_t *code = s->arena->rx;
		return c64_icache_flush_global(code, code + s->arena->code_bytes) ? C64_ERR_INTERNAL : C64_OK;
	}
	uint8_t *code = (uint8_t *)s + s->header;
	if (mprotect(code, s->used, PROT_READ | PROT_EXEC) || c64_icache_flush_global(code, code + s->used))
		return C64_ERR_INTERNAL;
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	size_t end = s->header + ((s->used + page - 1) & ~(page - 1));
	if (end < s->length && !munmap((uint8_t *)s + end, s->length - end))
		s->length = end;
	return C64_OK;
}

static void bind_jump(const c64_rx_slab *s, c64_bound_link *l, void *entry) {
	if (!entry)
		return;
	uint32_t *jump_rx = c64_slab_link_rx(s, l);
	intptr_t delta = (intptr_t)((uintptr_t)entry - (uintptr_t)jump_rx);
	if (delta < -1048576 || delta > 1048574)
		return;
	uint32_t *w = c64_slab_rw_word(s, jump_rx);
	unsigned op = *w & 127u;
	unsigned rd = (op == RV_JAL || op == RV_JALR) ? ((*w >> 7) & 31u) : 0u;
	*w = rv_j(rd, (int)delta);
	l->fixed_entry = entry;
}

/* A conditional exit can branch straight to a sealed same-slab successor
	when its original destination is just the other edge's unconditional JAL. */
static void bind_conditional(const c64_rx_slab *s, const c64_executable *rx) {
	if (rx->link_count != 2)
		return;
	const c64_bound_link *first = &rx->links[0], *second = &rx->links[1];
	if ((first->meta & C64_LINK_IS_PIC) || (second->meta & C64_LINK_IS_PIC) ||
		first->admit_delta != 0 || second->admit_delta != 0 || !second->fixed_entry)
		return;
	uint32_t *first_jump = c64_slab_link_rx(s, first);
	uint32_t *second_jump = c64_slab_link_rx(s, second);
	if ((void *)first_jump == rx->base || (void *)first_jump == rx->cold_base)
		return;
	uint32_t *site = first_jump - 1;
	uint32_t *wsite = c64_slab_rw_word(s, site);
	uint32_t word = *wsite;
	if ((word & 127) != RV_BRANCH)
		return;
	intptr_t old = (intptr_t)((uintptr_t)second_jump - (uintptr_t)site);
	intptr_t next = (intptr_t)((uintptr_t)second->fixed_entry - (uintptr_t)site);
	if (old < -4096 || old > 4094 || next < -4096 || next > 4094)
		return;
	unsigned f = word >> 12 & 7, a = word >> 15 & 31, b = word >> 20 & 31;
	if (word == rv_b(f, a, b, (int)old))
		*wsite = rv_b(f, a, b, (int)next);
}
/* Align short backward loop heads to a 32-byte fetch line on OoO RVA23 cores
	and keep short loops from straddling a 4 KiB page boundary. */
static size_t loop_padding(const c64_artifact *a, const uint16_t *off_map, uintptr_t base) {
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

static inline void rvc_bit_set(uint64_t *bits, uint32_t idx, uint32_t limit) {
	if (idx < limit)
		bits[idx >> 6] |= UINT64_C(1) << (idx & 63u);
}

static inline void rvc_bit_clear(uint64_t *bits, uint32_t idx, uint32_t limit) {
	if (idx < limit)
		bits[idx >> 6] &= ~(UINT64_C(1) << (idx & 63u));
}

uint32_t c64_rvc_plan_artifact(const c64_artifact *a, bool patchable_links,
							uint16_t *comp_out, uint16_t *off_map) {
	uint32_t wc = a->word_count;
	/* Only compress the hot prefix; out-of-line cold paths rarely execute and
		copy straight to cold storage via memcpy. */
	uint32_t hot_wc = (a->cold_offset && a->cold_offset < wc * 4u && !(a->cold_offset & 3u))
						? a->cold_offset / 4u
						: wc;
	size_t nwords = ((size_t)hot_wc + 63u) >> 6;
	uint64_t small_bits[8];
	size_t bmark = 0;
	uint64_t *bits_buf = nwords <= 4u
							? small_bits
							: c64_host_scratch_push(2u * nwords * sizeof(uint64_t), &bmark);
	if (!bits_buf)
		return 0u;
	uint64_t *pin32_bits = bits_buf;
	uint64_t *align4_bits = bits_buf + (nwords <= 4u ? 4u : nwords);
	memset(pin32_bits, 0, nwords * sizeof(uint64_t));
	memset(align4_bits, 0, nwords * sizeof(uint64_t));
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		const c64_reloc *r = &a->relocs[i];
		rvc_bit_set(pin32_bits, r->offset / 4u, hot_wc);
		if (r->kind == C64_RELOC_BRANCH && r->target < r->offset)
			rvc_bit_set(align4_bits, r->target / 4u, hot_wc);
	}
	bool link_inline[C64_LINKS];
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		if (l.target.value == UINT64_MAX) {
			link_inline[i] = false;
			uint32_t w = l.address / 4u;
			rvc_bit_set(pin32_bits, w, hot_wc);
			rvc_bit_set(pin32_bits, w + 1u, hot_wc);
			if (patchable_links)
				rvc_bit_set(align4_bits, w, hot_wc);
			continue;
		}
		bool compact = l.address == l.jump;
		bool in_place = rv_link_inline(a, l);
		link_inline[i] = in_place;
		uint32_t anchor_w = (in_place ? l.address : l.check) / 4u;
		rvc_bit_set(pin32_bits, anchor_w, hot_wc);
		rvc_bit_set(pin32_bits, anchor_w + 1u, hot_wc);
		if (compact && !in_place)
			rvc_bit_set(pin32_bits, anchor_w + 2u, hot_wc);
		uint32_t jump_w = l.jump / 4u;
		rvc_bit_set(pin32_bits, jump_w, hot_wc);
		if (patchable_links) {
			if (i == 0 && jump_w > 0 && (a->words[jump_w - 1u] & 127u) == RV_BRANCH)
				rvc_bit_set(align4_bits, jump_w - 1u, hot_wc);
			else
				rvc_bit_set(align4_bits, jump_w, hot_wc);
		}
		if (!compact) {
			uint32_t addr_w = l.address / 4u;
			rvc_bit_set(pin32_bits, addr_w, hot_wc);
			if (patchable_links)
				rvc_bit_set(align4_bits, addr_w, hot_wc);
		}
	}
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		if (l.target.value == UINT64_MAX) {
			rvc_bit_clear(align4_bits, l.address / 4u + 1u, hot_wc);
			continue;
		}
		bool compact = l.address == l.jump;
		bool in_place = link_inline[i];
		uint32_t anchor_w = (in_place ? l.address : l.check) / 4u;
		rvc_bit_clear(align4_bits, anchor_w + 1u, hot_wc);
		if (compact && !in_place)
			rvc_bit_clear(align4_bits, anchor_w + 2u, hot_wc);
	}
	uint32_t cur = rv_rvc_plan(a->words, hot_wc, pin32_bits, align4_bits, comp_out, off_map);
	if (bits_buf != small_bits)
		c64_host_scratch_pop(bits_buf, bmark);
	if (hot_wc < wc) {
		memset(comp_out + hot_wc, 0, (size_t)(wc - hot_wc) * sizeof(*comp_out));
		for (uint32_t i = hot_wc; i < wc; ++i) {
			off_map[i] = (uint16_t)cur;
			cur += 4u;
		}
		off_map[wc] = (uint16_t)cur;
	}
	return cur;
}
static bool relocate_split_word(uint32_t word, uint32_t kind, intptr_t delta, uint32_t *out) {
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

static inline uint8_t *split_ptr(uint8_t *hot, uint8_t *cold, size_t hot_n, uint32_t off) {
	return cold && off >= hot_n ? cold + (off - hot_n) : hot + off;
}
#endif

#if C64_NATIVE
static bool fits_auipc_jalr(intptr_t delta) {
	return !(delta & 1) && delta >= -(INT64_C(1) << 31) + 4096 &&
		delta <= (INT64_C(1) << 31) - 4096;
}

static void patch_far_auipc_jalr(uint32_t *rw, intptr_t delta, bool *dirty) {
	int lo = (int)((delta + 2048) & 4095) - 2048;
	unsigned hi = (unsigned)((delta - lo) / 4096) & 0xfffffu;
	uint32_t w0 = rv_u(RV_AUIPC, R_T1, hi);
	uint32_t w1 = rv_i(RV_JALR, 0, 0, R_T1, lo);
	if (__atomic_load_n(&rw[0], __ATOMIC_RELAXED) == w0 &&
		__atomic_load_n(&rw[1], __ATOMIC_RELAXED) == w1)
		return;
	__atomic_store_n(&rw[0], w0, __ATOMIC_RELEASE);
	__atomic_store_n(&rw[1], w1, __ATOMIC_RELEASE);
	*dirty = true;
}

static void restore_cell_load(uint32_t *rw, const uint8_t *rx, const c64_bound_link *l, bool *dirty) {
	intptr_t delta = (intptr_t)((uintptr_t)&l->entry - (uintptr_t)rx);
	int lo = (int)((delta + 2048) & 4095) - 2048;
	unsigned hi = (unsigned)((delta - lo) / 4096) & 0xfffffu;
	uint32_t w0 = rv_u(RV_AUIPC, R_T1, hi);
	uint32_t w1 = rv_i(RV_LOAD, R_T2, 3, R_T1, lo);
	if (__atomic_load_n(&rw[0], __ATOMIC_RELAXED) != w0) {
		__atomic_store_n(&rw[0], w0, __ATOMIC_RELEASE);
		*dirty = true;
	}
	if (__atomic_load_n(&rw[1], __ATOMIC_RELAXED) != w1) {
		__atomic_store_n(&rw[1], w1, __ATOMIC_RELEASE);
		*dirty = true;
	}
}
#endif

void c64_link_patch(c64_jit *j, c64_bound_link *l, void *target) {
#if C64_NATIVE
	if (!l || !(l->meta & C64_LINK_HAS_RW) || !j || l->arena_id == C64_LINK_NO_ARENA ||
		c64_icache_syscall_blocked() || !c64_icache_patch_coherent())
		return;
	c64_rx_arena *ar = j->arena_slots[l->arena_id];
	if (!ar || !ar->rw)
		return;
	uint32_t *jump_rx = (uint32_t *)(void *)(ar->rx + l->jump_off);
	uint32_t *jump_rw = (uint32_t *)(void *)(ar->rw + l->jump_off);
	bool is_in_place = (l->orig_word & 127u) == RV_AUIPC;
	bool is_jal = (l->orig_word & 127u) == RV_JAL;
	bool is_call = is_jal && ((l->orig_word >> 7) & 31u) == R_RA;
	uint32_t *stub_rx = nullptr, *stub_rw = nullptr;
	if (is_jal && l->miss && (uintptr_t)l->miss >= (uintptr_t)ar->rx + 12u &&
		(uintptr_t)l->miss <= (uintptr_t)(ar->rx + ar->code_bytes)) {
		uintptr_t srx = (uintptr_t)l->miss - 12u;
		if (!(srx & 3u) && (c64_load_le32((const uint8_t *)srx) & 127u) == RV_AUIPC) {
			stub_rx = (uint32_t *)srx;
			stub_rw = (uint32_t *)(void *)(ar->rw + (srx - (uintptr_t)ar->rx));
		}
	}
	if (target) {
		intptr_t delta = (intptr_t)target - (intptr_t)jump_rx;
		if (delta >= -1048576 && delta <= 1048574 && !(delta & 1)) {
			unsigned rd = is_call ? R_RA : 0u;
			uint32_t w = rv_j(rd, (int)delta);
			if (w) {
				if (!(l->meta & C64_LINK_PATCHED) ||
					__atomic_load_n(jump_rw, __ATOMIC_RELAXED) != w) {
					__atomic_store_n(jump_rw, w, __ATOMIC_RELEASE);
					j->icache_dirty = true;
				}
				l->meta |= C64_LINK_PATCHED;
				return;
			}
		} else if (is_in_place && l->jump_off + 8u <= ar->code_bytes && fits_auipc_jalr(delta)) {
			/* Thread-private arena: patch 2-word PC-relative auipc+jalr (+/-2 GiB)
				directly in place to avoid cell D-cache loads and indirect BTB misses. */
			patch_far_auipc_jalr(jump_rw, delta, &j->icache_dirty);
			l->meta |= C64_LINK_PATCHED;
			return;
		} else if (stub_rw) {
			intptr_t sdelta = (intptr_t)target - (intptr_t)stub_rx;
			if (fits_auipc_jalr(sdelta)) {
				if (__atomic_load_n(jump_rw, __ATOMIC_RELAXED) != l->orig_word) {
					__atomic_store_n(jump_rw, l->orig_word, __ATOMIC_RELEASE);
					j->icache_dirty = true;
				}
				patch_far_auipc_jalr(stub_rw, sdelta, &j->icache_dirty);
				l->meta |= C64_LINK_PATCHED;
				return;
			}
		}
	}
	if (l->meta & C64_LINK_PATCHED) {
		if (is_in_place && l->jump_off + 8u <= ar->code_bytes) {
			restore_cell_load(jump_rw, (const uint8_t *)jump_rx, l, &j->icache_dirty);
		} else {
			if (__atomic_load_n(jump_rw, __ATOMIC_RELAXED) != l->orig_word) {
				__atomic_store_n(jump_rw, l->orig_word, __ATOMIC_RELEASE);
				j->icache_dirty = true;
			}
			if (stub_rw)
				restore_cell_load(stub_rw, (const uint8_t *)stub_rx, l, &j->icache_dirty);
		}
		l->meta &= ~C64_LINK_PATCHED;
	}
#else
	(void)j;
	(void)l;
	(void)target;
#endif
}

void c64_link_patch_pic_mega(c64_jit *j, c64_bound_link *l) {
#if C64_NATIVE
	if (!j || !l || !(l->meta & C64_LINK_IS_PIC))
		return;
	l->orig_word = 1u;
	if (l->arena_id == C64_LINK_NO_ARENA || l->admit_delta <= 0 || (l->admit_delta & 1) ||
		c64_icache_syscall_blocked() || !c64_icache_patch_coherent())
		return;
	c64_rx_arena *ar = j->arena_slots[l->arena_id];
	if (!ar || !ar->rw || (l->jump_off & 3u) || l->jump_off + 4u > ar->code_bytes)
		return;
	uint32_t *rw = (uint32_t *)(void *)(ar->rw + l->jump_off);
	int32_t target_delta = l->admit_delta;
	uint32_t tramp_off = l->jump_off + (uint32_t)target_delta;
	if (tramp_off + 4u <= ar->code_bytes) {
		uint32_t tw = c64_load_le32(ar->rx + tramp_off);
		if ((tw & 0xfffu) == RV_JAL) {
			uint32_t raw = (((tw >> 31) & 1u) << 20) | (((tw >> 21) & 0x3ffu) << 1) |
						(((tw >> 20) & 1u) << 11) | (((tw >> 12) & 0xffu) << 12);
			int32_t jimm = (int32_t)(raw << 11) >> 11;
			int32_t combined = target_delta + jimm;
			if (combined >= -1048576 && combined <= 1048574 && !(combined & 1))
				target_delta = combined;
		}
	}
	uint32_t jw = rv_j(0, target_delta);
	if (__atomic_load_n(rw, __ATOMIC_RELAXED) != jw) {
		__atomic_store_n(rw, jw, __ATOMIC_RELEASE);
		j->icache_dirty = true;
	}
#else
	(void)j;
	(void)l;
#endif
}

c64_status c64_seal_batch(c64_jit *j, c64_jit_block *blocks, unsigned count) {
	j->batching = false;
	j->batch_cap = 0;
#if C64_NATIVE
	c64_rx_slab *s = j->building;
	if (!s)
		return C64_OK;
	j->building = nullptr;
	for (unsigned i = 0; i < count; ++i) {
		const c64_executable *rx = &blocks[i].rx;
		if (rx->slab != s)
			continue;
		for (unsigned k = 0; k < rx->link_count; ++k) {
			c64_bound_link *l = &rx->links[k];
			if (l->meta & C64_LINK_IS_PIC)
				continue;
			uint32_t *jump_rx = c64_slab_link_rx(s, l);
			for (unsigned t = 0; t < count; ++t)
				if (blocks[t].rx.base && blocks[t].rx.slab == s &&
					blocks[t].key.pc.value == l->pc) {
					bool local = (l->pc >> 12) == (blocks[i].key.pc.value >> 12);
					if ((local && (!(l->meta & C64_LINK_NEEDS_FLAGS) || blocks[t].kills_flags)) ||
						l->admit_delta != 0) {
						bind_jump(s, l, blocks[t].rx.base);
						if (l->fixed_entry)
							l->meta &= ~C64_LINK_HAS_RW;
					}
					if (l->admit_delta != 0 && l->fixed_entry && local)
						*c64_slab_rw_word(s, jump_rx + l->admit_delta) =
							rv_i(RV_IMM, R_T0, 0, R_T3, -(int)blocks[t].key.count);
					break;
				}
		}
		bind_conditional(s, rx);
	}
	c64_status st = seal(s);
	c64_slab_release(s);
	return st;
#else
	(void)blocks;
	(void)count;
	return C64_OK;
#endif
}

c64_status c64_publish_links_mapped(const c64_artifact *a, c64_jit *j, bool locally_compiled,
									c64_executable *out, uint16_t *off_map, bool *compressed) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = (c64_executable){0};
	if (compressed)
		*compressed = false;
	if (!locally_compiled) {
		c64_status valid = c64_artifact_validate(a);
		if (valid != C64_OK)
			return valid;
	}
#if C64_NATIVE
	unsigned isa = j ? j->isa : 0;
	if (!j) {
		c64_host_caps caps = c64_host_capabilities();
		isa = caps.scalar_isa | caps.ext_isa | (caps.vlenb ? C64_RVV : 0u);
	}
	if ((a->key.flags & (C64_SCALAR_ISA | C64_RVV | C64_EXT_ISA) & ~isa) ||
		(!locally_compiled && !c64_baseline_matches(a)))
		return C64_ERR_FORMAT;
	bool use_rvc = off_map != nullptr && rv_rvc_enabled() && !(a->is_baseline && j && j->shared);
	size_t cmark = 0;
	uint16_t *comp = use_rvc ? c64_host_scratch_push((size_t)a->word_count * sizeof(*comp), &cmark) : nullptr;
	if (use_rvc && !comp)
		return C64_ERR_NOMEM;
	size_t raw_n = (size_t)a->word_count * 4u;
	size_t n = use_rvc ? (size_t)c64_rvc_plan_artifact(a, true, comp, off_map) : raw_n;
	const uint16_t *omap = use_rvc ? off_map : nullptr;
	if (compressed)
		*compressed = use_rvc;
	bool batch = j && j->batching;
	c64_rx_slab *s = batch ? j->building : nullptr;
	if (!s) {
		unsigned cap = batch && j->batch_cap && j->batch_cap <= C64_JIT_BATCH ? j->batch_cap : 1u;
		if (j) {
			/* Keep every block of one batch inside a single c64_rx_slab so
				intra-slab direct jumps and set eviction stay atomic. */
			size_t need_code = batch ? (size_t)cap * 1024u : n;
			size_t min_code = batch ? n + C64_PAGE_SIZE : n;
			if (need_code < min_code)
				need_code = min_code;
			if (need_code > 32768u && min_code <= 32768u)
				need_code = 32768u;
			unsigned need_links = batch ? cap * 3u : a->link_count;
			if (need_links < a->link_count)
				need_links = a->link_count;
			if (need_links > 128u)
				need_links = 128u;
			s = c64_arena_new_slab(j, need_code, need_links, a->is_baseline);
		}
		if (!s)
			s = c64_slab_alloc_single(batch, batch ? j->batch_cap : 1u, n);
		if (!s) {
			if (comp)
				c64_host_scratch_pop(comp, cmark);
			return C64_ERR_NOMEM;
		}
		s->batched = batch && cap > 1;
		if (batch)
			j->building = s;
	}
	c64_status st = C64_OK;
	c64_rx_arena *ar = s->arena;
	size_t avail = ar ? c64_arena_hot_avail(ar) : s->length - s->header - s->used;
	unsigned avail_links = ar ? ar->max_cells - ar->cells : s->max_cells - s->cells;
	if (avail < n || avail_links < a->link_count)
		st = C64_ERR_CAPACITY;
	size_t rx_off = ar ? ar->hot_off + ar->used : 0;
	uint8_t *rx_base = ar ? ar->rx + rx_off : (uint8_t *)s + s->header + s->used;
	uint8_t *rw_base = ar ? ar->rw + rx_off : rx_base;
	size_t padding = (batch || ar) ? loop_padding(a, omap, (uintptr_t)rx_base) : 0;
	if (st == C64_OK && padding <= avail - n) {
		rx_base += padding;
		rw_base += padding;
	} else
		padding = 0;
	bool split = st == C64_OK && ar && a->cold_offset && a->cold_offset < raw_n &&
				!(a->cold_offset & 3);
	uint32_t cold_word = split ? a->cold_offset / 4u : a->word_count;
	size_t mapped_cold_off = split ? (use_rvc ? (size_t)off_map[cold_word] : (size_t)a->cold_offset) : n;
	bool use_cold_hi = false;
	if (split && ar->hot_off) {
		size_t cold_cand = n - mapped_cold_off;
		size_t hot_start = ar->hot_off + ar->used + padding;
		size_t hot_end = hot_start + mapped_cold_off;
		bool lo_ok = cold_cand <= ar->hot_off - ar->cold_used &&
					hot_end - (ar->hot_off - ar->cold_used - cold_cand) <= 1048570u;
		bool hi_ok = !lo_ok && cold_cand <= ar->code_bytes - ar->hot_limit - ar->cold_hi_used &&
					(ar->hot_limit + ar->cold_hi_used + cold_cand) - hot_start <= 1048570u;
		if (hi_ok)
			use_cold_hi = true;
		else if (!lo_ok)
			split = false;
	}
	if (split) {
		for (uint32_t i = 0; i < a->reloc_count; ++i) {
			const c64_reloc *r = &a->relocs[i];
			if (r->kind == C64_RELOC_BRANCH &&
				((r->offset < a->cold_offset) != (r->target < a->cold_offset))) {
				split = false;
				break;
			}
		}
	}
	size_t hot_n = split ? mapped_cold_off : n;
	size_t cold_n = split ? n - hot_n : 0;
	size_t cold_off = 0;
	if (split)
		cold_off = use_cold_hi
						? ar->hot_limit + ar->cold_hi_used
						: (ar->hot_off ? ar->hot_off : ar->code_bytes) - ar->cold_used - cold_n;
	uint8_t *cold_rx = split ? ar->rx + cold_off : nullptr;
	uint8_t *cold_rw = split ? ar->rw + cold_off : nullptr;
	if (st == C64_OK) {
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
	}
	if (comp)
		c64_host_scratch_pop(comp, cmark);
	for (uint32_t i = 0; st == C64_OK && i < a->reloc_count; ++i) {
		const c64_reloc *r = &a->relocs[i];
		uint32_t w;
		if (split || use_rvc) {
			uint32_t m_off = use_rvc ? (uint32_t)off_map[r->offset / 4u] : r->offset;
			uint32_t m_tgt = use_rvc ? (uint32_t)off_map[r->target / 4u] : r->target;
			uint8_t *src_rx = split_ptr(rx_base, cold_rx, hot_n, m_off);
			uint8_t *dst_rx = split_ptr(rx_base, cold_rx, hot_n, m_tgt);
			intptr_t delta = (intptr_t)((uintptr_t)dst_rx - (uintptr_t)src_rx);
			if (!relocate_split_word(a->words[r->offset / 4], r->kind, delta, &w))
				st = C64_ERR_FORMAT;
			else
				c64_store_le32(split_ptr(rw_base, cold_rw, hot_n, m_off), w);
		} else if (!c64_relocate_word(a->words[r->offset / 4], r, &w))
			st = C64_ERR_FORMAT;
		else
			c64_store_le32(rw_base + r->offset, w);
	}
	c64_bound_link *links =
		ar ? (c64_bound_link *)(void *)ar->base + ar->cells : s->links + s->cells;
	uint8_t *code_origin = ar ? ar->rx : (uint8_t *)(void *)s + s->header;
	uint16_t ar_id = ar ? ar->id : C64_LINK_NO_ARENA;
	for (uint32_t i = 0; st == C64_OK && i < a->link_count; ++i) {
		c64_direct_link l = a->links[i];
		c64_bound_link *cell = &links[i];
		uint32_t m_addr = use_rvc ? (uint32_t)off_map[l.address / 4u] : l.address;
		uint32_t m_jump = use_rvc ? (uint32_t)off_map[l.jump / 4u] : l.jump;
		uint32_t m_check = use_rvc ? (uint32_t)off_map[l.check / 4u] : l.check;
		if (l.target.value == UINT64_MAX) {
			bool companion = i > 0 && a->links[i - 1u].target.value == UINT64_MAX &&
							a->links[i - 1u].address == l.address;
			uint8_t *anchor_rx = split_ptr(rx_base, cold_rx, hot_n, m_addr);
			uint8_t *anchor_rw = split_ptr(rw_base, cold_rw, hot_n, m_addr);
			if (companion || !(a->key.flags & (C64_OPEN_BUDGET | C64_SINGLE_PIC))) {
				*cell = (c64_bound_link){.count = UINT64_MAX,
										.entry = nullptr,
										.pc = 0u,
										.arena_id = C64_LINK_NO_ARENA,
										.meta = C64_LINK_IS_PIC};
			} else {
				bool is_call = (l.address / 4u + 5u < a->word_count) &&
								a->words[l.address / 4u + 5u] != rv_i(RV_JALR, 0, 0, R_T2, 0);
				void *empty = j && j->trampoline.base
								? (uint8_t *)j->trampoline.base + j->ras_offset +
									(is_call ? RV_PIC_CALL_EMPTY : 0)
								: nullptr;
				int16_t mega_delta = 0;
				if (l.check > l.address && m_check > m_addr && m_check - m_addr <= 32766u &&
					!((m_check - m_addr) & 1u))
					mega_delta = (int16_t)(m_check - m_addr);
				*cell = (c64_bound_link){.count = ar_id == C64_LINK_NO_ARENA ? 8u : 0u,
										.entry = empty,
										.pc = 1,
										.fixed_entry = empty,
										.miss = (void *)(uintptr_t)1,
										.jump_off = (uint32_t)((uintptr_t)anchor_rx - (uintptr_t)code_origin),
										.orig_word = ar_id == C64_LINK_NO_ARENA ? 1u : 0u,
										.arena_id = ar_id,
										.admit_delta = mega_delta,
										.meta = C64_LINK_IS_PIC | (is_call ? C64_LINK_IS_CALL : 0u)};
			}
			if (!companion) {
				intptr_t delta = (intptr_t)((uintptr_t)cell - (uintptr_t)anchor_rx);
				int low = (int)((delta + 2048) & 4095) - 2048;
				unsigned high = (unsigned)((delta - low) / 4096) & 0xfffff;
				c64_store_le32(anchor_rw, rv_u(RV_AUIPC, R_T1, high));
				c64_store_le32(anchor_rw + 4, rv_i(RV_IMM, R_T1, 0, R_T1, low));
			}
			continue;
		}
		intptr_t delta_words = ((intptr_t)m_addr - (intptr_t)m_jump) / 4;
		uint8_t *jump_rx = split_ptr(rx_base, cold_rx, hot_n, m_jump);
		uint8_t *jump_rw = split_ptr(rw_base, cold_rw, hot_n, m_jump);
		*cell = (c64_bound_link){.count = UINT64_MAX,
								.pc = l.target.value,
								.jump_off = (uint32_t)((uintptr_t)jump_rx - (uintptr_t)code_origin),
								.arena_id = ar_id,
								.admit_delta = (int16_t)delta_words};
		bool compact = l.address == l.jump;
		bool in_place = rv_link_inline(a, l);
		if (compact) {
			cell->miss = split_ptr(rx_base, cold_rx, hot_n, m_check) + (in_place ? 0 : 12);
			cell->entry = cell->miss;
			if (a->deferred_edges & (1u << i))
				cell->meta |= C64_LINK_NEEDS_FLAGS;
		}
		uintptr_t field = compact ? (uintptr_t)&cell->entry : (uintptr_t)cell;
		uint32_t anchor_off = in_place ? m_addr : m_check;
		uint8_t *anchor_rx = split_ptr(rx_base, cold_rx, hot_n, anchor_off);
		uint8_t *anchor_rw = split_ptr(rw_base, cold_rw, hot_n, anchor_off);
		intptr_t delta = (intptr_t)(field - (uintptr_t)anchor_rx);
		int low = (int)((delta + 2048) & 4095) - 2048;
		unsigned high = (unsigned)((delta - low) / 4096) & 0xfffff;
		c64_store_le32(anchor_rw, rv_u(RV_AUIPC, R_T1, high));
		c64_store_le32(anchor_rw + 4, compact ? rv_i(RV_LOAD, R_T2, 3, R_T1, low) :
												rv_i(RV_IMM, R_T1, 0, R_T1, low));
		bool is_jal = compact && !in_place && (c64_load_le32(jump_rw) & 127u) == RV_JAL;
		if (compact && ar && c64_icache_patch_coherent() &&
			(in_place || is_jal || (cell->meta & C64_LINK_NEEDS_FLAGS))) {
			cell->meta |= C64_LINK_HAS_RW;
			cell->orig_word = c64_load_le32(jump_rw);
		}
		if (j && !compact) {
			size_t tidx = rv_chain_slot(cell->pc);
			size_t tpg = (tidx * sizeof(c64_chain_entry)) >> 12;
			if (j->table_pages[tpg >> 6] & (UINT64_C(1) << (tpg & 63u))) {
				for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w) {
					const c64_chain_entry *target = &j->table[tidx + w];
					if (target->entry && target->pc == cell->pc) {
						bind_jump(s, cell, target->entry);
						break;
					}
				}
			}
		}
	}
	if (st == C64_OK) {
		if (ar) {
			c64_rx_prefault_range(rx_base, hot_n);
			if (cold_n)
				c64_rx_prefault_range(cold_rx, cold_n);
			ar->used += hot_n + padding;
			if (use_cold_hi)
				ar->cold_hi_used += cold_n;
			else
				ar->cold_used += cold_n;
			ar->live_bytes += n + padding;
			ar->cells += a->link_count;
		} else
			s->cells += a->link_count;
		s->used += n + padding;
		if (!batch)
			st = seal(s);
	}
	if (st == C64_OK) {
		++s->references;
		*out = (c64_executable){.base = rx_base, .cold_base = cold_rx, .size = (uint32_t)hot_n,
								.cold_size = (uint32_t)cold_n, .slab = s, .links = links,
								.link_count = a->link_count};
	}
	if (!batch)
		c64_slab_release(s);
	return st;
#else
	(void)j;
	(void)off_map;
	return C64_ERR_ENGINE_UNAVAILABLE;
#endif
}

c64_status c64_publish_links(const c64_artifact *a, c64_jit *j, bool locally_compiled,
							c64_executable *out) {
	return c64_publish_links_mapped(a, j, locally_compiled, out, nullptr, nullptr);
}

c64_status c64_publish(const c64_artifact *a, c64_executable *out) {
	return c64_publish_links(a, nullptr, false, out);
}

c64_status c64_publish_words(const uint32_t *words, size_t count, c64_executable *out) {
#if C64_NATIVE
	if (!count || count > C64_CODE_WORDS)
		return C64_ERR_ARGUMENT;
	size_t n = count * 4;
	uint8_t *p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return C64_ERR_NOMEM;
	for (size_t i = 0; i < count; ++i)
		c64_store_le32(p + 4 * i, words[i]);
	if (mprotect(p, n, PROT_READ | PROT_EXEC) || c64_icache_flush_global(p, p + n)) {
		munmap(p, n);
		return C64_ERR_INTERNAL;
	}
	*out = (c64_executable){.base = p, .size = (uint32_t)n};
	return C64_OK;
#else
	(void)words;
	(void)count;
	(void)out;
	return C64_ERR_ENGINE_UNAVAILABLE;
#endif
}

uint64_t c64_native_call(const c64_executable *rx, c64_native_frame *frame, uint64_t limit) {
#if C64_NATIVE
	if (frame && frame->jit && frame->jit->icache_dirty) {
		if (c64_icache_flush_thread())
			return C64_EXIT_INTERNAL;
		frame->jit->icache_dirty = false;
	}
	c64_native_fn entry;
	static_assert(sizeof(entry) == sizeof(rx->base));
	memcpy(&entry, &rx->base, sizeof(entry));
	return entry(frame, limit);
#else
	(void)rx;
	(void)frame;
	(void)limit;
	return C64_EXIT_INTERNAL;
#endif
}

void c64_unpublish(c64_executable *rx) {
#if C64_NATIVE
	if (rx->slab)
		c64_slab_release(rx->slab);
	else if (rx->base)
		munmap(rx->base, rx->size);
#endif
	*rx = (c64_executable){0};
}
