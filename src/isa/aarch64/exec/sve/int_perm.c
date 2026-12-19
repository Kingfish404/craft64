#include "isa/aarch64/exec/sve/internal.h"

static bool sve_int_cnt_dup(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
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
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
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
				{ *out = C64_EXIT_BLOCK; return true; }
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
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 19. Bitwise immediate: ORR/EOR/AND/DUPM (0x05000000, bit21=0, bit20=0, bit19=0, bit18=0) */
	if ((w & 0xff3c0000u) == 0x05000000u) {
		uint64_t imm = 0;
		if (!sve_decode_bitmask(w, &imm, NULL))
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		unsigned opc = (w >> 22) & 3u;
		*ok = true;
		if (!e) {
			if (opc != 3u)
				h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 20. DUP (GPR) 0x05203800, DUP (indexed) 0x05202000, REV 0x05383800,
			INSR (GPR/FP) 0x05243800/0x05343800, SUNPK/UUNPK 0x05303800..0x05333800 */
	if ((w & 0xff3ffc00u) == 0x05203800u) { /* DUP Zd.<T>, Rn */
		*ok = true;
		if (!e) {
			h->effects.read_gpr |= base_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint64_t v = *c64_base_reg(c, rn);
		c64_vector128 res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, v);
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff20fc00u) == 0x05202000u) { /* DUP Zd.<T>, Zn.<T>[idx] */
		unsigned imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		if (!imm)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		unsigned dsz = imm & (0u - imm);
		if (dsz > 16u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		unsigned idx = imm / (2u * dsz);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (dsz == 16u) {
			c->v[rd] = idx == 0u ? c->v[rn] : (c64_vector128){0, 0};
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		unsigned dcnt = 16u / dsz;
		uint64_t val = idx < dcnt ? z_lane(c->v[rn], idx, dsz) : 0u;
		c64_vector128 res = {0};
		for (unsigned i = 0; i < dcnt; ++i)
			z_put(&res, i, dsz, val);
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3ffc00u) == 0x05383800u) { /* REV Zd.<T>, Zn.<T> */
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], res = {0};
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, z_lane(vn, count - 1u - i, esz));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff2ffc00u) == 0x05243800u) { /* INSR Zd.<T>, Rn / Vn */
		bool is_vec = (w & (1u << 20)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | (is_vec ? vec_bit(rn) : 0u);
			if (!is_vec)
				h->effects.read_gpr |= gpr_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vd = c->v[rd], res = {0};
		uint64_t first = is_vec ? z_lane(c->v[rn], 0u, esz) : c64_gpr(c, rn);
		z_put(&res, 0u, esz, first);
		for (unsigned i = 1; i < count; ++i)
			z_put(&res, i, esz, z_lane(vd, i - 1u, esz));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3cfc00u) == 0x05303800u) { /* SUNPKLO/HI, UUNPKLO/HI */
		if (esz == 1u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		bool hi = (w & (1u << 16)) != 0;
		bool uns = (w & (1u << 17)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 21. PUNPKLO / PUNPKHI (0x05304000 / 0x05314000) */
	if ((w & 0xfffeff00u) == 0x05304000u && ((w >> 4) & 1u) == 0u && ((w >> 9) & 1u) == 0u) {
		bool hi = (w & (1u << 16)) != 0;
		*ok = true;
		if (!e)
			{ *out = C64_EXIT_BLOCK; return true; }
		uint16_t src = e->sve_p[rn & 15u];
		uint16_t dst = 0;
		for (unsigned i = 0; i < 8u; ++i)
			if (((unsigned)src >> (hi ? 8u + i : i)) & 1u)
				dst |= (uint16_t)(1u << (2u * i));
		e->sve_p[rd & 15u] = dst;
		{ *out = C64_EXIT_BLOCK; return true; }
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
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint64_t val = is_gpr ? *c64_base_reg(c, rn) : z_lane(c->v[rn], 0u, esz);
		c64_vector128 res = c->v[rd];
		uint16_t p = e->sve_p[pg];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, val);
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff308000u) == 0x05100000u) { /* CPY Zd.<T>, Pg/{M,Z}, #imm8{, lsl #8} */
		unsigned pg4 = (w >> 16) & 15u;
		bool merging = (w & (1u << 14)) != 0;
		bool sh8 = (w & (1u << 13)) != 0;
		if (sh8 && esz == 1u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			if (merging)
				h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint64_t imm = c64_sign_extend((w >> 5) & 255u, 8u) << (sh8 ? 8u : 0u);
		c64_vector128 res = merging ? c->v[rd] : (c64_vector128){0};
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, imm);
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_int_perm(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
	/* 23. SEL Zd, Pg, Zn, Zm (0x0520c000) */
	if ((w & 0xff20c000u) == 0x0520c000u) {
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			z_put(&res, i, esz, z_lane(p_active(p, i, esz) ? vn : vm, i, esz));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 24. EXT (0x05200000, bits[15:13]==000) */
	if ((w & 0xffe0e000u) == 0x05200000u) {
		unsigned idx = (((w >> 16) & 31u) << 3) | ((w >> 10) & 7u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint8_t buf[32];
		c64_store_le64(buf, c->v[rd].lo);
		c64_store_le64(buf + 8, c->v[rd].hi);
		c64_store_le64(buf + 16, c->v[rn].lo);
		c64_store_le64(buf + 24, c->v[rn].hi);
		uint8_t ext_out[16];
		for (unsigned i = 0; i < 16u; ++i)
			ext_out[i] = (idx + i < 32u) ? buf[idx + i] : buf[(idx + i) & 31u];
		c->v[rd] = (c64_vector128){c64_load_le64(ext_out), c64_load_le64(ext_out + 8)};
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 25. TBL / TBX (0x05203000, 0x05202c00) */
	if ((w & 0xff20fc00u) == 0x05203000u || (w & 0xff20fc00u) == 0x05202c00u) {
		bool is_tbx = (w & (1u << 10)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm) | (is_tbx ? vec_bit(rd) : 0u);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = is_tbx ? c->v[rd] : (c64_vector128){0};
		for (unsigned i = 0; i < count; ++i) {
			uint64_t idx = z_lane(vm, i, esz);
			if (idx < count)
				z_put(&res, i, esz, z_lane(vn, (unsigned)idx, esz));
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 26. ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2 (0x05206000) */
	if ((w & 0xff20e000u) == 0x05206000u) {
		unsigned op = (w >> 10) & 7u;
		if (op >= 6u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 27. SPLICE (0x052c8000), COMPACT (0x05218000) */
	if ((w & 0xff3fe000u) == 0x052c8000u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3fe000u) == 0x05218000u) {
		if (esz < 4u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], res = {0};
		uint16_t p = e->sve_p[pg];
		unsigned out_i = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, out_i++, esz, z_lane(vn, i, esz));
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_int_misc_sve2(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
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
			{ *out = C64_EXIT_BLOCK; return true; }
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
				{ *out = C64_EXIT_BLOCK; return true; } /* CLASTA/B vector with no active lane keeps Zd */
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 29. Predicate ZIP1/2, UZP1/2, TRN1/2 (0x05204000) & REV (0x05344000) */
	if ((w & 0xff30e210u) == 0x05204000u) {
		unsigned op = (w >> 10) & 7u;
		if (op < 6u) {
			*ok = true;
			if (!e)
				{ *out = C64_EXIT_BLOCK; return true; }
			uint16_t pn = e->sve_p[rn & 15u], pm = e->sve_p[rm & 15u], res = 0;
			unsigned half = count / 2u;
			unsigned pmask = (1u << esz) - 1u;
			for (unsigned i = 0; i < count; ++i) {
				uint16_t src = pn;
				unsigned idx = 0;
				switch (op) {
				case 0: src = (i & 1u) ? pm : pn; idx = i / 2u; break;
				case 1: src = (i & 1u) ? pm : pn; idx = half + i / 2u; break;
				case 2: src = i < half ? pn : pm; idx = 2u * (i % half); break;
				case 3: src = i < half ? pn : pm; idx = 2u * (i % half) + 1u; break;
				case 4: src = (i & 1u) ? pm : pn; idx = i & ~1u; break;
				case 5: src = (i & 1u) ? pm : pn; idx = (i & ~1u) + 1u; break;
				default: break;
				}
				unsigned chunk = ((unsigned)src >> (idx * esz)) & pmask;
				res = (uint16_t)(res | (chunk << (i * esz)));
			}
			e->sve_p[rd & 15u] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}
	if ((w & 0xff3ffe10u) == 0x05344000u) {
		*ok = true;
		if (!e)
			{ *out = C64_EXIT_BLOCK; return true; }
		uint16_t pn = e->sve_p[rn & 15u], res = 0;
		unsigned pmask = (1u << esz) - 1u;
		for (unsigned i = 0; i < count; ++i) {
			unsigned chunk = ((unsigned)pn >> ((count - 1u - i) * esz)) & pmask;
			res = (uint16_t)(res | (chunk << (i * esz)));
		}
		e->sve_p[rd & 15u] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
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
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 31. FCPY / FMOV Zd.<T>, Pg/M, #immVFP (0x0510c000) */
	if ((w & 0xff30e000u) == 0x0510c000u && esz >= 2u) {
		unsigned pg4 = (w >> 16) & 15u;
		unsigned imm8 = (w >> 5) & 255u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rd);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint64_t fp = sve_fp_imm8(imm8, esz);
		c64_vector128 res = c->v[rd];
		uint16_t p = e->sve_p[pg4];
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				z_put(&res, i, esz, fp);
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 32. FTSSEL (0x0420b000) & FEXPA (0x0420b800) */
	if ((w & 0xff20fc00u) == 0x0420b000u && esz >= 2u) {
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
		uint64_t one = esz == 2u ? UINT64_C(0x3c00)
					: esz == 4u ? UINT64_C(0x3f800000) : UINT64_C(0x3ff0000000000000);
		uint64_t sign = UINT64_C(1) << (bits - 1u);
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
			uint64_t v = (b & 1u) ? one : a;
			if (b & 2u)
				v ^= sign;
			z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3ffc00u) == 0x0420b800u && esz >= 2u) {
		static const uint16_t fexpa_f16[32] = {
			0x000, 0x016, 0x02d, 0x045, 0x05d, 0x075, 0x08e, 0x0a8,
			0x0c2, 0x0dc, 0x0f8, 0x114, 0x130, 0x14d, 0x16b, 0x189,
			0x1a8, 0x1c8, 0x1e8, 0x209, 0x22b, 0x24e, 0x271, 0x295,
			0x2ba, 0x2e0, 0x306, 0x32e, 0x356, 0x37f, 0x3a9, 0x3d4,
		};
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn], res = {0};
		if (esz == 2u) {
			for (unsigned i = 0; i < count; ++i) {
				uint64_t a = z_lane(vn, i, 2u);
				uint64_t exp = (a >> 5) & 0x1fu;
				uint64_t frac = fexpa_f16[a & 31u];
				z_put(&res, i, 2u, (exp << 10) | frac);
			}
		} else {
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
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 33. SVE2 unpred MUL/PMUL/SMULH/UMULH (0x04206000) & 2-reg TBL/EXT/SPLICE */
	if ((w & 0xff20f000u) == 0x04206000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 1u && esz != 1u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff20fc00u) == 0x05202800u) { /* SVE2 2-reg TBL */
		unsigned rn2 = (rn + 1u) & 31u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2) | vec_bit(rm);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffe0e000u) == 0x05600000u) { /* SVE2 2-reg EXT */
		unsigned rn2 = (rn + 1u) & 31u;
		unsigned imm8 = (((w >> 16) & 31u) << 3) | ((w >> 10) & 7u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn1 = c->v[rn], vn2 = c->v[rn2], res = {0};
		unsigned off = imm8 >= 16u ? 0u : imm8;
		for (unsigned i = 0; i < 16u; ++i) {
			unsigned pos = i + off;
			uint64_t v = pos < 16u ? z_lane(vn1, pos, 1u) : z_lane(vn2, pos - 16u, 1u);
			z_put(&res, i, 1u, v);
		}
		c->v[rd] = res;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3fe000u) == 0x052d8000u) { /* SVE2 2-reg SPLICE */
		unsigned rn2 = (rn + 1u) & 31u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn) | vec_bit(rn2);
			h->effects.write_vec |= vec_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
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
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

c64_exit_kind c64_sve_dispatch_int_perm(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_exit_kind out = C64_EXIT_UNSUPPORTED;
	if (sve_int_cnt_dup(e, h, w, ok, &out))
		return out;
	if (sve_int_perm(e, h, w, ok, &out))
		return out;
	if (sve_int_misc_sve2(e, h, w, ok, &out))
		return out;
	return C64_EXIT_UNSUPPORTED;
}
