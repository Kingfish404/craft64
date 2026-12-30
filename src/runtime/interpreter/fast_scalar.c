#include "runtime/interpreter/internal.h"

static inline bool interp_decode_logical_imm(bool sf, unsigned n, unsigned immr, unsigned imms,
											uint64_t *out) {
	unsigned comb = (n << 6) | (~imms & 63u);
	if (!comb)
		return false;
	unsigned len = 31u - (unsigned)__builtin_clz(comb);
	if (len < 1u || (!sf && len >= 6u))
		return false;
	unsigned esize = 1u << len;
	unsigned levels = esize - 1u;
	unsigned s = imms & levels;
	if (s == levels)
		return false;
	unsigned r = immr & levels;
	uint64_t welem = c64_low_mask(s + 1u);
	if (r)
		welem = (welem >> r) | ((welem << (esize - r)) & c64_low_mask(esize));
	for (unsigned sh = esize; sh < 64u; sh <<= 1)
		welem |= welem << sh;
	*out = sf ? welem : (uint32_t)welem;
	return true;
}

static inline bool fast_dp_imm(c64_guest_context *c, uint64_t pc, uint32_t w,
							c64_exit_kind *kind_out) {
	if ((w & 0x1f800000u) == 0x11000000u) { /* ADD/SUB/ADDS/SUBS imm */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t imm = (uint64_t)((w >> 10) & 0xfffu) << (((w >> 22) & 1u) ? 12u : 0u);
		uint64_t a = rn == 31u ? c->sp : c->x[rn];
		if (!sf)
			a = (uint32_t)a;
		uint64_t res = sub ? (a - imm) : (a + imm);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, imm, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		else if (!setf)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f000000u) == 0x10000000u) { /* ADR / ADRP */
		bool page = (w >> 31) != 0;
		unsigned rd = w & 31u;
		uint64_t raw = (((uint64_t)((w >> 5) & 0x7ffffu)) << 2) | ((w >> 29) & 3u);
		int64_t off = (int64_t)c64_sign_extend(raw, 21u);
		uint64_t val = page ? ((pc & ~UINT64_C(4095)) + ((uint64_t)off << 12))
							: (pc + (uint64_t)off);
		if (rd < 31u)
			c->x[rd] = val;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x12800000u) { /* MOVN / MOVZ / MOVK */
		unsigned opc = (w >> 29) & 3u;
		bool sf = (w >> 31) != 0;
		unsigned hw = (w >> 21) & 3u;
		if (opc == 1u || (!sf && hw >= 2u))
			return false;
		unsigned rd = w & 31u;
		uint64_t imm16 = (uint64_t)((w >> 5) & 0xffffu);
		unsigned shift = hw * 16u;
		uint64_t res;
		if (opc == 2u)
			res = imm16 << shift;
		else if (opc == 0u)
			res = ~(imm16 << shift);
		else
			res = ((rd < 31u ? c->x[rd] : 0) & ~(UINT64_C(0xffff) << shift)) | (imm16 << shift);
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x12000000u) { /* AND/ORR/EOR/ANDS imm */
		bool sf = (w >> 31) != 0;
		unsigned opc = (w >> 29) & 3u;
		uint64_t imm = 0;
		if (!interp_decode_logical_imm(sf, (w >> 22) & 1u, (w >> 16) & 63u, (w >> 10) & 63u, &imm))
			return false;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		if (!sf)
			a = (uint32_t)a;
		uint64_t res = (opc == 0u || opc == 3u) ? (a & imm) : opc == 1u ? (a | imm) : (a ^ imm);
		if (!sf)
			res = (uint32_t)res;
		if (opc == 3u)
			c->nzcv = c64_ir_flags(res, 0, res, sf ? C64_I64 : C64_I32, false);
		if (rd < 31u)
			c->x[rd] = res;
		else if (opc != 3u)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x13000000u) { /* SBFM / BFM / UBFM */
		unsigned opc = (w >> 29) & 3u;
		bool sf = (w >> 31) != 0;
		bool n = ((w >> 22) & 1u) != 0;
		unsigned immr = (w >> 16) & 63u, imms = (w >> 10) & 63u;
		if (opc == 3u || n != sf || (!sf && (immr >= 32u || imms >= 32u)))
			return false;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t src = rn < 31u ? c->x[rn] : 0;
		if (!sf)
			src = (uint32_t)src;
		uint64_t res;
		if (opc == 1u) {
			uint64_t dst = rd < 31u ? c->x[rd] : 0;
			if (!sf)
				dst = (uint32_t)dst;
			if (imms >= immr) {
				unsigned width = imms - immr + 1u;
				uint64_t mask = c64_low_mask(width);
				res = (dst & ~mask) | ((src >> immr) & mask);
			} else {
				unsigned lshift = (sf ? 64u : 32u) - immr;
				unsigned width = imms + 1u;
				uint64_t mask = c64_low_mask(width) << lshift;
				res = (dst & ~mask) | ((src << lshift) & mask);
			}
		} else if (imms >= immr) {
			unsigned width = imms - immr + 1u;
			uint64_t v = src >> immr;
			res = opc == 0u ? c64_sign_extend(v, width) : (v & c64_low_mask(width));
		} else {
			unsigned lshift = (sf ? 64u : 32u) - immr;
			unsigned width = imms + 1u;
			uint64_t v = opc == 0u ? c64_sign_extend(src, width) : (src & c64_low_mask(width));
			res = v << lshift;
		}
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fa00000u) == 0x13800000u) { /* EXTR */
		bool sf = (w >> 31) != 0;
		bool n = ((w >> 22) & 1u) != 0;
		unsigned imms = (w >> 10) & 63u;
		if (n != sf || (!sf && imms >= 32u))
			return false;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t hi = rn < 31u ? c->x[rn] : 0;
		uint64_t lo = rm < 31u ? c->x[rm] : 0;
		uint64_t res;
		if (!sf) {
			uint32_t h32 = (uint32_t)hi, l32 = (uint32_t)lo;
			res = imms ? (uint32_t)((l32 >> imms) | (h32 << (32u - imms))) : l32;
		} else {
			res = imms ? ((lo >> imms) | (hi << (64u - imms))) : lo;
		}
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}

static inline bool fast_branch_sys(c64_engine *e, c64_guest_context *c, uint64_t pc, uint32_t w,
								c64_exit_kind *kind_out) {
	if ((w & 0x7c000000u) == 0x14000000u) { /* B / BL */
		if (w >> 31)
			c->x[30] = pc + 4u;
		int64_t off = (int64_t)c64_sign_extend(w & 0x3ffffffu, 26u) * 4;
		c->pc.value = pc + (uint64_t)off;
		*kind_out = C64_EXIT_BRANCH;
		return true;
	}
	if ((w & 0xff000010u) == 0x54000000u) { /* B.cond */
		if (c64_condition_holds((c64_condition)(w & 15u), c->nzcv)) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0x7e000000u) == 0x34000000u) { /* CBZ / CBNZ */
		bool sf = (w >> 31) != 0;
		bool nz = ((w >> 24) & 1u) != 0;
		unsigned rt = w & 31u;
		uint64_t v = rt < 31u ? c->x[rt] : 0;
		if (!sf)
			v = (uint32_t)v;
		if ((v != 0) == nz) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0x7e000000u) == 0x36000000u) { /* TBZ / TBNZ */
		bool nz = ((w >> 24) & 1u) != 0;
		unsigned rt = w & 31u;
		unsigned bit = ((w >> 26) & 0x20u) | ((w >> 19) & 0x1fu);
		uint64_t v = rt < 31u ? c->x[rt] : 0;
		if ((((v >> bit) & 1u) != 0) == nz) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x3fffu, 14u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0xff9ffc1fu) == 0xd61f0000u) { /* BR / BLR / RET */
		unsigned op = (w >> 21) & 3u;
		if (op == 3u)
			return false;
		unsigned rn = (w >> 5) & 31u;
		uint64_t target = rn < 31u ? c->x[rn] : 0;
		if (op == 1u)
			c->x[30] = pc + 4u;
		c->pc.value = target;
		*kind_out = C64_EXIT_BRANCH;
		return true;
	}
	if ((w & 0xffffffe0u) == 0xd53bd040u) { /* MRS Xt, TPIDR_EL0 */
		unsigned rt = w & 31u;
		if (rt < 31u)
			c->x[rt] = c->tpidr_el0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if (w == 0xd503201fu || w == 0xd503203fu || w == 0xd503205fu || w == 0xd503207fu ||
		w == 0xd503209fu || w == 0xd50320bfu || w == 0xd503229fu ||
		(w & 0xffffff3fu) == 0xd503241fu) { /* NOP / YIELD / WFE / WFI / SEV / SEVL / CSDB / BTI */
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfffff0ffu) == 0xd503305fu) { /* CLREX */
		c64_reservation_clear(&e->reservation);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfffff0ffu) == 0xd503309fu || (w & 0xfffff0ffu) == 0xd50330bfu ||
		(w & 0xfffff0ffu) == 0xd50330dfu) { /* DSB / DMB / ISB */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}

static inline bool fast_dp_reg(c64_guest_context *c, uint64_t pc, uint32_t w,
							c64_exit_kind *kind_out) {
	if ((w & 0x1f000000u) == 0x0a000000u) { /* AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS shifted reg */
		unsigned shift = (w >> 22) & 3u;
		bool sf = (w >> 31) != 0;
		bool inv = ((w >> 21) & 1u) != 0;
		unsigned imm6 = (w >> 10) & 63u;
		if (shift == 3u || (!sf && imm6 >= 32u))
			return false;
		unsigned opc = (w >> 29) & 3u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0, m = rm < 31u ? c->x[rm] : 0, b;
		if (!sf) {
			a = (uint32_t)a;
			uint32_t m32 = (uint32_t)m;
			b = shift == 0u ? (uint32_t)(m32 << imm6)
							: shift == 1u ? (m32 >> imm6) : (uint32_t)((int32_t)m32 >> imm6);
			if (inv)
				b = (uint32_t)~b;
		} else {
			b = shift == 0u ? (m << imm6)
							: shift == 1u ? (m >> imm6) : (uint64_t)((int64_t)m >> imm6);
			if (inv)
				b = ~b;
		}
		uint64_t res = (opc == 0u || opc == 3u) ? (a & b) : opc == 1u ? (a | b) : (a ^ b);
		if (!sf)
			res = (uint32_t)res;
		if (opc == 3u)
			c->nzcv = c64_ir_flags(res, 0, res, sf ? C64_I64 : C64_I32, false);
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f200000u) == 0x0b000000u) { /* ADD/SUB/ADDS/SUBS shifted reg */
		unsigned shift = (w >> 22) & 3u;
		bool sf = (w >> 31) != 0;
		unsigned imm6 = (w >> 10) & 63u;
		if (shift == 3u || (!sf && imm6 >= 32u))
			return false;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0, m = rm < 31u ? c->x[rm] : 0, b;
		if (!sf) {
			a = (uint32_t)a;
			uint32_t m32 = (uint32_t)m;
			b = shift == 0u ? (uint32_t)(m32 << imm6)
							: shift == 1u ? (m32 >> imm6) : (uint32_t)((int32_t)m32 >> imm6);
		} else {
			b = shift == 0u ? (m << imm6)
							: shift == 1u ? (m >> imm6) : (uint64_t)((int64_t)m >> imm6);
		}
		uint64_t res = sub ? (a - b) : (a + b);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1fe00000u) == 0x0b200000u) { /* ADD/SUB/ADDS/SUBS extended reg */
		unsigned imm3 = (w >> 10) & 7u;
		if (imm3 > 4u)
			return false;
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned opt = (w >> 13) & 7u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn == 31u ? c->sp : c->x[rn];
		uint64_t m = rm < 31u ? c->x[rm] : 0;
		unsigned bits = 8u << (opt & 3u);
		uint64_t b = (opt & 4u) ? c64_sign_extend(m, bits) : (m & c64_low_mask(bits));
		b <<= imm3;
		if (!sf) {
			a = (uint32_t)a;
			b = (uint32_t)b;
		}
		uint64_t res = sub ? (a - b) : (a + b);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		else if (!setf)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fe00800u) == 0x1a800000u) { /* CSEL / CSINC / CSINV / CSNEG */
		bool sf = (w >> 31) != 0;
		bool op = ((w >> 30) & 1u) != 0;
		bool op2 = ((w >> 10) & 1u) != 0;
		unsigned cond = (w >> 12) & 15u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t res;
		if (c64_condition_holds((c64_condition)cond, c->nzcv)) {
			res = rn < 31u ? c->x[rn] : 0;
		} else {
			res = rm < 31u ? c->x[rm] : 0;
			if (op)
				res = ~res;
			if (op2)
				res += 1u;
		}
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fe00410u) == 0x3a400000u) { /* CCMP / CCMN (reg & imm) */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool is_imm = ((w >> 11) & 1u) != 0;
		unsigned cond = (w >> 12) & 15u;
		unsigned rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		if (c64_condition_holds((c64_condition)cond, c->nzcv)) {
			uint64_t a = rn < 31u ? c->x[rn] : 0;
			uint64_t b = is_imm ? (uint64_t)rm : (rm < 31u ? c->x[rm] : 0);
			if (!sf) {
				a = (uint32_t)a;
				b = (uint32_t)b;
			}
			uint64_t res = sub ? (a - b) : (a + b);
			if (!sf)
				res = (uint32_t)res;
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		} else {
			c->nzcv = (w & 15u) << 28;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fe00000u) == 0x1b000000u) { /* MADD / MSUB */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 15) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, ra = (w >> 10) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = ra < 31u ? c->x[ra] : 0;
		uint64_t n = rn < 31u ? c->x[rn] : 0;
		uint64_t m = rm < 31u ? c->x[rm] : 0;
		uint64_t res = sub ? (a - n * m) : (a + n * m);
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fe0f000u) == 0x1ac02000u) { /* LSLV / LSRV / ASRV / RORV */
		bool sf = (w >> 31) != 0;
		unsigned op2 = (w >> 10) & 3u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		unsigned sh = (unsigned)((rm < 31u ? c->x[rm] : 0) & (sf ? 63u : 31u));
		uint64_t res;
		if (!sf) {
			uint32_t a32 = (uint32_t)a;
			if (op2 == 0u)
				res = (uint32_t)(a32 << sh);
			else if (op2 == 1u)
				res = a32 >> sh;
			else if (op2 == 2u)
				res = (uint32_t)((int32_t)a32 >> sh);
			else
				res = sh ? (uint32_t)((a32 >> sh) | (a32 << (32u - sh))) : a32;
		} else {
			if (op2 == 0u)
				res = a << sh;
			else if (op2 == 1u)
				res = a >> sh;
			else if (op2 == 2u)
				res = (uint64_t)((int64_t)a >> sh);
			else
				res = sh ? ((a >> sh) | (a << (64u - sh))) : a;
		}
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fe0f800u) == 0x1ac00800u) { /* UDIV / SDIV */
		bool sf = (w >> 31) != 0;
		bool sign = ((w >> 10) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		uint64_t b = rm < 31u ? c->x[rm] : 0;
		uint64_t res = 0;
		if (!sf) {
			uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b;
			if (b32) {
				if (sign)
					res = (a32 == 0x80000000u && b32 == 0xffffffffu)
							? 0x80000000u
							: (uint32_t)((int32_t)a32 / (int32_t)b32);
				else
					res = a32 / b32;
			}
		} else if (b) {
			if (sign)
				res = (a == UINT64_C(0x8000000000000000) && b == UINT64_MAX)
						? UINT64_C(0x8000000000000000)
						: (uint64_t)((int64_t)a / (int64_t)b);
			else
				res = a / b;
		}
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7ffffc00u) == 0x5ac01000u) { /* CLZ */
		bool sf = (w >> 31) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		uint64_t res;
		if (!sf) {
			uint32_t a32 = (uint32_t)a;
			res = a32 ? (uint64_t)__builtin_clz(a32) : 32u;
		} else {
			res = a ? (uint64_t)__builtin_clzll(a) : 64u;
		}
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}

static inline bool fast_ldst(c64_engine *e, c64_guest_context *c, uint64_t pc, uint32_t w,
							c64_exit_kind *kind_out) {
	if ((w & 0x3f800000u) == 0x39000000u) { /* LDR/STR unsigned scaled offset (8/16/32/64) */
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << size);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!c64_interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0xa8000000u) { /* LDP/STP 64-bit */
		unsigned mode = (w >> 23) & 3u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2 && rt < 31u)
			return false;
		if ((mode == 1u || mode == 3u) && is_load && rn < 31u && (rt == rn || rt2 == rn))
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 8;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		uint64_t pair[2];
		if (is_load) {
			if (!c64_interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			if (rt < 31u)
				c->x[rt] = pair[0];
			if (rt2 < 31u)
				c->x[rt2] = pair[1];
		} else {
			pair[0] = rt < 31u ? c->x[rt] : 0;
			pair[1] = rt2 < 31u ? c->x[rt2] : 0;
			if (!c64_interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3f800000u) == 0x39800000u) { /* LDRSB/LDRSH/LDRSW unsigned scaled offset */
		unsigned size = w >> 30;
		unsigned opc = (w >> 22) & 3u;
		if (size >= 3u || (opc == 3u && size == 2u))
			return false;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << size);
		size_t bytes = (size_t)1u << size;
		uint64_t v = 0;
		if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
			return false;
		v = c64_sign_extend(v, (unsigned)(bytes * 8u));
		if (opc == 3u)
			v = (uint32_t)v;
		if (rt < 31u)
			c->x[rt] = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fa00000u) == 0x38000000u) { /* LDUR/STUR & pre/post-index LDR/STR */
		unsigned idx = (w >> 10) & 3u;
		if (idx == 2u)
			return false;
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		if ((idx == 1u || idx == 3u) && is_load && rn < 31u && rt == rn)
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 12) & 0x1ffu, 9u);
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = idx == 1u ? base : (base + (uint64_t)imm);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!c64_interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		if (idx == 1u || idx == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fa00c00u) == 0x38200800u) { /* LDR/STR reg offset (8/16/32/64 unsigned) */
		unsigned opt = (w >> 13) & 7u;
		if (opt != 2u && opt != 3u && opt != 6u && opt != 7u)
			return false;
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t idx = rm < 31u ? c->x[rm] : 0;
		if (opt == 2u)
			idx = (uint32_t)idx;
		else if (opt == 6u)
			idx = (uint64_t)(int64_t)(int32_t)idx;
		unsigned sh = ((w >> 12) & 1u) ? size : 0u;
		uint64_t addr = base + (idx << sh);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!c64_interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0x28000000u || (w & 0xfe400000u) == 0x68400000u) { /* LDP/STP 32-bit & LDPSW */
		unsigned mode = (w >> 23) & 3u;
		bool is_sw = (w >> 30) == 1u;
		if (is_sw && mode == 0u)
			return false;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2 && rt < 31u)
			return false;
		if ((mode == 1u || mode == 3u) && is_load && rn < 31u && (rt == rn || rt2 == rn))
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 4;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		uint32_t pair[2];
		if (is_load) {
			if (!c64_interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			if (rt < 31u)
				c->x[rt] = is_sw ? (uint64_t)(int64_t)(int32_t)pair[0] : (uint64_t)pair[0];
			if (rt2 < 31u)
				c->x[rt2] = is_sw ? (uint64_t)(int64_t)(int32_t)pair[1] : (uint64_t)pair[1];
		} else {
			pair[0] = rt < 31u ? (uint32_t)c->x[rt] : 0;
			pair[1] = rt2 < 31u ? (uint32_t)c->x[rt2] : 0;
			if (!c64_interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xbf000000u) == 0x18000000u) { /* LDR literal 32/64-bit */
		size_t bytes = (w >> 30) ? 8u : 4u;
		unsigned rt = w & 31u;
		int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
		uint64_t v = 0;
		if (!c64_interp_direct_load(e->vm, pc + (uint64_t)off, bytes, &v))
			return false;
		if (rt < 31u)
			c->x[rt] = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff800000u) == 0xfd000000u || (w & 0xff800000u) == 0xbd000000u) { /* LDR/STR D & S */
		bool is_d = (w >> 30) == 3u;
		size_t bytes = is_d ? 8u : 4u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << (is_d ? 3u : 2u));
		if (is_load) {
			uint64_t lo = 0;
			if (!c64_interp_direct_load(e->vm, addr, bytes, &lo))
				return false;
			c->v[rt].lo = lo;
			c->v[rt].hi = 0;
		} else {
			uint64_t lo = c->v[rt].lo;
			if (!c64_interp_direct_store(e, addr, bytes, &lo))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff800000u) == 0x3d800000u) { /* LDR/STR Q (128-bit) unsigned offset */
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << 4);
		if (is_load) {
			if (!c64_interp_direct_load(e->vm, addr, 16u, &c->v[rt]))
				return false;
		} else {
			if (!c64_interp_direct_store(e, addr, 16u, &c->v[rt]))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0x6c000000u) { /* LDP/STP D (64-bit FP) */
		unsigned mode = (w >> 23) & 3u;
		if (mode >= 1u) {
			bool is_load = ((w >> 22) & 1u) != 0;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
			if (is_load && rt == rt2)
				return false;
			int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 8;
			uint64_t base = rn == 31u ? c->sp : c->x[rn];
			uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
			uint64_t pair[2];
			if (is_load) {
				if (!c64_interp_direct_load(e->vm, addr, sizeof(pair), pair))
					return false;
				c->v[rt].lo = pair[0];
				c->v[rt].hi = 0;
				c->v[rt2].lo = pair[1];
				c->v[rt2].hi = 0;
			} else {
				pair[0] = c->v[rt].lo;
				pair[1] = c->v[rt2].lo;
				if (!c64_interp_direct_store(e, addr, sizeof(pair), pair))
					return false;
			}
			if (mode == 1u || mode == 3u) {
				if (rn == 31u)
					c->sp = base + (uint64_t)imm;
				else
					c->x[rn] = base + (uint64_t)imm;
			}
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
	}
	if ((w & 0xfe000000u) == 0xac000000u) { /* LDP/STP Q (128-bit) */
		unsigned mode = (w >> 23) & 3u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2)
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 16;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		c64_vector128 pair[2];
		if (is_load) {
			if (!c64_interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			c->v[rt] = pair[0];
			c->v[rt2] = pair[1];
		} else {
			pair[0] = c->v[rt];
			pair[1] = c->v[rt2];
			if (!c64_interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if (!__atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED)) {
		if ((w & 0x3fbffc00u) == 0x089ffc00u) { /* LDAR / STLR */
			unsigned size = w >> 30;
			bool is_load = ((w >> 22) & 1u) != 0;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			size_t bytes = (size_t)1u << size;
			if ((addr & (bytes - 1u)) != 0)
				return false;
			if (is_load) {
				uint64_t v = 0;
				if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
					return false;
				if (rt < 31u)
					c->x[rt] = v;
			} else {
				uint64_t v = rt < 31u ? c->x[rt] : 0;
				if (!c64_interp_direct_store(e, addr, bytes, &v))
					return false;
			}
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0xbfff7c00u) == 0x885f7c00u) { /* LDXR / LDAXR 32/64-bit */
			if (!e->reservation.address)
				return false;
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			uint64_t v = 0;
			if (!c64_interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			e->reservation.size = (unsigned)bytes;
			e->reservation.epoch = e->vm->mutation;
			e->reservation.value = v;
			*e->reservation.address = addr;
			if (rt < 31u)
				c->x[rt] = v;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0xbfe07c00u) == 0x88007c00u) { /* STXR / STLXR 32/64-bit */
			if (!e->reservation.address)
				return false;
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			uint64_t status = 1u;
			if (e->reservation.size == bytes && *e->reservation.address == addr &&
				e->reservation.epoch == e->vm->mutation) {
				uint64_t v = rt < 31u ? c->x[rt] : 0;
				if (!c64_interp_direct_store(e, addr, bytes, &v))
					return false;
				status = 0u;
			} else {
				c64_reservation_clear(&e->reservation);
			}
			if (rs < 31u)
				c->x[rs] = status;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0xbfa07c00u) == 0x88a07c00u) { /* CAS / CASA / CASL / CASAL 32/64-bit */
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			c64_vm *vm = e->vm;
			uint64_t ap = c64_vm_aperture(vm);
			if (!vm->direct.mapping || !vm->direct.permissions || addr >= ap ||
				bytes > ap - addr || ((addr + bytes - 1u) >> 12) != (addr >> 12))
				return false;
			uint8_t perm = vm->direct.permissions[addr >> 12];
			if ((perm & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) !=
				(C64_PERM_READ | C64_PERM_WRITE))
				return false;
			uint64_t old = 0;
			memcpy(&old, (const void *)(vm->direct.bias + addr), bytes);
			uint64_t exp = rs < 31u ? c->x[rs] : 0;
			if (bytes == 4u)
				exp = (uint32_t)exp;
			if (old == exp) {
				uint64_t nv = rt < 31u ? c->x[rt] : 0;
				if (!c64_interp_direct_store(e, addr, bytes, &nv))
					return false;
			}
			if (rs < 31u)
				c->x[rs] = old;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0x3f200c00u) == 0x38200000u) { /* LSE LDADD / LDCLR / LDEOR / LDSET / SWP */
			unsigned o3 = (w >> 15) & 1u, opc = (w >> 12) & 7u;
			if ((o3 == 0u && opc <= 3u) || (o3 == 1u && opc == 0u)) {
				size_t bytes = (size_t)1u << (w >> 30);
				unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
				uint64_t addr = rn == 31u ? c->sp : c->x[rn];
				if ((addr & (bytes - 1u)) != 0)
					return false;
				uint64_t old = 0;
				if (!c64_interp_direct_load(e->vm, addr, bytes, &old))
					return false;
				uint64_t arg = rs < 31u ? c->x[rs] : 0;
				uint64_t nv = o3 ? arg
								: (opc == 0u ? old + arg
											: (opc == 1u ? old & ~arg
														: (opc == 2u ? old ^ arg : old | arg)));
				if (!c64_interp_direct_store(e, addr, bytes, &nv))
					return false;
				if (rt < 31u)
					c->x[rt] = old;
				c->pc.value = pc + 4u;
				*kind_out = C64_EXIT_BLOCK;
				return true;
			}
		}
	}
	return false;
}

static inline bool fast_simd_move(c64_guest_context *c, uint64_t pc, uint32_t w,
								c64_exit_kind *kind_out) {
	if ((w & 0xbfffffe0u) == 0x0f000400u || (w & 0xbfffffe0u) == 0x2f00e400u) {
		/* MOVI Vd.{8B,16B,D,2D}, #0 */
		c->v[w & 31u].lo = 0;
		c->v[w & 31u].hi = 0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xbfe0fc00u) == 0x0ea01c00u) { /* ORR Vd, Vn, Vm (MOV Vd, Vn when rn==rm) */
		unsigned rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		if (rn == rm) {
			unsigned rd = w & 31u;
			c->v[rd].lo = c->v[rn].lo;
			c->v[rd].hi = (w >> 30) ? c->v[rn].hi : 0u;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
	}
	if ((w & 0x7fbefc00u) == 0x1e260000u) { /* FMOV GPR <-> S/D */
		bool sf = (w >> 31) != 0;
		unsigned ftype = (w >> 22) & 3u;
		if ((sf && ftype == 1u) || (!sf && ftype == 0u)) {
			unsigned rd = w & 31u, rn = (w >> 5) & 31u;
			bool to_fp = ((w >> 16) & 1u) != 0;
			if (to_fp) {
				uint64_t v = rn < 31u ? c->x[rn] : 0;
				c->v[rd].lo = sf ? v : (uint32_t)v;
				c->v[rd].hi = 0;
			} else if (rd < 31u) {
				c->x[rd] = sf ? c->v[rn].lo : (uint32_t)c->v[rn].lo;
			}
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
	}
	if ((w & 0xfffffc00u) == 0x4e080c00u) { /* DUP Vd.2D, Xn */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t v = rn < 31u ? c->x[rn] : 0;
		c->v[rd].lo = v;
		c->v[rd].hi = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xffeffc00u) == 0x4e081c00u) { /* INS Vd.D[idx], Xn */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t v = rn < 31u ? c->x[rn] : 0;
		if ((w >> 20) & 1u)
			c->v[rd].hi = v;
		else
			c->v[rd].lo = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xffeffc00u) == 0x4e083c00u) { /* UMOV Xd, Vn.D[idx] */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		if (rd < 31u)
			c->x[rd] = ((w >> 20) & 1u) ? c->v[rn].hi : c->v[rn].lo;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}

bool c64_interp_fast_scalar(c64_engine *e, uint64_t pc, uint32_t w, c64_exit_kind *kind_out) {
	c64_guest_context *c = &e->context;
	switch ((w >> 25) & 15u) {
	case 8:
	case 9:
		return fast_dp_imm(c, pc, w, kind_out);
	case 10:
	case 11:
		return fast_branch_sys(e, c, pc, w, kind_out);
	case 4:
	case 6:
	case 12:
	case 14:
		return fast_ldst(e, c, pc, w, kind_out);
	case 5:
	case 13:
		return fast_dp_reg(c, pc, w, kind_out);
	case 7:
	case 15:
		return fast_simd_move(c, pc, w, kind_out);
	default:
		return false;
	}
}
