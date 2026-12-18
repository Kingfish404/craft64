#include "compile/backend/rv64/rvv/internal.h"

void rv_plan_scalar_fp(rv_emitter *e, const c64_ir *u) {
	memset(e->f_reg, 0, sizeof(e->f_reg));
	if (!u->vector_prefix)
		return;
	uint16_t score[32] = {0};
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!c64_helper_classify(u->origins[i].word, &h))
			continue;
		if (h.count) {
			bool is_ldst = h.id == C64_H_LDST2 || h.id == C64_H_LDST3 || h.id == C64_H_LDST4;
			if ((h.count == 1 || h.count == 2) && (h.size == 4 || h.size == 8) && !h.lane &&
				!is_ldst && h.id != C64_H_LD1R) {
				for (unsigned k = 0; k < h.count; ++k) {
					unsigned q = c64_transfer_register(&h, k);
					if (q < 32 && score[q] < 60000u)
						score[q] += 2u;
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
			continue;
		}
		if (!rv_v_scalar_fp_form(&h)) {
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
		while (m) {
			unsigned q = (unsigned)__builtin_ctzll(m);
			m &= m - 1u;
			if (score[q] < 60000u)
				score[q] += 3u;
		}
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
		if (e->incoming_compare)
			rv_vector_flush(e);
		rv_predicate(e, (c64_condition)((h->word >> 12) & 15));
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, h->size, FS0);
		unsigned fm = get_scalar_fp(e, h->rm, h->size, FS1);
		unsigned dst = e->f_reg[h->rd] ? e->f_reg[h->rd] : FS2;
		uint32_t take_m = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
		if (dst != fn)
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fn, fn));
		uint32_t done = rv_edge(e, rv_j(0, 0));
		rv_bind(e, take_m, rv_offset(e));
		if (dst != fm)
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fm, fm));
		rv_bind(e, done, rv_offset(e));
		store_scalar_fp(e, h->rd, h->size, dst);
		return true;
	}
	default:
		return false;
	}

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
			fn = F0;
			fm = F1;
		}
		rv_put(e, rv_float(RV_FCOMPARE, fmt, cmp.predicate, R_A0,
							cmp.reverse ? fm : fn, cmp.reverse ? fn : fm));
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
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return true;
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
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_A0, 0, 0));
		e->scalar_fp_pending = true;
		rv_shift_i(e, R_A0, R_T0, 31, C64_SHIFT_LSL);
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
		e->scalar_fp_pending = true;
		e->fflags_pending = true;
		store_scalar_fp(e, h->rd, h->size, dst);
		return true;
	}

	return false;
}

static bool scalar_fused(c64_helper_id id) {
	return id == C64_H_FMADD || id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB;
}

static bool scalar_needs_tiny(c64_helper_id id) {
	return scalar_fused(id) || id == C64_H_FMUL || id == C64_H_FNMUL || id == C64_H_FDIV ||
			id == C64_H_FCVT_TO_S;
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
			!c64_helper_classify(e->unit->origins[k].word, &next))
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
	if (h->id >= C64_H_FRINTN && h->id <= C64_H_FRINTA) {
		static const unsigned rmode[5] = {0u, 3u, 2u, 1u, 4u}; /* N, P, M, Z, A */
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned rm = rmode[h->id - C64_H_FRINTN];
		unsigned kind = fmt ? 2u : 0u;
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
		rv_put(e, rv_csr(0, 5, 0, 1)); /* FRINT[NPMZA] never sets FPSR.IXC. */
		e->scalar_fp_pending = false;
		e->rvv_fp_pending = false;
		store_scalar_fp(e, h->rd, h->size, F0);
		return;
	}

	if (h->id == C64_H_FMAX || h->id == C64_H_FMIN || h->id == C64_H_FMAXNM || h->id == C64_H_FMINNM) {
		unsigned fmt = h->size == 8 ? 1u : 0u;
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		unsigned fm = get_scalar_fp(e, h->rm, h->size, F1);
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
		unsigned f3 = (h->id == C64_H_FMAX || h->id == C64_H_FMAXNM) ? 1u : 0u;
		rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F0, fn, fm));
		e->scalar_fp_pending = true;
		store_scalar_fp(e, h->rd, h->size, F0);
		return;
	}

	if ((h->id >= C64_H_FCVTNS && h->id <= C64_H_FCVTAU) ||
		(h->id >= C64_H_LANE_FCVTNS && h->id <= C64_H_LANE_FCVTAU)) {
		static const unsigned rmodes[5] = {0u, 3u, 2u, 1u, 4u}; /* N=RNE, P=RUP, M=RDN, Z=RTZ, A=RMM */
		unsigned fmt = h->size == 8 ? 1u : 0u;
		bool vec_dst = h->id >= C64_H_LANE_FCVTNS && h->id <= C64_H_LANE_FCVTAU;
		unsigned idx = vec_dst ? (unsigned)(h->id - C64_H_LANE_FCVTNS) : (unsigned)(h->id - C64_H_FCVTNS);
		bool is64 = vec_dst ? (h->size == 8) : ((h->word >> 31) != 0);
		bool uns = (idx & 1u) != 0;
		unsigned rm = rmodes[idx / 2u];
		unsigned kind = (is64 ? 2u : 0u) | (uns ? 1u : 0u);
		unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
			e->fpcr_checked = true;
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_scalar_fz_guard(e, vc, fmt, fn, 32u, 32u);
		if (!fmt && !is64 && !uns) {
			/* Below 2^31 all binary32 values round into int32 for every
				mode. Shift off the sign and compare sign-extended words
				unsigned. This also rejects infinities and NaNs before FCVT. */
			rv_put(e, rv_float(RV_FMOVE_TO_INT, 0, 0, R_T0, fn, 0));
			rv_put(e, rv_i(RV_IMMW, R_T0, 1, R_T0, 1));
			rv_put(e, rv_u(RV_LUI, R_T1, 0x9e000));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(7, R_T0, R_T1, 0));
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
			e->scalar_fp_pending = true;
		} else {
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
			rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		e->fflags_pending = true;
		if (vec_dst) {
			unsigned fd = e->f_reg[h->rd];
			if (fd) {
				rv_put(e, rv_float(RV_FMOVE_FROM_INT, is64 ? 1u : 0u, 0, fd, R_T2, 0));
				e->q_loaded &= ~rv_v_bit(h->rd);
				e->q_dirty &= ~rv_v_bit(h->rd);
				e->f_loaded |= rv_v_bit(h->rd);
				e->f_dirty |= rv_v_bit(h->rd);
				if (is64)
					e->f_double |= rv_v_bit(h->rd);
				else
					e->f_double &= ~rv_v_bit(h->rd);
				rv_f_mark_used(e, fd);
			} else {
				if (!is64)
					rv_extend(e, R_T2, R_T2, 32, false);
				int off = rv_v_vec_offset(h->rd);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T2, off));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
				e->q_loaded &= ~rv_v_bit(h->rd);
				e->q_dirty &= ~rv_v_bit(h->rd);
			}
			return;
		}
		if (!is64)
			rv_extend(e, R_T2, R_T2, 32, false);
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_T2);
		return;
	}

	unsigned in_size = h->size;
	unsigned out_size = h->id == C64_H_FCVT_TO_S ? 4u : h->id == C64_H_FCVT_TO_D ? 8u : h->size;
	unsigned out_fmt = out_size == 8 ? 1u : 0u;
	bool is_fcvt = h->id == C64_H_FCVT_TO_S || h->id == C64_H_FCVT_TO_D;
	bool fused = scalar_fused(h->id);
	bool binary = !is_fcvt && h->id != C64_H_FSQRT;
	unsigned fn = get_scalar_fp(e, h->rn, in_size, F0);
	unsigned fm = binary ? get_scalar_fp(e, h->rm, in_size, F1) : 0;
	unsigned fa = fused ? get_scalar_fp(e, h->ra, in_size, F2) : 0;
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
	case C64_H_FMUL: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, fd, fn, fm)); break;
	case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, fd, fn, 0)); break;
	case C64_H_FMADD: rv_put(e, rv_r4(RV_MADD, fd, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FMSUB: rv_put(e, rv_r4(RV_NMSUB, fd, 0, fn, fm, fa, out_fmt)); break;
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
	if (e->rvv_fp_pending) {
		/* On X100 a vector FP op followed by a scalar FP op can drop RVV fflags. */
		rv_put(e, rv_csr(0, 2, 0, 1));
		e->rvv_fp_pending = false;
	}
	if (scalar_fp_emit_cmp_cvt(e, h, i))
		return;
	scalar_fp_emit_arith(e, h, i);
}
