#include "isa/aarch64/exec/sve/internal.h"

static uint64_t sve2_sqdmulh(uint64_t a, uint64_t b, unsigned bits, bool round) {
	int64_t sa = (int64_t)c64_sign_extend(a, bits);
	int64_t sb = (int64_t)c64_sign_extend(b, bits);
	if (bits < 64u) {
		int64_t smin = -(INT64_C(1) << (bits - 1u));
		if (sa == smin && sb == smin)
			return (UINT64_C(1) << (bits - 1u)) - 1u;
		int64_t p = sa * sb;
		if (round)
			p += INT64_C(1) << (bits - 2u);
		return p >= 0 ? ((uint64_t)p >> (bits - 1u)) : ~((~(uint64_t)p) >> (bits - 1u));
	}
	if (sa == INT64_MIN && sb == INT64_MIN)
		return (uint64_t)INT64_MAX;
	uint64_t lo = (uint64_t)sa * (uint64_t)sb;
	uint64_t hi = sve_mulh((uint64_t)sa, (uint64_t)sb, 64u, false);
	if (round) {
		uint64_t lo2 = lo + (UINT64_C(1) << 62);
		hi += (lo2 < lo ? 1u : 0u);
		lo = lo2;
	}
	return (hi << 1) | (lo >> 63);
}

static uint64_t sve2_sqrdmlah(uint64_t d, uint64_t a, uint64_t b, unsigned bits, bool sub) {
	int64_t sa = (int64_t)c64_sign_extend(a, bits);
	int64_t sb = (int64_t)c64_sign_extend(b, bits);
	int64_t sd = (int64_t)c64_sign_extend(d, bits);
	if (bits < 64u) {
		int64_t q = sub ? -(sa * sb) : (sa * sb);
		int64_t t = q + (INT64_C(1) << (bits - 2u));
		int64_t addend = t >= 0 ? (int64_t)((uint64_t)t >> (bits - 1u))
								: (int64_t)~((~(uint64_t)t) >> (bits - 1u));
		return sve_sat_signed(sd + addend, bits);
	}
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
		return addend > 0 ? (uint64_t)INT64_MAX : (UINT64_C(1) << 63);
	return (uint64_t)sum;
}

static uint64_t sve2_sqdmlal_lane(uint64_t d, uint64_t a_raw, uint64_t b_raw, unsigned dsz,
									bool is_sub) {
	unsigned sbits = dsz * 4u;
	int64_t sa = (int64_t)c64_sign_extend(a_raw, sbits);
	int64_t sb = (int64_t)c64_sign_extend(b_raw, sbits);
	int64_t p = sa * sb;
	int64_t prod;
	if (dsz == 8u) {
		prod = (p == (INT64_C(1) << 62)) ? INT64_MAX : (p * 2);
		int64_t sd = (int64_t)d, res;
		bool ov = is_sub ? __builtin_sub_overflow(sd, prod, &res)
						: __builtin_add_overflow(sd, prod, &res);
		if (ov)
			return sd >= 0 ? (uint64_t)INT64_MAX : (uint64_t)INT64_MIN;
		return (uint64_t)res;
	}
	prod = (dsz == 4u && p == (INT64_C(1) << 30)) ? INT32_MAX
		: (dsz == 2u && p == (INT64_C(1) << 14)) ? INT16_MAX
												: (p * 2);
	int64_t sd = (int64_t)c64_sign_extend(d, dsz * 8u);
	return sve_sat_signed(is_sub ? (sd - prod) : (sd + prod), dsz * 8u);
}

static uint64_t sve2_shift_var(uint64_t a, uint64_t b, unsigned bits, bool uns, bool sat,
								bool rnd) {
	int8_t sh = (int8_t)(b & 0xffu);
	if (sh >= 0) {
		unsigned s = (unsigned)sh;
		if (!sat)
			return s >= bits ? 0u : (a << s);
		if (uns) {
			uint64_t umax = c64_low_mask(bits);
			if (s == 0u)
				return a;
			if (s >= bits)
				return a ? umax : 0u;
			return a > (umax >> s) ? umax : (a << s);
		}
		int64_t sa = (int64_t)c64_sign_extend(a, bits);
		int64_t smin = bits == 64u ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
		int64_t smax = bits == 64u ? INT64_MAX : (INT64_C(1) << (bits - 1u)) - 1;
		if (s == 0u)
			return (uint64_t)sa;
		if (s >= bits)
			return sa > 0 ? (uint64_t)smax : sa < 0 ? (uint64_t)smin : 0u;
		if (sa > (smax >> s))
			return (uint64_t)smax;
		if (sa < (smin >> s))
			return (uint64_t)smin;
		return (uint64_t)sa << s;
	}
	unsigned s = (unsigned)(-(int)sh);
	if (uns) {
		if (s > bits)
			return 0u;
		if (s == bits)
			return rnd ? ((a >> (bits - 1u)) & 1u) : 0u;
		return (a >> s) + (rnd ? ((a >> (s - 1u)) & 1u) : 0u);
	}
	int64_t sa = (int64_t)c64_sign_extend(a, bits);
	if (s >= bits)
		return rnd ? 0u : (sa < 0 ? UINT64_MAX : 0u);
	uint64_t q = sa >= 0 ? ((uint64_t)sa >> s) : ~((~(uint64_t)sa) >> s);
	return q + (rnd ? (((uint64_t)sa >> (s - 1u)) & 1u) : 0u);
}

static uint32_t sve2_urecpe(uint32_t v, bool is_sqrt) {
	if (is_sqrt) {
		if ((v & 0xc0000000u) == 0u)
			return 0xffffffffu;
		uint64_t a = (v & 0x80000000u) ? (4u * (uint64_t)(v >> 24) + 2u)
										: (2u * (uint64_t)(v >> 23) + 1u);
		uint64_t q = (UINT64_C(1) << 28) / a;
		uint64_t b = 1u;
		while ((b + 1u) * (b + 1u) <= q)
			++b;
		while ((b + 1u) * (b + 1u) * a < (UINT64_C(1) << 28))
			++b;
		while (b * b * a >= (UINT64_C(1) << 28))
			--b;
		return (uint32_t)(((b + 1u) >> 1) << 23);
	}
	if ((v & 0x80000000u) == 0u)
		return 0xffffffffu;
	uint64_t a = 2u * (uint64_t)(v >> 23) + 1u;
	uint64_t b = (UINT64_C(1) << 19) / a;
	return (uint32_t)(((b + 1u) >> 1) << 23);
}

c64_exit_kind c64_sve_dispatch_sve2_ext(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	/* 1. SVE2 predicated variable shifts: SRSHL/URSHL/SRSHLR/URSHLR/
		SQSHL/UQSHL/SQRSHL/UQRSHL/SQSHLR/UQSHLR/SQRSHLR/UQRSHLR (0x44008000) */
	if ((w & 0xff30e000u) == 0x44008000u) {
		unsigned op = (w >> 16) & 15u;
		if (op == 2u || op == 3u || op == 6u || op == 7u || op >= 8u) {
			bool uns = (op & 1u) != 0;
			bool rnd = (op & 2u) != 0;
			bool rev = (op & 4u) != 0;
			bool sat = (op >= 8u);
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
				uint64_t a = z_lane(rev ? vn : vd, i, esz);
				uint64_t b = z_lane(rev ? vd : vn, i, esz);
				z_put(&res, i, esz, sve2_shift_var(a, b, bits, uns, sat, rnd));
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 2. SVE2 predicated unary & pairwise-add-long (0x4400a000):
		URECPE(0), URSQRTE(1), SADALP(4), UADALP(5), SQABS(8), SQNEG(9) */
	if ((w & 0xff30e000u) == 0x4400a000u) {
		unsigned op = (w >> 16) & 15u;
		if ((op == 0u || op == 1u) && esz == 4u) { /* URECPE / URSQRTE */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < 4u; ++i)
				if (p_active(p, i, 4u))
					z_put(&res, i, 4u, sve2_urecpe((uint32_t)z_lane(vn, i, 4u), op == 1u));
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
		if ((op == 4u || op == 5u) && esz >= 2u) { /* SADALP / UADALP */
			bool uns = (op == 5u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			unsigned ssz = esz / 2u;
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint64_t a = z_lane(vn, 2u * i, ssz);
				uint64_t b = z_lane(vn, 2u * i + 1u, ssz);
				if (!uns) {
					a = c64_sign_extend(a, ssz * 8u);
					b = c64_sign_extend(b, ssz * 8u);
				}
				z_put(&res, i, esz, z_lane(vd, i, esz) + a + b);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
		if (op == 8u || op == 9u) { /* SQABS / SQNEG */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
			uint16_t p = e->sve_p[pg];
			int64_t smin = bits == 64u ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
			int64_t smax = bits == 64u ? INT64_MAX : (INT64_C(1) << (bits - 1u)) - 1;
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
				uint64_t r;
				if (op == 8u)
					r = sa == smin ? (uint64_t)smax : (sa < 0 ? (uint64_t)(-sa) : (uint64_t)sa);
				else
					r = sa == smin ? (uint64_t)smax : (uint64_t)(-sa);
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 3. SVE2 CADD / SQCADD (0x4500d800..0x4501dc00) */
	if ((w & 0xff3ef800u) == 0x4500d800u) {
		bool sat = (w & (1u << 16)) != 0;
		bool rot270 = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; i += 2u) {
			uint64_t a0 = z_lane(vd, i, esz), a1 = z_lane(vd, i + 1u, esz);
			uint64_t b0 = z_lane(vn, i, esz), b1 = z_lane(vn, i + 1u, esz);
			uint64_t r0, r1;
			if (sat) {
				r0 = rot270 ? sve_sqadd(a0, b1, bits) : sve_sqsub(a0, b1, bits);
				r1 = rot270 ? sve_sqsub(a1, b0, bits) : sve_sqadd(a1, b0, bits);
			} else {
				r0 = rot270 ? (a0 + b1) : (a0 - b1);
				r1 = rot270 ? (a1 - b0) : (a1 + b0);
			}
			z_put(&res, i, esz, r0);
			z_put(&res, i + 1u, esz, r1);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 4. Unpredicated SQDMLALB/T/BT, SQDMLSLB/T/BT (0x44006000..6c00 & 0x44000800..0c00) */
	if (((w & 0xff20f000u) == 0x44006000u || (w & 0xff20f800u) == 0x44000800u) && esz >= 2u) {
		bool is_bt = (w & 0x0000f000u) == 0x00000000u;
		bool is_sub = is_bt ? ((w & (1u << 10)) != 0) : ((w & (1u << 11)) != 0);
		unsigned top_n = is_bt ? 0u : ((w >> 10) & 1u);
		unsigned top_m = is_bt ? 1u : ((w >> 10) & 1u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned ssz = esz / 2u;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, 2u * i + top_n, ssz);
			uint64_t b = z_lane(vm, 2u * i + top_m, ssz);
			z_put(&res, i, esz, sve2_sqdmlal_lane(z_lane(vd, i, esz), a, b, esz, is_sub));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 5. Unpredicated CDOT (0x44001000), CMLA (0x44002000), SQRDCMLAH (0x44003000) */
	if ((w & 0xff20c000u) == 0x44000000u) {
		unsigned op = (w >> 12) & 3u;
		unsigned rot = (w >> 10) & 3u;
		if (op == 1u && esz >= 4u) { /* CDOT vec */
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			unsigned ssz = esz / 4u;
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				int64_t acc = (int64_t)c64_sign_extend(z_lane(vd, i, esz), bits);
				for (unsigned k = 0; k < 2u; ++k) {
					int64_t a0 = (int64_t)c64_sign_extend(z_lane(vn, 4u * i + 2u * k, ssz), ssz * 8u);
					int64_t a1 = (int64_t)c64_sign_extend(z_lane(vn, 4u * i + 2u * k + 1u, ssz), ssz * 8u);
					int64_t b0 = (int64_t)c64_sign_extend(z_lane(vm, 4u * i + 2u * k, ssz), ssz * 8u);
					int64_t b1 = (int64_t)c64_sign_extend(z_lane(vm, 4u * i + 2u * k + 1u, ssz), ssz * 8u);
					if (rot == 0u)
						acc += a0 * b0 - a1 * b1;
					else if (rot == 1u)
						acc += a0 * b1 + a1 * b0;
					else if (rot == 2u)
						acc += a0 * b0 + a1 * b1;
					else
						acc += a0 * b1 - a1 * b0;
				}
				z_put(&res, i, esz, (uint64_t)acc);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
		if (op == 2u || op == 3u) { /* CMLA / SQRDCMLAH vec */
			bool is_sq = (op == 3u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
			for (unsigned i = 0; i < count; i += 2u) {
				uint64_t n0 = z_lane(vn, i, esz), n1 = z_lane(vn, i + 1u, esz);
				uint64_t m0 = z_lane(vm, i, esz), m1 = z_lane(vm, i + 1u, esz);
				uint64_t d0 = z_lane(vd, i, esz), d1 = z_lane(vd, i + 1u, esz);
				uint64_t e1 = (rot & 1u) ? n1 : n0;
				uint64_t e2 = (rot & 1u) ? m1 : m0;
				uint64_t e4 = (rot & 1u) ? m0 : m1;
				bool sub0 = (rot == 1u || rot == 2u);
				bool sub1 = (rot == 2u || rot == 3u);
				if (is_sq) {
					z_put(&res, i, esz, sve2_sqrdmlah(d0, e1, e2, bits, sub0));
					z_put(&res, i + 1u, esz, sve2_sqrdmlah(d1, e1, e4, bits, sub1));
				} else {
					z_put(&res, i, esz, sub0 ? (d0 - e1 * e2) : (d0 + e1 * e2));
					z_put(&res, i + 1u, esz, sub1 ? (d1 - e1 * e4) : (d1 + e1 * e4));
				}
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 6. SVE2 Indexed multiply / widening multiply / complex (bit 21 == 1 in 0x44......) */
	if ((w & 0xff200000u) == 0x44200000u) {
		unsigned op6 = (w >> 10) & 63u;
		/* 6a. Same-width indexed: MLA(2), MLS(3), SQRDMLAH(4), SQRDMLSH(5),
			SQDMULH(60), SQRDMULH(61), MUL(62) for .H(sz=0/1), .S(sz=2), .D(sz=3) */
		if (op6 == 2u || op6 == 3u || op6 == 4u || op6 == 5u || op6 == 60u || op6 == 61u ||
			op6 == 62u) {
			bool is_h = (sz_bits <= 1u);
			unsigned mesz = is_h ? 2u : esz;
			unsigned mbits = mesz * 8u;
			unsigned mcnt = 16u / mesz;
			unsigned zm_reg = mesz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			unsigned idx = is_h ? ((((w >> 22) & 1u) << 2) | ((w >> 19) & 3u))
								: (mesz == 8u ? ((w >> 20) & 1u) : ((w >> 19) & 3u));
			bool reads_rd = (op6 <= 5u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(zm_reg) | (reads_rd ? vec_bit(rd) : 0u);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
			uint64_t eb = z_lane(vm, idx, mesz);
			for (unsigned i = 0; i < mcnt; ++i) {
				uint64_t ea = z_lane(vn, i, mesz), ed = z_lane(vd, i, mesz), r;
				if (op6 == 62u)
					r = ea * eb;
				else if (op6 == 2u)
					r = ed + ea * eb;
				else if (op6 == 3u)
					r = ed - ea * eb;
				else if (op6 == 60u || op6 == 61u)
					r = sve2_sqdmulh(ea, eb, mbits, op6 == 61u);
				else
					r = sve2_sqrdmlah(ed, ea, eb, mbits, op6 == 5u);
				z_put(&res, i, mesz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}

		/* 6b. Widening indexed (.S from .H when sz_bits==2, .D from .S when sz_bits==3):
			op4 = bits[15:12]:
			2:SQDMLALB/T, 3:SQDMLSLB/T, 8:SMLALB/T, 9:UMLALB/T, 10:SMLSLB/T, 11:UMLSLB/T,
			12:SMULLB/T, 13:UMULLB/T, 14:SQDMULLB/T */
		unsigned op4 = (w >> 12) & 15u;
		if ((sz_bits == 2u || sz_bits == 3u) &&
			(op4 == 2u || op4 == 3u || (op4 >= 8u && op4 <= 14u))) {
			bool is_d = (sz_bits == 3u);
			unsigned dsz = is_d ? 8u : 4u;
			unsigned ssz = dsz / 2u;
			unsigned dcnt = 16u / dsz;
			unsigned top = (w >> 10) & 1u;
			unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			unsigned idx = is_d ? ((((w >> 20) & 1u) << 1) | ((w >> 11) & 1u))
								: ((((w >> 19) & 3u) << 1) | ((w >> 11) & 1u));
			bool reads_rd = (op4 <= 11u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(zm_reg) | (reads_rd ? vec_bit(rd) : 0u);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
			uint64_t b_raw = z_lane(vm, idx, ssz);
			bool uns = (op4 == 9u || op4 == 11u || op4 == 13u);
			uint64_t eb = uns ? b_raw : c64_sign_extend(b_raw, ssz * 8u);
			for (unsigned i = 0; i < dcnt; ++i) {
				uint64_t a_raw = z_lane(vn, 2u * i + top, ssz);
				uint64_t ea = uns ? a_raw : c64_sign_extend(a_raw, ssz * 8u);
				uint64_t ed = z_lane(vd, i, dsz), r;
				if (op4 == 2u || op4 == 3u)
					r = sve2_sqdmlal_lane(ed, a_raw, b_raw, dsz, op4 == 3u);
				else if (op4 == 14u) { /* SQDMULLB/T */
					int64_t p = (int64_t)ea * (int64_t)eb;
					if (dsz == 8u && p == (INT64_C(1) << 62))
						r = (uint64_t)INT64_MAX;
					else if (dsz == 4u && p == (INT64_C(1) << 30))
						r = (uint64_t)INT32_MAX;
					else
						r = (uint64_t)(p * 2);
				} else if (op4 == 12u || op4 == 13u)
					r = ea * eb;
				else if (op4 == 8u || op4 == 9u)
					r = ed + ea * eb;
				else
					r = ed - ea * eb;
				z_put(&res, i, dsz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}

		/* 6c. Complex indexed: CDOT(op4=4), CMLA(op4=6), SQRDCMLAH(op4=7) */
		if ((sz_bits == 2u || sz_bits == 3u) && (op4 == 4u || op4 == 6u || op4 == 7u)) {
			bool is_hi = (sz_bits == 3u);
			unsigned rot = (w >> 10) & 3u;
			unsigned zm_reg = is_hi ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			unsigned idx = is_hi ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
			if (op4 == 4u) { /* CDOT indexed */
				unsigned dsz = is_hi ? 8u : 4u;
				unsigned ssz = dsz / 4u;
				unsigned dcnt = 16u / dsz;
				for (unsigned i = 0; i < dcnt; ++i) {
					int64_t acc = (int64_t)c64_sign_extend(z_lane(vd, i, dsz), dsz * 8u);
					for (unsigned k = 0; k < 2u; ++k) {
						int64_t a0 = (int64_t)c64_sign_extend(z_lane(vn, 4u * i + 2u * k, ssz), ssz * 8u);
						int64_t a1 = (int64_t)c64_sign_extend(z_lane(vn, 4u * i + 2u * k + 1u, ssz), ssz * 8u);
						int64_t b0 = (int64_t)c64_sign_extend(z_lane(vm, 4u * idx + 2u * k, ssz), ssz * 8u);
						int64_t b1 = (int64_t)c64_sign_extend(z_lane(vm, 4u * idx + 2u * k + 1u, ssz), ssz * 8u);
						if (rot == 0u)
							acc += a0 * b0 - a1 * b1;
						else if (rot == 1u)
							acc += a0 * b1 + a1 * b0;
						else if (rot == 2u)
							acc += a0 * b0 + a1 * b1;
						else
							acc += a0 * b1 - a1 * b0;
					}
					z_put(&res, i, dsz, (uint64_t)acc);
				}
			} else { /* CMLA (6) / SQRDCMLAH (7) indexed (.H when sz=2, .S when sz=3) */
				unsigned cesz = is_hi ? 4u : 2u;
				unsigned cbits = cesz * 8u;
				unsigned ccnt = 16u / cesz;
				bool is_sq = (op4 == 7u);
				uint64_t m0 = z_lane(vm, 2u * idx, cesz);
				uint64_t m1 = z_lane(vm, 2u * idx + 1u, cesz);
				uint64_t e2 = (rot & 1u) ? m1 : m0;
				uint64_t e4 = (rot & 1u) ? m0 : m1;
				bool sub0 = (rot == 1u || rot == 2u);
				bool sub1 = (rot == 2u || rot == 3u);
				for (unsigned i = 0; i < ccnt; i += 2u) {
					uint64_t n0 = z_lane(vn, i, cesz), n1 = z_lane(vn, i + 1u, cesz);
					uint64_t d0 = z_lane(vd, i, cesz), d1 = z_lane(vd, i + 1u, cesz);
					uint64_t e1 = (rot & 1u) ? n1 : n0;
					if (is_sq) {
						z_put(&res, i, cesz, sve2_sqrdmlah(d0, e1, e2, cbits, sub0));
						z_put(&res, i + 1u, cesz, sve2_sqrdmlah(d1, e1, e4, cbits, sub1));
					} else {
						z_put(&res, i, cesz, sub0 ? (d0 - e1 * e2) : (d0 + e1 * e2));
						z_put(&res, i + 1u, cesz, sub1 ? (d1 - e1 * e4) : (d1 + e1 * e4));
					}
				}
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	return C64_EXIT_UNSUPPORTED;
}
