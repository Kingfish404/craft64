#include "isa/aarch64/decode/sve_forms.h"

bool c64_sve_classify_sve2_ext(c64_helper *h, uint32_t w) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	/* 1. SVE2 predicated variable shifts: SRSHL/URSHL/SRSHLR/URSHLR/
		SQSHL/UQSHL/SQRSHL/UQRSHL/SQSHLR/UQSHLR/SQRSHLR/UQRSHLR (0x44008000) */
	if ((w & 0xff30e000u) == 0x44008000u) {
		unsigned op = (w >> 16) & 15u;
		if (op == 2u || op == 3u || op == 6u || op == 7u || op >= 8u) {
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 2. SVE2 predicated unary & pairwise-add-long (0x4400a000):
		URECPE(0), URSQRTE(1), SADALP(4), UADALP(5), SQABS(8), SQNEG(9) */
	if ((w & 0xff30e000u) == 0x4400a000u) {
		unsigned op = (w >> 16) & 15u;
		if ((op == 0u || op == 1u) && esz == 4u) { /* URECPE / URSQRTE */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		if ((op == 4u || op == 5u) && esz >= 2u) { /* SADALP / UADALP */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		if (op == 8u || op == 9u) { /* SQABS / SQNEG */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 3. SVE2 CADD / SQCADD (0x4500d800..0x4501dc00) */
	if ((w & 0xff3ef800u) == 0x4500d800u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 4. Unpredicated SQDMLALB/T/BT, SQDMLSLB/T/BT (0x44006000..6c00 & 0x44000800..0c00) */
	if (((w & 0xff20f000u) == 0x44006000u || (w & 0xff20f800u) == 0x44000800u) && esz >= 2u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 5. Unpredicated CDOT (0x44001000), CMLA (0x44002000), SQRDCMLAH (0x44003000) */
	if ((w & 0xff20c000u) == 0x44000000u) {
		unsigned op = (w >> 12) & 3u;
		if (op == 1u && esz >= 4u) { /* CDOT vec */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
		if (op == 2u || op == 3u) { /* CMLA / SQRDCMLAH vec */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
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
			unsigned zm_reg = mesz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			bool reads_rd = (op6 <= 5u);
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(zm_reg) | (reads_rd ? sve_vec_bit(rd) : 0u);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}

		/* 6b. Widening indexed (.S from .H when sz_bits==2, .D from .S when sz_bits==3):
			op4 = bits[15:12]:
			2:SQDMLALB/T, 3:SQDMLSLB/T, 8:SMLALB/T, 9:UMLALB/T, 10:SMLSLB/T, 11:UMLSLB/T,
			12:SMULLB/T, 13:UMULLB/T, 14:SQDMULLB/T */
		unsigned op4 = (w >> 12) & 15u;
		if ((sz_bits == 2u || sz_bits == 3u) &&
			(op4 == 2u || op4 == 3u || (op4 >= 8u && op4 <= 14u))) {
			bool is_d = (sz_bits == 3u);
			unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			bool reads_rd = (op4 <= 11u);
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(zm_reg) | (reads_rd ? sve_vec_bit(rd) : 0u);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}

		/* 6c. Complex indexed: CDOT(op4=4), CMLA(op4=6), SQRDCMLAH(op4=7) */
		if ((sz_bits == 2u || sz_bits == 3u) && (op4 == 4u || op4 == 6u || op4 == 7u)) {
			bool is_hi = (sz_bits == 3u);
			unsigned zm_reg = is_hi ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	return false;
}

bool c64_sve_classify_sve2(c64_helper *h, uint32_t w) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	/* 1. SDOT / UDOT / USDOT (unindexed & indexed) */
	if ((w & 0xffa0f800u) == 0x44800000u || (w & 0xffe0fc00u) == 0x44807800u) {
		/* 0x44800000=SDOT(.S/.D), 0x44800400=UDOT(.S/.D), 0x44807800=USDOT(.S) */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffa0e000u) == 0x44a00000u) { /* Indexed SDOT/UDOT/USDOT/SUDOT */
		unsigned op = (w >> 10) & 7u;
		bool is_d = (w & (1u << 22)) != 0;
		/* 0:SDOT, 1:UDOT, 6:USDOT(.S), 7:SUDOT(.S); others (2..5) fall through to MLA/SQRDMLAH */
		if (op == 0u || op == 1u || (!is_d && (op == 6u || op == 7u))) {
			unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 2. SMMLA / UMMLA / USMMLA (0x45009800, 0x45c09800, 0x45809800) */
	if ((w & 0xff20fc00u) == 0x45009800u && sz_bits != 1u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 3. SABA / UABA (0x4500f800) */
	if ((w & 0xff20f800u) == 0x4500f800u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 4. SVE2 widening long/wide/abdl/mul/pmull/sqdmull (0x45000000..7c00),
		SADDLBT/SSUBLBT/SSUBLTB (0x45008000..8c00), SABALB/T/UABALB/T (0x4500c000..cc00),
		ADDHNB/T/RADDHNB/T/SUBHNB/T/RSUBHNB/T (0x45206000..7c00) */
	if ((w & 0xff208000u) == 0x45000000u) {
		unsigned op3 = (w >> 12) & 7u;
		unsigned sub = (w >> 10) & 3u; /* bit11=uns, bit10=top */
		bool uns = (sub & 2u) != 0;
		if (op3 == 0u || op3 == 1u || op3 == 3u || op3 == 4u || op3 == 5u || op3 == 6u ||
			op3 == 7u) {
			if (esz == 1u)
				return false;
			if (op3 == 6u && uns && esz == 4u)
				return false; /* PMULLB/T only H/D */
			if (op3 == 6u && !uns && esz == 2u)
				return false; /* SQDMULLB/T only S/D */
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}
	if ((w & 0xff20f000u) == 0x45008000u && esz >= 2u) { /* SADDLBT / SSUBLBT / SSUBLTB */
		unsigned sub = (w >> 10) & 3u;
		if (sub != 1u) {
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}
	if ((w & 0xff20f000u) == 0x4500c000u && esz >= 2u) { /* SABALB/T, UABALB/T */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff20e000u) == 0x45206000u && esz >= 2u) { /* ADDHNB/T, RADDHNB/T, SUBHNB/T, RSUBHNB/T */
		bool top = (w & (1u << 10)) != 0;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm) | (top ? sve_vec_bit(rd) : 0u);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff20e000u) == 0x44004000u) { /* SMLALB/T, UMLALB/T, SMLSLB/T, UMLSLB/T */
		if (esz == 1u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 5. SVE2 predicated halving/saturating (0x44108000) & pairwise (0x4410a000) */
	if ((w & 0xff30e000u) == 0x44108000u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xff38e000u) == 0x4410a000u) { /* ADDP/SMAXP/UMAXP/SMINP/UMINP */
		unsigned op = (w >> 16) & 7u;
		if (op != 1u && !(op >= 4u && op <= 7u))
			return false;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 6. SVE2 SQXTNB/T, UQXTNB/T, SQXTUNB/T (0x45204000..5400),
		SHRNB/T, RSHRNB/T, SQSHRNB/T, SQRSHRNB/T, UQSHRNB/T, UQRSHRNB/T,
		SQSHRUNB/T, SQRSHRUNB/T (0x45200000..3c00), SSHLLB/T, USHLLB/T (0x4500a000..ac00) */
	if ((w & 0xff27e000u) == 0x45204000u) {
		unsigned tsz = ((w >> 21) & 4u) | ((w >> 19) & 3u);
		unsigned dsz = tsz == 1u ? 1u : tsz == 2u ? 2u : tsz == 4u ? 4u : 0u;
		bool is_un = (w & (1u << 12)) != 0;
		bool uns = (w & (1u << 11)) != 0;
		bool top = (w & (1u << 10)) != 0;
		if (dsz && !(is_un && uns)) {
			h->effects.read_vec |= sve_vec_bit(rn) | (top ? sve_vec_bit(rd) : 0u);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}
	if ((w & 0xff20c000u) == 0x45200000u && ((w >> 12) & 3u) <= 3u) {
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned dsz = 0, sh = 0;
		if (sve_decode_tszh_imm(tsz_imm, &dsz, &sh, false) && dsz < 8u) {
			bool top = (w & (1u << 10)) != 0;
			h->effects.read_vec |= sve_vec_bit(rn) | (top ? sve_vec_bit(rd) : 0u);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}
	if ((w & 0xff20f000u) == 0x4500a000u) { /* SSHLLB/T, USHLLB/T */
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (sve_decode_tszh_imm(tsz_imm, &ssz, &sh, true) && ssz < 8u) {
			h->effects.read_vec |= sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			return true;
		}
	}

	/* 7. SVE2 SSRA/USRA/SRSRA/URSRA/SRI/SLI (0x4500e000..f400) */
	if ((w & 0xff00e000u) == 0x4500e000u) {
		bool is_si = (w & (1u << 12)) != 0;
		bool op2 = (w & (1u << 10)) != 0;
		if (is_si && ((w & (1u << 11)) != 0))
			return false;
		bool is_left = is_si && op2;
		unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
		unsigned ssz = 0, sh = 0;
		if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
			return false;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 8. SVE2 SQRDMLAH / SQRDMLSH (0x44007000) */
	if ((w & 0xff20f800u) == 0x44007000u) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 9. SVE2 ADCLB/T, SBCLB/T (0x4500d000) */
	if ((w & 0xff20f800u) == 0x4500d000u && (sz_bits == 0u || sz_bits == 2u)) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 10. SVE2 MATCH / NMATCH (0x45208000) */
	if ((w & 0xff20e000u) == 0x45208000u && (esz == 1u || esz == 2u)) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_state |= C64_H_NZCV;
		return true;
	}

	/* 11. SVE2 HISTCNT (0x4520c000) & HISTSEG (0x4520a000) */
	if ((w & 0xff20e000u) == 0x4520c000u && esz >= 4u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0fc00u) == 0x4520a000u) { /* HISTSEG */
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	/* 12. SVE2 EORTB / EORBT (0x45009000) */
	if ((w & 0xff20f800u) == 0x45009000u) {
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}

	return c64_sve_classify_sve2_ext(h, w);
}

bool c64_sve_classify_fp(c64_helper *h, uint32_t w) {

	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned sz_bits = (w >> 22) & 3u;
	unsigned esz = 1u << sz_bits;

	/* 1. SVE BF16: BFDOT, BFDOT_ELEM, BFMMLA, BFMLALB/T, BFCVT, BFCVTNT */
	if ((w & 0xffe0fc00u) == 0x64608000u) { /* BFDOT vec */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0fc00u) == 0x64604000u) { /* BFDOT elem */
		unsigned zm_reg = (w >> 16) & 7u;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0fc00u) == 0x6460e400u) { /* BFMMLA */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0f000u) == 0x64e04000u) { /* BFMLALB / BFMLALT indexed */
		unsigned zm_reg = (w >> 16) & 7u;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xffe0f800u) == 0x64e08000u) { /* BFMLALB / BFMLALT */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		return true;
	}
	if ((w & 0xfeffe000u) == 0x648aa000u) { /* BFCVT (0x658aa000) / BFCVTNT (0x648aa000) */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* Require S or D (or H for convert) for remaining FP ops */
	bool is_f32_f64 = (esz == 4u || esz == 8u);

	/* 2. Unpredicated FP binary: FADD/FSUB/FMUL/FTSMUL/FRECPS/FRSQRTS (0x65000000) */
	if ((w & 0xff20fc00u) == 0x65000c00u && is_f32_f64) { /* FTSMUL */
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}
	if ((w & 0xff3fe000u) == 0x65098000u && is_f32_f64) { /* FSCALE */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}
	if ((w & 0xff20e000u) == 0x65000000u && is_f32_f64) {
		unsigned op = (w >> 10) & 7u;
		if (op != 0u && op != 1u && op != 2u && op != 6u && op != 7u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 3. Predicated FP binary reg (0x65008000) & imm (0x65188000) */
	if ((w & 0xff30e000u) == 0x65008000u && is_f32_f64) {
		unsigned op = (w >> 16) & 15u;
		if (op == 9u || op == 11u || op >= 14u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}
	if ((w & 0xff38e3c0u) == 0x65188000u && is_f32_f64) {
		h->effects.read_vec |= sve_vec_bit(rd);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 4. Predicated FP FMA: FMLA/FMLS/FNMLA/FNMLS/FMAD/FMSB/FNMAD/FNMSB (0x65200000) */
	if ((w & 0xff200000u) == 0x65200000u && is_f32_f64) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 5. Indexed FMUL/FMLA/FMLS (0x64200000 / 0x64202000) for .H, .S, .D */
	if (((w & 0xff20f800u) == 0x64200000u || (w & 0xff20fc00u) == 0x64202000u) &&
		(is_f32_f64 || (sz_bits <= 1u))) {
		bool is_h = (sz_bits <= 1u);
		unsigned fesz = is_h ? 2u : esz;
		bool is_mul = (w & (1u << 13)) != 0;
		unsigned zm_reg = fesz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(zm_reg) | (is_mul ? 0u : sve_vec_bit(rd));
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 6. FP unary: FRINT*, FSQRT, FCVT, SCVTF, UCVTF, FCVTZS, FCVTZU (0x6500a000) */
	if ((w & 0xff20e000u) == 0x6500a000u) {
		unsigned op = (w >> 16) & 31u;
		if ((op <= 7u && op != 5u) || op == 12u || op == 13u) { /* FRINT* / FRECPX / FSQRT */
			if (!is_f32_f64)
				return false;
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
		if (op == 10u && sz_bits == 0u) { /* SVE2 FCVTX Zd.S, Pg/M, Zn.D */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
		if (op == 8u || op == 9u || op == 10u || op == 11u) { /* FCVT */
			bool valid = (sz_bits == 2u && (op == 8u || op == 9u)) ||
						(sz_bits == 3u && (op == 8u || op == 9u || op == 10u || op == 11u));
			if (!valid)
				return false;
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
		if (sz_bits == 0u && (op == 26u || op == 28u || op == 30u)) { /* SVE2 FLOGB */
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
		if (op >= 16u && op <= 31u) { /* SCVTF / UCVTF / FCVTZS / FCVTZU */
			unsigned sub = (op >> 1) & 3u;
			bool valid = (sz_bits == 1u && (sub == 1u || sub == 2u || sub == 3u)) ||
						(sz_bits == 2u && sub == 2u) ||
						(sz_bits == 3u && (sub == 0u || sub == 2u || sub == 3u));
			if (!valid)
				return false;
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
	}

	/* 7. FRECPE / FRSQRTE unpredicated (0x650e3000 / 0x650f3000) */
	if ((w & 0xff3efc00u) == 0x650e3000u && is_f32_f64) {
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 8. FP compares: reg-reg (0x65004000/6000/c000/e000) & reg-zero (0x65102000) */
	if ((w & 0xff204000u) == 0x65004000u && is_f32_f64) {
		unsigned op3 = (w >> 13) & 7u;
		bool o2 = (w & (1u << 4)) != 0;
		if (op3 == 2u || op3 == 3u || op3 == 6u || (op3 == 7u && o2)) {
			h->effects.read_vec |= sve_vec_bit(rn) | sve_vec_bit(rm);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
	}
	if ((w & 0xff3ce000u) == 0x65102000u && is_f32_f64) { /* FCMP with #0.0 */
		unsigned op = ((w >> 15) & 6u) | ((w >> 4) & 1u);
		if (op == 5u || op == 7u)
			return false;
		h->effects.read_vec |= sve_vec_bit(rn);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 9. FP reductions: FADDV/FADDA/FMAXV/FMINV/FMAXNMV/FMINNMV (0x65002000) */
	if ((w & 0xff20e000u) == 0x65002000u && (is_f32_f64 || esz == 2u)) {
		unsigned op = (w >> 16) & 31u;
		if (op != 0u && op != 24u && !(op >= 4u && op <= 7u))
			return false;
		h->effects.read_vec |= sve_vec_bit(rn) | (op == 24u ? sve_vec_bit(rd) : 0u);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 10. SVE2 FP pairwise: FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (0x64108000) */
	if ((w & 0xff38e000u) == 0x64108000u && (is_f32_f64 || esz == 2u)) {
		unsigned op = (w >> 16) & 7u;
		if (op != 0u && !(op >= 4u && op <= 7u))
			return false;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 11. SVE FCADD (0x64008000) & FCMLA (0x64000000, bit15=0, bit14=0, bit13=0/1) */
	if ((w & 0xff3ee000u) == 0x64008000u && is_f32_f64) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}
	if ((w & 0xff208000u) == 0x64000000u && is_f32_f64) {
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(rm);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 12. SVE FTMAD (0x65108000) */
	if ((w & 0xff38fc00u) == 0x65108000u && is_f32_f64) { /* FTMAD */
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 13. SVE2 FCVTLT / FCVTNT / FCVTXNT (0x6400a000) */
	if ((w & 0xff3ce000u) == 0x6408a000u) {
		unsigned op = (w >> 16) & 3u;
		bool valid = (sz_bits == 2u && (op == 0u || op == 1u)) ||
					(sz_bits == 3u && (op == 2u || op == 3u)) ||
					(sz_bits == 0u && op == 2u);
		if (valid) {
			h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn);
			h->effects.write_vec |= sve_vec_bit(rd);
			h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
			h->effects.write_state |= C64_H_FPSR;
			return true;
		}
	}

	/* 14. SVE2 FCMLA indexed (0x64a01000 .H, 0x64e01000 .S) */
	if ((w & 0xffa0f000u) == 0x64a01000u) {
		bool is_s = (w & (1u << 22)) != 0;
		unsigned zm_reg = is_s ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	/* 15. SVE2 FMLALB/T, FMLSLB/T (vec 0x64a08000/a000, indexed 0x64a04000/6000) */
	if ((w & 0xffe0d800u) == 0x64a08000u || (w & 0xffe0d000u) == 0x64a04000u) {
		bool indexed = (w & (1u << 14)) != 0;
		unsigned zm_reg = indexed ? ((w >> 16) & 7u) : rm;
		h->effects.read_vec |= sve_vec_bit(rd) | sve_vec_bit(rn) | sve_vec_bit(zm_reg);
		h->effects.write_vec |= sve_vec_bit(rd);
		h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
		h->effects.write_state |= C64_H_FPSR;
		return true;
	}

	return false;
}

