#include "isa/aarch64/exec/sve/internal.h"

static uint8_t sve_h_mask(uint16_t p) {
	if ((p & 0x5555u) == 0x5555u)
		return 0xffu;
	unsigned up = p;
	uint8_t m = 0;
	for (unsigned i = 0; i < 8u; ++i)
		if ((up >> (2u * i)) & 1u)
			m |= (uint8_t)(1u << i);
	return m;
}

static uint8_t sve_s_mask(uint16_t p) {
	if ((p & 0x1111u) == 0x1111u)
		return 0x0fu;
	return (uint8_t)(((p & 1u) ? 1u : 0u) | ((p & 16u) ? 2u : 0u) |
					((p & 256u) ? 4u : 0u) | ((p & 4096u) ? 8u : 0u));
}

static uint64_t sve_fp_arith(c64_guest_context *c, c64_helper_id fop, unsigned esz,
							uint64_t a, uint64_t b, uint64_t d) {
	return c64_fp_arithmetic(c, fop, esz, a, b, d);
}

static uint64_t sve_fp_bin(c64_guest_context *c, unsigned op, unsigned esz, uint64_t a,
							uint64_t b) {
	uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
	switch (op) {
	case 0: return c64_fp_arithmetic(c, C64_H_FADD, esz, a, b, 0);
	case 1: return c64_fp_arithmetic(c, C64_H_FSUB, esz, a, b, 0);
	case 2: return c64_fp_arithmetic(c, C64_H_FMUL, esz, a, b, 0);
	case 3: return c64_fp_arithmetic(c, C64_H_FSUB, esz, b, a, 0);
	case 4: return c64_fp_arithmetic(c, C64_H_FMAXNM, esz, a, b, 0);
	case 5: return c64_fp_arithmetic(c, C64_H_FMINNM, esz, a, b, 0);
	case 6: return c64_fp_arithmetic(c, C64_H_FMAX, esz, a, b, 0);
	case 7: return c64_fp_arithmetic(c, C64_H_FMIN, esz, a, b, 0);
	case 8: return c64_fp_arithmetic(c, C64_H_FSUB, esz, a, b, 0) & ~sign;
	case 10: return c64_fp_mulx(c, esz, a, b);
	case 12: return c64_fp_arithmetic(c, C64_H_FDIV, esz, b, a, 0);
	case 13: return c64_fp_arithmetic(c, C64_H_FDIV, esz, a, b, 0);
	default: return 0;
	}
}

static bool sve_fp_bf16_arith(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	bool is_f32_f64 = (esz == 4u || esz == 8u);
	bool is_fp = (esz == 2u || esz == 4u || esz == 8u);

	/* Hot path first: Predicated FP FMA (FMLA/FMLS/FNMLA/FNMLS/FMAD/FMSB/FNMAD/FNMSB) */
	if ((w & 0xff200000u) == 0x65200000u && is_fp) {
		unsigned op3 = (w >> 13) & 7u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		static const c64_helper_id fma_ops[4] = {C64_H_FMADD, C64_H_FMSUB, C64_H_FNMADD,
												C64_H_FNMSUB};
		bool is_mad = (op3 >= 4u);
		c64_helper_id fop = fma_ops[op3 & 3u];
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
		uint16_t p = e->sve_p[pg];
		if (esz == 2u) {
			c64_fp16_vec_arith(c, fop, &res, is_mad ? vd : vn, is_mad ? vn : vm, is_mad ? vm : vd,
								sve_h_mask(p));
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (esz == 4u) {
			c64_fp32_vec_arith(c, fop, &res, is_mad ? vd : vn, is_mad ? vn : vm, is_mad ? vm : vd,
								sve_s_mask(p));
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t d = z_lane(vd, i, esz), n = z_lane(vn, i, esz), m = z_lane(vm, i, esz);
			uint64_t r = is_mad ? c64_fp_arithmetic(c, fop, esz, d, n, m)
								: c64_fp_arithmetic(c, fop, esz, n, m, d);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 1. SVE BF16: BFDOT, BFDOT_ELEM, BFMMLA, BFMLALB/T, BFCVT, BFCVTNT */
	if ((w & 0xffe0fc00u) == 0x64608000u) { /* BFDOT vec */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < 4u; ++i) {
			uint16_t a[2] = {(uint16_t)z_lane(vn, 2u * i, 2u),
							(uint16_t)z_lane(vn, 2u * i + 1u, 2u)};
			uint16_t b[2] = {(uint16_t)z_lane(vm, 2u * i, 2u),
							(uint16_t)z_lane(vm, 2u * i + 1u, 2u)};
			z_put(&res, i, 4u, c64_bf16_dot((uint32_t)z_lane(vd, i, 4u), a, b, 2u));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0fc00u) == 0x64604000u) { /* BFDOT elem */
		unsigned zm_reg = (w >> 16) & 7u;
		unsigned idx = (w >> 19) & 3u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		uint16_t b[2] = {(uint16_t)z_lane(vm, 2u * idx, 2u),
						(uint16_t)z_lane(vm, 2u * idx + 1u, 2u)};
		for (unsigned i = 0; i < 4u; ++i) {
			uint16_t a[2] = {(uint16_t)z_lane(vn, 2u * i, 2u),
							(uint16_t)z_lane(vn, 2u * i + 1u, 2u)};
			z_put(&res, i, 4u, c64_bf16_dot((uint32_t)z_lane(vd, i, 4u), a, b, 2u));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0fc00u) == 0x6460e400u) { /* BFMMLA */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned r = 0; r < 2u; ++r) {
			for (unsigned k = 0; k < 2u; ++k) {
				uint16_t a[4], b[4];
				for (unsigned j = 0; j < 4u; ++j) {
					a[j] = (uint16_t)z_lane(vn, 4u * r + j, 2u);
					b[j] = (uint16_t)z_lane(vm, 4u * k + j, 2u);
				}
				z_put(&res, 2u * r + k, 4u,
						c64_bf16_dot((uint32_t)z_lane(vd, 2u * r + k, 4u), a, b, 4u));
			}
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0f000u) == 0x64e04000u) { /* BFMLALB / BFMLALT indexed */
		unsigned top = (w >> 10) & 1u;
		unsigned zm_reg = (w >> 16) & 7u;
		unsigned idx = (((w >> 19) & 3u) << 1) | ((w >> 11) & 1u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		uint16_t eb = (uint16_t)z_lane(vm, idx, 2u);
		for (unsigned i = 0; i < 4u; ++i)
			z_put(&res, i, 4u,
					c64_bf16_mla((uint32_t)z_lane(vd, i, 4u),
								(uint16_t)z_lane(vn, 2u * i + top, 2u), eb));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0f800u) == 0x64e08000u) { /* BFMLALB / BFMLALT */
		unsigned top = (w >> 10) & 1u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < 4u; ++i)
			z_put(&res, i, 4u,
					c64_bf16_mla((uint32_t)z_lane(vd, i, 4u),
								(uint16_t)z_lane(vn, 2u * i + top, 2u),
								(uint16_t)z_lane(vm, 2u * i + top, 2u)));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xfeffe000u) == 0x648aa000u) { /* BFCVT (0x658aa000) / BFCVTNT (0x648aa000) */
		bool top = (w & (1u << 24)) == 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < 4u; ++i) {
			if (!p_active(p, i, 4u))
				continue;
			uint16_t bf = c64_bf16_convert(c, (uint32_t)z_lane(vn, i, 4u));
			if (top)
				z_put(&res, 2u * i + 1u, 2u, bf);
			else
				z_put(&res, i, 4u, bf);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 2. Unpredicated FP binary: FADD/FSUB/FMUL/FTSMUL/FRECPS/FRSQRTS (0x65000000) */
	if ((w & 0xff20fc00u) == 0x65000c00u && is_fp) { /* FTSMUL */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
		uint64_t emask = esz == 2u ? UINT64_C(0x7c00)
						: esz == 4u ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000);
		uint64_t fmask = esz == 2u ? UINT64_C(0x03ff)
						: esz == 4u ? UINT64_C(0x007fffff) : UINT64_C(0x000fffffffffffff);
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
			uint64_t r = c64_fp_arithmetic(c, C64_H_FMUL, esz, a, a, 0);
			bool is_nan = (r & emask) == emask && (r & fmask) != 0;
			if (!is_nan)
				r = (r & ~sign) | ((b & 1u) ? sign : 0u);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3fe000u) == 0x65098000u && is_fp) { /* FSCALE */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		int max_s = esz == 2u ? 64 : esz == 4u ? 300 : 2200;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t a = z_lane(vd, i, esz);
			int64_t si = (int64_t)c64_sign_extend(z_lane(vn, i, esz), esz * 8u);
			int sc = si > max_s ? max_s : si < -max_s ? -max_s : (int)si;
			uint64_t r;
			if (esz == 2u) {
				uint32_t u = (uint32_t)c64_fp_precision(c, 2u, 4u, a);
				float f;
				memcpy(&f, &u, sizeof(f));
				float y = ldexpf(f, sc);
				uint32_t ru;
				memcpy(&ru, &y, sizeof(ru));
				r = c64_fp_precision(c, 4u, 2u, ru);
			} else if (esz == 4u) {
				uint32_t u = (uint32_t)a;
				float f;
				memcpy(&f, &u, sizeof(f));
				float y = ldexpf(f, sc);
				uint32_t ru;
				memcpy(&ru, &y, sizeof(ru));
				r = ru;
			} else {
				double d;
				memcpy(&d, &a, sizeof(d));
				double y = ldexp(d, sc);
				memcpy(&r, &y, sizeof(r));
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff20e000u) == 0x65000000u && is_fp) {
		unsigned op = (w >> 10) & 7u;
		if (op != 0u && op != 1u && op != 2u && op != 6u && op != 7u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		if (esz == 2u && op <= 2u) {
			static const c64_helper_id bin_ops[3] = {C64_H_FADD, C64_H_FSUB, C64_H_FMUL};
			c64_fp16_vec_arith(c, bin_ops[op], &res, vn, vm, res, 0xffu);
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (esz == 4u && op <= 2u) {
			static const c64_helper_id bin_ops[3] = {C64_H_FADD, C64_H_FSUB, C64_H_FMUL};
			c64_fp32_vec_arith(c, bin_ops[op], &res, vn, vm, res, 0x0fu);
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), r;
			if (op <= 2u)
				r = sve_fp_bin(c, op, esz, a, b);
			else
				r = c64_fp_recip_step(c, esz, a, b, op == 7u);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 3. Predicated FP binary reg (0x65008000) & imm (0x65188000) */
	if ((w & 0xff30e000u) == 0x65008000u && is_fp) {
		unsigned op = (w >> 16) & 15u;
		if (op == 9u || op == 11u || op >= 14u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		if (esz == 2u && op <= 3u) {
			static const c64_helper_id bin_ops[4] = {C64_H_FADD, C64_H_FSUB, C64_H_FMUL, C64_H_FSUB};
			c64_fp16_vec_arith(c, bin_ops[op], &res, op == 3u ? vn : vd, op == 3u ? vd : vn, res,
								sve_h_mask(p));
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (esz == 4u && op <= 3u) {
			static const c64_helper_id bin_ops[4] = {C64_H_FADD, C64_H_FSUB, C64_H_FMUL, C64_H_FSUB};
			c64_fp32_vec_arith(c, bin_ops[op], &res, op == 3u ? vn : vd, op == 3u ? vd : vn, res,
								sve_s_mask(p));
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, sve_fp_bin(c, op, esz, z_lane(vd, i, esz), z_lane(vn, i, esz)));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff38e3c0u) == 0x65188000u && is_fp) {
		unsigned op = (w >> 16) & 7u;
		unsigned i1 = (w >> 5) & 1u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		unsigned which = (op == 2u) ? (i1 ? 3u : 1u)
						: (op < 4u)  ? (i1 ? 2u : 1u)
									: (i1 ? 2u : 0u);
		uint64_t imm = sve_fp_const(esz, which);
		c64_vector128 vd = c->v[rd], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, sve_fp_bin(c, op, esz, z_lane(vd, i, esz), imm));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 5. Indexed FMUL/FMLA/FMLS (0x64200000 / 0x64202000) for .H, .S, .D */
	if (((w & 0xff20f800u) == 0x64200000u || (w & 0xff20fc00u) == 0x64202000u) &&
		(is_f32_f64 || (sz_bits <= 1u))) {
		bool is_h = (sz_bits <= 1u);
		unsigned fesz = is_h ? 2u : esz;
		unsigned fcnt = 16u / fesz;
		bool is_mul = (w & (1u << 13)) != 0;
		bool is_sub = !is_mul && ((w & (1u << 10)) != 0);
		unsigned zm_reg = fesz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		unsigned idx = is_h ? ((((w >> 22) & 1u) << 2) | ((w >> 19) & 3u))
							: (fesz == 8u ? ((w >> 20) & 1u) : ((w >> 19) & 3u));
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(zm_reg) | (is_mul ? 0u : vec_bit(rd));
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		uint64_t elem = z_lane(vm, idx, fesz);
		c64_helper_id fop = is_mul ? C64_H_FMUL : (is_sub ? C64_H_FMSUB : C64_H_FMADD);
		if (fesz == 2u) {
			uint64_t rep = (uint16_t)elem * UINT64_C(0x0001000100010001);
			c64_vector128 velem = {rep, rep};
			c64_fp16_vec_arith(c, fop, &res, vn, velem, vd, 0xffu);
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (fesz == 4u) {
			uint64_t rep = (uint32_t)elem | ((uint64_t)(uint32_t)elem << 32);
			c64_vector128 velem = {rep, rep};
			c64_fp32_vec_arith(c, fop, &res, vn, velem, vd, 0x0fu);
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		for (unsigned i = 0; i < fcnt; ++i)
			z_put(&res, i, fesz,
					sve_fp_arith(c, fop, fesz, z_lane(vn, i, fesz), elem, z_lane(vd, i, fesz)));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_fp_unary(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	bool is_fp = (esz == 2u || esz == 4u || esz == 8u);
	/* 6. FP unary: FRINT*, FSQRT, FCVT, SCVTF, UCVTF, FCVTZS, FCVTZU (0x6500a000) */
	if ((w & 0xff20e000u) == 0x6500a000u) {
		unsigned op = (w >> 16) & 31u;
		if ((op <= 7u && op != 5u) || op == 12u || op == 13u) { /* FRINT* / FRECPX / FSQRT */
			if (!is_fp)
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			static const c64_helper_id rmodes[8] = {
				C64_H_FRINTN, C64_H_FRINTP, C64_H_FRINTM, C64_H_FRINTZ,
				C64_H_FRINTA, C64_H_FRINTN, C64_H_FRINTX, C64_H_FRINTI,
			};
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint64_t a = z_lane(vn, i, esz);
				uint64_t r = op == 13u ? c64_fp_arithmetic(c, C64_H_FSQRT, esz, a, 0, 0)
							: op == 12u ? c64_fp_recipx(c, esz, a)
										: c64_fp_round(c, rmodes[op], esz, a);
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (op == 10u && sz_bits == 0u) { /* SVE2 FCVTX Zd.S, Pg/M, Zn.D */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < 2u; ++i)
				if (p_active(p, i, 8u))
					z_put(&res, i, 8u, c64_fp_fcvtxn(c, z_lane(vn, i, 8u)));
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (op == 8u || op == 9u || op == 10u || op == 11u) { /* FCVT */
			unsigned ssz = 0, dsz = 0, csz = esz;
			if (sz_bits == 2u && op == 8u) {
				ssz = 4u;
				dsz = 2u;
			} else if (sz_bits == 2u && op == 9u) {
				ssz = 2u;
				dsz = 4u;
			} else if (sz_bits == 3u && op == 8u) {
				ssz = 8u;
				dsz = 2u;
			} else if (sz_bits == 3u && op == 9u) {
				ssz = 2u;
				dsz = 8u;
			} else if (sz_bits == 3u && op == 10u) {
				ssz = 8u;
				dsz = 4u;
			} else if (sz_bits == 3u && op == 11u) {
				ssz = 4u;
				dsz = 8u;
			} else
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			unsigned ccnt = 16u / csz;
			for (unsigned i = 0; i < ccnt; ++i) {
				if (!p_active(p, i, csz))
					continue;
				uint64_t a = z_lane(vn, i, csz) & c64_low_mask(ssz * 8u);
				uint64_t r = c64_fp_precision(c, ssz, dsz, a);
				z_put(&res, i, csz, r);
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (sz_bits == 0u && (op == 26u || op == 28u || op == 30u)) { /* SVE2 FLOGB */
			unsigned fsz = op == 26u ? 2u : op == 28u ? 4u : 8u;
			unsigned fcnt = 16u / fsz;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < fcnt; ++i) {
				if (!p_active(p, i, fsz))
					continue;
				uint64_t a = z_lane(vn, i, fsz);
				unsigned ebits = fsz == 2u ? 5u : fsz == 4u ? 8u : 11u;
				unsigned fbits = fsz == 2u ? 10u : fsz == 4u ? 23u : 52u;
				int64_t bias = fsz == 2u ? 15 : fsz == 4u ? 127 : 1023;
				uint64_t emask = (UINT64_C(1) << ebits) - 1u;
				uint64_t fmask = (UINT64_C(1) << fbits) - 1u;
				uint64_t exp = (a >> fbits) & emask;
				uint64_t frac = a & fmask;
				int64_t r;
				if (exp == emask) {
					if (frac == 0u)
						r = (INT64_C(1) << (fsz * 8u - 1u)) - 1; /* INT_MAX */
					else
						r = -(INT64_C(1) << (fsz * 8u - 1u)); /* INT_MIN */
					c->fpsr |= 1u; /* IOC */
				} else if (exp == 0u) {
					if (frac == 0u) {
						r = -(INT64_C(1) << (fsz * 8u - 1u)); /* INT_MIN */
						c->fpsr |= 1u; /* IOC */
					} else {
						int lz = 0;
						uint64_t t = frac;
						while (!(t & (UINT64_C(1) << (fbits - 1u)))) {
							t <<= 1;
							++lz;
						}
						r = (1 - bias) - (lz + 1);
					}
				} else {
					r = (int64_t)exp - bias;
				}
				z_put(&res, i, fsz, (uint64_t)r);
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (op >= 16u && op <= 31u) { /* SCVTF / UCVTF / FCVTZS / FCVTZU */
			bool to_int = (op >= 24u);
			bool uns = (op & 1u) != 0;
			unsigned sub = (op >> 1) & 3u;
			unsigned isz = 0, fsz = 0, csz = esz;
			if (sz_bits == 1u && sub == 1u) {
				isz = 2u;
				fsz = 2u;
				csz = 2u;
			} else if (sz_bits == 1u && sub == 2u) {
				isz = 4u;
				fsz = 2u;
				csz = 4u;
			} else if (sz_bits == 1u && sub == 3u) {
				isz = 8u;
				fsz = 2u;
				csz = 8u;
			} else if (sz_bits == 2u && sub == 2u) {
				isz = 4u;
				fsz = 4u;
			} else if (sz_bits == 3u && sub == 3u) {
				isz = 8u;
				fsz = 8u;
			} else if (sz_bits == 3u && sub == 0u) {
				isz = 4u;
				fsz = 8u;
			} else if (sz_bits == 3u && sub == 2u) {
				isz = 8u;
				fsz = 4u;
			} else
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			unsigned ccnt = 16u / csz;
			for (unsigned i = 0; i < ccnt; ++i) {
				if (!p_active(p, i, csz))
					continue;
				uint64_t a = z_lane(vn, i, csz);
				uint64_t r;
				if (fsz == 2u && to_int) {
					uint64_t da = c64_fp_precision(c, 2u, 8u, a & 0xffffu);
					if (isz == 2u) {
						uint64_t iv = c64_fp_int_convert(c, 8u, 4u, true, uns, da);
						if (uns) {
							if (iv > 0xffffu) {
								iv = 0xffffu;
								c->fpsr |= 1u;
							}
						} else {
							int32_t sv = (int32_t)iv;
							if (sv > 32767) {
								sv = 32767;
								c->fpsr |= 1u;
							} else if (sv < -32768) {
								sv = -32768;
								c->fpsr |= 1u;
							}
							iv = (uint16_t)sv;
						}
						r = iv;
					} else
						r = c64_fp_int_convert(c, 8u, isz, true, uns, da);
				} else if (fsz == 2u && !to_int) {
					uint64_t iv = a & c64_low_mask(isz * 8u);
					if (isz == 2u && !uns)
						iv = (uint64_t)(uint32_t)(int32_t)(int16_t)iv;
					uint64_t da = c64_fp_int_convert(c, 8u, isz == 2u ? 4u : isz, false, uns, iv);
					if (isz == 8u) {
						/* Preserve round-to-odd sticky bit for exact double->half conversion */
						double dv;
						memcpy(&dv, &da, 8);
						bool inexact = uns ? ((uint64_t)dv != iv) : ((int64_t)dv != (int64_t)iv);
						if (inexact)
							da |= 1u;
					}
					r = c64_fp_precision(c, 8u, 2u, da);
				} else {
					r = c64_fp_int_convert(c, fsz, isz, to_int, uns,
											a & c64_low_mask((to_int ? fsz : isz) * 8u));
				}
				z_put(&res, i, csz, r);
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 7. FRECPE / FRSQRTE unpredicated (0x650e3000 / 0x650f3000) */
	if ((w & 0xff3efc00u) == 0x650e3000u && is_fp) {
		bool is_sqrt = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, c64_fp_recip(c, esz, z_lane(vn, i, esz), is_sqrt));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_fp_cmp_complex(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	bool is_f32_f64 = (esz == 4u || esz == 8u);
	bool is_fp = (esz == 2u || esz == 4u || esz == 8u);
	(void)is_f32_f64;
	/* 8. FP compares: reg-reg (0x65004000/6000/c000/e000) & reg-zero (0x65102000) */
	if ((w & 0xff204000u) == 0x65004000u && is_fp) {
		unsigned op3 = (w >> 13) & 7u;
		bool o2 = (w & (1u << 4)) != 0;
		if (op3 == 2u || op3 == 3u || op3 == 6u || (op3 == 7u && o2)) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vn = c->v[rn], vm = c->v[rm];
			uint16_t p_g = e->sve_p[pg], res = 0;
			uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p_g, i, esz))
					continue;
				uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
				if (op3 == 6u && o2) {
					a &= ~sign;
					b &= ~sign;
				}
				if (op3 == 7u) {
					a &= ~sign;
					b &= ~sign;
				}
				uint32_t fl = c64_fp_compare(c, esz, a, b, op3 == 2u || op3 == 7u || (op3 == 6u && o2));
				bool eq = (fl & (1u << 30)) != 0;
				bool lt = (fl & (1u << 31)) != 0;
				bool uo = (fl & (1u << 28)) != 0;
				bool gt = !eq && !lt && !uo;
				bool cmp = false;
				if (op3 == 2u)
					cmp = o2 ? gt : (gt || eq);
				else if (op3 == 3u)
					cmp = o2 ? !eq : eq;
				else if (op3 == 6u)
					cmp = o2 ? (gt || eq) : uo;
				else
					cmp = gt;
				p_set(&res, i, esz, cmp);
			}
			e->sve_p[rd & 15u] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff3ce000u) == 0x65102000u && is_fp) { /* FCMP with #0.0 */
		unsigned op = ((w >> 15) & 6u) | ((w >> 4) & 1u);
		if (op == 5u || op == 7u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p_g = e->sve_p[pg], res = 0;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p_g, i, esz))
				continue;
			uint32_t fl = c64_fp_compare(c, esz, z_lane(vn, i, esz), 0u, op < 4u);
			bool eq = (fl & (1u << 30)) != 0;
			bool lt = (fl & (1u << 31)) != 0;
			bool uo = (fl & (1u << 28)) != 0;
			bool gt = !eq && !lt && !uo;
			bool cmp = op == 0u ? (gt || eq)
					: op == 1u ? gt
					: op == 2u ? lt
					: op == 3u ? (lt || eq)
					: op == 4u ? eq
								: !eq;
			p_set(&res, i, esz, cmp);
		}
		e->sve_p[rd & 15u] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 9. FP reductions: FADDV/FADDA/FMAXV/FMINV/FMAXNMV/FMINNMV (0x65002000) */
	if ((w & 0xff20e000u) == 0x65002000u && (is_f32_f64 || esz == 2u)) {
		unsigned op = (w >> 16) & 31u;
		if (op != 0u && op != 24u && !(op >= 4u && op <= 7u))
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | (op == 24u ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p_g = e->sve_p[pg];
		uint64_t acc = 0;
		if (op == 24u) {
			acc = z_lane(c->v[rd], 0u, esz);
			for (unsigned i = 0; i < count; ++i)
				if (p_active(p_g, i, esz))
					acc = sve_fp_arith(c, C64_H_FADD, esz, acc, z_lane(vn, i, esz), 0);
		} else {
			uint64_t elems[8];
			uint64_t ident =
				op == 0u ? 0u
				: (op == 4u || op == 5u)
					? (esz == 2u ? 0x7e00u : esz == 4u ? 0x7fc00000u : UINT64_C(0x7ff8000000000000))
				: op == 6u
					? (esz == 2u ? 0xfc00u : esz == 4u ? 0xff800000u : UINT64_C(0xfff0000000000000))
					: (esz == 2u ? 0x7c00u : esz == 4u ? 0x7f800000u : UINT64_C(0x7ff0000000000000));
			for (unsigned i = 0; i < count; ++i)
				elems[i] = p_active(p_g, i, esz) ? z_lane(vn, i, esz) : ident;
			c64_helper_id fop = op == 0u ? C64_H_FADD
								: op == 4u ? C64_H_FMAXNM
								: op == 5u ? C64_H_FMINNM
								: op == 6u ? C64_H_FMAX
										: C64_H_FMIN;
			/* Tree reduction matching ARMv9 SVE */
			for (unsigned step = count / 2u; step >= 1u; step /= 2u)
				for (unsigned i = 0; i < step; ++i)
					elems[i] = sve_fp_arith(c, fop, esz, elems[2u * i], elems[2u * i + 1u], 0);
			acc = elems[0];
		}
		c->v[rd] = (c64_vector128){.lo = acc, .hi = 0};
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 10. SVE2 FP pairwise: FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (0x64108000) */
	if ((w & 0xff38e000u) == 0x64108000u && (is_f32_f64 || esz == 2u)) {
		unsigned op = (w >> 16) & 7u;
		if (op != 0u && !(op >= 4u && op <= 7u))
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_helper_id fop = op == 0u ? C64_H_FADD
							: op == 4u ? C64_H_FMAXNM
							: op == 5u ? C64_H_FMINNM
							: op == 6u ? C64_H_FMAX
									: C64_H_FMIN;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			c64_vector128 src = (i & 1u) ? vn : vd;
			unsigned pair = i & ~1u;
			z_put(&res, i, esz,
					sve_fp_arith(c, fop, esz, z_lane(src, pair, esz),
								z_lane(src, pair + 1u, esz), 0));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 11. SVE FCADD (0x64008000) & FCMLA (0x64000000, bit15=0, bit14=0, bit13=0/1) */
	if ((w & 0xff3ee000u) == 0x64008000u && is_fp) {
		bool rot270 = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
		for (unsigned i = 0; i < count; i += 2u) {
			uint64_t a0 = z_lane(vd, i, esz), a1 = z_lane(vd, i + 1u, esz);
			uint64_t b0 = z_lane(vn, i, esz), b1 = z_lane(vn, i + 1u, esz);
			if (p_active(p, i, esz))
				z_put(&res, i, esz,
						c64_fp_arithmetic(c, C64_H_FADD, esz, a0, rot270 ? b1 : (b1 ^ sign), 0));
			if (p_active(p, i + 1u, esz))
				z_put(&res, i + 1u, esz,
						c64_fp_arithmetic(c, C64_H_FADD, esz, a1, rot270 ? (b0 ^ sign) : b0, 0));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff208000u) == 0x64000000u && is_fp) {
		unsigned rot = (w >> 13) & 3u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
		uint16_t p = e->sve_p[pg];
		uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
		for (unsigned i = 0; i < count; i += 2u) {
			uint64_t n_re = z_lane(vn, i, esz), n_im = z_lane(vn, i + 1u, esz);
			uint64_t m_re = z_lane(vm, i, esz), m_im = z_lane(vm, i + 1u, esz);
			uint64_t e1 = (rot & 1u) ? n_im : n_re;
			uint64_t e2 = rot == 0u ? m_re
						: rot == 1u ? (m_im ^ sign)
						: rot == 2u ? (m_re ^ sign)
									: m_im;
			uint64_t e4 = rot == 0u ? m_im
						: rot == 1u ? m_re
						: rot == 2u ? (m_im ^ sign)
									: (m_re ^ sign);
			if (p_active(p, i, esz))
				z_put(&res, i, esz,
						c64_fp_arithmetic(c, C64_H_FMADD, esz, e1, e2, z_lane(vd, i, esz)));
			if (p_active(p, i + 1u, esz))
				z_put(&res, i + 1u, esz,
						c64_fp_arithmetic(c, C64_H_FMADD, esz, e1, e4, z_lane(vd, i + 1u, esz)));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 12. SVE FTMAD (0x65108000) */
	if ((w & 0xff38fc00u) == 0x65108000u && is_fp) { /* FTMAD */
		static const uint16_t sin_f16[8] = {
			0x3c00u, 0xb155u, 0x2030u, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u,
		};
		static const uint16_t cos_f16[8] = {
			0x3c00u, 0xb800u, 0x293au, 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x0000u,
		};
		static const uint32_t sin_f32[8] = {
			0x3f800000u, 0xbe2aaaabu, 0x3c088886u, 0xb95008b9u,
			0x36369d6du, 0x00000000u, 0x00000000u, 0x00000000u,
		};
		static const uint32_t cos_f32[8] = {
			0x3f800000u, 0xbf000000u, 0x3d2aaaa6u, 0xbab60705u,
			0x37cd37ccu, 0x00000000u, 0x00000000u, 0x00000000u,
		};
		static const uint64_t sin_f64[8] = {
			UINT64_C(0x3ff0000000000000), UINT64_C(0xbfc5555555555543),
			UINT64_C(0x3f8111111110f30c), UINT64_C(0xbf2a01a019b92fc6),
			UINT64_C(0x3ec71de351f3d22b), UINT64_C(0xbe5ae5e2b60f7b91),
			UINT64_C(0x3de5d8408868552f), UINT64_C(0x0000000000000000),
		};
		static const uint64_t cos_f64[8] = {
			UINT64_C(0x3ff0000000000000), UINT64_C(0xbfe0000000000000),
			UINT64_C(0x3fa5555555555536), UINT64_C(0xbf56c16c16c13a0b),
			UINT64_C(0x3efa01a019b1e8d8), UINT64_C(0xbe927e4f7282f468),
			UINT64_C(0x3e21ee96d2641b13), UINT64_C(0xbda8f76380fbb401),
		};
		unsigned imm3 = (w >> 16) & 7u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vd, i, esz), b = z_lane(vn, i, esz);
			bool is_cos = (b & sign) != 0;
			uint64_t b_pos = b & ~sign;
			uint64_t cb = esz == 2u ? (is_cos ? cos_f16[imm3] : sin_f16[imm3])
						: esz == 4u ? (is_cos ? cos_f32[imm3] : sin_f32[imm3])
						: (is_cos ? cos_f64[imm3] : sin_f64[imm3]);
			z_put(&res, i, esz, c64_fp_arithmetic(c, C64_H_FMADD, esz, a, b_pos, cb));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 13. SVE2 FCVTLT / FCVTNT / FCVTXNT (0x6400a000) */
	if ((w & 0xff3ce000u) == 0x6408a000u) {
		unsigned op = (w >> 16) & 3u;
		unsigned ssz = 0, dsz = 0, csz = 0;
		bool is_lt = false, is_odd = false;
		if (sz_bits == 2u && op == 1u) { /* FCVTLT S<-H */
			ssz = 2u; dsz = 4u; csz = 4u; is_lt = true;
		} else if (sz_bits == 3u && op == 3u) { /* FCVTLT D<-S */
			ssz = 4u; dsz = 8u; csz = 8u; is_lt = true;
		} else if (sz_bits == 2u && op == 0u) { /* FCVTNT H<-S */
			ssz = 4u; dsz = 2u; csz = 4u;
		} else if (sz_bits == 3u && op == 2u) { /* FCVTNT S<-D */
			ssz = 8u; dsz = 4u; csz = 8u;
		} else if (sz_bits == 0u && op == 2u) { /* FCVTXNT S<-D */
			ssz = 8u; dsz = 4u; csz = 8u; is_odd = true;
		}
		if (csz) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			unsigned ccnt = 16u / csz;
			for (unsigned i = 0; i < ccnt; ++i) {
				if (!p_active(p, i, csz))
					continue;
				if (is_lt) {
					uint64_t a = z_lane(vn, 2u * i + 1u, ssz);
					z_put(&res, i, dsz, c64_fp_precision(c, ssz, dsz, a));
				} else {
					uint64_t a = z_lane(vn, i, ssz);
					uint64_t r = is_odd ? c64_fp_fcvtxn(c, a) : c64_fp_precision(c, ssz, dsz, a);
					z_put(&res, 2u * i + 1u, dsz, r);
				}
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 14. SVE2 FCMLA indexed (0x64a01000 .H, 0x64e01000 .S) */
	if ((w & 0xffa0f000u) == 0x64a01000u) {
		bool is_s = (w & (1u << 22)) != 0;
		unsigned fesz = is_s ? 4u : 2u;
		unsigned fcnt = 16u / fesz;
		unsigned zm_reg = is_s ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		unsigned idx = is_s ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
		unsigned rot = (w >> 10) & 3u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = vd;
		uint64_t sign = UINT64_C(1) << (fesz * 8u - 1u);
		uint64_t m_re = z_lane(vm, 2u * idx, fesz), m_im = z_lane(vm, 2u * idx + 1u, fesz);
		uint64_t e2 = rot == 0u ? m_re
					: rot == 1u ? (m_im ^ sign)
					: rot == 2u ? (m_re ^ sign)
								: m_im;
		uint64_t e4 = rot == 0u ? m_im
					: rot == 1u ? m_re
					: rot == 2u ? (m_im ^ sign)
								: (m_re ^ sign);
		for (unsigned i = 0; i < fcnt; i += 2u) {
			uint64_t n_re = z_lane(vn, i, fesz), n_im = z_lane(vn, i + 1u, fesz);
			uint64_t e1 = (rot & 1u) ? n_im : n_re;
			z_put(&res, i, fesz, sve_fp_arith(c, C64_H_FMADD, fesz, e1, e2, z_lane(vd, i, fesz)));
			z_put(&res, i + 1u, fesz,
					sve_fp_arith(c, C64_H_FMADD, fesz, e1, e4, z_lane(vd, i + 1u, fesz)));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 15. SVE2 FMLALB/T, FMLSLB/T (vec 0x64a08000/a000, indexed 0x64a04000/6000) */
	if ((w & 0xffe0d800u) == 0x64a08000u || (w & 0xffe0d000u) == 0x64a04000u) {
		bool indexed = (w & (1u << 14)) != 0;
		bool is_sub = (w & (1u << 13)) != 0;
		unsigned top = (w >> 10) & 1u;
		unsigned zm_reg = indexed ? ((w >> 16) & 7u) : rm;
		unsigned idx = indexed ? ((((w >> 19) & 3u) << 1) | ((w >> 11) & 1u)) : 0u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		c64_helper_id fop = is_sub ? C64_H_FMSUB : C64_H_FMADD;
		uint64_t eb_idx = indexed ? c64_fp_precision(c, 2u, 4u, z_lane(vm, idx, 2u)) : 0u;
		for (unsigned i = 0; i < 4u; ++i) {
			uint64_t ea = c64_fp_precision(c, 2u, 4u, z_lane(vn, 2u * i + top, 2u));
			uint64_t eb = indexed ? eb_idx : c64_fp_precision(c, 2u, 4u, z_lane(vm, 2u * i + top, 2u));
			z_put(&res, i, 4u, c64_fp_arithmetic(c, fop, 4u, ea, eb, z_lane(vd, i, 4u)));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

c64_exit_kind c64_sve_dispatch_fp(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_exit_kind out = C64_EXIT_UNSUPPORTED;
	if (sve_fp_bf16_arith(e, h, w, ok, &out))
		return out;
	if (sve_fp_unary(e, h, w, ok, &out))
		return out;
	if (sve_fp_cmp_complex(e, h, w, ok, &out))
		return out;
	return C64_EXIT_UNSUPPORTED;
}
