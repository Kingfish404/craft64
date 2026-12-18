#include "isa/aarch64/decode/sve_forms.h"

static bool classify_sve_int_arith(c64_helper *h, uint32_t w, bool *matched) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	(void)rd; (void)rn; (void)rm; (void)esz;
	/* 1. Unpredicated integer binary: ADD/SUB/SQADD/UQADD/SQSUB/UQSUB (0x04200000) */
	if ((w & 0xff20e000u) == 0x04200000u) {
		unsigned op = (w >> 10) & 7u;
		if (op == 2u || op == 3u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 2. Unpredicated bitwise: AND/ORR/EOR/BIC (0x04203000) */
	if ((w & 0xff20fc00u) == 0x04203000u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 3. SVE2 bitwise ternary: EOR3/BCAX/BSL/BSL1N/BSL2N/NBSL (0x04203800) */
	if ((w & 0xff20f800u) == 0x04203800u) {
		unsigned op = ((w >> 21) & 6u) | ((w >> 10) & 1u);
		/* 0:EOR3, 1:BSL, 2:BCAX, 3:BSL1N, 5:BSL2N, 7:NBSL */
		if (op == 4u || op == 6u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 4. SVE2 XAR (0x04203400, tsz:imm3 in [23:22,20:16]) */
	if ((w & 0xff20fc00u) == 0x04203400u || (w & 0xff00fc00u) == 0x04003400u) {
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned xsz = 0, rot = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &xsz, &rot, false))
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 5. SVE2 SQDMULH / SQRDMULH unpredicated (0x04207000) */
	if ((w & 0xff20f800u) == 0x04207000u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 6. Predicated integer binary (0x04000000, bit21=0, bits[15:13]=000) */
	if ((w & 0xff20e000u) == 0x04000000u) {
		unsigned op = (w >> 16) & 31u;
		if (op == 2u || (op >= 4u && op <= 7u) || op == 14u || op == 15u || op == 17u ||
			(op >= 28u))
			{ *matched = true; return false; }
		if ((op >= 20u && op <= 23u) && (esz < 4u))
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 7. Predicated integer MLA/MLS/MAD/MSB (bits[15:13]: 010=MLA, 011=MLS, 110=MAD, 111=MSB) */
	if ((w & 0xff206000u) == 0x04004000u || (w & 0xff206000u) == 0x04006000u) {
		/* Wait: bits[15:13]: 010=MLA(0x4000), 011=MLS(0x6000), 110=MAD(0xc000), 111=MSB(0xe000) */
		unsigned op3 = (w >> 13) & 7u;
		if (op3 == 2u || op3 == 3u || op3 == 6u || op3 == 7u) {
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_vec |= sve_vec_bit(rd);
			{ *matched = true; return true; }
		}
	}

	/* 8. Predicated integer shifts by immediate (0x04008000, bit21=0, bit20=0) */
	if ((w & 0xff30e000u) == 0x04008000u) {
		unsigned op = (w >> 16) & 15u;
		if (op != 0u && op != 1u && op != 3u && op != 4u && op != 6u && op != 7u &&
			op != 12u && op != 13u && op != 15u)
			{ *matched = true; return false; }
		bool is_left = (op == 3u || op == 6u || op == 7u || op == 15u);
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 5) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 9b. Predicated shifts by wide 64-bit element (0x04188000) */
	if ((w & 0xff3ce000u) == 0x04188000u && esz < 8u) {
		unsigned op = (w >> 16) & 3u;
		if (op == 2u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 9. Predicated shifts by vector (0x04108000) */
	if ((w & 0xff38e000u) == 0x04108000u) {
		unsigned op = (w >> 16) & 7u;
		if (op == 2u || op == 6u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 10. Unpredicated shifts by immediate (0x04209000) */
	if ((w & 0xff20f000u) == 0x04209000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 2u)
			{ *matched = true; return false; }
		bool is_left = (op == 3u);
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 11. Unpredicated shifts by wide 64-bit element (0x04208000) */
	if ((w & 0xff20f000u) == 0x04208000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 2u || esz == 8u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 12. Predicated unary integer/bitwise/FP-sign (0x0410a000) */
	if ((w & 0xff30e000u) == 0x0410a000u) {
		unsigned op = (w >> 16) & 15u;
		if (op == 15u)
			{ *matched = true; return false; }
		if ((op == 0u || op == 1u) && esz < 2u)
			{ *matched = true; return false; }
		if ((op == 2u || op == 3u) && esz < 4u)
			{ *matched = true; return false; }
		if ((op == 4u || op == 5u) && esz < 8u)
			{ *matched = true; return false; }
		if ((op == 12u || op == 13u) && esz < 2u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 13. Predicated reverse: REVB/REVH/REVW/RBIT (0x05248000..0x05e78000) */
	if ((w & 0xff3ce000u) == 0x05248000u) {
		unsigned op = (w >> 16) & 3u;
		if ((op == 0u && esz < 2u) || (op == 1u && esz < 4u) || (op == 2u && esz < 8u))
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 14. MOVPRFX unpredicated (0x0420bc00) and predicated /Z /M (0x04102000) */
	if ((w & 0xfffffc00u) == 0x0420bc00u) {
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}
	if ((w & 0xff3ee000u) == 0x04102000u) {
		bool merging = (w & (1u << 16)) != 0;
		h->effects.read_vec |= sve_vec_bit(rn) | (merging ? sve_vec_bit(rd) : 0u);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 15. Predicated reductions: SADDV/UADDV/SMAXV/UMAXV/SMINV/UMINV/ORV/EORV/ANDV (0x04002000) */
	if ((w & 0xff20e000u) == 0x04002000u && ((w >> 16) & 31u) != 16u && ((w >> 16) & 31u) != 17u) {
		unsigned op = (w >> 16) & 31u;
		if (op != 0u && op != 1u && !(op >= 8u && op <= 11u) && !(op >= 24u && op <= 26u))
			{ *matched = true; return false; }
		if (op == 0u && esz == 8u)
			{ *matched = true; return false; }
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 16. INDEX (0x04204000) */
	if ((w & 0xff20f000u) == 0x04204000u) {
		unsigned mode = (w >> 10) & 3u;
		if (mode & 1u)
			h->effects.read_gpr |= sve_gpr_bit(rn);
		if (mode & 2u)
			h->effects.read_gpr |= sve_gpr_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		{ *matched = true; return true; }
	}

	/* 17. RDVL / ADDVL / ADDPL (0x04205000) */
	if ((w & 0xfffff800u) == 0x04bf5000u || (w & 0xffa0f800u) == 0x04205000u) {
		bool is_rdvl = (w & 0xfffff800u) == 0x04bf5000u;
		if (is_rdvl)
			h->effects.write_gpr |= sve_gpr_bit(rd);
		else {
			h->effects.read_gpr |= sve_base_bit(rm);
			h->effects.write_gpr |= sve_base_bit(rd);
		}
		{ *matched = true; return true; }
	}

	return false;
}

static bool classify_sve_int_perm(c64_helper *h, uint32_t w) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	(void)rd; (void)rn; (void)rm; (void)esz;
	/* 18. CNT[BHWD], INC[BHWD], DEC[BHWD] & SQINC/UQINC/SQDEC/UQDEC (scalar & vector) */
	if ((w & 0xff20e000u) == 0x0420e000u || (w & 0xff20e000u) == 0x0420c000u) {
		bool is_vec = ((w >> 13) & 1u) == 0u;
		bool is_sat = (w & (1u << 12)) != 0 || (is_vec && ((w >> 20) & 1u) == 0u);
		unsigned op_top = (w >> 20) & 3u;
		unsigned op_lo = (w >> 10) & 3u;
		bool is_cnt = !is_vec && !is_sat && op_top == 2u && op_lo == 0u;
		bool is_incdec_scalar = !is_vec && !is_sat && op_top == 3u && (op_lo == 0u || op_lo == 1u);
		bool is_incdec_vec = is_vec && !is_sat && op_top == 3u && (op_lo == 0u || op_lo == 1u);
		bool is_sat_scalar = !is_vec && ((w & (1u << 12)) != 0);
		bool is_sat_vec = is_vec && ((w >> 20) & 1u) == 0u;
		if (is_cnt || is_incdec_scalar || is_incdec_vec || is_sat_scalar || is_sat_vec) {
			if ((is_incdec_vec || is_sat_vec) && esz == 1u)
				return false;
			if (is_incdec_vec || is_sat_vec) {
				h->effects.read_vec |= sve_vec_bit(rd);
				h->effects.write_vec |= sve_vec_bit(rd);
			} else {
				if (!is_cnt)
					h->effects.read_gpr |= sve_gpr_bit(rd);
				h->effects.write_gpr |= sve_gpr_bit(rd);
			}
			return true;
		}
	}

	/* 19. Bitwise immediate: ORR/EOR/AND/DUPM (0x05000000, bit21=0, bit20=0, bit19=0, bit18=0) */
	if ((w & 0xff3c0000u) == 0x05000000u) {
		uint64_t imm = 0;
		if (!sve_decode_bitmask(w, &imm, NULL))
			return false;
		unsigned opc = (w >> 22) & 3u;
		if (opc != 3u)
			h->effects.read_vec |= sve_vec_bit(rd);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 20. DUP (GPR) 0x05203800, DUP (indexed) 0x05202000, REV 0x05383800,
			INSR (GPR/FP) 0x05243800/0x05343800, SUNPK/UUNPK 0x05303800..0x05333800 */
	if ((w & 0xff3ffc00u) == 0x05203800u) { /* DUP Zd.<T>, Rn */
		h->effects.read_gpr |= sve_base_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff20fc00u) == 0x05202000u) { /* DUP Zd.<T>, Zn.<T>[idx] */
		unsigned imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		if (!imm)
			return false;
		unsigned dsz = imm & (0u - imm);
		if (dsz > 16u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff3ffc00u) == 0x05383800u) { /* REV Zd.<T>, Zn.<T> */
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff2ffc00u) == 0x05243800u) { /* INSR Zd.<T>, Rn / Vn */
		bool is_vec = (w & (1u << 20)) != 0;
		h->effects.read_vec |= sve_vec_bit(rd) | (is_vec ? sve_vec_bit(rn) : 0u);
		if (!is_vec)
			h->effects.read_gpr |= sve_gpr_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff3cfc00u) == 0x05303800u) { /* SUNPKLO/HI, UUNPKLO/HI */
		if (esz == 1u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 21. PUNPKLO / PUNPKHI (0x05304000 / 0x05314000) */
	if ((w & 0xfffeff00u) == 0x05304000u && ((w >> 4) & 1u) == 0u && ((w >> 9) & 1u) == 0u) {
		return true;
	}

	/* 22. CPY (scalar GPR / SIMD / imm) */
	if ((w & 0xff3fe000u) == 0x0528a000u || (w & 0xff3fe000u) == 0x05208000u) {
		bool is_gpr = (w & (1u << 19)) != 0;
		h->effects.read_vec |= sve_vec_bit(rd) | (is_gpr ? 0u : sve_vec_bit(rn));
		if (is_gpr)
			h->effects.read_gpr |= sve_base_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff308000u) == 0x05100000u) { /* CPY Zd.<T>, Pg/{M,Z}, #imm8{, lsl #8} */
		bool merging = (w & (1u << 14)) != 0;
		bool sh8 = (w & (1u << 13)) != 0;
		if (sh8 && esz == 1u)
			return false;
		if (merging)
			h->effects.read_vec |= sve_vec_bit(rd);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 23. SEL Zd, Pg, Zn, Zm (0x0520c000) */
	if ((w & 0xff20c000u) == 0x0520c000u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 24. EXT (0x05200000, bits[15:13]==000) */
	if ((w & 0xffe0e000u) == 0x05200000u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 25. TBL / TBX (0x05203000, 0x05202c00) */
	if ((w & 0xff20fc00u) == 0x05203000u || (w & 0xff20fc00u) == 0x05202c00u) {
		bool is_tbx = (w & (1u << 10)) != 0;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm) | (is_tbx ? sve_vec_bit(rd) : 0u);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 26. ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2 (0x05206000) */
	if ((w & 0xff20e000u) == 0x05206000u) {
		unsigned op = (w >> 10) & 7u;
		if (op >= 6u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 27. SPLICE (0x052c8000), COMPACT (0x05218000) */
	if ((w & 0xff3fe000u) == 0x052c8000u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff3fe000u) == 0x05218000u) {
		if (esz < 4u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 28. LASTA/LASTB & CLASTA/CLASTB (scalar GPR, scalar FP, vector) */
	if ((w & 0xff3ee000u) == 0x0520a000u || (w & 0xff3ee000u) == 0x05228000u ||
		(w & 0xff3ee000u) == 0x0530a000u || (w & 0xff3ee000u) == 0x052a8000u ||
		(w & 0xff3ee000u) == 0x05288000u) {
		bool is_cond = (w & (1u << 19)) != 0 || (w & (1u << 20)) != 0;
		bool is_gpr = (w & (1u << 13)) != 0;
		h->effects.read_vec |= sve_vec_bit(rn);
		if (is_gpr) {
			if (is_cond)
				h->effects.read_gpr |= sve_gpr_bit(rd);
			h->effects.write_gpr |= sve_gpr_bit(rd);
		} else {
			if (is_cond)
				h->effects.read_vec |= sve_vec_bit(rd);
			h->effects.write_vec |= sve_vec_bit(rd);
		}
		return true;
	}

	/* 29. Predicate ZIP1/2, UZP1/2, TRN1/2 (0x05204000) & REV (0x05344000) */
	if ((w & 0xff30e210u) == 0x05204000u) {
		unsigned op = (w >> 10) & 7u;
		if (op < 6u) {
			return true;
		}
	}
	if ((w & 0xff3ffe10u) == 0x05344000u) {
		return true;
	}

	/* 30. ADR Zd.<T>, [Zn.<T>, Zm.<T>, {lsl|uxtw|sxtw #sh}] (0x0420a000) */
	if ((w & 0xff20f000u) == 0x0420a000u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 31. FCPY / FMOV Zd.<T>, Pg/M, #immVFP (0x0510c000) */
	if ((w & 0xff30e000u) == 0x0510c000u && esz >= 2u) {
		h->effects.read_vec |= sve_vec_bit(rd);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 32. FTSSEL (0x0420b000) & FEXPA (0x0420b800) */
	if ((w & 0xff20fc00u) == 0x0420b000u && esz >= 2u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff3ffc00u) == 0x0420b800u && esz >= 2u) {
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 33. SVE2 unpred MUL/PMUL/SMULH/UMULH (0x04206000) & 2-reg TBL/EXT/SPLICE */
	if ((w & 0xff20f000u) == 0x04206000u) {
		unsigned op = (w >> 10) & 3u;
		if (op == 1u && esz != 1u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff20fc00u) == 0x05202800u) { /* SVE2 2-reg TBL */
		unsigned rn2 = (rn + 1u) & 31u;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rn2) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0e000u) == 0x05600000u) { /* SVE2 2-reg EXT */
		unsigned rn2 = (rn + 1u) & 31u;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rn2);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff3fe000u) == 0x052d8000u) { /* SVE2 2-reg SPLICE */
		unsigned rn2 = (rn + 1u) & 31u;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rn2);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	return false;
}

static bool classify_sve_int(c64_helper *h, uint32_t w) {
	bool matched = false;
	bool res = classify_sve_int_arith(h, w, &matched);
	if (matched)
		return res;
	return classify_sve_int_perm(h, w);
}

static bool classify_sve_pred(c64_helper *h, uint32_t w) {
	bool ok = false;

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	/* 1. Unpredicated integer immediate ALU & DUP/FDUP (0x2520c000) */
	if ((w & 0xff20c000u) == 0x2520c000u) {
		unsigned op = (w >> 16) & 31u;
		bool sh = (w & (1u << 13)) != 0;
		if (op == 25u) { /* FDUP Zd.<T>, #imm8 */
			if (esz == 1u || sh)
				return false;
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		if (op == 0u || op == 1u || op == 3u || (op >= 4u && op <= 11u) || op == 16u || op == 24u) {
			bool is_sh_op = (op <= 7u || op == 24u);
			if (sh && (!is_sh_op || esz == 1u))
				return false;
			if (op != 24u)
				h->effects.read_vec |= sve_vec_bit(rd);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 2. PTRUE / PTRUES (0x2518e000) & PFALSE (0x2518e400) */
	if ((w & 0xff3efc10u) == 0x2518e000u) {
		bool sets_flags = (w & (1u << 16)) != 0;
		if (sets_flags)
			h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xfffffff0u) == 0x2518e400u) {
		return true;
	}

	/* 3. WHILELT/LE/LO/LS/GE/GT/HI/HS/RW/WR (0x25200000..0x25e03c00) */
	if ((w & 0xff20c000u) == 0x25200000u) {
		unsigned op_hi = (w >> 11) & 7u;
		bool sf = (w & (1u << 12)) != 0;
		bool is_cmp = (op_hi <= 3u);
		bool is_rw = (op_hi == 6u) && sf && ((w & (1u << 10)) == 0);
		if (is_cmp || is_rw) {
			h->effects.read_gpr |= sve_gpr_bit(rn) | sve_gpr_bit(rm);
			h->effects.write_state |= C64_H_NZCV;
			return true;
		}
	}

	/* 3b. CTERMEQ / CTERMNE (0x25a02000 / 0x25e02000) */
	if ((w & 0xffa0fc0fu) == 0x25a02000u) {
		h->effects.read_gpr |= sve_gpr_bit(rn) | sve_gpr_bit(rm);
		h->effects.read_state |= C64_H_NZCV;
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	/* 4. PTEST (0x2550c000) */
	if ((w & 0xffffc21fu) == 0x2550c000u) {
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	/* 5. Predicate logical: AND/BIC/EOR/SEL/ORR/ORN/NOR/NAND + S (0x25004000) */
	if ((w & 0xff30c000u) == 0x25004000u && ((w >> 14) & 3u) == 1u) {
		/* Exclude BRKA/B/N which have bits[20:16] == 0x10 or 0x18 */
		if (((w >> 20) & 1u) == 0u) {
			bool o2 = (w & (1u << 23)) != 0;
			bool sets_flags = (w & (1u << 22)) != 0;
			bool o3 = (w & (1u << 9)) != 0;
			bool o4 = (w & (1u << 4)) != 0;
			if (!o2 && sets_flags && o3 && o4)
				return false; /* SEL has no S form */
			if (sets_flags)
				h->effects.write_state |= C64_H_NZCV;
			return true;
		}
	}

	/* 6. BRKA/BRKB (+S, /Z, /M), BRKPA/BRKPB (+S), BRKN (+S) */
	if ((w & 0xff3fc200u) == 0x25104000u) { /* BRKA/BRKB */
		bool sets_flags = (w & (1u << 22)) != 0;
		if (sets_flags)
			h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xffb0c200u) == 0x2500c000u) { /* BRKPA/BRKPB */
		bool sets_flags = (w & (1u << 22)) != 0;
		if (sets_flags)
			h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xffbfc210u) == 0x25184000u) { /* BRKN */
		bool sets_flags = (w & (1u << 22)) != 0;
		if (sets_flags)
			h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	/* 7. PFIRST (0x2558c000), PNEXT (0x2519c400) */
	if ((w & 0xfffffe10u) == 0x2558c000u) {
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xff3ffe10u) == 0x2519c400u) {
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	/* 8. RDFFR / RDFFRS / WRFFR / SETFFR */
	if ((w & 0xfffffff0u) == 0x2519f000u) { /* RDFFR unpred */
		return true;
	}
	if ((w & 0xffbffe10u) == 0x2518f000u) { /* RDFFR(S) pred */
		bool sets_flags = (w & (1u << 22)) != 0;
		if (sets_flags)
			h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xfffffe1fu) == 0x25289000u) { /* WRFFR */
		return true;
	}
	if (w == 0x252c9000u) { /* SETFFR */
		return true;
	}

	/* 9. CNTP / INCP / DECP */
	if ((w & 0xff3fc200u) == 0x25208000u) { /* CNTP Xd, Pg, Pn.<T> */
		h->effects.write_gpr |= sve_gpr_bit(rd);
		return true;
	}
	if ((w & 0xff3cf200u) == 0x25288000u) { /* SQINCP / UQINCP / SQDECP / UQDECP */
		unsigned mode = (w >> 10) & 3u;
		if (mode == 1u || (mode == 0u && esz == 1u))
			return false;
		bool is_gpr = mode >= 2u;
		if (is_gpr) {
			h->effects.read_gpr |= sve_gpr_bit(rd);
			h->effects.write_gpr |= sve_gpr_bit(rd);
		} else {
			h->effects.read_vec |= sve_vec_bit(rd);
			h->effects.write_vec |= sve_vec_bit(rd);
		}
		return true;
	}
	if ((w & 0xff3ef600u) == 0x252c8000u) { /* INCP / DECP scalar & vector */
		bool is_gpr = (w & (1u << 11)) != 0;
		if (!is_gpr && esz == 1u)
			return false;
		if (is_gpr) {
			h->effects.read_gpr |= sve_gpr_bit(rd);
			h->effects.write_gpr |= sve_gpr_bit(rd);
		} else {
			h->effects.read_vec |= sve_vec_bit(rd);
			h->effects.write_vec |= sve_vec_bit(rd);
		}
		return true;
	}

	/* 10. Integer vector compares: reg-reg (0x24000000), reg-wide (0x24002000),
			reg-simm5 (0x25000000), reg-uimm7 (0x2420c000) */
	if ((w & 0xff200000u) == 0x24000000u) {
		bool bit15 = (w & (1u << 15)) != 0;
		bool bit14 = (w & (1u << 14)) != 0;
		bool bit13 = (w & (1u << 13)) != 0;
		if ((!bit15 && !bit14 && !bit13) || (bit15 && !bit14)) {
			ok = true;
		} else if ((!bit15 && bit13) || (!bit15 && bit14 && !bit13) || (bit15 && bit14)) {
			if (esz == 8u)
				return false;
			ok = true;
		}
		if (ok) {
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_state |= C64_H_NZCV;
			return true;
		}
	}

	/* 11. Integer vector compares with immediate: signed (0x25000000/2000/8000), unsigned (0x2420c000/e000) */
	if ((w & 0xff204000u) == 0x25000000u && (((w >> 13) & 7u) == 0u || ((w >> 13) & 7u) == 1u ||
											((w >> 13) & 7u) == 4u)) {
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}
	if ((w & 0xff200000u) == 0x24200000u) { /* CMPHS/HI/LO/LS with uimm7 */
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	return false;
}

static bool classify_sve_mem(c64_helper *h, uint32_t w) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned top = w >> 29; /* 4=0x84, 5=0xa4, 6=0xc4, 7=0xe4 */

	/* 1. Unpredicated spill/fill: LDR Zt/Pt (0x85804000 / 0x85800000), STR Zt/Pt (0xe5804000 / 0xe5800000) */
	if ((w & 0xffc0a000u) == 0x85800000u || (w & 0xffc0a000u) == 0xe5800000u) {
		bool is_load = (top == 4u);
		bool is_z = (w & (1u << 14)) != 0;
		if (!is_z && ((w & (1u << 4)) != 0))
			return false;
		h->effects.read_gpr |= sve_base_bit(rn);
		if (is_load) {
			h->effects.read_state |= C64_H_MEM;
			if (is_z)
				h->effects.write_vec |= sve_vec_bit(rd);
		} else {
			h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
			if (is_z)
				h->effects.read_vec |= sve_vec_bit(rd);
		}
		return true;
	}

	/* 2. LD1R* (broadcast element load: 0x84408000) */
	if ((w & 0xfe408000u) == 0x84408000u) {
		h->effects.read_gpr |= sve_base_bit(rn);
		h->effects.read_state |= C64_H_MEM;
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 2b. SVE prefetch hints: PRFB/PRFH/PRFW/PRFD (scalar+imm, scalar+reg, vec+imm 32/64) */
	if ((w & 0xffc08010u) == 0x85c00000u ||
		((w & 0xfe60e010u) == 0x8400c000u && rm != 31u) ||
		(w & 0xfe60e010u) == 0x8400e000u ||
		(w & 0xfe60e010u) == 0xc400e000u) {
		return true;
	}

	/* 2c. SVE2 gather LDNT1* (vector+scalar unscaled: 32-bit 0x84008000, 64-bit 0xc4008000) */
	if ((w & 0xfe60c000u) == 0x84008000u || (w & 0xfe60a000u) == 0xc4008000u) {
		bool is_64 = (top == 6u);
		unsigned msz_bits = (w >> 23) & 3u;
		bool uns = is_64 ? ((w & (1u << 14)) != 0) : ((w & (1u << 13)) != 0);
		if (!is_64 && (msz_bits == 3u || (msz_bits == 2u && !uns)))
			return false;
		if (is_64 && msz_bits == 3u && !uns)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.read_gpr |= sve_gpr_bit(rm);
		h->effects.read_state |= C64_H_MEM;
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 3. Contiguous LD1 / LDFF1 / LDNF1 (0xa4/0xa5) */
	if (top == 5u) {
		unsigned op3 = (w >> 13) & 7u;
		/* LD1 scalar+imm (op3=5, bit20=0), LDNF1 scalar+imm (op3=5, bit20=1),
			LD1 scalar+reg (op3=2, rm!=31), LDFF1 scalar+reg (op3=3) */
		if (op3 == 5u || (op3 == 2u && rm != 31u) || op3 == 3u) {
			bool is_imm = (op3 == 5u);
			h->effects.read_gpr |= sve_base_bit(rn) | (!is_imm ? sve_gpr_bit(rm) : 0u);
			h->effects.read_state |= C64_H_MEM;
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		/* LD1RQ (scalar+imm: op3=1, bit20=0; scalar+reg: op3=0, rm!=31) */
		if ((op3 == 1u && ((w & (1u << 20)) == 0) && ((w & (1u << 22)) == 0)) ||
			(op3 == 0u && rm != 31u && ((w & (1u << 22)) == 0))) {
			bool is_imm = (op3 == 1u);
			h->effects.read_gpr |= sve_base_bit(rn) | (!is_imm ? sve_gpr_bit(rm) : 0u);
			h->effects.read_state |= C64_H_MEM;
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		/* LDNT1 / LD2 / LD3 / LD4 (scalar+imm: op3=7, bit20=0; scalar+reg: op3=6, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) == 0)) || (op3 == 6u && rm != 31u)) {
			unsigned nreg = ((w >> 21) & 3u) + 1u;
			bool is_imm = (op3 == 7u);
			h->effects.read_gpr |= sve_base_bit(rn) | (!is_imm ? sve_gpr_bit(rm) : 0u);
			h->effects.read_state |= C64_H_MEM;
			for (unsigned r = 0; r < nreg; ++r)
				h->effects.write_vec |= sve_vec_bit(rd + r);
			return true;
		}
	}

	/* 4. Gather loads: 32-bit offsets (0x84/0x85) & 64-bit offsets (0xc4/0xc5) */
	if ((top == 4u && ((w & (1u << 15)) == 0 || ((w & (1u << 22)) == 0))) || top == 6u) {
		bool is_64 = (top == 6u);
		unsigned op3 = (w >> 13) & 7u;
		bool is_vec_imm = is_64 ? ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0))
								: ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0));
		/* Check exact forms from objdump:
			32-bit scalar+vec: 0x84000000..0x857f5fff: bits[15:13] in {0, 2}, bit22=xs(0=uxtw,1=sxtw), bit21=scaled
			32-bit vec+imm:    0x84208000..0x853fdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1
			64-bit scalar+vec64: 0xc4408000..0xc5ffdf00: bits[15:13] in {4, 6}, bit22=1
			64-bit scalar+vec32: 0xc4000000..0xc57f5fff: bits[15:13] in {0, 2}
			64-bit vec+imm:    0xc4208000..0xc5bfdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1 */
		(void)is_vec_imm;
		unsigned msz_bits = (w >> 23) & 3u;
		unsigned msz = 1u << msz_bits;
		unsigned esz = is_64 ? 8u : 4u;
		bool uns = (w & (1u << 14)) != 0;
		bool sign_ext = !uns;
		if (msz > esz || (msz == esz && sign_ext))
			return false;

		bool vec_plus_imm = ((w & (1u << 15)) != 0) && ((w & (1u << 22)) == 0) &&
							((w & (1u << 21)) != 0);
		bool sc_plus_vec64 = is_64 && ((w & (1u << 15)) != 0) && ((w & (1u << 22)) != 0);
		bool sc_plus_vec32 = ((w & (1u << 15)) == 0);
		if (vec_plus_imm || sc_plus_vec64 || sc_plus_vec32) {
			if (vec_plus_imm)
				h->effects.read_vec |= sve_vec_bit(rn);
			else {
				h->effects.read_gpr |= sve_base_bit(rn);
				h->effects.read_vec |= sve_vec_bit(rm);
			}
			h->effects.read_state |= C64_H_MEM;
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 5. Stores: contiguous ST1, ST2/3/4, scatter ST1 (0xe4/0xe5) */
	if (top == 7u) {
		unsigned op3 = (w >> 13) & 7u;
		unsigned dtype = (w >> 21) & 15u;
		/* Contiguous ST1 scalar+imm (op3=7, bit20=0) or scalar+reg (op3=2, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) == 0)) || (op3 == 2u && rm != 31u)) {
			sve_dtype dt = sve_dtypes[dtype];
			if (dt.sign_ext)
				return false;
			bool is_imm = (op3 == 7u);
			h->effects.read_gpr |= sve_base_bit(rn) | (!is_imm ? sve_gpr_bit(rm) : 0u);
			h->effects.read_vec |= sve_vec_bit(rd);
			h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
			return true;
		}
		/* STNT1 / ST2 / ST3 / ST4 (scalar+imm: op3=7, bit20=1; scalar+reg: op3=3, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) != 0)) || (op3 == 3u && rm != 31u)) {
			unsigned nreg = ((w >> 21) & 3u) + 1u;
			bool is_imm = (op3 == 7u);
			h->effects.read_gpr |= sve_base_bit(rn) | (!is_imm ? sve_gpr_bit(rm) : 0u);
			for (unsigned r = 0; r < nreg; ++r)
				h->effects.read_vec |= sve_vec_bit(rd + r);
			h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
			return true;
		}
		/* SVE2 scatter STNT1* (vector+scalar unscaled: op3=1, bit21=0) */
		if (op3 == 1u && ((w & (1u << 21)) == 0)) {
			unsigned msz_bits = (w >> 23) & 3u;
			bool is_32 = (w & (1u << 22)) != 0;
			if (is_32 && msz_bits == 3u)
				return false;
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.read_gpr |= sve_gpr_bit(rm);
			h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
			return true;
		}
		/* Scatter stores:
			32-bit scalar+vec32: op3 in {4, 6}, bit22=1 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
			64-bit scalar+vec32: op3 in {4, 6}, bit22=0 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
			64-bit scalar+vec64: op3=5, bit22=0 (bit21=scaled)
			32-bit vec+imm:      op3=5, bit22=1, bit21=1
			64-bit vec+imm:      op3=5, bit22=1, bit21=0 */
		if (op3 == 4u || op3 == 5u || op3 == 6u) {
			unsigned msz_bits = (w >> 23) & 3u;
			unsigned msz = 1u << msz_bits;
			bool bit22 = (w & (1u << 22)) != 0;
			bool bit21 = (w & (1u << 21)) != 0;
			bool vec_plus_imm = (op3 == 5u && bit22);
			bool is_64 = vec_plus_imm ? !bit21 : !bit22;
			unsigned esz = is_64 ? 8u : 4u;
			if (msz > esz)
				return false;
			h->effects.read_vec |= sve_vec_bit(rd);
			if (vec_plus_imm)
				h->effects.read_vec |= sve_vec_bit(rn);
			else {
				h->effects.read_gpr |= sve_base_bit(rn);
				h->effects.read_vec |= sve_vec_bit(rm);
			}
			h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
			return true;
		}
	}

	return false;
}

bool c64_sve_classify(c64_helper *h) {
	uint32_t w = h->word;
	switch (h->id) {
	case C64_H_SVE_INT: return classify_sve_int(h, w);
	case C64_H_SVE_PRED: return classify_sve_pred(h, w);
	case C64_H_SVE2_INT: return c64_sve_classify_sve2(h, w);
	case C64_H_SVE_FP: return c64_sve_classify_fp(h, w);
	case C64_H_SVE_LOAD32:
	case C64_H_SVE_LOAD:
	case C64_H_SVE_LOAD64:
	case C64_H_SVE_STORE: return classify_sve_mem(h, w);
	default: return false;
	}
}
