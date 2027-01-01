#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"

/* W indices only advance. X strides may run in either direction. */
static uint64_t stride_magnitude(const c64_ir *u, const c64_ir_op *step, unsigned g, c64_ir_type type) {
	if ((step->tag != C64_IR_ADD && step->tag != C64_IR_SUB) ||
		step->type != type || !step->a || !step->b)
		return 0;
	const c64_ir_op *a = &u->ops[u->definitions[step->a - 1]];
	const c64_ir_op *b = &u->ops[u->definitions[step->b - 1]];
	if (a->tag != C64_IR_IMPORT || a->type != type || a->reg != g || b->tag != C64_IR_CONST)
		return 0;
	if (type == C64_I32)
		return step->tag == C64_IR_ADD ? b->imm : 0;
	return b->imm > INT64_MAX ? -b->imm : b->imm;
}

static bool full_double_op(const c64_helper *h) {
	return h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS && h->size == 8 && h->length == 16;
}

/* When loading a spilled guest pointer for a non-loop entry guard, load it
	directly into its first C64_IR_IMPORT destination register if that scratch
	register is untouched before the import, eliminating a duplicate context load. */
static unsigned guard_preload_reg(rv_emitter *e, const c64_ir *u, unsigned g, bool allow_preload,
								uint32_t *used_regs) {
	if (!allow_preload || !u || e->art->host[g])
		return 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if (p->tag == C64_IR_SIDE_EXIT || e->diamond_join[p->origin])
			return 0;
		if (p->tag == C64_IR_WRITE && p->reg == g)
			return 0;
		if (p->tag == C64_IR_IMPORT && p->reg == g && p->type == C64_I64 && p->dst &&
			!e->omit[p->dst - 1]) {
			int loc = e->locations[p->dst - 1];
			if (loc <= 0)
				return 0;
			unsigned r = (unsigned)loc;
			bool safe_scratch = (r == R_A7 && rv_has(e, C64_ZBA)) ||
								(r == R_T3 && rv_skip_budget(e));
			if (!safe_scratch || (*used_regs & (UINT32_C(1) << r)))
				return 0;
			if (r == e->generation_reg || r == e->bias_reg || r == e->hi_win_reg ||
				r == e->hi_win_cache_reg[0] || r == e->hi_win_cache_reg[1] ||
				r == e->loop_flag_sreg || r == e->page_base_reg)
				return 0;
			for (unsigned h = 0; h < 32u; ++h)
				if (e->art->host[h] == r)
					return 0;
			for (unsigned k = 0; k < e->loop_const_count; ++k)
				if (e->loop_const[k].reg == r)
					return 0;
			for (uint32_t j = 0; j < i; ++j)
				if (u->ops[j].dst && !e->omit[u->ops[j].dst - 1] &&
					e->locations[u->ops[j].dst - 1] == (int)r)
					return 0;
			for (uint32_t o = 0; u->vector_prefix && o < p->origin; ++o)
				if (u->origins[o].opcode == C64_OP_SIMD)
					return 0;
			*used_regs |= UINT32_C(1) << r;
			e->preloaded_import[p->dst - 1] = true;
			return r;
		}
	}
	return 0;
}

static void pointer_guard(rv_emitter *e, const c64_ir *u, uint32_t check, unsigned mask,
						unsigned shift, bool allow_preload, uint32_t *preloaded_regs) {
	unsigned combined = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(check & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (!r) {
			unsigned pr = guard_preload_reg(e, u, g, allow_preload, preloaded_regs);
			unsigned dst = pr ? pr : (combined ? R_T1 : R_T0);
			rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), (int)g * 8));
			if (!combined && !pr) {
				combined = R_T0;
				continue;
			}
			r = dst;
		}
		if (combined) {
			rv_alu(e, R_T0, 6, combined, r, 0);
			combined = R_T0;
		} else
			combined = r;
	}
	if (mask)
		rv_alu(e, R_T0, 7, combined, mask, 0);
	else
		rv_shift_i(e, R_T0, combined, shift, C64_SHIFT_LSR);
}

/* indexed_word_loop guards the invariant limit below 2^31. Compare the
	full X registers strictly: an equal start would miss the first B.NE exit.
	For larger steps NE must hit the limit exactly, LT/LO may overshoot it
	by at most step - 1. Even the last ADDW therefore has a zero high word. */
static unsigned word_loop_guards(rv_emitter *e, const c64_ir *u, uint32_t *exits) {
	unsigned index = e->loop_flag_ra, limit = e->loop_flag_rb;
	unsigned step = (unsigned)e->loop_flag_delta;
	exits[0] = rv_edge(e, rv_b(7, index, limit, 0));
	if (step == 1)
		return 1;
	if (u->term.condition == C64_NE) {
		rv_alu(e, R_T0, 0, limit, index, 32);
		rv_li(e, R_T1, step);
		rv_alu(e, R_T0, 7, R_T0, R_T1, 1); /* remu */
		exits[1] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else {
		rv_li(e, R_T0, (UINT32_C(1) << 31) - step);
		exits[1] = rv_edge(e, rv_b(6, R_T0, limit, 0));
	}
	return 2;
}

/* On the first iteration each addend is below the aperture, so base + scaled
	index stays inside the aperture plus the C64_INDEX_GUARD PROT_NONE tail.
	Thereafter each effective address moves by at most one page, even across
	X-register wrap. Every back edge must execute that same access, so it
	cannot jump over the inaccessible head or tail. Unlike scalar slow calls,
	a vector fault always leaves the block and invalidates the entry proof. */
static unsigned vector_index_guards(rv_emitter *e, const c64_ir *u, uint32_t written,
									uint32_t vec_writes, bool fp64, uint32_t *exits) {
	if (!rv_has(e, C64_INDEX_GUARD) || e->art->key.exact ||
		(u->term.tag != C64_CONDITIONAL && u->term.tag != C64_COMPARE_ZERO))
		return 0;
	uint64_t stride[32] = {0};
	uint32_t update[32] = {0}, seen = 0, word_updates = 0, mem_bases = 0;
	bool uniform = fp64;
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *p = &u->ops[j];
		if (p->tag == C64_IR_SIDE_EXIT)
			return 0;
		if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE) {
			uniform = false;
			if (p->a) {
				const c64_ir_op *ao = &u->ops[u->definitions[p->a - 1]];
				if (ao->tag == C64_IR_IMPORT && ao->type == C64_I64 && ao->reg < 31u)
					mem_bases |= rv_v_bit(ao->reg);
				else if ((ao->tag == C64_IR_ADD || ao->tag == C64_IR_SUB) && ao->type == C64_I64 &&
						ao->a) {
					const c64_ir_op *ba = &u->ops[u->definitions[ao->a - 1]];
					if (ba->tag == C64_IR_IMPORT && ba->type == C64_I64 && ba->reg < 31u)
						mem_bases |= rv_v_bit(ba->reg);
				}
			}
		}
		if (p->tag != C64_IR_WRITE)
			continue;
		uint32_t bit = rv_v_bit(p->reg);
		if (p->type == C64_I32)
			word_updates |= bit;
		if ((seen & bit) || e->dead_write[j] || e->word_store[j] || e->fault_zext_end[j] ||
			(e->deferred_zext & bit) || (p->type == C64_I32 && e->low_only[p->a - 1]))
			stride[p->reg] = 0;
		else
			stride[p->reg] = stride_magnitude(u, &u->ops[u->definitions[p->a - 1]], p->reg, p->type);
		seen |= bit;
		update[p->reg] = p->origin;
	}
	uint32_t check = 0, scaled = 0, aligned = 0, advancing = 0, words = 0;
	uint32_t bounded = e->loop_flag_indexed ? rv_v_bit(u->ops[e->loop_flag_write_op].reg) : 0;
	unsigned shift = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!c64_helper_classify(u->origins[i].word, &h)) {
			e->status = C64_ERR_FORMAT;
			return 0;
		}
		if (full_double_op(&h))
			continue;
		/* A plain scalar load before the sole X update also witnesses
			every step. A failed load exits before the next update. */
		if ((h.id == C64_H_V_SCALED || h.id == C64_H_V_UNSCALED) &&
			h.load && !h.offset && (h.size == 4 || h.size == 8) &&
			!((word_updates | vec_writes) & rv_v_bit(h.rn)) && update[h.rn] > i &&
			stride[h.rn] && stride[h.rn] <= 4096) {
			advancing |= rv_v_bit(h.rn);
			uniform = false;
			continue;
		}
		unsigned ext = h.word >> 13 & 7u;
		bool word = ext == C64_UXTW || ext == C64_SXTW;
		if (h.id != C64_H_V_INDEXED || h.size < 4 || h.rm == 31 ||
			(!word && ext != C64_UXTX && ext != C64_SXTX) ||
			((written | vec_writes) & rv_v_bit(h.rn)) || (vec_writes & rv_v_bit(h.rm))) {
			uniform = false;
			continue;
		}
		uint32_t base = rv_v_bit(h.rn), index = rv_v_bit(h.rm);
		uint64_t mag = stride[h.rm];
		/* Avoid speculative base < aperture guards when rm is itself a pointer base
			(GCC IV strength reduction produces negative base = table - ptr * scale). */
		if (!word && h.shift && (mem_bases & index)) {
			uniform = false;
			continue;
		}
		if ((word && (!h.load || !(word_updates & index) || (ext == C64_SXTW && !(bounded & index)))) ||
			(!word && (word_updates & index)) ||
			((written & index) && (!mag || mag > (4096u >> h.shift) || update[h.rm] <= i))) {
			uniform = false;
			continue;
		}
		check |= base;
		if (word) {
			/* Unbounded UXTW retains the architectural zero extension.
				A 32-bit wrap returns to the guarded base plus < one page. */
			words |= index & ~bounded;
		} else if (h.shift) {
			scaled |= index;
			if (h.shift > shift)
				shift = h.shift;
		} else
			check |= index;
		e->vec_indexed[i] = 1;
		if (fp64 && h.size == 16 && !((mag << h.shift) & 7u)) {
			aligned |= base | (h.shift ? 0u : index);
			e->vec_indexed[i] = 8;
		} else
			uniform = false;
		if (mag)
			e->stride_proven = true;
	}
	check |= advancing;
	if (!check)
		return 0;
	unsigned n = 0;
	const unsigned bits = rv_aperture_bits(e);
	if (words) {
		pointer_guard(e, u, words, 0, 31, false, nullptr);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (aligned) {
		rv_li(e, R_T2, (UINT64_MAX << bits) | 7u);
		pointer_guard(e, u, aligned, R_T2, 0, false, nullptr);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (scaled) {
		pointer_guard(e, u, scaled, 0, bits - shift, false, nullptr);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (check & ~(aligned | scaled)) {
		pointer_guard(e, u, check & ~(aligned | scaled), 0, bits, false, nullptr);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	e->checked_gpr |= ((check | scaled) & ~written) | advancing;
	e->stride_proven |= advancing != 0;
	/* Only full .2D arithmetic and proven Q transfers can reach this
		back edge. All of them preserve VL=2, e64, m1, including FP resumes. */
	if (uniform && rv_has(e, C64_RVV)) {
		e->vset_word = rv_vset(8);
		e->q_size = 8;
		rv_put(e, e->vset_word);
	}
	return n;
}

static bool stride_preserves_align(const c64_ir *u, const c64_ir_op *op, unsigned g,
									unsigned elem, uint32_t *extra_align, bool *is_derived) {
	if ((op->tag != C64_IR_ADD && op->tag != C64_IR_SUB) || op->type != C64_I64 || !op->a || !op->b)
		return false;
	const c64_ir_op *oa = &u->ops[u->definitions[op->a - 1]];
	const c64_ir_op *ob = &u->ops[u->definitions[op->b - 1]];
	unsigned need_shift = elem == 8 ? 3u : 2u;
	for (unsigned side = 0; side < (op->tag == C64_IR_ADD ? 2u : 1u); ++side) {
		const c64_ir_op *base = side ? ob : oa;
		const c64_ir_op *delta = side ? oa : ob;
		if (base->tag != C64_IR_IMPORT || base->type != C64_I64 || base->reg != g)
			continue;
		if (delta->tag == C64_IR_CONST && (delta->imm & (elem - 1u)) == 0)
			return true;
		if (delta->tag == C64_IR_LSL && delta->type == C64_I64 && delta->imm >= need_shift)
			return true;
		if (delta->tag == C64_IR_IMPORT && delta->type == C64_I64 && delta->reg < 31 &&
			delta->reg != g) {
			*extra_align = rv_v_bit(delta->reg);
			return true;
		}
	}
	/* Derived pointer g = ra +/- rb (e.g. x18 = x13 + x16 where x16 += 32). */
	if (oa->tag == C64_IR_IMPORT && oa->type == C64_I64 && oa->reg < 31 && oa->reg != g) {
		if (ob->tag == C64_IR_IMPORT && ob->type == C64_I64 && ob->reg < 31 && ob->reg != g) {
			*extra_align = rv_v_bit(oa->reg) | rv_v_bit(ob->reg);
			*is_derived = true;
			return true;
		}
		if (ob->tag == C64_IR_LSL && ob->type == C64_I64 && ob->imm >= need_shift) {
			*extra_align = rv_v_bit(oa->reg);
			*is_derived = true;
			return true;
		}
		if (ob->tag == C64_IR_CONST && (ob->imm & (elem - 1u)) == 0) {
			*extra_align = rv_v_bit(oa->reg);
			*is_derived = true;
			return true;
		}
	}
	return false;
}

static bool vec_fp_arith(const c64_helper *h) {
	return (h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS) || h->id == C64_H_VFMUL_ELEM ||
			h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
}

/* Guard 4-byte or 8-byte alignment once on entry to .4S/.2D FP vector loops so
	Q loads can stay in e32/e64 instead of switching vtype to e8 and back. */
static unsigned vector_q_align_guards(rv_emitter *e, const c64_ir *u, uint32_t vec_writes,
										uint32_t *exits) {
	if (!u->vector_prefix || !rv_has(e, C64_RVV) || !rv_has(e, C64_GUARD) || e->art->key.exact ||
		e->vset_word)
		return 0;
	unsigned fp32 = 0, fp64 = 0, other_sew = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (u->origins[i].opcode != C64_OP_SIMD || !c64_helper_classify(u->origins[i].word, &h))
			continue;
		if (vec_fp_arith(&h) && h.length == 16) {
			if (h.size == 4)
				++fp32;
			else if (h.size == 8)
				++fp64;
			else
				++other_sew;
		}
	}
	unsigned elem = (fp32 >= 2 && !fp64 && !other_sew) ? 4u
				: (fp64 >= 2 && !fp32 && !other_sew) ? 8u
														: 0u;
	if (!elem)
		return 0;
	uint32_t ir_written = 0, bad_gpr = 0;
	uint32_t stride_dep[32] = {0}, write_orig[32] = {0};
	bool derived[32] = {0};
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *p = &u->ops[j];
		if (p->tag != C64_IR_WRITE || e->dead_write[j])
			continue;
		uint32_t bit = rv_v_bit(p->reg);
		uint32_t extra = 0;
		bool is_der = false;
		if ((ir_written & bit) || p->type != C64_I64 || e->word_store[j] || e->fault_zext_end[j] ||
			(e->deferred_zext & bit) ||
			!stride_preserves_align(u, &u->ops[u->definitions[p->a - 1]], p->reg, elem, &extra,
									&is_der)) {
			bad_gpr |= bit;
		} else {
			stride_dep[p->reg] = extra;
			derived[p->reg] = is_der;
			write_orig[p->reg] = p->origin;
		}
		ir_written |= bit;
	}
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (u->origins[i].opcode != C64_OP_SIMD || !c64_helper_classify(u->origins[i].word, &h) ||
			!h.effects.write_gpr)
			continue;
		bool post_ok = h.count && !h.register_post &&
						(h.address_mode == C64_ADDR_POST || h.address_mode == C64_ADDR_PRE) &&
						h.effects.write_gpr == rv_v_bit(h.rn) &&
						!(ir_written & rv_v_bit(h.rn)) && (h.offset & (elem - 1u)) == 0;
		if (!post_ok)
			bad_gpr |= h.effects.write_gpr;
	}
	for (unsigned g = 0; g < 32; ++g) {
		if (!stride_dep[g])
			continue;
		if (!derived[g]) {
			if (stride_dep[g] & (ir_written | vec_writes))
				bad_gpr |= rv_v_bit(g);
		} else {
			uint64_t deps = stride_dep[g];
			while (deps) {
				unsigned d = (unsigned)__builtin_ctzll(deps);
				deps &= deps - 1u;
				if ((bad_gpr & rv_v_bit(d)) || derived[d] || (vec_writes & rv_v_bit(d))) {
					bad_gpr |= rv_v_bit(g);
					break;
				}
				stride_dep[g] |= stride_dep[d];
			}
		}
	}
	bool fast_st = rv_has(e, C64_FAST_STORES) || rv_has(e, C64_OPEN_BUDGET);
	uint32_t aligned = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (e->vec_indexed[i] || u->origins[i].opcode != C64_OP_SIMD ||
			!c64_helper_classify(u->origins[i].word, &h))
			continue;
		if (!h.count || (!h.load && !fast_st) || h.size != 16 || h.lane || h.register_post ||
			h.address_mode == C64_ADDR_REGISTER || h.id == C64_H_LD1R || h.id == C64_H_LDST2 ||
			h.id == C64_H_LDST3 || h.id == C64_H_LDST4)
			continue;
		if (h.address_mode != C64_ADDR_POST && (h.offset & (elem - 1u)) != 0)
			continue;
		uint32_t bit = rv_v_bit(h.rn);
		if (bad_gpr & bit)
			continue;
		if (derived[h.rn] && write_orig[h.rn] >= i)
			continue;
		aligned |= (derived[h.rn] ? 0u : bit) | stride_dep[h.rn];
		e->vec_q_elem[i] = (uint8_t)elem;
	}
	if (!aligned)
		return 0;
	rv_li(e, R_T2, elem - 1u);
	pointer_guard(e, u, aligned, R_T2, 0, false, nullptr);
	exits[0] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	return 1;
}

/* Prove aperture and page permissions once at loop/block top for base registers
	with 128-bit Q loads/stores (including POST/PRE writeback) spanning at most
	2 pages (<= 4096 bytes). Eliminates speculative load_tmp + vmv.v.v copies and
	per-store guard_page checks. */
static unsigned vector_q_range_guards(rv_emitter *e, const c64_ir *u, bool self, uint32_t *exits,
										unsigned max_exits) {
	if (!u->vector_prefix || !rv_has(e, C64_RVV) || !rv_has(e, C64_DIRECT_VA) ||
		!rv_has(e, C64_GUARD) || !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) ||
		e->art->key.exact || max_exits < 2u)
		return 0;
	uint32_t limit_orig = u->instructions;
	uint32_t first_ir_write[32];
	for (unsigned g = 0; g < 32; ++g)
		first_ir_write[g] = u->instructions;
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *p = &u->ops[j];
		if (p->tag == C64_IR_SIDE_EXIT && p->origin < limit_orig)
			limit_orig = p->origin;
		if (p->tag == C64_IR_WRITE && p->reg < 32 && p->origin < first_ir_write[p->reg])
			first_ir_write[p->reg] = p->origin;
	}
	int64_t cur_off[32] = {0}, min_lo[32], max_hi[32];
	unsigned stores[32] = {0}, q_ops[32] = {0};
	bool broken[32] = {0};
	uint8_t op_base[C64_BLOCK_INSNS];
	for (unsigned g = 0; g < 32; ++g) {
		min_lo[g] = INT64_MAX;
		max_hi[g] = INT64_MIN;
	}
	for (uint32_t i = 0; i < u->instructions; ++i)
		op_base[i] = 32u;
	for (uint32_t i = 0; i < limit_orig; ++i) {
		if (e->diamond_join[i])
			break;
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!c64_helper_classify(u->origins[i].word, &h))
			break;
		bool is_ldst = h.id == C64_H_LDST2 || h.id == C64_H_LDST3 || h.id == C64_H_LDST4;
		bool is_wb = h.address_mode == C64_ADDR_POST || h.address_mode == C64_ADDR_PRE;
		bool track_q = h.size == 16 && !is_ldst && !h.lane && h.id != C64_H_LD1R &&
						h.count >= 1 && h.count <= 2 && h.rn < 31 && !e->vec_indexed[i] &&
						!h.register_post && h.address_mode != C64_ADDR_REGISTER &&
						(int64_t)h.offset >= -2048 && (int64_t)h.offset <= 2047 &&
						!broken[h.rn] && i < first_ir_write[h.rn] &&
						(is_wb ? h.effects.write_gpr == rv_v_bit(h.rn) : h.effects.write_gpr == 0);
		if (track_q) {
			int64_t lo, hi;
			if (h.address_mode == C64_ADDR_POST) {
				lo = cur_off[h.rn];
				hi = lo + (int64_t)h.count * 16 - 1;
				cur_off[h.rn] += (int64_t)h.offset;
			} else if (h.address_mode == C64_ADDR_PRE) {
				cur_off[h.rn] += (int64_t)h.offset;
				lo = cur_off[h.rn];
				hi = lo + (int64_t)h.count * 16 - 1;
			} else {
				lo = cur_off[h.rn] + (int64_t)h.offset;
				hi = lo + (int64_t)h.count * 16 - 1;
			}
			if (lo < -2048 || hi > 2047 || cur_off[h.rn] < -4096 || cur_off[h.rn] > 4096) {
				broken[h.rn] = true;
			} else {
				if (lo < min_lo[h.rn])
					min_lo[h.rn] = lo;
				if (hi > max_hi[h.rn])
					max_hi[h.rn] = hi;
				stores[h.rn] += h.load ? 0u : 1u;
				q_ops[h.rn] += h.count;
				op_base[i] = (uint8_t)h.rn;
			}
		} else if (h.effects.write_gpr) {
			uint32_t wm = h.effects.write_gpr;
			while (wm) {
				unsigned g = (unsigned)__builtin_ctz(wm);
				wm &= wm - 1u;
				broken[g] = true;
			}
		}
	}
	uint32_t cand = 0;
	for (unsigned g = 0; g < 31; ++g) {
		if (!q_ops[g])
			continue;
		if (self ? (q_ops[g] < 2u) : (q_ops[g] < 4u))
			continue;
		if (min_lo[g] < -2048 || max_hi[g] > 2047 || max_hi[g] - min_lo[g] > 4095)
			continue;
		cand |= rv_v_bit(g);
	}
	if (!cand)
		return 0;
	uint32_t read_cand = 0, store_cand = 0;
	for (unsigned g = 0; g < 31; ++g) {
		if (!(cand & rv_v_bit(g)))
			continue;
		if (stores[g])
			store_cand |= rv_v_bit(g);
		else
			read_cand |= rv_v_bit(g);
	}
	unsigned need_exits = 1u + (read_cand != 0) + (store_cand != 0);
	if (max_exits < need_exits)
		return 0;
	unsigned emitted = 0;
	/* Combined aperture check across all candidate bases. */
	bool ap_started = false;
	for (unsigned g = 0; g < 31; ++g) {
		if (!(cand & rv_v_bit(g)))
			continue;
		unsigned r = e->art->host[g];
		if (!r) {
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), (int)g * 8));
			r = R_A1;
		}
		unsigned lo_r = min_lo[g] ? R_T0 : r;
		if (min_lo[g])
			rv_addi(e, R_T0, r, (int)min_lo[g]);
		rv_addi(e, R_T1, r, (int)max_hi[g]);
		if (!ap_started) {
			rv_alu(e, R_A0, 6, lo_r, R_T1, 0); /* or a0, lo_r, t1 */
			ap_started = true;
		} else {
			rv_alu(e, R_A0, 6, R_A0, lo_r, 0);
			rv_alu(e, R_A0, 6, R_A0, R_T1, 0);
		}
	}
	rv_shift_i(e, R_A0, R_A0, rv_aperture_bits(e), C64_SHIFT_LSR);
	exits[emitted++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
	if (read_cand) {
		bool rd_started = false;
		for (unsigned g = 0; g < 31; ++g) {
			if (!(read_cand & rv_v_bit(g)))
				continue;
			unsigned r = e->art->host[g];
			if (!r) {
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), (int)g * 8));
				r = R_A1;
			}
			unsigned lo_r = min_lo[g] ? R_T0 : r;
			if (min_lo[g])
				rv_addi(e, R_T0, r, (int)min_lo[g]);
			rv_addi(e, R_T1, r, (int)max_hi[g]);
			rv_shift_i(e, R_T0, lo_r, 12, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
			rv_shift_i(e, R_T1, R_T1, 12, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 0, R_A3, R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T1, 0));
			if (!rd_started) {
				rv_alu(e, R_A0, 7, R_T0, R_T1, 0); /* and a0, t0, t1 */
				rd_started = true;
			} else {
				rv_alu(e, R_A0, 7, R_A0, R_T0, 0);
				rv_alu(e, R_A0, 7, R_A0, R_T1, 0);
			}
		}
		rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, C64_PERM_READ));
		exits[emitted++] = rv_edge(e, rv_b(0, R_A0, 0, 0));
	}
	if (store_cand) {
		bool wr_started = false;
		for (unsigned g = 0; g < 31; ++g) {
			if (!(store_cand & rv_v_bit(g)))
				continue;
			unsigned r = e->art->host[g];
			if (!r) {
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), (int)g * 8));
				r = R_A1;
			}
			unsigned lo_r = min_lo[g] ? R_T0 : r;
			if (min_lo[g])
				rv_addi(e, R_T0, r, (int)min_lo[g]);
			rv_addi(e, R_T1, r, (int)max_hi[g]);
			rv_shift_i(e, R_T0, lo_r, 12, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
			rv_shift_i(e, R_T1, R_T1, 12, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 0, R_A3, R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T1, 0));
			rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, C64_PERM_READ | C64_PERM_WRITE));
			rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, C64_PERM_READ | C64_PERM_WRITE));
			if (!wr_started) {
				rv_alu(e, R_A0, 6, R_T0, R_T1, 0); /* or a0, t0, t1 */
				wr_started = true;
			} else {
				rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
				rv_alu(e, R_A0, 6, R_A0, R_T1, 0);
			}
		}
		exits[emitted++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
	}
	for (uint32_t i = 0; i < limit_orig; ++i)
		if (op_base[i] < 31u && (cand & rv_v_bit(op_base[i])))
			e->q_range_ok[i] = true;
	return emitted;
}

static bool vec_index_small_add(const rv_emitter *e, const c64_ir *u, unsigned reg) {
	unsigned writes = 0;
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *q = &u->ops[j];
		if (q->tag != C64_IR_WRITE || q->reg != reg || e->dead_write[j])
			continue;
		if (++writes > 1 || q->type != C64_I64 || e->word_store[j] || e->fault_zext_end[j])
			return false;
		const c64_ir_op *step = &u->ops[u->definitions[q->a - 1]];
		if (step->tag != C64_IR_ADD || step->type != C64_I64 || !step->a || !step->b)
			return false;
		const c64_ir_op *a = &u->ops[u->definitions[step->a - 1]];
		const c64_ir_op *b = &u->ops[u->definitions[step->b - 1]];
		if (a->tag != C64_IR_IMPORT || a->type != C64_I64 || a->reg != reg ||
			b->tag != C64_IR_CONST || b->imm == 0 || b->imm > 4096)
			return false;
	}
	return writes == 1;
}

static bool vec_index_is_u32(const rv_emitter *e, const c64_ir *u, uint32_t orig, unsigned reg) {
	uint32_t bit = rv_v_bit(reg);
	if (e->deferred_zext & bit)
		return false;
	for (uint32_t j = u->count; j--;) {
		const c64_ir_op *q = &u->ops[j];
		if (q->origin >= orig)
			continue;
		if (q->tag == C64_IR_SIDE_EXIT || e->diamond_join[q->origin])
			return false;
		if (q->tag == C64_IR_WRITE && q->reg == reg) {
			return !e->dead_write[j] && q->type == C64_I32 && !e->word_store[j] &&
					!e->fault_zext_end[j] && !e->low_only[q->a - 1] &&
					e->upper[q->a - 1] == C64_UPPER_ZERO;
		}
	}
	return false;
}

/* A single cold exit handles every failed entry proof before any guest
	instruction retires. Self edges bypass guards for invariant registers. */
unsigned rv_entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]) {
	uint32_t written = 0, pointers = 0, scaled_idx = 0, sxtw_idx = 0, small_idx = 0,
			vec_writes = 0;
	bool indexed = false, fp64 = false;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h)) {
			vec_writes |= h.effects.write_gpr;
			indexed |= h.id == C64_H_V_INDEXED;
			fp64 |= full_double_op(&h);
		}
	}
	e->word_guards |= (e->loop_flag_sreg && !e->loop_flag_save) ? 0u : e->deferred_zext_iter1;
	e->nonneg32_guards &= ~vec_writes;
	e->word_guards &= ~(vec_writes | e->nonneg32_guards);
	unsigned count = 0, words = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(e->word_guards & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (words)
			rv_alu(e, R_T0, 6, words, r, 0);
		words = words ? R_T0 : r;
	}
	if (words) {
		rv_shift_i(e, R_T0, words, 32, C64_SHIFT_LSR);
		exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	unsigned nn = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(e->nonneg32_guards & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (nn)
			rv_alu(e, R_T0, 6, nn, r, 0);
		nn = nn ? R_T0 : r;
	}
	if (nn) {
		rv_shift_i(e, R_T0, nn, 31, C64_SHIFT_LSR);
		exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	c64_guest_pc targets[2];
	size_t nsucc = c64_ir_successors(&u->term, targets);
	bool self = false;
	for (size_t s = 0; s < nsucc; ++s)
		self |= targets[s].value == u->entry.value;
	bool has_side_exit = false;
	for (uint32_t i = 0; i < u->count; ++i)
		if (u->ops[i].tag == C64_IR_SIDE_EXIT) {
			has_side_exit = true;
			break;
		}
	bool vec_idx_loop = self && rv_has(e, C64_INDEX_GUARD) && !e->art->key.exact &&
						!has_side_exit &&
						(u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO);
	bool idx_ok = rv_has(e, C64_INDEX_GUARD);
	if (rv_has(e, C64_GUARD)) {
		for (uint32_t i = 0; i < u->count; ++i) {
			const c64_ir_op *p = &u->ops[i];
			if (p->tag == C64_IR_WRITE)
				written |= UINT32_C(1) << p->reg;
			if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
				continue;
			if (!u->vector_prefix && !e->guarded[i])
				continue;
			c64_pointer_proof proof;
			if (!c64_ir_pointer_proof(u, p, idx_ok, rv_aperture(e), &proof))
				continue;
			if (!proof.constant &&
				(vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg)))
				continue;
			if (proof.index &&
				(vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg)))
				continue;
			e->guarded[i] = true;
			if (!proof.constant)
				pointers |= UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg;
			if (proof.index) {
				unsigned ig = u->ops[u->definitions[proof.index - 1]].reg;
				uint32_t ibit = UINT32_C(1) << ig;
				pointers |= ibit;
				if (proof.index_sxtw)
					sxtw_idx |= ibit;
				else if (proof.index_shift)
					scaled_idx |= ibit;
			}
		}
		for (uint32_t i = 0; u->vector_prefix && i < u->instructions; ++i) {
			c64_helper h;
			if (u->origins[i].opcode != C64_OP_SIMD ||
				!c64_helper_classify(u->origins[i].word, &h) || !h.count)
				continue;
			if (!h.register_post && h.address_mode != C64_ADDR_REGISTER) {
				if (((!rv_has(e, C64_BIASED) && (int64_t)h.offset >= -2048 &&
						(int64_t)h.offset <= 2047) ||
						h.offset <= 2047) &&
					!((written | vec_writes) & (UINT32_C(1) << h.rn)))
					pointers |= UINT32_C(1) << h.rn;
			} else if (!vec_idx_loop && idx_ok && !e->art->key.exact && h.id == C64_H_V_INDEXED &&
						h.size >= 4 && h.rm < 31 &&
						!((written | vec_writes) & rv_v_bit(h.rn)) &&
						!(vec_writes & rv_v_bit(h.rm))) {
				unsigned ext = (h.word >> 13) & 7u;
				bool word_ext = ext == C64_UXTW || ext == C64_SXTW;
				if ((!word_ext && ext != C64_UXTX && ext != C64_SXTX) ||
					(word_ext && h.shift > 3) || h.shift > 4)
					continue;
				uint32_t ibit = rv_v_bit(h.rm);
				bool idx_unmod = !(written & ibit);
				if (idx_unmod) {
					if (ext == C64_UXTW) {
						/* UXTW always produces < 2^32, so (idx << shift) < 2^35. */
					} else if (ext == C64_SXTW || h.shift == 4) {
						pointers |= ibit;
						sxtw_idx |= ibit;
					} else if (h.shift > 0) {
						pointers |= ibit;
						scaled_idx |= ibit;
					} else {
						pointers |= ibit;
					}
				} else if (ext == C64_UXTW) {
					if (self && e->loop_flag_indexed &&
						u->ops[e->loop_flag_write_op].reg == h.rm)
						continue; /* Let vector_index_guards handle counted word loops. */
					/* UXTW is bounded < 2^32 even when written in-block. */
				} else if (!word_ext && h.shift <= 3 && vec_index_is_u32(e, u, i, h.rm)) {
					/* Dominating canonical 32-bit IR write guarantees rm < 2^32. */
				} else if (!word_ext && h.shift <= 3 && vec_index_small_add(e, u, h.rm)) {
					/* Single +1..+4096 step: guarding rm < 2^31 keeps (rm+step)<<3 < 16 GiB+32 KiB. */
					pointers |= ibit;
					sxtw_idx |= ibit;
				} else {
					continue;
				}
				pointers |= rv_v_bit(h.rn);
				e->vec_indexed[i] = 1;
			}
		}
	}
	e->aligned_bases &= pointers & ~vec_writes;
	/* Global SP aperture invariant under zero-bias Direct-VA + C64_FAST_STORES:
		guarded blocks assume SP < aperture on entry and preserve it on every exit. */
	bool sp_inv = e->chain && rv_has(e, C64_DIRECT_VA) && rv_has(e, C64_FAST_STORES) &&
				!rv_has(e, C64_BIASED) && !e->art->key.exact;
	int64_t sp_entry_add = 0;
	if (sp_inv && rv_has(e, C64_GUARD)) {
		uint32_t sp_bit = UINT32_C(1) << 31;
		if (!(e->aligned_bases & sp_bit))
			pointers &= ~sp_bit;
		if ((written | vec_writes) & sp_bit) {
			bool handled = false;
			if (!(vec_writes & sp_bit) && e->art->host[31]) {
				uint32_t sp_writes = 0, first_sp_w = UINT32_MAX, last_sp_w = UINT32_MAX;
				for (uint32_t i = 0; i < u->count; ++i)
					if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == 31) {
						if (!sp_writes)
							first_sp_w = i;
						++sp_writes;
						last_sp_w = i;
					}
				if ((sp_writes == 1 || sp_writes == 2) && u->ops[first_sp_w].type == C64_I64 &&
					u->ops[last_sp_w].type == C64_I64) {
					c64_value wval = u->ops[first_sp_w].a;
					const c64_ir_op *wd = &u->ops[u->definitions[wval - 1]];
					if ((wd->tag == C64_IR_ADD || wd->tag == C64_IR_SUB) &&
						wd->type == C64_I64 && wd->a && wd->b) {
						const c64_ir_op *wa = &u->ops[u->definitions[wd->a - 1]];
						const c64_ir_op *wb = &u->ops[u->definitions[wd->b - 1]];
						if (wa->tag == C64_IR_IMPORT && wa->type == C64_I64 && wa->reg == 31 &&
							wb->tag == C64_IR_CONST && wb->imm != UINT64_C(0x8000000000000000)) {
							int64_t delta = wd->tag == C64_IR_ADD ? (int64_t)wb->imm : -(int64_t)wb->imm;
							if (delta < 0 && delta >= -32768) {
								/* Prologue SUB SP, #N: witnessed if an unconditional [SP_new+disp]
									executes before any side exit, trapping on [0, 64 KiB) or
									non-canonical wraparound. */
								bool witnessed = false;
								for (uint32_t j = 0; j < u->count && !witnessed; ++j) {
									const c64_ir_op *q = &u->ops[j];
									if (q->tag == C64_IR_SIDE_EXIT || e->diamond_join[q->origin])
										break;
									if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || !e->guarded[j])
										continue;
									c64_value av = e->address_base[j] ? e->address_base[j] : q->a;
									int64_t disp = e->displacement[j];
									if (av == wval && disp >= -4096 && disp <= 4096) {
										witnessed = true;
										break;
									}
									const c64_ir_op *ad = &u->ops[u->definitions[av - 1]];
									if (ad->tag == C64_IR_IMPORT && ad->type == C64_I64 && ad->reg == 31 &&
										u->definitions[av - 1] > first_sp_w && disp >= -4096 && disp <= 4096) {
										witnessed = true;
										break;
									}
									c64_pointer_proof proof;
									if (c64_ir_pointer_proof(u, q, idx_ok, rv_aperture(e), &proof) &&
										!proof.constant && !proof.indexed &&
										u->ops[u->definitions[proof.base - 1]].reg == 31 &&
										proof.offset >= delta - 4096 && proof.offset <= delta + 4096)
										witnessed = true;
								}
								if (witnessed && sp_writes == 1) {
									e->sp_safe_write = first_sp_w + 1u;
									handled = true;
								} else if (witnessed && sp_writes == 2) {
									/* Balanced frame: SP_new = SP_entry - N ... SP_exit = SP_entry. */
									c64_value wval2 = u->ops[last_sp_w].a;
									const c64_ir_op *wd2 = &u->ops[u->definitions[wval2 - 1]];
									bool balanced = wd2->tag == C64_IR_IMPORT && wd2->type == C64_I64 &&
													wd2->reg == 31 && u->definitions[wval2 - 1] < first_sp_w;
									if (!balanced && (wd2->tag == C64_IR_ADD || wd2->tag == C64_IR_SUB) &&
										wd2->type == C64_I64 && wd2->a && wd2->b) {
										const c64_ir_op *wa2 = &u->ops[u->definitions[wd2->a - 1]];
										const c64_ir_op *wb2 = &u->ops[u->definitions[wd2->b - 1]];
										bool base_ok = wd2->a == wval ||
													(wa2->tag == C64_IR_IMPORT && wa2->type == C64_I64 &&
													wa2->reg == 31 && u->definitions[wd2->a - 1] > first_sp_w);
										if (base_ok && wb2->tag == C64_IR_CONST &&
											wb2->imm != UINT64_C(0x8000000000000000)) {
											int64_t delta2 = wd2->tag == C64_IR_ADD ? (int64_t)wb2->imm
																					: -(int64_t)wb2->imm;
											balanced = (delta + delta2) == 0;
										}
									}
									if (balanced) {
										e->sp_safe_write = first_sp_w + 1u;
										e->sp_safe_write2 = last_sp_w + 1u;
										handled = true;
									}
								}
							} else if (sp_writes == 1 && delta > 0 && delta <= 32768 && !self) {
								sp_entry_add = delta;
								e->sp_safe_write = first_sp_w + 1u;
								handled = true;
							} else if (sp_writes == 1 && delta == 0) {
								e->sp_safe_write = first_sp_w + 1u;
								handled = true;
							}
						}
					}
				}
			}
			if (!handled)
				e->sp_guard_writes = true;
		}
	} else if (sp_inv && !rv_has(e, C64_GUARD) && ((written | vec_writes) & (UINT32_C(1) << 31))) {
		e->sp_guard_writes = true;
	}
	uint32_t loop_proven = 0;
	if (rv_has(e, C64_GUARD) && !e->art->key.exact) {
		uint64_t check_written = pointers & written & ~vec_writes & ~e->aligned_bases;
		while (check_written) {
			unsigned g = (unsigned)__builtin_ctzll(check_written);
			check_written &= check_written - 1u;
			uint32_t last_w = UINT32_MAX, w_cnt = 0;
			for (uint32_t i = 0; i < u->count; ++i)
				if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == g) {
					last_w = i;
					++w_cnt;
				}
			if (last_w == UINT32_MAX || u->ops[last_w].type != C64_I64)
				continue;
			c64_value lv = u->ops[last_w].a;
			for (uint32_t j = last_w + 1; j < u->count; ++j) {
				const c64_ir_op *q = &u->ops[j];
				if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || e->guarded[j] ||
					!q->origin)
					continue;
				bool clean_origin = true;
				for (uint32_t m = j; m-- && u->ops[m].origin == q->origin;)
					if (u->ops[m].tag == C64_IR_WRITE || u->ops[m].tag == C64_IR_LOAD ||
						u->ops[m].tag == C64_IR_STORE)
						clean_origin = false;
				if (!clean_origin)
					continue;
				c64_value av = e->address_base[j] ? e->address_base[j] : q->a;
				const c64_ir_op *def = &u->ops[u->definitions[av - 1]];
				if (av == lv || (def->tag == C64_IR_IMPORT && def->type == C64_I64 &&
								def->reg == g && u->definitions[av - 1] > last_w)) {
					loop_proven |= UINT32_C(1) << g;
					break;
				}
			}
			/* Stride-proven loop pointer/index: checked once before the loop,
				modified by a bounded constant stride <= 4096 (<= 512 for scaled
				index) and unconditionally dereferenced every iteration so it
				cannot step past the 64 KiB PROT_NONE aperture guard without
				trapping SIGSEGV into rv_memory_cold's C64_GUARD_EXIT check. */
			if (self && !(loop_proven & (UINT32_C(1) << g)) && w_cnt == 1) {
				const c64_ir_op *step = &u->ops[u->definitions[lv - 1]];
				uint64_t mag = stride_magnitude(u, step, g, C64_I64);
				if (mag > 0 && mag <= 4096) {
					for (uint32_t j = 0; j < u->count; ++j) {
						const c64_ir_op *q = &u->ops[j];
						if (q->tag == C64_IR_SIDE_EXIT &&
							(e->diamond_dst[j] || q->imm == u->entry.value))
							break;
						if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) ||
							!e->guarded[j])
							continue;
						c64_pointer_proof proof;
						if (!c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof) ||
							proof.constant || proof.offset < -4096 || proof.offset > 4096)
							continue;
						bool ok_ptr =
							!proof.indexed &&
							u->ops[u->definitions[proof.base - 1]].reg == g;
						bool ok_idx =
							proof.index && !proof.index_sxtw && rv_has(e, C64_INDEX_GUARD) &&
							mag <= 512 &&
							u->ops[u->definitions[proof.index - 1]].reg == g &&
							!((written | vec_writes) &
								(UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg));
						if (ok_ptr || ok_idx) {
							loop_proven |= UINT32_C(1) << g;
							e->stride_proven = true;
							break;
						}
					}
				}
			}
			/* Derived stride-proven loop pointer: g = inv_base + (stride_idx << shift)
				where inv_base < 32 GiB, stride_idx_0 < 4096, positive step << shift <= 4096,
				and g is unconditionally dereferenced each iteration (e.g. ud 0xb70). */
			if (self && !(loop_proven & (UINT32_C(1) << g))) {
				const c64_ir_op *add = &u->ops[u->definitions[lv - 1]];
				if (add->tag == C64_IR_ADD && add->type == C64_I64 && add->a && add->b) {
					bool deref_ok = false;
					for (uint32_t j = 0; j < u->count; ++j) {
						const c64_ir_op *q = &u->ops[j];
						if (q->tag == C64_IR_SIDE_EXIT &&
							(e->diamond_dst[j] || q->imm == u->entry.value))
							break;
						if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || !e->guarded[j])
							continue;
						c64_pointer_proof proof;
						if (c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof) &&
							!proof.constant && !proof.indexed && proof.offset >= -4096 &&
							proof.offset <= 4096 &&
							u->ops[u->definitions[proof.base - 1]].reg == g) {
							deref_ok = true;
							break;
						}
					}
					for (unsigned side = 0; deref_ok && side < 2; ++side) {
						c64_value vb = side ? add->b : add->a;
						c64_value vi = side ? add->a : add->b;
						const c64_ir_op *ob = &u->ops[u->definitions[vb - 1]];
						if (ob->tag != C64_IR_IMPORT || ob->type != C64_I64 || ob->reg == g ||
							((written | vec_writes | e->aligned_bases) & (UINT32_C(1) << ob->reg)))
							continue;
						unsigned shift = 0;
						const c64_ir_op *oi = &u->ops[u->definitions[vi - 1]];
						if (oi->tag == C64_IR_LSL && oi->type == C64_I64 && oi->imm <= 3) {
							shift = (unsigned)oi->imm;
							oi = &u->ops[u->definitions[oi->a - 1]];
						}
						if (oi->tag != C64_IR_ADD || oi->type != C64_I64 || !oi->a || !oi->b)
							continue;
						const c64_ir_op *ia = &u->ops[u->definitions[oi->a - 1]];
						const c64_ir_op *ib = &u->ops[u->definitions[oi->b - 1]];
						if (ia->tag != C64_IR_IMPORT || ia->type != C64_I64 ||
							ib->tag != C64_IR_CONST)
							continue;
						unsigned ig = ia->reg;
						if (ig == g || ig == ob->reg ||
							((vec_writes | e->aligned_bases) & (UINT32_C(1) << ig)))
							continue;
						int64_t step = (int64_t)ib->imm;
						if (step <= 0 || (uint64_t)step > (4096u >> shift))
							continue;
						unsigned iw_cnt = 0;
						bool iw_match = false;
						for (uint32_t j = 0; j < u->count; ++j)
							if (u->ops[j].tag == C64_IR_WRITE && !e->dead_write[j] &&
								u->ops[j].reg == ig) {
								++iw_cnt;
								iw_match = u->ops[j].type == C64_I64 && u->ops[j].a == oi->dst;
							}
						if (iw_cnt != 1 || !iw_match)
							continue;
						if (!(pointers & (UINT32_C(1) << ig)))
							loop_proven |= UINT32_C(1) << ig;
						pointers |= (UINT32_C(1) << ob->reg) | (UINT32_C(1) << ig);
						small_idx |= UINT32_C(1) << ig;
						loop_proven |= UINT32_C(1) << g;
						e->stride_proven = true;
						break;
					}
				}
			}
		}
	}
	for (unsigned pass = 0; pass < (self ? 2u : 1u); ++pass) {
		if (!pass && self && e->loop_f_pin) {
			bool skip_hi_check = false;
			if (!e->art->key.exact && rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ) &&
				e->fpcr_checked) {
				skip_hi_check = true;
				for (uint32_t i = 0; i < u->count; ++i)
					if (u->ops[i].tag == C64_IR_LOAD || u->ops[i].tag == C64_IR_STORE ||
						u->ops[i].tag == C64_IR_SIDE_EXIT) {
						skip_hi_check = false;
						break;
					}
				for (uint32_t i = 0; skip_hi_check && u->vector_prefix && i < u->instructions; ++i) {
					if (u->origins[i].opcode != C64_OP_SIMD)
						continue;
					c64_helper h;
					if (!c64_helper_classify(u->origins[i].word, &h) || h.count ||
						!rv_v_scalar_fp_form(&h) ||
						((h.effects.read_state | h.effects.write_state) & C64_H_MEM) ||
						!rv_sfp_batchable(h.id)) {
						skip_hi_check = false;
						break;
					}
				}
			}
			if (!skip_hi_check) {
				uint64_t m = e->loop_f_pin;
				bool any = false;
				while (m) {
					unsigned q = (unsigned)__builtin_ctzll(m);
					m &= m - 1u;
					int off = (int)(offsetof(c64_guest_context, v) + q * sizeof(c64_vector128));
					bool dbl = (e->loop_f_double & (UINT32_C(1) << q)) != 0;
					unsigned dst = any ? R_T1 : R_T0;
					rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), off + 8));
					if (any)
						rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
					any = true;
					if (!dbl) {
						rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), off + 4));
						rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
					}
				}
				if (any) {
					exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
					++e->fp_entry_guards;
				}
			}
		}
		if (!pass && self && u->vector_prefix && rv_has(e, C64_GUARD) && !e->art->key.exact &&
			!e->fpcr_checked) {
			bool reads_fpcr = false, writes_fpcr = false;
			for (uint32_t i = 0; i < u->instructions; ++i) {
				if (u->origins[i].opcode != C64_OP_SIMD)
					continue;
				c64_helper h;
				if (!c64_helper_classify(u->origins[i].word, &h) ||
					(h.effects.write_state & C64_H_FPCR)) {
					writes_fpcr = true;
					break;
				}
				if (h.effects.read_state & C64_H_FPCR)
					reads_fpcr = true;
			}
			if (reads_fpcr && !writes_fpcr) {
				exits[count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
				++e->fp_entry_guards;
				e->fpcr_checked = true;
			}
		}
		if (pass) {
			e->q_size = 0;
			e->vset_word = 0;
			e->vset_pos = 0;
			if (u->vector_prefix && e->loop_flag_indexed)
				count += word_loop_guards(e, u, exits + count);
			if (indexed)
				count += vector_index_guards(e, u, written, vec_writes, fp64, exits + count);
			count += vector_q_align_guards(e, u, vec_writes, exits + count);
			e->pass1_guards = count;
			e->loop = rv_offset(e);
		}
		uint32_t check = !self ? pointers
								: (pointers & (pass ? (written & ~loop_proven)
													: (~written | loop_proven)));
		uint32_t preloaded_regs = 0;
		bool allow_preload = !self && !e->art->key.exact;
		uint32_t natural = check & e->aligned_bases;
		if (natural) {
			rv_li(e, R_T2, (UINT64_MAX << rv_aperture_bits(e)) | (e->alignment - 1u));
			pointer_guard(e, u, natural, R_T2, 0, allow_preload, &preloaded_regs);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		uint32_t small_c = (!pass ? (check & small_idx) : 0u);
		if (small_c) {
			pointer_guard(e, u, small_c, 0, 12, allow_preload, &preloaded_regs);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		uint32_t sxtw_c = check & sxtw_idx & ~small_c;
		if (sxtw_c) {
			pointer_guard(e, u, sxtw_c, 0, 31, allow_preload, &preloaded_regs);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		check &= ~(natural | small_c | sxtw_c);
		uint32_t scaled = check & scaled_idx;
		if (scaled) {
			pointer_guard(e, u, scaled, 0, 32, allow_preload, &preloaded_regs);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		check &= ~scaled;
		if (check) {
			pointer_guard(e, u, check, 0, rv_aperture_bits(e), allow_preload, &preloaded_regs);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if ((self && pass) || (!self && !pass))
			count += vector_q_range_guards(e, u, self, exits + count,
											count < 33u ? 33u - count : 0u);
	}
	if (sp_entry_add) {
		if (count < 33u) {
			if (sp_entry_add <= 2047) {
				rv_addi(e, R_T0, e->art->host[31], (int)sp_entry_add);
			} else {
				rv_li(e, R_T1, (uint64_t)sp_entry_add);
				rv_alu(e, R_T0, 0, e->art->host[31], R_T1, 0);
			}
			rv_shift_i(e, R_T0, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		} else {
			e->sp_safe_write = 0;
			e->sp_guard_writes = true;
		}
	}
	if (!self) {
		e->pass1_guards = count;
		e->loop = rv_offset(e);
		e->q_size = 0;
		e->vset_word = 0;
		e->vset_pos = 0;
	}
	e->checked_gpr |= pointers & ~written & ~vec_writes;
	if (sp_inv && rv_has(e, C64_GUARD))
		e->checked_gpr |= UINT32_C(1) << 31;
	return count;
}

void rv_plan_page_base(rv_emitter *e, const c64_ir *u, bool is_self_loop) {
	if (!e->chain || !rv_has(e, C64_DIRECT_VA) || rv_has(e, C64_BIASED) ||
		!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact)
		return;
	uint64_t pages[8] = {0};
	unsigned counts[8] = {0};
	unsigned np = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) || !e->guarded[i])
			continue;
		c64_value av = e->address_base[i] ? e->address_base[i] : p->a;
		if (e->locations[av - 1])
			continue;
		const c64_ir_op *ad = &u->ops[u->definitions[av - 1]];
		uint64_t addr = ad->imm + (uint64_t)(int64_t)e->displacement[i];
		if (ad->tag != C64_IR_CONST || addr >= rv_aperture(e) ||
			(p->alignment > 1 && (addr & (p->alignment - 1)) != 0))
			continue;
		uint64_t hi = (addr + 0x800u) & ~UINT64_C(0xfff);
		if ((int64_t)(int32_t)hi != (int64_t)hi)
			continue;
		unsigned slot = np;
		for (unsigned k = 0; k < np; ++k)
			if (pages[k] == hi) {
				slot = k;
				break;
			}
		if (slot < 8) {
			if (slot == np) {
				pages[np] = hi;
				counts[np] = 0;
				++np;
			}
			++counts[slot];
		}
	}
	unsigned best = 0;
	uint64_t best_hi = 0;
	for (unsigned k = 0; k < np; ++k)
		if (counts[k] > best) {
			best = counts[k];
			best_hi = pages[k];
		}
	if (best < (is_self_loop ? 1u : 2u))
		return;
	bool clobbers_a2 = u->vector_prefix || (is_self_loop && u->term.tag == C64_CONDITIONAL && !e->fused);
	for (uint32_t i = 0; !clobbers_a2 && i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i])
			continue;
		bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
		if ((p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i]) ||
			(p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred) ||
			(p->tag == C64_IR_SELECT && e->side_flag[i] <= 0)) {
			clobbers_a2 = true;
			break;
		}
	}
	const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2};
	unsigned reg = 0;
	for (unsigned c = 0; c < 5 && !reg; ++c) {
		unsigned cand = cands[c];
		if ((cand == R_A7 && !rv_has(e, C64_ZBA)) || (cand == R_T3 && !rv_skip_budget(e)) ||
			(cand == R_A2 && clobbers_a2))
			continue;
		bool used = cand == e->generation_reg || cand == e->bias_reg || cand == e->hi_win_reg ||
					cand == e->hi_win_cache_reg[0] || cand == e->hi_win_cache_reg[1] ||
					cand == e->loop_flag_sreg;
		for (unsigned g = 0; g < 32 && !used; ++g)
			used |= e->art->host[g] == cand;
		for (uint32_t v = 0; v < u->values && !used; ++v)
			used |= e->locations[v] == (int)cand;
		if (!used)
			reg = cand;
	}
	if (!reg)
		return;
	rv_put(e, rv_u(RV_LUI, reg, (unsigned)(best_hi >> 12) & 0xfffffu));
	e->page_base_reg = reg;
	e->page_base_hi = best_hi;
	e->page_base_live = true;
}
