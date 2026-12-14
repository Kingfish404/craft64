#include "isa/aarch64/exec/sve/internal.h"

static bool sve_pred_imm_while(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
	/* 1. Unpredicated integer immediate ALU & DUP/FDUP (0x2520c000) */
	if ((w & 0xff20c000u) == 0x2520c000u) {
		unsigned op = (w >> 16) & 31u;
		bool sh = (w & (1u << 13)) != 0;
		unsigned imm8 = (w >> 5) & 255u;
		if (op == 25u) { /* FDUP Zd.<T>, #imm8 */
			if (esz == 1u || sh)
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			if (!e) {
				h->effects.write_vec |= vec_bit(rd);
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			uint64_t fp = sve_fp_imm8(imm8, esz);
			c64_vector128 res = {0};
			for (unsigned i = 0; i < count; ++i)
				z_put(&res, i, esz, fp);
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		if (op == 0u || op == 1u || op == 3u || (op >= 4u && op <= 11u) || op == 16u || op == 24u) {
			bool is_sh_op = (op <= 7u || op == 24u);
			if (sh && (!is_sh_op || esz == 1u))
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			if (!e) {
				if (op != 24u)
					h->effects.read_vec |= vec_bit(rd);
				h->effects.write_vec |= vec_bit(rd);
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			bool uns_imm = (op <= 7u || op == 9u || op == 11u);
			uint64_t imm = (uns_imm ? (uint64_t)imm8 : c64_sign_extend(imm8, 8u)) << (sh ? 8u : 0u);
			c64_vector128 vd = c->v[rd], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				uint64_t a = z_lane(vd, i, esz), r = 0;
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				int64_t si = (int64_t)c64_sign_extend(imm, bits);
				switch (op) {
				case 0: r = a + imm; break;
				case 1: r = a - imm; break;
				case 3: r = imm - a; break;
				case 4: r = sve_sqadd(a, imm, bits); break;
				case 5: r = sve_uqadd(a, imm, bits); break;
				case 6: r = sve_sqsub(a, imm, bits); break;
				case 7: r = sve_uqsub(a, imm); break;
				case 8: r = sa > si ? a : imm; break;
				case 9: r = a > imm ? a : imm; break;
				case 10: r = sa < si ? a : imm; break;
				case 11: r = a < imm ? a : imm; break;
				case 16: r = a * imm; break;
				case 24: r = imm; break;
				default: break;
				}
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 2. PTRUE / PTRUES (0x2518e000) & PFALSE (0x2518e400) */
	if ((w & 0xff3efc10u) == 0x2518e000u) {
		bool sets_flags = (w & (1u << 16)) != 0;
		unsigned pat = (w >> 5) & 31u;
		*ok = true;
		if (!e) {
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		unsigned n = sve_pattern_count(pat, esz);
		uint16_t res = 0;
		for (unsigned i = 0; i < n; ++i)
			p_set(&res, i, esz, true);
		e->sve_p[rd & 15u] = res;
		if (sets_flags)
			sve_pred_test(c, 0xffffu, res, esz);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xfffffff0u) == 0x2518e400u) {
		*ok = true;
		if (!e)
			{ *out = C64_EXIT_BLOCK; return true; }
		e->sve_p[rd & 15u] = 0u;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 3. WHILELT/LE/LO/LS/GE/GT/HI/HS/RW/WR (0x25200000..0x25e03c00) */
	if ((w & 0xff20c000u) == 0x25200000u) {
		unsigned op_hi = (w >> 11) & 7u;
		unsigned op_lo = (w >> 4) & 1u;
		bool sf = (w & (1u << 12)) != 0;
		bool is_cmp = (op_hi <= 3u);
		bool is_rw = (op_hi == 6u) && sf && ((w & (1u << 10)) == 0);
		if (is_cmp || is_rw) {
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= gpr_bit(rn) | gpr_bit(rm);
				h->effects.write_state |= C64_H_NZCV;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			uint64_t op1 = c64_gpr(c, rn), op2 = c64_gpr(c, rm);
			if (!sf) {
				op1 = (uint32_t)op1;
				op2 = (uint32_t)op2;
			}
			uint16_t res = 0;
			bool active = true;
			for (unsigned i = 0; i < count; ++i) {
				if (active) {
					if (is_rw) {
						uint64_t diff = op2 - op1;
						active = (diff >= (uint64_t)(i + 1u) * esz) || (diff == 0u && op_lo == 0u);
						if (op_lo == 1u) /* WHILERW */
							active = (op1 + i * esz < op2) || (op2 + esz <= op1);
						else /* WHILEWR */
							active = (op1 + i * esz < op2) || (op2 <= op1);
					} else {
						uint64_t cur = sf ? (op1 + i) : (uint32_t)(op1 + i);
						bool uns = (op_hi & 1u) != 0 || ((w & (1u << 11)) != 0);
						/* Exact decoding from objdump:
							whilelt: bit11=0, bit10=1, bit4=0
							whilele: bit11=0, bit10=1, bit4=1
							whilelo: bit11=1, bit10=1, bit4=0
							whilels: bit11=1, bit10=1, bit4=1
							whilege: bit11=0, bit10=0, bit4=0
							whilegt: bit11=0, bit10=0, bit4=1
							whilehs: bit11=1, bit10=0, bit4=0
							whilehi: bit11=1, bit10=0, bit4=1 */
						bool lt_mode = (w & (1u << 10)) != 0;
						uns = (w & (1u << 11)) != 0;
						if (lt_mode) {
							if (uns)
								active = op_lo ? (cur <= op2) : (cur < op2);
							else {
								int64_t s1 = sf ? (int64_t)cur : (int64_t)(int32_t)cur;
								int64_t s2 = sf ? (int64_t)op2 : (int64_t)(int32_t)op2;
								active = op_lo ? (s1 <= s2) : (s1 < s2);
							}
							/* Check wrap on cur */
							if (i > 0u) {
								uint64_t prev = sf ? (op1 + i - 1u) : (uint32_t)(op1 + i - 1u);
								if (uns && cur < prev)
									active = false;
								if (!uns) {
									int64_t sp = sf ? (int64_t)prev : (int64_t)(int32_t)prev;
									int64_t sc = sf ? (int64_t)cur : (int64_t)(int32_t)cur;
									if (sc < sp)
										active = false;
								}
							}
						} else {
							uint64_t dec = sf ? (op1 - i) : (uint32_t)(op1 - i);
							if (uns)
								active = op_lo ? (dec > op2) : (dec >= op2);
							else {
								int64_t s1 = sf ? (int64_t)dec : (int64_t)(int32_t)dec;
								int64_t s2 = sf ? (int64_t)op2 : (int64_t)(int32_t)op2;
								active = op_lo ? (s1 > s2) : (s1 >= s2);
							}
						}
					}
				}
				p_set(&res, i, esz, active);
			}
			e->sve_p[rd & 15u] = res;
			sve_pred_test(c, 0xffffu, res, esz);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 3b. CTERMEQ / CTERMNE (0x25a02000 / 0x25e02000) */
	if ((w & 0xffa0fc0fu) == 0x25a02000u) {
		bool sf = (w & (1u << 22)) != 0;
		bool ne = (w & (1u << 4)) != 0;
		*ok = true;
		if (!e) {
			h->effects.read_gpr |= gpr_bit(rn) | gpr_bit(rm);
			h->effects.read_state |= C64_H_NZCV;
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint64_t a = sf ? c64_gpr(c, rn) : (uint32_t)c64_gpr(c, rn);
		uint64_t b = sf ? c64_gpr(c, rm) : (uint32_t)c64_gpr(c, rm);
		bool term = ne ? (a != b) : (a == b);
		c->nzcv = (c->nzcv & 0x60000000u) | (term ? 0x80000000u : 0x10000000u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 4. PTEST (0x2550c000) */
	if ((w & 0xffffc21fu) == 0x2550c000u) {
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t mask = e->sve_p[pg4];
		uint16_t pn = e->sve_p[rn & 15u];
		sve_pred_test(c, mask, (uint16_t)(pn & mask), 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_pred_logic_ffr(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
	/* 5. Predicate logical: AND/BIC/EOR/SEL/ORR/ORN/NOR/NAND + S (0x25004000) */
	if ((w & 0xff30c000u) == 0x25004000u && ((w >> 14) & 3u) == 1u) {
		/* Exclude BRKA/B/N which have bits[20:16] == 0x10 or 0x18 */
		if (((w >> 20) & 1u) == 0u) {
			unsigned pg4 = (w >> 10) & 15u;
			bool o2 = (w & (1u << 23)) != 0;
			bool sets_flags = (w & (1u << 22)) != 0;
			bool o3 = (w & (1u << 9)) != 0;
			bool o4 = (w & (1u << 4)) != 0;
			if (!o2 && sets_flags && o3 && o4)
				{ *out = C64_EXIT_UNSUPPORTED; return true; } /* SEL has no S form */
			*ok = true;
			if (!e) {
				if (sets_flags)
					h->effects.write_state |= C64_H_NZCV;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			uint16_t p_g = e->sve_p[pg4];
			uint16_t p_n = e->sve_p[rn & 15u];
			uint16_t p_m = e->sve_p[rm & 15u];
			uint16_t res = 0;
			if (!o2 && !o3 && !o4)
				res = (uint16_t)(p_g & p_n & p_m); /* AND */
			else if (!o2 && !o3 && o4)
				res = (uint16_t)(p_g & p_n & ~p_m); /* BIC */
			else if (!o2 && o3 && !o4)
				res = (uint16_t)(p_g & (p_n ^ p_m)); /* EOR */
			else if (!o2 && o3 && o4)
				res = (uint16_t)((p_g & p_n) | (~p_g & p_m)); /* SEL */
			else if (o2 && !o3 && !o4)
				res = (uint16_t)(p_g & (p_n | p_m)); /* ORR */
			else if (o2 && !o3 && o4)
				res = (uint16_t)(p_g & (p_n | ~p_m)); /* ORN */
			else if (o2 && o3 && !o4)
				res = (uint16_t)(p_g & ~(p_n | p_m)); /* NOR */
			else
				res = (uint16_t)(p_g & ~(p_n & p_m)); /* NAND */
			e->sve_p[rd & 15u] = res;
			if (sets_flags)
				sve_pred_test(c, p_g, res, 1u);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 6. BRKA/BRKB (+S, /Z, /M), BRKPA/BRKPB (+S), BRKN (+S) */
	if ((w & 0xff3fc200u) == 0x25104000u) { /* BRKA/BRKB */
		bool is_b = (w & (1u << 23)) != 0;
		bool sets_flags = (w & (1u << 22)) != 0;
		bool merging = (w & (1u << 4)) != 0;
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u];
		uint16_t res = merging ? e->sve_p[rd & 15u] : 0u;
		bool brk = false;
		for (unsigned i = 0; i < 16u; ++i) {
			if (p_active(p_g, i, 1u)) {
				if (is_b && p_active(p_n, i, 1u))
					brk = true;
				p_set(&res, i, 1u, !brk);
				if (!is_b && p_active(p_n, i, 1u))
					brk = true;
			}
		}
		e->sve_p[rd & 15u] = res;
		if (sets_flags)
			sve_pred_test(c, p_g, res, 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffb0c200u) == 0x2500c000u) { /* BRKPA/BRKPB */
		bool is_b = (w & (1u << 4)) != 0;
		bool sets_flags = (w & (1u << 22)) != 0;
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u], p_m = e->sve_p[rm & 15u];
		uint16_t res = 0;
		bool brk = false;
		for (unsigned i = 0; i < 16u; ++i)
			if (p_active(p_g, i, 1u) && p_active(p_n, i, 1u))
				brk = true;
		for (unsigned i = 0; i < 16u; ++i) {
			if (p_active(p_g, i, 1u)) {
				if (is_b && p_active(p_m, i, 1u))
					brk = true;
				p_set(&res, i, 1u, !brk);
				if (!is_b && p_active(p_m, i, 1u))
					brk = true;
			}
		}
		e->sve_p[rd & 15u] = res;
		if (sets_flags)
			sve_pred_test(c, p_g, res, 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffbfc210u) == 0x25184000u) { /* BRKN */
		bool sets_flags = (w & (1u << 22)) != 0;
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u];
		bool last = false;
		for (unsigned i = 0; i < 16u; ++i)
			if (p_active(p_g, i, 1u))
				last = p_active(p_n, i, 1u);
		uint16_t res = last ? e->sve_p[rd & 15u] : 0u;
		e->sve_p[rd & 15u] = res;
		if (sets_flags)
			sve_pred_test(c, 0xffffu, res, 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 7. PFIRST (0x2558c000), PNEXT (0x2519c400) */
	if ((w & 0xfffffe10u) == 0x2558c000u) {
		*ok = true;
		if (!e) {
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[rn & 15u], res = e->sve_p[rd & 15u];
		for (unsigned i = 0; i < 16u; ++i) {
			if (p_active(p_g, i, 1u)) {
				p_set(&res, i, 1u, true);
				break;
			}
		}
		e->sve_p[rd & 15u] = res;
		sve_pred_test(c, p_g, res, 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3ffe10u) == 0x2519c400u) {
		*ok = true;
		if (!e) {
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[rn & 15u], p_d = e->sve_p[rd & 15u], res = 0;
		int next = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p_d, i, esz))
				next = (int)i + 1;
		for (unsigned i = (unsigned)next; i < count; ++i) {
			if (p_active(p_g, i, esz)) {
				p_set(&res, i, esz, true);
				break;
			}
		}
		e->sve_p[rd & 15u] = res;
		sve_pred_test(c, p_g, res, esz);
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 8. RDFFR / RDFFRS / WRFFR / SETFFR */
	if ((w & 0xfffffff0u) == 0x2519f000u) { /* RDFFR unpred */
		*ok = true;
		if (e)
			e->sve_p[rd & 15u] = e->sve_ffr;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xffbffe10u) == 0x2518f000u) { /* RDFFR(S) pred */
		bool sets_flags = (w & (1u << 22)) != 0;
		*ok = true;
		if (!e) {
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t p_g = e->sve_p[rn & 15u];
		uint16_t res = (uint16_t)(e->sve_ffr & p_g);
		e->sve_p[rd & 15u] = res;
		if (sets_flags)
			sve_pred_test(c, p_g, res, 1u);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xfffffe1fu) == 0x25289000u) { /* WRFFR */
		*ok = true;
		if (e)
			e->sve_ffr = e->sve_p[rn & 15u];
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (w == 0x252c9000u) { /* SETFFR */
		*ok = true;
		if (e)
			e->sve_ffr = 0xffffu;
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

static bool sve_pred_cnt_cmp(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok, c64_exit_kind *out) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;
	unsigned bits = esz * 8u;
	unsigned count = 16u / esz;

	(void)c; (void)rd; (void)rn; (void)rm; (void)pg; (void)sz_bits; (void)esz; (void)count;
	(void)bits;
	/* 9. CNTP / INCP / DECP */
	if ((w & 0xff3fc200u) == 0x25208000u) { /* CNTP Xd, Pg, Pn.<T> */
		unsigned pg4 = (w >> 10) & 15u;
		*ok = true;
		if (!e) {
			h->effects.write_gpr |= gpr_bit(rd);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t mask = (uint16_t)(e->sve_p[pg4] & e->sve_p[rn & 15u]);
		unsigned cnt = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(mask, i, esz))
				++cnt;
		c64_set_gpr(c, rd, cnt);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3cf200u) == 0x25288000u) { /* SQINCP / UQINCP / SQDECP / UQDECP */
		unsigned op = (w >> 16) & 3u;
		unsigned mode = (w >> 10) & 3u;
		if (mode == 1u || (mode == 0u && esz == 1u))
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		bool is_gpr = mode >= 2u;
		bool is_64 = mode == 3u;
		bool uns = (op & 1u) != 0;
		bool is_dec = (op & 2u) != 0;
		*ok = true;
		if (!e) {
			if (is_gpr) {
				h->effects.read_gpr |= gpr_bit(rd);
				h->effects.write_gpr |= gpr_bit(rd);
			} else {
				h->effects.read_vec |= vec_bit(rd);
				h->effects.write_vec |= vec_bit(rd);
			}
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t pm = e->sve_p[rn & 15u];
		uint64_t cnt = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(pm, i, esz))
				++cnt;
		if (is_gpr) {
			unsigned gbits = is_64 ? 64u : 32u;
			uint64_t cur = is_64 ? c64_gpr(c, rd) : (uint32_t)c64_gpr(c, rd);
			uint64_t r = uns ? (is_dec ? sve_uqsub(cur, cnt) : sve_uqadd(cur, cnt, gbits))
							: (is_dec ? sve_sqsub(cur, cnt, gbits) : sve_sqadd(cur, cnt, gbits));
			if (!is_64)
				r = uns ? (uint32_t)r : c64_sign_extend(r, 32u);
			c64_set_gpr(c, rd, r);
		} else {
			c64_vector128 vd = c->v[rd], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				uint64_t a = z_lane(vd, i, esz);
				uint64_t r = uns ? (is_dec ? sve_uqsub(a, cnt) : sve_uqadd(a, cnt, bits))
								: (is_dec ? sve_sqsub(a, cnt, bits) : sve_sqadd(a, cnt, bits));
				z_put(&res, i, esz, r);
			}
			c->v[rd] = res;
		}
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff3ef600u) == 0x252c8000u) { /* INCP / DECP scalar & vector */
		bool is_dec = (w & (1u << 16)) != 0;
		bool is_gpr = (w & (1u << 11)) != 0;
		if (!is_gpr && esz == 1u)
			{ *out = C64_EXIT_UNSUPPORTED; return true; }
		*ok = true;
		if (!e) {
			if (is_gpr) {
				h->effects.read_gpr |= gpr_bit(rd);
				h->effects.write_gpr |= gpr_bit(rd);
			} else {
				h->effects.read_vec |= vec_bit(rd);
				h->effects.write_vec |= vec_bit(rd);
			}
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		uint16_t pm = e->sve_p[rn & 15u];
		uint64_t cnt = 0;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(pm, i, esz))
				++cnt;
		if (is_gpr) {
			uint64_t cur = c64_gpr(c, rd);
			c64_set_gpr(c, rd, is_dec ? cur - cnt : cur + cnt);
		} else {
			c64_vector128 vd = c->v[rd], res = {0};
			for (unsigned i = 0; i < count; ++i) {
				uint64_t a = z_lane(vd, i, esz);
				z_put(&res, i, esz, is_dec ? a - cnt : a + cnt);
			}
			c->v[rd] = res;
		}
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	/* 10. Integer vector compares: reg-reg (0x24000000), reg-wide (0x24002000),
			reg-simm5 (0x25000000), reg-uimm7 (0x2420c000) */
	if ((w & 0xff200000u) == 0x24000000u) {
		bool bit15 = (w & (1u << 15)) != 0;
		bool bit14 = (w & (1u << 14)) != 0;
		bool bit13 = (w & (1u << 13)) != 0;
		bool o2 = (w & (1u << 4)) != 0;
		bool is_wide = bit13;
		if (!bit15 && !bit14 && !bit13) { /* CMPHS / CMPHI */
			*ok = true;
		} else if (bit15 && !bit14 && !bit13) { /* CMPGE / CMPGT */
			*ok = true;
		} else if (bit15 && !bit14 && bit13) { /* CMPEQ / CMPNE (wait: bit15=1,14=0,13=1 -> a420) */
			*ok = true;
			is_wide = false;
		} else if (!bit15 && bit13) { /* wide signed/eq: 0x24002000=EQ/NE, 4000=GE/GT, 6000=LT/LE */
			if (esz == 8u)
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
		} else if (!bit15 && bit14 && !bit13) { /* wide signed GE/GT */
			if (esz == 8u)
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			is_wide = true;
		} else if (bit15 && bit14) { /* wide unsigned HS/HI/LO/LS */
			if (esz == 8u)
				{ *out = C64_EXIT_UNSUPPORTED; return true; }
			*ok = true;
			is_wide = true;
		}
		if (*ok) {
			if (!e) {
				h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
				h->effects.write_state |= C64_H_NZCV;
				{ *out = C64_EXIT_BLOCK; return true; }
			}
			c64_vector128 vn = c->v[rn], vm = c->v[rm];
			uint16_t p_g = e->sve_p[pg], res = 0;
			unsigned op3 = (w >> 13) & 7u;
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p_g, i, esz))
					continue;
				uint64_t a = z_lane(vn, i, esz);
				uint64_t b = is_wide ? z_lane(vm, (i * esz) / 8u, 8u) : z_lane(vm, i, esz);
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				int64_t sb = is_wide ? (int64_t)b : (int64_t)c64_sign_extend(b, bits);
				bool cmp = false;
				if (!is_wide) {
					if (op3 == 0u)
						cmp = o2 ? (a > b) : (a >= b);
					else if (op3 == 4u)
						cmp = o2 ? (sa > sb) : (sa >= sb);
					else
						cmp = o2 ? (a != b) : (a == b);
				} else {
					if (op3 == 1u)
						cmp = o2 ? (sa != sb) : (sa == sb);
					else if (op3 == 2u)
						cmp = o2 ? (sa > sb) : (sa >= sb);
					else if (op3 == 3u)
						cmp = o2 ? (sa <= sb) : (sa < sb);
					else if (op3 == 6u)
						cmp = o2 ? (a > b) : (a >= b);
					else
						cmp = o2 ? (a <= b) : (a < b);
				}
				p_set(&res, i, esz, cmp);
			}
			e->sve_p[rd & 15u] = res;
			sve_pred_test(c, p_g, res, esz);
			{ *out = C64_EXIT_BLOCK; return true; }
		}
	}

	/* 11. Integer vector compares with immediate: signed (0x25000000/2000/8000), unsigned (0x2420c000/e000) */
	if ((w & 0xff204000u) == 0x25000000u && (((w >> 13) & 7u) == 0u || ((w >> 13) & 7u) == 1u ||
											((w >> 13) & 7u) == 4u)) {
		unsigned op3 = (w >> 13) & 7u;
		bool o2 = (w & (1u << 4)) != 0;
		int64_t imm = (int64_t)c64_sign_extend((w >> 16) & 31u, 5u);
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p_g = e->sve_p[pg], res = 0;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p_g, i, esz))
				continue;
			int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
			bool cmp = false;
			if (op3 == 0u)
				cmp = o2 ? (sa > imm) : (sa >= imm);
			else if (op3 == 1u)
				cmp = o2 ? (sa <= imm) : (sa < imm);
			else
				cmp = o2 ? (sa != imm) : (sa == imm);
			p_set(&res, i, esz, cmp);
		}
		e->sve_p[rd & 15u] = res;
		sve_pred_test(c, p_g, res, esz);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((w & 0xff200000u) == 0x24200000u) { /* CMPHS/HI/LO/LS with uimm7 */
		bool is_lo = (w & (1u << 13)) != 0;
		bool o2 = (w & (1u << 4)) != 0;
		uint64_t imm = (w >> 14) & 127u;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.write_state |= C64_H_NZCV;
			{ *out = C64_EXIT_BLOCK; return true; }
		}
		c64_vector128 vn = c->v[rn];
		uint16_t p_g = e->sve_p[pg], res = 0;
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p_g, i, esz))
				continue;
			uint64_t a = z_lane(vn, i, esz);
			bool cmp = is_lo ? (o2 ? (a <= imm) : (a < imm)) : (o2 ? (a > imm) : (a >= imm));
			p_set(&res, i, esz, cmp);
		}
		e->sve_p[rd & 15u] = res;
		sve_pred_test(c, p_g, res, esz);
		{ *out = C64_EXIT_BLOCK; return true; }
	}

	return false;
}

c64_exit_kind c64_sve_dispatch_pred(c64_exec_state *e, c64_helper *h, uint32_t w, bool *ok) {
	c64_exit_kind out = C64_EXIT_UNSUPPORTED;
	if (sve_pred_imm_while(e, h, w, ok, &out))
		return out;
	if (sve_pred_logic_ffr(e, h, w, ok, &out))
		return out;
	if (sve_pred_cnt_cmp(e, h, w, ok, &out))
		return out;
	return C64_EXIT_UNSUPPORTED;
}
