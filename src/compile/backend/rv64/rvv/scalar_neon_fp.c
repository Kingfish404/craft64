#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"

/* Extended scalarized RV64FD vector FP NEON lowering and non-RVV Q memory
	lowering for C64_RVV == 0. Handles element multiply/FMA, vector FDIV/FSQRT,
	S<->D FCVTL/FCVTN, int<->FP conversions, FP comparisons, FMIN/FMAX, and
	aligned/4B/1B strict-align non-RVV 16-byte vector loads and stores. */

enum { SNF_F0 = 29, SNF_F1 = 30, SNF_F2 = 31 };

static void flush_v_in(rv_emitter *e, unsigned q) {
	rv_v_flush_scalar_one(e, q);
}

static void invalidate_v_out(rv_emitter *e, unsigned d) {
	e->f_loaded &= ~rv_v_bit(d);
	e->f_dirty &= ~rv_v_bit(d);
}

static unsigned load_int_f3(unsigned size, bool sign) {
	if (size == 8)
		return 3u;
	return sign ? 2u : 6u;
}

static void emit_drain_fflags(rv_emitter *e) {
	if (!e->fflags_pending && !e->loop_defers_fflags) {
		if (e->scalar_fp_pending && !rv_has(e, C64_FAST_FP)) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
		}
		return;
	}
	rv_put(e, rv_csr(R_T0, 2, 0, 1));
	uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1));
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16));
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, exact, rv_offset(e));
	e->fflags_pending = false;
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}

static void fz_accum(rv_emitter *e, unsigned fmt, unsigned fr) {
	rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, fr, 0));
	rv_alu(e, R_A1, 6, R_A1, R_T0, 0);
}

static bool begin_scalar_fp(rv_emitter *e, unsigned i, struct rv_vec_cold **vc_out) {
	bool clean_nx_only = !rv_has(e, C64_FP_FZ) && !e->rvv_fp_pending &&
						(e->fflags_pending || e->loop_defers_fflags) && i >= e->fp_batch.end;
	if (!clean_nx_only)
		emit_drain_fflags(e);
	struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
	*vc_out = vc;
	if (!vc)
		return clean_nx_only;
	vc->flush_fflags = clean_nx_only;
	if (clean_nx_only) {
		rv_put(e, rv_csr(R_A3, 2, 0, 1)); /* frflags a3 (preserve incoming NX on cold bail) */
		vc->saved_nx = true;
		e->loop_reads_fflags = true;
	}
	if (!e->fpcr_checked) {
		vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_T0, R_T1);
		e->fpcr_checked = true;
	}
	if (!clean_nx_only)
		rv_put(e, rv_csr(0, 5, 0, 1));
	return clean_nx_only;
}

static void emit_fp_check_and_commit(rv_emitter *e, struct rv_vec_cold *vc, unsigned d,
									unsigned lanes, unsigned lane_size, bool write_hi_only,
									bool check_tiny, bool check_fz, bool clean_nx_only) {
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	e->loop_reads_fflags = true;
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 0x1e));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	if (check_fz) {
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A1, 0x24));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	}
	if (check_tiny) {
		if (clean_nx_only) {
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		} else {
			uint32_t no_tiny = rv_edge(e, rv_b(0, R_A4, 0, 0));
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 1));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
			rv_bind(e, no_tiny, rv_offset(e));
		}
	}
	int voff_d = rv_v_vec_offset(d);
	int dst_base = write_hi_only ? voff_d + 8 : voff_d;
	if (lane_size == 8) {
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + loff));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, dst_base + loff));
		}
	} else {
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * 4u);
			rv_put(e, rv_i(RV_LOAD, R_T1, 2, R_FRAME, (int)RV_NEON_SCRATCH_OFF + loff));
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T1, dst_base + loff));
		}
	}
	if (!write_hi_only && lanes * lane_size == 8)
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
	invalidate_v_out(e, d);
	e->fflags_pending = true;
	e->scalar_fp_pending = true;
	e->loop_has_scalar_fp = true;
}

bool rv_v_scalar_neon_fp_ext_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	int voff_d = rv_v_vec_offset(d);

	switch (h->id) {
	case C64_H_VFMUL_ELEM:
	case C64_H_VFMLA_ELEM:
	case C64_H_VFMLS_ELEM:
	case C64_H_VFDIV: {
		bool dbl = h->size == 8;
		unsigned fmt = dbl ? 1u : 0u;
		unsigned fwidth = dbl ? 3u : 2u;
		unsigned lanes = h->length / h->size;
		bool fused = h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
		bool is_div = h->id == C64_H_VFDIV;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (fused)
			flush_v_in(e, d);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			if (!is_div)
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e),
								voff_m + (int)(h->lane_index * h->size)));
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				if (is_div) {
					rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
					rv_put(e, rv_float(RV_FDIV, fmt, 0, SNF_F0, SNF_F0, SNF_F1));
				} else if (fused) {
					rv_put(e, rv_i(RV_FLOAD, SNF_F2, fwidth, rv_ctx(e), voff_d + loff));
					rv_put(e, rv_r4(h->id == C64_H_VFMLA_ELEM ? RV_MADD : RV_NMSUB,
									SNF_F0, 0, SNF_F0, SNF_F1, SNF_F2, fmt));
				} else {
					rv_put(e, rv_float(RV_FMUL, fmt, 0, SNF_F0, SNF_F0, SNF_F1));
				}
				rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SNF_F0, voff_d + loff));
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		bool clean_nx = begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		rv_addi(e, R_A4, 0, 0);
		if (!dbl)
			rv_li(e, R_A2, UINT64_C(1) << 24);
		else if (rv_has(e, C64_ZBS))
			rv_put(e, rv_scalar(RV_BSETI, R_A2, 0, 53));
		else {
			rv_addi(e, R_A2, 0, 1);
			rv_shift_i(e, R_A2, R_A2, 53, C64_SHIFT_LSL);
		}
		if (!is_div) {
			rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e),
							voff_m + (int)(h->lane_index * h->size)));
			if (fz)
				fz_accum(e, fmt, SNF_F1);
		}
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
			if (fz)
				fz_accum(e, fmt, SNF_F0);
			if (is_div) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
				if (fz)
					fz_accum(e, fmt, SNF_F1);
				rv_put(e, rv_float(RV_FDIV, fmt, 0, SNF_F0, SNF_F0, SNF_F1));
			} else if (fused) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F2, fwidth, rv_ctx(e), voff_d + loff));
				if (fz)
					fz_accum(e, fmt, SNF_F2);
				rv_put(e, rv_r4(h->id == C64_H_VFMLA_ELEM ? RV_MADD : RV_NMSUB,
								SNF_F0, 0, SNF_F0, SNF_F1, SNF_F2, fmt));
			} else {
				rv_put(e, rv_float(RV_FMUL, fmt, 0, SNF_F0, SNF_F0, SNF_F1));
			}
			rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + loff));
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, 0, SNF_F0, SNF_F0));
			if (fz)
				fz_accum(e, fmt, SNF_F0);
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T0, SNF_F0, 0));
			rv_put(e, rv_i(dbl ? RV_IMM : RV_IMMW, R_T0, 1, R_T0, 1));
			rv_alu(e, R_T0, 4, R_T0, R_A2, 0);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1));
			rv_alu(e, R_A4, 6, R_A4, R_T0, 0);
		}
		emit_fp_check_and_commit(e, vc, d, lanes, h->size, false, true, fz, clean_nx);
		return true;
	}

	case C64_H_VFP_PRECISION: {
		bool widen = (h->word & (1u << 12)) != 0;
		bool upper = h->length == 16;
		flush_v_in(e, n);
		if (!widen && upper)
			flush_v_in(e, d);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			if (widen) {
				int src_base = voff_n + (upper ? 8 : 0);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, 2, rv_ctx(e), src_base));
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, 2, rv_ctx(e), src_base + 4));
				rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, SNF_F0, SNF_F0, 0)); /* fcvt.d.s */
				rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, SNF_F1, SNF_F1, 0));
				rv_put(e, rv_s(RV_FSTORE, 3, rv_ctx(e), SNF_F0, voff_d));
				rv_put(e, rv_s(RV_FSTORE, 3, rv_ctx(e), SNF_F1, voff_d + 8));
			} else {
				int dst_base = voff_d + (upper ? 8 : 0);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, 3, rv_ctx(e), voff_n));
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, 3, rv_ctx(e), voff_n + 8));
				rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, SNF_F0, SNF_F0, 1)); /* fcvt.s.d */
				rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, SNF_F1, SNF_F1, 1));
				rv_put(e, rv_s(RV_FSTORE, 2, rv_ctx(e), SNF_F0, dst_base));
				rv_put(e, rv_s(RV_FSTORE, 2, rv_ctx(e), SNF_F1, dst_base + 4));
				if (!upper)
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			}
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		bool clean_nx = begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		if (widen) {
			int src_base = voff_n + (upper ? 8 : 0);
			for (unsigned k = 0; k < 2u; ++k) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, 2, rv_ctx(e), src_base + (int)(k * 4u)));
				if (fz)
					fz_accum(e, 0u, SNF_F0);
				rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, SNF_F0, SNF_F0, 0)); /* fcvt.d.s */
				rv_put(e, rv_s(RV_FSTORE, 3, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + (int)(k * 8u)));
				rv_put(e, rv_float(RV_FCOMPARE, 1, 1, 0, SNF_F0, SNF_F0));
			}
			emit_fp_check_and_commit(e, vc, d, 2u, 8u, false, false, fz, clean_nx);
		} else {
			rv_addi(e, R_A4, 0, 0);
			rv_li(e, R_A2, UINT64_C(1) << 24);
			for (unsigned k = 0; k < 2u; ++k) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, 3, rv_ctx(e), voff_n + (int)(k * 8u)));
				if (fz)
					fz_accum(e, 1u, SNF_F0);
				rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, SNF_F0, SNF_F0, 1)); /* fcvt.s.d */
				rv_put(e, rv_s(RV_FSTORE, 2, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + (int)(k * 4u)));
				rv_put(e, rv_float(RV_FCOMPARE, 0, 1, 0, SNF_F0, SNF_F0));
				if (fz)
					fz_accum(e, 0u, SNF_F0);
				rv_put(e, rv_float(RV_FMOVE_TO_INT, 0, 0, R_T0, SNF_F0, 0));
				rv_put(e, rv_i(RV_IMMW, R_T0, 1, R_T0, 1));
				rv_alu(e, R_T0, 4, R_T0, R_A2, 0);
				rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1));
				rv_alu(e, R_A4, 6, R_A4, R_T0, 0);
			}
			emit_fp_check_and_commit(e, vc, d, 2u, 4u, upper, true, fz, clean_nx);
		}
		return true;
	}

	case C64_H_VSCVTF:
	case C64_H_VUCVTF:
	case C64_H_VFCVTZS:
	case C64_H_VFCVTZU: {
		bool dbl = h->size == 8;
		unsigned fmt = dbl ? 1u : 0u;
		unsigned fwidth = dbl ? 3u : 2u;
		unsigned lanes = h->length / h->size;
		bool is_sqrt = h->id == C64_H_VUCVTF && (h->word & (1u << 23)) != 0;
		bool to_int = h->id == C64_H_VFCVTZS || h->id == C64_H_VFCVTZU;
		bool unsign = h->id == C64_H_VUCVTF || h->id == C64_H_VFCVTZU;
		unsigned rm = 0;
		if (to_int) {
			unsigned amode = ((h->word >> 11) & 2u) | ((h->word >> 23) & 1u);
			static const unsigned rv_rm[4] = {0u, 3u, 2u, 1u};
			rm = rv_rm[amode];
		}
		flush_v_in(e, n);
		unsigned rs2 = (dbl ? 2u : 0u) | (unsign ? 1u : 0u);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				if (is_sqrt) {
					rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
					rv_put(e, rv_float(RV_FSQRT, fmt, 0, SNF_F0, SNF_F0, 0));
					rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SNF_F0, voff_d + loff));
				} else if (to_int) {
					rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
					rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, SNF_F0, rs2));
					rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, SNF_F0, SNF_F0));
					rv_alu(e, R_T1, 0, 0, R_T1, 32);
					rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
					rv_put(e, rv_s(RV_STORE, fwidth, rv_ctx(e), R_T0, voff_d + loff));
				} else {
					rv_put(e, rv_i(RV_LOAD, R_T0, load_int_f3(h->size, !unsign), rv_ctx(e),
									voff_n + loff));
					rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, SNF_F0, R_T0, rs2));
					rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SNF_F0, voff_d + loff));
				}
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		bool clean_nx = begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ) && (is_sqrt || to_int);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			if (is_sqrt) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				if (fz)
					fz_accum(e, fmt, SNF_F0);
				rv_put(e, rv_float(RV_FSQRT, fmt, 0, SNF_F0, SNF_F0, 0));
				rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, 0, SNF_F0, SNF_F0));
				if (fz)
					fz_accum(e, fmt, SNF_F0);
				rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + loff));
			} else if (to_int) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				if (fz)
					fz_accum(e, fmt, SNF_F0);
				rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, SNF_F0, rs2));
				rv_put(e, rv_s(RV_STORE, fwidth, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
			} else {
				rv_put(e, rv_i(RV_LOAD, R_T0, load_int_f3(h->size, !unsign), rv_ctx(e), voff_n + loff));
				rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, SNF_F0, R_T0, rs2));
				rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + loff));
			}
		}
		emit_fp_check_and_commit(e, vc, d, lanes, h->size, false, false, fz, clean_nx);
		return true;
	}

	case C64_H_VFRINTM: {
		static const unsigned rmap[] = {0, 2, 3, 1, 4, 0, 0, 0};
		unsigned mode = ((h->word >> 27) & 4u) | ((h->word >> 22) & 2u) | ((h->word >> 12) & 1u);
		unsigned rm = rmap[mode];
		bool dbl = h->size == 8;
		unsigned fmt = dbl ? 1u : 0u;
		unsigned fwidth = dbl ? 3u : 2u;
		unsigned lanes = h->length / h->size;
		uint64_t thresh = dbl ? UINT64_C(0x4330000000000000) : UINT64_C(0x4b000000);
		uint64_t abs_mask = dbl ? UINT64_C(0x7fffffffffffffff) : UINT64_C(0x7fffffff);
		flush_v_in(e, n);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			rv_li(e, R_A0, thresh);
			rv_li(e, R_A1, abs_mask);
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T0, SNF_F0, 0));
				rv_alu(e, R_T0, 7, R_T0, R_A1, 0);
				uint32_t keep = rv_edge(e, rv_b(7, R_T0, R_A0, 0)); /* bgeu |bits|, thresh, keep */
				rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, SNF_F0, 2));
				rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, SNF_F1, R_T0, 2));
				rv_put(e, rv_float(RV_FSGNJ, fmt, 0, SNF_F0, SNF_F1, SNF_F0));
				rv_bind(e, keep, rv_offset(e));
				rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SNF_F0, voff_d + loff));
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		bool clean_nx = begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ);
		e->loop_reads_fflags = true;
		rv_li(e, R_A0, thresh);
		rv_li(e, R_A2, abs_mask);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
			if (fz)
				fz_accum(e, fmt, SNF_F0);
			/* Quiet self-compare signals NV on sNaN; signaling compare under FZ catches qNaN too. */
			rv_put(e, rv_float(RV_FCOMPARE, fmt, fz ? 1u : 2u, 0, SNF_F0, SNF_F0));
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T0, SNF_F0, 0));
			rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
			uint32_t keep = rv_edge(e, rv_b(7, R_T0, R_A0, 0));
			rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, SNF_F0, 2));
			rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, SNF_F1, R_T0, 2));
			rv_put(e, rv_float(RV_FSGNJ, fmt, 0, SNF_F0, SNF_F1, SNF_F0));
			rv_bind(e, keep, rv_offset(e));
			rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 16)); /* NV */
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		if (fz) {
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A1, 0x24));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		}
		if (dbl) {
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * 8u);
				rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + loff));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff_d + loff));
			}
		} else {
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * 4u);
				rv_put(e, rv_i(RV_LOAD, R_T1, 2, R_FRAME, (int)RV_NEON_SCRATCH_OFF + loff));
				rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T1, voff_d + loff));
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		}
		invalidate_v_out(e, d);
		if (mode == 5) {
			e->fflags_pending = true;
			e->scalar_fp_pending = true;
			e->loop_has_scalar_fp = true;
		} else if (clean_nx) {
			rv_put(e, rv_csr(0, 1, R_A3, 1)); /* fsflags a3 */
		} else {
			rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
		}
		return true;
	}

	case C64_H_VFP_MINMAX:
	case C64_H_VFP_MINMAXNM: {
		bool dbl = h->size == 8;
		unsigned fmt = dbl ? 1u : 0u;
		unsigned fwidth = dbl ? 3u : 2u;
		unsigned lanes = h->length / h->size;
		unsigned f3 = (h->word & (1u << 23)) ? 0u : 1u; /* 0=fmin, 1=fmax */
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (h->id == C64_H_VFP_MINMAXNM && rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
				rv_put(e, rv_float(RV_FMINMAX, fmt, f3, SNF_F0, SNF_F0, SNF_F1));
				rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SNF_F0, voff_d + loff));
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		(void)begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		rv_addi(e, R_A4, 0, 1);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
			rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
			if (fz) {
				fz_accum(e, fmt, SNF_F0);
				fz_accum(e, fmt, SNF_F1);
			}
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, SNF_F0, SNF_F0));
			rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, SNF_F1, SNF_F1));
			rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
			rv_alu(e, R_A4, 7, R_A4, R_T0, 0);
			rv_put(e, rv_float(RV_FMINMAX, fmt, f3, SNF_F0, SNF_F0, SNF_F1));
			rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SNF_F0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_A4, 0, 0));
		if (fz) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, 0x24));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T1, fwidth, R_FRAME, (int)RV_NEON_SCRATCH_OFF + loff));
			rv_put(e, rv_s(RV_STORE, fwidth, rv_ctx(e), R_T1, voff_d + loff));
		}
		if (h->length == 8)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VFCMEQ:
	case C64_H_VFCMEQ_ZERO:
	case C64_H_VFCMP_REG:
	case C64_H_VFCMP_ZERO: {
		bool dbl = h->size == 8;
		unsigned fmt = dbl ? 1u : 0u;
		unsigned fwidth = dbl ? 3u : 2u;
		unsigned lanes = h->length / h->size;
		bool zero_rhs = h->id == C64_H_VFCMEQ_ZERO || h->id == C64_H_VFCMP_ZERO;
		bool abs_cmp = h->id == C64_H_VFCMP_REG && (h->word & (1u << 11)) != 0;
		flush_v_in(e, n);
		if (!zero_rhs)
			flush_v_in(e, m);
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return true;
			if (zero_rhs)
				rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, SNF_F1, 0, 0));
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
				if (!zero_rhs)
					rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
				if (abs_cmp) {
					rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SNF_F0, SNF_F0, SNF_F0));
					rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SNF_F1, SNF_F1, SNF_F1));
				}
				if (h->id == C64_H_VFCMEQ || (h->id == C64_H_VFCMEQ_ZERO && !(h->word & (1u << 29))))
					rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, SNF_F0, SNF_F1));
				else if (h->id == C64_H_VFCMEQ_ZERO)
					rv_put(e, rv_float(RV_FCOMPARE, fmt, 0, R_T0, SNF_F0, SNF_F1));
				else if (h->id == C64_H_VFCMP_ZERO) {
					bool less = (h->word & (1u << 13)) != 0;
					bool equal = (h->word & (1u << 29)) != 0;
					if (less)
						rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T0, SNF_F0, SNF_F1));
					else
						rv_put(e, rv_float(RV_FCOMPARE, fmt, equal ? 0u : 1u, R_T0, SNF_F1, SNF_F0));
				} else {
					bool equal = !(h->word & (1u << 23));
					rv_put(e, rv_float(RV_FCOMPARE, fmt, equal ? 0u : 1u, R_T0, SNF_F1, SNF_F0));
				}
				rv_alu(e, R_T0, 0, 0, R_T0, 32);
				rv_put(e, rv_s(RV_STORE, fwidth, rv_ctx(e), R_T0, voff_d + loff));
			}
			if (h->length == 8)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		struct rv_vec_cold *vc = nullptr;
		bool clean_nx = begin_scalar_fp(e, i, &vc);
		if (!vc)
			return true;
		bool fz = rv_has(e, C64_FP_FZ);
		if (fz)
			rv_addi(e, R_A1, 0, 0);
		if (zero_rhs)
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, SNF_F1, 0, 0));
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_FLOAD, SNF_F0, fwidth, rv_ctx(e), voff_n + loff));
			if (fz)
				fz_accum(e, fmt, SNF_F0);
			if (!zero_rhs) {
				rv_put(e, rv_i(RV_FLOAD, SNF_F1, fwidth, rv_ctx(e), voff_m + loff));
				if (fz)
					fz_accum(e, fmt, SNF_F1);
			}
			if (abs_cmp) {
				rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SNF_F0, SNF_F0, SNF_F0));
				rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SNF_F1, SNF_F1, SNF_F1));
			}
			if (h->id == C64_H_VFCMEQ || (h->id == C64_H_VFCMEQ_ZERO && !(h->word & (1u << 29)))) {
				rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, SNF_F0, SNF_F1));
			} else if (h->id == C64_H_VFCMEQ_ZERO) {
				rv_put(e, rv_float(RV_FCOMPARE, fmt, 0, R_T0, SNF_F0, SNF_F1));
			} else if (h->id == C64_H_VFCMP_ZERO) {
				bool less = (h->word & (1u << 13)) != 0;
				bool equal = (h->word & (1u << 29)) != 0;
				if (less)
					rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T0, SNF_F0, SNF_F1));
				else
					rv_put(e, rv_float(RV_FCOMPARE, fmt, equal ? 0u : 1u, R_T0, SNF_F1, SNF_F0));
			} else {
				bool equal = !(h->word & (1u << 23));
				rv_put(e, rv_float(RV_FCOMPARE, fmt, equal ? 0u : 1u, R_T0, SNF_F1, SNF_F0));
			}
			rv_alu(e, R_T0, 0, 0, R_T0, 32);
			rv_put(e, rv_s(RV_STORE, fwidth, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		emit_fp_check_and_commit(e, vc, d, lanes, h->size, false, false, fz, clean_nx);
		return true;
	}

	default:
		return false;
	}
}

static void vec_deopt_q_load_s(rv_emitter *e, struct rv_vec_cold *vc, unsigned i) {
	if (!vc)
		return;
	if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS || vc->deopt_count == 8) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t idx = e->art->deopt_count++;
	++e->faults;
	e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
										.instruction = i,
										.element = 0,
										.access = C64_ACCESS_READ,
										.size = 8,
										.reason = C64_DEOPT_MEMORY,
										.frontier = C64_BEFORE_INSTRUCTION,
										.resume = C64_RESUME_GUEST_FAULT};
	vc->deopt[vc->deopt_count++] = idx;
}

void rv_v_scalar_q_mem_emit(rv_emitter *e, const c64_helper *h, struct rv_vec_cold *vc,
							unsigned i, unsigned q_addr) {
	bool strict = rv_has(e, C64_STRICT_ALIGN);
	if (h->load) {
		uint32_t unaligned = UINT32_MAX;
		if (strict) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, q_addr, 7));
			unaligned = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if (h->count == 1) {
			unsigned q = c64_transfer_register(h, 0);
			int voff = rv_v_vec_offset(q);
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, q_addr, 0));
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, q_addr, 8));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff + 8));
		} else if (h->count == 2 && vc) {
			unsigned q0 = c64_transfer_register(h, 0);
			unsigned q1 = c64_transfer_register(h, 1);
			int voff0 = rv_v_vec_offset(q0);
			int voff1 = rv_v_vec_offset(q1);
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, q_addr, 0));
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, q_addr, 8));
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF));
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T1, (int)(RV_NEON_SCRATCH_OFF + 8)));
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, q_addr, 16));
			vec_deopt_q_load_s(e, vc, i);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, q_addr, 24));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T2, voff0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, (int)(RV_NEON_SCRATCH_OFF + 8)));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T2, voff0 + 8));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff1));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff1 + 8));
		} else {
			/* count 2..4 with !vc: checked_address already verified fault-free range. */
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, q_addr, (int)(k * 16u)));
				rv_put(e, rv_i(RV_LOAD, R_T1, 3, q_addr, (int)(k * 16u + 8u)));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff + 8));
			}
		}
		if (strict) {
			uint32_t done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, unaligned, rv_offset(e));
			uint32_t local_fail[4];
			unsigned nfail = 0;
			if (vc) {
				/* Verify aperture + single-page + READ permission so misaligned
					loads cannot fault and never trigger C64_GUARD_EXIT on valid pages. */
				if (rv_has(e, C64_BIASED)) {
					if (e->bias_reg) {
						rv_alu(e, R_T1, 0, q_addr, e->bias_reg, 32); /* sub t1, q_addr, bias */
					} else {
						rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
						rv_alu(e, R_T1, 0, q_addr, R_T0, 32); /* sub t1, q_addr, bias */
					}
				} else {
					rv_move(e, R_T1, q_addr);
				}
				rv_shift_i(e, R_T0, R_T1, rv_aperture_bits(e), C64_SHIFT_LSR);
				local_fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				rv_addi(e, R_T0, R_T1, (int)(h->count * 16u - 1u));
				rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
				rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
				local_fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, vm)));
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T2, offsetof(c64_vm_hot, direct.permissions)));
				local_fail[nfail++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
				rv_shift_i(e, R_T0, R_T1, 12, C64_SHIFT_LSR);
				rv_alu(e, R_T2, 0, R_T2, R_T0, 0);
				rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T2, 0));
				rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ));
				local_fail[nfail++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
			}
			rv_put(e, rv_i(RV_IMM, R_T0, 7, q_addr, 3));
			uint32_t byte_load = rv_edge(e, rv_b(1, R_T0, 0, 0));
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				for (unsigned w = 0; w < 4u; ++w) {
					rv_put(e, rv_i(RV_LOAD, R_T0, 6, q_addr, (int)(k * 16u + w * 4u)));
					rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, voff + (int)(w * 4u)));
				}
			}
			uint32_t done4 = rv_edge(e, rv_j(0, 0));
			rv_bind(e, byte_load, rv_offset(e));
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				for (unsigned b = 0; b < 16u; ++b) {
					rv_put(e, rv_i(RV_LOAD, R_T0, 4, q_addr, (int)(k * 16u + b)));
					rv_put(e, rv_s(RV_STORE, 0, rv_ctx(e), R_T0, voff + (int)b));
				}
			}
			uint32_t done1 = rv_edge(e, rv_j(0, 0));
			if (vc) {
				uint32_t fail_here = rv_offset(e);
				for (unsigned f = 0; f < nfail; ++f)
					rv_bind(e, local_fail[f], fail_here);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_j(0, 0));
			}
			rv_bind(e, done, rv_offset(e));
			rv_bind(e, done4, rv_offset(e));
			rv_bind(e, done1, rv_offset(e));
		}
		uint32_t wmask = 0;
		for (unsigned k = 0; k < h->count; ++k)
			wmask |= rv_v_bit(c64_transfer_register(h, k));
		e->f_loaded &= ~wmask;
		e->f_dirty &= ~wmask;
	} else {
		for (unsigned k = 0; k < h->count; ++k)
			rv_v_flush_scalar_one(e, c64_transfer_register(h, k));
		if (strict) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, q_addr, 7));
			uint32_t unaligned = rv_edge(e, rv_b(1, R_T0, 0, 0));
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
				rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff + 8));
				rv_put(e, rv_s(RV_STORE, 3, q_addr, R_T0, (int)(k * 16u)));
				rv_put(e, rv_s(RV_STORE, 3, q_addr, R_T1, (int)(k * 16u + 8u)));
			}
			uint32_t done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, unaligned, rv_offset(e));
			rv_put(e, rv_i(RV_IMM, R_T0, 7, q_addr, 3));
			uint32_t byte_store = rv_edge(e, rv_b(1, R_T0, 0, 0));
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				for (unsigned w = 0; w < 4u; ++w) {
					rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), voff + (int)(w * 4u)));
					rv_put(e, rv_s(RV_STORE, 2, q_addr, R_T0, (int)(k * 16u + w * 4u)));
				}
			}
			uint32_t done4 = rv_edge(e, rv_j(0, 0));
			rv_bind(e, byte_store, rv_offset(e));
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				for (unsigned b = 0; b < 16u; ++b) {
					rv_put(e, rv_i(RV_LOAD, R_T0, 4, rv_ctx(e), voff + (int)b));
					rv_put(e, rv_s(RV_STORE, 0, q_addr, R_T0, (int)(k * 16u + b)));
				}
			}
			rv_bind(e, done, rv_offset(e));
			rv_bind(e, done4, rv_offset(e));
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				int voff = rv_v_vec_offset(q);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
				rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff + 8));
				rv_put(e, rv_s(RV_STORE, 3, q_addr, R_T0, (int)(k * 16u)));
				rv_put(e, rv_s(RV_STORE, 3, q_addr, R_T1, (int)(k * 16u + 8u)));
			}
		}
	}
}
