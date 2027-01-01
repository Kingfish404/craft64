#include "compile/backend/rv64/rvv/internal.h"

void rv_plan_scalar_fp(rv_emitter *e, const c64_ir *u) {
	memset(e->f_reg, 0, sizeof(e->f_reg));
	e->rvv_vec_regs = 0;
	if (!u->vector_prefix)
		return;
	uint16_t score[32] = {0};
	uint32_t sfp_ops = 0;
	bool has_rvv = rv_has(e, C64_RVV);
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!rv_classify_helper(u->origins[i].word, &h))
			continue;
		if (h.count) {
			bool is_ldst = h.id == C64_H_LDST2 || h.id == C64_H_LDST3 || h.id == C64_H_LDST4;
			if ((h.count == 1 || h.count == 2) && (h.size == 4 || h.size == 8) && !h.lane &&
				!is_ldst && h.id != C64_H_LD1R) {
				for (unsigned k = 0; k < h.count; ++k) {
					unsigned q = c64_transfer_register(&h, k);
					if (q < 32 && score[q] < 60000u)
						score[q] += 2u;
					if (!h.load && q < 32)
						sfp_ops |= UINT32_C(1) << q;
				}
			} else if (h.count == 1 && h.load && h.size < 4 && !h.lane && !is_ldst &&
						h.id != C64_H_LD1R && !score[h.rd]) {
				/* A spare F register can hold a zero-extended B/H load
					speculatively. Give S/D operands first choice. */
				score[h.rd] = 1;
			}
			continue;
		}
		if (h.id == C64_H_VLDR_LITERAL && (h.size == 4 || h.size == 8)) {
			if (h.rd < 32 && score[h.rd] < 60000u)
				score[h.rd] += 2u;
			if (h.rd < 32)
				sfp_ops |= UINT32_C(1) << h.rd;
			continue;
		}
		if (!rv_v_scalar_fp_form(&h)) {
			if (has_rvv && (rv_vector_form(&h) || (rv_has(e, C64_ZVFH) && rv_zvfh_form(&h)) ||
							(rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ) &&
							rv_fast_fp_vec_form(&h))))
				e->rvv_vec_regs |= (uint32_t)(h.effects.read_vec | h.effects.write_vec);
			if (h.length == 8 && (h.id == C64_H_VAND || h.id == C64_H_VORR ||
								h.id == C64_H_VEOR || h.id == C64_H_VNOT ||
								h.id == C64_H_VBIC || h.id == C64_H_USHR_D)) {
				uint64_t m = h.effects.read_vec | h.effects.write_vec;
				while (m) {
					unsigned q = (unsigned)__builtin_ctzll(m);
					m &= m - 1u;
					if (score[q] < 60000u)
						score[q] += 1u;
				}
			}
			continue;
		}
		uint64_t m = h.effects.read_vec | h.effects.write_vec;
		sfp_ops |= (uint32_t)m;
		while (m) {
			unsigned q = (unsigned)__builtin_ctzll(m);
			m &= m - 1u;
			if (score[q] < 60000u)
				score[q] += 3u;
		}
	}
	if (has_rvv) {
		/* Avoid caching S/D loads in scalar F registers when the register is only
			consumed by RVV NEON instructions (eliminates F->ctx->RVV store-to-load stalls). */
		uint32_t skip = e->rvv_vec_regs & ~sfp_ops;
		for (unsigned q = 0; q < 32u; ++q)
			if (skip & (UINT32_C(1) << q))
				score[q] = 0;
	}
	uint8_t pool[20];
	unsigned npool = 0;
	/* Prioritize RVC-compressible f8..f15 (unused fs0..fs1 + fa0..fa5) for 16-bit
		c.fld/c.fsd density, then fa6..fa7 and remaining callee-saved fs2..fs11. */
	if (e->chain) {
		for (unsigned s = e->spills; s < 2u; ++s)
			pool[npool++] = (uint8_t)rv_float_scratch(s);
	}
	for (unsigned r = 10u; r < 18u; ++r)
		pool[npool++] = (uint8_t)r;
	if (e->chain) {
		for (unsigned s = e->spills > 2u ? e->spills : 2u; s < RV_FLOAT_CALLEE; ++s)
			pool[npool++] = (uint8_t)rv_float_scratch(s);
	}
	for (unsigned slot = 0; slot < npool; ++slot) {
		unsigned best_q = 32u;
		uint16_t best_sc = 0;
		for (unsigned q = 0; q < 32u; ++q) {
			if (score[q] > best_sc) {
				best_sc = score[q];
				best_q = q;
			}
		}
		if (best_q >= 32u)
			break;
		e->f_reg[best_q] = pool[slot];
		score[best_q] = 0;
	}
}

static unsigned get_scalar_fp(rv_emitter *e, unsigned q, unsigned size, unsigned fallback) {
	bool dbl = size == 8;
	unsigned fr = e->f_reg[q];
	if (fr) {
		if ((e->f_loaded & rv_v_bit(q)) && ((bool)(e->f_double & rv_v_bit(q)) == dbl))
			return fr;
		if (rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(q)) && !(e->f_dirty & rv_v_bit(q))) {
			rv_v_config(e, size);
			rv_put(e, rv_vop(16, FVV, fr, q, 0)); /* vfmv.f.s fr, v_q */
			e->f_loaded |= rv_v_bit(q);
			if (dbl)
				e->f_double |= rv_v_bit(q);
			else
				e->f_double &= ~rv_v_bit(q);
			rv_f_mark_used(e, fr);
			return fr;
		}
		rv_v_flush_scalar_one(e, q);
		rv_v_flush_one(e, q);
		rv_put(e, rv_i(RV_FLOAD, fr, dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
		e->f_loaded |= rv_v_bit(q);
		if (dbl)
			e->f_double |= rv_v_bit(q);
		else
			e->f_double &= ~rv_v_bit(q);
		rv_f_mark_used(e, fr);
		return fr;
	}
	if (rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(q)) && !(e->f_dirty & rv_v_bit(q))) {
		rv_v_config(e, size);
		rv_put(e, rv_vop(16, FVV, fallback, q, 0)); /* vfmv.f.s fallback, v_q */
		return fallback;
	}
	rv_v_flush_one(e, q);
	rv_put(e, rv_i(RV_FLOAD, fallback, dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
	return fallback;
}
static void store_scalar_fp(rv_emitter *e, unsigned q, unsigned size, unsigned freg) {
	unsigned fr = e->f_reg[q];
	if (fr) {
		bool dbl = size == 8;
		if (freg != fr)
			rv_put(e, rv_float(RV_FSGNJ, dbl ? 1u : 0u, 0, fr, freg, freg));
		e->q_loaded &= ~rv_v_bit(q);
		e->q_dirty &= ~rv_v_bit(q);
		e->f_loaded |= rv_v_bit(q);
		e->f_dirty |= rv_v_bit(q);
		if (dbl)
			e->f_double |= rv_v_bit(q);
		else
			e->f_double &= ~rv_v_bit(q);
		rv_f_mark_used(e, fr);
		return;
	}
	int off = rv_v_vec_offset(q);
	rv_put(e, rv_s(RV_FSTORE, size == 8 ? 3u : 2u, rv_ctx(e), freg, off));
	if (size == 4)
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
	e->q_loaded &= ~rv_v_bit(q);
	e->q_dirty &= ~rv_v_bit(q);
}

static bool scalar_fp_emit_move_sel(rv_emitter *e, const c64_helper *h, unsigned i) {
	switch (h->id) {
	case C64_H_READ_FPCR:
	case C64_H_READ_FPSR: {
		bool status = h->id == C64_H_READ_FPSR;
		if (status) {
			e->fflags_pending |= e->loop_defers_fflags;
			e->vxsat_pending |= e->loop_defers_vxsat;
			rv_v_flush_fflags_nx(e);
			rv_v_flush_vxsat(e);
		} else if (i && e->nx_in_a3_at == i)
			e->nx_in_a3_at = i + 1;
		if (h->rd < 31) {
			int off = status ? (int)offsetof(c64_guest_context, fpsr) : (int)offsetof(c64_guest_context, fpcr);
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), off));
			rv_v_write_gpr(e, h->rd, R_A0);
		}
		return true;
	}
	case C64_H_FMOV:
	case C64_H_FABS:
	case C64_H_FNEG: {
		unsigned fd = e->f_reg[h->rd];
		if (fd) {
			unsigned fmt = h->size == 8 ? 1u : 0u;
			unsigned f3 = h->id == C64_H_FMOV ? 0u : h->id == C64_H_FNEG ? 1u : 2u;
			unsigned fn;
			if (!fmt && (e->f_loaded & e->f_double & rv_v_bit(h->rn))) {
				/* A D register's low word need not be NaN-boxed. Transfer its
					raw bits without spilling or changing the source width. */
				rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_A0, e->f_reg[h->rn], 0));
				rv_put(e, rv_float(RV_FMOVE_FROM_INT, 0, 0, fd, R_A0, 0));
				fn = fd;
			} else {
				fn = get_scalar_fp(e, h->rn, h->size, fd);
			}
			if (f3 || fd != fn)
				rv_put(e, rv_float(RV_FSGNJ, fmt, f3, fd, fn, fn));
			store_scalar_fp(e, h->rd, h->size, fd);
			return true;
		}
		rv_v_flush_scalar_one(e, h->rn);
		rv_v_flush_one(e, h->rn);
		rv_put(e, rv_i(RV_LOAD, R_A0, h->size == 8 ? 3u : 6u, rv_ctx(e), rv_v_vec_offset(h->rn)));
		unsigned sign_bit = h->size == 8 ? 63u : 31u;
		if (h->id == C64_H_FABS) {
			if (rv_has(e, C64_ZBS))
				rv_put(e, rv_scalar(RV_BCLRI, R_A0, R_A0, sign_bit));
			else {
				rv_shift_i(e, R_A0, R_A0, 64u - sign_bit, C64_SHIFT_LSL);
				rv_shift_i(e, R_A0, R_A0, 64u - sign_bit, C64_SHIFT_LSR);
			}
		} else if (h->id == C64_H_FNEG) {
			if (rv_has(e, C64_ZBS))
				rv_put(e, rv_scalar(RV_BINVI, R_A0, R_A0, sign_bit));
			else {
				rv_li(e, R_T0, UINT64_C(1) << sign_bit);
				rv_alu(e, R_A0, 4, R_A0, R_T0, 0);
			}
		}
		int off = rv_v_vec_offset(h->rd);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		e->f_loaded &= ~rv_v_bit(h->rd);
		e->f_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_FIMM: {
		unsigned imm = (h->word >> 13) & 255u;
		unsigned exp = (imm & 64u) ? (h->size == 4 ? 124u : 1020u) : (h->size == 4 ? 128u : 1024u);
		unsigned frac = h->size == 4 ? 23u : 52u;
		uint64_t sign = UINT64_C(1) << (h->size * 8u - 1u);
		uint64_t val = ((imm & 128u) ? sign : 0) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
						((uint64_t)(imm & 15u) << (frac - 4u));
		rv_li(e, R_A0, val);
		unsigned fd = e->f_reg[h->rd];
		if (fd) {
			unsigned fmt = h->size == 8 ? 1u : 0u;
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, fd, R_A0, 0));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded |= rv_v_bit(h->rd);
			e->f_dirty |= rv_v_bit(h->rd);
			if (fmt)
				e->f_double |= rv_v_bit(h->rd);
			else
				e->f_double &= ~rv_v_bit(h->rd);
			rv_f_mark_used(e, fd);
			return true;
		}
		int off = rv_v_vec_offset(h->rd);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_S_TO_W:
	case C64_H_D_TO_X: {
		bool dbl = h->id == C64_H_D_TO_X;
		unsigned fn = e->f_reg[h->rn];
		if (fn && (e->f_loaded & rv_v_bit(h->rn)) &&
			(!dbl || (e->f_double & rv_v_bit(h->rn)))) {
			unsigned fmt = (e->f_double & rv_v_bit(h->rn)) ? 1u : 0u;
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_A0, fn, 0));
			if (!dbl)
				rv_extend(e, R_A0, R_A0, 32, false);
			if (h->rd < 31)
				rv_v_write_gpr(e, h->rd, R_A0);
			return true;
		}
		if (rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(h->rn)) &&
			!(e->f_dirty & rv_v_bit(h->rn))) {
			rv_v_config(e, dbl ? 8u : 4u);
			rv_v_op(e, 16, MVV, R_A0, h->rn, 0); /* vmv.x.s a0, v_rn */
			if (!dbl)
				rv_extend(e, R_A0, R_A0, 32, false);
			if (h->rd < 31)
				rv_v_write_gpr(e, h->rd, R_A0);
			return true;
		}
		rv_v_flush_scalar_one(e, h->rn);
		rv_v_flush_one(e, h->rn);
		rv_put(e, rv_i(RV_LOAD, R_A0, dbl ? 3u : 6u, rv_ctx(e), rv_v_vec_offset(h->rn)));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	case C64_H_W_TO_S:
	case C64_H_X_TO_D: {
		bool dbl = h->id == C64_H_X_TO_D;
		unsigned src = rv_v_gpr(e, h->rn, R_A0, false);
		unsigned fd = e->f_reg[h->rd];
		if (fd) {
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, dbl ? 1u : 0u, 0, fd, src, 0));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded |= rv_v_bit(h->rd);
			e->f_dirty |= rv_v_bit(h->rd);
			if (dbl)
				e->f_double |= rv_v_bit(h->rd);
			else
				e->f_double &= ~rv_v_bit(h->rd);
			rv_f_mark_used(e, fd);
			return true;
		}
		if (!dbl) {
			rv_extend(e, R_A0, src, 32, false);
			src = R_A0;
		}
		int off = rv_v_vec_offset(h->rd);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, off));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_HIGH_TO_X: {
		if (rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(h->rn)) &&
			!(e->f_dirty & rv_v_bit(h->rn))) {
			rv_v_config(e, 8);
			uint32_t reserved = rv_v_bit(h->rn);
			unsigned tmp = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, tmp, h->rn, 1); /* vslidedown.vi tmp, rn, 1 */
			rv_v_op(e, 16, MVV, R_A0, tmp, 0); /* vmv.x.s a0, tmp */
			if (h->rd < 31)
				rv_v_write_gpr(e, h->rd, R_A0);
			return true;
		}
		rv_v_flush_scalar_one(e, h->rn);
		rv_v_flush_one(e, h->rn);
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), rv_v_vec_offset(h->rn) + 8));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	case C64_H_X_TO_HIGH: {
		rv_v_flush_scalar_one(e, h->rd);
		rv_v_flush_one(e, h->rd);
		unsigned val = rv_v_gpr(e, h->rn, R_A0, false);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), val, rv_v_vec_offset(h->rd) + 8));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		e->f_loaded &= ~rv_v_bit(h->rd);
		e->f_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_INS_GPR: {
		rv_v_flush_scalar_one(e, h->rd);
		rv_v_flush_one(e, h->rd);
		unsigned val = rv_v_gpr(e, h->rn, R_A0, false);
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), val, rv_v_vec_offset(h->rd) + (int)(h->lane_index * h->size)));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		e->f_loaded &= ~rv_v_bit(h->rd);
		e->f_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_INS_ELEMENT: {
		if (rv_v_ins_element_emit(e, h))
			return true;
		rv_v_flush_scalar_one(e, h->rn);
		rv_v_flush_one(e, h->rn);
		rv_v_flush_scalar_one(e, h->rd);
		rv_v_flush_one(e, h->rd);
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		rv_put(e, rv_i(RV_LOAD, R_A0, w, rv_ctx(e), rv_v_vec_offset(h->rn) + (int)(h->second * h->size)));
		rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), R_A0, rv_v_vec_offset(h->rd) + (int)(h->lane_index * h->size)));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		e->f_loaded &= ~rv_v_bit(h->rd);
		e->f_dirty &= ~rv_v_bit(h->rd);
		return true;
	}
	case C64_H_FCSEL: {
		enum { FS0 = 29, FS1 = 30, FS2 = 31 };
		c64_condition cond = (c64_condition)((h->word >> 12) & 15);
		if (e->simd_flag[i] > 0) {
			rv_compare_predicate(e, &e->unit->ops[e->simd_flag[i] - 1], cond);
		} else {
			if (e->incoming_compare)
				rv_vector_flush(e);
			rv_predicate(e, cond);
		}
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, h->size, FS0);
		unsigned fm = get_scalar_fp(e, h->rm, h->size, FS1);
		unsigned dst = e->f_reg[h->rd] ? e->f_reg[h->rd] : FS2;
		if (dst == fn) {
			if (dst != fm) {
				uint32_t keep = rv_edge(e, rv_b(1, rv_bool(e), 0, 0));
				rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fm, fm));
				rv_bind(e, keep, rv_offset(e));
			}
		} else if (dst == fm) {
			uint32_t keep = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fn, fn));
			rv_bind(e, keep, rv_offset(e));
		} else {
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fn, fn));
			uint32_t done = rv_edge(e, rv_b(1, rv_bool(e), 0, 0));
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fm, fm));
			rv_bind(e, done, rv_offset(e));
		}
		store_scalar_fp(e, h->rd, h->size, dst);
		return true;
	}
	default:
		return false;
	}

}

static bool fcmp_branch_spec(c64_condition cond, unsigned *f3, bool *swap, bool *invert) {
	static const uint8_t spec[16] = {
		[C64_EQ] = 0x10 | 2u, [C64_NE] = 0x18 | 2u, [C64_CS] = 0x18 | 1u, [C64_CC] = 0x10 | 1u,
		[C64_MI] = 0x10 | 1u, [C64_PL] = 0x18 | 1u, [C64_HI] = 0x18 | 0u, [C64_LS] = 0x10 | 0u,
		[C64_GE] = 0x14 | 0u, [C64_LT] = 0x1c | 0u, [C64_GT] = 0x14 | 1u, [C64_LE] = 0x1c | 1u,
	};
	if ((unsigned)cond >= 16u || !spec[cond])
		return false;
	*f3 = spec[cond] & 3u;
	*swap = (spec[cond] & 4u) != 0;
	*invert = (spec[cond] & 8u) != 0;
	return true;
}

static bool fcmp_kills_nzcv(const rv_emitter *e, uint32_t start, bool allow_mem, uint32_t src_mask) {
	const c64_ir *u = e->unit;
	unsigned flags = e->art->key.flags;
	bool can_simd_load = (flags & (C64_DIRECT_VA | C64_GUARD)) == (C64_DIRECT_VA | C64_GUARD);
	uint32_t op = 0;
	while (op < u->count && u->ops[op].origin < start)
		++op;
	for (uint32_t o = start; o < u->instructions; ++o) {
		if (u->origins[o].opcode == C64_OP_SIMD) {
			c64_helper nh;
			if (!rv_classify_helper(u->origins[o].word, &nh) || (nh.effects.read_state & C64_H_NZCV))
				return false;
			if (nh.effects.write_state & C64_H_NZCV)
				return true;
			if (!allow_mem &&
				(rv_atomic_form(&nh, flags) || nh.id == C64_H_ISB ||
				(nh.effects.write_vec & src_mask) ||
				(nh.count && (!can_simd_load || !nh.load || nh.lane ||
								(!(flags & C64_RVV) && nh.size == 16)))))
				return false;
			continue;
		}
		while (op < u->count && u->ops[op].origin < o)
			++op;
		while (op < u->count && u->ops[op].origin == o) {
			c64_ir_tag tg = u->ops[op].tag;
			if (tg == C64_IR_SELECT || tg == C64_IR_COND_FLAGS ||
				(tg == C64_IR_SIDE_EXIT && (!allow_mem || !u->ops[op].mode)) ||
				(!allow_mem && (tg == C64_IR_LOAD || tg == C64_IR_STORE)))
				return false;
			if (tg == C64_IR_FLAGS || tg == C64_IR_LOGIC_FLAGS)
				return true;
			++op;
		}
	}
	return false;
}

static bool scalar_fp_emit_cmp_cvt(rv_emitter *e, const c64_helper *h, unsigned i) {
	enum { F0 = 29, F1 = 30, F2 = 31 };
	if (h->id == C64_H_VFCMEQ || h->id == C64_H_VFCMEQ_ZERO ||
		h->id == C64_H_VFCMP_REG || h->id == C64_H_VFCMP_ZERO) {
		rv_fp_cmp cmp;
		struct rv_vec_cold *vc = nullptr;
		if (!rv_v_prepare_cmp(e, h, i, &cmp, &vc))
			return true;
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		unsigned fm = cmp.zero ? F1 : get_scalar_fp(e, h->rm, h->size, F1);
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, cmp.zero ? 32u : fm, 32u);
		if (cmp.zero)
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, fm, 0, 0));
		if (cmp.absolute) {
			rv_put(e, rv_float(RV_FSGNJ, fmt, 2, F0, fn, fn));
			rv_put(e, rv_float(RV_FSGNJ, fmt, 2, F1, fm, fm));
			fn = F0; fm = F1;
		}
		rv_put(e, rv_float(RV_FCOMPARE, fmt, cmp.predicate, R_A0,
							cmp.reverse ? fm : fn, cmp.reverse ? fn : fm));
		if (!rv_has(e, C64_FAST_FP))
			rv_v_cmp_flags(e);
		rv_alu(e, R_A0, 0, 0, R_A0, 32); /* neg: 0/1 to the guest lane mask */
		unsigned fd = e->f_reg[h->rd] ? e->f_reg[h->rd] : F2;
		rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, fd, R_A0, 0));
		store_scalar_fp(e, h->rd, h->size, fd);
		return true;
	}
	if (h->id == C64_H_FCMP || h->id == C64_H_FCMP_ZERO || h->id == C64_H_FCCMP) {
		unsigned fmt = h->size == 8 ? 1u : 0u;
		uint32_t cond_false = 0, cond_done = 0;
		if (h->id == C64_H_FCCMP && e->incoming_compare)
			rv_vector_flush(e);
		/* Load/flush scalar FP operands before any conditional skip so both paths
			agree on q_loaded/q_dirty/f_loaded/f_dirty cache state. */
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		unsigned fm;
		if (h->id == C64_H_FCMP || h->id == C64_H_FCCMP)
			fm = get_scalar_fp(e, h->rm, h->size, F1);
		else {
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, F1, 0, 0));
			fm = F1;
		}
		if (h->id == C64_H_FCCMP) {
			rv_predicate(e, (c64_condition)((h->word >> 12) & 15));
			cond_false = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
		}
		if (e->chain && !e->art->key.exact && rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ) &&
			(h->id == C64_H_FCMP || h->id == C64_H_FCMP_ZERO) &&
			i + 1u < e->unit->instructions && !e->diamond_join[i + 1u]) {
			const c64_ir *u = e->unit;
			uint32_t b_orig = i + 1u;
			uint32_t inter_writes = 0;
			while (b_orig < u->instructions && b_orig - i <= 16u && !e->diamond_join[b_orig]) {
				if (u->origins[b_orig].opcode == C64_OP_B_COND)
					break;
				if (u->origins[b_orig].opcode != C64_OP_SIMD) {
					b_orig = u->instructions;
					break;
				}
				c64_helper ih;
				if (!rv_classify_helper(u->origins[b_orig].word, &ih) || ih.count ||
					((ih.effects.read_state | ih.effects.write_state) &
					(C64_H_NZCV | C64_H_MEM | C64_H_FPCR))) {
					b_orig = u->instructions;
					break;
				}
				bool safe_inter =
					(ih.size == 4 || ih.size == 8) &&
					((ih.id == C64_H_DUP_SCALAR && e->f_reg[ih.rd]) ||
					ih.id == C64_H_FADD || ih.id == C64_H_FSUB || ih.id == C64_H_FMUL ||
					ih.id == C64_H_FNMUL ||
					(ih.id >= C64_H_FMADD && ih.id <= C64_H_FNMSUB) ||
					ih.id == C64_H_FABS || ih.id == C64_H_FNEG || ih.id == C64_H_FMOV ||
					(rv_has(e, C64_RVV) && ih.length == 16 &&
					(ih.id >= C64_H_VFADD && ih.id <= C64_H_VFMLS)));
				if (!safe_inter) {
					b_orig = u->instructions;
					break;
				}
				inter_writes |= ih.effects.write_vec;
				++b_orig;
			}
			unsigned cmp_f3 = 0;
			bool swap_ops = false, invert = false, can_fuse = false;
			if (b_orig + 1u == u->instructions && u->term.tag == C64_CONDITIONAL &&
				fcmp_branch_spec(u->term.condition, &cmp_f3, &swap_ops, &invert)) {
				bool self = u->entry.value == u->term.target.value ||
							u->entry.value == u->term.next.value;
				can_fuse = (rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) &&
							rv_has(e, C64_DEAD_TAKEN) && rv_has(e, C64_DEAD_NEXT)) ||
							(self && fcmp_kills_nzcv(e, 0, true, 0));
			} else if (b_orig + 1u < u->instructions && u->origins[b_orig].opcode == C64_OP_B_COND) {
				uint32_t src_mask =
					rv_v_bit(h->rn) | (h->id == C64_H_FCMP ? rv_v_bit(h->rm) : 0u);
				for (uint32_t k = 0; k < u->count; ++k) {
					if (u->ops[k].origin == b_orig && u->ops[k].tag == C64_IR_SIDE_EXIT &&
						!u->ops[k].mode) {
						bool src_ok = e->diamond_dst[k] != 0 || !(inter_writes & src_mask);
						if (src_ok &&
							fcmp_branch_spec(u->ops[k].condition, &cmp_f3, &swap_ops, &invert) &&
							fcmp_kills_nzcv(e, b_orig + 1u, false,
											e->diamond_dst[k] ? 0u : src_mask) &&
							(!e->diamond_dst[k] ||
							fcmp_kills_nzcv(e, e->diamond_dst[k], false, 0u)))
							can_fuse = true;
						break;
					}
				}
			}
			if (can_fuse) {
				if (!e->fpcr_checked) {
					struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
					if (!vc)
						return true;
					vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
					e->fpcr_checked = true;
				}
				rv_put(e, rv_float(RV_FCOMPARE, fmt, cmp_f3, rv_bool(e),
									swap_ops ? fm : fn, swap_ops ? fn : fm));
				e->scalar_fp_pending = true;
				e->incoming_compare = false;
				e->fcmp_fused = true; e->fcmp_invert = invert; e->fcmp_origin = b_orig - 1u;
				e->fcmp_rn = (uint8_t)h->rn; e->fcmp_rm = (uint8_t)h->rm;
				e->fcmp_fmt = (uint8_t)fmt; e->fcmp_zero = h->id == C64_H_FCMP_ZERO;
				return true;
			}
		}
		bool fast_nan = rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ);
		struct rv_vec_cold *vc = nullptr;
		if (!e->fpcr_checked || !fast_nan) {
			vc = rv_v_alloc_vec_cold(e, i);
			if (!vc)
				return true;
		}
		if (!e->fpcr_checked) {
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
			if (h->id != C64_H_FCCMP)
				e->fpcr_checked = true;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, h->id == C64_H_FCMP_ZERO ? 32u : fm, 32u);
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T0, fn, fm));
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, fn, fm));
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T2, fm, fn));
		rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
		rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
		if (fast_nan) {
			rv_put(e, rv_i(RV_IMM, R_A0, 3, R_A0, 1));
			rv_shift_i(e, R_A0, R_A0, 28, C64_SHIFT_LSL);
			rv_shift_i(e, R_T2, R_T0, 31, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
		} else {
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_A0, 0, 0));
			rv_shift_i(e, R_A0, R_T0, 31, C64_SHIFT_LSL);
		}
		e->scalar_fp_pending = true;
		rv_shift_i(e, R_T1, R_T1, 30, C64_SHIFT_LSL);
		rv_alu(e, R_A0, 6, R_A0, R_T1, 0);
		rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
		rv_shift_i(e, R_T0, R_T0, 29, C64_SHIFT_LSL);
		rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
		if (h->id == C64_H_FCCMP) {
			cond_done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, cond_false, rv_offset(e));
			rv_li(e, R_A0, (uint64_t)(h->word & 15u) << 28);
			rv_bind(e, cond_done, rv_offset(e));
		}
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
		rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
		e->incoming_compare = false;
		return true;
	}

	if (h->id == C64_H_FJCVTZS) {
		unsigned fn = get_scalar_fp(e, h->rn, 8, F0);
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return true;
		if (!e->fpcr_checked) {
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
			e->fpcr_checked = true;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, 1u, fn, 32u, 32u);
		rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T1, fn, 0));
		rv_shift_i(e, R_T0, R_T1, 52, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 0x7ff));
		rv_li(e, R_T2, 1054u);
		uint32_t in_range = rv_edge(e, rv_b(6, R_T0, R_T2, 0));
		rv_li(e, R_T2, UINT64_C(0xc1e0000000000000));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, R_T2, 0));
		rv_bind(e, in_range, rv_offset(e));
		rv_put(e, rv_float(RV_FCVT_TO_INT, 1, 1, R_A0, fn, 0));
		rv_put(e, rv_float(RV_FCVT_FROM_INT, 1, 0, F1, R_A0, 0));
		rv_put(e, rv_float(RV_FCOMPARE, 1, 2, R_T2, F1, fn));
		rv_shift_i(e, R_T0, R_T1, 1, C64_SHIFT_LSL);
		uint32_t not_zero = rv_edge(e, rv_b(1, R_T0, 0, 0));
		uint32_t pos_zero = rv_edge(e, rv_b(5, R_T1, 0, 0));
		rv_addi(e, R_T2, 0, 0);
		rv_bind(e, not_zero, rv_offset(e));
		rv_bind(e, pos_zero, rv_offset(e));
		rv_shift_i(e, R_T0, R_T2, 30, C64_SHIFT_LSL);
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, nzcv)));
		rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
		e->incoming_compare = false;
		e->scalar_fp_pending = true;
		e->fflags_pending = true;
		if (h->rd < 31) {
			rv_extend(e, R_A0, R_A0, 32, false);
			rv_v_write_gpr(e, h->rd, R_A0);
		}
		return true;
	}

	if (h->id == C64_H_SCVTF || h->id == C64_H_UCVTF || h->id == C64_H_LANE_SCVTF ||
		h->id == C64_H_LANE_UCVTF || h->id == C64_H_FIX_SCVTF || h->id == C64_H_FIX_UCVTF) {
		unsigned fmt = h->size == 8 ? 1u : 0u;
		bool lane_src = h->id == C64_H_LANE_SCVTF || h->id == C64_H_LANE_UCVTF;
		bool fixed = h->id == C64_H_FIX_SCVTF || h->id == C64_H_FIX_UCVTF;
		bool is64 = lane_src ? (h->size == 8) : ((h->word >> 31) != 0);
		bool uns = h->id == C64_H_UCVTF || h->id == C64_H_LANE_UCVTF || h->id == C64_H_FIX_UCVTF;
		unsigned kind = (is64 ? 2u : 0u) | (uns ? 1u : 0u);
		unsigned src;
		if (lane_src) {
			rv_v_flush_scalar_one(e, h->rn);
			rv_v_flush_one(e, h->rn);
			rv_put(e, rv_i(RV_LOAD, R_T0, is64 ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(h->rn)));
			src = R_T0;
		} else {
			src = rv_v_gpr(e, h->rn, R_T0, false);
		}
		if (!e->fpcr_checked) {
			struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
			if (!vc)
				return true;
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T1, R_T2);
			e->fpcr_checked = true;
		}
		unsigned dst = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
		rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, dst, src, kind));
		if (fixed && h->shift) {
			uint64_t scale = fmt ? ((uint64_t)(1023u - h->shift) << 52)
								: ((uint64_t)(127u - h->shift) << 23);
			rv_li(e, R_T0, scale);
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, F1, R_T0, 0));
			rv_put(e, rv_float(RV_FMUL, fmt, 0, dst, dst, F1));
		}
		/* Even exact W -> D conversions need a drain before RVV FP. The
			normal block-exit NX check also covers chained successors. */
		if (!rv_has(e, C64_FAST_FP)) {
			e->scalar_fp_pending = true;
			e->fflags_pending = true;
		}
		store_scalar_fp(e, h->rd, h->size, dst);
		return true;
	}

	return false;
}

static bool scalar_fused(c64_helper_id id) {
	return id == C64_H_FMADD || id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB ||
			id == C64_H_VFMLA_ELEM || id == C64_H_VFMLS_ELEM;
}

static bool scalar_needs_tiny(c64_helper_id id) {
	return scalar_fused(id) || id == C64_H_FMUL || id == C64_H_FNMUL || id == C64_H_FDIV ||
			id == C64_H_FCVT_TO_S || id == C64_H_VFMUL_ELEM;
}

static bool scalar_move(c64_helper_id id) {
	return id == C64_H_FMOV || id == C64_H_FABS || id == C64_H_FNEG || id == C64_H_FIMM;
}

/* Only the final arithmetic operation may use an uncached destination.
	Loads and sign moves stay speculative until a later arithmetic guard. */
static unsigned scalar_batch_end(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (rv_has(e, C64_FP_FZ) || !rv_sfp_batchable(h->id))
		return i + 1;
	uint32_t doubles = e->f_double;
	unsigned end = i + 1;
	uint32_t dsts = 0, tiny = 0, commit = 0;
	bool loaded = false;
	c64_helper next;
	const c64_helper *op = h;
	for (unsigned k = i;;) {
		uint32_t writes = op->effects.write_vec;
		/* Reloading a dirty operand at a different width would write
			through to the pre-batch context. Unrelated widths are safe. */
		uint32_t wrong = op->size == 8 ? ~doubles : doubles;
		if ((tiny & writes) || (op->effects.read_vec & (e->f_dirty | dsts) & wrong))
			break;
		if (op->count) {
			/* The first member of a pair can be overwritten before a
				fault on the second. Never spill a speculative first member. */
			if (!rv_v_batch_load(e, op, k, false) ||
				(op->count == 2 && (dsts & rv_v_bit(op->rd))))
				break;
			loaded = true;
		} else if (rv_sfp_batchable(op->id)) {
			if (op->size != h->size)
				break;
			/* Keep a destructive fused update separate when its addend
				is a live result from before a load. Short chains otherwise
				repeatedly spill both the accumulator and the load temporary. */
			if (loaded && end == i + 1 && scalar_fused(op->id) && op->ra == op->rd &&
				op->rd == h->rd)
				break;
			end = k + 1;
			commit = dsts | writes;
			if (scalar_needs_tiny(op->id)) {
				tiny |= writes;
				if (__builtin_popcount(tiny) == RV_FP_TINY_LIMIT)
					break;
			}
		} else if (!scalar_move(op->id))
			break;
		doubles = op->size == 8 ? doubles | writes : doubles & ~writes;
		dsts |= writes;
		if (!e->f_reg[op->rd] || ++k == e->unit->instructions || e->diamond_join[k] ||
			e->unit->origins[k].opcode != C64_OP_SIMD ||
			!rv_classify_helper(e->unit->origins[k].word, &next))
			break;
		op = &next;
	}
	if (end > i + 1) {
		uint64_t dirty = (e->f_dirty | e->q_dirty) & commit;
		while (dirty) {
			unsigned q = (unsigned)__builtin_ctzll(dirty);
			dirty &= dirty - 1u;
			rv_v_flush_scalar_one(e, q);
			rv_v_flush_one(e, q);
		}
	}
	return end;
}

static void scalar_fp_emit_arith(rv_emitter *e, const c64_helper *h, unsigned i) {
	enum { F0 = 29, F1 = 30, F2 = 31 };
	if ((h->id >= C64_H_FRINTN && h->id <= C64_H_FRINTA) ||
		h->id == C64_H_FRINTX || h->id == C64_H_FRINTI) {
		static const unsigned rmode[5] = {0u, 3u, 2u, 1u, 4u}; /* N, P, M, Z, A */
		unsigned fmt = h->size == 8 ? 1u : 0u;
		bool exact = h->id == C64_H_FRINTX;
		unsigned rm = (exact || h->id == C64_H_FRINTI) ? 0u : rmode[h->id - C64_H_FRINTN];
		unsigned kind = fmt ? 2u : 0u;
		if (!exact)
			rv_v_flush_fflags_nx(e);
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F1);
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
			e->fpcr_checked = true;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, 32u, 32u);
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T1, fn, 0));
		rv_shift_i(e, R_T1, R_T1, fmt ? 52u : 23u, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, fmt ? 0x7ff : 0xff));
		rv_li(e, R_T2, fmt ? 1075u : 150u);
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(7, R_T1, R_T2, 0));
		rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, fn, kind));
		rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, F0, R_T0, kind));
		rv_put(e, rv_float(RV_FSGNJ, fmt, 0, F0, F0, fn));
		if (exact) {
			if (!rv_has(e, C64_FAST_FP)) {
				e->scalar_fp_pending = true;
				e->fflags_pending = true;
			}
		} else if (!rv_has(e, C64_FAST_FP)) {
			rv_put(e, rv_csr(0, 5, 0, 1)); /* FRINT[NPMZAI] never sets FPSR.IXC. */
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
		}
		store_scalar_fp(e, h->rd, h->size, F0);
		return;
	}

	if (h->id == C64_H_FADDP_SCALAR) {
		unsigned opbits = (h->word >> 12) & 3u;
		bool across = !(h->word & (1u << 28));
		unsigned fmt = h->size == 8 ? 1u : 0u;
		int off = rv_v_vec_offset(h->rn);
		if (!across && rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(h->rn)) &&
			!(e->f_dirty & rv_v_bit(h->rn))) {
			rv_v_config(e, h->size);
			uint32_t reserved = rv_v_bit(h->rn);
			unsigned tmp = rv_v_scratch(e, &reserved);
			rv_put(e, rv_vop(16, FVV, F0, h->rn, 0)); /* vfmv.f.s F0, v_rn */
			rv_v_op(e, 15, VI, tmp, h->rn, 1);        /* vslidedown.vi tmp, v_rn, 1 */
			rv_put(e, rv_vop(16, FVV, F1, tmp, 0));   /* vfmv.f.s F1, tmp */
		} else {
			rv_v_flush_scalar_one(e, h->rn);
			rv_v_flush_one(e, h->rn);
			rv_put(e, rv_i(RV_FLOAD, F0, fmt ? 3 : 2, rv_ctx(e), off));
			rv_put(e, rv_i(RV_FLOAD, F1, fmt ? 3 : 2, rv_ctx(e), off + (int)h->size));
		}
		if (opbits != 1u) {
			unsigned f3 = (h->word & (1u << 23)) ? 0u : 1u;
			struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
			if (!vc)
				return;
			if (!e->fpcr_checked) {
				vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
				e->fpcr_checked = true;
			}
			if (rv_has(e, C64_FP_FZ))
				rv_v_scalar_fz_guard(e, vc, fmt, F0, F1, 32u);
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, F0, F0));
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, F1, F1));
			rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F0, F0, F1));
			if (across) {
				rv_put(e, rv_i(RV_FLOAD, F1, 2, rv_ctx(e), off + 8));
				rv_put(e, rv_i(RV_FLOAD, F2, 2, rv_ctx(e), off + 12));
				if (rv_has(e, C64_FP_FZ))
					rv_v_scalar_fz_guard(e, vc, fmt, F1, F2, 32u);
				rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, F1, F1));
				rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, F2, F2));
				rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F1, F1, F2));
				rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F0, F0, F1));
			}
			e->scalar_fp_pending = true;
			store_scalar_fp(e, h->rd, h->size, F0);
			return;
		}
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return;
			unsigned fd = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
			rv_put(e, rv_float(RV_FADD, fmt, 0, fd, F0, F1));
			store_scalar_fp(e, h->rd, h->size, fd);
			return;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_save_batch_nx(e, i);
		struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
		if (!vc)
			return;
		vc->fp_probe.size = h->size;
		if (rv_has(e, C64_FP_FZ)) {
			vc->saved_nx = vc->flush_fflags;
			rv_v_scalar_fz_guard(e, vc, fmt, F0, F1, 32u);
		}
		rv_put(e, rv_float(RV_FADD, fmt, 0, F0, F0, F1));
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, 0, F0, F0));
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, F0, 32u, 32u);
		rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_SCALAR, .size = h->size,
												.tiny_dsts = 0, .sets_nx = true});
		store_scalar_fp(e, h->rd, h->size, F0);
		return;
	}

	if (h->id == C64_H_FMAX || h->id == C64_H_FMIN || h->id == C64_H_FMAXNM || h->id == C64_H_FMINNM) {
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		unsigned fm = get_scalar_fp(e, h->rm, h->size, F1);
		unsigned f3 = (h->id == C64_H_FMAX || h->id == C64_H_FMAXNM) ? 1u : 0u;
		bool nm = h->id == C64_H_FMAXNM || h->id == C64_H_FMINNM;
		if (nm && rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return;
			unsigned fd = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
			rv_put(e, rv_float(RV_FMINMAX, fmt, f3, fd, fn, fm));
			store_scalar_fp(e, h->rd, h->size, fd);
			return;
		}
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
			e->fpcr_checked = true;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, fm, 32u);
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, fn, fn)); /* feq fn, fn */
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, fm, fm)); /* feq fm, fm */
		rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F0, fn, fm));
		if (!rv_has(e, C64_FAST_FP))
			e->scalar_fp_pending = true;
		store_scalar_fp(e, h->rd, h->size, F0);
		return;
	}

	if ((h->id >= C64_H_FCVTNS && h->id <= C64_H_FCVTAU) ||
		(h->id >= C64_H_LANE_FCVTNS && h->id <= C64_H_LANE_FCVTAU) ||
		h->id == C64_H_FIX_FCVTZS || h->id == C64_H_FIX_FCVTZU) {
		static const unsigned rmodes[5] = {0u, 3u, 2u, 1u, 4u}; /* N=RNE, P=RUP, M=RDN, Z=RTZ, A=RMM */
		unsigned fmt = h->size == 8 ? 1u : 0u;
		bool vec_dst = h->id >= C64_H_LANE_FCVTNS && h->id <= C64_H_LANE_FCVTAU;
		bool fixed = h->id == C64_H_FIX_FCVTZS || h->id == C64_H_FIX_FCVTZU;
		unsigned idx = vec_dst ? (unsigned)(h->id - C64_H_LANE_FCVTNS)
						: fixed ? 0u
								: (unsigned)(h->id - C64_H_FCVTNS);
		bool is64 = vec_dst ? (h->size == 8) : ((h->word >> 31) != 0);
		bool uns = fixed ? (h->id == C64_H_FIX_FCVTZU) : ((idx & 1u) != 0);
		unsigned rm = fixed ? 1u : rmodes[idx / 2u];
		unsigned kind = (is64 ? 2u : 0u) | (uns ? 1u : 0u);
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		bool fast_fp = rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ);
		struct rv_vec_cold *vc = nullptr;
		if (!fast_fp || !e->fpcr_checked) {
			if (!fast_fp)
				rv_v_save_batch_nx(e, i);
			if (!(vc = rv_v_alloc_vec_cold(e, i)))
				return;
			vc->saved_nx = vc->flush_fflags;
			if (!e->fpcr_checked && (e->fpcr_checked = true))
				vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, 32u, 32u);
		if (fixed && h->shift) {
			uint64_t scale = fmt ? ((uint64_t)(1023u + h->shift) << 52)
								: ((uint64_t)(127u + h->shift) << 23);
			rv_li(e, R_T0, scale);
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, F1, R_T0, 0));
			rv_put(e, rv_float(RV_FMUL, fmt, 0, F1, fn, F1));
			fn = F1;
		}
		if (fast_fp) {
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, fn, fn));
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
			if (rv_has(e, C64_ZICOND))
				rv_put(e, rv_scalar(RV_CZERO_EQZ, R_T2, R_T2, R_T0));
			else {
				rv_alu(e, R_T0, 0, 0, R_T0, 32);
				rv_alu(e, R_T2, 7, R_T2, R_T0, 0);
			}
		} else if (!fixed && !fmt && !is64 && !uns) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, 0, 0, R_T0, fn, 0));
			rv_put(e, rv_i(RV_IMMW, R_T0, 1, R_T0, 1));
			rv_put(e, rv_u(RV_LUI, R_T1, 0x9e000));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(7, R_T0, R_T1, 0));
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
			e->scalar_fp_pending = true;
		} else {
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
			rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
			e->loop_reads_fflags = true;
			e->scalar_fp_pending = e->rvv_fp_pending = false;
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if (!fast_fp)
			e->fflags_pending = true;
		if (vec_dst) {
			uint32_t db = rv_v_bit(h->rd);
			e->q_loaded &= ~db;
			e->q_dirty &= ~db;
			unsigned fd = e->f_reg[h->rd];
			if (fd) {
				rv_put(e, rv_float(RV_FMOVE_FROM_INT, is64 ? 1u : 0u, 0, fd, R_T2, 0));
				e->f_loaded |= db;
				e->f_dirty |= db;
				e->f_double = is64 ? (e->f_double | db) : (e->f_double & ~db);
				rv_f_mark_used(e, fd);
			} else {
				if (!is64)
					rv_extend(e, R_T2, R_T2, 32, false);
				int off = rv_v_vec_offset(h->rd);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T2, off));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
			}
			return;
		}
		if (!is64)
			rv_extend(e, R_T2, R_T2, 32, false);
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_T2);
		return;
	}

	if (h->id == C64_H_FCVT_S_H || h->id == C64_H_FCVT_D_H) {
		unsigned out_size = h->id == C64_H_FCVT_D_H ? 8u : 4u;
		unsigned out_fmt = out_size == 8u ? 1u : 0u;
		rv_v_flush_scalar_one(e, h->rn);
		rv_v_flush_one(e, h->rn);
		rv_put(e, rv_i(RV_FLOAD, F0, 1u, rv_ctx(e), rv_v_vec_offset(h->rn)));
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return;
			unsigned fd = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
			rv_put(e, rv_float(RV_FCVT_FLOAT, out_fmt, 0, fd, F0, 2u));
			store_scalar_fp(e, h->rd, out_size, fd);
			return;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_save_batch_nx(e, i);
		struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
		if (!vc)
			return;
		vc->fp_probe.size = out_size;
		if (rv_has(e, C64_FP_FZ)) {
			vc->saved_nx = vc->flush_fflags;
			rv_v_scalar_fz_guard(e, vc, 2u, F0, 32u, 32u);
		}
		unsigned fd = e->f_reg[h->rd];
		uint32_t bit = rv_v_bit(h->rd);
		if (!fd || (vc->f_dirty & bit) ||
			((e->f_loaded & bit) && (bool)(e->f_double & bit) != (out_size == 8u)))
			fd = F0;
		rv_put(e, rv_float(RV_FCVT_FLOAT, out_fmt, 0, fd, F0, 2u));
		rv_put(e, rv_float(RV_FCOMPARE, out_fmt, 1, 0, fd, fd));
		rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_SCALAR, .size = out_size,
												.tiny_dsts = 0, .sets_nx = false});
		store_scalar_fp(e, h->rd, out_size, fd);
		return;
	}

	if (h->id == C64_H_FCVT_H_S || h->id == C64_H_FCVT_H_D) {
		unsigned in_size = h->id == C64_H_FCVT_H_D ? 8u : 4u;
		unsigned in_fmt = in_size == 8u ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, in_size, F0);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return;
			rv_put(e, rv_float(RV_FCVT_FLOAT, 2u, 0, F1, fn, in_fmt));
			int off = rv_v_vec_offset(h->rd);
			rv_put(e, rv_s(RV_FSTORE, 1u, rv_ctx(e), F1, off));
			rv_put(e, rv_s(RV_STORE, 1, rv_ctx(e), 0, off + 2));
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded &= ~rv_v_bit(h->rd);
			e->f_dirty &= ~rv_v_bit(h->rd);
			return;
		}
		rv_v_save_batch_nx(e, i);
		struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
		if (!vc)
			return;
		vc->fp_probe.size = 2u;
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, in_fmt, fn, 32u, 32u);
		rv_put(e, rv_float(RV_FCVT_FLOAT, 2u, 0, F1, fn, in_fmt));
		rv_put(e, rv_float(RV_FCOMPARE, 2u, 1, 0, F1, F1));
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, 2u, F1, 32u, 32u);
		rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_SCALAR, .size = 2u,
												.tiny_dsts = rv_v_bit(F1), .sets_nx = true});
		int off = rv_v_vec_offset(h->rd);
		rv_put(e, rv_s(RV_FSTORE, 1u, rv_ctx(e), F1, off));
		rv_put(e, rv_s(RV_STORE, 1, rv_ctx(e), 0, off + 2));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->q_loaded &= ~rv_v_bit(h->rd);
		e->q_dirty &= ~rv_v_bit(h->rd);
		e->f_loaded &= ~rv_v_bit(h->rd);
		e->f_dirty &= ~rv_v_bit(h->rd);
		return;
	}

	unsigned in_size = h->size;
	unsigned out_size = h->id == C64_H_FCVT_TO_S ? 4u : h->id == C64_H_FCVT_TO_D ? 8u : h->size;
	unsigned out_fmt = out_size == 8 ? 1u : 0u;
	bool is_fcvt = h->id == C64_H_FCVT_TO_S || h->id == C64_H_FCVT_TO_D;
	bool is_elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool fused = scalar_fused(h->id);
	bool binary = !is_fcvt && h->id != C64_H_FSQRT;
	unsigned fn = get_scalar_fp(e, h->rn, in_size, F0);
	unsigned fm = 0;
	if (is_elem && h->lane_index) {
		rv_v_flush_scalar_one(e, h->rm);
		rv_v_flush_one(e, h->rm);
		rv_put(e, rv_i(RV_FLOAD, F1, in_size == 8 ? 3u : 2u, rv_ctx(e),
						rv_v_vec_offset(h->rm) + (int)(h->lane_index * in_size)));
		fm = F1;
	} else if (binary) {
		fm = get_scalar_fp(e, h->rm, in_size, F1);
	}
	unsigned fa = fused ? get_scalar_fp(e, is_elem ? h->rd : h->ra, in_size, F2) : 0;
	if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return;
		unsigned fd = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
		switch (h->id) {
		case C64_H_FADD: rv_put(e, rv_float(RV_FADD, out_fmt, 0, fd, fn, fm)); break;
		case C64_H_FABD:
		case C64_H_FSUB: rv_put(e, rv_float(RV_FSUB, out_fmt, 0, fd, fn, fm)); break;
		case C64_H_FNMUL:
		case C64_H_FMUL:
		case C64_H_VFMUL_ELEM: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, fd, fn, fm)); break;
		case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, fd, fn, fm)); break;
		case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, fd, fn, 0)); break;
		case C64_H_FMADD:
		case C64_H_VFMLA_ELEM: rv_put(e, rv_r4(RV_MADD, fd, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FMSUB:
		case C64_H_VFMLS_ELEM: rv_put(e, rv_r4(RV_NMSUB, fd, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FNMADD: rv_put(e, rv_r4(RV_NMADD, fd, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FNMSUB: rv_put(e, rv_r4(RV_MSUB, fd, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FCVT_TO_S: rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, fd, fn, 1)); break;
		case C64_H_FCVT_TO_D: rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, fd, fn, 0)); break;
		default: e->status = C64_ERR_FORMAT; return;
		}
		if (h->id == C64_H_FNMUL || h->id == C64_H_FABD)
			rv_put(e, rv_float(RV_FSGNJ, out_fmt, h->id == C64_H_FNMUL ? 1u : 2u, fd, fd, fd));
		store_scalar_fp(e, h->rd, out_size, fd);
		return;
	}
	if (i >= e->sfp_batch_end) {
		unsigned end = scalar_batch_end(e, h, i);
		if (end > i + 1 || rv_has(e, C64_FP_FZ))
			rv_v_save_batch_nx(e, i);
		e->sfp_batch_cold = e->vec_cold_count;
		struct rv_vec_cold *origin = rv_v_fp_cold(e, i);
		if (!origin)
			return;
		origin->fp_probe.size = out_size;
		if (rv_has(e, C64_FP_FZ))
			origin->saved_nx = origin->flush_fflags;
		e->sfp_batch_end = end;
		e->sfp_batch_tiny = 0;
	}
	struct rv_vec_cold *vc = &e->vec_cold[e->sfp_batch_cold];
	if (rv_has(e, C64_FP_FZ))
		rv_v_scalar_fz_guard(e, vc, in_size == 8 ? 1u : 0u, fn, binary ? fm : 32u,
							fused ? fa : 32u);
	/* RV64 reads all operands before writing fd, even for a fused addend
		alias. Protect registers needed by replay or an earlier tiny check. */
	unsigned fd = e->f_reg[h->rd];
	uint32_t bit = rv_v_bit(h->rd);
	if (!fd || (vc->f_dirty & bit) || (e->sfp_batch_tiny & rv_v_bit(fd)) ||
		(is_fcvt && (e->f_loaded & bit) && (bool)(e->f_double & bit) != (out_size == 8)))
		fd = F0;
	switch (h->id) {
	case C64_H_FADD: rv_put(e, rv_float(RV_FADD, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FABD:
	case C64_H_FSUB: rv_put(e, rv_float(RV_FSUB, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FNMUL:
	case C64_H_FMUL:
	case C64_H_VFMUL_ELEM: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, fd, fn, 0)); break;
	case C64_H_FMADD:
	case C64_H_VFMLA_ELEM: rv_put(e, rv_r4(RV_MADD, fd, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FMSUB:
	case C64_H_VFMLS_ELEM: rv_put(e, rv_r4(RV_NMSUB, fd, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FNMADD: rv_put(e, rv_r4(RV_NMADD, fd, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FNMSUB: rv_put(e, rv_r4(RV_MSUB, fd, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FCVT_TO_S: rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, fd, fn, 1)); break;
	case C64_H_FCVT_TO_D: rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, fd, fn, 0)); break;
	default: e->status = C64_ERR_FORMAT; return;
	}
	/* Apply the sign operation to the rounded result, including signed zero.
		A signaling self-compare sends even quiet NaNs to payload-preserving replay. */
	if (h->id == C64_H_FNMUL || h->id == C64_H_FABD)
		rv_put(e, rv_float(RV_FSGNJ, out_fmt, h->id == C64_H_FNMUL ? 1u : 2u, fd, fd, fd));
	rv_put(e, rv_float(RV_FCOMPARE, out_fmt, 1, 0, fd, fd));
	if (rv_has(e, C64_FP_FZ) && h->id != C64_H_FCVT_TO_D)
		rv_v_scalar_fz_guard(e, vc, out_fmt, fd, 32u, 32u);
	if (scalar_needs_tiny(h->id))
		e->sfp_batch_tiny |= rv_v_bit(fd);
	if (i + 1 == e->sfp_batch_end)
		rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_SCALAR, .size = out_size,
												.tiny_dsts = e->sfp_batch_tiny, .sets_nx = true});
	store_scalar_fp(e, h->rd, out_size, fd);
}

void rv_v_scalar_fp_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (scalar_fp_emit_move_sel(e, h, i))
		return;
	e->loop_has_scalar_fp = true;
	if (e->rvv_fp_pending && !rv_has(e, C64_FAST_FP)) {
		/* On X100 a vector FP op followed by a scalar FP op can drop RVV fflags. */
		rv_put(e, rv_csr(0, 2, 0, 1));
		e->rvv_fp_pending = false;
	}
	if (scalar_fp_emit_cmp_cvt(e, h, i))
		return;
	scalar_fp_emit_arith(e, h, i);
}
