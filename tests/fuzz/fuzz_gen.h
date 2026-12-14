#ifndef CRAFT64_TESTS_FUZZ_GEN_H
#define CRAFT64_TESTS_FUZZ_GEN_H

#include "isa/aarch64/decode/helpers.h"
#include "craft64/engine.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
	FUZZ_CODE_ADDR = 0x40000u,
	FUZZ_DATA_ADDR = 0x50000u,
	FUZZ_DATA_PAGES = 2u,
	FUZZ_DATA_SIZE = FUZZ_DATA_PAGES * C64_PAGE_SIZE,
	FUZZ_RO_ADDR = 0x54000u,
	FUZZ_RO_SIZE = C64_PAGE_SIZE,
	FUZZ_MAX_INSNS = 64u,
	FUZZ_BUDGET = 512u,
	FUZZ_RESET_INTERVAL = 512u,
	FUZZ_MAX_CRASHES = 256u,
	FUZZ_REPRO_MAGIC = 0x465A3635u
};

typedef enum {
	MODE_MIXED = 0,
	MODE_SCALAR = 1,
	MODE_VECTOR = 2,
	MODE_MEM = 3,
	MODE_ELF = 4,
	MODE_CFG = 5,
	MODE_MT = 6,
	MODE_EXC = 7,
	MODE_IRQ = 8,
	MODE_SVE = 9
} fuzz_mode;

typedef struct {
	uint32_t magic;
	uint32_t va_mode;
	uint32_t ninsns;
	uint32_t reserved;
	uint64_t state_seed;
	uint32_t insns[FUZZ_MAX_INSNS];
} fuzz_case;

typedef struct {
	uint64_t s;
} rng_t;

static inline uint64_t rng_next(rng_t *r) {
	uint64_t z = (r->s += UINT64_C(0x9e3779b97f4a7c15));
	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

static inline uint32_t rng_u32(rng_t *r) {
	return (uint32_t)rng_next(r);
}

static inline unsigned rng_range(rng_t *r, unsigned n) {
	return n ? (unsigned)(rng_next(r) % n) : 0u;
}

static inline uint32_t pick_reg(rng_t *r) {
	/* Bias toward small register indices to maximize data dependencies & regalloc pressure. */
	static const uint32_t hot[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 19, 20, 29, 30, 31};
	return (rng_u32(r) & 3u) ? hot[rng_range(r, 16u)] : (rng_u32(r) & 31u);
}

static inline uint32_t pick_gpr_no_sp(rng_t *r) {
	uint32_t reg = pick_reg(r);
	return reg == 31u ? 6u : reg;
}

static inline uint32_t pick_base_reg(rng_t *r) {
	/* Registers 0, 4, 8, 12, 16, 20, 31(SP) are seeded with valid data pointers. */
	static const uint32_t bases[] = {0, 4, 8, 12, 16, 20, 31};
	return bases[rng_range(r, 7u)];
}

static inline uint32_t sanitize_random_word(uint32_t w) {
	/* Exclude non-deterministic RNDR/CNTVCT and unbounded random MOPS. */
	c64_helper rh = {0};
	if (c64_helper_classify(w, &rh) &&
		(rh.id == C64_H_READ_RNDR || rh.id == C64_H_READ_CNTVCT ||
		rh.id == C64_H_MOPS_CPY || rh.id == C64_H_MOPS_SET))
		return UINT32_C(0xd503201f); /* NOP */
	return w;
}

static inline uint32_t gen_scalar_alu(rng_t *r) {
	uint32_t sf = rng_u32(r) & 1u;
	uint32_t rd = pick_reg(r), rn = pick_reg(r), rm = pick_reg(r), ra = pick_reg(r);
	uint32_t imm12 = rng_u32(r) & 0xfffu;
	uint32_t sh = rng_u32(r) & 1u;
	uint32_t kind = rng_range(r, 20u);
	switch (kind) {
	case 0: /* ADD/ADDS/SUB/SUBS imm */
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x11000000u | (sh << 22) |
			(imm12 << 10) | (rn << 5) | rd;
	case 1: /* ADD/ADDS/SUB/SUBS shifted reg */
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x0b000000u |
			((rng_range(r, 3u)) << 22) | (rm << 16) |
			((rng_u32(r) & (sf ? 63u : 31u)) << 10) | (rn << 5) | rd;
	case 2: /* ADD/ADDS/SUB/SUBS extended reg */
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x0b200000u | (rm << 16) |
			((rng_u32(r) & 7u) << 13) | ((rng_range(r, 5u)) << 10) | (rn << 5) | rd;
	case 3: /* AND/ORR/EOR/ANDS shifted reg */
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x0a000000u |
			((rng_u32(r) & 3u) << 22) | ((rng_u32(r) & 1u) << 21) | (rm << 16) |
			((rng_u32(r) & (sf ? 63u : 31u)) << 10) | (rn << 5) | rd;
	case 4: /* AND/ORR/EOR/ANDS logical immediate (valid N:immr:imms) */ {
		uint32_t nbit = sf ? (rng_u32(r) & 1u) : 0u;
		uint32_t imms = nbit ? (rng_range(r, 62u) + 1u) : (rng_range(r, 30u) + 1u);
		uint32_t immr = rng_u32(r) & (nbit ? 63u : 31u);
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x12000000u | (nbit << 22) |
			(immr << 16) | (imms << 10) | (rn << 5) | rd;
	}
	case 5: /* LSLV/LSRV/ASRV/RORV */
		return (sf << 31) | 0x1ac02000u | (rm << 16) | ((rng_u32(r) & 3u) << 10) | (rn << 5) | rd;
	case 6: /* SBFM/BFM/UBFM */
		return (sf << 31) | ((rng_range(r, 3u)) << 29) | 0x13000000u | (sf << 22) |
			((rng_u32(r) & (sf ? 63u : 31u)) << 16) |
			((rng_u32(r) & (sf ? 63u : 31u)) << 10) | (rn << 5) | rd;
	case 7: /* EXTR */
		return (sf << 31) | 0x13800000u | (sf << 22) | (rm << 16) |
			((rng_u32(r) & (sf ? 63u : 31u)) << 10) | (rn << 5) | rd;
	case 8: /* MADD/MSUB */
		return (sf << 31) | 0x1b000000u | (rm << 16) | ((rng_u32(r) & 1u) << 15) | (ra << 10) |
			(rn << 5) | rd;
	case 9: /* UDIV/SDIV */
		return (sf << 31) | 0x1ac00800u | (rm << 16) | ((rng_u32(r) & 1u) << 10) | (rn << 5) | rd;
	case 10: /* CSEL/CSINC/CSINV/CSNEG */
		return (sf << 31) | ((rng_u32(r) & 1u) << 30) | 0x1a800000u | (rm << 16) |
			((rng_u32(r) & 15u) << 12) | ((rng_u32(r) & 1u) << 10) | (rn << 5) | rd;
	case 11: /* CCMP/CCMN reg */
		return (sf << 31) | ((rng_u32(r) & 1u) << 30) | 0x3a400000u | (rm << 16) |
			((rng_u32(r) & 15u) << 12) | (rn << 5) | (rng_u32(r) & 15u);
	case 12: /* CCMP/CCMN imm */
		return (sf << 31) | ((rng_u32(r) & 1u) << 30) | 0x3a400800u | ((rng_u32(r) & 31u) << 16) |
			((rng_u32(r) & 15u) << 12) | (rn << 5) | (rng_u32(r) & 15u);
	case 13: /* MOVN/MOVZ/MOVK */ {
		static const uint32_t opc[3] = {0u, 2u, 3u};
		uint32_t hw = rng_u32(r) & (sf ? 3u : 1u);
		return (sf << 31) | (opc[rng_range(r, 3u)] << 29) | 0x12800000u | (hw << 21) |
			((rng_u32(r) & 0xffffu) << 5) | rd;
	}
	case 14: /* RBIT/REV16/REV32/REV/CLZ/CLS */ {
		uint32_t op = rng_range(r, sf ? 6u : 5u);
		if (!sf && op == 3u)
			op = 2u;
		return (sf << 31) | 0x5ac00000u | (op << 10) | (rn << 5) | rd;
	}
	case 15: /* ADC/ADCS/SBC/SBCS */
		return (sf << 31) | ((rng_u32(r) & 3u) << 29) | 0x1a000000u | (rm << 16) | (rn << 5) | rd;
	case 16: /* SMADDL/SMSUBL/UMADDL/UMSUBL/SMULH/UMULH */ {
		static const uint32_t tmpl[4] = {0x9b200000u, 0x9ba00000u, 0x9b407c00u, 0x9bc07c00u};
		uint32_t idx = rng_range(r, 4u);
		uint32_t base = tmpl[idx] | (rm << 16) | (rn << 5) | rd;
		if (idx < 2u)
			base |= (ra << 10) | ((rng_u32(r) & 1u) << 15);
		return base;
	}
	case 17: /* ADR/ADRP */
		return ((rng_u32(r) & 1u) << 31) | 0x10000000u | ((rng_u32(r) & 3u) << 29) |
			((rng_u32(r) & 0x3ffu) << 5) | rd;
	case 18: /* CRC32B/H/W/X & CRC32CB/H/W/X */ {
		uint32_t sz = rng_u32(r) & 3u;
		uint32_t c = rng_u32(r) & 1u;
		uint32_t csf = (sz == 3u) ? 1u : 0u;
		return (csf << 31) | 0x1ac04000u | (rm << 16) | (c << 12) | (sz << 10) | (rn << 5) | rd;
	}
	default: /* MRS/MSR NZCV or TPIDR_EL0 */ {
		uint32_t sel = rng_range(r, 4u);
		if (sel == 0)
			return 0xd53b4200u | rd; /* MRS Xt, NZCV */
		if (sel == 1)
			return 0xd51b4200u | rd; /* MSR NZCV, Xt */
		if (sel == 2)
			return 0xd53bd040u | rd; /* MRS Xt, TPIDR_EL0 */
		return 0xd51bd040u | rd; /* MSR TPIDR_EL0, Xt */
	}
	}
}

static inline uint32_t gen_memory(rng_t *r) {
	uint32_t rt = pick_reg(r), rt2 = pick_reg(r);
	uint32_t rn = pick_base_reg(r);
	uint32_t sz = rng_u32(r) & 3u;
	uint32_t load = rng_u32(r) & 1u;
	uint32_t kind = rng_range(r, 12u);
	switch (kind) {
	case 0: /* Scaled unsigned offset LDR/STR + signed LDRSB/LDRSH/LDRSW */ {
		uint32_t opc = load ? (sz < 3u && (rng_u32(r) & 1u) ? (2u + (rng_u32(r) & 1u)) : 1u) : 0u;
		if (sz == 2u && opc == 3u)
			opc = 2u; /* LDRSW only has opc=2 */
		return (sz << 30) | 0x39000000u | (opc << 22) | ((rng_u32(r) & 0x3fu) << 10) |
			(rn << 5) | rt;
	}
	case 1: /* Signed unscaled LDUR/STUR + LDURSB/LDURSH/LDURSW */ {
		uint32_t opc = load ? (sz < 3u && (rng_u32(r) & 1u) ? 2u : 1u) : 0u;
		return (sz << 30) | 0x38000000u | (opc << 22) | ((rng_u32(r) & 0x7fu) << 12) |
			(rn << 5) | rt;
	}
	case 2: /* Pre/Post index LDR/STR */
		if (rn == rt && load)
			rt = (rt + 1u) & 31u;
		return (sz << 30) | 0x38000400u | (load << 22) | ((rng_u32(r) & 0x1fu) << 12) |
			((rng_u32(r) & 1u) << 11) | (rn << 5) | rt;
	case 3: /* Register-offset LDR/STR (UXTW/LSL/SXTW/SXTX, scaled/unscaled) */ {
		static const uint32_t opts[4] = {2u, 3u, 6u, 7u};
		uint32_t rm = pick_gpr_no_sp(r);
		return (sz << 30) | 0x38200800u | (load << 22) | (rm << 16) |
			(opts[rng_range(r, 4u)] << 13) | ((rng_u32(r) & 1u) << 12) | (rn << 5) | rt;
	}
	case 4: /* LDP/STP 64-bit, 32-bit, or LDPSW (signed/pre/post) */ {
		static const uint32_t modes[3] = {0x29000000u, 0x29800000u, 0x28800000u};
		uint32_t m = rng_range(r, 3u);
		uint32_t opc = (load && (rng_u32(r) & 3u) == 0) ? 1u : ((rng_u32(r) & 1u) << 1);
		if (load && rt == rt2)
			rt2 = (rt2 + 1u) & 31u;
		if (m != 0 && load && (rt == rn || rt2 == rn))
			rn = 31u;
		return (opc << 30) | modes[m] | (load << 22) | ((rng_u32(r) & 0xfu) << 15) |
			(rt2 << 10) | (rn << 5) | rt;
	}
	case 5: /* LDNP / STNP */ {
		uint32_t sf = rng_u32(r) & 1u;
		if (load && rt == rt2)
			rt2 = (rt2 + 1u) & 31u;
		return (sf << 31) | 0x28000000u | (load << 22) | ((rng_u32(r) & 0xfu) << 15) |
			(rt2 << 10) | (rn << 5) | rt;
	}
	case 6: /* LDAR / STLR (B/H/W/X) */
		return (sz << 30) | 0x089ffc00u | (load << 22) | (rn << 5) | rt;
	case 7: /* LDXR / STXR / LDAXR / STLXR (B/H/W/X) */ {
		uint32_t o0 = rng_u32(r) & 1u;
		if (load)
			return (sz << 30) | 0x085f7c00u | (o0 << 15) | (rn << 5) | rt;
		uint32_t rs = pick_gpr_no_sp(r);
		if (rs == rn || rs == rt)
			rs = 11u;
		return (sz << 30) | 0x08007c00u | (rs << 16) | (o0 << 15) | (rn << 5) | rt;
	}
	case 8: /* LSE LDADD/LDCLR/LDEOR/LDSET/SMAX/SMIN/UMAX/UMIN/SWP (B/H/W/X) */ {
		static const uint32_t ops[9] = {0x0000u, 0x1000u, 0x2000u, 0x3000u, 0x4000u,
			0x5000u, 0x6000u, 0x7000u, 0x8000u};
		uint32_t rs = pick_reg(r);
		return (sz << 30) | 0x38200000u | ((rng_u32(r) & 3u) << 22) | (rs << 16) |
			ops[rng_range(r, 9u)] | (rn << 5) | rt;
	}
	case 9: /* CAS / CASA / CASL / CASAL (B/H/W/X) */ {
		uint32_t rs = pick_reg(r);
		return (sz << 30) | 0x08a07c00u | ((rng_u32(r) & 1u) << 22) |
			((rng_u32(r) & 1u) << 15) | (rs << 16) | (rn << 5) | rt;
	}
	case 10: /* CLREX / DMB / DSB / ISB / PRFM */ {
		static const uint32_t barriers[5] = {
			0xd5033f5fu, /* CLREX */
			0xd5033bbfu, /* DMB ISH */
			0xd5033b9fu, /* DSB ISH */
			0xd5033fdfu, /* ISB */
			0xf9800000u, /* PRFM PLDL1KEEP, [X0] */
		};
		uint32_t sel = rng_range(r, 5u);
		if (sel == 4u)
			return barriers[4] | ((rng_u32(r) & 0x1fu) << 10) | (rn << 5);
		return barriers[sel];
	}
	default: /* LDR literal (32/64/SW) from current code page */ {
		uint32_t opc = rng_range(r, 3u);
		uint32_t imm19 = rng_range(r, 8u);
		return (opc << 30) | 0x18000000u | (imm19 << 5) | rt;
	}
	}
}

static inline uint32_t gen_vector_fp(rng_t *r) {
	uint32_t vd = rng_u32(r) & 7u;
	uint32_t vn = rng_u32(r) & 7u;
	uint32_t vm = rng_u32(r) & 7u;
	uint32_t va = rng_u32(r) & 7u;
	uint32_t q = rng_u32(r) & 1u;
	uint32_t ftype = rng_u32(r) & 1u; /* 0 = f32, 1 = f64 */
	uint32_t kind = rng_range(r, 26u);
	switch (kind) {
	case 0: /* Scalar FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FMAXNM/FMINNM */ {
		static const uint32_t op[8] = {0x2800u, 0x3800u, 0x0800u, 0x1800u,
			0x4800u, 0x5800u, 0x6800u, 0x7800u};
		return 0x1e200000u | (ftype << 22) | (vm << 16) | op[rng_range(r, 8u)] | (vn << 5) | vd;
	}
	case 1: /* Scalar FMOV/FABS/FNEG/FSQRT/FRINTN/FRINTP/FRINTM/FRINTZ/FRINTA/FRINTX/FRINTI */ {
		static const uint32_t op[11] = {0x00u, 0x01u, 0x02u, 0x03u, 0x08u, 0x09u,
			0x0au, 0x0bu, 0x0cu, 0x0eu, 0x0fu};
		return 0x1e204000u | (ftype << 22) | (op[rng_range(r, 11u)] << 15) | (vn << 5) | vd;
	}
	case 2: /* Scalar FCVT (f32<->f64) & FMADD/FMSUB/FNMADD/FNMSUB */
		if (rng_u32(r) & 1u)
			return 0x1e224000u | (ftype << 22) | ((1u - ftype) << 15) | (vn << 5) | vd;
		return 0x1f000000u | (ftype << 22) | ((rng_u32(r) & 1u) << 21) | (vm << 16) |
			((rng_u32(r) & 1u) << 15) | (va << 10) | (vn << 5) | vd;
	case 3: /* Scalar FCMP/FCMP #0/FCCMP/FCSEL */ {
		uint32_t sel = rng_range(r, 4u);
		if (sel == 0)
			return 0x1e202000u | (ftype << 22) | (vm << 16) | (vn << 5);
		if (sel == 1)
			return 0x1e202008u | (ftype << 22) | (vn << 5);
		if (sel == 2)
			return 0x1e200400u | (ftype << 22) | (vm << 16) | ((rng_u32(r) & 15u) << 12) |
				(vn << 5) | (rng_u32(r) & 15u);
		return 0x1e200c00u | (ftype << 22) | (vm << 16) | ((rng_u32(r) & 15u) << 12) |
			(vn << 5) | vd;
	}
	case 4: /* Scalar SCVTF/UCVTF/FCVTZS/FCVTZU/FCVTNS/FCVTPS/FCVTMS/FCVTAS/FMOV gpr<->fp */ {
		uint32_t sf = rng_u32(r) & 1u;
		uint32_t gr = pick_reg(r);
		static const uint32_t ops[8] = {
			0x1e220000u, /* SCVTF */
			0x1e230000u, /* UCVTF */
			0x1e380000u, /* FCVTZS */
			0x1e390000u, /* FCVTZU */
			0x1e200000u, /* FCVTNS */
			0x1e280000u, /* FCVTPS */
			0x1e300000u, /* FCVTMS */
			0x1e240000u, /* FCVTAS */
		};
		uint32_t idx = rng_range(r, 9u);
		if (idx == 8u) {
			/* FMOV Wd/Xd <-> Sn/Dn */
			uint32_t to_fp = rng_u32(r) & 1u;
			uint32_t fsz = sf;
			return (sf << 31) | 0x1e260000u | (fsz << 22) | (to_fp << 16) |
				(to_fp ? ((gr << 5) | vd) : ((vn << 5) | gr));
		}
		return (sf << 31) | ops[idx] | (ftype << 22) |
			(idx < 2u ? ((gr << 5) | vd) : ((vn << 5) | gr));
	}
	case 5: /* Vector ADD/SUB/SQADD/UQADD/SQSUB/UQSUB/UHADD/SHADD/URHADD/SRHADD */ {
		static const uint32_t tmpl[10] = {
			0x0e208400u, /* ADD */
			0x2e208400u, /* SUB */
			0x0e200c00u, /* SQADD */
			0x2e200c00u, /* UQADD */
			0x0e202c00u, /* SQSUB */
			0x2e202c00u, /* UQSUB */
			0x2e200400u, /* UHADD */
			0x0e200400u, /* SHADD */
			0x2e201400u, /* URHADD */
			0x0e201400u, /* SRHADD */
		};
		uint32_t idx = rng_range(r, 10u);
		uint32_t esz = (idx < 6u) ? (q ? (rng_u32(r) & 3u) : rng_range(r, 3u)) : rng_range(r, 3u);
		return (q << 30) | tmpl[idx] | (esz << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 6: /* Vector AND/BIC/ORR/ORN/EOR/BSL/BIT/BIF */ {
		uint32_t u = rng_u32(r) & 1u;
		uint32_t op = rng_u32(r) & 3u;
		return (q << 30) | (u << 29) | 0x0e201c00u | (op << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 7: /* Vector MUL/MLA/MLS/SQDMULH/SQRDMULH */ {
		uint32_t esz = rng_range(r, 3u);
		uint32_t sel = rng_range(r, 5u);
		if (sel == 0)
			return (q << 30) | 0x0e209c00u | (esz << 22) | (vm << 16) | (vn << 5) | vd;
		if (sel < 3u)
			return (q << 30) | ((sel - 1u) << 29) | 0x0e209400u | (esz << 22) | (vm << 16) |
				(vn << 5) | vd;
		uint32_t qsz = 1u + (rng_u32(r) & 1u);
		return (q << 30) | ((sel == 4u ? 1u : 0u) << 29) | 0x0e20b400u | (qsz << 22) |
			(vm << 16) | (vn << 5) | vd;
	}
	case 8: /* Vector SMAX/SMIN/UMAX/UMIN/SABD/UABD/SABA/UABA */ {
		static const uint32_t tmpl[8] = {
			0x0e206400u, /* SMAX */
			0x0e206c00u, /* SMIN */
			0x2e206400u, /* UMAX */
			0x2e206c00u, /* UMIN */
			0x0e207400u, /* SABD */
			0x2e207400u, /* UABD */
			0x0e207c00u, /* SABA */
			0x2e207c00u, /* UABA */
		};
		uint32_t esz = rng_range(r, 3u);
		return (q << 30) | tmpl[rng_range(r, 8u)] | (esz << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 9: /* Vector FADD/FSUB/FMUL/FDIV/FMLA/FMLS/FMAX/FMIN (2S/4S/2D) */ {
		static const uint32_t tmpl[8] = {
			0x0e20d400u, /* FADD */
			0x0ea0d400u, /* FSUB */
			0x2e20dc00u, /* FMUL */
			0x2e20fc00u, /* FDIV */
			0x0e20cc00u, /* FMLA */
			0x0ea0cc00u, /* FMLS */
			0x0e20f400u, /* FMAX */
			0x0ea0f400u, /* FMIN */
		};
		uint32_t fsz = q ? (rng_u32(r) & 1u) : 0u;
		return (q << 30) | tmpl[rng_range(r, 8u)] | (fsz << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 10: /* Vector FABS/FNEG/FSQRT/SCVTF/UCVTF/FCVTZS/FCVTZU/FRINTN */ {
		static const uint32_t tmpl[8] = {
			0x0ea0f800u, /* FABS */
			0x2ea0f800u, /* FNEG */
			0x2ea1f800u, /* FSQRT */
			0x0e21d800u, /* SCVTF */
			0x2e21d800u, /* UCVTF */
			0x0ea1b800u, /* FCVTZS */
			0x2ea1b800u, /* FCVTZU */
			0x0e218800u, /* FRINTN */
		};
		uint32_t fsz = q ? (rng_u32(r) & 1u) : 0u;
		return (q << 30) | tmpl[rng_range(r, 8u)] | (fsz << 22) | (vn << 5) | vd;
	}
	case 11: /* Vector UZP1/TRN1/ZIP1/UZP2/TRN2/ZIP2 */ {
		static const uint32_t ops[6] = {1u, 2u, 3u, 5u, 6u, 7u};
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		uint32_t op = ops[rng_range(r, 6u)];
		return (q << 30) | 0x0e000800u | (esz << 22) | (vm << 16) | (op << 12) | (vn << 5) | vd;
	}
	case 12: /* Vector TBL / TBX (1..4 table regs; bias vd inside table!) */ {
		uint32_t len = rng_u32(r) & 3u;
		uint32_t is_tbx = rng_u32(r) & 1u;
		if ((rng_u32(r) & 1u) == 0)
			vd = (vn + rng_range(r, len + 1u)) & 31u; /* stress rd-in-table aliasing */
		return (q << 30) | 0x0e000000u | (vm << 16) | (len << 13) | (is_tbx << 12) |
			(vn << 5) | vd;
	}
	case 13: /* Vector CMEQ/CMGT/CMGE/CMHI/CMHS/CMTST & FCMEQ/FCMGT/FCMGE */ {
		static const uint32_t tmpl[6] = {0x2e208c00u, 0x0e203400u, 0x0e203c00u,
			0x2e203400u, 0x2e203c00u, 0x0e208c00u};
		if ((rng_u32(r) & 3u) == 0) {
			static const uint32_t ftmpl[3] = {0x0e20e400u, 0x2ea0e400u, 0x2e20e400u};
			uint32_t fsz = q ? (rng_u32(r) & 1u) : 0u;
			return (q << 30) | ftmpl[rng_range(r, 3u)] | (fsz << 22) | (vm << 16) |
				(vn << 5) | vd;
		}
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		return (q << 30) | tmpl[rng_range(r, 6u)] | (esz << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 14: /* Vector EXT */
		return (q << 30) | 0x2e000000u | (vm << 16) | ((rng_u32(r) & (q ? 15u : 7u)) << 11) |
			(vn << 5) | vd;
	case 15: /* Vector shifts: SHL/SSHR/USHR/SRSHR/URSHR/SSRA/USRA/USHL/SSHL */ {
		uint32_t sel = rng_range(r, 9u);
		if (sel >= 7u) {
			uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
			return (q << 30) | ((sel == 7u ? 1u : 0u) << 29) | 0x0e204400u | (esz << 22) |
				(vm << 16) | (vn << 5) | vd;
		}
		static const uint32_t ops[7] = {
			0x0f005400u, /* SHL */
			0x0f000400u, /* SSHR */
			0x2f000400u, /* USHR */
			0x0f002400u, /* SRSHR */
			0x2f002400u, /* URSHR */
			0x0f001400u, /* SSRA */
			0x2f001400u, /* USRA */
		};
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		uint32_t base = 8u << esz; /* immh:immb encoding */
		uint32_t immhb = (sel == 0) ? (base + rng_range(r, base))
									: (base + 1u + rng_range(r, base - 1u));
		if (immhb >= 128u)
			immhb = 64u + (rng_u32(r) & 63u);
		return (q << 30) | ops[sel] | (immhb << 16) | (vn << 5) | vd;
	}
	case 16: /* Vector widen: UMULL/SMULL/UMLAL/SMLAL/UADDL/SADDL/USUBL/SSUBL/UABDL/SABDL */ {
		static const uint32_t tmpl[10] = {
			0x2e20c000u, /* UMULL */
			0x0e20c000u, /* SMULL */
			0x2e208000u, /* UMLAL */
			0x0e208000u, /* SMLAL */
			0x2e200000u, /* UADDL */
			0x0e200000u, /* SADDL */
			0x2e202000u, /* USUBL */
			0x0e202000u, /* SSUBL */
			0x2e207000u, /* UABDL */
			0x0e207000u, /* SABDL */
		};
		uint32_t esz = rng_range(r, 3u);
		return (q << 30) | tmpl[rng_range(r, 10u)] | (esz << 22) | (vm << 16) | (vn << 5) | vd;
	}
	case 17: /* Vector narrow: XTN/SQXTN/UQXTN/SQXTUN/SHRN/RSHRN/ADDHN/SUBHN */ {
		uint32_t sel = rng_range(r, 6u);
		uint32_t esz = rng_range(r, 3u);
		if (sel == 0)
			return (q << 30) | 0x0e212800u | (esz << 22) | (vn << 5) | vd; /* XTN/XTN2 */
		if (sel == 1)
			return (q << 30) | 0x0e214800u | (esz << 22) | (vn << 5) | vd; /* SQXTN */
		if (sel == 2)
			return (q << 30) | 0x2e214800u | (esz << 22) | (vn << 5) | vd; /* UQXTN */
		if (sel == 3)
			return (q << 30) | 0x2e212800u | (esz << 22) | (vn << 5) | vd; /* SQXTUN */
		if (sel == 4) {
			uint32_t immhb = (8u << esz) + rng_range(r, 8u << esz);
			return (q << 30) | 0x0f008400u | (immhb << 16) | (vn << 5) | vd; /* SHRN */
		}
		return (q << 30) | ((rng_u32(r) & 1u) ? 0x0e206000u : 0x0e204000u) |
			(esz << 22) | (vm << 16) | (vn << 5) | vd; /* ADDHN / SUBHN */
	}
	case 18: /* Pairwise & across-vector reductions: ADDP/UADDLP/SADDLP/UADALP/ADDV/UMAXV/UMINV/UADDLV */ {
		uint32_t sel = rng_range(r, 8u);
		uint32_t esz = rng_range(r, 3u);
		if (sel == 0)
			return (q << 30) | 0x0e20bc00u | ((q ? (rng_u32(r) & 3u) : esz) << 22) |
				(vm << 16) | (vn << 5) | vd; /* ADDP */
		if (sel == 1)
			return (q << 30) | 0x2e202800u | (esz << 22) | (vn << 5) | vd; /* UADDLP */
		if (sel == 2)
			return (q << 30) | 0x0e202800u | (esz << 22) | (vn << 5) | vd; /* SADDLP */
		if (sel == 3)
			return (q << 30) | 0x2e206800u | (esz << 22) | (vn << 5) | vd; /* UADALP */
		if (sel == 4) {
			uint32_t rsz = q ? esz : rng_range(r, 2u);
			return (q << 30) | 0x0e31b800u | (rsz << 22) | (vn << 5) | vd; /* ADDV */
		}
		if (sel == 5) {
			uint32_t rsz = q ? esz : rng_range(r, 2u);
			return (q << 30) | 0x2e30a800u | (rsz << 22) | (vn << 5) | vd; /* UMAXV */
		}
		if (sel == 6) {
			uint32_t rsz = q ? esz : rng_range(r, 2u);
			return (q << 30) | 0x2e31a800u | (rsz << 22) | (vn << 5) | vd; /* UMINV */
		}
		uint32_t rsz = q ? esz : rng_range(r, 2u);
		return (q << 30) | 0x2e303800u | (rsz << 22) | (vn << 5) | vd; /* UADDLV */
	}
	case 19: /* Vector LDR/STR Q/D/S/H/B scaled */ {
		uint32_t rn = pick_base_reg(r);
		uint32_t load = rng_u32(r) & 1u;
		uint32_t mode = rng_range(r, 4u);
		if (mode == 0) /* 128-bit Q */
			return 0x3d800000u | (load << 22) | ((rng_u32(r) & 0x1fu) << 10) | (rn << 5) | vd;
		if (mode == 1) /* 64-bit D */
			return 0xfd000000u | (load << 22) | ((rng_u32(r) & 0x3fu) << 10) | (rn << 5) | vd;
		if (mode == 2) /* 32-bit S */
			return 0xbd000000u | (load << 22) | ((rng_u32(r) & 0x3fu) << 10) | (rn << 5) | vd;
		/* 16-bit H */
		return 0x7d000000u | (load << 22) | ((rng_u32(r) & 0x3fu) << 10) | (rn << 5) | vd;
	}
	case 20: /* Vector LDP/STP Q/D/S */ {
		uint32_t rn = pick_base_reg(r);
		uint32_t load = rng_u32(r) & 1u;
		uint32_t opc = rng_range(r, 3u); /* 0=S, 1=D, 2=Q */
		uint32_t vt2 = (vd + 1u) & 7u;
		return (opc << 30) | 0x2d000000u | (load << 22) | ((rng_u32(r) & 0xfu) << 15) |
			(vt2 << 10) | (rn << 5) | vd;
	}
	case 21: /* Vector LD1/ST1/LD1R/LD2/ST2/LD3/ST3/LD4/ST4 */ {
		uint32_t rn = pick_base_reg(r);
		uint32_t load = rng_u32(r) & 1u;
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		uint32_t sel = rng_range(r, 5u);
		if (sel == 0) /* LD1R */
			return (q << 30) | 0x0d40c000u | (esz << 10) | (rn << 5) | vd;
		static const uint32_t opcodes[4] = {0x7000u, 0x8000u, 0x4000u, 0x0000u}; /* LD1..LD4 */
		uint32_t wb = (rng_u32(r) & 1u);
		return (q << 30) | (wb ? 0x0c800000u : 0x0c000000u) | (load << 22) |
			(wb ? (31u << 16) : 0u) | opcodes[sel - 1u] | (esz << 10) | (rn << 5) | vd;
	}
	case 22: /* DUP general/elem, INS general/elem, UMOV/SMOV */ {
		uint32_t gr = pick_gpr_no_sp(r);
		uint32_t sel = rng_range(r, 4u);
		uint32_t imm5 = 1u << (rng_u32(r) & (q ? 3u : 2u));
		if (sel == 0) /* DUP Vd, Rn */
			return (q << 30) | 0x0e000c00u | (imm5 << 16) | (gr << 5) | vd;
		if (sel == 1) /* DUP Vd, Vn[idx] */
			return (q << 30) | 0x0e000400u | (imm5 << 16) | (vn << 5) | vd;
		if (sel == 2) /* INS Vd[idx], Rn */
			return 0x4e001c00u | (imm5 << 16) | (gr << 5) | vd;
		/* UMOV Wd/Xd, Vn[idx] */
		uint32_t mq = (imm5 == 8u) ? 1u : 0u;
		return (mq << 30) | 0x0e003c00u | (imm5 << 16) | (vn << 5) | gr;
	}
	case 23: /* Vector MOVI / MVNI */ {
		uint32_t op = rng_u32(r) & 1u;
		uint32_t imm8 = rng_u32(r) & 0xffu;
		uint32_t abc = (imm8 >> 5) & 7u;
		uint32_t defgh = imm8 & 0x1fu;
		uint32_t cmode = (rng_u32(r) & 3u) << 1; /* 32-bit shifted imm */
		return (q << 30) | (op << 29) | 0x0f000400u | (abc << 16) | (cmode << 12) |
			(defgh << 5) | vd;
	}
	case 24: /* Crypto: AESE/AESD/AESMC/AESIMC/PMULL */ {
		static const uint32_t cops[5] = {
			0x4e284800u, /* AESE */
			0x4e285800u, /* AESD */
			0x4e286800u, /* AESMC */
			0x4e287800u, /* AESIMC */
			0x0e20e000u, /* PMULL */
		};
		uint32_t sel = rng_range(r, 5u);
		if (sel == 4u)
			return (q << 30) | cops[4] | (vm << 16) | (vn << 5) | vd;
		return cops[sel] | (vn << 5) | vd;
	}
	default: /* Vector CNT / RBIT / REV16 / REV32 / REV64 / ABS / NEG / CLS / CLZ / NOT */ {
		uint32_t sel = rng_range(r, 7u);
		uint32_t esz = q ? (rng_u32(r) & 3u) : rng_range(r, 3u);
		if (sel == 0)
			return (q << 30) | 0x0e205800u | (vn << 5) | vd; /* CNT */
		if (sel == 1)
			return (q << 30) | 0x2e605800u | (vn << 5) | vd; /* RBIT */
		if (sel == 2)
			return (q << 30) | 0x2e200800u | ((rng_range(r, 2u)) << 22) | (vn << 5) | vd; /* REV32 */
		if (sel == 3)
			return (q << 30) | 0x0e200800u | ((rng_range(r, 3u)) << 22) | (vn << 5) | vd; /* REV64 */
		if (sel == 4)
			return (q << 30) | 0x0e20b800u | (esz << 22) | (vn << 5) | vd; /* ABS */
		if (sel == 5)
			return (q << 30) | 0x2e20b800u | (esz << 22) | (vn << 5) | vd; /* NEG */
		return (q << 30) | 0x2e205800u | (vn << 5) | vd; /* NOT */
	}
	}
}

#include "fuzz_gen_ext.h"

static inline uint32_t gen_body_insn(rng_t *r, fuzz_mode mode, uint32_t protect_mask) {
	uint32_t roll = rng_range(r, 100u);
	uint32_t w;
	if (roll >= 96u) {
		w = sanitize_random_word(rng_u32(r));
	} else if (mode == MODE_SCALAR) {
		w = (roll < 75u) ? gen_scalar_alu(r) : gen_memory(r);
	} else if (mode == MODE_VECTOR) {
		w = (roll < 45u) ? gen_vector_fp(r) : (roll < 85u ? gen_ext_neon_fp(r) : gen_scalar_alu(r));
	} else if (mode == MODE_SVE) {
		w = (roll < 70u) ? gen_sve(r) : (roll < 85u ? gen_ext_neon_fp(r) : gen_scalar_alu(r));
	} else if (mode == MODE_MEM) {
		w = (roll < 65u) ? gen_memory(r) : (roll < 85u ? gen_ext_neon_fp(r) : gen_scalar_alu(r));
	} else {
		if (roll < 30u)
			w = gen_scalar_alu(r);
		else if (roll < 54u)
			w = gen_vector_fp(r);
		else if (roll < 78u)
			w = gen_ext_neon_fp(r);
		else if (roll < 84u)
			w = gen_sve(r);
		else
			w = gen_memory(r);
	}
	/* Avoid clobbering protected loop-counter / link / indirect-target GPRs. */
	if (protect_mask && (protect_mask & (UINT32_C(1) << (w & 31u)))) {
		uint32_t safe = 6u;
		while (safe < 28u && (protect_mask & (UINT32_C(1) << safe)))
			++safe;
		w = (w & ~31u) | safe;
	}
	return w;
}

static inline void generate_cfg_case(rng_t *r, fuzz_case *out) {
	/* Multi-basic-block CFG generator: composes diamonds, nested if-then-else,
		bounded loops (SUBS+B.NE & SUB+CBNZ), leaf BL+RET call chains, indirect
		ADR+BR/BLR dispatch, exclusive LDAXR+STLXR retry loops, and jump chains. */
	unsigned idx = 0;
	unsigned max_insns = 18u + rng_range(r, FUZZ_MAX_INSNS - 18u);
	uint32_t pattern = rng_range(r, 6u);

	if (pattern == 0 && idx + 16u < max_insns) {
		/* Pattern 0: Leaf BL + RET callee inlining & return chain. */
		/* Main: setup -> BL callee -> post-ops -> B after_callee -> callee: body + RET */
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, (1u << 30));
		unsigned bl_pos = idx++;
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, (1u << 30));
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, (1u << 30));
		unsigned skip_pos = idx++;
		unsigned callee_pos = idx;
		unsigned callee_len = 2u + rng_range(r, 5u);
		for (unsigned k = 0; k < callee_len && idx + 3u < max_insns; ++k)
			out->insns[idx++] = gen_body_insn(r, MODE_MIXED, (1u << 30));
		out->insns[idx++] = 0xd65f03c0u; /* RET */
		unsigned after_pos = idx;
		out->insns[bl_pos] = 0x94000000u | ((callee_pos - bl_pos) & 0x3ffffffu); /* BL callee */
		out->insns[skip_pos] = 0x14000000u | ((after_pos - skip_pos) & 0x3ffffffu); /* B after */
	} else if (pattern == 1 && idx + 16u < max_insns) {
		/* Pattern 1: Nested if-then-else diamond with flags, CSEL, CCMP, and SIMD. */
		out->insns[idx++] = gen_scalar_alu(r);
		unsigned b1_pos = idx++;
		/* Then branch */
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, 0);
		unsigned b_inner = idx++;
		out->insns[idx++] = gen_body_insn(r, MODE_VECTOR, 0);
		out->insns[idx++] = gen_body_insn(r, MODE_SCALAR, 0);
		unsigned b_join = idx++;
		/* Else branch */
		unsigned else_pos = idx;
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, 0);
		out->insns[idx++] = gen_body_insn(r, MODE_VECTOR, 0);
		unsigned join_pos = idx;
		out->insns[b1_pos] = 0x54000000u | ((else_pos - b1_pos) << 5) | (rng_u32(r) & 15u);
		out->insns[b_inner] = 0x36000000u | ((rng_u32(r) & 1u) << 31) | ((rng_u32(r) & 1u) << 24) |
			((rng_u32(r) & 31u) << 19) | ((b_join - b_inner) << 5) | pick_gpr_no_sp(r); /* TBZ/TBNZ */
		out->insns[b_join] = 0x14000000u | ((join_pos - b_join) & 0x3ffffffu); /* B join */
		out->insns[idx++] = gen_body_insn(r, MODE_SCALAR, 0);
	} else if (pattern == 2 && idx + 14u < max_insns) {
		/* Pattern 2: Bounded countdown loop with internal conditional skip + SIMD/mem. */
		uint32_t cnt = 2u + rng_range(r, 6u);
		out->insns[idx++] = 0xd2800007u | (cnt << 5); /* MOV X7, #cnt */
		unsigned loop_start = idx;
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, 1u << 7);
		unsigned skip_pos = idx++;
		out->insns[idx++] = gen_body_insn(r, MODE_VECTOR, 1u << 7);
		out->insns[idx++] = gen_body_insn(r, MODE_MEM, 1u << 7);
		unsigned skip_tgt = idx;
		out->insns[skip_pos] = 0x54000000u | ((skip_tgt - skip_pos) << 5) | (rng_u32(r) & 15u);
		out->insns[idx++] = gen_body_insn(r, MODE_SCALAR, 1u << 7);
		if (rng_u32(r) & 1u) {
			out->insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
			int32_t rel = (int32_t)loop_start - (int32_t)idx;
			out->insns[idx++] = 0x54000001u | (((uint32_t)rel & 0x7ffffu) << 5); /* B.NE loop */
		} else {
			out->insns[idx++] = 0xd10004e7u; /* SUB X7, X7, #1 */
			int32_t rel = (int32_t)loop_start - (int32_t)idx;
			out->insns[idx++] = 0xb5000007u | (((uint32_t)rel & 0x7ffffu) << 5); /* CBNZ X7, loop */
		}
	} else if (pattern == 3 && idx + 14u < max_insns) {
		/* Pattern 3: Indirect ADR + BR or ADR + BLR dispatch. */
		bool use_blr = (rng_u32(r) & 1u) != 0;
		unsigned adr_pos = idx++;
		out->insns[idx++] = use_blr ? 0xd63f0160u : 0xd61f0160u; /* BLR X11 / BR X11 */
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, (1u << 11) | (1u << 30));
		unsigned skip_pos = idx++;
		unsigned target_pos = idx;
		out->insns[idx++] = gen_body_insn(r, MODE_VECTOR, (1u << 11) | (1u << 30));
		out->insns[idx++] = gen_body_insn(r, MODE_SCALAR, (1u << 11) | (1u << 30));
		if (use_blr)
			out->insns[idx++] = 0xd65f03c0u; /* RET */
		unsigned after_pos = idx;
		int32_t byte_off = (int32_t)((target_pos - adr_pos) * 4u);
		uint32_t immlo = (uint32_t)byte_off & 3u;
		uint32_t immhi = ((uint32_t)byte_off >> 2) & 0x7ffffu;
		out->insns[adr_pos] = 0x1000000bu | (immlo << 29) | (immhi << 5); /* ADR X11, target */
		out->insns[skip_pos] = 0x14000000u | ((after_pos - skip_pos) & 0x3ffffffu); /* B after */
	} else if (pattern == 4 && idx + 12u < max_insns) {
		/* Pattern 4: Bounded exclusive LDAXR + ALU + STLXR retry loop. */
		uint32_t sz = rng_u32(r) & 3u;
		out->insns[idx++] = 0xd2800087u; /* MOV X7, #4 (retry cap) */
		unsigned retry_pos = idx;
		out->insns[idx++] = (sz << 30) | 0x085ffc01u; /* LDAXR X1/W1/H/B, [X0] */
		out->insns[idx++] = 0x91000421u; /* ADD X1, X1, #1 */
		out->insns[idx++] = (sz << 30) | 0x0802fc01u; /* STLXR W2, X1, [X0] */
		out->insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
		out->insns[idx++] = 0x54000040u; /* B.EQ +2 (exit cap) */
		int32_t rel = (int32_t)retry_pos - (int32_t)idx;
		out->insns[idx++] = 0x35000002u | (((uint32_t)rel & 0x7ffffu) << 5); /* CBNZ W2, retry */
	} else {
		/* Pattern 5: Chained basic blocks linked by forward B / CBZ / TBZ / B.cond. */
		unsigned blocks = 3u + rng_range(r, 3u);
		for (unsigned b = 0; b < blocks && idx + 6u < max_insns; ++b) {
			out->insns[idx++] = gen_body_insn(r, MODE_SCALAR, 0);
			out->insns[idx++] = gen_body_insn(r, MODE_VECTOR, 0);
			uint32_t skip = 2u + rng_range(r, 2u);
			if (idx + skip + 1u < max_insns) {
				uint32_t kind = rng_range(r, 4u);
				if (kind == 0)
					out->insns[idx++] = 0x14000000u | (skip & 0x3ffffffu); /* B +skip */
				else if (kind == 1)
					out->insns[idx++] = 0x54000000u | (skip << 5) | (rng_u32(r) & 15u); /* B.cond */
				else if (kind == 2)
					out->insns[idx++] = ((rng_u32(r) & 1u) << 31) | 0x34000000u |
						((rng_u32(r) & 1u) << 24) | (skip << 5) | pick_gpr_no_sp(r); /* CBZ/CBNZ */
				else
					out->insns[idx++] = ((rng_u32(r) & 1u) << 31) | 0x36000000u |
						((rng_u32(r) & 1u) << 24) | ((rng_u32(r) & 31u) << 19) |
						(skip << 5) | pick_gpr_no_sp(r); /* TBZ/TBNZ */
			}
		}
	}

	/* Fill remaining tail with mixed complex instructions + occasional short skips. */
	while (idx + 1u < max_insns) {
		uint32_t roll = rng_range(r, 100u);
		if (roll < 10u && idx + 4u < max_insns) {
			uint32_t skip = 2u + rng_range(r, 3u);
			if (idx + skip < max_insns) {
				out->insns[idx++] = 0x54000000u | (skip << 5) | (rng_u32(r) & 15u);
				continue;
			}
		}
		out->insns[idx++] = gen_body_insn(r, MODE_MIXED, 0);
	}
	out->insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
	out->ninsns = idx;
}

static inline void generate_case(rng_t *r, fuzz_mode mode, fuzz_case *out) {
	memset(out, 0, sizeof(*out));
	out->magic = FUZZ_REPRO_MAGIC;
	static const uint32_t va_modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
	out->va_mode = va_modes[rng_range(r, 3u)];
	out->state_seed = rng_next(r);

	if (mode == MODE_EXC || (mode == MODE_MIXED && (rng_u32(r) & 15u) == 15u)) {
		generate_exc_case(r, out);
		return;
	}
	if (mode == MODE_IRQ) {
		generate_irq_case(r, out);
		return;
	}
	if (mode == MODE_CFG || (mode == MODE_MIXED && (rng_u32(r) & 3u) == 0)) {
		generate_cfg_case(r, out);
		return;
	}

	unsigned n = 2u + rng_range(r, FUZZ_MAX_INSNS - 2u);
	unsigned idx = 0;

	/* Occasionally emit a bounded countdown loop (tests superblock back-edge + pinning). */
	if (mode != MODE_MEM && (rng_u32(r) & 7u) == 0 && n >= 6u) {
		uint32_t cnt = 2u + rng_range(r, 5u);
		out->insns[idx++] = 0xd2800007u | (cnt << 5); /* MOV X7, #cnt */
		unsigned loop_start = idx;
		unsigned body = 2u + rng_range(r, 4u);
		for (unsigned b = 0; b < body && idx + 2u < n; ++b)
			out->insns[idx++] = gen_body_insn(r, mode, 1u << 7);
		out->insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
		int32_t rel = (int32_t)loop_start - (int32_t)idx;
		out->insns[idx++] = 0x54000001u | (((uint32_t)rel & 0x7ffffu) << 5); /* B.NE loop */
	}

	while (idx + 1u < n) {
		uint32_t roll = rng_range(r, 100u);
		if (roll < 8u && idx + 4u < n) {
			uint32_t skip = 2u + rng_range(r, 3u);
			if (idx + skip < n) {
				out->insns[idx++] = 0x54000000u | (skip << 5) | (rng_u32(r) & 15u);
				continue;
			}
		}
		if (roll < 14u && idx + 3u < n) {
			uint32_t skip = 2u + rng_range(r, 2u);
			if (idx + skip < n) {
				uint32_t reg = pick_reg(r);
				uint32_t sf = rng_u32(r) & 1u;
				uint32_t nz = rng_u32(r) & 1u;
				out->insns[idx++] = (sf << 31) | 0x34000000u | (nz << 24) | (skip << 5) | reg;
				continue;
			}
		}
		if (roll < 18u && idx + 3u < n) {
			uint32_t skip = 2u + rng_range(r, 2u);
			if (idx + skip < n) {
				out->insns[idx++] = ((rng_u32(r) & 1u) << 31) | 0x36000000u |
					((rng_u32(r) & 1u) << 24) | ((rng_u32(r) & 31u) << 19) |
					(skip << 5) | pick_gpr_no_sp(r); /* TBZ/TBNZ */
				continue;
			}
		}
		out->insns[idx++] = gen_body_insn(r, mode, 0);
	}
	out->insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
	out->ninsns = idx;
}

#endif
