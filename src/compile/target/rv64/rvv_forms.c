#include "compile/target/rv64/target.h"

bool rv_v_scalar_fp_form(const c64_helper *h) {
	switch (h->id) {
	case C64_H_READ_FPCR:
	case C64_H_READ_FPSR:
		return true; /* BASE system registers, no scalar FP width. */
	case C64_H_FMOV:
	case C64_H_FABS:
	case C64_H_FNEG:
	case C64_H_FIMM:
	case C64_H_S_TO_W:
	case C64_H_W_TO_S:
	case C64_H_D_TO_X:
	case C64_H_X_TO_D:
	case C64_H_FADD:
	case C64_H_FSUB:
	case C64_H_FABD:
	case C64_H_FMUL:
	case C64_H_FNMUL:
	case C64_H_FDIV:
	case C64_H_FSQRT:
	case C64_H_FRINTN:
	case C64_H_FRINTP:
	case C64_H_FRINTM:
	case C64_H_FRINTZ:
	case C64_H_FRINTA:
	case C64_H_FMADD:
	case C64_H_FMSUB:
	case C64_H_FNMADD:
	case C64_H_FNMSUB:
	case C64_H_FCVT_TO_S:
	case C64_H_FCVT_TO_D:
	case C64_H_SCVTF:
	case C64_H_UCVTF:
	case C64_H_LANE_SCVTF:
	case C64_H_LANE_UCVTF:
	case C64_H_FCVTNS:
	case C64_H_FCVTNU:
	case C64_H_FCVTPS:
	case C64_H_FCVTPU:
	case C64_H_FCVTMS:
	case C64_H_FCVTMU:
	case C64_H_FCVTZS:
	case C64_H_FCVTZU:
	case C64_H_FCVTAS:
	case C64_H_FCVTAU:
	case C64_H_FJCVTZS:
	case C64_H_FMAX:
	case C64_H_FMIN:
	case C64_H_FMAXNM:
	case C64_H_FMINNM:
	case C64_H_FCMP:
	case C64_H_FCMP_ZERO:
	case C64_H_FCCMP:
	case C64_H_FCSEL:
	case C64_H_LANE_FCVTNS:
	case C64_H_LANE_FCVTNU:
	case C64_H_LANE_FCVTPS:
	case C64_H_LANE_FCVTPU:
	case C64_H_LANE_FCVTMS:
	case C64_H_LANE_FCVTMU:
	case C64_H_LANE_FCVTZS:
	case C64_H_LANE_FCVTZU:
	case C64_H_LANE_FCVTAS:
	case C64_H_LANE_FCVTAU:
	case C64_H_FIX_SCVTF:
	case C64_H_FIX_UCVTF:
		return h->size == 4 || h->size == 8;
	case C64_H_VFCMEQ:
	case C64_H_VFCMEQ_ZERO:
	case C64_H_VFCMP_REG:
	case C64_H_VFCMP_ZERO:
		return h->length == h->size && (h->size == 4 || h->size == 8);
	case C64_H_INS_ELEMENT:
	case C64_H_INS_GPR:
		return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
	default:
		return false;
	}
}

bool rv_atomic_form(const c64_helper *h, unsigned flags) {
	if (!(flags & C64_CHAIN))
		return false;
	if (h->id == C64_H_DMB || h->id == C64_H_DSB || h->id == C64_H_ISB || h->id == C64_H_CLREX ||
		h->id == C64_H_READ_TLS || h->id == C64_H_WRITE_TLS || h->id == C64_H_READ_TPIDRRO ||
		h->id == C64_H_READ_NZCV || h->id == C64_H_WRITE_NZCV ||
		h->id == C64_H_READ_CNTVCT || rv_crypto_form(h->id) ||
		h->id == C64_H_HINT ||
		h->id == C64_H_PRFUM || h->id == C64_H_PRFM_REG ||
		h->id == C64_H_ADC || h->id == C64_H_ADCS || h->id == C64_H_SBC || h->id == C64_H_SBCS)
		return true;
	if (!(flags & C64_DIRECT_VA))
		return false;
	if ((h->id == C64_H_CVAU || h->id == C64_H_CVAC || h->id == C64_H_CIVAC ||
		h->id == C64_H_IVAU) &&
		(flags & (C64_OPEN_BUDGET | C64_FAST_STORES)))
		return true;
	if (h->id == C64_H_LDAR || h->id == C64_H_LDAPR || h->id == C64_H_LDAPUR ||
		h->id == C64_H_STLR || h->id == C64_H_STLUR ||
		h->id == C64_H_LDXR || h->id == C64_H_LDAXR ||
		h->id == C64_H_STXR || h->id == C64_H_STLXR ||
		h->id == C64_H_LDADD || h->id == C64_H_LDCLR || h->id == C64_H_LDEOR ||
		h->id == C64_H_LDSET || h->id == C64_H_SWP || h->id == C64_H_CAS)
		return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
	if (h->id == C64_H_VLDR_LITERAL)
		return h->size == 4 || h->size == 8 || h->size == 16;
	if (h->size != 4 && h->size != 8)
		return false;
	switch (h->id) {
	case C64_H_LDR_LITERAL:
	case C64_H_LDSMAX:
	case C64_H_LDSMIN:
	case C64_H_LDUMAX:
	case C64_H_LDUMIN:
		return true;
	default:
		return false;
	}
}

bool rv_v_scalar_mem_form(const c64_helper *h) {
	if (!h->count)
		return false;
	if (h->id == C64_H_LD1R)
		return h->count >= 1 && h->count <= 4 &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8);
	if (h->lane)
		return h->id == C64_H_LD1_LANE && h->count >= 1 && h->count <= 4 &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8);
	if (h->id >= C64_H_LD1_ONE && h->id <= C64_H_LD1_FOUR)
		return h->size == 8 || (h->size == 16 && h->count <= 4);
	return (h->id >= C64_H_V_SCALED && h->id <= C64_H_V_PAIR) &&
			(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8 || h->size == 16);
}

bool rv_v_scalar_neon_form(const c64_helper *h) {
	if (h->count)
		return false;
	switch (h->id) {
	case C64_H_VAND:
	case C64_H_VEOR:
	case C64_H_VBIC:
	case C64_H_VNOT:
	case C64_H_BIT:
	case C64_H_BIF:
	case C64_H_BSL:
	case C64_H_MOVI_BYTE:
	case C64_H_MOVI_H:
	case C64_H_MOVI_WORD:
	case C64_H_MOVI_D:
	case C64_H_EXT:
	case C64_H_TBL:
	case C64_H_TBX:
	case C64_H_CNT:
	case C64_H_VFIMM_S:
	case C64_H_VFIMM_D:
		return h->length == 8 || h->length == 16;
	case C64_H_VORR:
		return !(h->word & (1u << 22)) && (h->length == 8 || h->length == 16);
	case C64_H_DUP_SCALAR:
		return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
	case C64_H_DUP:
	case C64_H_DUP_ELEMENT:
		return (h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8) &&
				h->size < h->length;
	case C64_H_UMOV:
		return (h->word & (1u << 12)) != 0 &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8);
	case C64_H_USHR_D:
		return h->size == 8 && h->length == 8 && h->shift >= 1 && h->shift <= 64;
	case C64_H_ADD_D:
	case C64_H_SUB_D:
		return h->size == 8 && h->length == 8;
	case C64_H_SHL_D:
		return h->size == 8 && h->length == 8 && h->shift < 64;
	case C64_H_REV16:
		return (h->length == 8 || h->length == 16) && h->size == 1;
	case C64_H_REV32:
		return (h->length == 8 || h->length == 16) && (h->size == 1 || h->size == 2);
	case C64_H_REV64:
		return (h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4);
	case C64_H_UZP1:
	case C64_H_UZP2:
	case C64_H_ZIP1:
	case C64_H_ZIP2:
	case C64_H_TRN1:
	case C64_H_TRN2:
	case C64_H_VADD:
	case C64_H_VSUB:
	case C64_H_VNEG:
	case C64_H_VABS:
	case C64_H_SHL:
	case C64_H_USHR:
	case C64_H_SSHR:
	case C64_H_SSRA:
	case C64_H_USRA:
	case C64_H_CMEQ:
	case C64_H_CMGT:
	case C64_H_CMGE:
	case C64_H_CMHI:
	case C64_H_CMHS:
	case C64_H_CMTST:
	case C64_H_CMEQ_ZERO:
	case C64_H_CMGT_ZERO:
	case C64_H_CMGE_ZERO:
	case C64_H_CMLT_ZERO:
	case C64_H_CMLE_ZERO:
		return (h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8) &&
				h->size < h->length;
	case C64_H_VMUL:
	case C64_H_VMLA:
	case C64_H_VMLS:
	case C64_H_SMIN:
	case C64_H_SMAX:
	case C64_H_UMIN:
	case C64_H_UMAX:
	case C64_H_ADDV:
		return (h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4);
	case C64_H_SSHLL:
	case C64_H_USHLL:
	case C64_H_SHLL:
	case C64_H_UADDW:
	case C64_H_UADDL:
	case C64_H_SSUBL:
	case C64_H_SMULL:
	case C64_H_UMULL:
	case C64_H_UMLAL:
	case C64_H_XTN:
	case C64_H_SHRN:
		return (h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4);
	case C64_H_ADDP:
	case C64_H_DOT:
	case C64_H_DOT_ELEM:
	case C64_H_USDOT:
	case C64_H_USDOT_ELEM:
		return (h->length == 8 || h->length == 16) && h->size == 4;
	case C64_H_MMLA:
		return h->length == 16 && h->size == 4;
	case C64_H_USHL:
		return !(h->word & (1u << 28)) && !(h->word & (1u << 12)) &&
				(h->length == 8 || h->length == 16) &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8) &&
				h->size < h->length;
	case C64_H_VMUL_ELEM:
	case C64_H_MLA_ELEM:
		return (h->length == 8 || h->length == 16) && (h->size == 2 || h->size == 4);
	case C64_H_ADDP_SCALAR:
		return h->length == 16;
	case C64_H_UMAXV:
	case C64_H_UMINV:
		return (h->word & (1u << 29)) != 0 && (h->length == 8 || h->length == 16) && h->size == 4;
	case C64_H_UQADD_SUB:
		return !(h->word & (1u << 28)) && (h->word & (1u << 29)) != 0 &&
				(h->word & (1u << 13)) != 0 && h->size == 2 &&
				(h->length == 8 || h->length == 16);
	case C64_H_VFP_PRECISION:
		return (h->word & (1u << 22)) != 0; /* S <-> D only */
	case C64_H_VFP_SIGN:
		return (h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4);
	case C64_H_VFP_MINMAX:
	case C64_H_VFP_MINMAXNM:
		return !(h->word & (1u << 29)) &&
				((h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4));
	case C64_H_VFDIV:
		return !(h->word & (1u << 28)) && (h->word & (1u << 29)) != 0 &&
				((h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4));
	case C64_H_VSCVTF:
		return !(h->word & (1u << 28)) && !(h->word & (1u << 23)) &&
				((h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4));
	case C64_H_VUCVTF:
		return !(h->word & (1u << 28)) &&
				(!(h->word & (1u << 23)) || (h->word & (1u << 13)) != 0) &&
				((h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4));
	case C64_H_VFCVTZS:
	case C64_H_VFCVTZU:
	case C64_H_VFCMEQ:
	case C64_H_VFCMEQ_ZERO:
	case C64_H_VFCMP_REG:
	case C64_H_VFCMP_ZERO:
	case C64_H_VFMUL_ELEM:
	case C64_H_VFMLA_ELEM:
	case C64_H_VFMLS_ELEM:
		return !(h->word & (1u << 28)) &&
				((h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4));
	case C64_H_VFADD:
	case C64_H_VFSUB:
	case C64_H_VFMUL:
	case C64_H_VFMLA:
	case C64_H_VFMLS:
		return (h->length == 16 && (h->size == 4 || h->size == 8)) ||
				(h->length == 8 && h->size == 4);
	default:
		return false;
	}
}

rv_helper_kind rv_helper_lowering(const c64_helper *h, unsigned flags) {
	if (rv_atomic_form(h, flags))
		return RV_HL_ATOMIC_SYS;
	if (!(flags & C64_CHAIN))
		return RV_HL_UNSUPPORTED;
	if (h->count) {
		if (flags & C64_RVV)
			return rv_vector_form(h) ? RV_HL_RVV : RV_HL_UNSUPPORTED;
		return rv_v_scalar_mem_form(h) ? RV_HL_SCALAR_MEM : RV_HL_UNSUPPORTED;
	}
	if (rv_v_scalar_fp_form(h))
		return RV_HL_SCALAR_FP;
	if (flags & C64_RVV)
		return rv_vector_form(h) ? RV_HL_RVV : RV_HL_UNSUPPORTED;
	return rv_v_scalar_neon_form(h) ? RV_HL_SCALAR_NEON : RV_HL_UNSUPPORTED;
}

bool rv_vector_form(const c64_helper *h) {
	if (h->count) {
		if (h->id == C64_H_LD1R)
			return h->count >= 1 && h->count <= 4;
		if (h->lane)
			return h->id == C64_H_LD1_LANE && h->count >= 1 && h->count <= 4 &&
					(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8);
		if (h->id >= C64_H_LD1_ONE && h->id <= C64_H_LD1_FOUR)
			return h->size == 16 || h->size == 8;
		if (h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4)
			return h->rd + h->count <= 32 && (h->size == 8 || h->size == 16);
		return (h->id >= C64_H_V_SCALED && h->id <= C64_H_V_PAIR) &&
				(h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8 || h->size == 16);
	}
	if (h->id == C64_H_UMOV && !(h->word & (1u << 12)))
		return false;
	if (h->id == C64_H_VORR && (h->word & (1u << 22)))
		return false;
	if (h->id == C64_H_VFP_PRECISION)
		return (h->word & rv_v_bit(22)) != 0; /* S <-> D only */
	if ((h->id == C64_H_VFADD ||
		h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM) && (h->word & (1u << 29)))
		return false;
	if ((h->id == C64_H_UMINV || h->id == C64_H_UMAXV || h->id == C64_H_UMINP || h->id == C64_H_UMAXP) &&
		!(h->word & (1u << 29)))
		return false;
	if ((h->word & (1u << 28)) &&
		(h->id == C64_H_QXTN || h->id == C64_H_QSHRN ||
		h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM || h->id == C64_H_USHL))
		return false;
	if (h->id == C64_H_XTN || h->id == C64_H_SHRN || h->id == C64_H_ADDHN ||
		h->id == C64_H_QXTN || h->id == C64_H_QSHRN)
		return true;
	if (rv_v_scalar_fp_form(h))
		return true;
	if (h->id == C64_H_USHR_D)
		return h->size == 8 && h->length == 8 && h->shift >= 1 && h->shift <= 64;
	if (h->id == C64_H_UZP1 || h->id == C64_H_UZP2 ||
		h->id == C64_H_ZIP1 || h->id == C64_H_ZIP2 ||
		h->id == C64_H_TRN1 || h->id == C64_H_TRN2 ||
		h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64 ||
		h->id == C64_H_EXT || h->id == C64_H_TBL || h->id == C64_H_TBX ||
		h->id == C64_H_DOT || h->id == C64_H_DOT_ELEM ||
		h->id == C64_H_USDOT || h->id == C64_H_USDOT_ELEM || h->id == C64_H_MMLA ||
		h->id == C64_H_UMLAL || h->id == C64_H_UMULL || h->id == C64_H_SMULL ||
		h->id == C64_H_VMUL_ELEM || h->id == C64_H_MLA_ELEM ||
		h->id == C64_H_UADDW || h->id == C64_H_UADDL || h->id == C64_H_SSUBL ||
		h->id == C64_H_UABD || h->id == C64_H_ABA || h->id == C64_H_UABDL || h->id == C64_H_ABAL ||
		h->id == C64_H_UADDLP || h->id == C64_H_UADDLV ||
		h->id == C64_H_URSHR || h->id == C64_H_USRA || h->id == C64_H_SSRA ||
		h->id == C64_H_UQADD_SUB || h->id == C64_H_UHADD ||
		h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM ||
		h->id == C64_H_USHL ||
		h->id == C64_H_USHLL || h->id == C64_H_SSHLL || h->id == C64_H_SHLL ||
		h->id == C64_H_DUP_SCALAR ||
		h->id == C64_H_MOVI_D || h->id == C64_H_MOVI_H || h->id == C64_H_MOVI_MSL ||
		h->id == C64_H_VFIMM_S || h->id == C64_H_VFIMM_D ||
		h->id == C64_H_VFP_SIGN || h->id == C64_H_DUP_ELEMENT ||
		h->id == C64_H_CNT || h->id == C64_H_VRBIT || h->id == C64_H_VCLZ ||
		h->id == C64_H_BIT || h->id == C64_H_BIF || h->id == C64_H_BSL ||
		h->id == C64_H_VABS || h->id == C64_H_CMTST ||
		h->id == C64_H_CMEQ || h->id == C64_H_CMEQ_ZERO || h->id == C64_H_CMHS ||
		h->id == C64_H_CMHI || h->id == C64_H_CMGT || h->id == C64_H_CMGE ||
		h->id == C64_H_CMGT_ZERO || h->id == C64_H_CMGE_ZERO ||
		h->id == C64_H_CMLT_ZERO || h->id == C64_H_CMLE_ZERO)
		return true;
	if (h->id == C64_H_BIC_IMM || h->id == C64_H_BIC_WORD || h->id == C64_H_ORR_IMM)
		return true;
	if (h->length == 16 || (h->length == 8 && h->size == 4)) {
		if (h->id == C64_H_VFDIV)
			return (h->word & (1u << 29)) != 0;
		if (h->id == C64_H_VSCVTF)
			return !(h->word & (1u << 23));
		if (h->id == C64_H_VUCVTF)
			return !(h->word & (1u << 23)) || (h->word & (1u << 13)) != 0;
		if (h->id == C64_H_VFCVTZS || h->id == C64_H_VFCVTZU || h->id == C64_H_VFCVTA)
			return true;
		if ((h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS) ||
			h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM ||
			h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM || h->id == C64_H_VFRINTM ||
			h->id == C64_H_VFCMEQ || h->id == C64_H_VFCMEQ_ZERO ||
			h->id == C64_H_VFCMP_ZERO || h->id == C64_H_VFCMP_REG)
			return true;
	}
	if (h->length != 16)
		return (h->id >= C64_H_VAND && h->id <= C64_H_VEOR) ||
				(h->id >= C64_H_VNOT && h->id <= C64_H_SSHR) ||
				h->id == C64_H_ADDP || h->id == C64_H_UMINP || h->id == C64_H_UMAXP || h->id == C64_H_UMOV ||
				h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_BYTE ||
				h->id == C64_H_ADDV || h->id == C64_H_UMINV || h->id == C64_H_UMAXV;
	return (h->id >= C64_H_VAND && h->id <= C64_H_VEOR) || (h->id >= C64_H_VNOT && h->id <= C64_H_UMAXV) ||
			h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_BYTE || h->id == C64_H_ADDP ||
			h->id == C64_H_ADDP_SCALAR || h->id == C64_H_UMOV || h->id == C64_H_UMINP ||
			h->id == C64_H_UMAXP;
}

bool rv_vector_word(uint32_t w) {
	unsigned op = w & 127, mode = w >> 12 & 7, fn = w >> 26;
	if (op == RV_FLOAD || op == RV_FSTORE)
		return ((w >> 20) & 0x1ffu) == 32u && (w >> 29) <= 3u && (mode == 0 || mode >= 5);
	if (op != RV_VECTOR)
		return false;
	if (mode == 7)
		return w == rv_vset(1) || w == rv_vset(2) || w == rv_vset(4) || w == rv_vset(8) ||
				w == rv_v_half_config(1) || w == rv_v_half_config(2) || w == rv_v_half_config(4) ||
				w == rv_v_m1_half_config(1) || w == rv_v_m1_half_config(2) || w == rv_v_m1_half_config(4) ||
				w == rv_v_one_config(1) || w == rv_v_one_config(2) || w == rv_v_one_config(4) ||
				w == rv_v_one_config(8) || ((w >> 31) == 0 && ((w >> 20) & 0x7ffu) == 0xc2u);
	if (!(w & rv_v_bit(25))) {
		if (mode == FVV && fn == 18 && (w & (31u << 7))) {
			unsigned vs1 = (w >> 15) & 31u;
			return vs1 == 1 || vs1 == 3 || vs1 == 7; /* masked signed conversions for FRINT */
		}
		return (mode == VI || mode == VV) && fn == 23; /* vmerge.vim / vmerge.vvm */
	}
	switch (mode) {
	case VV:
		return fn == 0 || fn == 2 || (fn >= 4 && fn <= 7) || (fn >= 9 && fn <= 12) || fn == 14 ||
				fn == 23 || (fn >= 24 && fn <= 29) || (fn >= 32 && fn <= 35) ||
				fn == 37 || fn == 39 || (fn >= 40 && fn <= 43) || fn == 48 || fn == 49;
	case VX:
		return fn == 0 || fn == 3 || fn == 4 || fn == 7 || (fn >= 9 && fn <= 11) || fn == 23 ||
				fn == 24 || fn == 26 || fn == 27 || fn == 37 || (fn >= 40 && fn <= 44) ||
				fn == 46 || fn == 47;
	case VI:
		return fn == 0 || fn == 3 || (fn >= 9 && fn <= 12) || fn == 14 || fn == 15 || fn == 23 ||
				fn == 24 || fn == 25 || fn == 28 || fn == 29 || fn == 31 || fn == 37 ||
				(fn >= 40 && fn <= 44) || fn == 46 || fn == 47;
	case MVV:
		return fn <= 11 || fn == 16 || fn == 18 || fn == 20 || fn == 37 || fn == 45 || fn == 47 ||
				(fn >= 48 && fn <= 56) || fn == 58 || fn == 59 || fn == 60 || fn == 61;
	case MVX:
		return fn == 16;
	case FVV:
		if (fn == 18) {
			unsigned vs1 = (w >> 15) & 31u;
			if (vs1 == RV_VFWCVT_F_F || vs1 == RV_VFNCVT_F_F)
				return ((w >> 7) & 31u) != ((w >> 20) & 31u); /* disjoint vd and vs2 */
			return vs1 <= 3u || vs1 == 6u || vs1 == 7u; /* same-width integer conversions */
		}
		return fn == 0 || fn == 2 || fn == 4 || fn == 6 || fn == 8 || fn == 10 || fn == 19 ||
				fn == 24 || fn == 25 || fn == 27 || fn == 28 || fn == 32 || fn == 36 || fn == 44 ||
				fn == 47;
	default:
		return false;
	}
}

bool rv_vcrypto_word(uint32_t w, unsigned isa) {
	unsigned op = w & 127u, mode = (w >> 12) & 7u, fn = w >> 26;
	if (op == RV_OP && (isa & C64_ZBC))
		return (w >> 25) == 5u && (mode == 1u || mode == 3u); /* clmul / clmulh */
	if (!(isa & C64_RVV))
		return false;
	if (op == 0x77u && (isa & C64_ZVCRYPTO) && (w & rv_v_bit(25)) && mode == 2u) {
		if (fn == 0x29u) {
			unsigned vs1 = (w >> 15) & 31u;
			return vs1 <= 3u; /* vaesdm/vaesdf/vaesem/vaesef.vs */
		}
		return fn == 0x2du || fn == 0x2eu || fn == 0x2fu; /* vsha2ms/vsha2ch/vsha2cl.vv */
	}
	if (op == RV_VECTOR && (w & rv_v_bit(25))) {
		if ((isa & C64_ZVCRYPTO) && mode == MVV && (fn == 12u || fn == 13u))
			return true; /* vclmul.vv / vclmulh.vv */
		if (isa & C64_ZVBB) {
			if (mode == VV && fn == 1u)
				return true; /* vandn.vv */
			if (mode == VI && (fn == 20u || fn == 21u))
				return true; /* vror.vi */
			if (mode == MVV && fn == 18u) {
				unsigned vs1 = (w >> 15) & 31u;
				return vs1 == 9u || vs1 == 10u || vs1 == 12u || vs1 == 14u; /* vrev8/vbrev/vclz/vcpop */
			}
		}
	}
	return false;
}
