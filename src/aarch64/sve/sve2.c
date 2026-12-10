#include "aarch64/sve/internal.h"

c64_exit_kind c64_sve_dispatch_sve2(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	/* 1. SDOT / UDOT / USDOT (unindexed & indexed) */
	if ((w & 0xffa0f800u) == 0x44800000u || (w & 0xffe0fc00u) == 0x44807800u) {
		/* 0x44800000=SDOT(.S/.D), 0x44800400=UDOT(.S/.D), 0x44807800=USDOT(.S) */
		bool is_us = (w & 0x00007800u) == 0x00007800u;
		bool is_u = !is_us && ((w & (1u << 10)) != 0);
		unsigned dsz = (w & (1u << 22)) ? 8u : 4u;
		unsigned ssz = dsz / 4u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		unsigned dcnt = 16u / dsz;
		for (unsigned i = 0; i < dcnt; ++i) {
			uint64_t sum = z_lane(vd, i, dsz);
			for (unsigned k = 0; k < 4u; ++k) {
				uint64_t a = z_lane(vn, 4u * i + k, ssz);
				uint64_t b = z_lane(vm, 4u * i + k, ssz);
				int64_t va = (is_u || is_us) ? (int64_t)a : (int64_t)c64_sign_extend(a, ssz * 8u);
				int64_t vb = is_u ? (int64_t)b : (int64_t)c64_sign_extend(b, ssz * 8u);
				sum += (uint64_t)(va * vb);
			}
			z_put(&res, i, dsz, sum);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffa0e000u) == 0x44a00000u) { /* Indexed SDOT/UDOT/USDOT/SUDOT */
		unsigned op = (w >> 10) & 7u;
		/* 0:SDOT, 1:UDOT, 6:USDOT, 7:SUDOT */
		if (op != 0u && op != 1u && op != 6u && op != 7u)
			return C64_EXIT_UNSUPPORTED;
		bool is_d = (w & (1u << 22)) != 0;
		if (is_d && op >= 6u)
			return C64_EXIT_UNSUPPORTED;
		unsigned dsz = is_d ? 8u : 4u;
		unsigned ssz = dsz / 4u;
		unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		unsigned idx = is_d ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
		unsigned dcnt = 16u / dsz;
		for (unsigned i = 0; i < dcnt; ++i) {
			uint64_t sum = z_lane(vd, i, dsz);
			for (unsigned k = 0; k < 4u; ++k) {
				uint64_t a = z_lane(vn, 4u * i + k, ssz);
				uint64_t b = z_lane(vm, 4u * idx + k, ssz);
				bool a_u = (op == 1u || op == 6u);
				bool b_u = (op == 1u || op == 7u);
				int64_t va = a_u ? (int64_t)a : (int64_t)c64_sign_extend(a, ssz * 8u);
				int64_t vb = b_u ? (int64_t)b : (int64_t)c64_sign_extend(b, ssz * 8u);
				sum += (uint64_t)(va * vb);
			}
			z_put(&res, i, dsz, sum);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 2. SMMLA / UMMLA / USMMLA (0x45009800, 0x45c09800, 0x45809800) */
	if ((w & 0xff20fc00u) == 0x45009800u && sz_bits != 1u) {
		bool a_uns = (sz_bits == 2u || sz_bits == 3u);
		bool b_uns = (sz_bits == 3u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned r = 0; r < 2u; ++r) {
			for (unsigned k = 0; k < 2u; ++k) {
				uint32_t sum = (uint32_t)z_lane(vd, 2u * r + k, 4u);
				for (unsigned j = 0; j < 8u; ++j) {
					uint8_t ba = (uint8_t)z_lane(vn, 8u * r + j, 1u);
					uint8_t bb = (uint8_t)z_lane(vm, 8u * k + j, 1u);
					int32_t va = a_uns ? (int32_t)ba : (int32_t)(int8_t)ba;
					int32_t vb = b_uns ? (int32_t)bb : (int32_t)(int8_t)bb;
					sum += (uint32_t)(va * vb);
				}
				z_put(&res, 2u * r + k, 4u, sum);
			}
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 3. SABA / UABA (0x4500f800) */
	if ((w & 0xff20f800u) == 0x4500f800u) {
		bool uns = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), diff;
			if (uns)
				diff = a > b ? a - b : b - a;
			else {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				int64_t sb = (int64_t)c64_sign_extend(b, bits);
				diff = sa > sb ? (uint64_t)sa - (uint64_t)sb : (uint64_t)sb - (uint64_t)sa;
			}
			z_put(&res, i, esz, z_lane(vd, i, esz) + diff);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 4. SVE2 widening long/wide/mul/pmull (0x45000000..0x45007c00) & MLA/MLS long (0x44004000..5c00) */
	if ((w & 0xff208000u) == 0x45000000u && ((w >> 12) & 7u) <= 7u) {
		unsigned op3 = (w >> 12) & 7u;
		unsigned sub = (w >> 10) & 3u; /* bit11=uns, bit10=top */
		bool uns = (sub & 2u) != 0;
		bool top = (sub & 1u) != 0;
		if (op3 == 0u || op3 == 1u || op3 == 4u || op3 == 5u || op3 == 7u ||
			(op3 == 6u && uns)) {
			if (esz == 1u)
				return C64_EXIT_UNSUPPORTED;
			if (op3 == 6u && esz == 4u)
				return C64_EXIT_UNSUPPORTED; /* PMULLB/T only H/D/Q */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			unsigned ssz = esz / 2u;
			c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				uint64_t b_raw = z_lane(vm, 2u * i + (top ? 1u : 0u), ssz);
				uint64_t b = uns ? b_raw : c64_sign_extend(b_raw, ssz * 8u);
				uint64_t a;
				if (op3 == 4u || op3 == 5u) {
					a = z_lane(vn, i, esz);
				} else {
					uint64_t a_raw = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
					a = uns ? a_raw : c64_sign_extend(a_raw, ssz * 8u);
				}
				uint64_t r = 0;
				if (op3 == 0u || op3 == 4u)
					r = a + b;
				else if (op3 == 1u || op3 == 5u)
					r = a - b;
				else if (op3 == 7u)
					r = a * b;
				else
					r = sve_poly_mul(z_lane(vn, 2u * i + (top ? 1u : 0u), ssz), b_raw, ssz * 8u);
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}
	if ((w & 0xff20e000u) == 0x44004000u) { /* SMLALB/T, UMLALB/T, SMLSLB/T, UMLSLB/T */
		if (esz == 1u)
			return C64_EXIT_UNSUPPORTED;
		bool is_sub = (w & (1u << 12)) != 0;
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned ssz = esz / 2u;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
			uint64_t b = z_lane(vm, 2u * i + (top ? 1u : 0u), ssz);
			if (!uns) {
				a = c64_sign_extend(a, ssz * 8u);
				b = c64_sign_extend(b, ssz * 8u);
			}
			uint64_t p = a * b;
			uint64_t d = z_lane(vd, i, esz);
			z_put(&res, i, esz, is_sub ? d - p : d + p);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 5. SVE2 predicated halving/saturating (0x44108000) & pairwise (0x4410a000) */
	if ((w & 0xff30e000u) == 0x44108000u) {
		unsigned op = (w >> 16) & 15u;
		if (op == 6u || op == 7u || op >= 12u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t a = z_lane(vd, i, esz), b = z_lane(vn, i, esz), r = 0;
			if (op == 0u || op == 4u) { /* SHADD / SRHADD */
				uint64_t rnd = (op == 4u) ? 1u : 0u;
				if (bits < 64u) {
					int64_t sum = (int64_t)c64_sign_extend(a, bits) +
									(int64_t)c64_sign_extend(b, bits) + (int64_t)rnd;
					r = sum >= 0 ? ((uint64_t)sum >> 1) : ~((~(uint64_t)sum) >> 1);
				} else {
					int64_t sa = (int64_t)a, sb = (int64_t)b;
					int64_t half = (sa >> 1) + (sb >> 1) + ((sa & 1) && (sb & 1) ? 1 : 0);
					if (rnd && ((sa ^ sb) & 1))
						half += 1;
					r = (uint64_t)half;
				}
			} else if (op == 1u || op == 5u) { /* UHADD / URHADD */
				uint64_t rnd = (op == 5u) ? 1u : 0u;
				r = (a >> 1) + (b >> 1) + (((a & 1u) + (b & 1u) + rnd) >> 1);
			} else if (op == 2u) { /* SHSUB */
				if (bits < 64u) {
					int64_t d = (int64_t)c64_sign_extend(a, bits) -
								(int64_t)c64_sign_extend(b, bits);
					r = d >= 0 ? ((uint64_t)d >> 1) : ~((~(uint64_t)d) >> 1);
				} else {
					int64_t sa = (int64_t)a, sb = (int64_t)b;
					int64_t half = (sa >> 1) - (sb >> 1) - ((!(sa & 1) && (sb & 1)) ? 1 : 0);
					r = (uint64_t)half;
				}
			} else if (op == 3u) { /* UHSUB */
				r = (a >> 1) - (b >> 1) - ((!(a & 1u) && (b & 1u)) ? 1u : 0u);
			} else if (op == 8u) {
				r = sve_sqadd(a, b, bits);
			} else if (op == 9u) {
				r = sve_uqadd(a, b, bits);
			} else if (op == 10u) {
				r = sve_sqsub(a, b, bits);
			} else {
				r = sve_uqsub(a, b);
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff38e000u) == 0x4410a000u) { /* ADDP/SMAXP/UMAXP/SMINP/UMINP */
		unsigned op = (w >> 16) & 7u;
		if (op != 1u && !(op >= 4u && op <= 7u))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			unsigned half = count / 2u;
			c64_vector128 src = i < half ? vd : vn;
			unsigned pair = 2u * (i % half);
			uint64_t a = z_lane(src, pair, esz), b = z_lane(src, pair + 1u, esz), r = 0;
			int64_t sa = (int64_t)c64_sign_extend(a, bits);
			int64_t sb = (int64_t)c64_sign_extend(b, bits);
			if (op == 1u)
				r = a + b;
			else if (op == 4u)
				r = sa > sb ? a : b;
			else if (op == 5u)
				r = a > b ? a : b;
			else if (op == 6u)
				r = sa < sb ? a : b;
			else
				r = a < b ? a : b;
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 6. SVE2 SQXTNB/T, UQXTNB/T (0x45204000) & SHRNB/T, RSHRNB/T (0x45201000) */
	if ((w & 0xff27f000u) == 0x45204000u) {
		unsigned tsz = ((w >> 21) & 4u) | ((w >> 19) & 3u);
		unsigned dsz = tsz == 1u ? 1u : tsz == 2u ? 2u : tsz == 4u ? 4u : 0u;
		if (!dsz)
			return C64_EXIT_UNSUPPORTED;
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned ssz = dsz * 2u, scnt = 16u / ssz;
		c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
		for (unsigned i = 0; i < scnt; ++i) {
			uint64_t a = z_lane(vn, i, ssz), r;
			if (uns) {
				uint64_t umax = c64_low_mask(dsz * 8u);
				r = a > umax ? umax : a;
			} else {
				int64_t sa = (int64_t)c64_sign_extend(a, ssz * 8u);
				r = sve_sat_signed(sa, dsz * 8u);
			}
			z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff20f000u) == 0x45201000u) { /* SHRNB/T, RSHRNB/T */
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned dsz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &dsz, &sh, false) || dsz == 8u)
			return C64_EXIT_UNSUPPORTED;
		bool round = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned ssz = dsz * 2u, scnt = 16u / ssz;
		c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
		for (unsigned i = 0; i < scnt; ++i) {
			uint64_t a = z_lane(vn, i, ssz);
			uint64_t r = (a >> sh) + (round && sh > 0u ? ((a >> (sh - 1u)) & 1u) : 0u);
			z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 7. SVE2 SSRA/USRA/SRI/SLI (0x4500e000..f400) */
	if ((w & 0xff00e800u) == 0x4500e000u) {
		bool is_si = (w & (1u << 12)) != 0;
		bool op2 = (w & (1u << 10)) != 0;
		bool is_left = is_si && op2;
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned sbits = ssz * 8u, scnt = 16u / ssz;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < scnt; ++i) {
			uint64_t d = z_lane(vd, i, ssz), a = z_lane(vn, i, ssz), r = 0;
			if (!is_si) { /* SSRA / USRA */
				uint64_t shifted;
				if (op2)
					shifted = sh >= sbits ? 0u : (a >> sh);
				else {
					int64_t sa = (int64_t)c64_sign_extend(a, sbits);
					shifted = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
											: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
				}
				r = d + shifted;
			} else if (is_left) { /* SLI */
				if (sh >= sbits)
					r = d;
				else {
					uint64_t mask = c64_low_mask(sbits) << sh;
					r = (d & ~mask) | ((a << sh) & mask);
				}
			} else { /* SRI */
				if (sh >= sbits)
					r = d;
				else {
					uint64_t mask = c64_low_mask(sbits - sh);
					r = (d & ~mask) | ((a >> sh) & mask);
				}
			}
			z_put(&res, i, ssz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 8. SVE2 SQRDMLAH / SQRDMLSH (0x44007000) */
	if ((w & 0xff20f800u) == 0x44007000u) {
		bool sub = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
			int64_t sb = (int64_t)c64_sign_extend(z_lane(vm, i, esz), bits);
			int64_t sd = (int64_t)c64_sign_extend(z_lane(vd, i, esz), bits);
			uint64_t r = 0;
			if (bits < 64u) {
				int64_t q = sub ? -(sa * sb) : (sa * sb);
				int64_t t = q + (INT64_C(1) << (bits - 2u));
				int64_t addend = t >= 0 ? (int64_t)((uint64_t)t >> (bits - 1u))
										: (int64_t)~((~(uint64_t)t) >> (bits - 1u));
				r = sve_sat_signed(sd + addend, bits);
			} else {
				uint64_t lo = (uint64_t)sa * (uint64_t)sb;
				uint64_t hi = sve_mulh((uint64_t)sa, (uint64_t)sb, 64u, false);
				if (sub) {
					lo = ~lo + 1u;
					hi = ~hi + (lo == 0u ? 1u : 0u);
				}
				uint64_t lo2 = lo + (UINT64_C(1) << 62);
				uint64_t hi2 = hi + (lo2 < lo ? 1u : 0u);
				int64_t addend = (int64_t)((hi2 << 1) | (lo2 >> 63));
				int64_t sum;
				if (__builtin_add_overflow(sd, addend, &sum))
					r = addend > 0 ? INT64_MAX : (UINT64_C(1) << 63);
				else
					r = (uint64_t)sum;
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 9. SVE2 ADCLB/T, SBCLB/T (0x4500d000) */
	if ((w & 0xff20f800u) == 0x4500d000u && (sz_bits == 0u || sz_bits == 2u)) {
		bool is_sub = (sz_bits == 2u);
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < 2u; ++i) {
			uint64_t carry = z_lane(vd, 2u * i, 4u) & 1u;
			uint64_t a = z_lane(vn, 2u * i + (top ? 1u : 0u), 4u);
			uint64_t b = z_lane(vm, 2u * i + (top ? 1u : 0u), 4u);
			if (is_sub)
				b = (~b) & 0xffffffffu;
			uint64_t sum = a + b + carry;
			z_put(&res, i, 8u, sum);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 10. SVE2 MATCH / NMATCH (0x45208000) */
	if ((w & 0xff20e000u) == 0x45208000u && (esz == 1u || esz == 2u)) {
		bool neg = (w & (1u << 4)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_state |= C64_H_NZCV;
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm];
		uint16_t p_g = e->sve_p[pg], res = 0;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p_g, i, esz))
				continue;
			uint64_t a = z_lane(vn, i, esz);
			bool found = false;
			for (unsigned j = 0; j < count; ++j) {
				if (z_lane(vm, j, esz) == a) {
					found = true;
					break;
				}
			}
			p_set(&res, i, esz, neg ? !found : found);
		}
		e->sve_p[rd & 15u] = res;
		sve_pred_test(c, p_g, res, esz);
		return C64_EXIT_BLOCK;
	}

	/* 11. SVE2 HISTCNT (0x4520c000) & HISTSEG (0x4520a000) */
	if ((w & 0xff20e000u) == 0x4520c000u && esz >= 4u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint16_t p_g = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p_g, i, esz))
				continue;
			uint64_t a = z_lane(vn, i, esz);
			uint64_t cnt = 0;
			for (unsigned j = 0; j <= i; ++j)
				if (p_active(p_g, j, esz) && z_lane(vm, j, esz) == a)
					++cnt;
			z_put(&res, i, esz, cnt);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffe0fc00u) == 0x4520a000u) { /* HISTSEG */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < 16u; ++i) {
			uint64_t a = z_lane(vn, i, 1u), cnt = 0;
			for (unsigned j = 0; j < 16u; ++j)
				if (z_lane(vm, j, 1u) == a)
					++cnt;
			z_put(&res, i, 1u, cnt);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 12. SVE2 EORTB / EORBT (0x45009000) */
	if ((w & 0xff20f800u) == 0x45009000u && esz >= 2u) {
		bool is_tb = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz);
			uint64_t b = z_lane(vm, i, esz);
			uint64_t v = is_tb ? (a ^ (b >> (bits / 2u))) : (a ^ (b << (bits / 2u)));
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	return C64_EXIT_UNSUPPORTED;
}

