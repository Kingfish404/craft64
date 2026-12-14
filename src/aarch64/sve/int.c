#include "aarch64/sve/internal.h"

c64_exit_kind c64_sve_dispatch_int(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	/* 1. Unpredicated integer binary: ADD/SUB/SQADD/UQADD/SQSUB/UQSUB (0x04200000) */
	if ((w & 0xff20e000u) == 0x04200000u) {
		unsigned op = (w >> 10) & 7u;
		if (op == 2u || op == 3u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), r = 0;
			switch (op) {
			case 0: r = a + b; break;
			case 1: r = a - b; break;
			case 4: r = sve_sqadd(a, b, bits); break;
			case 5: r = sve_uqadd(a, b, bits); break;
			case 6: r = sve_sqsub(a, b, bits); break;
			case 7: r = sve_uqsub(a, b); break;
			default: break;
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 2. Unpredicated bitwise: AND/ORR/EOR/BIC (0x04203000) */
	if ((w & 0xff20fc00u) == 0x04203000u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res;
		switch (sz_bits) {
		case 0: res = (c64_vector128){vn.lo & vm.lo, vn.hi & vm.hi}; break;
		case 1: res = (c64_vector128){vn.lo | vm.lo, vn.hi | vm.hi}; break;
		case 2: res = (c64_vector128){vn.lo ^ vm.lo, vn.hi ^ vm.hi}; break;
		default: res = (c64_vector128){vn.lo & ~vm.lo, vn.hi & ~vm.hi}; break;
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 3. SVE2 bitwise ternary: EOR3/BCAX/BSL/BSL1N/BSL2N/NBSL (0x04203800) */
	if ((w & 0xff20f800u) == 0x04203800u) {
		unsigned op = ((w >> 21) & 6u) | ((w >> 10) & 1u);
		/* 0:EOR3, 1:BSL, 2:BCAX, 3:BSL1N, 5:BSL2N, 7:NBSL */
		if (op == 4u || op == 6u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
		uint64_t dl = vd.lo, dh = vd.hi, nl = vn.lo, nh = vn.hi, ml = vm.lo, mh = vm.hi;
		switch (op) {
		case 0: res = (c64_vector128){dl ^ nl ^ ml, dh ^ nh ^ mh}; break;
		case 2: res = (c64_vector128){dl ^ (nl & ~ml), dh ^ (nh & ~mh)}; break;
		case 1: res = (c64_vector128){(nl & dl) | (ml & ~dl), (nh & dh) | (mh & ~dh)}; break;
		case 3: res = (c64_vector128){(~nl & dl) | (ml & ~dl), (~nh & dh) | (mh & ~dh)}; break;
		case 5: res = (c64_vector128){(nl & dl) | (~ml & ~dl), (nh & dh) | (~mh & ~dh)}; break;
		case 7: res = (c64_vector128){~((nl & dl) | (ml & ~dl)), ~((nh & dh) | (mh & ~dh))}; break;
		default: break;
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 4. SVE2 XAR (0x04203400, tsz:imm3 in [23:22,20:16]) */
	if ((w & 0xff20fc00u) == 0x04203400u || (w & 0xff00fc00u) == 0x04003400u) {
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned xsz = 0, rot = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &xsz, &rot, false))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned xbits = xsz * 8u, xcnt = 16u / xsz;
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < xcnt; ++i) {
			uint64_t x = (z_lane(vd, i, xsz) ^ z_lane(vn, i, xsz)) & c64_low_mask(xbits);
			unsigned r = rot % xbits;
			uint64_t v = r ? ((x >> r) | (x << (xbits - r))) : x;
			z_put(&res, i, xsz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 5. SVE2 SQDMULH / SQRDMULH unpredicated (0x04207000) */
	if ((w & 0xff20f800u) == 0x04207000u) {
		bool round = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
			int64_t sb = (int64_t)c64_sign_extend(z_lane(vm, i, esz), bits);
			int64_t smin = bits == 64u ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
			int64_t smax = bits == 64u ? INT64_MAX : (INT64_C(1) << (bits - 1u)) - 1;
			uint64_t v;
			if (sa == smin && sb == smin) {
				v = (uint64_t)smax;
			} else if (bits < 64u) {
				int64_t prod = 2 * (sa * sb) + (round ? (INT64_C(1) << (bits - 1u)) : 0);
				v = prod >= 0 ? ((uint64_t)prod >> bits) : ~((~(uint64_t)prod) >> bits);
			} else {
				uint64_t lo = (uint64_t)sa * (uint64_t)sb;
				uint64_t hi = sve_mulh((uint64_t)sa, (uint64_t)sb, 64u, false);
				uint64_t carry = round ? (lo >> 62) & 1u : 0u;
				v = (hi << 1) | (lo >> 63);
				if (round && ((lo >> 62) & 1u)) {
					/* Add 2^63 to 2*(sa*sb) = add 2^62 to sa*sb */
					uint64_t lo2 = lo + (UINT64_C(1) << 62);
					uint64_t hi2 = hi + (lo2 < lo ? 1u : 0u);
					v = (hi2 << 1) | (lo2 >> 63);
				}
				(void)carry;
			}
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 6. Predicated integer binary (0x04000000, bit21=0, bits[15:13]=000) */
	if ((w & 0xff20e000u) == 0x04000000u) {
		unsigned op = (w >> 16) & 31u;
		if (op == 2u || (op >= 4u && op <= 7u) || op == 14u || op == 15u || op == 17u ||
			(op >= 28u))
			return C64_EXIT_UNSUPPORTED;
		if ((op >= 20u && op <= 23u) && (esz < 4u))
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
			int64_t sa = (int64_t)c64_sign_extend(a, bits);
			int64_t sb = (int64_t)c64_sign_extend(b, bits);
			switch (op) {
			case 0: r = a + b; break;
			case 1: r = a - b; break;
			case 3: r = b - a; break;
			case 8: r = sa > sb ? a : b; break;
			case 9: r = a > b ? a : b; break;
			case 10: r = sa < sb ? a : b; break;
			case 11: r = a < b ? a : b; break;
			case 12:
				r = sa > sb ? (uint64_t)sa - (uint64_t)sb : (uint64_t)sb - (uint64_t)sa;
				break;
			case 13: r = a > b ? a - b : b - a; break;
			case 16: r = a * b; break;
			case 18: r = sve_mulh(a, b, bits, false); break;
			case 19: r = sve_mulh(a, b, bits, true); break;
			case 20: /* SDIV */
				if (sb == 0)
					r = 0;
				else if (bits == 32u && sa == INT32_MIN && sb == -1)
					r = (uint64_t)(uint32_t)INT32_MIN;
				else if (bits == 64u && sa == INT64_MIN && sb == -1)
					r = (uint64_t)INT64_MIN;
				else
					r = (uint64_t)(sa / sb);
				break;
			case 21: r = b == 0 ? 0 : a / b; break;
			case 22: /* SDIVR */
				if (sa == 0)
					r = 0;
				else if (bits == 32u && sb == INT32_MIN && sa == -1)
					r = (uint64_t)(uint32_t)INT32_MIN;
				else if (bits == 64u && sb == INT64_MIN && sa == -1)
					r = (uint64_t)INT64_MIN;
				else
					r = (uint64_t)(sb / sa);
				break;
			case 23: r = a == 0 ? 0 : b / a; break;
			case 24: r = a | b; break;
			case 25: r = a ^ b; break;
			case 26: r = a & b; break;
			case 27: r = a & ~b; break;
			default: break;
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 7. Predicated integer MLA/MLS/MAD/MSB (bits[15:13]: 010=MLA, 011=MLS, 110=MAD, 111=MSB) */
	if ((w & 0xff206000u) == 0x04004000u || (w & 0xff206000u) == 0x04006000u) {
		/* Wait: bits[15:13]: 010=MLA(0x4000), 011=MLS(0x6000), 110=MAD(0xc000), 111=MSB(0xe000) */
		unsigned op3 = (w >> 13) & 7u;
		if (op3 == 2u || op3 == 3u || op3 == 6u || op3 == 7u) {
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint64_t d = z_lane(vd, i, esz), n = z_lane(vn, i, esz), m = z_lane(vm, i, esz);
				uint64_t r = 0;
				if (op3 == 2u)
					r = d + n * m;
				else if (op3 == 3u)
					r = d - n * m;
				else if (op3 == 6u)
					r = m + d * n;
				else
					r = m - d * n;
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 8. Predicated integer shifts by immediate (0x04008000, bit21=0, bit20=0) */
	if ((w & 0xff30e000u) == 0x04008000u) {
		unsigned op = (w >> 16) & 15u;
		if (op != 0u && op != 1u && op != 3u && op != 4u && op != 6u && op != 7u &&
			op != 12u && op != 13u && op != 15u)
			return C64_EXIT_UNSUPPORTED;
		bool is_left = (op == 3u || op == 6u || op == 7u || op == 15u);
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 5) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned sbits = ssz * 8u, scnt = 16u / ssz;
		c64_vector128 vd = c->v[rd], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < scnt; ++i) {
			if (!p_active(p, i, ssz))
				continue;
			uint64_t a = z_lane(vd, i, ssz), r = 0;
			if (op == 0u) { /* ASR */
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				r = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
								: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
			} else if (op == 1u) { /* LSR */
				r = sh >= sbits ? 0u : (a >> sh);
			} else if (op == 3u) { /* LSL */
				r = sh >= sbits ? 0u : (a << sh);
			} else if (op == 4u) { /* ASRD: arithmetic shift right for divide (round toward 0) */
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				if (sa >= 0)
					r = sh >= sbits ? 0u : ((uint64_t)sa >> sh);
				else if (sh >= sbits)
					r = 0u;
				else {
					uint64_t mag = (uint64_t)(-(sa + 1)) + 1u;
					r = (uint64_t)(-(int64_t)(mag >> sh));
				}
			} else if (op == 6u) { /* SVE2 SQSHL */
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				int64_t smin = sbits == 64u ? INT64_MIN : -(INT64_C(1) << (sbits - 1u));
				int64_t smax = sbits == 64u ? INT64_MAX : (INT64_C(1) << (sbits - 1u)) - 1;
				if (sh == 0u)
					r = (uint64_t)sa;
				else if (sa > (smax >> sh))
					r = (uint64_t)smax;
				else if (sa < (smin >> sh))
					r = (uint64_t)smin;
				else
					r = (uint64_t)sa << sh;
			} else if (op == 7u) { /* SVE2 UQSHL */
				uint64_t umax = c64_low_mask(sbits);
				r = sh == 0u ? a : (a > (umax >> sh) ? umax : (a << sh));
			} else if (op == 15u) { /* SVE2 SQSHLU */
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				uint64_t umax = c64_low_mask(sbits);
				if (sa < 0)
					r = 0u;
				else
					r = sh == 0u ? (uint64_t)sa
								: ((uint64_t)sa > (umax >> sh) ? umax : ((uint64_t)sa << sh));
			} else if (op == 12u) { /* SVE2 SRSHR */
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				if (sh >= sbits)
					r = 0u;
				else {
					uint64_t q = sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh);
					uint64_t rb = ((uint64_t)sa >> (sh - 1u)) & 1u;
					r = q + rb;
				}
			} else { /* SVE2 URSHR (op == 13) */
				if (sh > sbits)
					r = 0u;
				else if (sh == sbits)
					r = (a >> (sbits - 1u)) & 1u;
				else
					r = (a >> sh) + ((a >> (sh - 1u)) & 1u);
			}
			z_put(&res, i, ssz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 9b. Predicated shifts by wide 64-bit element (0x04188000) */
	if ((w & 0xff3ce000u) == 0x04188000u && esz < 8u) {
		unsigned op = (w >> 16) & 3u;
		if (op == 2u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vm = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t a = z_lane(vd, i, esz);
			uint64_t sh = z_lane(vm, (i * esz) / 8u, 8u);
			uint64_t r;
			if (op == 0u) { /* ASR */
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				r = sh >= bits ? (sa < 0 ? UINT64_MAX : 0u)
								: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
			} else if (op == 1u) /* LSR */
				r = sh >= bits ? 0u : (a >> sh);
			else /* LSL */
				r = sh >= bits ? 0u : (a << sh);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 9. Predicated shifts by vector (0x04108000) */
	if ((w & 0xff38e000u) == 0x04108000u) {
		unsigned op = (w >> 16) & 7u;
		if (op == 2u || op == 6u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
		uint16_t p = e->sve_p[pg];
		bool rev = (op >= 4u);
		unsigned base_op = op & 3u;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t a = z_lane(rev ? vn : vd, i, esz);
			uint64_t sh = z_lane(rev ? vd : vn, i, esz);
			uint64_t r = 0;
			if (base_op == 0u) {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				r = sh >= bits ? (sa < 0 ? UINT64_MAX : 0u)
								: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
			} else if (base_op == 1u) {
				r = sh >= bits ? 0u : (a >> sh);
			} else {
				r = sh >= bits ? 0u : (a << sh);
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 10. Unpredicated shifts by immediate (0x04209000) */
	if ((w & 0xff20f000u) == 0x04209000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 2u)
			return C64_EXIT_UNSUPPORTED;
		bool is_left = (op == 3u);
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned sbits = ssz * 8u, scnt = 16u / ssz;
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < scnt; ++i) {
			uint64_t a = z_lane(vn, i, ssz), r = 0;
			if (op == 0u) {
				int64_t sa = (int64_t)c64_sign_extend(a, sbits);
				r = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
								: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
			} else if (op == 1u) {
				r = sh >= sbits ? 0u : (a >> sh);
			} else {
				r = sh >= sbits ? 0u : (a << sh);
			}
			z_put(&res, i, ssz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 11. Unpredicated shifts by wide 64-bit element (0x04208000) */
	if ((w & 0xff20f000u) == 0x04208000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 2u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz);
			uint64_t sh = z_lane(vm, (i * esz) / 8u, 8u);
			uint64_t r = 0;
			if (op == 0u) {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				r = sh >= bits ? (sa < 0 ? UINT64_MAX : 0u)
								: (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
			} else if (op == 1u) {
				r = sh >= bits ? 0u : (a >> sh);
			} else {
				r = sh >= bits ? 0u : (a << sh);
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 12. Predicated unary integer/bitwise/FP-sign (0x0410a000) */
	if ((w & 0xff30e000u) == 0x0410a000u) {
		unsigned op = (w >> 16) & 15u;
		if (op == 15u)
			return C64_EXIT_UNSUPPORTED;
		if ((op == 0u || op == 1u) && esz < 2u)
			return C64_EXIT_UNSUPPORTED;
		if ((op == 2u || op == 3u) && esz < 4u)
			return C64_EXIT_UNSUPPORTED;
		if ((op == 4u || op == 5u) && esz < 8u)
			return C64_EXIT_UNSUPPORTED;
		if ((op == 12u || op == 13u) && esz < 2u)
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
			uint64_t a = z_lane(vn, i, esz), r = 0;
			switch (op) {
			case 0: r = c64_sign_extend(a & 0xffu, 8u); break;
			case 1: r = a & 0xffu; break;
			case 2: r = c64_sign_extend(a & 0xffffu, 16u); break;
			case 3: r = a & 0xffffu; break;
			case 4: r = c64_sign_extend(a & 0xffffffffu, 32u); break;
			case 5: r = a & 0xffffffffu; break;
			case 6: {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				r = sa < 0 ? (uint64_t)(0u - (uint64_t)sa) : (uint64_t)sa;
				break;
			}
			case 7: r = 0u - a; break;
			case 8: { /* CLS */
				uint64_t sign = UINT64_C(1) << (bits - 1u);
				uint64_t v = ((a & sign) ? ~a : a) & c64_low_mask(bits);
				r = v == 0u ? (bits - 1u)
							: ((unsigned)__builtin_clzll(v) - (64u - bits) - 1u);
				break;
			}
			case 9: /* CLZ */
				r = a == 0u ? bits : ((unsigned)__builtin_clzll(a) - (64u - bits));
				break;
			case 10: r = (unsigned)__builtin_popcountll(a); break;
			case 11: r = a == 0u ? 1u : 0u; break;
			case 12: r = a & ~(UINT64_C(1) << (bits - 1u)); break;
			case 13: r = a ^ (UINT64_C(1) << (bits - 1u)); break;
			case 14: r = ~a; break;
			default: break;
			}
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 13. Predicated reverse: REVB/REVH/REVW/RBIT (0x05248000..0x05e78000) */
	if ((w & 0xff3ce000u) == 0x05248000u) {
		unsigned op = (w >> 16) & 3u;
		if ((op == 0u && esz < 2u) || (op == 1u && esz < 4u) || (op == 2u && esz < 8u))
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
			uint64_t a = z_lane(vn, i, esz), r = 0;
			if (op == 0u)
				r = sve_rev_bytes(a, esz, 2u);
			else if (op == 1u)
				r = sve_rev_bytes(a, esz, 4u);
			else if (op == 2u)
				r = sve_rev_bytes(a, esz, 8u);
			else
				r = sve_rbit(a, bits);
			z_put(&res, i, esz, r);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 14. MOVPRFX unpredicated (0x0420bc00) and predicated /Z /M (0x04102000) */
	if ((w & 0xfffffc00u) == 0x0420bc00u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c->v[rd] = c->v[rn];
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3ee000u) == 0x04102000u) {
		bool merging = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | (merging ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], res = merging ? c->v[rd] : (c64_vector128){0};
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, z_lane(vn, i, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 15. Predicated reductions: SADDV/UADDV/SMAXV/UMAXV/SMINV/UMINV/ORV/EORV/ANDV (0x04002000) */
	if ((w & 0xff20e000u) == 0x04002000u && ((w >> 16) & 31u) != 16u && ((w >> 16) & 31u) != 17u) {
		unsigned op = (w >> 16) & 31u;
		if (op != 0u && op != 1u && !(op >= 8u && op <= 11u) && !(op >= 24u && op <= 26u))
			return C64_EXIT_UNSUPPORTED;
		if (op == 0u && esz == 8u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p = e->sve_p[pg];
		uint64_t acc = 0;
		if (op == 8u)
			acc = UINT64_C(1) << (bits - 1u);
		else if (op == 10u)
			acc = (UINT64_C(1) << (bits - 1u)) - 1u;
		else if (op == 11u || op == 26u)
			acc = c64_low_mask(bits);
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t a = z_lane(vn, i, esz);
			switch (op) {
			case 0: acc += c64_sign_extend(a, bits); break;
			case 1: acc += a; break;
			case 8:
				if ((int64_t)c64_sign_extend(a, bits) > (int64_t)c64_sign_extend(acc, bits))
					acc = a;
				break;
			case 9:
				if (a > acc)
					acc = a;
				break;
			case 10:
				if ((int64_t)c64_sign_extend(a, bits) < (int64_t)c64_sign_extend(acc, bits))
					acc = a;
				break;
			case 11:
				if (a < acc)
					acc = a;
				break;
			case 24: acc |= a; break;
			case 25: acc ^= a; break;
			case 26: acc &= a; break;
			default: break;
			}
		}
		unsigned dsz = (op == 0u || op == 1u) ? 8u : esz;
		c->v[rd] = (c64_vector128){.lo = acc & c64_low_mask(dsz * 8u), .hi = 0};
		return C64_EXIT_BLOCK;
	}

	/* 16. INDEX (0x04204000) */
	if ((w & 0xff20f000u) == 0x04204000u) {
		unsigned mode = (w >> 10) & 3u;
		*ok = true;
		if (!e) {
			if (mode & 1u)
				h->effects.read_gpr |= gpr_bit(rn);
			if (mode & 2u)
				h->effects.read_gpr |= gpr_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint64_t start = (mode & 1u) ? c64_gpr(c, rn) : c64_sign_extend(rn, 5u);
		uint64_t step = (mode & 2u) ? c64_gpr(c, rm) : c64_sign_extend(rm, 5u);
		c64_vector128 res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, start + (uint64_t)i * step);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 17. RDVL / ADDVL / ADDPL (0x04205000) */
	if ((w & 0xfffff800u) == 0x04bf5000u || (w & 0xffa0f800u) == 0x04205000u) {
		bool is_rdvl = (w & 0xfffff800u) == 0x04bf5000u;
		bool is_addpl = !is_rdvl && ((w & (1u << 22)) != 0);
		*ok = true;
		if (!e) {
			if (is_rdvl)
				h->effects.write_gpr |= gpr_bit(rd);
			else {
				h->effects.read_gpr |= base_bit(rm);
				h->effects.write_gpr |= base_bit(rd);
			}
			return C64_EXIT_BLOCK;
		}
		int64_t imm = (int64_t)c64_sign_extend((w >> 5) & 63u, 6u);
		if (is_rdvl) {
			c64_set_gpr(c, rd, (uint64_t)(imm * 16));
		} else {
			uint64_t base = *c64_base_reg(c, rm);
			*c64_base_reg(c, rd) = base + (uint64_t)(imm * (is_addpl ? 2 : 16));
		}
		return C64_EXIT_BLOCK;
	}

	/* 18. CNT[BHWD], INC[BHWD], DEC[BHWD] & SQINC/UQINC/SQDEC/UQDEC (scalar & vector) */
	if ((w & 0xff20e000u) == 0x0420e000u || (w & 0xff20e000u) == 0x0420c000u) {
		bool is_vec = ((w >> 13) & 1u) == 0u;
		bool is_sat = (w & (1u << 12)) != 0 || (is_vec && ((w >> 20) & 1u) == 0u);
		unsigned op_top = (w >> 20) & 3u;
		unsigned op_lo = (w >> 10) & 3u;
		unsigned pat = (w >> 5) & 31u;
		unsigned imm4 = ((w >> 16) & 15u) + 1u;
		bool is_cnt = !is_vec && !is_sat && op_top == 2u && op_lo == 0u;
		bool is_incdec_scalar = !is_vec && !is_sat && op_top == 3u && (op_lo == 0u || op_lo == 1u);
		bool is_incdec_vec = is_vec && !is_sat && op_top == 3u && (op_lo == 0u || op_lo == 1u);
		bool is_sat_scalar = !is_vec && ((w & (1u << 12)) != 0);
		bool is_sat_vec = is_vec && ((w >> 20) & 1u) == 0u;
		if (is_cnt || is_incdec_scalar || is_incdec_vec || is_sat_scalar || is_sat_vec) {
			if ((is_incdec_vec || is_sat_vec) && esz == 1u)
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				if (is_incdec_vec || is_sat_vec) {
					h->effects.read_vec |= vec_bit(rd);
					h->effects.write_vec |= vec_bit(rd);
				} else {
					if (!is_cnt)
						h->effects.read_gpr |= gpr_bit(rd);
					h->effects.write_gpr |= gpr_bit(rd);
				}
				return C64_EXIT_BLOCK;
			}
			uint64_t delta = (uint64_t)sve_pattern_count(pat, esz) * imm4;
			if (is_cnt) {
				c64_set_gpr(c, rd, delta);
			} else if (is_incdec_scalar) {
				uint64_t cur = c64_gpr(c, rd);
				c64_set_gpr(c, rd, op_lo == 0u ? cur + delta : cur - delta);
			} else if (is_sat_scalar) {
				bool sf = ((w >> 20) & 1u) != 0;
				bool uns = (op_lo & 1u) != 0;
				bool is_dec = (op_lo & 2u) != 0;
				unsigned gbits = sf ? 64u : 32u;
				uint64_t cur = sf ? c64_gpr(c, rd) : (uint32_t)c64_gpr(c, rd);
				uint64_t r = uns ? (is_dec ? sve_uqsub(cur, delta) : sve_uqadd(cur, delta, gbits))
								: (is_dec ? sve_sqsub(cur, delta, gbits) : sve_sqadd(cur, delta, gbits));
				if (!sf)
					r = uns ? (uint32_t)r : c64_sign_extend(r, 32u);
				c64_set_gpr(c, rd, r);
			} else if (is_sat_vec) {
				bool uns = (op_lo & 1u) != 0;
				bool is_dec = (op_lo & 2u) != 0;
				c64_vector128 vd = c->v[rd], res = {0};
				for (unsigned i = 0; i < count; ++i) {
					uint64_t a = z_lane(vd, i, esz);
					uint64_t r = uns ? (is_dec ? sve_uqsub(a, delta) : sve_uqadd(a, delta, bits))
									: (is_dec ? sve_sqsub(a, delta, bits) : sve_sqadd(a, delta, bits));
					z_put(&res, i, esz, r);
				}
				c->v[rd] = res;
			} else {
				c64_vector128 vd = c->v[rd], res = {0};
				for (unsigned i = 0; i < count; ++i) {
					uint64_t a = z_lane(vd, i, esz);
					z_put(&res, i, esz, op_lo == 0u ? a + delta : a - delta);
				}
				c->v[rd] = res;
			}
			return C64_EXIT_BLOCK;
		}
	}

	/* 19. Bitwise immediate: ORR/EOR/AND/DUPM (0x05000000, bit21=0, bit20=0, bit19=0, bit18=0) */
	if ((w & 0xff3c0000u) == 0x05000000u) {
		uint64_t imm = 0;
		if (!sve_decode_bitmask(w, &imm, NULL))
			return C64_EXIT_UNSUPPORTED;
		unsigned opc = (w >> 22) & 3u;
		*ok = true;
		if (!e) {
			if (opc != 3u)
				h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd];
		if (opc == 0u)
			c->v[rd] = (c64_vector128){vd.lo | imm, vd.hi | imm};
		else if (opc == 1u)
			c->v[rd] = (c64_vector128){vd.lo ^ imm, vd.hi ^ imm};
		else if (opc == 2u)
			c->v[rd] = (c64_vector128){vd.lo & imm, vd.hi & imm};
		else
			c->v[rd] = (c64_vector128){imm, imm};
		return C64_EXIT_BLOCK;
	}

	/* 20. DUP (GPR) 0x05203800, DUP (indexed) 0x05202000, REV 0x05383800,
			INSR (GPR/FP) 0x05243800/0x05343800, SUNPK/UUNPK 0x05303800..0x05333800 */
	if ((w & 0xff3ffc00u) == 0x05203800u) { /* DUP Zd.<T>, Rn */
		*ok = true;
		if (!e) {
			h->effects.read_gpr |= base_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint64_t v = *c64_base_reg(c, rn);
		c64_vector128 res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, v);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff20fc00u) == 0x05202000u) { /* DUP Zd.<T>, Zn.<T>[idx] */
		unsigned imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		if (!imm)
			return C64_EXIT_UNSUPPORTED;
		unsigned dsz = imm & (0u - imm);
		if (dsz > 8u)
			return C64_EXIT_UNSUPPORTED;
		unsigned idx = imm / (2u * dsz);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned dcnt = 16u / dsz;
		uint64_t val = idx < dcnt ? z_lane(c->v[rn], idx, dsz) : 0u;
		c64_vector128 res = {0};
		for (unsigned i = 0; i < dcnt; ++i)
			z_put(&res, i, dsz, val);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3ffc00u) == 0x05383800u) { /* REV Zd.<T>, Zn.<T> */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, z_lane(vn, count - 1u - i, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff2ffc00u) == 0x05243800u) { /* INSR Zd.<T>, Rn / Vn */
		bool is_vec = (w & (1u << 20)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | (is_vec ? vec_bit(rn) : 0u);
			if (!is_vec)
				h->effects.read_gpr |= gpr_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], res = {0};
		uint64_t first = is_vec ? z_lane(c->v[rn], 0u, esz) : c64_gpr(c, rn);
		z_put(&res, 0u, esz, first);
		for (unsigned i = 1; i < count; ++i)
			z_put(&res, i, esz, z_lane(vd, i - 1u, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3cfc00u) == 0x05303800u) { /* SUNPKLO/HI, UUNPKLO/HI */
		if (esz == 1u)
			return C64_EXIT_UNSUPPORTED;
		bool hi = (w & (1u << 16)) != 0;
		bool uns = (w & (1u << 17)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned ssz = esz / 2u;
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t v = z_lane(vn, hi ? (count + i) : i, ssz);
			if (!uns)
				v = c64_sign_extend(v, ssz * 8u);
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 21. PUNPKLO / PUNPKHI (0x05304000 / 0x05314000) */
	if ((w & 0xfffeff00u) == 0x05304000u && ((w >> 4) & 1u) == 0u && ((w >> 9) & 1u) == 0u) {
		bool hi = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e)
			return C64_EXIT_BLOCK;
		uint16_t src = e->sve_p[rn & 15u];
		uint16_t dst = 0;
		for (unsigned i = 0; i < 8u; ++i)
			if (((unsigned)src >> (hi ? 8u + i : i)) & 1u)
				dst |= (uint16_t)(1u << (2u * i));
		e->sve_p[rd & 15u] = dst;
		return C64_EXIT_BLOCK;
	}

	/* 22. CPY (scalar GPR / SIMD / imm) */
	if ((w & 0xff3fe000u) == 0x0528a000u || (w & 0xff3fe000u) == 0x05208000u) {
		bool is_gpr = (w & (1u << 19)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | (is_gpr ? 0u : vec_bit(rn));
			if (is_gpr)
				h->effects.read_gpr |= base_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint64_t val = is_gpr ? *c64_base_reg(c, rn) : z_lane(c->v[rn], 0u, esz);
		c64_vector128 res = c->v[rd];
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, val);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff308000u) == 0x05100000u) { /* CPY Zd.<T>, Pg/{M,Z}, #imm8{, lsl #8} */
		unsigned pg4 = (w >> 16) & 15u;
		bool merging = (w & (1u << 14)) != 0;
		bool sh8 = (w & (1u << 13)) != 0;
		if (sh8 && esz == 1u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			if (merging)
				h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint64_t imm = c64_sign_extend((w >> 5) & 255u, 8u) << (sh8 ? 8u : 0u);
		c64_vector128 res = merging ? c->v[rd] : (c64_vector128){0};
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, imm);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 23. SEL Zd, Pg, Zn, Zm (0x0520c000) */
	if ((w & 0xff20c000u) == 0x0520c000u) {
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, z_lane(p_active(p, i, esz) ? vn : vm, i, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 24. EXT (0x05200000, bits[15:13]==000) */
	if ((w & 0xffe0e000u) == 0x05200000u) {
		unsigned idx = (((w >> 16) & 31u) << 3) | ((w >> 10) & 7u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint8_t buf[32];
		c64_store_le64(buf, c->v[rd].lo);
		c64_store_le64(buf + 8, c->v[rd].hi);
		c64_store_le64(buf + 16, c->v[rn].lo);
		c64_store_le64(buf + 24, c->v[rn].hi);
		uint8_t out[16];
		for (unsigned i = 0; i < 16u; ++i)
			out[i] = (idx + i < 32u) ? buf[idx + i] : buf[(idx + i) & 31u];
		c->v[rd] = (c64_vector128){c64_load_le64(out), c64_load_le64(out + 8)};
		return C64_EXIT_BLOCK;
	}

	/* 25. TBL / TBX (0x05203000, 0x05202c00) */
	if ((w & 0xff20fc00u) == 0x05203000u || (w & 0xff20fc00u) == 0x05202c00u) {
		bool is_tbx = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm) | (is_tbx ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = is_tbx ? c->v[rd] : (c64_vector128){0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t idx = z_lane(vm, i, esz);
			if (idx < count)
				z_put(&res, i, esz, z_lane(vn, (unsigned)idx, esz));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 26. ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2 (0x05206000) */
	if ((w & 0xff20e000u) == 0x05206000u) {
		unsigned op = (w >> 10) & 7u;
		if (op >= 6u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		unsigned half = count / 2u;
		for (unsigned i = 0; i < count; ++i) {
			uint64_t v = 0;
			switch (op) {
			case 0: v = z_lane((i & 1u) ? vm : vn, i / 2u, esz); break;
			case 1: v = z_lane((i & 1u) ? vm : vn, half + i / 2u, esz); break;
			case 2: v = z_lane(i < half ? vn : vm, 2u * (i % half), esz); break;
			case 3: v = z_lane(i < half ? vn : vm, 2u * (i % half) + 1u, esz); break;
			case 4: v = z_lane((i & 1u) ? vm : vn, i & ~1u, esz); break;
			case 5: v = z_lane((i & 1u) ? vm : vn, (i & ~1u) + 1u, esz); break;
			default: break;
			}
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 27. SPLICE (0x052c8000), COMPACT (0x05218000) */
	if ((w & 0xff3fe000u) == 0x052c8000u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
		uint16_t p = e->sve_p[pg];
		int first = -1, last = -1;
		for (unsigned i = 0; i < count; ++i) {
			if (p_active(p, i, esz)) {
				if (first < 0)
					first = (int)i;
				last = (int)i;
			}
		}
		unsigned out_i = 0;
		if (first >= 0) {
			for (unsigned i = (unsigned)first; i <= (unsigned)last; ++i)
				z_put(&res, out_i++, esz, z_lane(vd, i, esz));
		}
		for (unsigned j = 0; out_i < count; ++j)
			z_put(&res, out_i++, esz, z_lane(vn, j, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3fe000u) == 0x05218000u) {
		if (esz < 4u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], res = {0};
		uint16_t p = e->sve_p[pg];
		unsigned out_i = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, out_i++, esz, z_lane(vn, i, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 28. LASTA/LASTB & CLASTA/CLASTB (scalar GPR, scalar FP, vector) */
	if ((w & 0xff3ee000u) == 0x0520a000u || (w & 0xff3ee000u) == 0x05228000u ||
		(w & 0xff3ee000u) == 0x0530a000u || (w & 0xff3ee000u) == 0x052a8000u ||
		(w & 0xff3ee000u) == 0x05288000u) {
		bool is_b = (w & (1u << 16)) != 0;
		bool is_cond = (w & (1u << 19)) != 0 || (w & (1u << 20)) != 0;
		bool is_gpr = (w & (1u << 13)) != 0;
		bool is_vec = !is_gpr && is_cond && ((w & (1u << 17)) == 0);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			if (is_gpr) {
				if (is_cond)
					h->effects.read_gpr |= gpr_bit(rd);
				h->effects.write_gpr |= gpr_bit(rd);
			} else {
				if (is_cond)
					h->effects.read_vec |= vec_bit(rd);
				h->effects.write_vec |= vec_bit(rd);
			}
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p = e->sve_p[pg];
		int last = -1;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				last = (int)i;
		uint64_t val = 0;
		if (last >= 0) {
			unsigned idx = is_b ? (unsigned)last : (((unsigned)last + 1u) % count);
			val = z_lane(vn, idx, esz);
		} else if (!is_cond) {
			val = z_lane(vn, is_b ? (count - 1u) : 0u, esz);
		} else {
			if (is_gpr)
				val = c64_gpr(c, rd);
			else if (!is_vec)
				val = z_lane(c->v[rd], 0u, esz);
			else
				return C64_EXIT_BLOCK; /* CLASTA/B vector with no active lane keeps Zd */
		}
		if (is_gpr) {
			c64_set_gpr(c, rd, esz == 8u ? val : (uint32_t)val);
		} else if (is_vec) {
			c64_vector128 res = {0};
			for (unsigned i = 0; i < count; ++i)
				z_put(&res, i, esz, val);
			c->v[rd] = res;
		} else {
			c->v[rd] = (c64_vector128){.lo = val, .hi = 0};
		}
		return C64_EXIT_BLOCK;
	}

	/* 29. Predicate ZIP1/2, UZP1/2, TRN1/2 (0x05204000) & REV (0x05344000) */
	if ((w & 0xff30e210u) == 0x05204000u) {
		unsigned op = (w >> 10) & 7u;
		if (op < 6u) {
			*ok = true;
			if (!e)
				return C64_EXIT_BLOCK;
			uint16_t pn = e->sve_p[rn & 15u], pm = e->sve_p[rm & 15u], res = 0;
			unsigned half = count / 2u;
			for (unsigned i = 0; i < count; ++i) {
				bool v = false;
				switch (op) {
				case 0: v = p_active((i & 1u) ? pm : pn, i / 2u, esz); break;
				case 1: v = p_active((i & 1u) ? pm : pn, half + i / 2u, esz); break;
				case 2: v = p_active(i < half ? pn : pm, 2u * (i % half), esz); break;
				case 3: v = p_active(i < half ? pn : pm, 2u * (i % half) + 1u, esz); break;
				case 4: v = p_active((i & 1u) ? pm : pn, i & ~1u, esz); break;
				case 5: v = p_active((i & 1u) ? pm : pn, (i & ~1u) + 1u, esz); break;
				default: break;
				}
				p_set(&res, i, esz, v);
			}
			e->sve_p[rd & 15u] = res;
			return C64_EXIT_BLOCK;
		}
	}
	if ((w & 0xff3ffe10u) == 0x05344000u) {
		*ok = true;
		if (!e)
			return C64_EXIT_BLOCK;
		uint16_t pn = e->sve_p[rn & 15u], res = 0;
		for (unsigned i = 0; i < count; ++i)
			p_set(&res, i, esz, p_active(pn, count - 1u - i, esz));
		e->sve_p[rd & 15u] = res;
		return C64_EXIT_BLOCK;
	}

	/* 30. ADR Zd.<T>, [Zn.<T>, Zm.<T>, {lsl|uxtw|sxtw #sh}] (0x0420a000) */
	if ((w & 0xff20f000u) == 0x0420a000u) {
		unsigned sh = (w >> 10) & 3u;
		unsigned lane_sz = sz_bits == 2u ? 4u : 8u;
		unsigned lcnt = 16u / lane_sz;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < lcnt; ++i) {
			uint64_t base = z_lane(vn, i, lane_sz);
			uint64_t idx = z_lane(vm, i, lane_sz);
			if (sz_bits == 0u)
				idx = c64_sign_extend(idx, 32u);
			else if (sz_bits == 1u)
				idx = (uint32_t)idx;
			z_put(&res, i, lane_sz, base + (idx << sh));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 31. FCPY / FMOV Zd.<T>, Pg/M, #immVFP (0x0510c000) */
	if ((w & 0xff30e000u) == 0x0510c000u && esz >= 4u) {
		unsigned pg4 = (w >> 16) & 15u;
		unsigned imm8 = (w >> 5) & 255u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint64_t fp = sve_fp_imm8(imm8, esz);
		c64_vector128 res = c->v[rd];
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, fp);
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 32. FTSSEL (0x0420b000) & FEXPA (0x0420b800) */
	if ((w & 0xff20fc00u) == 0x0420b000u && esz >= 4u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint64_t one = esz == 4u ? UINT64_C(0x3f800000) : UINT64_C(0x3ff0000000000000);
		uint64_t sign = UINT64_C(1) << (bits - 1u);
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
			uint64_t v = (b & 1u) ? one : a;
			if (b & 2u)
				v ^= sign;
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3ffc00u) == 0x0420b800u && esz >= 4u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], res = {0};
		unsigned fbits = esz == 4u ? 23u : 52u;
		uint64_t emask = esz == 4u ? 0xffu : 0x7ffu;
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz);
			unsigned idx = (unsigned)(a & 63u);
			uint64_t exp = (a >> 6) & emask;
			double f = exp2((double)idx / 64.0) - 1.0;
			uint64_t frac = idx == 0u ? 0u : (uint64_t)llrint(f * (double)(UINT64_C(1) << fbits));
			z_put(&res, i, esz, (exp << fbits) | (frac & c64_low_mask(fbits)));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 33. SVE2 unpred MUL/PMUL/SMULH/UMULH (0x04206000) & 2-reg TBL/EXT/SPLICE */
	if ((w & 0xff20f000u) == 0x04206000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 1u && esz != 1u)
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), v;
			if (op == 0u)
				v = a * b;
			else if (op == 1u)
				v = sve_poly_mul(a, b, 8u) & 0xffu;
			else
				v = sve_mulh(a, b, bits, op == 3u);
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff20fc00u) == 0x05202800u) { /* SVE2 2-reg TBL */
		unsigned rn2 = (rn + 1u) & 31u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn1 = c->v[rn], vn2 = c->v[rn2], vm = c->v[rm], res = {0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t idx = z_lane(vm, i, esz);
			uint64_t v = idx < count ? z_lane(vn1, (unsigned)idx, esz)
						: idx < 2u * count ? z_lane(vn2, (unsigned)(idx - count), esz)
											: 0u;
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xffe0e000u) == 0x05600000u) { /* SVE2 2-reg EXT */
		unsigned rn2 = (rn + 1u) & 31u;
		unsigned imm8 = (((w >> 16) & 31u) << 3) | ((w >> 10) & 7u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn1 = c->v[rn], vn2 = c->v[rn2], res = {0};
		unsigned off = imm8 >= 16u ? 0u : imm8;
		for (unsigned i = 0; i < 16u; ++i) {
			unsigned pos = i + off;
			uint64_t v = pos < 16u ? z_lane(vn1, pos, 1u) : z_lane(vn2, pos - 16u, 1u);
			z_put(&res, i, 1u, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}
	if ((w & 0xff3fe000u) == 0x052d8000u) { /* SVE2 2-reg SPLICE */
		unsigned rn2 = (rn + 1u) & 31u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2);
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		c64_vector128 vn1 = c->v[rn], vn2 = c->v[rn2], res = {0};
		uint16_t p = e->sve_p[pg];
		int first = -1, last = -1;
		for (unsigned i = 0; i < count; ++i) {
			if (p_active(p, i, esz)) {
				if (first < 0)
					first = (int)i;
				last = (int)i;
			}
		}
		unsigned out_i = 0;
		if (first >= 0) {
			for (unsigned i = (unsigned)first; i <= (unsigned)last; ++i)
				z_put(&res, out_i++, esz, z_lane(vn1, i, esz));
		}
		for (unsigned j = 0; out_i < count; ++j)
			z_put(&res, out_i++, esz, z_lane(vn2, j, esz));
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	return C64_EXIT_UNSUPPORTED;
}

