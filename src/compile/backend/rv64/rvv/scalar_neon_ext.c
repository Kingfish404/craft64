#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"

/* Extended scalarized RV64GC/Zbb NEON lowering for C64_RVV == 0.
	Covers high-frequency integer permutes, shifts, widening/narrowing,
	8/16-bit arithmetic, min/max, comparisons, popcount, and vector FP ops. */


static void flush_v_in(rv_emitter *e, unsigned q) {
	rv_v_flush_scalar_one(e, q);
}

static void invalidate_v_out(rv_emitter *e, unsigned d) {
	e->f_loaded &= ~rv_v_bit(d);
	e->f_dirty &= ~rv_v_bit(d);
}

static unsigned load_f3(unsigned size, bool sign) {
	if (size == 8)
		return 3u;
	if (size == 4)
		return sign ? 2u : 6u;
	if (size == 2)
		return sign ? 1u : 5u;
	return sign ? 0u : 4u;
}

static unsigned store_f3(unsigned size) {
	return size == 8 ? 3u : size == 4 ? 2u : size == 2 ? 1u : 0u;
}

/* Replicate low 8/16/32/64-bit value in reg across all 64 bits of reg. */
static void emit_replicate_64(rv_emitter *e, unsigned reg, unsigned size) {
	if (size == 1) {
		rv_put(e, rv_i(RV_IMM, reg, 7, reg, 0xff));
		rv_shift_i(e, R_T1, reg, 8, C64_SHIFT_LSL);
		rv_alu(e, reg, 6, reg, R_T1, 0);
		rv_shift_i(e, R_T1, reg, 16, C64_SHIFT_LSL);
		rv_alu(e, reg, 6, reg, R_T1, 0);
		rv_shift_i(e, R_T1, reg, 32, C64_SHIFT_LSL);
		rv_alu(e, reg, 6, reg, R_T1, 0);
	} else if (size == 2) {
		rv_shift_i(e, reg, reg, 48, C64_SHIFT_LSL);
		rv_shift_i(e, reg, reg, 48, C64_SHIFT_LSR);
		rv_shift_i(e, R_T1, reg, 16, C64_SHIFT_LSL);
		rv_alu(e, reg, 6, reg, R_T1, 0);
		rv_shift_i(e, R_T1, reg, 32, C64_SHIFT_LSL);
		rv_alu(e, reg, 6, reg, R_T1, 0);
	} else if (size == 4) {
		rv_shift_i(e, reg, reg, 32, C64_SHIFT_LSL);
		rv_shift_i(e, R_T1, reg, 32, C64_SHIFT_LSR);
		rv_alu(e, reg, 6, reg, R_T1, 0);
	}
}

/* Pack even (odd=false) or odd (odd=true) 8-bit or 16-bit lanes from 64-bit
	src into the low 32 bits of dst. Clobbers R_T0, R_T1. */
static void emit_uzp_half(rv_emitter *e, unsigned dst, unsigned src, unsigned size, bool odd,
						unsigned mask1, unsigned mask2) {
	if (odd)
		rv_shift_i(e, R_T0, src, size * 8u, C64_SHIFT_LSR);
	else
		rv_move(e, R_T0, src);
	if (size == 1) {
		rv_alu(e, R_T0, 7, R_T0, mask1, 0); /* 0x00ff00ff00ff00ff */
		rv_shift_i(e, R_T1, R_T0, 8, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		rv_alu(e, R_T0, 7, R_T0, mask2, 0); /* 0x0000ffff0000ffff */
		rv_shift_i(e, R_T1, R_T0, 16, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	} else {
		rv_alu(e, R_T0, 7, R_T0, mask2, 0); /* 0x0000ffff0000ffff */
		rv_shift_i(e, R_T1, R_T0, 16, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	}
	rv_shift_i(e, dst, R_T0, 32, C64_SHIFT_LSL);
	rv_shift_i(e, dst, dst, 32, C64_SHIFT_LSR);
}

/* Interleave low 32 bits of a and b at 8-bit or 16-bit granularity into 64-bit dst. */
static void emit_zip_pair(rv_emitter *e, unsigned dst, unsigned a, unsigned b, unsigned size,
						unsigned mask1, unsigned mask2) {
	/* Spread a into even slots in R_T2, b into even slots in R_T0, combine. */
	rv_shift_i(e, R_T2, a, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T2, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T1, R_T2, 16, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
	rv_alu(e, R_T2, 7, R_T2, mask2, 0); /* 0x0000ffff0000ffff */
	if (size == 1) {
		rv_shift_i(e, R_T1, R_T2, 8, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
		rv_alu(e, R_T2, 7, R_T2, mask1, 0); /* 0x00ff00ff00ff00ff */
	}
	rv_shift_i(e, R_T0, b, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T0, R_T0, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T1, R_T0, 16, C64_SHIFT_LSL);
	rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	rv_alu(e, R_T0, 7, R_T0, mask2, 0);
	if (size == 1) {
		rv_shift_i(e, R_T1, R_T0, 8, C64_SHIFT_LSL);
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		rv_alu(e, R_T0, 7, R_T0, mask1, 0);
	}
	rv_shift_i(e, R_T0, R_T0, size * 8u, C64_SHIFT_LSL);
	rv_alu(e, dst, 6, R_T2, R_T0, 0);
}

static bool emit_scalar_neon_perm_ext(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_d = rv_v_vec_offset(d);
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	unsigned chunks = h->length == 16 ? 2u : 1u;

	switch (h->id) {
	case C64_H_DUP: {
		unsigned src = rv_v_gpr(e, n, R_T0, false);
		rv_move(e, R_T0, src);
		emit_replicate_64(e, R_T0, h->size);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), chunks == 2 ? R_T0 : 0u, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VFIMM_S:
	case C64_H_VFIMM_D: {
		unsigned imm = c64_modified_immediate(h->word, 1);
		bool dbl = h->id == C64_H_VFIMM_D;
		unsigned exp = (imm & 64u) ? (dbl ? 1020u : 124u) : (dbl ? 1024u : 128u);
		unsigned frac = dbl ? 52u : 23u;
		uint64_t sbit = dbl ? (UINT64_C(1) << 63) : (UINT64_C(1) << 31);
		uint64_t lane = ((imm & 128u) ? sbit : 0) |
						((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
						((uint64_t)(imm & 15u) << (frac - 4));
		uint64_t val = dbl ? lane : (lane | (lane << 32));
		rv_li(e, R_T0, val);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), chunks == 2 ? R_T0 : 0u, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_REV16:
		flush_v_in(e, n);
		rv_li(e, R_A3, UINT64_C(0x00ff00ff00ff00ff));
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			rv_shift_i(e, R_T1, R_T0, 8, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 7, R_T1, R_A3, 0);
			rv_alu(e, R_T0, 7, R_T0, R_A3, 0);
			rv_shift_i(e, R_T0, R_T0, 8, C64_SHIFT_LSL);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_UZP1:
	case C64_H_UZP2: {
		bool odd = h->id == C64_H_UZP2;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (h->size == 8) {
			int off = odd ? 8 : 0;
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
		} else if (h->size == 4) {
			int lane_off = odd ? 4 : 0;
			if (chunks == 1) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n + lane_off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_m + lane_off));
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			} else {
				rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n + lane_off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_n + 8 + lane_off));
				rv_put(e, rv_i(RV_LOAD, R_A2, 6, rv_ctx(e), voff_m + lane_off));
				rv_put(e, rv_i(RV_LOAD, R_A3, 6, rv_ctx(e), voff_m + 8 + lane_off));
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0);
				rv_shift_i(e, R_A3, R_A3, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A2, 6, R_A2, R_A3, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A2, voff_d + 8));
			}
		} else {
			if (h->size == 1)
				rv_li(e, R_A3, UINT64_C(0x00ff00ff00ff00ff));
			rv_li(e, R_A4, UINT64_C(0x0000ffff0000ffff));
			if (chunks == 1) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m));
				emit_uzp_half(e, R_A0, R_A0, h->size, odd, R_A3, R_A4);
				emit_uzp_half(e, R_A1, R_A1, h->size, odd, R_A3, R_A4);
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			} else {
				/* Stage all inputs before storing ctx->v[d] for full alias safety. */
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_n + 8));
				emit_uzp_half(e, R_A0, R_A0, h->size, odd, R_A3, R_A4);
				emit_uzp_half(e, R_A1, R_A1, h->size, odd, R_A3, R_A4);
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A2, 6, R_A0, R_A1, 0); /* d.lo */
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_m));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + 8));
				emit_uzp_half(e, R_A0, R_A0, h->size, odd, R_A3, R_A4);
				emit_uzp_half(e, R_A1, R_A1, h->size, odd, R_A3, R_A4);
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0); /* d.hi */
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A2, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + 8));
			}
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_ZIP1:
	case C64_H_ZIP2: {
		bool hi = h->id == C64_H_ZIP2;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (h->size == 8) {
			int off = hi ? 8 : 0;
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
		} else if (h->size == 4) {
			if (chunks == 1) {
				int off = hi ? 4 : 0;
				rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n + off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_m + off));
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			} else {
				int off = hi ? 8 : 0;
				rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n + off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_m + off));
				rv_put(e, rv_i(RV_LOAD, R_A2, 6, rv_ctx(e), voff_n + off + 4));
				rv_put(e, rv_i(RV_LOAD, R_A3, 6, rv_ctx(e), voff_m + off + 4));
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 6, R_A0, R_A1, 0);
				rv_shift_i(e, R_A3, R_A3, 32, C64_SHIFT_LSL);
				rv_alu(e, R_A2, 6, R_A2, R_A3, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A2, voff_d + 8));
			}
		} else {
			if (h->size == 1)
				rv_li(e, R_A3, UINT64_C(0x00ff00ff00ff00ff));
			rv_li(e, R_A4, UINT64_C(0x0000ffff0000ffff));
			if (chunks == 1) {
				int off = hi ? 4 : 0;
				rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), voff_n + off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 6, rv_ctx(e), voff_m + off));
				emit_zip_pair(e, R_A0, R_A0, R_A1, h->size, R_A3, R_A4);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			} else {
				int off = hi ? 8 : 0;
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
				emit_zip_pair(e, R_A2, R_A0, R_A1, h->size, R_A3, R_A4);
				rv_shift_i(e, R_A0, R_A0, 32, C64_SHIFT_LSR);
				rv_shift_i(e, R_A1, R_A1, 32, C64_SHIFT_LSR);
				emit_zip_pair(e, R_A0, R_A0, R_A1, h->size, R_A3, R_A4);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A2, voff_d));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + 8));
			}
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_TRN1:
	case C64_H_TRN2: {
		bool odd = h->id == C64_H_TRN2;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (h->size == 8) {
			int off = odd ? 8 : 0;
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, voff_d + 8));
		} else {
			uint64_t even_mask = h->size == 1 ? UINT64_C(0x00ff00ff00ff00ff)
								: h->size == 2 ? UINT64_C(0x0000ffff0000ffff)
												: UINT64_C(0x00000000ffffffff);
			rv_li(e, R_A3, even_mask);
			unsigned shift = h->size * 8u;
			for (unsigned c = 0; c < chunks; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
				if (!odd) {
					rv_alu(e, R_T0, 7, R_A0, R_A3, 0);
					rv_alu(e, R_T1, 7, R_A1, R_A3, 0);
					rv_shift_i(e, R_T1, R_T1, shift, C64_SHIFT_LSL);
				} else {
					rv_shift_i(e, R_T0, R_A0, shift, C64_SHIFT_LSR);
					rv_alu(e, R_T0, 7, R_T0, R_A3, 0);
					rv_shift_i(e, R_T1, R_A1, shift, C64_SHIFT_LSR);
					rv_alu(e, R_T1, 7, R_T1, R_A3, 0);
					rv_shift_i(e, R_T1, R_T1, shift, C64_SHIFT_LSL);
				}
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
			}
			if (chunks == 1)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_ADD_D:
	case C64_H_SUB_D:
		flush_v_in(e, n);
		flush_v_in(e, m);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_m));
		rv_alu(e, R_T0, 0, R_T0, R_T1, h->id == C64_H_SUB_D ? 32u : 0u);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_SHL_D:
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		if (h->shift)
			rv_shift_i(e, R_T0, R_T0, h->shift, C64_SHIFT_LSL);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_VNEG_D:
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_alu(e, R_T0, 0, 0, R_T0, 32u);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_VABS_D:
		flush_v_in(e, n);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_shift_i(e, R_T1, R_T0, 63, C64_SHIFT_ASR);
		rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 32u);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_CMGT_D:
	case C64_H_CMEQ_D:
	case C64_H_CMGE_D:
	case C64_H_CMHI_D:
	case C64_H_CMHS_D:
	case C64_H_CMTST_D:
		flush_v_in(e, n);
		flush_v_in(e, m);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_m));
		switch (h->id) {
		case C64_H_CMGT_D:
			rv_alu(e, R_A0, 2, R_T1, R_T0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMGE_D:
			rv_alu(e, R_A0, 2, R_T0, R_T1, 0);
			rv_addi(e, R_A0, R_A0, -1);
			break;
		case C64_H_CMHI_D:
			rv_alu(e, R_A0, 3, R_T1, R_T0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMHS_D:
			rv_alu(e, R_A0, 3, R_T0, R_T1, 0);
			rv_addi(e, R_A0, R_A0, -1);
			break;
		case C64_H_CMEQ_D:
			rv_alu(e, R_A0, 4, R_T0, R_T1, 0);
			rv_put(e, rv_i(RV_IMM, R_A0, 3, R_A0, 1));
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMTST_D:
			rv_alu(e, R_A0, 7, R_T0, R_T1, 0);
			rv_alu(e, R_A0, 3, 0, R_A0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		default: break;
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_SLI_D: {
		bool left = (h->word & (1u << 12)) != 0;
		unsigned shift = h->shift;
		flush_v_in(e, n);
		flush_v_in(e, d);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_d));
		if (left) {
			if (shift) {
				rv_shift_i(e, R_T0, R_T0, shift, C64_SHIFT_LSL);
				rv_li(e, R_A0, (UINT64_C(1) << shift) - 1u);
				rv_alu(e, R_T1, 7, R_T1, R_A0, 0);
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			}
		} else if (shift >= 64) {
			rv_alu(e, R_T0, 0, R_T1, 0, 0);
		} else {
			rv_shift_i(e, R_T0, R_T0, shift, C64_SHIFT_LSR);
			rv_li(e, R_A0, ~((UINT64_C(1) << (64u - shift)) - 1u));
			rv_alu(e, R_T1, 7, R_T1, R_A0, 0);
			rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	default:
		return false;
	}
}

/* Branchless SWAR 8x8b or 4x16b add/sub on 64-bit chunks.
	R_A2 = low_mask (0x7f7f... / 0x7fff...), R_A3 = sign_mask (~low_mask). */
static void emit_swar_addsub(rv_emitter *e, unsigned dst, unsigned a, unsigned b, bool sub) {
	if (!sub) {
		rv_alu(e, R_T0, 7, a, R_A2, 0);
		rv_alu(e, R_T1, 7, b, R_A2, 0);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_alu(e, R_T1, 4, a, b, 0);
		rv_alu(e, R_T1, 7, R_T1, R_A3, 0);
		rv_alu(e, dst, 4, R_T0, R_T1, 0);
	} else {
		rv_alu(e, R_T0, 6, a, R_A3, 0);
		rv_alu(e, R_T1, 7, b, R_A2, 0);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 32);
		rv_put(e, rv_i(RV_IMM, R_T1, 4, b, -1));
		rv_alu(e, R_T1, 4, a, R_T1, 0);
		rv_alu(e, R_T1, 7, R_T1, R_A3, 0);
		rv_alu(e, dst, 4, R_T0, R_T1, 0);
	}
}

static void emit_lane_minmax(rv_emitter *e, unsigned dst, unsigned a, unsigned b, bool is_max,
							bool unsign) {
	if (rv_has(e, C64_ZBB)) {
		rv_scalar_op op = unsign ? (is_max ? RV_MAXU : RV_MINU) : (is_max ? RV_MAX : RV_MIN);
		rv_put(e, rv_scalar(op, dst, a, b));
		return;
	}
	unsigned f3 = unsign ? (is_max ? 7u : 6u) : (is_max ? 5u : 4u);
	if (dst == b && dst != a) {
		uint32_t take_a = rv_edge(e, rv_b(f3, a, b, 0));
		uint32_t done = rv_edge(e, rv_j(0, 0));
		rv_bind(e, take_a, rv_offset(e));
		rv_move(e, dst, a);
		rv_bind(e, done, rv_offset(e));
		return;
	}
	rv_move(e, dst, a);
	uint32_t keep = rv_edge(e, rv_b(f3, a, b, 0));
	rv_move(e, dst, b);
	rv_bind(e, keep, rv_offset(e));
}

static uint64_t lane_shift_mask(unsigned size, unsigned shift, bool left) {
	unsigned bits = size * 8u;
	uint64_t lane_full = bits == 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
	uint64_t lane_m = left ? ((lane_full << shift) & lane_full) : (lane_full >> shift);
	uint64_t m = 0;
	for (unsigned k = 0; k < 64u / bits; ++k)
		m |= lane_m << (k * bits);
	return m;
}

static bool emit_scalar_neon_int_ext(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	int voff_d = rv_v_vec_offset(d);
	int voff_n = rv_v_vec_offset(n);
	int voff_m = rv_v_vec_offset(m);
	unsigned chunks = h->length == 16 ? 2u : 1u;

	switch (h->id) {
	case C64_H_VADD:
	case C64_H_VSUB: {
		if (h->size != 1 && h->size != 2)
			return false;
		bool sub = h->id == C64_H_VSUB;
		flush_v_in(e, n);
		flush_v_in(e, m);
		uint64_t low_m = h->size == 1 ? UINT64_C(0x7f7f7f7f7f7f7f7f) : UINT64_C(0x7fff7fff7fff7fff);
		rv_li(e, R_A2, low_m);
		rv_li(e, R_A3, ~low_m);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), voff_n + off));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_m + off));
			emit_swar_addsub(e, R_A0, R_A0, R_A1, sub);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VNEG:
	case C64_H_VABS: {
		bool is_abs = h->id == C64_H_VABS;
		flush_v_in(e, n);
		if (!is_abs && (h->size == 1 || h->size == 2)) {
			uint64_t low_m = h->size == 1 ? UINT64_C(0x7f7f7f7f7f7f7f7f) : UINT64_C(0x7fff7fff7fff7fff);
			rv_li(e, R_A2, low_m);
			rv_li(e, R_A3, ~low_m);
			for (unsigned c = 0; c < chunks; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_A1, 3, rv_ctx(e), voff_n + off));
				emit_swar_addsub(e, R_A0, 0, R_A1, true);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d + off));
			}
		} else {
			unsigned lanes = h->length / h->size;
			unsigned lf3 = load_f3(h->size, true);
			unsigned sf3 = store_f3(h->size);
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
				rv_alu(e, R_T1, 0, 0, R_T0, 32); /* -x */
				if (is_abs)
					emit_lane_minmax(e, R_T1, R_T0, R_T1, true, false);
				rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T1, (int)RV_NEON_SCRATCH_OFF + loff));
			}
			for (unsigned c = 0; c < chunks; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
			}
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VMUL:
	case C64_H_VMLA:
	case C64_H_VMLS: {
		if (h->id == C64_H_VMUL && h->size == 4)
			return false; /* Handled by scalar_neon.c */
		bool acc = h->id != C64_H_VMUL;
		bool sub = h->id == C64_H_VMLS;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (acc)
			flush_v_in(e, d);
		unsigned lanes = h->length / h->size;
		unsigned lf3 = load_f3(h->size, false);
		unsigned sf3 = store_f3(h->size);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
			rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_m + loff));
			rv_put(e, rv_r(RV_OP, R_T0, 0, R_T0, R_T1, 1)); /* mul */
			if (acc) {
				rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_d + loff));
				rv_alu(e, R_T0, 0, R_T1, R_T0, sub ? 32u : 0u);
			}
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_CNT:
		flush_v_in(e, n);
		rv_li(e, R_A1, UINT64_C(0x5555555555555555));
		rv_li(e, R_A2, UINT64_C(0x3333333333333333));
		rv_li(e, R_A3, UINT64_C(0x0f0f0f0f0f0f0f0f));
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			rv_shift_i(e, R_T1, R_T0, 1, C64_SHIFT_LSR);
			rv_alu(e, R_T1, 7, R_T1, R_A1, 0);
			rv_alu(e, R_T0, 0, R_T0, R_T1, 32);
			rv_shift_i(e, R_T1, R_T0, 2, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
			rv_alu(e, R_T1, 7, R_T1, R_A2, 0);
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
			rv_shift_i(e, R_T1, R_T0, 4, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
			rv_alu(e, R_T0, 7, R_T0, R_A3, 0);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;

	case C64_H_ADDV: {
		if (h->size != 1 && h->size != 2)
			return false;
		flush_v_in(e, n);
		uint64_t mask = h->size == 1 ? UINT64_C(0x00ff00ff00ff00ff) : UINT64_C(0x0000ffff0000ffff);
		unsigned step = h->size * 8u;
		rv_li(e, R_A2, mask);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n));
		rv_shift_i(e, R_T1, R_T0, step, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
		rv_alu(e, R_T1, 7, R_T1, R_A2, 0);
		rv_alu(e, R_A0, 0, R_T0, R_T1, 0);
		if (chunks == 2) {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + 8));
			rv_shift_i(e, R_T1, R_T0, step, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
			rv_alu(e, R_T1, 7, R_T1, R_A2, 0);
			rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
		}
		rv_shift_i(e, R_T1, R_A0, 32, C64_SHIFT_LSR);
		rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
		if (h->size == 1) {
			rv_shift_i(e, R_T1, R_A0, 16, C64_SHIFT_LSR);
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 0xff));
		} else {
			rv_shift_i(e, R_A0, R_A0, 48, C64_SHIFT_LSL);
			rv_shift_i(e, R_A0, R_A0, 48, C64_SHIFT_LSR);
		}
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SMIN:
	case C64_H_SMAX:
	case C64_H_UMIN:
	case C64_H_UMAX: {
		bool is_max = h->id == C64_H_SMAX || h->id == C64_H_UMAX;
		bool unsign = h->id == C64_H_UMIN || h->id == C64_H_UMAX;
		flush_v_in(e, n);
		flush_v_in(e, m);
		unsigned lanes = h->length / h->size;
		unsigned lf3 = load_f3(h->size, !unsign);
		unsigned sf3 = store_f3(h->size);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
			rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_m + loff));
			emit_lane_minmax(e, R_T0, R_T0, R_T1, is_max, unsign);
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SLI: {
		bool left = (h->word & (1u << 12)) != 0;
		unsigned bits = h->size * 8u;
		unsigned shift = h->shift;
		flush_v_in(e, n);
		flush_v_in(e, d);
		if (!left && shift >= bits) {
			if (chunks == 1)
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		uint64_t src_mask = (left && shift == 0) ? UINT64_MAX : lane_shift_mask(h->size, shift, left);
		uint64_t dst_keep = ~src_mask;
		if (src_mask != UINT64_MAX)
			rv_li(e, R_A2, src_mask);
		if (dst_keep)
			rv_li(e, R_A3, dst_keep);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			if (shift) {
				rv_shift_i(e, R_T0, R_T0, shift, left ? C64_SHIFT_LSL : C64_SHIFT_LSR);
				if (src_mask != UINT64_MAX)
					rv_alu(e, R_T0, 7, R_T0, R_A2, 0);
			}
			if (dst_keep) {
				rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), voff_d + off));
				rv_alu(e, R_T1, 7, R_T1, R_A3, 0);
				rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
			}
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SHL:
	case C64_H_USHR: {
		bool left = h->id == C64_H_SHL;
		flush_v_in(e, n);
		unsigned bits = h->size * 8u;
		if (!left && h->shift >= bits) {
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
			invalidate_v_out(e, d);
			return true;
		}
		uint64_t mask = (h->size < 8 && h->shift) ? lane_shift_mask(h->size, h->shift, left) : 0;
		if (mask)
			rv_li(e, R_A3, mask);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
			if (h->shift) {
				rv_shift_i(e, R_T0, R_T0, h->shift, left ? C64_SHIFT_LSL : C64_SHIFT_LSR);
				if (mask)
					rv_alu(e, R_T0, 7, R_T0, R_A3, 0);
			}
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SSHR: {
		flush_v_in(e, n);
		unsigned bits = h->size * 8u;
		unsigned s = h->shift >= bits ? (bits - 1u) : h->shift;
		if (h->size == 8) {
			for (unsigned c = 0; c < chunks; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff_n + off));
				rv_shift_i(e, R_T0, R_T0, s, C64_SHIFT_ASR);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
			}
		} else {
			unsigned lanes = h->length / h->size;
			unsigned lf3 = load_f3(h->size, true);
			unsigned sf3 = store_f3(h->size);
			for (unsigned k = 0; k < lanes; ++k) {
				int loff = (int)(k * h->size);
				rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
				rv_shift_i(e, R_T0, R_T0, s, C64_SHIFT_ASR);
				rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
			}
			for (unsigned c = 0; c < chunks; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
			}
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SSHLL:
	case C64_H_USHLL:
	case C64_H_SHLL: {
		flush_v_in(e, n);
		unsigned width = h->size;
		unsigned count = 8u / width;
		int src_base = voff_n + (h->length == 16 ? 8 : 0);
		bool sign = h->id == C64_H_SSHLL;
		unsigned shift = h->id == C64_H_SHLL ? width * 8u : h->shift;
		unsigned lf3 = load_f3(width, sign);
		unsigned sf3 = store_f3(width * 2u);
		for (unsigned k = 0; k < count; ++k) {
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), src_base + (int)(k * width)));
			if (shift)
				rv_shift_i(e, R_T0, R_T0, shift, C64_SHIFT_LSL);
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + (int)(k * width * 2u)));
		}
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + 8));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_UADDW:
	case C64_H_UADDL:
	case C64_H_SSUBL:
	case C64_H_SMULL:
	case C64_H_UMULL:
	case C64_H_UMLAL: {
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (h->id == C64_H_UMLAL)
			flush_v_in(e, d);
		unsigned width = h->size;
		unsigned count = 8u / width;
		int half_off = h->length == 16 ? 8 : 0;
		bool unsign = h->id == C64_H_UMULL || (h->id != C64_H_SMULL && (h->word & (1u << 29)) != 0);
		bool sub = h->id == C64_H_SSUBL ||
					((h->id == C64_H_UADDW || h->id == C64_H_UMLAL) && (h->word & (1u << 13)) != 0);
		unsigned narrow_lf3 = load_f3(width, !unsign);
		unsigned wide_lf3 = load_f3(width * 2u, false);
		unsigned wide_sf3 = store_f3(width * 2u);
		for (unsigned k = 0; k < count; ++k) {
			int noff = half_off + (int)(k * width);
			int woff = (int)(k * width * 2u);
			if (h->id == C64_H_UADDW) {
				rv_put(e, rv_i(RV_LOAD, R_T0, wide_lf3, rv_ctx(e), voff_n + woff));
				rv_put(e, rv_i(RV_LOAD, R_T1, narrow_lf3, rv_ctx(e), voff_m + noff));
				rv_alu(e, R_T0, 0, R_T0, R_T1, sub ? 32u : 0u);
			} else if (h->id == C64_H_UADDL || h->id == C64_H_SSUBL) {
				rv_put(e, rv_i(RV_LOAD, R_T0, narrow_lf3, rv_ctx(e), voff_n + noff));
				rv_put(e, rv_i(RV_LOAD, R_T1, narrow_lf3, rv_ctx(e), voff_m + noff));
				rv_alu(e, R_T0, 0, R_T0, R_T1, sub ? 32u : 0u);
			} else {
				rv_put(e, rv_i(RV_LOAD, R_T0, narrow_lf3, rv_ctx(e), voff_n + noff));
				rv_put(e, rv_i(RV_LOAD, R_T1, narrow_lf3, rv_ctx(e), voff_m + noff));
				rv_put(e, rv_r(RV_OP, R_T0, 0, R_T0, R_T1, 1)); /* mul */
				if (h->id == C64_H_UMLAL) {
					rv_put(e, rv_i(RV_LOAD, R_T1, wide_lf3, rv_ctx(e), voff_d + woff));
					rv_alu(e, R_T0, 0, R_T1, R_T0, sub ? 32u : 0u);
				}
			}
			rv_put(e, rv_s(RV_STORE, wide_sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + woff));
		}
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + 8));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_XTN:
	case C64_H_SHRN: {
		flush_v_in(e, n);
		if (h->length == 16)
			flush_v_in(e, d);
		unsigned size = h->size;
		unsigned count = 8u / size;
		bool rounding = h->id == C64_H_SHRN && (h->word & (1u << 11)) != 0;
		unsigned wide_lf3 = load_f3(size * 2u, false);
		unsigned narrow_sf3 = store_f3(size);
		uint64_t half = rounding ? (UINT64_C(1) << (h->shift - 1u)) : 0;
		if (rounding && size == 4)
			rv_li(e, R_A2, half);
		for (unsigned k = 0; k < count; ++k) {
			rv_put(e, rv_i(RV_LOAD, R_T0, wide_lf3, rv_ctx(e), voff_n + (int)(k * size * 2u)));
			if (h->id == C64_H_SHRN) {
				if (rounding) {
					if (size < 4) {
						rv_li(e, R_T1, half);
						rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
						rv_shift_i(e, R_T0, R_T0, h->shift, C64_SHIFT_LSR);
					} else {
						/* 64-bit add may carry out into bit 64; preserve bit (64 - shift). */
						rv_alu(e, R_T1, 0, R_T0, R_A2, 0);
						rv_alu(e, R_T2, 3, R_T1, R_T0, 0); /* sltu: 1 if carry */
						rv_shift_i(e, R_T0, R_T1, h->shift, C64_SHIFT_LSR);
						rv_shift_i(e, R_T2, R_T2, 64u - h->shift, C64_SHIFT_LSL);
						rv_alu(e, R_T0, 6, R_T0, R_T2, 0);
					}
				} else {
					rv_shift_i(e, R_T0, R_T0, h->shift, C64_SHIFT_LSR);
				}
			}
			rv_put(e, rv_s(RV_STORE, narrow_sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + (int)(k * size)));
		}
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF));
		if (h->length == 16) {
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + 8));
		} else {
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		}
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_CMEQ:
	case C64_H_CMGT:
	case C64_H_CMGE:
	case C64_H_CMHI:
	case C64_H_CMHS:
	case C64_H_CMTST:
	case C64_H_CMEQ_ZERO:
	case C64_H_CMGT_ZERO:
	case C64_H_CMGE_ZERO:
	case C64_H_CMLT_ZERO:
	case C64_H_CMLE_ZERO: {
		bool zero_rhs = h->id == C64_H_CMEQ_ZERO || h->id == C64_H_CMGT_ZERO ||
						h->id == C64_H_CMGE_ZERO || h->id == C64_H_CMLT_ZERO ||
						h->id == C64_H_CMLE_ZERO;
		bool unsign = h->id == C64_H_CMHI || h->id == C64_H_CMHS || h->id == C64_H_CMTST;
		flush_v_in(e, n);
		if (!zero_rhs)
			flush_v_in(e, m);
		unsigned lanes = h->length / h->size;
		unsigned lf3 = load_f3(h->size, !unsign);
		unsigned sf3 = store_f3(h->size);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
			if (!zero_rhs)
				rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_m + loff));
			switch (h->id) {
			case C64_H_CMEQ:
				rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
				rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1)); /* seqz */
				break;
			case C64_H_CMEQ_ZERO:
				rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1)); /* seqz */
				break;
			case C64_H_CMTST:
				rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
				rv_alu(e, R_T0, 3, 0, R_T0, 0); /* snez */
				break;
			case C64_H_CMGT:
				rv_alu(e, R_T0, 2, R_T1, R_T0, 0); /* slt b, a */
				break;
			case C64_H_CMGT_ZERO:
				rv_alu(e, R_T0, 2, 0, R_T0, 0); /* slt 0, a */
				break;
			case C64_H_CMGE:
				rv_alu(e, R_T0, 2, R_T0, R_T1, 0); /* slt a, b */
				rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
				break;
			case C64_H_CMGE_ZERO:
				rv_alu(e, R_T0, 2, R_T0, 0, 0); /* slt a, 0 */
				rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
				break;
			case C64_H_CMLT_ZERO:
				rv_alu(e, R_T0, 2, R_T0, 0, 0); /* slt a, 0 */
				break;
			case C64_H_CMLE_ZERO:
				rv_alu(e, R_T0, 2, 0, R_T0, 0); /* slt 0, a */
				rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
				break;
			case C64_H_CMHI:
				rv_alu(e, R_T0, 3, R_T1, R_T0, 0); /* sltu b, a */
				break;
			case C64_H_CMHS:
				rv_alu(e, R_T0, 3, R_T0, R_T1, 0); /* sltu a, b */
				rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
				break;
			default:
				break;
			}
			rv_alu(e, R_T0, 0, 0, R_T0, 32); /* 0 -> 0, 1 -> -1 */
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_DOT:
	case C64_H_DOT_ELEM:
	case C64_H_USDOT:
	case C64_H_USDOT_ELEM: {
		bool elem = h->id == C64_H_DOT_ELEM || h->id == C64_H_USDOT_ELEM;
		bool is_us = h->id == C64_H_USDOT || h->id == C64_H_USDOT_ELEM;
		bool a_uns = is_us ? (!elem || (h->word & (1u << 23)) != 0) : ((h->word & (1u << 29)) != 0);
		bool b_uns = is_us ? !a_uns : a_uns;
		unsigned lanes = h->length / 4u;
		unsigned af3 = load_f3(1, !a_uns);
		unsigned bf3 = load_f3(1, !b_uns);
		flush_v_in(e, d);
		flush_v_in(e, n);
		flush_v_in(e, m);
		for (unsigned i = 0; i < lanes; ++i) {
			unsigned m_base = elem ? h->lane_index * 4u : i * 4u;
			rv_put(e, rv_i(RV_LOAD, R_A0, 2, rv_ctx(e), voff_d + (int)(i * 4u)));
			for (unsigned k = 0; k < 4u; ++k) {
				rv_put(e, rv_i(RV_LOAD, R_T0, af3, rv_ctx(e), voff_n + (int)(i * 4u + k)));
				rv_put(e, rv_i(RV_LOAD, R_T1, bf3, rv_ctx(e), voff_m + (int)(m_base + k)));
				rv_alu(e, R_T0, 0, R_T0, R_T1, 1); /* mul */
				rv_alu(e, R_A0, 0, R_A0, R_T0, 0); /* add */
			}
			rv_put(e, rv_s(RV_STORE, 2, R_FRAME, R_A0, (int)RV_NEON_SCRATCH_OFF + (int)(i * 4u)));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_MMLA: {
		bool a_uns = (h->word & (1u << 29)) != 0 || (h->word & (1u << 11)) != 0;
		bool b_uns = (h->word & (1u << 29)) != 0;
		unsigned af3 = load_f3(1, !a_uns);
		unsigned bf3 = load_f3(1, !b_uns);
		flush_v_in(e, d);
		flush_v_in(e, n);
		flush_v_in(e, m);
		rv_put(e, rv_i(RV_LOAD, R_A0, 2, rv_ctx(e), voff_d + 0));
		rv_put(e, rv_i(RV_LOAD, R_A1, 2, rv_ctx(e), voff_d + 4));
		rv_put(e, rv_i(RV_LOAD, R_A2, 2, rv_ctx(e), voff_d + 8));
		rv_put(e, rv_i(RV_LOAD, R_A3, 2, rv_ctx(e), voff_d + 12));
		rv_addi(e, R_A4, 0, 7);
		uint32_t loop = rv_offset(e);
		rv_alu(e, R_T2, 0, rv_ctx(e), R_A4, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, af3, R_T2, voff_n + 0));
		rv_put(e, rv_i(RV_LOAD, R_T1, bf3, R_T2, voff_m + 0));
		rv_alu(e, R_T2, 0, R_T0, R_T1, 1);
		rv_alu(e, R_A0, 0, R_A0, R_T2, 0);
		rv_alu(e, R_T2, 0, rv_ctx(e), R_A4, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, bf3, R_T2, voff_m + 8));
		rv_alu(e, R_T2, 0, R_T0, R_T1, 1);
		rv_alu(e, R_A1, 0, R_A1, R_T2, 0);
		rv_alu(e, R_T2, 0, rv_ctx(e), R_A4, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, af3, R_T2, voff_n + 8));
		rv_alu(e, R_T2, 0, R_T0, R_T1, 1);
		rv_alu(e, R_A3, 0, R_A3, R_T2, 0);
		rv_alu(e, R_T2, 0, rv_ctx(e), R_A4, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, bf3, R_T2, voff_m + 0));
		rv_alu(e, R_T2, 0, R_T0, R_T1, 1);
		rv_alu(e, R_A2, 0, R_A2, R_T2, 0);
		rv_addi(e, R_A4, R_A4, -1);
		rv_bind(e, rv_edge(e, rv_b(5, R_A4, 0, 0)), loop); /* bge a4, zero, loop */
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, voff_d + 0));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A1, voff_d + 4));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A2, voff_d + 8));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A3, voff_d + 12));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_TBL:
	case C64_H_TBX: {
		unsigned nregs = h->second;
		bool is_tbx = h->id == C64_H_TBX;
		flush_v_in(e, m);
		if (is_tbx)
			flush_v_in(e, d);
		for (unsigned r = 0; r < nregs; ++r)
			flush_v_in(e, (n + r) & 31u);
		rv_addi(e, R_A1, 0, 0);
		rv_addi(e, R_A2, 0, (int)(16u * nregs));
		rv_addi(e, R_A3, 0, (int)h->length);
		uint32_t loop = rv_offset(e);
		rv_alu(e, R_T0, 0, rv_ctx(e), R_A1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, voff_m));
		uint32_t oob = rv_edge(e, rv_b(7, R_T1, R_A2, 0)); /* bgeu idx, limit, oob */
		if (n + nregs <= 32u) {
			rv_alu(e, R_T1, 0, rv_ctx(e), R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_A0, 4, R_T1, voff_n));
		} else {
			rv_shift_i(e, R_A0, R_T1, 4, C64_SHIFT_LSR);
			rv_addi(e, R_A0, R_A0, (int)n);
			rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 31));
			rv_shift_i(e, R_A0, R_A0, 4, C64_SHIFT_LSL);
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, 15));
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_alu(e, R_A0, 0, rv_ctx(e), R_A0, 0);
			rv_put(e, rv_i(RV_LOAD, R_A0, 4, R_A0, rv_v_vec_offset(0)));
		}
		uint32_t do_store = rv_edge(e, rv_j(0, 0));
		rv_bind(e, oob, rv_offset(e));
		if (is_tbx)
			rv_put(e, rv_i(RV_LOAD, R_A0, 4, R_T0, voff_d));
		else
			rv_addi(e, R_A0, 0, 0);
		rv_bind(e, do_store, rv_offset(e));
		rv_alu(e, R_T0, 0, R_FRAME, R_A1, 0);
		rv_put(e, rv_s(RV_STORE, 0, R_T0, R_A0, (int)RV_NEON_SCRATCH_OFF));
		rv_addi(e, R_A1, R_A1, 1);
		rv_bind(e, rv_edge(e, rv_b(1, R_A1, R_A3, 0)), loop);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_USHL: {
		bool unsign = (h->word & (1u << 29)) != 0;
		unsigned bits = h->size * 8u;
		unsigned lf3 = load_f3(h->size, !unsign);
		unsigned sf3 = store_f3(h->size);
		flush_v_in(e, n);
		flush_v_in(e, m);
		rv_addi(e, R_A1, 0, 0);
		rv_addi(e, R_A2, 0, (int)bits);
		rv_addi(e, R_A3, 0, (int)h->length);
		uint32_t loop = rv_offset(e);
		rv_alu(e, R_A0, 0, rv_ctx(e), R_A1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, lf3, R_A0, voff_n));
		rv_put(e, rv_i(RV_LOAD, R_T1, 0, R_A0, voff_m)); /* signed byte shift */
		uint32_t neg_sh = rv_edge(e, rv_b(4, R_T1, 0, 0)); /* blt sh, 0 */
		uint32_t l_zero = rv_edge(e, rv_b(5, R_T1, R_A2, 0)); /* bge sh, bits */
		rv_alu(e, R_T0, 1, R_T0, R_T1, 0); /* sll */
		uint32_t done1 = rv_edge(e, rv_j(0, 0));
		rv_bind(e, l_zero, rv_offset(e));
		rv_addi(e, R_T0, 0, 0);
		uint32_t done2 = rv_edge(e, rv_j(0, 0));
		rv_bind(e, neg_sh, rv_offset(e));
		rv_alu(e, R_T1, 0, 0, R_T1, 32); /* r = -sh */
		uint32_t r_clamp = rv_edge(e, rv_b(5, R_T1, R_A2, 0)); /* bge r, bits */
		rv_alu(e, R_T0, 5, R_T0, R_T1, unsign ? 0u : 32u); /* srl / sra */
		uint32_t done3 = rv_edge(e, rv_j(0, 0));
		rv_bind(e, r_clamp, rv_offset(e));
		if (unsign)
			rv_addi(e, R_T0, 0, 0);
		else
			rv_shift_i(e, R_T0, R_T0, 63, C64_SHIFT_ASR);
		rv_bind(e, done1, rv_offset(e));
		rv_bind(e, done2, rv_offset(e));
		rv_bind(e, done3, rv_offset(e));
		rv_alu(e, R_A0, 0, R_FRAME, R_A1, 0);
		rv_put(e, rv_s(RV_STORE, sf3, R_A0, R_T0, (int)RV_NEON_SCRATCH_OFF));
		rv_addi(e, R_A1, R_A1, (int)h->size);
		rv_bind(e, rv_edge(e, rv_b(1, R_A1, R_A3, 0)), loop);
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_SSRA:
	case C64_H_USRA: {
		bool unsign = h->id == C64_H_USRA;
		bool round = (h->word & (1u << 13)) != 0;
		unsigned lanes = h->length / h->size;
		unsigned bits = h->size * 8u;
		unsigned sh = h->shift;
		unsigned lf3 = load_f3(h->size, !unsign);
		unsigned sf3 = store_f3(h->size);
		flush_v_in(e, d);
		flush_v_in(e, n);
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
			rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_d + loff));
			if (round) {
				if (sh == bits) {
					if (unsign) {
						rv_shift_i(e, R_T0, R_T0, bits - 1u, C64_SHIFT_LSR);
						rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 1));
					} else {
						rv_addi(e, R_T0, 0, 0);
					}
				} else {
					rv_shift_i(e, R_A0, R_T0, sh - 1u, C64_SHIFT_LSR);
					rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 1));
					rv_shift_i(e, R_T0, R_T0, sh, unsign ? C64_SHIFT_LSR : C64_SHIFT_ASR);
					rv_alu(e, R_T0, 0, R_T0, R_A0, 0);
				}
			} else {
				if (sh == bits) {
					if (unsign)
						rv_addi(e, R_T0, 0, 0);
					else
						rv_shift_i(e, R_T0, R_T0, 63, C64_SHIFT_ASR);
				} else {
					rv_shift_i(e, R_T0, R_T0, sh, unsign ? C64_SHIFT_LSR : C64_SHIFT_ASR);
				}
			}
			rv_alu(e, R_T0, 0, R_T1, R_T0, 0);
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
		}
		if (chunks == 1)
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff_d + 8));
		invalidate_v_out(e, d);
		return true;
	}

	case C64_H_VMUL_ELEM:
	case C64_H_MLA_ELEM: {
		bool is_mla = h->id == C64_H_MLA_ELEM;
		bool sub = is_mla && (h->word & (1u << 14)) != 0;
		flush_v_in(e, n);
		flush_v_in(e, m);
		if (is_mla)
			flush_v_in(e, d);
		if (h->word & (1u << 13)) {
			/* Widening UMULL/SMULL/UMLAL/SMLAL/UMLSL/SMLSL by element. */
			unsigned count = 8u / h->size;
			unsigned start = h->length == 16 ? count : 0u;
			bool unsign = (h->word & (1u << 29)) != 0;
			unsigned wlf3 = load_f3(h->size, !unsign);
			unsigned dlf3 = load_f3(h->size * 2u, false);
			unsigned dsf3 = store_f3(h->size * 2u);
			rv_put(e, rv_i(RV_LOAD, R_A0, wlf3, rv_ctx(e),
							voff_m + (int)(h->lane_index * h->size)));
			for (unsigned k = 0; k < count; ++k) {
				int sloff = (int)((start + k) * h->size);
				int dloff = (int)(k * h->size * 2u);
				rv_put(e, rv_i(RV_LOAD, R_T0, wlf3, rv_ctx(e), voff_n + sloff));
				rv_alu(e, R_T0, 0, R_T0, R_A0, 1); /* mul */
				if (is_mla) {
					rv_put(e, rv_i(RV_LOAD, R_T1, dlf3, rv_ctx(e), voff_d + dloff));
					rv_alu(e, R_T0, 0, R_T1, R_T0, sub ? 32u : 0u);
				}
				rv_put(e, rv_s(RV_STORE, dsf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + dloff));
			}
			for (unsigned c = 0; c < 2u; ++c) {
				int off = (int)(c * 8u);
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff_d + off));
			}
			invalidate_v_out(e, d);
			return true;
		}
		unsigned lanes = h->length / h->size;
		unsigned lf3 = load_f3(h->size, false);
		unsigned sf3 = store_f3(h->size);
		rv_put(e, rv_i(RV_LOAD, R_A0, lf3, rv_ctx(e), voff_m + (int)(h->lane_index * h->size)));
		for (unsigned k = 0; k < lanes; ++k) {
			int loff = (int)(k * h->size);
			rv_put(e, rv_i(RV_LOAD, R_T0, lf3, rv_ctx(e), voff_n + loff));
			rv_alu(e, R_T0, 0, R_T0, R_A0, 1); /* mul */
			if (is_mla) {
				rv_put(e, rv_i(RV_LOAD, R_T1, lf3, rv_ctx(e), voff_d + loff));
				rv_alu(e, R_T0, 0, R_T1, R_T0, sub ? 32u : 0u);
			}
			rv_put(e, rv_s(RV_STORE, sf3, R_FRAME, R_T0, (int)RV_NEON_SCRATCH_OFF + loff));
		}
		for (unsigned c = 0; c < chunks; ++c) {
			int off = (int)(c * 8u);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, (int)RV_NEON_SCRATCH_OFF + off));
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


bool rv_v_scalar_neon_ext_emit(rv_emitter *e, const c64_helper *h) {
	return emit_scalar_neon_perm_ext(e, h) || emit_scalar_neon_int_ext(e, h);
}
