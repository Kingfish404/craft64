#include "compile/backend/rv64/emitter.h"
#include "core/base/arena.h"
#include <string.h>

/* Hoist joint address-range and natural-alignment checks for SP-based multi-store
	blocks (e.g., prologues) and explicitly aligned loop stores without forcing
	alignment faults on unaligned general-purpose pointers. */
static void loop_alignment(rv_emitter *e, const c64_ir *u) {
	if (!rv_has(e, C64_GUARD))
		return;
	bool strict_align = rv_has(e, C64_STRICT_ALIGN);
	bool skip_gen =
		(rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
	c64_guest_pc targets[2];
	size_t n = c64_ir_successors(&u->term, targets);
	bool self = false;
	for (size_t i = 0; i < n; ++i)
		self |= targets[i].value == u->entry.value;
	if (skip_gen && !self && !strict_align)
		return;
	unsigned sp_accesses = 0;
	uint32_t vec_writes = 0;
	if (u->vector_prefix) {
		for (uint32_t i = 0; i < u->instructions; ++i) {
			c64_helper h;
			if (u->origins[i].opcode == C64_OP_SIMD && rv_origin_helper(e, i, &h))
				vec_writes |= h.effects.write_gpr;
		}
	}
	if (!skip_gen || strict_align) {
		for (uint32_t i = 0; i < u->count; ++i) {
			const c64_ir_op *p = &u->ops[i];
			c64_pointer_proof proof;
			bool ok_tag = p->tag == C64_IR_STORE || (strict_align && p->tag == C64_IR_LOAD);
			if (!ok_tag || p->size <= 1 || p->alignment > p->size ||
				!c64_ir_pointer_proof(u, p, false, rv_aperture(e), &proof) || proof.constant ||
				(proof.offset & (p->size - 1)))
				continue;
			unsigned g = u->ops[u->definitions[proof.base - 1]].reg;
			if (vec_writes & (UINT32_C(1) << g))
				continue;
			if (g == 31)
				++sp_accesses;
		}
	}
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		c64_pointer_proof proof;
		bool ok_tag = p->tag == C64_IR_STORE || (strict_align && p->tag == C64_IR_LOAD);
		if (!ok_tag || p->size <= 1 || p->alignment > p->size ||
			!c64_ir_pointer_proof(u, p, false, rv_aperture(e), &proof) || proof.constant ||
			(proof.offset & (p->size - 1)))
			continue;
		unsigned g = u->ops[u->definitions[proof.base - 1]].reg;
		if (vec_writes & (UINT32_C(1) << g))
			continue;
		/* In skip_gen mode scalar stores never need page-crossing checks, so only
			hoist explicit alignment requirements (p->alignment > 1) unless strict_align
			needs natural-alignment hoisting on SP loads/stores. */
		bool hoist_sp = (!skip_gen || strict_align) && g == 31 && (self || sp_accesses >= 2);
		bool hoist_aligned = self && p->tag == C64_IR_STORE && p->alignment >= p->size;
		if (!hoist_sp && !hoist_aligned)
			continue;
		e->aligned[i] = true;
		e->aligned_bases |= UINT32_C(1) << g;
		if (p->size > e->alignment)
			e->alignment = p->size;
	}
	bool sp_written = (vec_writes & (UINT32_C(1) << 31)) != 0;
	for (uint32_t i = 0; i < u->count && !sp_written; ++i)
		if (u->ops[i].tag == C64_IR_WRITE && u->ops[i].reg == 31)
			sp_written = true;
	if ((self || strict_align) && u->vector_prefix && !sp_written) {
		for (uint32_t i = 0; i < u->instructions; ++i) {
			c64_helper h;
			if (u->origins[i].opcode == C64_OP_SIMD &&
				rv_origin_classify(e, i, &h) &&
				((!h.load && h.count > 1) || (strict_align && h.count && h.size > 1)) &&
				h.rn == 31 && !h.register_post && h.address_mode != C64_ADDR_REGISTER) {
				unsigned req = (!h.load && h.count > 1)
									? (unsigned)h.count * h.size
									: (h.size == 16 ? 8u : (unsigned)h.size);
				if (req <= 16 && (h.offset & ((uint64_t)req - 1)) == 0) {
					e->aligned_bases |= UINT32_C(1) << 31;
					if (req > e->alignment)
						e->alignment = req;
				}
			}
		}
	}
}

static bool cmn_const_signed(const c64_ir *u, const c64_ir_op *fp, c64_condition cond) {
	if ((fp->tag != C64_IR_FLAGS && fp->tag != C64_IR_COND_FLAGS) || fp->mode || !fp->b)
		return false;
	if (cond < C64_GE || cond > C64_LE)
		return false;
	const c64_ir_op *rb = &u->ops[u->definitions[fp->b - 1]];
	if (rb->tag != C64_IR_CONST)
		return false;
	uint64_t val = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
	uint64_t msb = fp->type == C64_I32 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
	return val != msb;
}

static bool side_cond_fuses(const c64_ir *u, const c64_ir_op *fp, c64_condition cond) {
	bool sign = cond == C64_MI || cond == C64_PL;
	bool order = cond == C64_CS || cond == C64_CC || (cond >= C64_HI && cond <= C64_LE);
	bool sub = (fp->tag == C64_IR_FLAGS || fp->tag == C64_IR_COND_FLAGS) && fp->mode;
	bool add_carry =
		fp->tag == C64_IR_FLAGS && !fp->mode && fp->c && (cond == C64_CS || cond == C64_CC);
	return cond <= C64_NE || sign || (sub && order) || add_carry || cmn_const_signed(u, fp, cond);
}

static bool simd_flag_fuses(const c64_ir *u, const c64_ir_op *fp, const c64_helper *h) {
	if (h->id == C64_H_FCSEL)
		return (h->size == 4 || h->size == 8) &&
				side_cond_fuses(u, fp, (c64_condition)((h->word >> 12) & 15));
	if (h->id == C64_H_ADC || h->id == C64_H_ADCS || h->id == C64_H_SBC || h->id == C64_H_SBCS)
		return side_cond_fuses(u, fp, C64_CS);
	return false;
}

static bool addr_updates_same_gpr(const c64_ir *u, uint32_t load_idx, const c64_ir_op *addr) {
	if (!addr->a || !addr->dst)
		return false;
	uint32_t def_idx = u->definitions[addr->dst - 1];
	uint32_t base_idx = u->definitions[addr->a - 1];
	const c64_ir_op *base = &u->ops[base_idx];
	unsigned g = 32;
	if (base->tag == C64_IR_IMPORT) {
		g = base->reg;
	} else {
		for (uint32_t k = base_idx + 1; k < def_idx; ++k)
			if (u->ops[k].tag == C64_IR_WRITE && u->ops[k].a == addr->a) {
				g = u->ops[k].reg;
				break;
			}
	}
	if (g >= 32)
		return false;
	bool live_in_g = false;
	for (uint32_t k = def_idx + 1; k < load_idx; ++k)
		if (u->ops[k].tag == C64_IR_WRITE && u->ops[k].reg == g)
			live_in_g = u->ops[k].a == addr->dst;
	return live_in_g;
}

static void regalloc_fold_address_bases(rv_emitter *e, const c64_ir *u) {
	c64_ir_last_uses(u, e->last);
	rv_patterns(e, u);
	if (e->chain)
		c64_ir_dead_flags(u, e->dead_flags);
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) || !rv_has(e, C64_DIRECT_VA))
			continue;
		const c64_ir_op *addr = &u->ops[u->definitions[p->a - 1]];
		const c64_ir_op *best_addr = addr;
		int64_t best_off = 0;
		uint64_t off = 0;
		for (;;) {
			if (addr->tag == C64_IR_OFFSET) {
				off += addr->imm;
				addr = &u->ops[u->definitions[addr->a - 1]];
			} else if (addr->tag == C64_IR_ADDRESS) {
				addr = &u->ops[u->definitions[addr->a - 1]];
			} else if (addr->tag == C64_IR_ADD && addr->type == C64_I64 && addr->b &&
						u->ops[u->definitions[addr->b - 1]].tag == C64_IR_CONST) {
				if (off == c64_sign_extend(off, 12) && addr_updates_same_gpr(u, i, addr))
					break;
				off += u->ops[u->definitions[addr->b - 1]].imm;
				addr = &u->ops[u->definitions[addr->a - 1]];
			} else if (addr->tag == C64_IR_SUB && addr->type == C64_I64 && addr->b &&
						u->ops[u->definitions[addr->b - 1]].tag == C64_IR_CONST) {
				if (off == c64_sign_extend(off, 12) && addr_updates_same_gpr(u, i, addr))
					break;
				off -= u->ops[u->definitions[addr->b - 1]].imm;
				addr = &u->ops[u->definitions[addr->a - 1]];
			} else {
				break;
			}
			if (off == c64_sign_extend(off, 12)) {
				best_addr = addr;
				best_off = (int64_t)off;
			}
		}
		e->address_base[i] = best_addr->dst;
		e->displacement[i] = (int16_t)best_off;
		if (e->last[e->address_base[i] - 1] < i)
			e->last[e->address_base[i] - 1] = i;
	}
}

static unsigned regalloc_setup_pool_and_guards(rv_emitter *e, const c64_ir *u,
											uint8_t guest[32], unsigned pool[RV_LOCAL_REGS]) {
	unsigned size = 0;
	/* The capsule map is fixed throughout allocation. Invert it once for
		both scratch availability and the lifetime checks on aliased imports. */
	if (e->chain) {
		memset(guest, 32, 32);
		for (unsigned g = 0; g < 32; ++g)
			guest[e->art->host[g]] = (uint8_t)g;
		for (unsigned r = R_A5; r <= (rv_a7_free(e) ? R_A7 : R_A6); ++r)
			if (guest[r] == 32 && r != e->bias_reg && r != e->hi_win_reg &&
				r != e->hi_win_cache_reg[0] && r != e->hi_win_cache_reg[1])
				pool[size++] = r;
		if (rv_skip_budget(e) && guest[R_T3] == 32 && R_T3 != e->hi_win_reg &&
			R_T3 != e->hi_win_cache_reg[0] && R_T3 != e->hi_win_cache_reg[1])
			pool[size++] = R_T3;
		loop_alignment(e, u);
		if (!u->vector_prefix && rv_has(e, C64_GUARD)) {
			c64_guest_pc gt[2];
			size_t gn = c64_ir_successors(&u->term, gt);
			bool gself = false;
			for (size_t s = 0; s < gn; ++s)
				gself |= gt[s].value == u->entry.value;
			bool defer_post_side = !gself && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) &&
									!e->art->key.exact;
			bool past_side = false;
			uint32_t pre_side_ptrs = 0;
			for (uint32_t i = 0; i < u->count; ++i) {
				const c64_ir_op *p = &u->ops[i];
				if (p->tag == C64_IR_SIDE_EXIT) {
					bool is_int = false;
					for (uint32_t o = 0; o < u->instructions; ++o)
						if (u->origins[o].pc.value == p->imm) {
							is_int = true;
							break;
						}
					if (!is_int)
						past_side = true;
					continue;
				}
				c64_pointer_proof proof;
				if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) ||
					!c64_ir_pointer_proof(u, p, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof))
					continue;
				if (defer_post_side && past_side && !proof.constant && !proof.indexed &&
					p->origin > 0) {
					unsigned bg = u->ops[u->definitions[proof.base - 1]].reg;
					if (!(pre_side_ptrs & (UINT32_C(1) << bg)) &&
						!(e->aligned_bases & (UINT32_C(1) << bg)) &&
						(!pre_side_ptrs || !e->art->host[bg]))
						continue;
				}
				e->guarded[i] = true;
				if (!past_side) {
					if (!proof.constant)
						pre_side_ptrs |= UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg;
					if (proof.index)
						pre_side_ptrs |= UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg;
				}
			}
		} else if (!u->vector_prefix && rv_has(e, C64_DIRECT_VA)) {
			uint64_t ap = rv_aperture(e);
			for (uint32_t i = 0; i < u->count; ++i) {
				const c64_ir_op *p = &u->ops[i];
				if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
					continue;
				const c64_ir_op *ad = &u->ops[u->definitions[p->a - 1]];
				if (ad->tag == C64_IR_CONST && ad->imm < ap && p->size <= ap - ad->imm)
					e->guarded[i] = true;
			}
		}
		pool[size++] = R_T2;
		pool[size++] = R_A2;
		pool[size++] = R_A1;
		pool[size++] = R_A4;
		pool[size++] = R_A3;
		/* A terminal recipe is live until each admitted edge has either
			consumed it or established that its successor overwrites NZCV. */
		uint32_t simd_scanned = u->instructions;
		bool simd_barrier = false;
		for (uint32_t i = u->count; i--;) {
			const c64_ir_op *p = &u->ops[i];
			if (u->vector_prefix) {
				while (simd_scanned > p->origin + 1) {
					--simd_scanned;
					c64_helper h;
					if (u->origins[simd_scanned].opcode == C64_OP_SIMD &&
						(!rv_origin_helper(e, simd_scanned, &h) ||
						h.id == C64_H_ISB ||
						rv_atomic_form(&h, e->art->key.flags) ||
						(h.effects.read_state & C64_H_NZCV) ||
						(h.effects.write_state & C64_H_NZCV) ||
						(!rv_has(e, C64_DIRECT_VA) &&
							((h.effects.read_state | h.effects.write_state) & C64_H_MEM))))
						simd_barrier = true;
				}
				if (simd_barrier)
					break;
			}
			if (p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS) {
				bool direct = u->term.tag == C64_DIRECT || u->term.tag == C64_FALLTHROUGH ||
								u->term.tag == C64_COMPARE_ZERO;
				bool sign = u->term.condition == C64_MI || u->term.condition == C64_PL;
				bool order = (u->term.condition == C64_CS || u->term.condition == C64_CC ||
								(u->term.condition >= C64_HI && u->term.condition <= C64_LE));
				bool add_carry = p->tag == C64_IR_FLAGS && !p->mode && p->c &&
								(u->term.condition == C64_CS || u->term.condition == C64_CC);
				bool compare =
					u->term.tag == C64_CONDITIONAL &&
					(u->term.condition <= C64_NE || sign ||
					(p->tag == C64_IR_FLAGS && p->mode && order) || add_carry ||
					cmn_const_signed(u, p, u->term.condition));
				if (direct || compare) {
					e->fused = true;
					e->flag_op = i;
					bool candidate = rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) &&
						!e->art->key.exact && !(e->displaced & ~e->hi_win_displaced) &&
						(rv_has(e, C64_ZBA) || e->word_mask) &&
						(rv_has(e, C64_DEAD_TAKEN) || rv_has(e, C64_DEAD_NEXT)) &&
						u->entry.value != u->term.target.value && u->entry.value != u->term.next.value &&
						u->origins[u->instructions - 1].opcode != C64_OP_BL;
					e->edge_flags = candidate;
				}
				break;
			}
			if ((!rv_has(e, C64_DIRECT_VA) && (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE)) ||
				p->tag == C64_IR_COND_FLAGS || p->tag == C64_IR_SELECT || p->tag == C64_IR_SIDE_EXIT)
				break;
		}
		rv_dead_writes(e, u);
		/* Producer-driven fusion: fuse CMP/TST into all B.cond side-exits,
			CSEL/CINC/CSET (SELECT), and CCMP (COND_FLAGS) up to the next flag
			kill. Every consumer of a deferred/elided producer must be fused so
			packed ctx->nzcv is never read when a producer only wrote deferred
			flags or elided them. */
	} else {
		for (unsigned r = 19; r < 19 + 8; ++r)
			pool[size++] = r;
	}
	return size;
}

static void regalloc_plan_deferred_flags(rv_emitter *e, const c64_ir *u) {
	if (!e->chain)
		return;
	size_t cmark = 0;
	uint32_t *consumers = nullptr;
	uint32_t *simd_consumers = nullptr;
	bool has_ccmp = false;
	for (uint32_t found = 0; found < u->count; ++found) {
		const c64_ir_op *fp = &u->ops[found];
		if (fp->tag == C64_IR_COND_FLAGS)
			has_ccmp = true;
		if ((fp->tag != C64_IR_FLAGS && fp->tag != C64_IR_LOGIC_FLAGS) ||
			e->dead_flags[found] || (e->fused && found == e->flag_op))
			continue;
		if (!consumers) {
			size_t n = (size_t)u->count + (u->vector_prefix ? (size_t)u->instructions : 0u);
			consumers = c64_host_scratch_push(n * sizeof(*consumers), &cmark);
			if (!consumers) {
				e->status = C64_ERR_NOMEM;
				return;
			}
			simd_consumers = u->vector_prefix ? (consumers + u->count) : nullptr;
		}
		uint32_t count = 0, scount = 0;
		bool read = false, killed = false, saw_effect = false;
		uint32_t scanned = fp->origin + 1;
		for (uint32_t j = found + 1; j < u->count && !read && !killed; ++j) {
			const c64_ir_op *q = &u->ops[j];
			if (u->vector_prefix) {
				while (scanned < q->origin) {
					if (u->origins[scanned].opcode == C64_OP_SIMD) {
						c64_helper h;
						if (!rv_origin_classify(e, scanned, &h)) {
							read = true;
							break;
						}
						if (h.effects.read_state & C64_H_NZCV) {
							if (simd_flag_fuses(u, fp, &h)) {
								simd_consumers[scount++] = scanned;
							} else {
								read = true;
								break;
							}
						}
						if (h.id == C64_H_ISB || rv_atomic_form(&h, e->art->key.flags) ||
							(!rv_has(e, C64_DIRECT_VA) &&
							(h.count || (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
							(h.effects.write_state & C64_H_MEM))))
							saw_effect = true;
						if (h.effects.write_state & C64_H_NZCV) {
							killed = true;
							break;
						}
					}
					++scanned;
				}
				if (read || killed)
					break;
			}
			if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
				killed = true;
			} else if (q->tag == C64_IR_COND_FLAGS) {
				has_ccmp = true;
				if (side_cond_fuses(u, fp, q->condition)) {
					consumers[count++] = j;
					killed = true;
				} else {
					read = true;
				}
			} else if (q->tag == C64_IR_SELECT) {
				if (side_cond_fuses(u, fp, q->condition))
					consumers[count++] = j;
				else
					read = true;
			} else if (q->tag == C64_IR_SIDE_EXIT) {
				if (!q->mode) {
					if (side_cond_fuses(u, fp, q->condition))
						consumers[count++] = j;
					else
						read = true;
				}
			} else if (!rv_has(e, C64_DIRECT_VA) &&
						(q->tag == C64_IR_LOAD || q->tag == C64_IR_STORE)) {
				saw_effect = true;
			}
		}
		if (u->vector_prefix) {
			while (!read && !killed && scanned < u->instructions) {
				if (u->origins[scanned].opcode == C64_OP_SIMD) {
					c64_helper h;
					if (!rv_origin_classify(e, scanned, &h))
						read = true;
					else {
						if (h.effects.read_state & C64_H_NZCV) {
							if (simd_flag_fuses(u, fp, &h)) {
								simd_consumers[scount++] = scanned;
							} else {
								read = true;
								break;
							}
						}
						if (h.id == C64_H_ISB || rv_atomic_form(&h, e->art->key.flags) ||
							(!rv_has(e, C64_DIRECT_VA) &&
							(h.count || (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
							(h.effects.write_state & C64_H_MEM))))
							saw_effect = true;
						if (h.effects.write_state & C64_H_NZCV)
							killed = true;
					}
				}
				++scanned;
			}
		}
		if (!killed && u->term.tag == C64_CONDITIONAL)
			read = true;
		if (!read && (count || scount)) {
			for (uint32_t c = 0; c < count; ++c)
				e->side_flag[consumers[c]] = (int32_t)(found + 1);
			for (uint32_t c = 0; c < scount; ++c)
				e->simd_flag[simd_consumers[c]] = (int32_t)(found + 1);
			bool any_side_dead = false;
			if (!killed && !saw_effect && !e->fused && rv_has(e, C64_DEAD_SIDE_MASK)) {
				unsigned ext_idx = 0;
				for (uint32_t j = 0; j < u->count; ++j) {
					if (u->ops[j].tag != C64_IR_SIDE_EXIT)
						continue;
					bool is_ext = true;
					for (uint32_t o = 0; o < u->instructions; ++o)
						if (u->origins[o].pc.value == u->ops[j].imm) {
							is_ext = false;
							break;
						}
					unsigned my_ext = is_ext ? ext_idx++ : 16u;
					bool is_consumer = false;
					for (uint32_t c = 0; c < count; ++c)
						if (consumers[c] == j) {
							is_consumer = true;
							break;
						}
					if (is_consumer &&
						(is_ext ? (my_ext < C64_DEAD_SIDE_MAX &&
									(e->art->key.flags &
									(UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + my_ext))) != 0)
								: rv_has(e, C64_DEAD_INT_SIDES))) {
						any_side_dead = true;
						break;
					}
				}
			}
			bool bl_ok = u->origins[u->instructions - 1].opcode != C64_OP_BL;
			if (!bl_ok && rv_has(e, C64_DEAD_TAKEN)) {
				const c64_ir_op *da = &u->ops[u->definitions[fp->a - 1]];
				const c64_ir_op *db = fp->b ? &u->ops[u->definitions[fp->b - 1]] : nullptr;
				bool a_cheap = da->tag == C64_IR_CONST ||
								(da->tag == C64_IR_IMPORT && e->art->host[da->reg] != 0);
				bool b_cheap = !db || db->tag == C64_IR_CONST ||
								(db->tag == C64_IR_IMPORT && e->art->host[db->reg] != 0);
				bl_ok = (u->instructions - 1u - fp->origin <= 3u) || (a_cheap && b_cheap);
			}
			if (killed && !saw_effect) {
				e->flag_mode[found] = 2;
				e->has_deferred_flags = true;
				e->dead_flags[found] = true;
			} else if (!killed && !saw_effect && !e->fused &&
						rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
						!(e->displaced & ~e->hi_win_displaced) && (rv_has(e, C64_ZBA) || e->word_mask) &&
						(rv_has(e, C64_DEAD_TAKEN) || rv_has(e, C64_DEAD_NEXT) ||
						any_side_dead) &&
						(u->term.tag == C64_DIRECT || u->term.tag == C64_FALLTHROUGH ||
						u->term.tag == C64_COMPARE_ZERO ||
						(u->term.tag == C64_INDIRECT && any_side_dead)) &&
						u->entry.value != u->term.target.value &&
						u->entry.value != u->term.next.value && bl_ok &&
						u->origins[u->instructions - 1].opcode != C64_OP_BLR) {
				e->fused = true;
				e->flag_op = found;
				e->edge_flags = true;
			} else {
				e->flag_mode[found] = 1;
			}
		}
	}
	if (consumers)
		c64_host_scratch_pop(consumers, cmark);
	/* Fuse CMP + CCMP + B.cond side-exit or CSET/CSEL into direct RV64 ops. */
	if (has_ccmp) {
		uint32_t side_total = 0;
		for (uint32_t j = 0; j < u->count; ++j)
			side_total += u->ops[j].tag == C64_IR_SIDE_EXIT;
		for (uint32_t k = 0; k < u->count; ++k) {
			const c64_ir_op *cc = &u->ops[k];
			if (cc->tag != C64_IR_COND_FLAGS || e->side_flag[k] <= 0 || e->dead_flags[k])
				continue;
			uint32_t exit_op = UINT32_MAX;
			uint32_t sel_ops[8];
			uint32_t sel_count = 0;
			bool read = false, killed = false, saw_effect = false;
			uint32_t scanned = cc->origin + 1;
			for (uint32_t j = k + 1; j < u->count && !read && !killed; ++j) {
				const c64_ir_op *q = &u->ops[j];
				if (u->vector_prefix) {
					while (scanned < q->origin) {
						if (u->origins[scanned].opcode == C64_OP_SIMD) {
							c64_helper h;
							if (!rv_origin_helper(e, scanned, &h) ||
								(h.effects.read_state & C64_H_NZCV)) {
								read = true;
								break;
							}
							if (h.count || h.id == C64_H_ISB ||
								(h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
								(h.effects.write_state & C64_H_MEM))
								saw_effect = true;
							if (h.effects.write_state & C64_H_NZCV) {
								killed = true;
								break;
							}
						}
						++scanned;
					}
					if (read || killed)
						break;
				}
				if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
					killed = true;
				} else if (q->tag == C64_IR_SIDE_EXIT && !q->mode && exit_op == UINT32_MAX &&
							!sel_count && !saw_effect && side_cond_fuses(u, cc, q->condition)) {
					exit_op = j;
				} else if (q->tag == C64_IR_SELECT && exit_op == UINT32_MAX && !saw_effect &&
							sel_count < 8u && side_cond_fuses(u, cc, q->condition)) {
					sel_ops[sel_count++] = j;
				} else if (q->tag == C64_IR_SELECT || q->tag == C64_IR_COND_FLAGS ||
							(q->tag == C64_IR_SIDE_EXIT && !q->mode)) {
					read = true;
				} else if (q->tag == C64_IR_SIDE_EXIT || q->tag == C64_IR_LOAD ||
							q->tag == C64_IR_STORE) {
					saw_effect = true;
				}
			}
			if (u->vector_prefix) {
				while (!read && !killed && scanned < u->instructions) {
					if (u->origins[scanned].opcode == C64_OP_SIMD) {
						c64_helper h;
						if (!rv_origin_helper(e, scanned, &h) ||
							(h.effects.read_state & C64_H_NZCV))
							read = true;
						else {
							if (h.count || h.id == C64_H_ISB ||
								(h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
								(h.effects.write_state & C64_H_MEM))
								saw_effect = true;
							if (h.effects.write_state & C64_H_NZCV)
								killed = true;
						}
					}
					++scanned;
				}
			}
			if (!killed && u->term.tag == C64_CONDITIONAL) {
				if (exit_op == UINT32_MAX && !sel_count && !read && !saw_effect && !e->fused &&
					e->flag_mode[e->side_flag[k] - 1] == 2 &&
					side_cond_fuses(u, cc, u->term.condition) &&
					side_total + 3 <= C64_LINKS) {
					bool self = (rv_has(e, C64_OPEN_BUDGET) || !e->art->key.exact) &&
								(u->entry.value == u->term.target.value ||
								u->entry.value == u->term.next.value);
					bool fb_taken = c64_condition_holds(u->term.condition,
														(uint32_t)cc->fallback << 28);
					if (!self || (rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) && !fb_taken)) {
						e->fused = true;
						e->flag_op = k;
						e->term_ccmp = true;
						continue;
					}
				}
				read = true;
			}
			bool exit_dead = !killed && !saw_effect && !e->art->key.exact &&
				((u->term.tag == C64_FALLTHROUGH && rv_has(e, C64_DEAD_NEXT)) ||
				(u->term.tag == C64_DIRECT && rv_has(e, C64_DEAD_TAKEN)) ||
				(u->term.tag == C64_COMPARE_ZERO && rv_has(e, C64_DEAD_TAKEN) &&
				rv_has(e, C64_DEAD_NEXT)));
			if (!read && !saw_effect && (killed || exit_dead) && sel_count &&
				exit_op == UINT32_MAX) {
				e->flag_mode[k] = 2;
				e->has_deferred_flags = true;
				e->dead_flags[k] = true;
				for (uint32_t c = 0; c < sel_count; ++c) {
					e->side_flag[sel_ops[c]] = (int32_t)(k + 1);
					e->ccmp_flag[sel_ops[c]] = e->side_flag[k];
				}
			} else if (!read && exit_op != UINT32_MAX) {
				bool fb_taken = c64_condition_holds(u->ops[exit_op].condition,
													(uint32_t)cc->fallback << 28);
				if (!fb_taken || side_total + 1 <= C64_LINKS - 2) {
					if (fb_taken)
						++side_total;
					e->flag_mode[k] = (killed && !saw_effect) ? 2 : 1;
					if (e->flag_mode[k] == 2)
						e->has_deferred_flags = true;
					e->dead_flags[k] = true;
					e->side_flag[exit_op] = (int32_t)(k + 1);
					e->ccmp_flag[exit_op] = e->side_flag[k];
				}
			}
		}
	}
}

unsigned rv_regalloc_prepare(rv_emitter *e, const c64_ir *u, uint8_t guest[32],
							unsigned pool[RV_LOCAL_REGS]) {
	regalloc_fold_address_bases(e, u);
	unsigned size = regalloc_setup_pool_and_guards(e, u, guest, pool);
	regalloc_plan_deferred_flags(e, u);
	return size;
}
