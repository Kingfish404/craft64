#include "aarch64/sve/internal.h"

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
	case 10: { /* FMULX */
		uint64_t p = c64_fp_arithmetic(c, C64_H_FMUL, esz, a, b, 0);
		if (esz == 4u) {
			float fa, fb;
			uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
			memcpy(&fa, &ua, 4);
			memcpy(&fb, &ub, 4);
			if ((fa == 0.0f && isinf(fb)) || (isinf(fa) && fb == 0.0f))
				return ((a ^ b) & sign) | 0x40000000u; /* ±2.0f */
		} else if (esz == 8u) {
			double da, db;
			memcpy(&da, &a, 8);
			memcpy(&db, &b, 8);
			if ((da == 0.0 && isinf(db)) || (isinf(da) && db == 0.0))
				return ((a ^ b) & sign) | UINT64_C(0x4000000000000000);
		}
		return p;
	}
	case 12: return c64_fp_arithmetic(c, C64_H_FDIV, esz, b, a, 0);
	case 13: return c64_fp_arithmetic(c, C64_H_FDIV, esz, a, b, 0);
	default: return 0;
	}
}

c64_exit_kind c64_sve_dispatch_fp(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned count = 16u / esz;

	/* 1. SVE BF16: BFDOT, BFDOT_ELEM, BFMMLA, BFMLALB/T, BFCVT, BFCVTNT */
	if ((w & 0xffe0fc00u) == 0x64608000u) { /* BFDOT vec */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffe0fc00u) == 0x64604000u) { /* BFDOT elem */
		unsigned zm_reg = (w >> 16) & 7u;
		unsigned idx = (w >> 19) & 3u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffe0fc00u) == 0x6460e400u) { /* BFMMLA */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffe0f800u) == 0x64e08000u) { /* BFMLALB / BFMLALT */
		unsigned top = (w >> 10) & 1u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < 4u; ++i)
			z_put(&res, i, 4u,
					c64_bf16_mla((uint32_t)z_lane(vd, i, 4u),
								(uint16_t)z_lane(vn, 2u * i + top, 2u),
								(uint16_t)z_lane(vm, 2u * i + top, 2u)));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xfeffe000u) == 0x648aa000u) { /* BFCVT (0x658aa000) / BFCVTNT (0x648aa000) */
		bool top = (w & (1u << 24)) == 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}

	/* Require S or D (or H for convert) for remaining FP ops */
	bool is_f32_f64 = (esz == 4u || esz == 8u);

	/* 2. Unpredicated FP binary: FADD/FSUB/FMUL/FRECPS/FRSQRTS (0x65000000) */
	if ((w & 0xff20e000u) == 0x65000000u && is_f32_f64) {
		unsigned op = (w >> 10) & 7u;
		if (op != 0u && op != 1u && op != 2u && op != 6u && op != 7u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), r;
			if (op <= 2u)
				r = sve_fp_bin(c, op, esz, a, b);
			else
				r = c64_fp_recip_step(c, esz, a, b, op == 7u);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 3. Predicated FP binary reg (0x65008000) & imm (0x65188000) */
	if ((w & 0xff30e000u) == 0x65008000u && is_f32_f64) {
		unsigned op = (w >> 16) & 15u;
		if (op == 9u || op == 11u || op >= 14u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, sve_fp_bin(c, op, esz, z_lane(vd, i, esz), z_lane(vn, i, esz)));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff38e3c0u) == 0x65188000u && is_f32_f64) {
		unsigned op = (w >> 16) & 7u;
		unsigned i1 = (w >> 5) & 1u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}

	/* 4. Predicated FP FMA: FMLA/FMLS/FNMLA/FNMLS/FMAD/FMSB/FNMAD/FNMSB (0x65200000) */
	if ((w & 0xff200000u) == 0x65200000u && is_f32_f64) {
		unsigned op3 = (w >> 13) & 7u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		static const c64_helper_id fma_ops[4] = {C64_H_FMADD, C64_H_FMSUB, C64_H_FNMSUB,
												C64_H_FNMADD};
		bool is_mad = (op3 >= 4u);
		c64_helper_id fop = fma_ops[op3 & 3u];
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t d = z_lane(vd, i, esz), n = z_lane(vn, i, esz), m = z_lane(vm, i, esz);
			uint64_t r = is_mad ? c64_fp_arithmetic(c, fop, esz, d, n, m)
								: c64_fp_arithmetic(c, fop, esz, n, m, d);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 5. Indexed FMUL/FMLA/FMLS (0x64200000 / 0x64202000) */
	if (((w & 0xff20f800u) == 0x64200000u || (w & 0xff20fc00u) == 0x64202000u) && is_f32_f64) {
		bool is_mul = (w & (1u << 13)) != 0;
		bool is_sub = !is_mul && ((w & (1u << 10)) != 0);
		unsigned zm_reg = esz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		unsigned idx = esz == 8u ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(zm_reg) | (is_mul ? 0u : vec_bit(rd));
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		uint64_t elem = z_lane(vm, idx, esz);
		c64_helper_id fop = is_mul ? C64_H_FMUL : (is_sub ? C64_H_FMSUB : C64_H_FMADD);
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, c64_fp_arithmetic(c, fop, esz, z_lane(vn, i, esz), elem,
													z_lane(vd, i, esz)));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 6. FP unary: FRINT*, FSQRT, FCVT, SCVTF, UCVTF, FCVTZS, FCVTZU (0x6500a000) */
	if ((w & 0xff20e000u) == 0x6500a000u) {
		unsigned op = (w >> 16) & 31u;
		if ((op <= 7u && op != 5u) || op == 13u) { /* FRINT* / FSQRT */
			if (!is_f32_f64)
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				return C64_EXIT_BLOCK;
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
										: c64_fp_round(c, rmodes[op], esz, a);
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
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
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				return C64_EXIT_BLOCK;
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
			return C64_EXIT_BLOCK;
		}
		if (op >= 16u && op <= 31u) { /* SCVTF / UCVTF / FCVTZS / FCVTZU */
			bool to_int = (op >= 24u);
			bool uns = (op & 1u) != 0;
			unsigned sub = (op >> 1) & 3u;
			unsigned isz = 0, fsz = 0, csz = esz;
			if (sz_bits == 2u && sub == 2u) {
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
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			unsigned ccnt = 16u / csz;
			for (unsigned i = 0; i < ccnt; ++i) {
				if (!p_active(p, i, csz))
					continue;
				uint64_t a = z_lane(vn, i, csz);
				uint64_t r = c64_fp_int_convert(c, fsz, isz, to_int, uns,
												a & c64_low_mask((to_int ? fsz : isz) * 8u));
				z_put(&res, i, csz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 7. FRECPE / FRSQRTE unpredicated (0x650e3000 / 0x650f3000) */
	if ((w & 0xff3efc00u) == 0x650e3000u && is_f32_f64) {
		bool is_sqrt = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, c64_fp_recip(c, esz, z_lane(vn, i, esz), is_sqrt));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 8. FP compares: reg-reg (0x65004000/6000/c000/e000) & reg-zero (0x65102000) */
	if ((w & 0xff204000u) == 0x65004000u && is_f32_f64) {
		unsigned op3 = (w >> 13) & 7u;
		bool o2 = (w & (1u << 4)) != 0;
		if (op3 == 2u || op3 == 3u || op3 == 6u || (op3 == 7u && o2)) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
				h->effects.write_state |= C64_H_FPSR;
				return C64_EXIT_BLOCK;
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
			return C64_EXIT_BLOCK;
		}
	}
	if ((w & 0xff3ce000u) == 0x65102000u && is_f32_f64) { /* FCMP with #0.0 */
		unsigned op = ((w >> 15) & 6u) | ((w >> 4) & 1u);
		if (op == 5u || op == 7u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}

	/* 9. FP reductions: FADDV/FADDA/FMAXV/FMINV/FMAXNMV/FMINNMV (0x65002000) */
	if ((w & 0xff20e000u) == 0x65002000u && is_f32_f64) {
		unsigned op = (w >> 16) & 31u;
		if (op != 0u && op != 24u && !(op >= 4u && op <= 7u))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | (op == 24u ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p_g = e->sve_p[pg];
		uint64_t acc = 0;
		if (op == 24u) {
			acc = z_lane(c->v[rd], 0u, esz);
			for (unsigned i = 0; i < count; ++i)
				if (p_active(p_g, i, esz))
					acc = c64_fp_arithmetic(c, C64_H_FADD, esz, acc, z_lane(vn, i, esz), 0);
		} else {
			uint64_t elems[4];
			uint64_t ident = op == 0u ? 0u
							: op == 4u ? (esz == 4u ? 0x7fc00000u : UINT64_C(0x7ff8000000000000))
							: op == 5u ? (esz == 4u ? 0x7fc00000u : UINT64_C(0x7ff8000000000000))
							: op == 6u ? (esz == 4u ? 0xff800000u : UINT64_C(0xfff0000000000000))
										: (esz == 4u ? 0x7f800000u : UINT64_C(0x7ff0000000000000));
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
					elems[i] = c64_fp_arithmetic(c, fop, esz, elems[2u * i], elems[2u * i + 1u], 0);
			acc = elems[0];
		}
		c->v[rd] = (c64_vector128){.lo = acc, .hi = 0};
		return C64_EXIT_BLOCK;
	}

	/* 10. SVE2 FP pairwise: FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (0x64108000) */
	if ((w & 0xff38e000u) == 0x64108000u && is_f32_f64) {
		unsigned op = (w >> 16) & 7u;
		if (op != 0u && !(op >= 4u && op <= 7u))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
		}
		c64_helper_id fop = op == 0u ? C64_H_FADD
							: op == 4u ? C64_H_FMAXNM
							: op == 5u ? C64_H_FMINNM
							: op == 6u ? C64_H_FMAX
									: C64_H_FMIN;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		unsigned half = count / 2u;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			c64_vector128 src = i < half ? vd : vn;
			unsigned pair = 2u * (i % half);
			z_put(&res, i, esz,
					c64_fp_arithmetic(c, fop, esz, z_lane(src, pair, esz),
									z_lane(src, pair + 1u, esz), 0));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 11. SVE FCADD (0x64008000) & FCMLA (0x64000000, bit15=0, bit14=0, bit13=0/1) */
	if ((w & 0xff3ee000u) == 0x64008000u && is_f32_f64) {
		bool rot270 = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff208000u) == 0x64000000u && is_f32_f64) {
		unsigned rot = (w >> 13) & 3u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return C64_EXIT_BLOCK;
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
		return C64_EXIT_BLOCK;
	}

	return C64_EXIT_UNSUPPORTED;
}

