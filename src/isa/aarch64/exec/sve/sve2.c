#include "isa/aarch64/exec/sve/internal.h"

static bool sve2_dot_widen(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *exit_out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)bits; (void)count;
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
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffa0e000u) == 0x44a00000u) { /* Indexed SDOT/UDOT/USDOT/SUDOT */
		unsigned op = (w >> 10) & 7u;
		bool is_d = (w & (1u << 22)) != 0;
		/* 0:SDOT, 1:UDOT, 6:USDOT(.S), 7:SUDOT(.S); others (2..5) fall through to MLA/SQRDMLAH */
		if (op == 0u || op == 1u || (!is_d && (op == 6u || op == 7u))) {
			unsigned dsz = is_d ? 8u : 4u;
			unsigned ssz = dsz / 4u;
			unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			unsigned idx = is_d ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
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
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 2. SMMLA / UMMLA / USMMLA (0x45009800, 0x45c09800, 0x45809800) */
	if ((w & 0xff20fc00u) == 0x45009800u && sz_bits != 1u) {
		bool a_uns = (sz_bits == 2u || sz_bits == 3u);
		bool b_uns = (sz_bits == 3u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 3. SABA / UABA (0x4500f800) */
	if ((w & 0xff20f800u) == 0x4500f800u) {
		bool uns = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 4. SVE2 widening long/wide/abdl/mul/pmull/sqdmull (0x45000000..7c00),
		SADDLBT/SSUBLBT/SSUBLTB (0x45008000..8c00), SABALB/T/UABALB/T (0x4500c000..cc00),
		ADDHNB/T/RADDHNB/T/SUBHNB/T/RSUBHNB/T (0x45206000..7c00) */
	if ((w & 0xff208000u) == 0x45000000u) {
		unsigned op3 = (w >> 12) & 7u;
		unsigned sub = (w >> 10) & 3u; /* bit11=uns, bit10=top */
		bool uns = (sub & 2u) != 0;
		bool top = (sub & 1u) != 0;
		if (op3 == 0u || op3 == 1u || op3 == 3u || op3 == 4u || op3 == 5u || op3 == 6u ||
			op3 == 7u) {
			if (esz == 1u)
				{ *exit_out = C64_EXIT_UNSUPPORTED; return true; }
			if (op3 == 6u && uns && esz == 4u)
				{ *exit_out = C64_EXIT_UNSUPPORTED; return true; } /* PMULLB/T only H/D */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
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
				else if (op3 == 3u) { /* SABDLB/T, UABDLB/T */
					if (uns)
						r = a > b ? a - b : b - a;
					else {
						int64_t sa = (int64_t)a, sb = (int64_t)b;
						r = sa > sb ? (uint64_t)(sa - sb) : (uint64_t)(sb - sa);
					}
				} else if (op3 == 7u)
					r = a * b;
				else if (op3 == 6u && !uns) { /* SQDMULLB/T */
					int64_t p = (int64_t)a * (int64_t)b;
					if (esz == 8u && p == (INT64_C(1) << 62))
						r = (uint64_t)INT64_MAX;
					else if (esz == 4u && p == (INT64_C(1) << 30))
						r = (uint64_t)INT32_MAX;
					else if (esz == 2u && p == (INT64_C(1) << 14))
						r = (uint64_t)INT16_MAX;
					else
						r = (uint64_t)(p * 2);
				} else
					r = sve_poly_mul(z_lane(vn, 2u * i + (top ? 1u : 0u), ssz), b_raw, ssz * 8u);
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff20f000u) == 0x45008000u && esz >= 2u) { /* SADDLBT / SSUBLBT / SSUBLTB */
		unsigned sub = (w >> 10) & 3u;
		if (sub != 1u) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
			}
			unsigned ssz = esz / 2u;
			c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				uint64_t a = c64_sign_extend(z_lane(vn, 2u * i + (sub == 3u ? 1u : 0u), ssz), ssz * 8u);
				uint64_t b = c64_sign_extend(z_lane(vm, 2u * i + (sub == 3u ? 0u : 1u), ssz), ssz * 8u);
				z_put(&res, i, esz, sub == 0u ? (a + b) : (a - b));
			}
			c->v[rd] = res;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff20f000u) == 0x4500c000u && esz >= 2u) { /* SABALB/T, UABALB/T */
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		unsigned ssz = esz / 2u;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a_raw = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
			uint64_t b_raw = z_lane(vm, 2u * i + (top ? 1u : 0u), ssz);
			uint64_t diff;
			if (uns)
				diff = a_raw > b_raw ? a_raw - b_raw : b_raw - a_raw;
			else {
				int64_t sa = (int64_t)c64_sign_extend(a_raw, ssz * 8u);
				int64_t sb = (int64_t)c64_sign_extend(b_raw, ssz * 8u);
				diff = sa > sb ? (uint64_t)(sa - sb) : (uint64_t)(sb - sa);
			}
			z_put(&res, i, esz, z_lane(vd, i, esz) + diff);
		}
		c->v[rd] = res;
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff20e000u) == 0x45206000u && esz >= 2u) { /* ADDHNB/T, RADDHNB/T, SUBHNB/T, RSUBHNB/T */
		bool is_sub = (w & (1u << 12)) != 0;
		bool rnd = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm) | (top ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		unsigned dsz = esz / 2u;
		uint64_t rconst = rnd ? (UINT64_C(1) << (dsz * 8u - 1u)) : 0u;
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = top ? c->v[rd] : (c64_vector128){0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
			uint64_t r = is_sub ? (a - b + rconst) : (a + b + rconst);
			z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r >> (dsz * 8u));
		}
		c->v[rd] = res;
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff20e000u) == 0x44004000u) { /* SMLALB/T, UMLALB/T, SMLSLB/T, UMLSLB/T */
		if (esz == 1u)
			{ *exit_out = C64_EXIT_UNSUPPORTED; return true; }
		bool is_sub = (w & (1u << 12)) != 0;
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve2_halving_narrow(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *exit_out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)bits; (void)count;
	/* 5. SVE2 predicated halving/saturating (0x44108000) & pairwise (0x4410a000) */
	if ((w & 0xff30e000u) == 0x44108000u) {
		unsigned op = (w >> 16) & 15u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
			} else if (op == 2u || op == 6u) { /* SHSUB / SHSUBR */
				uint64_t x = op == 6u ? b : a, y = op == 6u ? a : b;
				if (bits < 64u) {
					int64_t d = (int64_t)c64_sign_extend(x, bits) -
								(int64_t)c64_sign_extend(y, bits);
					r = d >= 0 ? ((uint64_t)d >> 1) : ~((~(uint64_t)d) >> 1);
				} else {
					int64_t sa = (int64_t)x, sb = (int64_t)y;
					int64_t half = (sa >> 1) - (sb >> 1) - ((!(sa & 1) && (sb & 1)) ? 1 : 0);
					r = (uint64_t)half;
				}
			} else if (op == 3u || op == 7u) { /* UHSUB / UHSUBR */
				uint64_t x = op == 7u ? b : a, y = op == 7u ? a : b;
				r = (x >> 1) - (y >> 1) - ((!(x & 1u) && (y & 1u)) ? 1u : 0u);
			} else if (op == 8u) {
				r = sve_sqadd(a, b, bits);
			} else if (op == 9u) {
				r = sve_uqadd(a, b, bits);
			} else if (op == 10u) {
				r = sve_sqsub(a, b, bits);
			} else if (op == 11u) {
				r = sve_uqsub(a, b);
			} else if (op == 12u) { /* SUQADD */
				if (bits == 64u) {
					int64_t sa = (int64_t)a;
					if (sa >= 0)
						r = (b > (uint64_t)(INT64_MAX - sa)) ? (uint64_t)INT64_MAX : (a + b);
					else {
						uint64_t neg = (uint64_t)(-(sa + 1)) + 1u;
						if (b >= neg)
							r = (b - neg > (uint64_t)INT64_MAX) ? (uint64_t)INT64_MAX : (b - neg);
						else
							r = a + b;
					}
				} else {
					int64_t sa = (int64_t)c64_sign_extend(a, bits);
					r = sve_sat_signed(sa + (int64_t)b, bits);
				}
			} else if (op == 13u) { /* USQADD */
				int64_t sb = (int64_t)c64_sign_extend(b, bits);
				uint64_t umax = c64_low_mask(bits);
				if (sb >= 0)
					r = ((uint64_t)sb > umax - a) ? umax : (a + (uint64_t)sb);
				else {
					uint64_t neg = (uint64_t)(-(sb + 1)) + 1u;
					r = a < neg ? 0u : (a - neg);
				}
			} else if (op == 14u) { /* SQSUBR */
				r = sve_sqsub(b, a, bits);
			} else { /* UQSUBR (op == 15) */
				r = sve_uqsub(b, a);
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff38e000u) == 0x4410a000u) { /* ADDP/SMAXP/UMAXP/SMINP/UMINP */
		unsigned op = (w >> 16) & 7u;
		if (op != 1u && !(op >= 4u && op <= 7u))
			{ *exit_out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			c64_vector128 src = (i & 1u) ? vn : vd;
			unsigned pair = i & ~1u;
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 6. SVE2 SQXTNB/T, UQXTNB/T, SQXTUNB/T (0x45204000..5400),
		SHRNB/T, RSHRNB/T, SQSHRNB/T, SQRSHRNB/T, UQSHRNB/T, UQRSHRNB/T,
		SQSHRUNB/T, SQRSHRUNB/T (0x45200000..3c00), SSHLLB/T, USHLLB/T (0x4500a000..ac00) */
	if ((w & 0xffa7e000u) == 0x45204000u) {
		unsigned tsz = ((w >> 20) & 4u) | ((w >> 19) & 3u);
		unsigned dsz = tsz == 1u ? 1u : tsz == 2u ? 2u : tsz == 4u ? 4u : 0u;
		bool is_un = (w & (1u << 12)) != 0;
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		if (dsz && !(is_un && uns)) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
			}
			unsigned ssz = dsz * 2u, scnt = 16u / ssz;
			uint64_t umax = c64_low_mask(dsz * 8u);
			c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
			for (unsigned i = 0; i < scnt; ++i) {
				uint64_t a = z_lane(vn, i, ssz), r;
				if (is_un) {
					int64_t sa = (int64_t)c64_sign_extend(a, ssz * 8u);
					r = sa < 0 ? 0u : ((uint64_t)sa > umax ? umax : (uint64_t)sa);
				} else if (uns) {
					r = a > umax ? umax : a;
				} else {
					int64_t sa = (int64_t)c64_sign_extend(a, ssz * 8u);
					r = sve_sat_signed(sa, dsz * 8u);
				}
				z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
			}
			c->v[rd] = res;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff20c000u) == 0x45200000u && ((w >> 12) & 3u) <= 3u) {
		unsigned op2 = (w >> 12) & 3u; /* 0:SQSHRUN, 1:SHRN, 2:SQSHRN, 3:UQSHRN */
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned dsz = 0, sh = 0;
		if (sve_decode_tszh_imm(tsz_imm, &dsz, &sh, false) && dsz < 8u) {
			bool round = (w & (1u << 11)) != 0;
			bool top = (w & (1u << 10)) != 0;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
			}
			unsigned ssz = dsz * 2u, scnt = 16u / ssz;
			uint64_t umax = c64_low_mask(dsz * 8u);
			c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
			for (unsigned i = 0; i < scnt; ++i) {
				uint64_t a = z_lane(vn, i, ssz), r;
				if (op2 == 1u) { /* SHRNB/T, RSHRNB/T */
					r = (a >> sh) + (round && sh > 0u ? ((a >> (sh - 1u)) & 1u) : 0u);
				} else if (op2 == 3u) { /* UQSHRNB/T, UQRSHRNB/T */
					uint64_t q = (a >> sh) + (round && sh > 0u ? ((a >> (sh - 1u)) & 1u) : 0u);
					r = q > umax ? umax : q;
				} else { /* SQSHRUNB/T (0) or SQSHRNB/T (2) */
					int64_t sa = (int64_t)c64_sign_extend(a, ssz * 8u);
					int64_t q = sa >= 0 ? (int64_t)((uint64_t)sa >> sh)
										: (int64_t)~((~(uint64_t)sa) >> sh);
					if (round && sh > 0u && (((uint64_t)sa >> (sh - 1u)) & 1u))
						q += 1;
					if (op2 == 0u)
						r = q < 0 ? 0u : ((uint64_t)q > umax ? umax : (uint64_t)q);
					else
						r = sve_sat_signed(q, dsz * 8u);
				}
				z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
			}
			c->v[rd] = res;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff20f000u) == 0x4500a000u) { /* SSHLLB/T, USHLLB/T */
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (sve_decode_tszh_imm(tsz_imm, &ssz, &sh, true) && ssz < 8u) {
			bool uns = (w & (1u << 11)) != 0;
			bool top = (w & (1u << 10)) != 0;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				{ *exit_out = C64_EXIT_BLOCK; return true; }
			}
			unsigned dsz = ssz * 2u, dcnt = 16u / dsz;
			c64_vector128 vn = c->v[rn], res = {0};
			for (unsigned i = 0; i < dcnt; ++i) {
				uint64_t a = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
				if (!uns)
					a = c64_sign_extend(a, ssz * 8u);
				z_put(&res, i, dsz, a << sh);
			}
			c->v[rd] = res;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
	}

	return false;
}

static bool sve2_shift_match(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *exit_out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)bits; (void)count;
	/* 7. SVE2 SSRA/USRA/SRSRA/URSRA/SRI/SLI (0x4500e000..f400) */
	if ((w & 0xff20e000u) == 0x4500e000u) {
		bool is_si = (w & (1u << 12)) != 0;
		bool rnd = !is_si && ((w & (1u << 11)) != 0);
		bool op2 = (w & (1u << 10)) != 0;
		if (is_si && ((w & (1u << 11)) != 0))
			{ *exit_out = C64_EXIT_UNSUPPORTED; return true; }
		bool is_left = is_si && op2;
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			{ *exit_out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		unsigned sbits = ssz * 8u, scnt = 16u / ssz;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < scnt; ++i) {
			uint64_t d = z_lane(vd, i, ssz), a = z_lane(vn, i, ssz), r = 0;
			if (!is_si) { /* SSRA / USRA / SRSRA / URSRA */
				uint64_t shifted;
				if (op2) {
					if (sh >= sbits)
						shifted = (rnd && sh == sbits) ? ((a >> (sbits - 1u)) & 1u) : 0u;
					else
						shifted = (a >> sh) + (rnd ? ((a >> (sh - 1u)) & 1u) : 0u);
				} else {
					int64_t sa = (int64_t)c64_sign_extend(a, sbits);
					if (sh >= sbits)
						shifted = rnd ? 0u : (sa < 0 ? UINT64_MAX : 0u);
					else {
						uint64_t q = sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh);
						shifted = q + (rnd ? (((uint64_t)sa >> (sh - 1u)) & 1u) : 0u);
					}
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 8. SVE2 SQRDMLAH / SQRDMLSH (0x44007000) */
	if ((w & 0xff20f800u) == 0x44007000u) {
		bool sub = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 9. SVE2 ADCLB/T, SBCLB/T (0x4500d000) */
	if ((w & 0xff20f800u) == 0x4500d000u) {
		bool is_sub = (w & (1u << 23)) != 0;
		bool is_64 = (w & (1u << 22)) != 0;
		bool top = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		unsigned lsz = is_64 ? 8u : 4u;
		unsigned pairs = is_64 ? 1u : 2u;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned p = 0; p < pairs; ++p) {
			uint64_t a = z_lane(vd, 2u * p, lsz);
			uint64_t b = z_lane(vn, 2u * p + (top ? 1u : 0u), lsz);
			uint64_t cin = z_lane(vm, 2u * p + 1u, lsz) & 1u;
			uint64_t sum, cout;
			if (is_64) {
				if (is_sub)
					b = ~b;
				uint64_t t = a + b;
				uint64_t c1 = t < a ? 1u : 0u;
				sum = t + cin;
				uint64_t c2 = sum < t ? 1u : 0u;
				cout = c1 | c2;
			} else {
				if (is_sub)
					b = (~b) & 0xffffffffu;
				uint64_t full = a + b + cin;
				sum = full & 0xffffffffu;
				cout = (full >> 32) & 1u;
			}
			z_put(&res, 2u * p, lsz, sum);
			z_put(&res, 2u * p + 1u, lsz, cout);
		}
		c->v[rd] = res;
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 10. SVE2 MATCH / NMATCH (0x45208000) */
	if ((w & 0xff20e000u) == 0x45208000u && (esz == 1u || esz == 2u)) {
		bool neg = (w & (1u << 4)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_state |= C64_H_NZCV;
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 11. SVE2 HISTCNT (0x4520c000) & HISTSEG (0x4520a000) */
	if ((w & 0xff20e000u) == 0x4520c000u && esz >= 4u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0fc00u) == 0x4520a000u) { /* HISTSEG */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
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
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	/* 12. SVE2 EORTB / EORBT (0x45009000) */
	if ((w & 0xff20f800u) == 0x45009000u) {
		bool is_tb = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *exit_out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz);
			uint64_t b = z_lane(vm, i, esz);
			uint64_t v = is_tb ? (a ^ (b >> (bits / 2u))) : (a ^ (b << (bits / 2u)));
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		{ *exit_out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

c64_exit_kind c64_sve_dispatch_sve2(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_exit_kind out = C64_EXIT_UNSUPPORTED;
	if (sve2_dot_widen(e, h, w, ok, &out))
		return out;
	if (sve2_halving_narrow(e, h, w, ok, &out))
		return out;
	if (sve2_shift_match(e, h, w, ok, &out))
		return out;
	return c64_sve_dispatch_sve2_ext(e, h, w, ok);
}
