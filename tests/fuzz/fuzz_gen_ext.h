#ifndef CRAFT64_TESTS_FUZZ_GEN_EXT_H
#define CRAFT64_TESTS_FUZZ_GEN_EXT_H

/* Extended AArch64 ISA, SVE/SVE2, table-driven complete helper-form,
	synchronous exception/fault, and asynchronous interrupt generators.
	Included by fuzz_gen.h after rng/pick helpers are defined. */

typedef struct {
	uint32_t mask;
	uint32_t value;
	c64_helper_id id;
	uint8_t is_mem;
	uint8_t is_vec;
} fuzz_helper_desc;

static const fuzz_helper_desc fuzz_all_helpers[] = {
#define MEM C64_H_MEM
#define MONITOR C64_H_MONITOR
#define NZCV C64_H_NZCV
#define FPCR C64_H_FPCR
#define FPSR C64_H_FPSR
#define TLS C64_H_TLS
#define ORDER C64_H_ORDER
#define CACHE C64_H_CACHE
#define CONFIG C64_H_CONFIG
#define C64_HELPER(name, grp, mask, val, shape, op, rd, wr)                                        \
	{UINT32_C(mask), UINT32_C(val), C64_H_##name,                                                  \
		(uint8_t)(((rd) & C64_H_MEM) != 0 || ((wr) & C64_H_MEM) != 0),                             \
		(uint8_t)(#grp[0] == 'n' || #grp[0] == 'f' || #grp[0] == 'c')},
#include "isa/aarch64/decode/helper_forms.def"
#undef C64_HELPER
#undef MEM
#undef MONITOR
#undef NZCV
#undef FPCR
#undef FPSR
#undef TLS
#undef ORDER
#undef CACHE
#undef CONFIG
};

static inline uint32_t fuzz_helper_count(void) {
	return (uint32_t)(sizeof(fuzz_all_helpers) / sizeof(fuzz_all_helpers[0]));
}

static inline uint32_t gen_sve(rng_t *r) {
	/* Verified SVE / SVE2 encoding templates across all 8 SVE helper families.
		Mutates Z/P/GPR operands and element size while keeping valid base pointers
		for SVE_LOAD / SVE_LOAD32 / SVE_LOAD64 / SVE_STORE. */
	uint32_t zd = rng_u32(r) & 7u;
	uint32_t zn = rng_u32(r) & 7u;
	uint32_t zm = rng_u32(r) & 7u;
	uint32_t pg = rng_u32(r) & 7u;
	uint32_t rn = pick_base_reg(r);
	uint32_t kind = rng_range(r, 8u);
	switch (kind) {
	case 0: /* SVE_PRED: PTRUE, PFALSE, WHILELO/LT/LE/LS, AND/ORR/EOR/NOT predicates, CMP */ {
		static const uint32_t preds[] = {
			0x2598e3e0u, /* PTRUE P0.S, ALL */
			0x25d8e3e0u, /* PTRUE P0.D, ALL */
			0x2518e3e0u, /* PTRUE P0.B, ALL */
			0x2558e3e0u, /* PTRUE P0.H, ALL */
			0x2598e040u, /* PTRUE P0.S, VL2 */
			0x2518e400u, /* PFALSE P0.B */
			0x25a21420u, /* WHILELO P0.S, X1, X2 */
			0x25a08000u, /* AND P0.B, P0/Z, P0.B, P0.B */
			0x25a08020u, /* ORR P0.B, P0/Z, P1.B, P0.B */
			0x2550c400u, /* NOT P0.B, P0/Z, P0.B */
			0x25b8c060u, /* PNEXT P0.S, P0, P3.S */
			0x2482a420u, /* CMPLT P0.S, P1/Z, Z1.S, Z2.S */
		};
		uint32_t idx = rng_range(r, (uint32_t)(sizeof(preds) / sizeof(preds[0])));
		uint32_t w = preds[idx];
		if (idx <= 5u)
			return (w & ~15u) | (pg & 7u);
		if (idx == 6u)
			return 0x25200400u | ((rng_u32(r) & 3u) << 22) | (pick_gpr_no_sp(r) << 16) |
				((rng_u32(r) & 1u) << 12) | ((rng_u32(r) & 1u) << 10) | (pick_gpr_no_sp(r) << 5) |
				(pg & 7u);
		return (w & ~7u) | (pg & 7u);
	}
	case 1: /* SVE_INT: unpredicated/predicated ALU, shifts, unary, permute, VL, dot */ {
		static const uint32_t ops[] = {
			0x04a20020u, /* ADD Z0.S, Z1.S, Z2.S */
			0x04a10443u, /* SUB Z3.S, Z2.S, Z1.S */
			0x04900020u, /* MUL Z0.S, P0/M, Z0.S, Z1.S */
			0x04802004u, /* ADD Z4.S, P0/M, Z4.S, Z0.S */
			0x047e9020u, /* ASR Z0.H, P0/M, Z0.H, #2 */
			0x04639c22u, /* LSL Z2.H, P0/M, Z2.H, #3 */
			0x0496a023u, /* ABS Z3.S, P0/M, Z1.S */
			0x0499a024u, /* CLZ Z4.S, P0/M, Z1.S */
			0x049aa025u, /* CNT Z5.S, P0/M, Z1.S */
			0x05a2c020u, /* DUP Z0.S, W1 */
			0x05a26023u, /* ZIP1 Z3.S, Z1.S, Z2.S */
			0x05a26c24u, /* UZP1 Z4.S, Z1.S, Z2.S */
			0x05b83825u, /* REV Z5.S, Z1.S */
			0x04a34026u, /* INDEX Z6.S, X1, X3 */
			0x04bf5040u, /* RDVL X0, #2 */
			0x04215022u, /* ADDVL X2, X1, #1 */
			0x04615023u, /* ADDPL X3, X1, #1 */
			0x04a0e3e4u, /* CNTW X4 */
			0x04b0e3e4u, /* INCW X4 */
			0x0430e7e4u, /* DECB X4 */
			0x0420bc05u, /* UDOT Z5.S, Z0.B, Z0.B */
			0x04213845u, /* SDOT Z5.S, Z2.B, Z1.B */
			0x04824001u, /* MLA Z1.S, P0/M, Z0.S, Z2.S */
		};
		uint32_t idx = rng_range(r, (uint32_t)(sizeof(ops) / sizeof(ops[0])));
		uint32_t w = ops[idx];
		if (idx <= 1u)
			return (w & ~(0x1fu | (0x1fu << 5) | (0x1fu << 16))) | (zm << 16) | (zn << 5) | zd;
		if (idx >= 14u && idx <= 19u)
			return (w & ~0x1fu) | pick_gpr_no_sp(r);
		return (w & ~0x1fu) | zd;
	}
	case 2: /* SVE2_INT: widen/narrow, saturating, dot/mmla */ {
		static const uint32_t ops[] = {
			0x44820020u, /* SQRDMULH Z0.S, Z1.S, Z2.S */
			0x45829823u, /* SMMLA Z3.S, Z1.B, Z2.B */
			0x4582f824u, /* UMMLA Z4.S, Z1.B, Z2.B */
			0x45820020u, /* SADDLB Z0.S, Z1.H, Z2.H */
			0x45827423u, /* UQSUB Z3.S, Z1.S, Z2.S */
			0x44908060u, /* EOR3 Z0.D, Z0.D, Z3.D, Z16.D */
			0x45304004u, /* SQXTNB Z4.B, Z0.H */
			0x45304464u, /* UQXTNB Z4.B, Z3.H */
			0x4522a025u, /* ADDHNB Z5.B, Z1.H, Z2.H */
		};
		uint32_t w = ops[rng_range(r, (uint32_t)(sizeof(ops) / sizeof(ops[0])))];
		return (w & ~0x1fu) | zd;
	}
	case 3: /* SVE_FP: FADD/FSUB/FMUL/FMLA/FCVT/BFDOT/BFMMLA */ {
		static const uint32_t ops[] = {
			0x65810003u, /* FADD Z3.S, Z0.S, Z1.S */
			0x65a20020u, /* FMUL Z0.S, P0/M, Z0.S, Z1.S */
			0x658da044u, /* FSQRT Z4.S, P0/M, Z2.S */
			0x65802005u, /* FMLA Z5.S, P0/M, Z0.S, Z0.S */
			0x659ca006u, /* FCVTZS Z6.S, P0/M, Z0.S */
			0x65814011u, /* FMAX Z17.S, P0/M, Z17.S, Z0.S */
			0x64628020u, /* BFDOT Z0.S, Z1.H, Z2.H */
			0x6462e423u, /* BFMMLA Z3.S, Z1.H, Z2.H */
			0x658aa004u, /* BFCVT Z4.H, P0/M, Z0.S */
		};
		uint32_t w = ops[rng_range(r, (uint32_t)(sizeof(ops) / sizeof(ops[0])))];
		return (w & ~0x1fu) | zd;
	}
	case 4: /* SVE_LOAD: contiguous LD1W/LD1D/LD1B */ {
		uint32_t sz = rng_u32(r) & 3u;
		uint32_t imm4 = rng_u32(r) & 7u;
		return 0xa400a000u | (sz << 23) | (imm4 << 16) | ((pg & 7u) << 10) | (rn << 5) | zd;
	}
	case 5: /* SVE_LOAD32: LD1SW / LD1SB / LD1SH / LD1RW */ {
		static const uint32_t ops[] = {
			0x8541c281u, /* LD1RW Z1.S, P0/Z, [X20, #4] */
			0x85804682u, /* LD1W Z2.S, P1/Z, [X20, Z0.S, UXTW #2] */
			0x85214280u, /* LD1B Z0.S, P0/Z, [X20, X1] */
		};
		uint32_t idx = rng_range(r, 3u);
		if (idx == 0)
			return 0x8540c000u | ((rng_u32(r) & 3u) << 16) | ((pg & 7u) << 10) | (rn << 5) | zd;
		return (ops[idx] & ~(0x1fu | (0x1fu << 5))) | (rn << 5) | zd;
	}
	case 6: /* SVE_LOAD64: LD1D gather/contiguous */
		return 0xc5e0c000u | ((rng_u32(r) & 3u) << 16) | ((pg & 7u) << 10) | (rn << 5) | zd;
	default: /* SVE_STORE: contiguous ST1B/ST1H/ST1W/ST1D */ {
		uint32_t sz = rng_u32(r) & 3u;
		uint32_t imm4 = rng_u32(r) & 7u;
		return 0xe400e000u | (sz << 23) | (imm4 << 16) | ((pg & 7u) << 10) | (rn << 5) | zd;
	}
	}
}

static inline uint32_t gen_ext_neon_fp(rng_t *r) {
	/* Targeted generator covering ARMv8.0-v8.8 scalar FP, NEON scalar-D,
		NEON by-element/saturating/immediate, DotProd, RDMA, FCMA, BF16, I8MM,
		Crypto (AES/PMULL64/SHA1/SHA256/SHA3), Atomics (CASP/LDXP/STXP/LRCPC),
		and System/Scalar extensions (FLAGM/DIT/FPCR/FPSR/DC/IC/SB/HINT). */
	uint32_t vd = rng_u32(r) & 7u;
	uint32_t vn = rng_u32(r) & 7u;
	uint32_t vm = rng_u32(r) & 7u;
	uint32_t va = rng_u32(r) & 7u;
	uint32_t q = rng_u32(r) & 1u;
	uint32_t ftype = rng_u32(r) & 1u;
	uint32_t gr = pick_gpr_no_sp(r);
	uint32_t rn = pick_base_reg(r);
	uint32_t kind = rng_range(r, 24u);
	switch (kind) {
	case 0: /* Scalar FP: FRINT32/64, FCVT H<->S/D, FNMUL, FIMM, FJCVTZS, HIGH<->X, FABD */ {
		uint32_t sel = rng_range(r, 11u);
		if (sel < 4u) /* FRINT32Z/32X/64Z/64X */
			return 0x1e284000u | (ftype << 22) | (sel << 15) | (vn << 5) | vd;
		if (sel == 4u) /* FCVT H<-S / H<-D / S<-H / D<-H */ {
			static const uint32_t cvts[4] = {0x1e23c000u, 0x1e63c000u, 0x1ee24000u, 0x1ee2c000u};
			return cvts[rng_range(r, 4u)] | (vn << 5) | vd;
		}
		if (sel == 5u) /* FNMUL */
			return 0x1e208800u | (ftype << 22) | (vm << 16) | (vn << 5) | vd;
		if (sel == 6u) /* FMOV Sd/Dd, #imm8 (FIMM) */
			return 0x1e201000u | (ftype << 22) | ((rng_u32(r) & 0xffu) << 13) | vd;
		if (sel == 7u) /* FJCVTZS Wd, Dn */
			return 0x1e7e0000u | (vn << 5) | gr;
		if (sel == 8u) /* FMOV Xd, Vn.D[1] / FMOV Vd.D[1], Xn */
			return (rng_u32(r) & 1u) ? (0x9eae0000u | (vn << 5) | gr) : (0x9eaf0000u | (gr << 5) | vd);
		if (sel == 9u) /* Scalar FABD */
			return 0x7ea0d400u | (ftype << 22) | (vm << 16) | (vn << 5) | vd;
		/* Scalar unsigned FP->int FCVTNU/FCVTPU/FCVTMU/FCVTAU & fixed-point conversions */
		uint32_t sf = rng_u32(r) & 1u;
		uint32_t sub = rng_range(r, 8u);
		if (sub < 4u) {
			static const uint32_t uops[4] = {0x1e210000u, 0x1e290000u, 0x1e310000u, 0x1e250000u};
			return (sf << 31) | uops[sub] | (ftype << 22) | (vn << 5) | gr;
		}
		static const uint32_t fops[4] = {0x1e020000u, 0x1e030000u, 0x1e180000u, 0x1e190000u};
		uint32_t scale = 64u - (1u + rng_range(r, sf ? 31u : 15u));
		return (sf << 31) | fops[sub - 4u] | (ftype << 22) | (scale << 10) |
			(sub < 6u ? ((gr << 5) | vd) : ((vn << 5) | gr));
	}
	case 1: /* Scalar-in-SIMD (LANE_SCVTF/UCVTF/FCVT* & LANE_FIXED_*) */ {
		uint32_t sel = rng_range(r, 16u);
		if (sel < 12u) {
			static const uint32_t lops[12] = {
				0x5e21d800u, 0x7e21d800u, 0x5e21a800u, 0x7e21a800u,
				0x5ea1a800u, 0x7ea1a800u, 0x5e21b800u, 0x7e21b800u,
				0x5ea1b800u, 0x7ea1b800u, 0x5e21c800u, 0x7e21c800u,
			};
			return lops[sel] | (ftype << 22) | (vn << 5) | vd;
		}
		static const uint32_t lfops[4] = {0x5f00e400u, 0x7f00e400u, 0x5f00fc00u, 0x7f00fc00u};
		uint32_t immhb = (ftype ? 64u : 32u) + 1u + rng_range(r, 15u);
		return lfops[sel - 12u] | (immhb << 16) | (vn << 5) | vd;
	}
	case 2: /* Scalar-D integer SIMD: ADD_D/SUB_D/CM*_D/CM*_D_ZERO/VABS_D/VNEG_D/SHL_D/SHR_D/SRA_D/SLI_D/ADDP/FADDP/DUP_SCALAR */ {
		uint32_t sel = rng_range(r, 18u);
		static const uint32_t d2[8] = {
			0x5ee08400u, /* ADD D */
			0x7ee08400u, /* SUB D */
			0x5ee03400u, /* CMGT D */
			0x7ee08c00u, /* CMEQ D */
			0x5ee03c00u, /* CMGE D */
			0x7ee03400u, /* CMHI D */
			0x7ee03c00u, /* CMHS D */
			0x5ee08c00u, /* CMTST D */
		};
		if (sel < 8u)
			return d2[sel] | (vm << 16) | (vn << 5) | vd;
		static const uint32_t d1[7] = {
			0x5ee09800u, /* CMEQ D #0 */
			0x5ee08800u, /* CMGT D #0 */
			0x7ee08800u, /* CMGE D #0 */
			0x5ee0a800u, /* CMLT D #0 */
			0x7ee09800u, /* CMLE D #0 */
			0x5ee0b800u, /* ABS D */
			0x7ee0b800u, /* NEG D */
		};
		if (sel < 15u)
			return d1[sel - 8u] | (vn << 5) | vd;
		if (sel == 15u) {
			/* SHL_D / USHR_D / SHR_D / SRA_D / SLI_D */
			static const uint32_t dsh[5] = {0x5f405400u, 0x7f400400u, 0x5f400400u, 0x5f401400u, 0x7f404400u};
			return dsh[rng_range(r, 5u)] | ((rng_u32(r) & 63u) << 16) | (vn << 5) | vd;
		}
		if (sel == 16u) /* ADDP_SCALAR / FADDP_SCALAR / DUP_SCALAR */ {
			uint32_t sub = rng_range(r, 3u);
			if (sub == 0)
				return 0x5ef1b800u | (vn << 5) | vd;
			if (sub == 1)
				return 0x7e30d800u | (ftype << 22) | (vn << 5) | vd;
			return 0x5e000400u | ((1u << (rng_u32(r) & 3u)) << 16) | (vn << 5) | vd;
		}
		/* QSHL_IMM_SCALAR */
		uint32_t immhb = 8u << (rng_u32(r) & 3u);
		return 0x5f007400u | ((rng_u32(r) & 1u) << 29) | ((immhb + rng_range(r, immhb)) << 16) |
			(vn << 5) | vd;
	}
	case 3: /* Vector compare-with-zero (int & FP) + VFCVTA + VFRINTM + VFP_MINMAXNM + VFP_PRECISION */ {
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		uint32_t fsz = q ? (rng_u32(r) & 1u) : 0u;
		uint32_t sel = rng_range(r, 12u);
		static const uint32_t iz[5] = {0x0e209800u, 0x0e208800u, 0x2e208800u, 0x0e20a800u, 0x2e209800u};
		if (sel < 5u)
			return (q << 30) | iz[sel] | (esz << 22) | (vn << 5) | vd;
		if (sel == 5u) /* VFCMEQ_ZERO */
			return (q << 30) | 0x0ea0d800u | (fsz << 22) | (vn << 5) | vd;
		if (sel == 6u) /* VFCMP_ZERO (FCMGT/GE/LT/LE #0) */ {
			static const uint32_t fz[4] = {0x0ea0c800u, 0x2ea0c800u, 0x0ea0e800u, 0x2ea0d800u};
			return (q << 30) | fz[rng_range(r, 4u)] | (fsz << 22) | (vn << 5) | vd;
		}
		if (sel == 7u) /* VFCVTA (FCVTAS/FCVTAU) */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e21c800u | (fsz << 22) | (vn << 5) | vd;
		if (sel == 8u) /* VFRINTM / P / A / Z / X / I */ {
			static const uint32_t fr[4] = {0x0e219800u, 0x0ea18800u, 0x0ea19800u, 0x2e218800u};
			return (q << 30) | fr[rng_range(r, 4u)] | (fsz << 22) | (vn << 5) | vd;
		}
		if (sel == 9u) /* VFP_MINMAXNM (FMAXNM/FMINNM) */
			return (q << 30) | ((rng_u32(r) & 1u) << 23) | 0x0e20c400u | (fsz << 22) |
				(vm << 16) | (vn << 5) | vd;
		if (sel == 10u) /* VFP_PRECISION (FCVTL/FCVTN) */
			return (q << 30) | 0x0e217800u | ((rng_u32(r) & 1u) << 22) | (vn << 5) | vd;
		/* VFIX_FCVT */
		uint32_t immhb = (fsz ? 64u : 32u) + 1u + rng_range(r, 15u);
		return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0f00e400u | ((rng_u32(r) & 1u) << 11) |
			(immhb << 16) | (vn << 5) | vd;
	}
	case 4: /* Vector by-element: VMUL_ELEM, MLA_ELEM, QDMULH_ELEM, VFMUL_ELEM, VFMLA_ELEM, VFMLS_ELEM */ {
		uint32_t sel = rng_range(r, 6u);
		if (sel < 3u) {
			uint32_t esz = 1u + (rng_u32(r) & 1u); /* H or S */
			static const uint32_t iops[3] = {0x0f008000u, 0x0f000000u, 0x0f00c000u};
			uint32_t sub = (sel == 1u) ? ((rng_u32(r) & 1u) << 14) : ((sel == 2u) ? ((rng_u32(r) & 1u) << 12) : 0u);
			return (q << 30) | iops[sel] | sub | (esz << 22) | ((rng_u32(r) & 1u) << 21) |
				(vm << 16) | ((rng_u32(r) & 1u) << 11) | (vn << 5) | vd;
		}
		uint32_t fsz = q ? (rng_u32(r) & 1u) : 0u;
		static const uint32_t fops[3] = {0x0f809000u, 0x0f801000u, 0x0f805000u};
		return (q << 30) | fops[sel - 3u] | (fsz << 22) | ((rng_u32(r) & 1u) << 21) |
			(vm << 16) | ((rng_u32(r) & 1u) << 11) | (vn << 5) | vd;
	}
	case 5: /* Vector saturating, widening shift, pairwise max/min, REV16, VCLZ, SLI, UADDW, ABAL */ {
		uint32_t esz = rng_range(r, 3u);
		uint32_t sel = rng_range(r, 14u);
		if (sel == 0) /* UMAXP / UMINP / SMAXP / SMINP */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e20a400u |
				((rng_u32(r) & 1u) << 11) | (esz << 22) | (vm << 16) | (vn << 5) | vd;
		if (sel == 1) /* SHLL */
			return (q << 30) | 0x2e213800u | (esz << 22) | (vn << 5) | vd;
		if (sel == 2) /* SSHLL / USHLL */ {
			uint32_t immhb = (8u << esz) + rng_range(r, 8u << esz);
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0f00a400u | (immhb << 16) | (vn << 5) | vd;
		}
		if (sel == 3) /* REV16 */
			return (q << 30) | 0x0e201800u | (vn << 5) | vd;
		if (sel == 4) /* VCLZ / VCLS */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e204800u | (esz << 22) | (vn << 5) | vd;
		if (sel == 5) /* SUQADD / USQADD */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e203800u | (esz << 22) | (vn << 5) | vd;
		if (sel == 6) /* SQABS / SQNEG */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e207800u | (esz << 22) | (vn << 5) | vd;
		if (sel == 7) /* SLI */ {
			uint32_t immhb = (8u << esz) + rng_range(r, 8u << esz);
			return (q << 30) | 0x2f005400u | (immhb << 16) | (vn << 5) | vd;
		}
		if (sel == 8) /* UADDW / SADDW / USUBW / SSUBW */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e201000u |
				((rng_u32(r) & 1u) << 13) | (esz << 22) | (vm << 16) | (vn << 5) | vd;
		if (sel == 9) /* ABAL (SABAL/UABAL) */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e205000u | (esz << 22) |
				(vm << 16) | (vn << 5) | vd;
		if (sel == 10) /* QSHRN */ {
			uint32_t immhb = (8u << esz) + 1u + rng_range(r, (8u << esz) - 1u);
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0f009400u | (immhb << 16) | (vn << 5) | vd;
		}
		if (sel == 11) /* QSHL reg */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e204c00u | (esz << 22) |
				(vm << 16) | (vn << 5) | vd;
		if (sel == 12) /* QSHL_IMM */ {
			uint32_t immhb = (8u << esz) + rng_range(r, 8u << esz);
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0f007400u | (immhb << 16) | (vn << 5) | vd;
		}
		/* INS_ELEMENT Vd.Ts[idx1], Vn.Ts[idx2] */
		uint32_t sh = rng_u32(r) & 3u;
		uint32_t imm5 = 1u << sh;
		return 0x6e000400u | (imm5 << 16) | ((rng_u32(r) & 3u) << (11u + sh)) | (vn << 5) | vd;
	}
	case 6: /* Vector modified immediates: MOVI_BYTE, MOVI_H, MOVI_D, MOVI_MSL, BIC_IMM, BIC_WORD, ORR_IMM, VFIMM_S, VFIMM_D */ {
		uint32_t imm8 = rng_u32(r) & 0xffu;
		uint32_t abc = (imm8 >> 5) & 7u;
		uint32_t defgh = imm8 & 0x1fu;
		uint32_t body = (abc << 16) | (defgh << 5) | vd;
		static const uint32_t imms[9] = {
			0x0f00e400u, /* MOVI_BYTE */
			0x0f008400u, /* MOVI_H */
			0x2f00e400u, /* MOVI_D */
			0x0f00c400u, /* MOVI_MSL */
			0x2f009400u, /* BIC_IMM */
			0x2f001400u, /* BIC_WORD */
			0x0f001400u, /* ORR_IMM */
			0x0f00f400u, /* VFIMM_S */
			0x6f00f400u, /* VFIMM_D (Q=1 only) */
		};
		uint32_t sel = rng_range(r, 9u);
		if (sel == 8u)
			return imms[8] | body;
		return (q << 30) | imms[sel] | body;
	}
	case 7: /* ARMv8.2-v8.6 NEON: DOT, DOT_ELEM, USDOT, USDOT_ELEM, MMLA */ {
		uint32_t sel = rng_range(r, 5u);
		if (sel == 0) /* SDOT / UDOT */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0e809400u | (vm << 16) | (vn << 5) | vd;
		if (sel == 1) /* SDOT / UDOT elem */
			return (q << 30) | ((rng_u32(r) & 1u) << 29) | 0x0f80e000u |
				((rng_u32(r) & 1u) << 21) | (vm << 16) | ((rng_u32(r) & 1u) << 11) | (vn << 5) | vd;
		if (sel == 2) /* USDOT */
			return (q << 30) | 0x0e809c00u | (vm << 16) | (vn << 5) | vd;
		if (sel == 3) /* USDOT / SUDOT elem */
			return (q << 30) | ((rng_u32(r) & 1u) << 23) | 0x0f00f000u |
				((rng_u32(r) & 1u) << 21) | (vm << 16) | ((rng_u32(r) & 1u) << 11) | (vn << 5) | vd;
		/* SMMLA / UMMLA / USMMLA */
		static const uint32_t mops[3] = {0x4e80a400u, 0x6e80a400u, 0x4e80ac00u};
		return mops[rng_range(r, 3u)] | (vm << 16) | (vn << 5) | vd;
	}
	case 8: /* ARMv8.1 RDMA & ARMv8.3 FCMA: SQRDMLAH/SH (+elem), FCADD, FCMLA (+elem) */ {
		uint32_t sel = rng_range(r, 5u);
		if (sel == 0) /* SQRDMLAH / SQRDMLSH */
			return (q << 30) | 0x2e008400u | ((1u + (rng_u32(r) & 1u)) << 22) |
				((rng_u32(r) & 1u) << 11) | (vm << 16) | (vn << 5) | vd;
		if (sel == 1) /* SQRDMLAH_ELEM / SQRDMLSH_ELEM */
			return (q << 30) | 0x2f00d000u | ((1u + (rng_u32(r) & 1u)) << 22) |
				((rng_u32(r) & 1u) << 13) | (vm << 16) | (vn << 5) | vd;
		if (sel == 2) /* FCADD */ {
			uint32_t fsz = q ? (2u + (rng_u32(r) & 1u)) : 2u;
			return (q << 30) | 0x2e00e400u | (fsz << 22) | ((rng_u32(r) & 1u) << 12) |
				(vm << 16) | (vn << 5) | vd;
		}
		if (sel == 3) /* FCMLA */ {
			uint32_t fsz = q ? (2u + (rng_u32(r) & 1u)) : 2u;
			return (q << 30) | 0x2e00c400u | (fsz << 22) | ((rng_u32(r) & 3u) << 11) |
				(vm << 16) | (vn << 5) | vd;
		}
		/* FCMLA_ELEM */
		return (q << 30) | 0x2f801000u | ((rng_u32(r) & 3u) << 13) | (vm << 16) |
			((rng_u32(r) & 1u) << 11) | (vn << 5) | vd;
	}
	case 9: /* ARMv8.6 BF16: BFCVT, BFCVTN/2, BFDOT, BFDOT_ELEM, BFMLAL, BFMLAL_ELEM, BFMMLA */ {
		uint32_t sel = rng_range(r, 7u);
		if (sel == 0)
			return 0x1e634000u | (vn << 5) | vd; /* BFCVT */
		if (sel == 1)
			return (q << 30) | 0x0ea16800u | (vn << 5) | vd; /* BFCVTN/BFCVTN2 */
		if (sel == 2)
			return (q << 30) | 0x2e40fc00u | (vm << 16) | (vn << 5) | vd; /* BFDOT */
		if (sel == 3)
			return (q << 30) | 0x0f40f000u | ((rng_u32(r) & 1u) << 21) | (vm << 16) |
				((rng_u32(r) & 1u) << 11) | (vn << 5) | vd; /* BFDOT_ELEM */
		if (sel == 4)
			return (q << 30) | 0x2ec0fc00u | (vm << 16) | (vn << 5) | vd; /* BFMLAL */
		if (sel == 5)
			return (q << 30) | 0x0fc0f000u | ((rng_u32(r) & 3u) << 20) | (vm << 16) |
				((rng_u32(r) & 1u) << 11) | (vn << 5) | vd; /* BFMLAL_ELEM */
		return 0x6e40ec00u | (vm << 16) | (vn << 5) | vd; /* BFMMLA */
	}
	case 10: /* Crypto: SHA1_3, SHA_2, SHA256_3, SHA3_3 (EOR3/BCAX), RAX1, XAR, PMULL_64 */ {
		uint32_t sel = rng_range(r, 7u);
		if (sel == 0) /* SHA1C/P/M/SU0 */
			return 0x5e000000u | (vm << 16) | ((rng_u32(r) & 3u) << 12) | (vn << 5) | vd;
		if (sel == 1) /* SHA1H / SHA1SU1 / SHA256SU0 */
			return 0x5e280800u | (rng_range(r, 3u) << 12) | (vn << 5) | vd;
		if (sel == 2) /* SHA256H / SHA256H2 / SHA256SU1 */
			return 0x5e004000u | (vm << 16) | (rng_range(r, 3u) << 12) | (vn << 5) | vd;
		if (sel == 3) /* EOR3 / BCAX */
			return 0xce000000u | ((rng_u32(r) & 1u) << 21) | (vm << 16) | (va << 10) | (vn << 5) | vd;
		if (sel == 4) /* RAX1 */
			return 0xce608c00u | (vm << 16) | (vn << 5) | vd;
		if (sel == 5) /* XAR */
			return 0xce800000u | (vm << 16) | ((rng_u32(r) & 63u) << 10) | (vn << 5) | vd;
		return (q << 30) | 0x0ee0e000u | (vm << 16) | (vn << 5) | vd; /* PMULL_64 */
	}
	case 11: /* Atomics ext: CASP, LDXP/STXP, LDAPR, STLUR/LDAPUR/LDAPURS */ {
		uint32_t sel = rng_range(r, 6u);
		uint32_t sz = rng_u32(r) & 3u;
		if (sel == 0) { /* CASP (even reg pair) */
			uint32_t rs = (rng_u32(r) & 7u) << 1;
			uint32_t rt = ((rng_u32(r) & 7u) << 1);
			return ((rng_u32(r) & 1u) << 30) | 0x08207c00u | ((rng_u32(r) & 1u) << 22) |
				(rs << 16) | ((rng_u32(r) & 1u) << 15) | (rn << 5) | rt;
		}
		if (sel == 1) { /* LDXP / LDAXP */
			uint32_t rt = pick_gpr_no_sp(r);
			uint32_t rt2 = (rt + 1u) & 30u;
			if (rt2 == rt)
				rt2 = (rt + 2u) & 30u;
			return 0x887f0000u | ((rng_u32(r) & 1u) << 30) | ((rng_u32(r) & 1u) << 15) |
				(rt2 << 10) | (rn << 5) | rt;
		}
		if (sel == 2) { /* STXP / STLXP */
			uint32_t rt = pick_gpr_no_sp(r);
			uint32_t rt2 = (rt + 1u) & 30u;
			uint32_t rs = 11u;
			return 0x88200000u | ((rng_u32(r) & 1u) << 30) | (rs << 16) |
				((rng_u32(r) & 1u) << 15) | (rt2 << 10) | (rn << 5) | rt;
		}
		if (sel == 3) /* LDAPR (B/H/W/X) */
			return (sz << 30) | 0x38bfc000u | (rn << 5) | gr;
		if (sel == 4) /* STLUR / LDAPUR */
			return (sz << 30) | ((rng_u32(r) & 1u) ? 0x19400000u : 0x19000000u) |
				((rng_u32(r) & 0x3fu) << 12) | (rn << 5) | gr;
		/* LDAPURS (B/H/W) */
		uint32_t ssz = rng_range(r, 3u);
		return (ssz << 30) | 0x19800000u | ((rng_u32(r) & 0x3fu) << 12) | (rn << 5) | gr;
	}
	case 12: /* FLAGM / FLAGM2 / DIT / System IDs / FPCR / FPSR / Cache / Hints / NOP */ {
		uint32_t sel = rng_range(r, 22u);
		switch (sel) {
		case 0: return 0xd503201fu; /* NOP */
		case 1: return 0xd503203fu; /* YIELD (HINT) */
		case 2: return 0xd50330ffu; /* SB */
		case 3: return 0xd500401fu; /* CFINV */
		case 4: return 0xd500405fu; /* AXFLAG */
		case 5: return 0xd500403fu; /* XAFLAG */
		case 6: return 0xba000400u | ((rng_u32(r) & 63u) << 15) | (gr << 5) | (rng_u32(r) & 15u); /* RMIF */
		case 7: return 0x3a00080du | ((rng_u32(r) & 1u) << 14) | (gr << 5); /* SETF8 / SETF16 */
		case 8: return 0xd53b00e0u | gr; /* MRS DCZID_EL0 */
		case 9: return 0xd53b0020u | gr; /* MRS CTR_EL0 */
		case 10: return 0xd53be000u | gr; /* MRS CNTFRQ_EL0 */
		case 11: return 0xd53bd060u | gr; /* MRS TPIDRRO_EL0 */
		case 12: return 0xd5380000u | gr; /* MRS MIDR_EL1 (CPUID) */
		case 13: return 0xd53b4400u | gr; /* MRS FPCR */
		case 14: return 0xd53b4420u | gr; /* MRS FPSR */
		case 15: return 0xd51b4420u | gr; /* MSR FPSR */
		case 16: return 0xd53b42a0u | gr; /* MRS DIT */
		case 17: return 0xd51b42a0u | gr; /* MSR DIT */
		case 18: return 0xd503405fu | ((rng_u32(r) & 1u) << 8); /* MSR DIT, #imm */
		case 19: return 0xd50b7420u | rn; /* DC ZVA, [Rn] */
		case 20: { /* DC CVAU/CVAC/CIVAC / IC IVAU */
			static const uint32_t cmos[4] = {0xd50b7b20u, 0xd50b7a20u, 0xd50b7e20u, 0xd50b7520u};
			return cmos[rng_range(r, 4u)] | rn;
		}
		default: { /* PRFM_REG / PRFUM / PRFM_LITERAL / VLDR_LITERAL */
			uint32_t sub = rng_range(r, 4u);
			if (sub == 0)
				return 0xf8a06800u | (gr << 16) | (rn << 5);
			if (sub == 1)
				return 0xf8800000u | ((rng_u32(r) & 0x1fu) << 12) | (rn << 5);
			if (sub == 2)
				return 0xd8000040u;
			return (rng_range(r, 3u) << 30) | 0x1c000040u | vd; /* VLDR literal S/D/Q */
		}
		}
	}
	case 13: /* Structured LD1_TWO/THREE/FOUR, LD1_LANE, V_UNSCALED, V_INDEXED */ {
		uint32_t load = rng_u32(r) & 1u;
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		uint32_t sel = rng_range(r, 5u);
		if (sel == 0) /* LD1_TWO/THREE/FOUR (multiple structures) */ {
			static const uint32_t opcs[3] = {0xa000u, 0x6000u, 0x2000u};
			return (q << 30) | 0x0c000000u | (load << 22) | opcs[rng_range(r, 3u)] |
				(esz << 10) | (rn << 5) | vd;
		}
		if (sel == 1) /* LD1_LANE / ST1_LANE (byte/half/word/double) */ {
			uint32_t code = rng_range(r, 3u);
			uint32_t idx = (code == 0) ? (rng_u32(r) & 7u) : ((code == 1) ? ((rng_u32(r) & 3u) << 1) : 0u);
			return (q << 30) | 0x0d000000u | (load << 22) | (code << 14) | (idx << 10) |
				(rn << 5) | vd;
		}
		if (sel == 2) /* V_UNSCALED LDUR/STUR B/H/S/D/Q */ {
			uint32_t vsz = rng_u32(r) & 3u;
			uint32_t is_q = (vsz == 0 && (rng_u32(r) & 1u)) ? 1u : 0u;
			return (vsz << 30) | 0x3c000000u | (is_q << 23) | (load << 22) |
				((rng_u32(r) & 0x3fu) << 12) | (rn << 5) | vd;
		}
		/* V_INDEXED LDR/STR Vt, [Xn, Xm] */
		uint32_t vsz = rng_u32(r) & 3u;
		uint32_t is_q = (vsz == 0 && (rng_u32(r) & 1u)) ? 1u : 0u;
		return (vsz << 30) | 0x3c206800u | (is_q << 23) | (load << 22) | (gr << 16) |
			(rn << 5) | vd;
	}
	default:
		/* Cases 14..23: SVE / SVE2 & Table-driven complete helper-form synthesizer! */
		if (kind < 18u)
			return gen_sve(r);
		{
			uint32_t n = fuzz_helper_count();
			uint32_t idx = rng_range(r, n);
			const fuzz_helper_desc *d = &fuzz_all_helpers[idx];
			/* Skip non-deterministic, control-flow, huge-count MOPS, and raw SVE templates. */
			if (d->id == C64_H_READ_RNDR || d->id == C64_H_READ_CNTVCT ||
				d->id == C64_H_BRK || d->id == C64_H_BC_COND ||
				d->id == C64_H_MOPS_CPY || d->id == C64_H_MOPS_SET ||
				d->id == C64_H_WRITE_FPCR || d->id >= C64_H_SVE_INT)
				return gen_sve(r);
			uint32_t free_bits = ~d->mask;
			for (unsigned attempt = 0; attempt < 16u; ++attempt) {
				uint32_t w = d->value | (rng_u32(r) & free_bits);
				if (d->is_mem) {
					/* Bias Rn (bits [9:5]) to a valid seeded base pointer. */
					uint32_t breg = pick_base_reg(r);
					if ((free_bits & (0x1fu << 5)) == (0x1fu << 5))
						w = (w & ~(0x1fu << 5)) | (breg << 5);
					/* Keep small positive offsets where applicable so loads/stores hit valid RAM. */
					if (d->id == C64_H_V_SCALED)
						w &= ~(0xfc0u << 10);
					else if (d->id == C64_H_V_UNSCALED || d->id == C64_H_STLUR ||
							d->id == C64_H_LDAPUR || d->id == C64_H_LDAPURS)
						w &= ~(0x1c0u << 12);
					else if (d->id == C64_H_V_PAIR)
						w &= ~(0x70u << 15);
					else if (d->id == C64_H_LDR_LITERAL || d->id == C64_H_VLDR_LITERAL)
						w = (w & ~(0x7ffffu << 5)) | ((rng_range(r, 6u) + 1u) << 5);
				}
				c64_helper h = {0};
				if (c64_helper_classify(w, &h) && h.id == d->id)
					return w;
			}
			return 0xd503201fu; /* NOP fallback */
		}
	}
}

static inline void generate_exc_case(rng_t *r, fuzz_case *out) {
	/* Synchronous exception, fault, trap, and system-event differential generator:
		0: SVC #imm16 (syscall exit + svc_immediate + origin_pc)
		1: BRK #imm16 (breakpoint trap + origin_pc)
		2: UDF #imm16 / unallocated encoding trap
		3: Write to Read-Only page (FUZZ_RO_ADDR -> C64_FAULT_PERMISSION, Direct-VA SIGSEGV)
		4: Access to unmapped guard page (0x52000 -> C64_FAULT_UNMAPPED, Direct-VA SIGSEGV)
		5: Cross-page straddling fault (RW->unmapped or RO->unmapped with LDP/STP/LDR Q/ST1)
		6: Execute fault (BR/BLR into NX data page or unmapped page)
		7: Bounded MOPS (CPYFP/SETP) + BC.cond + FPCR rounding mode switching */
	unsigned idx = 0;
	uint32_t kind = rng_range(r, 8u);
	uint32_t rn = 12u; /* X12 seeded by init_guest_state; override with MOVZ/MOVK below */

	/* Prefix: 2..5 live instructions mutating GPRs/VRs/flags/memory before the event. */
	unsigned pre = 2u + rng_range(r, 4u);
	for (unsigned k = 0; k < pre; ++k) {
		uint32_t w = (rng_u32(r) & 1u) ? gen_ext_neon_fp(r) : gen_scalar_alu(r);
		if ((w & 31u) == rn)
			w = (w & ~31u) | 6u;
		out->insns[idx++] = w;
	}

	if (kind == 0) {
		/* SVC #imm16 */
		uint32_t imm16 = (rng_u32(r) & 1u) ? 0u : (rng_u32(r) & 0xffffu);
		out->insns[idx++] = 0xd4000001u | (imm16 << 5);
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 1) {
		/* BRK #imm16 */
		uint32_t imm16 = rng_u32(r) & 0xffffu;
		out->insns[idx++] = 0xd4200000u | (imm16 << 5);
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 2) {
		/* UDF #imm16 or unallocated encodings */
		static const uint32_t undefs[4] = {0x00000000u, 0x0000beefu, 0xffffffffu, 0x1e7fffffu};
		out->insns[idx++] = undefs[rng_range(r, 4u)];
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 3) {
		/* Write to Read-Only page FUZZ_RO_ADDR (0x54000) via scalar/LSE/NEON/ZVA/MOPS/SVE */
		uint32_t off = (rng_u32(r) & 0x3fu) << 4;
		out->insns[idx++] = 0xd2800000u | (((FUZZ_RO_ADDR + off) & 0xffffu) << 5) | rn;
		out->insns[idx++] = 0xf2a00000u | ((((FUZZ_RO_ADDR + off) >> 16) & 0xffffu) << 5) | rn;
		uint32_t sub = rng_range(r, 7u);
		if (sub == 0)
			out->insns[idx++] = 0xf9000000u | (rn << 5) | 1u; /* STR X1, [X12] */
		else if (sub == 1)
			out->insns[idx++] = 0xa9000801u | (rn << 5); /* STP X1, X2, [X12] */
		else if (sub == 2)
			out->insns[idx++] = 0xf8e10002u | (rn << 5); /* LDADDAL X1, X2, [X12] */
		else if (sub == 3)
			out->insns[idx++] = 0x3d800000u | (rn << 5) | 1u; /* STR Q1, [X12] */
		else if (sub == 4)
			out->insns[idx++] = 0x4c000000u | (rn << 5) | 1u; /* ST4 {V1..V4}, [X12] */
		else if (sub == 5)
			out->insns[idx++] = 0xd50b7420u | rn; /* DC ZVA, [X12] */
		else {
			out->insns[idx++] = 0x2598e3e0u; /* PTRUE P0.S, ALL */
			out->insns[idx++] = 0xe500e000u | (rn << 5) | 1u; /* ST1W {Z1.S}, P0, [X12] */
		}
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 4) {
		/* Unmapped guard page (0x52000) read or write */
		uint32_t off = rng_u32(r) & 0x3f8u;
		uint32_t addr = FUZZ_DATA_ADDR + FUZZ_DATA_SIZE + off;
		out->insns[idx++] = 0xd2800000u | ((addr & 0xffffu) << 5) | rn;
		out->insns[idx++] = 0xf2a00000u | (((addr >> 16) & 0xffffu) << 5) | rn;
		uint32_t load = rng_u32(r) & 1u;
		uint32_t sub = rng_range(r, 4u);
		if (sub == 0)
			out->insns[idx++] = 0xf9000000u | (load << 22) | (rn << 5) | 1u;
		else if (sub == 1)
			out->insns[idx++] = 0x3d800000u | (load << 22) | (rn << 5) | 1u; /* LDR/STR Q */
		else if (sub == 2)
			out->insns[idx++] = 0xf8e10002u | (rn << 5); /* LDADDAL */
		else {
			out->insns[idx++] = 0x2598e3e0u; /* PTRUE P0.S */
			out->insns[idx++] = (load ? 0xa500a000u : 0xe500e000u) | (rn << 5) | 1u;
		}
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 5) {
		/* Cross-page straddling fault: 16B/32B access straddling RW->unmapped or RO->unmapped. */
		bool ro = (rng_u32(r) & 1u) != 0;
		uint32_t edge = (ro ? (FUZZ_RO_ADDR + FUZZ_RO_SIZE) : (FUZZ_DATA_ADDR + FUZZ_DATA_SIZE)) -
			(1u + rng_range(r, 15u));
		out->insns[idx++] = 0xd2800000u | ((edge & 0xffffu) << 5) | rn;
		out->insns[idx++] = 0xf2a00000u | (((edge >> 16) & 0xffffu) << 5) | rn;
		uint32_t load = rng_u32(r) & 1u;
		uint32_t sub = rng_range(r, 4u);
		if (sub == 0) /* LDP/STP post-index (tests writeback rollback on fault!) */
			out->insns[idx++] = 0xa8820801u | (load << 22) | (rn << 5);
		else if (sub == 1) /* LDR/STR Q unaligned straddling */
			out->insns[idx++] = 0x3d800000u | (load << 22) | (rn << 5) | 1u;
		else if (sub == 2) /* LD1/ST1 16B post-index */
			out->insns[idx++] = 0x4c9f7000u | (load << 22) | (rn << 5) | 1u;
		else /* LDR/STR X unaligned straddling */
			out->insns[idx++] = 0xf9000000u | (load << 22) | (rn << 5) | 1u;
		out->insns[idx++] = gen_scalar_alu(r);
	} else if (kind == 6) {
		/* NX execute fault: branch into RW data page or unmapped page */
		uint32_t target = (rng_u32(r) & 1u) ? (FUZZ_DATA_ADDR + 0x100u)
											: (FUZZ_DATA_ADDR + FUZZ_DATA_SIZE + 0x100u);
		out->insns[idx++] = 0xd2800000u | ((target & 0xffffu) << 5) | rn;
		out->insns[idx++] = 0xf2a00000u | (((target >> 16) & 0xffffu) << 5) | rn;
		out->insns[idx++] = (rng_u32(r) & 1u) ? (0xd61f0000u | (rn << 5)) : (0xd63f0000u | (rn << 5));
	} else {
		/* Bounded MOPS (CPYFP/SETP) + BC.cond + FPCR rounding mode test */
		uint32_t sub = rng_range(r, 3u);
		if (sub == 0) {
			/* MOPS SETP/SETM/SETE or CPYFP/CPYFM/CPYFE with bounded size 0..96 */
			uint32_t len = rng_range(r, 97u);
			bool fault_edge = (rng_u32(r) & 3u) == 0;
			uint32_t dst = fault_edge ? (FUZZ_RO_ADDR + 0x10u) : (FUZZ_DATA_ADDR + 0x200u);
			uint32_t src = FUZZ_DATA_ADDR + 0x180u;
			out->insns[idx++] = 0xd2800000u | ((dst & 0xffffu) << 5) | 1u;
			out->insns[idx++] = 0xf2a00000u | (((dst >> 16) & 0xffffu) << 5) | 1u;
			out->insns[idx++] = 0xd2800000u | ((src & 0xffffu) << 5) | 2u;
			out->insns[idx++] = 0xf2a00000u | (((src >> 16) & 0xffffu) << 5) | 2u;
			out->insns[idx++] = 0xd2800000u | (len << 5) | 3u; /* X3 = len */
			if (rng_u32(r) & 1u) {
				out->insns[idx++] = 0x19c20461u; /* SETP [X1]!, X3!, X2 */
				out->insns[idx++] = 0x19c24461u; /* SETM [X1]!, X3!, X2 */
				out->insns[idx++] = 0x19c28461u; /* SETE [X1]!, X3!, X2 */
			} else {
				out->insns[idx++] = 0x19020461u; /* CPYFP [X1]!, [X2]!, X3! */
				out->insns[idx++] = 0x19420461u; /* CPYFM [X1]!, [X2]!, X3! */
				out->insns[idx++] = 0x19820461u; /* CPYFE [X1]!, [X2]!, X3! */
			}
		} else if (sub == 1) {
			/* BC.cond (HBC) forward branch */
			out->insns[idx++] = 0x54000050u | (rng_u32(r) & 15u); /* BC.cond +2 */
			out->insns[idx++] = gen_scalar_alu(r);
			out->insns[idx++] = gen_ext_neon_fp(r);
		} else {
			/* FPCR rounding mode switch (RNE=0, RP=1, RM=2, RZ=3) + scalar/NEON FP ops */
			uint32_t rmode = rng_u32(r) & 3u;
			uint32_t fz = rng_u32(r) & 1u;
			uint32_t fpcr_hi = (fz << 8) | (rmode << 6); /* bits [24:22] -> hw=1 */
			out->insns[idx++] = 0xd2a00000u | (fpcr_hi << 5) | 1u; /* MOVZ X1, #fpcr_hi, LSL #16 */
			out->insns[idx++] = 0xd51b4401u; /* MSR FPCR, X1 */
			out->insns[idx++] = gen_ext_neon_fp(r);
			out->insns[idx++] = gen_ext_neon_fp(r);
			out->insns[idx++] = 0xd51b441fu; /* MSR FPCR, XZR (restore default) */
		}
	}
	out->insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
	out->ninsns = idx;
}

static inline void generate_irq_case(rng_t *r, fuzz_case *out) {
	/* Long-running deterministic multi-block loop (no faults, no infinite loops)
		designed to be preempted mid-flight by asynchronous SIGUSR1 -> c64_signal_interrupt(). */
	memset(out, 0, sizeof(*out));
	out->magic = FUZZ_REPRO_MAGIC;
	static const uint32_t va_modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
	out->va_mode = va_modes[rng_range(r, 3u)];
	out->state_seed = rng_next(r);

	unsigned idx = 0;
	/* Protect X0 (safe RW base), X7 (loop counter), X31 (SP). */
	uint32_t cnt = 24u + rng_range(r, 40u);
	out->insns[idx++] = 0xd2800000u | ((FUZZ_DATA_ADDR & 0xffffu) << 5) | 0u;
	out->insns[idx++] = 0xf2a00000u | (((FUZZ_DATA_ADDR >> 16) & 0xffffu) << 5) | 0u;
	out->insns[idx++] = 0xd2800007u | (cnt << 5); /* MOV X7, #cnt */
	out->insns[idx++] = 0x2598e3e0u; /* PTRUE P0.S, ALL */
	unsigned loop = idx;
	for (unsigned k = 0; k < 10u; ++k) {
		uint32_t pick = rng_range(r, 10u);
		uint32_t w;
		if (pick < 3u)
			w = gen_scalar_alu(r);
		else if (pick < 6u) {
			w = gen_ext_neon_fp(r);
			c64_helper h = {0};
			if (c64_helper_classify(w, &h) &&
				(h.count || (h.effects.read_state & C64_H_MEM) ||
				(h.effects.write_state & C64_H_MEM) || h.id >= C64_H_SVE_LOAD32 ||
				h.id == C64_H_WRITE_FPCR))
				w = gen_scalar_alu(r);
		} else if (pick < 8u) {
			/* Bounded [X0, #imm] 64-bit or 128-bit load/store inside FUZZ_DATA_ADDR */
			uint32_t load = rng_u32(r) & 1u;
			uint32_t imm = rng_u32(r) & 0x3fu;
			if (rng_u32(r) & 1u)
				w = 0xf9000000u | (load << 22) | (imm << 10) | (1u + rng_range(r, 5u));
			else
				w = 0x3d800000u | (load << 22) | ((imm & 0x1fu) << 10) | (rng_u32(r) & 7u);
		} else {
			/* Safe LSE atomic on [X0] */
			w = 0xf8e10002u; /* LDADDAL X1, X2, [X0] */
		}
		if ((w & 31u) == 0u || (w & 31u) == 7u || (w & 31u) == 31u)
			w = (w & ~31u) | 6u;
		out->insns[idx++] = w;
		/* Insert an internal conditional branch mid-loop to exercise multi-block chaining. */
		if (k == 4u)
			out->insns[idx++] = 0x54000040u | (rng_u32(r) & 15u); /* B.cond +2 */
	}
	out->insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
	int32_t rel = (int32_t)loop - (int32_t)idx;
	out->insns[idx++] = 0x54000001u | (((uint32_t)rel & 0x7ffffu) << 5); /* B.NE loop */
	out->insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
	out->ninsns = idx;
}

#endif
