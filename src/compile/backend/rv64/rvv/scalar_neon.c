#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"

/* Scalarized RV64GC/Zbb lowering for common NEON operations when C64_RVV == 0.
	Never emits RVV instructions or vector CSRs, and uses only temporary FPRs
	f29..f31 plus the reserved frame scratch slots RV_NEON_SCRATCH_OFF (16B). */

enum { SN_F0 = 29, SN_F1 = 30, SN_F2 = 31 };

static void flush_v_in(rv_emitter *e, unsigned q) {
	rv_v_flush_scalar_one(e, q);
}

static void invalidate_v_out(rv_emitter *e, unsigned d) {
	e->f_loaded &= ~rv_v_bit(d);
	e->f_dirty &= ~rv_v_bit(d);
}

static void emit_andn(rv_emitter *e, unsigned rd, unsigned a, unsigned b) {
	if (rv_has(e, C64_ZBB)) {
		rv_put(e, rv_scalar(RV_ANDN, rd, a, b));
	} else {
		unsigned tmp = rd == a ? R_T2 : rd;
		rv_put(e, rv_i(RV_IMM, tmp, 4, b, -1)); /* xori tmp, b, -1 */
		rv_alu(e, rd, 7, a, tmp, 0);
	}
}

static void emit_rev8(rv_emitter *e, unsigned rd, unsigned src) {
	if (rv_has(e, C64_ZBB)) {
		rv_put(e, rv_scalar(RV_REV8, rd, src, 0));
		return;
	}
	/* Portable RV64I byte-reverse in 64 bits (clobbers R_T1, R_T2, R_A4). */
	rv_shift_i(e, R_T1, src, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, src, 32, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T1, R_T2, 0);
	rv_li(e, R_A4, UINT64_C(0x0000ffff0000ffff));
	rv_shift_i(e, R_T1, rd, 16, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 7, R_T1, R_A4, 0);
	rv_alu(e, R_T2, 7, rd, R_A4, 0);
	rv_shift_i(e, R_T2, R_T2, 16, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T1, R_T2, 0);
	rv_li(e, R_A4, UINT64_C(0x00ff00ff00ff00ff));
	rv_shift_i(e, R_T1, rd, 8, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 7, R_T1, R_A4, 0);
	rv_alu(e, R_T2, 7, rd, R_A4, 0);
	rv_shift_i(e, R_T2, R_T2, 8, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T1, R_T2, 0);
}

static void emit_ror32_64(rv_emitter *e, unsigned rd, unsigned src) {
	if (rv_has(e, C64_ZBB)) {
		rv_put(e, rv_scalar(RV_RORI, rd, src, 32));
	} else {
		rv_shift_i(e, R_T1, src, 32, C64_SHIFT_LSR);
		rv_shift_i(e, R_T2, src, 32, C64_SHIFT_LSL);
		rv_alu(e, rd, 6, R_T1, R_T2, 0);
	}
}

static void emit_swap16_in_32(rv_emitter *e, unsigned rd, unsigned src, unsigned mask_reg) {
	rv_shift_i(e, R_T1, src, 16, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 7, R_T1, mask_reg, 0);
	rv_alu(e, R_T2, 7, src, mask_reg, 0);
	rv_shift_i(e, R_T2, R_T2, 16, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T1, R_T2, 0);
}

static void emit_addsub32_pair(rv_emitter *e, unsigned rd, unsigned a, unsigned b, bool sub) {
	unsigned f7 = sub ? 32u : 0u;
	rv_alu(e, R_T0, 0, a, b, f7);
	rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T1, a, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, b, 32, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 0, R_T1, R_T2, f7);
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T0, R_T1, 0);
}

static void emit_mul32_pair(rv_emitter *e, unsigned rd, unsigned a, unsigned b) {
	rv_put(e, rv_r(RV_OPW, R_T0, 0, a, b, 1)); /* mulw */
	rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T1, a, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, b, 32, C64_SHIFT_LSR);
	rv_put(e, rv_r(RV_OPW, R_T1, 0, R_T1, R_T2, 1)); /* mulw */
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
	rv_alu(e, rd, 6, R_T0, R_T1, 0);
}

/* Branchless SWAR 4x uint16 saturating subtract on one 64-bit half.
	R_A2 holds 0x0000ffff0000ffff, R_A3 holds 0x0001000000010000,
	R_A4 accumulates nonzero saturation bits across chunks. */
static void emit_uqsub16_chunk(rv_emitter *e, unsigned a, unsigned b, unsigned res) {
	/* Even lanes (0, 2). Hold res_even in R_T2 until odd lanes finish reading a, b. */
	rv_alu(e, R_T0, 7, a, R_A2, 0);     /* a_even */
	rv_alu(e, R_T1, 7, b, R_A2, 0);     /* b_even */
	rv_alu(e, R_T0, 6, R_T0, R_A3, 0);  /* a_even | guard */
	rv_alu(e, R_T0, 0, R_T0, R_T1, 32); /* d = (a_even | guard) - b_even */
	rv_alu(e, R_T1, 7, R_T0, R_A3, 0);  /* ok = d & guard */
	rv_alu(e, R_T2, 4, R_T1, R_A3, 0);  /* sat = ok ^ guard */
	rv_alu(e, R_A4, 6, R_A4, R_T2, 0);  /* sat_acc |= sat */
	rv_shift_i(e, R_T2, R_T1, 16, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 32); /* lane_mask = ok - (ok >> 16) */
	rv_alu(e, R_T2, 7, R_T0, R_T1, 0);  /* res_even = d & lane_mask */
	/* Odd lanes (1, 3). Read a, b before moving res_even into res (safe if res == a). */
	rv_shift_i(e, R_T0, a, 16, C64_SHIFT_LSR);
	rv_shift_i(e, R_T1, b, 16, C64_SHIFT_LSR);
	rv_move(e, res, R_T2);
	rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
	rv_alu(e, R_T1, 7, R_T1, R_A2, 0);
	rv_alu(e, R_T0, 6, R_T0, R_A3, 0);
	rv_alu(e, R_T0, 0, R_T0, R_T1, 32);
	rv_alu(e, R_T1, 7, R_T0, R_A3, 0);
	rv_alu(e, R_T2, 4, R_T1, R_A3, 0);
	rv_alu(e, R_A4, 6, R_A4, R_T2, 0);
	rv_shift_i(e, R_T2, R_T1, 16, C64_SHIFT_LSR);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 32);
	rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
	rv_shift_i(e, R_T0, R_T0, 16, C64_SHIFT_LSL);
	rv_alu(e, res, 6, res, R_T0, 0);
}

static void emit_uminmax32(rv_emitter *e, unsigned dst, unsigned a, unsigned b, bool is_max) {
	if (rv_has(e, C64_ZBB)) {
		rv_put(e, rv_scalar(is_max ? RV_MAXU : RV_MINU, dst, a, b));
		return;
	}
	rv_move(e, dst, a);
	uint32_t keep = rv_edge(e, rv_b(is_max ? 7u : 6u, a, b, 0)); /* bgeu / bltu */
	rv_move(e, dst, b);
	rv_bind(e, keep, rv_offset(e));
}

static void emit_drain_prior_fflags(rv_emitter *e) {
	if (!e->fflags_pending && !e->loop_defers_fflags) {
		if (e->scalar_fp_pending && !rv_has(e, C64_FAST_FP)) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
		}
		return;
	}
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, exact, rv_offset(e));
	e->fflags_pending = false;
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}

static void emit_scalar_neon_fp(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	bool dbl = h->size == 8;
	unsigned fmt = dbl ? 1u : 0u;
	unsigned fwidth = dbl ? 3u : 2u;
	unsigned lanes = h->length / h->size;
	bool pairwise = h->id == C64_H_VFADD && (h->word & (1u << 29)) != 0;
	bool fused = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS;
	bool needs_tiny = h->id == C64_H_VFMUL || fused;

	flush_v_in(e, n);
	flush_v_in(e, m);
	if (fused)
		flush_v_in(e, d);
	if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return;
		int voff_n = rv_v_vec_offset(n);
		int voff_m = rv_v_vec_offset(m);
		int voff_d = rv_v_vec_offset(d);
		bool stage = pairwise && (d == n || d == m);
		unsigned half = lanes / 2u;
		for (unsigned lane = 0; lane < lanes; ++lane) {
			int disp = (int)(lane * h->size);
			if (pairwise) {
				int src_voff = lane < half ? voff_n : voff_m;
				unsigned pi = lane < half ? lane : lane - half;
				rv_put(e, rv_i(RV_FLOAD, SN_F0, fwidth, rv_ctx(e),
								src_voff + (int)(2u * pi * h->size)));
				rv_put(e, rv_i(RV_FLOAD, SN_F1, fwidth, rv_ctx(e),
								src_voff + (int)((2u * pi + 1u) * h->size)));
			} else {
				rv_put(e, rv_i(RV_FLOAD, SN_F0, fwidth, rv_ctx(e), voff_n + disp));
				rv_put(e, rv_i(RV_FLOAD, SN_F1, fwidth, rv_ctx(e), voff_m + disp));
				if (fused)
					rv_put(e, rv_i(RV_FLOAD, SN_F2, fwidth, rv_ctx(e), voff_d + disp));
			}
			switch (h->id) {
			case C64_H_VFADD: rv_put(e, rv_float(RV_FADD, fmt, 0, SN_F0, SN_F0, SN_F1)); break;
			case C64_H_VFSUB:
				rv_put(e, rv_float(RV_FSUB, fmt, 0, SN_F0, SN_F0, SN_F1));
				if (h->word & (1u << 29))
					rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SN_F0, SN_F0, SN_F0));
				break;
			case C64_H_VFMUL: rv_put(e, rv_float(RV_FMUL, fmt, 0, SN_F0, SN_F0, SN_F1)); break;
			case C64_H_VFMLA: rv_put(e, rv_r4(RV_MADD, SN_F0, 0, SN_F0, SN_F1, SN_F2, fmt)); break;
			case C64_H_VFMLS: rv_put(e, rv_r4(RV_NMSUB, SN_F0, 0, SN_F0, SN_F1, SN_F2, fmt)); break;
			default: e->status = C64_ERR_FORMAT; return;
			}
			if (stage)
				rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SN_F0,
								(int)RV_NEON_SCRATCH_OFF + disp));
			else
				rv_put(e, rv_s(RV_FSTORE, fwidth, rv_ctx(e), SN_F0, voff_d + disp));
		}
		if (stage) {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
			if (h->length == 16) {
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + 8));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + 8));
			}
		}
		if (h->length == 8)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return;
	}
	/* Non-RVV scalar FP ops bail on any non-NX exception (0x1e), so when only
		NX can be pending in hardware fflags we skip both draining NX and the
		pipeline-serializing fsflagsi 0 between consecutive FP operations. */
	bool clean_nx_only = !rv_has(e, C64_FP_FZ) && !e->rvv_fp_pending &&
						(e->fflags_pending || e->loop_defers_fflags) && i >= e->fp_batch.end;
	if (!clean_nx_only)
		emit_drain_prior_fflags(e);

	struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
	if (!vc)
		return;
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
		rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */

	bool fz = rv_has(e, C64_FP_FZ);
	if (fz)
		rv_addi(e, R_A1, 0, 0);
	if (needs_tiny) {
		rv_addi(e, R_A4, 0, 0);
		if (!dbl)
			rv_li(e, R_A2, UINT64_C(1) << 24);
		else if (rv_has(e, C64_ZBS))
			rv_put(e, rv_scalar(RV_BSETI, R_A2, 0, 53));
		else {
			rv_addi(e, R_A2, 0, 1);
			rv_shift_i(e, R_A2, R_A2, 53, C64_SHIFT_LSL);
		}
	}

	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	int voff_d = rv_v_vec_offset(d);
	unsigned half = lanes / 2u;
	for (unsigned lane = 0; lane < lanes; ++lane) {
		int disp = (int)(lane * h->size);
		if (pairwise) {
			int src_voff = lane < half ? voff_n : voff_m;
			unsigned pi = lane < half ? lane : lane - half;
			rv_put(e, rv_i(RV_FLOAD, SN_F0, fwidth, rv_ctx(e), src_voff + (int)(2u * pi * h->size)));
			rv_put(e, rv_i(RV_FLOAD, SN_F1, fwidth, rv_ctx(e),
							src_voff + (int)((2u * pi + 1u) * h->size)));
		} else {
			rv_put(e, rv_i(RV_FLOAD, SN_F0, fwidth, rv_ctx(e), voff_n + disp));
			rv_put(e, rv_i(RV_FLOAD, SN_F1, fwidth, rv_ctx(e), voff_m + disp));
			if (fused)
				rv_put(e, rv_i(RV_FLOAD, SN_F2, fwidth, rv_ctx(e), voff_d + disp));
		}
		if (fz) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, SN_F0, 0));
			rv_alu(e, R_A1, 6, R_A1, R_T0, 0);
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, SN_F1, 0));
			rv_alu(e, R_A1, 6, R_A1, R_T0, 0);
			if (fused) {
				rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, SN_F2, 0));
				rv_alu(e, R_A1, 6, R_A1, R_T0, 0);
			}
		}
		switch (h->id) {
		case C64_H_VFADD:
			rv_put(e, rv_float(RV_FADD, fmt, 0, SN_F0, SN_F0, SN_F1));
			break;
		case C64_H_VFSUB:
			rv_put(e, rv_float(RV_FSUB, fmt, 0, SN_F0, SN_F0, SN_F1));
			if (h->word & (1u << 29))
				rv_put(e, rv_float(RV_FSGNJ, fmt, 2, SN_F0, SN_F0, SN_F0));
			break;
		case C64_H_VFMUL:
			rv_put(e, rv_float(RV_FMUL, fmt, 0, SN_F0, SN_F0, SN_F1));
			break;
		case C64_H_VFMLA:
			rv_put(e, rv_r4(RV_MADD, SN_F0, 0, SN_F0, SN_F1, SN_F2, fmt));
			break;
		case C64_H_VFMLS:
			rv_put(e, rv_r4(RV_NMSUB, SN_F0, 0, SN_F0, SN_F1, SN_F2, fmt));
			break;
		default:
			e->status = C64_ERR_FORMAT;
			return;
		}
		/* Signaling self-compare catches even quiet NaNs for payload replay. */
		rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, 0, SN_F0, SN_F0));
		if (fz) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, SN_F0, 0));
			rv_alu(e, R_A1, 6, R_A1, R_T0, 0);
		}
		if (needs_tiny) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T0, SN_F0, 0));
			rv_put(e, rv_i(dbl ? RV_IMM : RV_IMMW, R_T0, 1, R_T0, 1));
			rv_alu(e, R_T0, 4, R_T0, R_A2, 0);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1)); /* sltiu t0, t0, 1 */
			rv_alu(e, R_A4, 6, R_A4, R_T0, 0);
		}
		rv_put(e, rv_s(RV_FSTORE, fwidth, R_FRAME, SN_F0, (int)RV_NEON_SCRATCH_OFF + disp));
	}

	rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
	e->loop_reads_fflags = true;
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	if (fz) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, 0x24));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (needs_tiny) {
		if (clean_nx_only) {
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		} else {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 1));
			rv_alu(e, R_T0, 7, R_T0, R_A4, 0);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
	}

	/* Commit staged results with matching-width loads to avoid 4B->8B store-to-load
		forwarding hazards on RV64 OoO pipelines. */
	if (dbl) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, (int)(RV_NEON_SCRATCH_OFF + 8)));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff_d + 8));
	} else {
		for (unsigned lane = 0; lane < lanes; ++lane) {
			int disp = (int)(lane * 4u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 2, R_FRAME, (int)RV_NEON_SCRATCH_OFF + disp));
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, voff_d + disp));
		}
		if (h->length == 8)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
	}
	invalidate_v_out(e, d);
	e->fflags_pending = true;
	e->scalar_fp_pending = true;
	e->loop_has_scalar_fp = true;
}

static bool emit_scalar_neon_bitwise(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_d = rv_v_vec_offset(d);
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	unsigned chunks = h->length == 16 ? 2u : 1u;

	switch (h->id) {
	case C64_H_VAND:
	case C64_H_VORR:
	case C64_H_VEOR:
	case C64_H_VBIC:
		flush_v_in(e, n);
		flush_v_in(e, m);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			if (h->id == C64_H_VORR && !(h->word & (1u << 22)) && n == m) {
				/* Plain MOV Vd, Vn. */
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
				continue;
			}
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_m + off));
			if (h->id == C64_H_VAND)
				rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
			else if (h->id == C64_H_VORR) {
				if (h->word & (1u << 22)) {
					if (rv_has(e, C64_ZBB))
						rv_put(e, rv_scalar(RV_ORN, R_T0, R_T0, R_T1));
					else {
						rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
						rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
					}
				} else {
					rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				}
			} else if (h->id == C64_H_VEOR)
				rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
			else
				emit_andn(e, R_T0, R_T0, R_T1);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_VNOT:
		flush_v_in(e, n);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, -1));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_ORR_IMM:
	case C64_H_BIC_IMM:
	case C64_H_BIC_WORD: {
		bool set = h->id == C64_H_ORR_IMM;
		uint64_t pat = c64_modified_immediate(h->word, h->size);
		if (h->size == 2)
			pat |= pat << 16;
		pat |= pat << 32;
		flush_v_in(e, d);
		rv_li(e, R_T1, set ? pat : ~pat);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_d + off));
			rv_alu(e, R_T0, set ? 6u : 7u, R_T0, R_T1, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_BIT:
	case C64_H_BIF:
	case C64_H_BSL:
		flush_v_in(e, n);
		flush_v_in(e, m);
		flush_v_in(e, d);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			rv_put(e, rv_i(RV_LOAD, R_A2, 3, rv_ctx(e), voff_d + off));
			if (h->id == C64_H_BSL) {
				/* ((n ^ m) & d) ^ m */
				rv_alu(e, R_T0, 4, R_A0, R_A1, 0);
				rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
				rv_alu(e, R_T0, 4, R_T0, R_A1, 0);
			} else if (h->id == C64_H_BIT) {
				/* ((n ^ d) & m) ^ d */
				rv_alu(e, R_T0, 4, R_A0, R_A2, 0);
				rv_alu(e, R_T0, 7, R_T0, R_A1, 0);
				rv_alu(e, R_T0, 4, R_T0, R_A2, 0);
			} else {
				/* ((d ^ n) & m) ^ n */
				rv_alu(e, R_T0, 4, R_A2, R_A0, 0);
				rv_alu(e, R_T0, 7, R_T0, R_A1, 0);
				rv_alu(e, R_T0, 4, R_T0, R_A0, 0);
			}
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_VFP_SIGN: {
		flush_v_in(e, n);
		uint64_t sign_mask = h->size == 8 ? UINT64_C(0x8000000000000000)
											: UINT64_C(0x8000000080000000);
		bool is_neg = (h->word & (1u << 29)) != 0;
		rv_li(e, R_T1, is_neg ? sign_mask : ~sign_mask);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			rv_alu(e, R_T0, is_neg ? 4u : 7u, R_T0, R_T1, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}
	default:
		return false;
	}
}

static bool emit_scalar_neon_move_perm(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_d = rv_v_vec_offset(d);
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	unsigned chunks = h->length == 16 ? 2u : 1u;

	switch (h->id) {
	case C64_H_MOVI_BYTE:
	case C64_H_MOVI_H:
	case C64_H_MOVI_WORD:
	case C64_H_MOVI_D: {
		uint64_t val = 0;
		if (h->id == C64_H_MOVI_BYTE) {
			val = (uint64_t)c64_modified_immediate(h->word, 1) * UINT64_C(0x0101010101010101);
		} else if (h->id == C64_H_MOVI_H) {
			uint16_t v = (uint16_t)c64_modified_immediate(h->word, 2);
			if (h->word & (1u << 29))
				v = (uint16_t)~v;
			val = (uint64_t)v * UINT64_C(0x0001000100010001);
		} else if (h->id == C64_H_MOVI_WORD) {
			uint32_t v = c64_modified_immediate(h->word, 4);
			if (h->word & (1u << 29))
				v = ~v;
			val = (uint64_t)v | ((uint64_t)v << 32);
		} else {
			uint32_t imm = c64_modified_immediate(h->word, 1);
			for (unsigned k = 0; k < 8; ++k)
				if (imm & (1u << k))
					val |= UINT64_C(255) << (8u * k);
		}
		if (val == 0) {
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		} else {
			rv_li(e, R_T0, val);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), chunks == 2 ? R_T0 : 0u, voff_d + 8));
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_DUP_SCALAR: {
		flush_v_in(e, n);
		unsigned f3 = h->size == 8 ? 3u : h->size == 4 ? 6u : h->size == 2 ? 5u : 4u;
		rv_put(e, rv_i(RV_LOAD, R_T0, f3, rv_ctx(e), voff_n + (int)(h->lane_index * h->size)));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_DUP_ELEMENT: {
		flush_v_in(e, n);
		unsigned f3 = h->size == 8 ? 3u : h->size == 4 ? 6u : h->size == 2 ? 5u : 4u;
		rv_put(e, rv_i(RV_LOAD, R_T0, f3, rv_ctx(e), voff_n + (int)(h->lane_index * h->size)));
		if (h->size == 1) {
			rv_shift_i(e, R_T1, R_T0, 8, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			rv_shift_i(e, R_T1, R_T0, 16, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			rv_shift_i(e, R_T1, R_T0, 32, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		} else if (h->size == 2) {
			rv_shift_i(e, R_T1, R_T0, 16, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			rv_shift_i(e, R_T1, R_T0, 32, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		} else if (h->size == 4) {
			rv_shift_i(e, R_T1, R_T0, 32, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), chunks == 2 ? R_T0 : 0u, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_UMOV: {
		flush_v_in(e, n);
		bool sign = !(h->word & (1u << 12));
		unsigned f3 = sign ? (h->size == 4 ? 2u : h->size == 2 ? 1u : 0u)
							: (h->size == 8 ? 3u : h->size == 4 ? 6u : h->size == 2 ? 5u : 4u);
		rv_put(e, rv_i(RV_LOAD, R_T0, f3, rv_ctx(e), voff_n + (int)(h->lane_index * h->size)));
		if (sign && h->length == 8)
			rv_extend(e, R_T0, R_T0, 32, false);
		if (d < 31)
			rv_v_write_gpr(e, d, R_T0);
		return true;
	}

	case C64_H_USHR_D:
		flush_v_in(e, n);
		if (h->shift == 64) {
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d));
		} else {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
			rv_shift_i(e, R_T0, R_T0, h->shift, C64_SHIFT_LSR);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_REV32:
	case C64_H_REV64: {
		flush_v_in(e, n);
		if (h->size == 2)
			rv_li(e, R_A3, UINT64_C(0x0000ffff0000ffff));
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			if (h->id == C64_H_REV32) {
				if (h->size == 1) {
					emit_rev8(e, R_T0, R_T0);
					emit_ror32_64(e, R_T0, R_T0);
				} else {
					emit_swap16_in_32(e, R_T0, R_T0, R_A3);
				}
			} else {
				if (h->size == 1) {
					emit_rev8(e, R_T0, R_T0);
				} else if (h->size == 2) {
					emit_ror32_64(e, R_T0, R_T0);
					emit_swap16_in_32(e, R_T0, R_T0, R_A3);
				} else {
					emit_ror32_64(e, R_T0, R_T0);
				}
			}
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_EXT: {
		flush_v_in(e, n);
		flush_v_in(e, m);
		unsigned idx = (h->word >> 11) & 15u;
		if (h->length == 8) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
			if (idx == 0) {
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			} else {
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m));
				rv_shift_i(e, R_T0, R_A0, idx * 8u, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_A1, (8u - idx) * 8u, C64_SHIFT_LSL);
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
			}
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		} else {
			/* Load all needed halves before writing ctx->v[d] so d==n/d==m is safe. */
			if (idx == 0) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_n + 8));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
			} else if (idx == 8) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + 8));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
			} else if (idx < 8) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_n + 8));
				rv_put(e, rv_i(RV_LOAD, R_A2, 3, rv_ctx(e), voff_m));
				rv_shift_i(e, R_T0, R_A0, idx * 8u, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_A1, (8u - idx) * 8u, C64_SHIFT_LSL);
				rv_alu(e, R_A3, 6, R_T0, R_T1, 0);
				rv_shift_i(e, R_T0, R_A1, idx * 8u, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_A2, (8u - idx) * 8u, C64_SHIFT_LSL);
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A3, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + 8));
			} else {
				unsigned s = idx - 8u;
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + 8));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m));
				rv_put(e, rv_i(RV_LOAD, R_A2, 3, rv_ctx(e), voff_m + 8));
				rv_shift_i(e, R_T0, R_A0, s * 8u, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_A1, (8u - s) * 8u, C64_SHIFT_LSL);
				rv_alu(e, R_A3, 6, R_T0, R_T1, 0);
				rv_shift_i(e, R_T0, R_A1, s * 8u, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_A2, (8u - s) * 8u, C64_SHIFT_LSL);
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A3, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + 8));
			}
		}
		invalidate_v_out(e, d);
		return true;
	}
	default:
		return false;
	}
}

static bool emit_scalar_neon_arith(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_d = rv_v_vec_offset(d);
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	unsigned chunks = h->length == 16 ? 2u : 1u;

	switch (h->id) {
	case C64_H_VADD:
	case C64_H_VSUB: {
		bool sub = h->id == C64_H_VSUB;
		flush_v_in(e, n);
		flush_v_in(e, m);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			if (h->size == 8)
				rv_alu(e, R_A0, 0, R_A0, R_A1, sub ? 32u : 0u);
			else
				emit_addsub32_pair(e, R_A0, R_A0, R_A1, sub);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VMUL:
		flush_v_in(e, n);
		flush_v_in(e, m);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			emit_mul32_pair(e, R_A0, R_A0, R_A1);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_ADDP: {
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (chunks == 1) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n));
			rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_n + 4));
			rv_alu(e, R_A0, 0, R_A0, R_A1, 0);
			rv_shift_i(e, R_A0, R_A0, 32, C64_SHIFT_LSL);
			rv_shift_i(e, R_A0, R_A0, 32, C64_SHIFT_LSR);
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), voff_m));
			rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), voff_m + 4));
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
			rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		} else {
			/* Load all 4 64-bit halves first so d==n or d==m is alias-safe. */
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_n + 8));
			rv_put(e, rv_i(RV_LOAD, R_A2, 3, rv_ctx(e), voff_m));
			rv_put(e, rv_i(RV_LOAD, R_A3, 3, rv_ctx(e), voff_m + 8));
			/* lo = sum32(n.lo) | (sum32(n.hi) << 32) */
			rv_shift_i(e, R_T0, R_A0, 32, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A0, R_T0, 0);
			rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
			rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
			rv_shift_i(e, R_T1, R_A1, 32, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 0, R_A1, R_T1, 0);
			rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
			/* hi = sum32(m.lo) | (sum32(m.hi) << 32) */
			rv_shift_i(e, R_T0, R_A2, 32, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A2, R_T0, 0);
			rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
			rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
			rv_shift_i(e, R_T1, R_A3, 32, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 0, R_A3, R_T1, 0);
			rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
			rv_alu(e, R_A1, 6, R_T0, R_T1, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_ADDP_SCALAR:
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_n + 8));
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_ADDV:
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), voff_n + 4));
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		if (chunks == 2) {
			rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), voff_n + 8));
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), voff_n + 12));
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		}
		rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSL);
		rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_UMAXV:
	case C64_H_UMINV: {
		bool is_max = h->id == C64_H_UMAXV;
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_n + 4));
		emit_uminmax32(e, R_A0, R_A0, R_A1, is_max);
		if (chunks == 2) {
			rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_n + 8));
			rv_put(e, rv_i(RV_LOAD, R_A2, 6, rv_ctx(e), voff_n + 12));
			emit_uminmax32(e, R_A1, R_A1, R_A2, is_max);
			emit_uminmax32(e, R_A0, R_A0, R_A1, is_max);
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_UQADD_SUB: {
		/* Verified unsigned vector UQSUB .4H / .8H (bit29=1, bit13=1, bit28=0). */
		flush_v_in(e, n);
		flush_v_in(e, m);
		rv_li(e, R_A2, UINT64_C(0x0000ffff0000ffff));
		rv_li(e, R_A3, UINT64_C(0x0001000000010000));
		rv_addi(e, R_A4, 0, 0);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			emit_uqsub16_chunk(e, R_A0, R_A1, R_A0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		uint32_t no_sat = rv_edge(e, rv_b(0, R_A4, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
		rv_li(e, R_T1, UINT64_C(1) << 27);
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		rv_bind(e, no_sat, rv_offset(e));
		invalidate_v_out(e, d);
		return true;
	}
	default:
		return false;
	}
}

void rv_v_scalar_neon_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (emit_scalar_neon_bitwise(e, h) || emit_scalar_neon_move_perm(e, h) ||
		rv_v_scalar_neon_ext_emit(e, h) || rv_v_scalar_neon_fp_ext_emit(e, h, i) ||
		emit_scalar_neon_arith(e, h))
		return;
	if (h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS) {
		emit_scalar_neon_fp(e, h, i);
		return;
	}
	e->status = C64_ERR_FORMAT;
}
