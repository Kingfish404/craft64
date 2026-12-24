#include "runtime/interpreter/internal.h"
#include <math.h>
#include <string.h>

static inline float v_get_f32(const c64_guest_context *c, unsigned r) {
	float v;
	memcpy(&v, &c->v[r].lo, sizeof(v));
	return v;
}

static inline double v_get_f64(const c64_guest_context *c, unsigned r) {
	double v;
	memcpy(&v, &c->v[r].lo, sizeof(v));
	return v;
}

static inline void v_set_f32(c64_guest_context *c, unsigned r, float v) {
	uint32_t bits;
	memcpy(&bits, &v, sizeof(bits));
	c->v[r].lo = bits;
	c->v[r].hi = 0;
}

static inline void v_set_f64(c64_guest_context *c, unsigned r, double v) {
	uint64_t bits;
	memcpy(&bits, &v, sizeof(bits));
	c->v[r].lo = bits;
	c->v[r].hi = 0;
}

static inline bool f32_fast_ok(float v, uint32_t fpcr) {
	return isfinite(v) && (fpcr == 0 || fpclassify(v) != FP_SUBNORMAL);
}

static inline bool f64_fast_ok(double v, uint32_t fpcr) {
	return isfinite(v) && (fpcr == 0 || fpclassify(v) != FP_SUBNORMAL);
}

static inline uint32_t expand_fp_imm32(unsigned imm8) {
	uint32_t sign = (imm8 & 0x80u) << 24;
	uint32_t exp_top = ((imm8 >> 6) & 1u) ? 0x20000000u : 0x40000000u;
	uint32_t exp_rep = ((imm8 >> 6) & 1u) ? 0x1f000000u : 0u;
	uint32_t exp_lo = (imm8 & 0x30u) << 19;
	uint32_t frac = (imm8 & 0x0fu) << 19;
	return sign | exp_top | exp_rep | exp_lo | frac;
}

static inline uint64_t expand_fp_imm64(unsigned imm8) {
	uint64_t sign = (uint64_t)(imm8 & 0x80u) << 56;
	uint64_t exp_top = ((imm8 >> 6) & 1u) ? (UINT64_C(1) << 61) : (UINT64_C(1) << 62);
	uint64_t exp_rep = ((imm8 >> 6) & 1u) ? (UINT64_C(0xff) << 54) : 0u;
	uint64_t exp_lo = (uint64_t)(imm8 & 0x30u) << 48;
	uint64_t frac = (uint64_t)(imm8 & 0x0fu) << 48;
	return sign | exp_top | exp_rep | exp_lo | frac;
}

/* Fast-path scalar FP for non-RV64 portable interpreter (never used on strict/sandbox runs).
	Handles bit-exact moves unconditionally and IEEE-754 finite non-subnormal S/D ops under
	default round-to-nearest (with optional FPCR.FZ/DN). Any NaN/Inf/subnormal/overflow or
	strict-FP state returns false and falls back cleanly to canonical fp.c helpers. */
bool c64_interp_fast_fp(c64_engine *e, uint64_t pc, uint32_t w, c64_exit_kind *kind_out) {
	if (!(e->profile.features & C64_FEATURE_FP))
		return false;
	c64_guest_context *c = &e->context;
	unsigned ftype = (w >> 22) & 3u;
	if (ftype > 1u)
		return false;
	bool is_d = ftype == 1u;

	/* Bit-exact instructions (no FPCR/FPSR dependency): FMOV reg, FABS, FNEG, FIMM, FCSEL. */
	if ((w & 0xff3ffc00u) == 0x1e204000u) { /* FMOV Sd/Dd, Sn/Dn */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		c->v[rd].lo = is_d ? c->v[rn].lo : (uint32_t)c->v[rn].lo;
		c->v[rd].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff3ffc00u) == 0x1e20c000u) { /* FABS */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		c->v[rd].lo = is_d ? (c->v[rn].lo & ~UINT64_C(0x8000000000000000))
							: ((uint32_t)c->v[rn].lo & 0x7fffffffu);
		c->v[rd].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff3ffc00u) == 0x1e214000u) { /* FNEG */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		c->v[rd].lo = is_d ? (c->v[rn].lo ^ UINT64_C(0x8000000000000000))
							: ((uint32_t)c->v[rn].lo ^ 0x80000000u);
		c->v[rd].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff201fe0u) == 0x1e201000u) { /* FMOV Sd/Dd, #imm8 */
		unsigned rd = w & 31u, imm8 = (w >> 13) & 0xffu;
		c->v[rd].lo = is_d ? expand_fp_imm64(imm8) : (uint64_t)expand_fp_imm32(imm8);
		c->v[rd].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff200c00u) == 0x1e200c00u) { /* FCSEL */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		unsigned src = c64_condition_holds((c64_condition)((w >> 12) & 15u), c->nzcv) ? rn : rm;
		c->v[rd].lo = is_d ? c->v[src].lo : (uint32_t)c->v[src].lo;
		c->v[rd].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	uint32_t fpcr = c->fpcr;
	if (!e->vm->wall_clock || (fpcr & ~UINT32_C(0x03000000)) != 0 || c64_vm_strict_fp(e->vm))
		return false;

	/* 2-source FP arithmetic: FMUL, FDIV, FADD, FSUB, FNMUL */
	if ((w & 0xff200c00u) == 0x1e200800u) {
		unsigned opc = (w >> 12) & 15u;
		if (opc <= 3u || opc == 8u) {
			unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
			if (is_d) {
				double a = v_get_f64(c, rn), b = v_get_f64(c, rm), r;
				if (!f64_fast_ok(a, fpcr) || !f64_fast_ok(b, fpcr))
					return false;
				if (opc == 0u)
					r = a * b;
				else if (opc == 1u) {
					if (b == 0.0)
						return false;
					r = a / b;
				} else if (opc == 2u)
					r = a + b;
				else if (opc == 3u)
					r = a - b;
				else
					r = -(a * b);
				if (!f64_fast_ok(r, fpcr))
					return false;
				v_set_f64(c, rd, r);
			} else {
				float a = v_get_f32(c, rn), b = v_get_f32(c, rm), r;
				if (!f32_fast_ok(a, fpcr) || !f32_fast_ok(b, fpcr))
					return false;
				if (opc == 0u)
					r = a * b;
				else if (opc == 1u) {
					if (b == 0.0f)
						return false;
					r = a / b;
				} else if (opc == 2u)
					r = a + b;
				else if (opc == 3u)
					r = a - b;
				else
					r = -(a * b);
				if (!f32_fast_ok(r, fpcr))
					return false;
				v_set_f32(c, rd, r);
			}
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		return false;
	}

	/* 3-source FP fused multiply-add: FMADD, FMSUB, FNMADD, FNMSUB */
	if ((w & 0xff000000u) == 0x1f000000u) {
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, ra = (w >> 10) & 31u, rm = (w >> 16) & 31u;
		bool o1 = ((w >> 21) & 1u) != 0, o0 = ((w >> 15) & 1u) != 0;
		if (is_d) {
			double a = v_get_f64(c, rn), b = v_get_f64(c, rm), acc = v_get_f64(c, ra);
			if (!f64_fast_ok(a, fpcr) || !f64_fast_ok(b, fpcr) || !f64_fast_ok(acc, fpcr))
				return false;
			double r = o1 ? (o0 ? fma(a, b, -acc) : fma(-a, b, -acc))
						: (o0 ? fma(-a, b, acc) : fma(a, b, acc));
			if (!f64_fast_ok(r, fpcr))
				return false;
			v_set_f64(c, rd, r);
		} else {
			float a = v_get_f32(c, rn), b = v_get_f32(c, rm), acc = v_get_f32(c, ra);
			if (!f32_fast_ok(a, fpcr) || !f32_fast_ok(b, fpcr) || !f32_fast_ok(acc, fpcr))
				return false;
			float r = o1 ? (o0 ? fmaf(a, b, -acc) : fmaf(-a, b, -acc))
						: (o0 ? fmaf(-a, b, acc) : fmaf(a, b, acc));
			if (!f32_fast_ok(r, fpcr))
				return false;
			v_set_f32(c, rd, r);
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	/* FSQRT */
	if ((w & 0xff3ffc00u) == 0x1e21c000u) {
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		if (is_d) {
			double a = v_get_f64(c, rn);
			if (!f64_fast_ok(a, fpcr) || a < 0.0)
				return false;
			double r = sqrt(a);
			if (!f64_fast_ok(r, fpcr))
				return false;
			v_set_f64(c, rd, r);
		} else {
			float a = v_get_f32(c, rn);
			if (!f32_fast_ok(a, fpcr) || a < 0.0f)
				return false;
			float r = sqrtf(a);
			if (!f32_fast_ok(r, fpcr))
				return false;
			v_set_f32(c, rd, r);
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	/* FCVT D <-> S */
	if ((w & 0xfffffc00u) == 0x1e22c000u) { /* FCVT Dd, Sn */
		float a = v_get_f32(c, (w >> 5) & 31u);
		if (!f32_fast_ok(a, fpcr))
			return false;
		v_set_f64(c, w & 31u, (double)a);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfffffc00u) == 0x1e624000u) { /* FCVT Sd, Dn */
		double a = v_get_f64(c, (w >> 5) & 31u);
		if (!f64_fast_ok(a, fpcr))
			return false;
		float r = (float)a;
		if (!f32_fast_ok(r, fpcr))
			return false;
		v_set_f32(c, w & 31u, r);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	/* FCMP / FCMP #0.0 (and FCMPE with finite operands) */
	if ((w & 0xff20fc07u) == 0x1e202000u) {
		bool cmp_zero = ((w >> 3) & 1u) != 0;
		unsigned rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		if (cmp_zero && rm != 0u)
			return false;
		uint32_t nzcv;
		if (is_d) {
			double a = v_get_f64(c, rn);
			double b = cmp_zero ? 0.0 : v_get_f64(c, rm);
			if (!f64_fast_ok(a, fpcr) || !f64_fast_ok(b, fpcr))
				return false;
			nzcv = a == b ? 0x60000000u : (a < b ? 0x80000000u : 0x20000000u);
		} else {
			float a = v_get_f32(c, rn);
			float b = cmp_zero ? 0.0f : v_get_f32(c, rm);
			if (!f32_fast_ok(a, fpcr) || !f32_fast_ok(b, fpcr))
				return false;
			nzcv = a == b ? 0x60000000u : (a < b ? 0x80000000u : 0x20000000u);
		}
		c->nzcv = nzcv;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	/* SCVTF / UCVTF (integer GPR -> S/D) */
	if ((w & 0x7f3efc00u) == 0x1e220000u) {
		bool sf = (w >> 31) != 0;
		bool is_u = ((w >> 16) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t raw = rn < 31u ? c->x[rn] : 0;
		if (is_d) {
			double r = sf ? (is_u ? (double)raw : (double)(int64_t)raw)
						: (is_u ? (double)(uint32_t)raw : (double)(int32_t)raw);
			v_set_f64(c, rd, r);
		} else {
			float r = sf ? (is_u ? (float)raw : (float)(int64_t)raw)
						: (is_u ? (float)(uint32_t)raw : (float)(int32_t)raw);
			v_set_f32(c, rd, r);
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}

	/* FCVTZS / FCVTZU (S/D -> integer GPR, strictly in-range finite values) */
	if ((w & 0x7f3efc00u) == 0x1e380000u) {
		bool sf = (w >> 31) != 0;
		bool is_u = ((w >> 16) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		double v = is_d ? v_get_f64(c, rn) : (double)v_get_f32(c, rn);
		if (!f64_fast_ok(v, fpcr))
			return false;
		uint64_t out;
		if (is_u) {
			if (v < 0.0 || v >= (sf ? 18446744073709551616.0 : 4294967296.0))
				return false;
			out = sf ? (uint64_t)v : (uint64_t)(uint32_t)v;
		} else {
			if (v < (sf ? -9223372036854775808.0 : -2147483648.0) ||
				v >= (sf ? 9223372036854775808.0 : 2147483648.0))
				return false;
			out = sf ? (uint64_t)(int64_t)v : (uint64_t)(uint32_t)(int32_t)v;
		}
		if (rd < 31u)
			c->x[rd] = out;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}
