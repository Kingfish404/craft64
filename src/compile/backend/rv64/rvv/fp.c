#include "compile/backend/rv64/rvv/internal.h"

void rv_v_vfrint_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, size = h->size;
	unsigned rm;
	if (h->word & rv_v_bit(29)) {
		rm = 4u; /* FRINTA -> RMM */
	} else {
		static const unsigned rmap[4] = {0u, 2u, 3u, 1u}; /* N=RNE, M=RDN, P=RUP, Z=RTZ */
		unsigned mode = ((h->word >> 22) & 2u) | ((h->word >> 12) & 1u);
		rm = rmap[mode];
	}
	struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
	if (!vc)
		return;
	if (!e->fpcr_checked) {
		rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
		e->fpcr_checked = true;
	}
	if (e->fflags_pending)
		rv_v_flush_fflags_nx(e);
	unsigned tmp = rv_v_scratch(e, &reserved), mask = rv_v_scratch(e, &reserved);
	unsigned lanes = h->length / size;
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	/* Guard: all lanes must be finite with |x| < 2^frac (integer conversion never overflows). */
	uint64_t abs_mask = size == 8 ? (UINT64_C(1) << 63) - 1u : (UINT64_C(1) << 31) - 1u;
	uint64_t limit = size == 8 ? UINT64_C(0x4330000000000000) : UINT64_C(0x4b000000);
	rv_li(e, R_A0, abs_mask);
	rv_v_op(e, 9, VX, tmp, n, R_A0); /* vand.vx tmp, n, ~sign */
	rv_li(e, R_A0, limit);
	rv_v_op(e, 26, VX, mask, tmp, R_A0); /* vmsltu.vx mask, |x|, 2^frac */
	rv_v_op(e, 16, MVV, R_T0, mask, 16); /* vcpop.m t0, mask */
	rv_li(e, R_T1, lanes);
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
	if (rm)
		rv_put(e, rv_csr(0, 5, rm, 2)); /* fsrmi rm */
	rv_v_op(e, 18, FVV, tmp, n, 1); /* vfcvt.x.f.v */
	rv_v_op(e, 18, FVV, tmp, tmp, 3); /* vfcvt.f.x.v */
	if (rm)
		rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi 0 */
	rv_v_op(e, 8, FVV, d, tmp, n); /* vfsgnj.vv preserves -0.0 */
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0: FRINT[NPMZA] never sets IXC */
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}

bool rv_v_is_vec_fp_op(const c64_helper *h) {
	return !h->count && h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS && rv_vector_form(h);
}

void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	bool batchable = rv_v_is_vec_fp_op(h);
	bool elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool is_sqrt = h->id == C64_H_VUCVTF;
	bool is_acc = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
					h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool needs_tiny = h->id == C64_H_VFMUL || h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
						h->id == C64_H_VFDIV || elem;
	unsigned op_fn;
	switch (h->id) {
	case C64_H_VFADD: op_fn = 0; break;
	case C64_H_VFSUB: op_fn = 2; break;
	case C64_H_VFMUL:
	case C64_H_VFMUL_ELEM: op_fn = 36; break;
	case C64_H_VFMLA:
	case C64_H_VFMLA_ELEM: op_fn = 44; break;
	case C64_H_VFMLS:
	case C64_H_VFMLS_ELEM: op_fn = 47; break;
	case C64_H_VFDIV: op_fn = 32; break;
	case C64_H_VFP_MINMAX:
	case C64_H_VFP_MINMAXNM: op_fn = (h->word & rv_v_bit(23)) ? 4u : 6u; break;
	case C64_H_VUCVTF: op_fn = 19; break;
	default: e->status = C64_ERR_FORMAT; return;
	}
	bool next_is_fp = false;
	c64_helper nh = {0};
	if (batchable && h->length == 16 && i + 1 < e->unit->instructions &&
		e->unit->origins[i + 1].opcode == C64_OP_SIMD) {
		if (c64_helper_classify(e->unit->origins[i + 1].word, &nh) && rv_v_is_vec_fp_op(&nh) &&
			nh.size == h->size && nh.length == h->length)
			next_is_fp = true;
	}
	bool overwrites_mul =
		e->fp_batch_active && (e->fp_batch_mul_dsts & rv_v_bit(h->rd)) != 0;
	bool safe_defer_dst =
		batchable && !is_acc && !overwrites_mul &&
		!(h->id == C64_H_VFMUL && next_is_fp && nh.rd == h->rd) &&
		(e->fp_batch_active ? ((e->fp_batch_written & rv_v_bit(h->rd)) != 0)
							: (!(e->q_dirty & rv_v_bit(h->rd)) && h->rd != h->rn && h->rd != h->rm));
	bool defer_check = batchable && next_is_fp && safe_defer_dst;
	if (defer_check && !e->fp_batch_active) {
		if (!e->fpcr_checked) {
			struct rv_vec_cold *fvc = rv_v_alloc_vec_cold(e, i);
			if (!fvc)
				return;
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			fvc->fail[fvc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			e->fpcr_checked = true;
		}
		e->fp_batch_active = true;
		e->fp_batch_origin = i;
		e->fp_batch_q_dirty = e->q_dirty;
		e->fp_batch_f_dirty = e->f_dirty;
		e->fp_batch_f_double = e->f_double;
		e->fp_batch_defer_flag = rv_v_needs_defer_flag(e, i);
		e->fp_batch_written = 0;
		e->fp_batch_has_mul = false;
		e->fp_batch_mul_dsts = 0;
	}
	bool direct_dst = defer_check ||
						(!e->fp_batch_active && !(e->q_dirty & rv_v_bit(h->rd)) && h->rd != h->rn &&
						(is_sqrt || h->rd != h->rm) && !is_acc);
	unsigned rhs = elem ? rv_v_scratch(e, &reserved) : (is_sqrt ? 0u : h->rm);
	unsigned result = direct_dst ? h->rd : rv_v_scratch(e, &reserved);
	unsigned mask = rv_v_scratch(e, &reserved);
	if (defer_check) {
		rv_v_op(e, op_fn, FVV, result, h->rn, rhs);
		/* Signaling self-compare folds even quiet NaNs into sticky NV.
			The batch guard replays all non-NX exceptions in software. */
		rv_v_op(e, 27, FVV, mask, result, result);
		e->fp_batch_written |= rv_v_bit(h->rd);
		if (needs_tiny) {
			e->fp_batch_has_mul = true;
			e->fp_batch_mul_dsts |= rv_v_bit(result);
		}
		return;
	}
	struct rv_vec_cold *vc;
	bool was_batch = e->fp_batch_active;
	if (was_batch) {
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = e->fp_batch_origin,
									.q_dirty = e->fp_batch_q_dirty,
									.f_dirty = e->fp_batch_f_dirty,
									.f_double = e->fp_batch_f_double,
									.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
									.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
									.defer_flag = e->fp_batch_defer_flag};
	} else {
		vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			e->fpcr_checked = true;
		}
	}
	bool has_mul = needs_tiny || (was_batch && e->fp_batch_has_mul);
	uint32_t mul_dsts = (was_batch ? e->fp_batch_mul_dsts : 0u) |
						(needs_tiny ? rv_v_bit(result) : 0u);
	unsigned tmp = 0;
	if (has_mul) {
		uint32_t tmp_res = reserved | mul_dsts | rv_v_bit(result) | rv_v_bit(mask);
		tmp = rv_v_scratch(e, &tmp_res);
	}
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (elem)
		rv_v_op(e, 12, VI, rhs, h->rm, h->lane_index); /* vrgather.vi rhs, m, lane */
	if (is_acc)
		rv_v_op(e, 23, VV, result, 0, h->rd);
	rv_v_op(e, op_fn, FVV, result, h->rn, rhs);
	if (h->id == C64_H_VFP_MINMAX) {
		/* FMIN/FMAX can return the numeric operand for a quiet NaN. */
		rv_v_op(e, 27, FVV, mask, h->rn, h->rn);
		rv_v_op(e, 27, FVV, mask, h->rm, h->rm);
	} else {
		rv_v_op(e, 27, FVV, mask, result, result);
		e->fp_batch_active = false;
	}
	rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	bool sets_nx = h->id != C64_H_VFP_MINMAXNM && h->id != C64_H_VFP_MINMAX;
	bool flush_nx_now = !e->loop_defers_fflags && i + 1 >= e->last_simd &&
						(sets_nx || e->fflags_pending);
	if (has_mul || flush_nx_now) {
		/* Guard before-rounding tininess (|result| == min_normal) only when NX == 1,
			and fuse the final-SIMD-op IXC flush into the same a0 == 0 check. */
		uint32_t exact = rv_edge(e, rv_b(0, R_A0, 0, 0));
		if (has_mul) {
			uint64_t min_norm2 = h->size == 8 ? (UINT64_C(1) << 53) : (UINT64_C(1) << 24);
			rv_li(e, R_T1, min_norm2);
			while (mul_dsts) {
				unsigned q = (unsigned)__builtin_ctz(mul_dsts);
				mul_dsts &= mul_dsts - 1;
				rv_v_op(e, 37, VI, tmp, q, 1);       /* vsll.vi tmp, q, 1 */
				rv_v_op(e, 24, VX, mask, tmp, R_T1); /* vmseq.vx mask, tmp, min_norm << 1 */
				rv_v_op(e, 16, MVV, R_T0, mask, 16); /* vcpop.m t0, mask */
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			}
		}
		if (flush_nx_now) {
			rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
			rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		}
		rv_bind(e, exact, rv_offset(e));
	}
	if (flush_nx_now)
		e->fflags_pending = false;
	else if (sets_nx)
		e->fflags_pending = true;
	if (!direct_dst)
		rv_v_op(e, 23, VV, h->rd, 0, result);
}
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
								h.id == C64_H_VBIC)) {
				uint32_t m = h.effects.read_vec | h.effects.write_vec;
				while (m) {
					unsigned q = (unsigned)__builtin_ctz(m);
					m &= m - 1u;
					if (score[q] < 60000u)
						score[q] += 1u;
				}
			}
			continue;
		}
		uint32_t m = h.effects.read_vec | h.effects.write_vec;
		while (m) {
			unsigned q = (unsigned)__builtin_ctz(m);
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
	(void)i;
	switch (h->id) {
	case C64_H_FMOV:
	case C64_H_FABS:
	case C64_H_FNEG: {
		unsigned fd = e->f_reg[h->rd], fn = e->f_reg[h->rn];
		if (fd && fn && (e->f_loaded & rv_v_bit(h->rn)) &&
			((bool)(e->f_double & rv_v_bit(h->rn)) == (h->size == 8))) {
			unsigned fmt = h->size == 8 ? 1u : 0u;
			unsigned f3 = h->id == C64_H_FMOV ? 0u : h->id == C64_H_FNEG ? 1u : 2u;
			rv_put(e, rv_float(RV_FSGNJ, fmt, f3, fd, fn, fn));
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
	(void)F2;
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
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			if (h->id != C64_H_FCCMP)
				e->fpcr_checked = true;
		}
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
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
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
		h->id == C64_H_LANE_UCVTF) {
		unsigned fmt = h->size == 8 ? 1u : 0u;
		bool lane_src = h->id == C64_H_LANE_SCVTF || h->id == C64_H_LANE_UCVTF;
		bool is64 = lane_src ? (h->size == 8) : ((h->word >> 31) != 0);
		bool uns = h->id == C64_H_UCVTF || h->id == C64_H_LANE_UCVTF;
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
			rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
			e->fpcr_checked = true;
		}
		unsigned dst = e->f_reg[h->rd] ? e->f_reg[h->rd] : F0;
		rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, dst, src, kind));
		/* Even exact W -> D conversions need a drain before RVV FP. The
			normal block-exit NX check also covers chained successors. */
		e->scalar_fp_pending = true;
		e->fflags_pending = true;
		store_scalar_fp(e, h->rd, h->size, dst);
		return true;
	}

	return false;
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
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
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
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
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
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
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
	bool fused = h->id == C64_H_FMADD || h->id == C64_H_FMSUB || h->id == C64_H_FNMADD ||
				h->id == C64_H_FNMSUB;
	bool binary = fused || h->id == C64_H_FADD || h->id == C64_H_FSUB || h->id == C64_H_FMUL ||
					h->id == C64_H_FDIV;
	bool needs_tiny = fused || h->id == C64_H_FMUL || h->id == C64_H_FDIV || h->id == C64_H_FCVT_TO_S;
	bool next_is_sfp = false;
	c64_helper nh = {0};
	if (!is_fcvt && !e->q_dirty && i + 1 < e->unit->instructions && !e->diamond_join[i + 1] &&
		e->unit->origins[i + 1].opcode == C64_OP_SIMD &&
		c64_helper_classify(e->unit->origins[i + 1].word, &nh) && rv_v_scalar_fp_form(&nh) &&
		(nh.id == C64_H_FADD || nh.id == C64_H_FSUB || nh.id == C64_H_FMUL ||
		nh.id == C64_H_FDIV || nh.id == C64_H_FSQRT || nh.id == C64_H_FMADD ||
		nh.id == C64_H_FMSUB || nh.id == C64_H_FNMADD || nh.id == C64_H_FNMSUB) &&
		nh.size == out_size)
		next_is_sfp = true;
	bool same_width_f =
		out_size == 8 ? ((e->f_double & e->f_loaded) == e->f_loaded) : ((e->f_double & e->f_loaded) == 0);
	uint32_t pre_dirty = e->sfp_batch_active ? e->sfp_batch_f_dirty : e->f_dirty;
	uint32_t next_tiny = (e->sfp_batch_active ? e->sfp_batch_tiny : 0u) |
						(needs_tiny && e->f_reg[h->rd] ? rv_v_bit(h->rd) : 0u);
	bool overwrites_tiny =
		e->sfp_batch_active && e->f_reg[h->rd] && ((e->sfp_batch_tiny & rv_v_bit(h->rd)) != 0);
	bool defer_check =
		next_is_sfp && same_width_f && !e->q_dirty && e->f_reg[h->rd] &&
		!(pre_dirty & rv_v_bit(h->rd)) && !overwrites_tiny &&
		!(needs_tiny && nh.rd == h->rd) && __builtin_popcount(next_tiny) <= 4;
	if (defer_check && !e->sfp_batch_active) {
		if (!e->fpcr_checked) {
			struct rv_vec_cold *fvc = rv_v_alloc_vec_cold(e, i);
			if (!fvc)
				return;
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			fvc->fail[fvc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
		e->sfp_batch_active = true;
		e->sfp_batch_origin = i;
		e->sfp_batch_f_dirty = e->f_dirty;
		e->sfp_batch_f_double = e->f_double;
		e->sfp_batch_defer_flag = rv_v_needs_defer_flag(e, i);
		e->sfp_batch_written = 0;
		e->sfp_batch_tiny = 0;
		e->sfp_batch_tiny_dbl = 0;
	}
	unsigned fn = get_scalar_fp(e, h->rn, in_size, F0);
	unsigned fm = binary ? get_scalar_fp(e, h->rm, in_size, F1) : 0;
	unsigned fa = fused ? get_scalar_fp(e, h->ra, in_size, F2) : 0;
	if (defer_check) {
		switch (h->id) {
		case C64_H_FADD: rv_put(e, rv_float(RV_FADD, out_fmt, 0, F0, fn, fm)); break;
		case C64_H_FSUB: rv_put(e, rv_float(RV_FSUB, out_fmt, 0, F0, fn, fm)); break;
		case C64_H_FMUL: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, F0, fn, fm)); break;
		case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, F0, fn, fm)); break;
		case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, F0, fn, 0)); break;
		case C64_H_FMADD: rv_put(e, rv_r4(RV_MADD, F0, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FMSUB: rv_put(e, rv_r4(RV_NMSUB, F0, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FNMADD: rv_put(e, rv_r4(RV_NMADD, F0, 0, fn, fm, fa, out_fmt)); break;
		case C64_H_FNMSUB: rv_put(e, rv_r4(RV_MSUB, F0, 0, fn, fm, fa, out_fmt)); break;
		default: e->status = C64_ERR_FORMAT; return;
		}
		/* Signaling self-compare folds quiet NaNs into sticky NV. */
		rv_put(e, rv_float(RV_FCOMPARE, out_fmt, 1, 0, F0, F0));
		store_scalar_fp(e, h->rd, out_size, F0);
		e->sfp_batch_written |= rv_v_bit(h->rd);
		if (needs_tiny) {
			e->sfp_batch_tiny |= rv_v_bit(h->rd);
			if (out_fmt)
				e->sfp_batch_tiny_dbl |= rv_v_bit(h->rd);
			else
				e->sfp_batch_tiny_dbl &= ~rv_v_bit(h->rd);
		}
		return;
	}
	struct rv_vec_cold *vc;
	bool was_batch = e->sfp_batch_active;
	if (was_batch) {
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = e->sfp_batch_origin,
									.q_dirty = 0,
									.f_dirty = e->sfp_batch_f_dirty,
									.f_double = e->sfp_batch_f_double,
									.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
									.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
									.defer_flag = e->sfp_batch_defer_flag};
		e->sfp_batch_active = false;
	} else {
		vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->fpcr_checked = true;
		}
	}
	switch (h->id) {
	case C64_H_FADD: rv_put(e, rv_float(RV_FADD, out_fmt, 0, F0, fn, fm)); break;
	case C64_H_FSUB: rv_put(e, rv_float(RV_FSUB, out_fmt, 0, F0, fn, fm)); break;
	case C64_H_FMUL: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, F0, fn, fm)); break;
	case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, F0, fn, fm)); break;
	case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, F0, fn, 0)); break;
	case C64_H_FMADD: rv_put(e, rv_r4(RV_MADD, F0, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FMSUB: rv_put(e, rv_r4(RV_NMSUB, F0, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FNMADD: rv_put(e, rv_r4(RV_NMADD, F0, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FNMSUB: rv_put(e, rv_r4(RV_MSUB, F0, 0, fn, fm, fa, out_fmt)); break;
	case C64_H_FCVT_TO_S: rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, F0, fn, 1)); break;
	case C64_H_FCVT_TO_D: rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, F0, fn, 0)); break;
	default: e->status = C64_ERR_FORMAT; return;
	}
	rv_put(e, rv_float(RV_FCOMPARE, out_fmt, 1, 0, F0, F0)); /* folds NaN into sticky NV */
	rv_put(e, rv_csr(R_A0, 2, 0, 1));                        /* frflags a0 */
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	uint32_t batch_tiny = was_batch ? e->sfp_batch_tiny : 0u;
	bool flush_nx_now = !e->loop_defers_fflags && i + 1 >= e->last_simd;
	if (needs_tiny || batch_tiny || flush_nx_now) {
		/* Guard against before-rounding tininess at the min-normal exponent (exp == 1),
			and on the final SIMD op of a non-deferred block fuse the sticky IXC flush
			into the same a0 == 0 fast path to avoid a second frflags at block exit. */
		uint32_t exact = rv_edge(e, rv_b(0, R_A0, 0, 0));
		if (needs_tiny) {
			/* Only exp == 1 (|result| == min_normal) can differ between AArch64
				before-rounding tininess and RV64 after-rounding UF (already caught
				by a0 & 0x1e). Checking exp == 1 avoids false traps on 0.0. */
			rv_put(e, rv_float(RV_FMOVE_TO_INT, out_fmt, 0, R_T2, F0, 0));
			rv_shift_i(e, R_T2, R_T2, out_fmt ? 52u : 23u, C64_SHIFT_LSR);
			rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, out_fmt ? 0x7ff : 0xff));
			rv_addi(e, R_T2, R_T2, -1);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
		}
		while (batch_tiny) {
			unsigned q = (unsigned)__builtin_ctz(batch_tiny);
			batch_tiny &= batch_tiny - 1u;
			unsigned qfmt = (e->sfp_batch_tiny_dbl & rv_v_bit(q)) ? 1u : 0u;
			rv_put(e, rv_float(RV_FMOVE_TO_INT, qfmt, 0, R_T2, e->f_reg[q], 0));
			rv_shift_i(e, R_T2, R_T2, qfmt ? 52u : 23u, C64_SHIFT_LSR);
			rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, qfmt ? 0x7ff : 0xff));
			rv_addi(e, R_T2, R_T2, -1);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
		}
		if (flush_nx_now) {
			rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
			rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		}
		rv_bind(e, exact, rv_offset(e));
	}
	e->fflags_pending = !flush_nx_now;
	store_scalar_fp(e, h->rd, out_size, F0);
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
