#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"
#include <stddef.h>

static void read_low64(rv_emitter *e, unsigned q, unsigned dst) {
	if (e->f_reg[q] && (e->f_loaded & rv_v_bit(q)) &&
		((e->f_double | e->f_dirty) & rv_v_bit(q))) {
		/* A scalar S write clears bits 63:32, a clean FLW cache fill
			leaves those bits in the backing guest context. */
		bool dbl = (e->f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, dst, e->f_reg[q], 0));
		if (!dbl)
			rv_extend(e, dst, dst, 32, false);
	} else if (e->q_loaded & rv_v_bit(q)) {
		rv_v_config(e, 8);
		rv_v_op(e, 16, MVV, dst, q, 0); /* vmv.x.s */
	} else {
		rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), rv_v_vec_offset(q)));
	}
}

static void write_low64(rv_emitter *e, unsigned d, unsigned src) {
	unsigned fd = e->f_reg[d];
	e->q_loaded &= ~rv_v_bit(d);
	e->q_dirty &= ~rv_v_bit(d);
	if (fd) {
		rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, fd, src, 0));
		e->f_loaded |= rv_v_bit(d);
		e->f_dirty |= rv_v_bit(d);
		e->f_double |= rv_v_bit(d);
		rv_f_mark_used(e, fd);
	} else {
		int off = rv_v_vec_offset(d);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, off));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
	}
}

static int rv_v_alu_emit_perm_arith(rv_emitter *e, const c64_helper *h, unsigned i,
				unsigned d, unsigned n, unsigned m, unsigned size, uint32_t reserved) {
	(void)i; (void)d; (void)n; (void)m; (void)size; (void)reserved;
	switch (h->id) {
	case C64_H_UZP1:
	case C64_H_UZP2:
		rv_v_unzip(e, h, reserved);
		break;
	case C64_H_ZIP1:
	case C64_H_ZIP2:
	case C64_H_TRN1:
	case C64_H_TRN2:
	case C64_H_REV16:
	case C64_H_REV32:
	case C64_H_REV64:
	case C64_H_EXT:
	case C64_H_TBL:
	case C64_H_TBX:
		rv_v_permute_emit(e, h, reserved);
		break;
	case C64_H_DOT:
	case C64_H_DOT_ELEM:
	case C64_H_USDOT:
	case C64_H_USDOT_ELEM:
	case C64_H_MMLA:
		rv_v_dot_mmla_emit(e, h, reserved);
		break;
	case C64_H_XTN:
	case C64_H_SHRN:
	case C64_H_ADDHN:
	case C64_H_QXTN:
	case C64_H_QSHRN:
		rv_v_narrow_emit(e, h, reserved);
		break;
	case C64_H_UMLAL:
	case C64_H_UMULL:
	case C64_H_SMULL:
	case C64_H_UADDW:
	case C64_H_UADDL:
	case C64_H_SSUBL:
	case C64_H_UABDL:
	case C64_H_ABAL:
		rv_v_widen_emit(e, h, reserved);
		break;
	case C64_H_VMUL_ELEM:
	case C64_H_MLA_ELEM:
	case C64_H_QDMULH:
	case C64_H_QDMULH_ELEM:
		rv_v_elem_int_emit(e, h, reserved);
		break;
	case C64_H_USHL:
	case C64_H_QSHL:
		rv_v_shift_var_emit(e, h, reserved);
		break;
	case C64_H_QSHL_IMM:
		rv_v_qshl_imm_emit(e, h, reserved);
		break;
	case C64_H_SQDMULL:
	case C64_H_SQDMULL_ELEM:
		rv_v_sqdmull_emit(e, h, reserved);
		break;
	case C64_H_VFRINTM:
		rv_v_vfrint_emit(e, h, i, reserved);
		break;
	case C64_H_UADDLP: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		bool acc = (h->word & rv_v_bit(14)) != 0;
		unsigned sh = size * 8u;
		unsigned lo = rv_v_scratch(e, &reserved), hi = rv_v_scratch(e, &reserved);
		rv_v_config(e, 2u * size);
		unsigned rfn = unsign ? 40u : 41u;
		if (sh >= 32u) {
			rv_li(e, R_A0, sh);
			rv_v_op(e, 37, VX, lo, n, R_A0);
			rv_v_op(e, rfn, VX, lo, lo, R_A0);
			rv_v_op(e, rfn, VX, hi, n, R_A0);
		} else {
			rv_v_op(e, 37, VI, lo, n, sh);
			rv_v_op(e, rfn, VI, lo, lo, sh);
			rv_v_op(e, rfn, VI, hi, n, sh);
		}
		if (acc) {
			rv_v_op(e, 0, VV, lo, lo, hi);
			rv_v_op(e, 0, VV, d, d, lo);
		} else {
			rv_v_op(e, 0, VV, d, lo, hi);
		}
		break;
	}
	case C64_H_UADDLV: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		unsigned z = rv_v_scratch(e, &reserved), tmp = rv_v_scratch(e, &reserved);
		rv_v_config(e, 2u * size);
		rv_v_op(e, 23, VI, z, 0, 0);
		if (h->length == 8)
			rv_v_set_word(e, rv_v_m1_half_config(size), 0);
		else
			rv_v_config(e, size);
		rv_v_op(e, unsign ? 48u : 49u, VV, tmp, n, z); /* vwredsumu.vs / vwredsum.vs */
		rv_v_config(e, 2u * size);
		rv_v_op(e, 16, MVV, R_A0, tmp, 0);
		if (2u * size < 8u)
			rv_extend(e, R_A0, R_A0, 16u * size, false);
		rv_v_config(e, 8);
		rv_v_op(e, 23, VI, d, 0, 0);
		rv_v_op(e, 16, MVX, d, 0, R_A0);
		break;
	}
	case C64_H_URSHR: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		unsigned sh = h->shift;
		if (sh == size * 8u) {
			if (unsign) {
				unsigned s = sh - 1u;
				if (s >= 32u) {
					rv_li(e, R_A0, s);
					rv_v_op(e, 40, VX, d, n, R_A0);
				} else {
					rv_v_op(e, 40, VI, d, n, s);
				}
			} else {
				rv_v_op(e, 23, VI, d, 0, 0);
			}
		} else {
			rv_v_set_vxrm(e, 0); /* vxrm = rnu */
			unsigned fn = unsign ? 42u : 43u;  /* vssrl / vssra */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, fn, VX, d, n, R_A0);
			} else {
				rv_v_op(e, fn, VI, d, n, sh);
			}
		}
		break;
	}
	case C64_H_USRA:
	case C64_H_SSRA: {
		bool unsign = h->id == C64_H_USRA;
		bool round = (h->word & rv_v_bit(13)) != 0;
		unsigned sh = h->shift;
		if (sh == size * 8u) {
			if (round && unsign) {
				unsigned t = rv_v_scratch(e, &reserved), s = sh - 1u;
				if (s >= 32u) {
					rv_li(e, R_A0, s);
					rv_v_op(e, 40, VX, t, n, R_A0);
				} else {
					rv_v_op(e, 40, VI, t, n, s);
				}
				rv_v_op(e, 0, VV, d, d, t);
			} else if (!round && !unsign) {
				unsigned t = rv_v_scratch(e, &reserved), s = sh - 1u;
				if (s >= 32u) {
					rv_li(e, R_A0, s);
					rv_v_op(e, 41, VX, t, n, R_A0);
				} else {
					rv_v_op(e, 41, VI, t, n, s);
				}
				rv_v_op(e, 0, VV, d, d, t);
			}
		} else {
			unsigned t = rv_v_scratch(e, &reserved);
			if (round)
				rv_v_set_vxrm(e, 0); /* vxrm = rnu */
			unsigned fn = round ? (unsign ? 42u : 43u) : (unsign ? 40u : 41u);
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, fn, VX, t, n, R_A0);
			} else {
				rv_v_op(e, fn, VI, t, n, sh);
			}
			rv_v_op(e, 0, VV, d, d, t);
		}
		break;
	}
	case C64_H_UQADD_SUB: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		bool sub = (h->word & rv_v_bit(13)) != 0;
		bool scalar = (h->word & rv_v_bit(28)) != 0;
		rv_v_prep_vxsat(e);
		if (scalar)
			rv_v_set_word(e, rv_v_one_config(size), 0);
		else if (h->length == 8)
			rv_v_set_word(e, rv_v_m1_half_config(size), 0);
		rv_v_op(e, sub ? (unsign ? 34u : 35u) : (unsign ? 32u : 33u), VV, d, n, m);
		rv_v_flush_vxsat_or(e, 0);
		if (scalar && size < 8) {
			rv_v_config(e, size);
			rv_v_op(e, 16, MVV, R_A0, d, 0);
			rv_extend(e, R_A0, R_A0, 8u * size, false);
			rv_v_config(e, 8);
			rv_v_op(e, 23, VI, d, 0, 0);
			rv_v_op(e, 16, MVX, d, 0, R_A0);
		}
		break;
	}
	case C64_H_VCLZ: {
		bool is_clz = (h->word & rv_v_bit(29)) != 0;
		unsigned bits = size * 8u;
		if (rv_has(e, C64_ZVBB)) {
			if (is_clz) {
				rv_v_op(e, 18, MVV, d, n, 12); /* vclz.v */
			} else {
				unsigned t = rv_v_scratch(e, &reserved);
				rv_v_op(e, 41, VI, t, n, bits - 1u); /* vsra.vi */
				rv_v_op(e, 11, VV, t, n, t);         /* vxor.vv */
				rv_v_op(e, 18, MVV, d, t, 12);       /* vclz.v */
				rv_v_op(e, 0, VI, d, d, 31u);        /* vadd.vi d, d, -1 */
			}
			break;
		}
		if (d != 0 && (e->q_dirty & 1u))
			rv_v_context_mem(e, true, 0);
		reserved |= 1u;
		unsigned v = rv_v_scratch(e, &reserved);
		unsigned c = rv_v_scratch(e, &reserved);
		unsigned hi = rv_v_scratch(e, &reserved);
		unsigned t2 = rv_v_scratch(e, &reserved);
		if (is_clz) {
			rv_v_op(e, 23, VV, v, 0, n);
		} else {
			rv_v_op(e, 41, VI, v, n, bits - 1u);
			rv_v_op(e, 11, VV, v, n, v);
		}
		e->q_loaded &= ~1u;
		e->q_dirty &= ~1u;
		rv_li(e, R_A0, bits);
		rv_v_op(e, 23, VX, c, 0, R_A0);
		for (unsigned step = bits >> 1; step >= 1u; step >>= 1) {
			rv_v_op(e, 40, VI, hi, v, step);
			rv_v_op(e, 25, VI, 0, hi, 0); /* vmsne.vi v0, hi, 0 */
			rv_put(e, rv_vop(23, VV, v, v, hi) & ~rv_v_bit(25));
			rv_v_op(e, 0, VI, t2, c, (32u - step) & 31u);
			rv_put(e, rv_vop(23, VV, c, c, t2) & ~rv_v_bit(25));
		}
		rv_v_op(e, 2, VV, d, c, v);
		if (!is_clz)
			rv_v_op(e, 0, VI, d, d, 31u);
		break;
	}
	case C64_H_VRBIT: {
		if (rv_has(e, C64_ZVBB)) {
			rv_v_op(e, 18, MVV, d, n, 10); /* vbrev.v */
			break;
		}
		unsigned t1 = rv_v_scratch(e, &reserved), t2 = rv_v_scratch(e, &reserved);
		/* Reverse bits in each 8-bit lane: swap nibbles, 2-bit pairs, adjacent bits. */
		rv_v_op(e, 40, VI, t1, n, 4);
		rv_v_op(e, 37, VI, t2, n, 4);
		rv_v_op(e, 10, VV, d, t1, t2);
		rv_li(e, R_A0, 0x33u);
		rv_v_op(e, 40, VI, t1, d, 2);
		rv_v_op(e, 9, VX, t1, t1, R_A0);
		rv_v_op(e, 9, VX, t2, d, R_A0);
		rv_v_op(e, 37, VI, t2, t2, 2);
		rv_v_op(e, 10, VV, d, t1, t2);
		rv_li(e, R_A0, 0x55u);
		rv_v_op(e, 40, VI, t1, d, 1);
		rv_v_op(e, 9, VX, t1, t1, R_A0);
		rv_v_op(e, 9, VX, t2, d, R_A0);
		rv_v_op(e, 37, VI, t2, t2, 1);
		rv_v_op(e, 10, VV, d, t1, t2);
		break;
	}
	case C64_H_UHADD: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		bool sub = (h->word & rv_v_bit(13)) != 0;
		bool round = !sub && ((h->word & rv_v_bit(12)) != 0);
		rv_v_set_vxrm(e, round ? 0u : 2u); /* vxrm = rnu / rdn */
		rv_v_op(e, sub ? (unsign ? 10u : 11u) : (unsign ? 8u : 9u), MVV, d, n, m);
		break;
	}
	case C64_H_UABD:
	case C64_H_ABA: {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		unsigned hi = rv_v_scratch(e, &reserved), lo = rv_v_scratch(e, &reserved);
		rv_v_op(e, unsign ? 6u : 7u, VV, hi, n, m);
		rv_v_op(e, unsign ? 4u : 5u, VV, lo, n, m);
		if (h->id == C64_H_ABA) {
			rv_v_op(e, 2, VV, hi, hi, lo);
			rv_v_op(e, 0, VV, d, d, hi);
		} else {
			rv_v_op(e, 2, VV, d, hi, lo);
		}
		break;
	}
	case C64_H_USHLL:
	case C64_H_SSHLL:
	case C64_H_SHLL: {
		unsigned src = n;
		unsigned skip = h->length == 16 ? 8u / size : 0;
		if (skip || src == d) {
			rv_v_config(e, size);
			src = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, src, n, skip);
		}
		rv_v_config(e, 2u * size);
		rv_v_op(e, 18, MVV, d, src, h->id == C64_H_SSHLL ? 7u : 6u); /* vsext.vf2 / vzext.vf2 */
		unsigned sh = h->id == C64_H_SHLL ? size * 8u : h->shift;
		if (sh) {
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, 37, VX, d, d, R_A0);
			} else {
				rv_v_op(e, 37, VI, d, d, sh);
			}
		}
		break;
	}
	case C64_H_DUP_SCALAR: {
		unsigned t = n;
		if (h->lane_index) {
			t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, t, n, h->lane_index);
		}
		if ((size == 4 || size == 8) && e->f_reg[d]) {
			unsigned fd = e->f_reg[d];
			rv_put(e, rv_vop(16, FVV, fd, t, 0)); /* vfmv.f.s fd, t */
			rv_f_mark_used(e, fd);
			e->f_loaded |= rv_v_bit(d);
			e->f_dirty |= rv_v_bit(d);
			if (size == 8)
				e->f_double |= rv_v_bit(d);
			else
				e->f_double &= ~rv_v_bit(d);
			e->q_loaded &= ~rv_v_bit(d);
			e->q_dirty &= ~rv_v_bit(d);
			return 2;
		}
		rv_v_op(e, 16, MVV, R_A0, t, 0);
		if (size < 8)
			rv_extend(e, R_A0, R_A0, 8u * size, false);
		rv_v_config(e, 8);
		rv_v_op(e, 23, VI, d, 0, 0);
		rv_v_op(e, 16, MVX, d, 0, R_A0);
		break;
	}
	case C64_H_VAND:
		rv_v_op(e, 9, VV, d, n, m);
		break;
	case C64_H_BIT: {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 11, VV, t, d, n);
		rv_v_op(e, 9, VV, t, t, m);
		rv_v_op(e, 11, VV, d, d, t);
		break;
	}
	case C64_H_BIF: {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 11, VV, t, n, d);
		rv_v_op(e, 9, VV, t, t, m);
		rv_v_op(e, 11, VV, d, n, t);
		break;
	}
	case C64_H_BSL: {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 11, VV, t, n, m);
		rv_v_op(e, 9, VV, t, t, d);
		rv_v_op(e, 11, VV, d, m, t);
		break;
	}
	case C64_H_VABS: {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 3, VX, t, n, 0);
		rv_v_op(e, 7, VV, d, n, t);
		break;
	}
	case C64_H_VFP_SIGN: {
		uint64_t sbit = size == 4 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
		if (h->word & rv_v_bit(29)) {
			rv_li(e, R_A0, sbit);
			rv_v_op(e, 11, VX, d, n, R_A0); /* vxor.vx */
		} else {
			rv_li(e, R_A0, ~sbit);
			rv_v_op(e, 9, VX, d, n, R_A0); /* vand.vx */
		}
		break;
	}
	case C64_H_VFIMM_S:
	case C64_H_VFIMM_D: {
		unsigned imm = c64_modified_immediate(h->word, 1);
		unsigned exp = (imm & 64u) ? (size == 4 ? 124u : 1020u) : (size == 4 ? 128u : 1024u);
		unsigned frac = size == 4 ? 23u : 52u;
		uint64_t sbit = size == 4 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
		uint64_t val = ((imm & 128u) ? sbit : 0) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
						((uint64_t)(imm & 15u) << (frac - 4u));
		rv_li(e, R_A0, val);
		rv_v_op(e, 23, VX, d, 0, R_A0);
		break;
	}
	case C64_H_DUP_ELEMENT: {
		if (d == n) {
			unsigned t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 12, VI, t, n, h->lane_index);
			rv_v_op(e, 23, VV, d, 0, t);
		} else {
			rv_v_op(e, 12, VI, d, n, h->lane_index);
		}
		break;
	}
	default:
		return 0;
	}
	return 1;
}

static int rv_v_alu_emit_cmp_cvt(rv_emitter *e, const c64_helper *h, unsigned i,
				unsigned d, unsigned n, unsigned m, unsigned size, uint32_t reserved) {
	(void)i; (void)d; (void)n; (void)m; (void)size; (void)reserved;
	switch (h->id) {
	case C64_H_CMTST:
	case C64_H_CMEQ:
	case C64_H_CMEQ_ZERO:
	case C64_H_CMHS:
	case C64_H_CMHI:
	case C64_H_CMGT:
	case C64_H_CMGE:
	case C64_H_CMGT_ZERO:
	case C64_H_CMGE_ZERO:
	case C64_H_CMLT_ZERO:
	case C64_H_CMLE_ZERO: {
		if (d != 0 && (e->q_dirty & 1u))
			rv_v_context_mem(e, true, 0);
		reserved |= 1u;
		unsigned z = rv_v_scratch(e, &reserved);
		unsigned out = d == 0 ? rv_v_scratch(e, &reserved) : d;
		rv_v_op(e, 23, VI, z, 0, 0);
		switch (h->id) {
		case C64_H_CMTST: {
			unsigned t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 9, VV, t, n, m);
			rv_v_op(e, 25, VI, 0, t, 0);
			break;
		}
		case C64_H_CMEQ_ZERO: rv_v_op(e, 24, VI, 0, n, 0); break;
		case C64_H_CMEQ: rv_v_op(e, 24, VV, 0, n, m); break;
		case C64_H_CMHI: rv_v_op(e, 26, VV, 0, m, n); break;
		case C64_H_CMHS: rv_v_op(e, 28, VV, 0, m, n); break;
		case C64_H_CMGT: rv_v_op(e, 27, VV, 0, m, n); break;
		case C64_H_CMGE: rv_v_op(e, 29, VV, 0, m, n); break;
		case C64_H_CMGT_ZERO: rv_v_op(e, 31, VI, 0, n, 0); break;
		case C64_H_CMGE_ZERO: rv_v_op(e, 31, VI, 0, n, 31); break;
		case C64_H_CMLT_ZERO: rv_v_op(e, 29, VI, 0, n, 31); break;
		default: rv_v_op(e, 29, VI, 0, n, 0); break; /* C64_H_CMLE_ZERO */
		}
		e->q_loaded &= ~1u;
		e->q_dirty &= ~1u;
		rv_put(e, rv_vop(23, VI, out, z, 31) & ~rv_v_bit(25)); /* vmerge.vim out, z, -1, v0 */
		if (d == 0)
			rv_v_op(e, 23, VV, 0, 0, out);
		break;
	}
	case C64_H_VFCMEQ:
	case C64_H_VFCMEQ_ZERO:
	case C64_H_VFCMP_REG:
	case C64_H_VFCMP_ZERO:
		rv_v_fp_cmp_emit(e, h, i, reserved);
		break;
	case C64_H_VSCVTF:
	case C64_H_VUCVTF:
		if (h->word & rv_v_bit(23)) {
			rv_v_floating(e, h, i, reserved);
			break;
		}
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return 2;
		if (h->length == 8)
			rv_v_set_word(e, rv_v_two_s_config(), 0);
		rv_v_op(e, 18, FVV, d, n, h->id == C64_H_VSCVTF ? 3u : 2u);
		if (!rv_has(e, C64_FAST_FP))
			e->fflags_pending = true;
		break;
	case C64_H_VFCVTA:
	case C64_H_VFCVTZS:
	case C64_H_VFCVTZU: {
		unsigned mode = h->id == C64_H_VFCVTA
							? 4u
							: (((h->word >> 11) & 2u) | ((h->word >> 23) & 1u));
		bool uns = h->id == C64_H_VFCVTA ? ((h->word & (1u << 29)) != 0) : (h->id == C64_H_VFCVTZU);
		unsigned vs1 = mode == 3u ? (uns ? 6u : 7u) : (uns ? 0u : 1u);
		unsigned frm = mode == 1u ? 3u : mode == 2u ? 2u : mode == 4u ? 4u : 0u;
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return 2;
			rv_v_flush_one(e, 0);
			e->q_loaded &= ~1u;
			e->q_dirty &= ~1u;
			reserved |= 1u;
			if (!n) {
				n = rv_v_scratch(e, &reserved);
				rv_v_op(e, 23, VV, n, 0, 0);
			}
			unsigned out = d ? d : rv_v_scratch(e, &reserved);
			if (h->length == 8)
				rv_v_set_word(e, rv_v_two_s_config(), 0);
			rv_v_op(e, 28, FVV, 0, n, n); /* vmfne.vv v0, n, n (1 iff NaN) */
			if (frm)
				rv_put(e, rv_csr(0, 5, frm, 2)); /* fsrmi rup / rdn / rmm */
			rv_v_op(e, 18, FVV, out, n, vs1);
			if (frm)
				rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi rne */
			rv_put(e, rv_vop(23, VI, out, out, 0) & ~rv_v_bit(25)); /* vmerge.vim: zero NaN lanes */
			if (!d)
				rv_v_op(e, 23, VV, 0, 0, out);
			break;
		}
		bool direct_dst = !(e->q_dirty & rv_v_bit(d)) && d != n;
		unsigned result = direct_dst ? d : rv_v_scratch(e, &reserved);
		unsigned fz_tmp = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
		unsigned fz_mask = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
		rv_v_save_batch_nx(e, i);
		struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
		if (!vc)
			return 2;
		vc->saved_nx = vc->flush_fflags;
		if (h->length == 8)
			rv_v_set_word(e, rv_v_two_s_config(), 0);
		if (rv_has(e, C64_FP_FZ))
			rv_v_emit_fz_guard(e, vc, n, 32u, 32u, fz_tmp, fz_mask);
		if (frm)
			rv_put(e, rv_csr(0, 5, frm, 2)); /* fsrmi rup / rdn / rmm */
		rv_v_op(e, 18, FVV, result, n, vs1);
		if (frm)
			rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi rne */
		rv_v_guard_fflags(e, vc);
		e->fflags_pending = true;
		if (!direct_dst)
			rv_v_op(e, 23, VV, d, 0, result);
		break;
	}
	case C64_H_VFIX_FCVT: {
		bool to_int = (h->word & rv_v_bit(12)) != 0;
		bool uns = (h->word & rv_v_bit(29)) != 0;
		if (!to_int) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return 2;
			unsigned scale_v = rv_v_scratch(e, &reserved);
			if (h->length == 8)
				rv_v_set_word(e, rv_v_two_s_config(), 0);
			uint64_t scale = size == 8 ? ((uint64_t)(1023u - h->shift) << 52)
										: ((uint64_t)(127u - h->shift) << 23);
			rv_li(e, R_A0, scale);
			rv_v_op(e, 23, VX, scale_v, 0, R_A0);
			rv_v_op(e, 18, FVV, d, n, uns ? 2u : 3u);
			rv_v_op(e, 36, FVV, d, d, scale_v);
			if (!rv_has(e, C64_FAST_FP))
				e->fflags_pending = true;
			break;
		}
		if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
			if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
				return 2;
			rv_v_flush_one(e, 0);
			e->q_loaded &= ~1u;
			e->q_dirty &= ~1u;
			reserved |= 1u;
			if (!n) {
				n = rv_v_scratch(e, &reserved);
				rv_v_op(e, 23, VV, n, 0, 0);
			}
			unsigned scale_v = rv_v_scratch(e, &reserved);
			unsigned out = d ? d : rv_v_scratch(e, &reserved);
			if (h->length == 8)
				rv_v_set_word(e, rv_v_two_s_config(), 0);
			uint64_t scale = size == 8 ? ((uint64_t)(1023u + h->shift) << 52)
										: ((uint64_t)(127u + h->shift) << 23);
			rv_li(e, R_A0, scale);
			rv_v_op(e, 23, VX, scale_v, 0, R_A0);
			rv_v_op(e, 36, FVV, scale_v, n, scale_v);
			rv_v_op(e, 28, FVV, 0, scale_v, scale_v); /* vmfne.vv v0 (1 iff NaN) */
			rv_v_op(e, 18, FVV, out, scale_v, uns ? 6u : 7u);
			rv_put(e, rv_vop(23, VI, out, out, 0) & ~rv_v_bit(25)); /* zero NaN lanes */
			if (!d)
				rv_v_op(e, 23, VV, 0, 0, out);
			break;
		}
		bool direct_dst = !(e->q_dirty & rv_v_bit(d)) && d != n;
		unsigned result = direct_dst ? d : rv_v_scratch(e, &reserved);
		unsigned scale_v = rv_v_scratch(e, &reserved);
		unsigned fz_tmp = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
		unsigned fz_mask = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
		rv_v_save_batch_nx(e, i);
		struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
		if (!vc)
			return 2;
		vc->saved_nx = vc->flush_fflags;
		if (h->length == 8)
			rv_v_set_word(e, rv_v_two_s_config(), 0);
		if (rv_has(e, C64_FP_FZ))
			rv_v_emit_fz_guard(e, vc, n, 32u, 32u, fz_tmp, fz_mask);
		uint64_t scale = size == 8 ? ((uint64_t)(1023u + h->shift) << 52)
									: ((uint64_t)(127u + h->shift) << 23);
		rv_li(e, R_A0, scale);
		rv_v_op(e, 23, VX, scale_v, 0, R_A0);
		rv_v_op(e, 36, FVV, scale_v, n, scale_v);
		rv_v_op(e, 18, FVV, result, scale_v, uns ? 6u : 7u);
		rv_v_guard_fflags(e, vc);
		e->fflags_pending = true;
		if (!direct_dst)
			rv_v_op(e, 23, VV, d, 0, result);
		break;
	}
	case C64_H_CNT: {
		if (rv_has(e, C64_ZVBB)) {
			rv_v_op(e, 18, MVV, d, n, 14); /* vcpop.v */
			break;
		}
		unsigned t = rv_v_scratch(e, &reserved);
		rv_li(e, R_A0, 0x55);
		rv_v_op(e, 40, VI, t, n, 1);
		rv_v_op(e, 9, VX, t, t, R_A0);
		rv_v_op(e, 2, VV, d, n, t);
		rv_li(e, R_A0, 0x33);
		rv_v_op(e, 40, VI, t, d, 2);
		rv_v_op(e, 9, VX, t, t, R_A0);
		rv_v_op(e, 9, VX, d, d, R_A0);
		rv_v_op(e, 0, VV, d, d, t);
		rv_v_op(e, 40, VI, t, d, 4);
		rv_v_op(e, 0, VV, d, d, t);
		rv_v_op(e, 9, VI, d, d, 15);
		break;
	}
	default:
		return 0;
	}
	return 1;
}

static int rv_v_alu_emit_basic(rv_emitter *e, const c64_helper *h, unsigned i,
				unsigned d, unsigned n, unsigned m, unsigned size, uint32_t reserved) {
	(void)i; (void)d; (void)n; (void)m; (void)size; (void)reserved;
	switch (h->id) {
	case C64_H_MOVI_D: {
		uint32_t imm = c64_modified_immediate(h->word, 1);
		uint64_t mask = 0;
		for (unsigned b = 0; b < 8; ++b)
			if (imm & (1u << b))
				mask |= UINT64_C(255) << (8 * b);
		rv_li(e, R_A0, mask);
		rv_v_op(e, 23, VX, d, 0, R_A0);
		break;
	}
	case C64_H_BIC_IMM:
	case C64_H_BIC_WORD:
	case C64_H_ORR_IMM: {
		uint64_t imm = c64_modified_immediate(h->word, size);
		bool set = h->id == C64_H_ORR_IMM;
		rv_li(e, R_A0, set ? imm : ~imm);
		rv_v_op(e, set ? 10u : 9u, VX, d, d, R_A0);
		break;
	}
	case C64_H_VBIC: {
		if (rv_has(e, C64_ZVBB)) {
			rv_v_op(e, 1, VV, d, n, m); /* vandn.vv */
			break;
		}
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 11, VI, t, m, 31);
		rv_v_op(e, 9, VV, d, n, t);
		break;
	}
	case C64_H_VORR:
		if (h->word & rv_v_bit(22)) {
			unsigned t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 11, VI, t, m, 31);
			rv_v_op(e, 10, VV, d, n, t);
		} else {
			rv_v_op(e, 10, VV, d, n, m);
		}
		break;
	case C64_H_VEOR:
		rv_v_op(e, 11, VV, d, n, m);
		break;
	case C64_H_VNOT:
		rv_v_op(e, 11, VI, d, n, 31);
		break;
	case C64_H_VADD:
		rv_v_op(e, 0, VV, d, n, m);
		break;
	case C64_H_VSUB:
		rv_v_op(e, 2, VV, d, n, m);
		break;
	case C64_H_VMUL:
		rv_v_op(e, 37, MVV, d, n, m);
		break;
	case C64_H_VMLA:
		rv_v_op(e, 45, MVV, d, n, m);
		break;
	case C64_H_VMLS:
		rv_v_op(e, 47, MVV, d, n, m);
		break;
	case C64_H_SMIN:
		rv_v_op(e, 5, VV, d, n, m);
		break;
	case C64_H_SMAX:
		rv_v_op(e, 7, VV, d, n, m);
		break;
	case C64_H_UMIN:
		rv_v_op(e, 4, VV, d, n, m);
		break;
	case C64_H_UMAX:
		rv_v_op(e, 6, VV, d, n, m);
		break;
	case C64_H_VNEG:
		rv_v_op(e, 3, VX, d, n, 0);
		break;
	case C64_H_DUP:
		rv_v_op(e, 23, VX, d, 0, rv_v_gpr(e, n, R_A0, false));
		break;
	case C64_H_SLI: {
		unsigned bits = size * 8u;
		unsigned shift = h->shift;
		bool left = (h->word & (1u << 12)) != 0;
		if (left) {
			if (shift == 0) {
				if (d != n)
					rv_v_op(e, 23, VV, d, 0, n);
			} else {
				unsigned t = rv_v_scratch(e, &reserved);
				if (shift >= 32)
					rv_li(e, R_T0, shift);
				rv_v_op(e, 37, shift >= 32 ? VX : VI, t, n, shift >= 32 ? R_T0 : shift);
				rv_li(e, R_A0, (UINT64_C(1) << shift) - 1u);
				rv_v_op(e, 9, VX, d, d, R_A0);
				rv_v_op(e, 10, VV, d, d, t);
			}
		} else if (shift < bits) {
			unsigned t = rv_v_scratch(e, &reserved);
			if (shift >= 32)
				rv_li(e, R_T0, shift);
			rv_v_op(e, 40, shift >= 32 ? VX : VI, t, n, shift >= 32 ? R_T0 : shift);
			uint64_t low = (UINT64_C(1) << (bits - shift)) - 1u;
			rv_li(e, R_A0, ~low);
			rv_v_op(e, 9, VX, d, d, R_A0);
			rv_v_op(e, 10, VV, d, d, t);
		}
		break;
	}
	case C64_H_SHL:
	case C64_H_SSHR:
	case C64_H_USHR: {
		unsigned shift = h->shift;
		if (shift == size * 8 && h->id == C64_H_USHR)
			rv_v_op(e, 23, VI, d, 0, 0);
		else {
			if (shift == size * 8)
				--shift;
			if (shift >= 32)
				rv_li(e, R_A0, shift);
			rv_v_op(e,
				h->id == C64_H_SHL    ? 37
				: h->id == C64_H_SSHR ? 41
									: 40,
				shift >= 32 ? VX : VI, d, n, shift >= 32 ? R_A0 : shift);
		}
		break;
	}
	case C64_H_MOVI_BYTE:
	case C64_H_MOVI_H:
	case C64_H_MOVI_MSL:
	case C64_H_MOVI_WORD: {
		uint32_t imm;
		if (h->id == C64_H_MOVI_MSL) {
			unsigned sh = (h->word & rv_v_bit(12)) ? 16u : 8u;
			imm = (c64_modified_immediate(h->word, 1) << sh) | (uint32_t)c64_low_mask(sh);
			if (h->word & rv_v_bit(29))
				imm = ~imm;
		} else {
			imm = c64_modified_immediate(h->word, size);
			if ((h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_H) && (h->word & rv_v_bit(29)))
				imm = ~imm;
		}
		rv_li(e, R_A0, imm);
		rv_v_op(e, 23, VX, d, 0, R_A0);
		break;
	}
	case C64_H_ADDV:
	case C64_H_UMINV:
	case C64_H_UMAXV:
	case C64_H_ADDP_SCALAR:
		rv_v_reduction(e, h, size, reserved);
		break;
	case C64_H_ADDP:
	case C64_H_UMINP:
	case C64_H_UMAXP:
		rv_v_pairwise(e, h, reserved);
		break;
	case C64_H_UMOV: {
		unsigned t = n;
		if (h->lane_index) {
			t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, t, n, h->lane_index);
		}
		rv_v_op(e, 16, MVV, R_A0, t, 0);
		bool sign = !(h->word & (1u << 12));
		rv_extend(e, R_A0, R_A0, 8u * h->size, sign);
		if (sign && h->length == 8)
			rv_extend(e, R_A0, R_A0, 32, false);
		if (d < 31)
			rv_v_write_gpr(e, d, R_A0);
		return 2;
	}
	default:
		return 0;
	}
	return 1;
}

static bool rv_v_reads_low64_only(const c64_helper *nh, unsigned d) {
	if (!rv_vector_form(nh) || nh->length != 8)
		return false;
	switch (nh->id) {
	case C64_H_VAND:
	case C64_H_VBIC:
	case C64_H_VORR:
	case C64_H_VEOR:
	case C64_H_VNOT:
	case C64_H_BIT:
	case C64_H_BIF:
	case C64_H_BSL:
	case C64_H_VADD:
	case C64_H_VSUB:
	case C64_H_VMUL:
	case C64_H_VMLA:
	case C64_H_VMLS:
	case C64_H_VNEG:
	case C64_H_VABS:
	case C64_H_SHL:
	case C64_H_USHR:
	case C64_H_SSHR:
	case C64_H_URSHR:
	case C64_H_USRA:
	case C64_H_SSRA:
	case C64_H_UQADD_SUB:
	case C64_H_UHADD:
	case C64_H_UABD:
	case C64_H_ABA:
	case C64_H_QDMULH:
	case C64_H_QSHL_IMM:
	case C64_H_QSHL:
	case C64_H_USHL:
	case C64_H_SLI:
	case C64_H_ADDP:
	case C64_H_UMINP:
	case C64_H_UMAXP:
	case C64_H_ADDV:
	case C64_H_UMINV:
	case C64_H_UMAXV:
	case C64_H_UADDLP:
	case C64_H_UADDLV:
	case C64_H_REV16:
	case C64_H_REV32:
	case C64_H_REV64:
	case C64_H_CNT:
	case C64_H_VRBIT:
	case C64_H_VCLZ:
	case C64_H_CMTST:
	case C64_H_CMEQ:
	case C64_H_CMEQ_ZERO:
	case C64_H_CMHS:
	case C64_H_CMHI:
	case C64_H_CMGT:
	case C64_H_CMGE:
	case C64_H_CMGT_ZERO:
	case C64_H_CMGE_ZERO:
	case C64_H_CMLT_ZERO:
	case C64_H_CMLE_ZERO:
	case C64_H_USHR_D:
	case C64_H_ADD_D:
	case C64_H_SUB_D:
	case C64_H_SHL_D:
	case C64_H_VNEG_D:
	case C64_H_VABS_D:
	case C64_H_SLI_D:
	case C64_H_CMGT_D:
	case C64_H_CMEQ_D:
	case C64_H_CMGE_D:
	case C64_H_CMHI_D:
	case C64_H_CMHS_D:
	case C64_H_CMTST_D:
	case C64_H_VFADD:
	case C64_H_VFSUB:
	case C64_H_VFMUL:
	case C64_H_VFDIV:
	case C64_H_VFMLA:
	case C64_H_VFMLS:
	case C64_H_VFP_SIGN:
	case C64_H_VFP_MINMAX:
	case C64_H_VFP_MINMAXNM:
	case C64_H_VFRINTM:
	case C64_H_VFCMEQ:
	case C64_H_VFCMEQ_ZERO:
	case C64_H_VFCMP_ZERO:
	case C64_H_VFCMP_REG:
	case C64_H_VSCVTF:
	case C64_H_VUCVTF:
	case C64_H_VFCVTZS:
	case C64_H_VFCVTZU:
	case C64_H_VFCVTA:
		return true;
	case C64_H_UZP1:
	case C64_H_UZP2:
	case C64_H_ZIP1:
	case C64_H_ZIP2:
	case C64_H_TRN1:
	case C64_H_TRN2:
		return nh->size <= 4u;
	case C64_H_UADDL:
	case C64_H_SSUBL:
	case C64_H_UMULL:
	case C64_H_SMULL:
	case C64_H_UABDL:
	case C64_H_SQDMULL:
	case C64_H_USHLL:
	case C64_H_SSHLL:
	case C64_H_SHLL:
		return !(nh->word & rv_v_bit(30));
	case C64_H_UADDW:
		return !(nh->word & rv_v_bit(30)) && nh->rn != d;
	case C64_H_UMLAL:
	case C64_H_ABAL:
		return !(nh->word & rv_v_bit(30)) && nh->rd != d;
	default:
		return false;
	}
}

bool rv_v_can_skip_zero_hi(rv_emitter *e, unsigned d, unsigned i) {
	if (e->art->key.exact)
		return false;
	uint32_t dbit = rv_v_bit(d);
	for (uint32_t k = i + 1u; k < e->unit->instructions; ++k) {
		if (e->diamond_join[k])
			break;
		c64_opcode kop = e->unit->origins[k].opcode;
		if (kop != C64_OP_SIMD) {
			unsigned fx = c64_opcode_metadata(kop)->effects;
			if (fx & (C64_EFFECT_READ | C64_EFFECT_WRITE | C64_EFFECT_FLOW))
				break;
			continue;
		}
		c64_helper nh = {0};
		if (!rv_classify_helper(e->unit->origins[k].word, &nh) || nh.count ||
			((nh.effects.read_state | nh.effects.write_state) & C64_H_MEM))
			break;
		if (k == i + 1u && rv_vector_form(&nh) && nh.length == 16 && nh.rd == d &&
			(nh.id == C64_H_XTN || nh.id == C64_H_SHRN || nh.id == C64_H_ADDHN ||
			nh.id == C64_H_QXTN || nh.id == C64_H_QSHRN) &&
			nh.rn != d && (nh.id != C64_H_ADDHN || nh.rm != d))
			return true;
		if ((nh.effects.read_vec & dbit) && !rv_v_reads_low64_only(&nh, d))
			break;
		if ((nh.effects.write_vec & dbit) && rv_vector_form(&nh) &&
			(nh.length == 16 || nh.length == 8) && nh.id != C64_H_INS_ELEMENT &&
			nh.id != C64_H_INS_GPR && nh.id != C64_H_XTN && nh.id != C64_H_SHRN &&
			nh.id != C64_H_ADDHN && nh.id != C64_H_QXTN && nh.id != C64_H_QSHRN &&
			nh.id != C64_H_VFP_PRECISION)
			return true;
	}
	return false;
}

void rv_v_alu_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_USHR_D) {
		/* A shift by the full width produces zero. SRLI only encodes 0..63. */
		if (h->shift < 64) {
			read_low64(e, n, R_A0);
			rv_shift_i(e, R_A0, R_A0, h->shift, C64_SHIFT_LSR);
		}
		write_low64(e, d, h->shift < 64 ? R_A0 : 0);
		return;
	}
	if (h->id == C64_H_ADD_D || h->id == C64_H_SUB_D) {
		read_low64(e, n, R_T0);
		read_low64(e, m, R_T1);
		rv_alu(e, R_A0, 0, R_T0, R_T1, h->id == C64_H_SUB_D ? 32u : 0u);
		write_low64(e, d, R_A0);
		return;
	}
	if (h->id == C64_H_SHL_D) {
		read_low64(e, n, R_A0);
		if (h->shift)
			rv_shift_i(e, R_A0, R_A0, h->shift, C64_SHIFT_LSL);
		write_low64(e, d, R_A0);
		return;
	}
	if (h->id == C64_H_VNEG_D) {
		read_low64(e, n, R_T0);
		rv_alu(e, R_A0, 0, 0, R_T0, 32u);
		write_low64(e, d, R_A0);
		return;
	}
	if (h->id == C64_H_VABS_D) {
		read_low64(e, n, R_T0);
		rv_shift_i(e, R_T1, R_T0, 63, C64_SHIFT_ASR);
		rv_alu(e, R_A0, 4, R_T0, R_T1, 0);
		rv_alu(e, R_A0, 0, R_A0, R_T1, 32u);
		write_low64(e, d, R_A0);
		return;
	}
	if (h->id == C64_H_CMGT_D || h->id == C64_H_CMEQ_D || h->id == C64_H_CMGE_D ||
		h->id == C64_H_CMHI_D || h->id == C64_H_CMHS_D || h->id == C64_H_CMTST_D) {
		read_low64(e, n, R_T0);
		read_low64(e, m, R_T1);
		switch (h->id) {
		case C64_H_CMGT_D:
			rv_alu(e, R_A0, 2, R_T1, R_T0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMGE_D:
			rv_alu(e, R_A0, 2, R_T0, R_T1, 0);
			rv_addi(e, R_A0, R_A0, -1);
			break;
		case C64_H_CMHI_D:
			rv_alu(e, R_A0, 3, R_T1, R_T0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMHS_D:
			rv_alu(e, R_A0, 3, R_T0, R_T1, 0);
			rv_addi(e, R_A0, R_A0, -1);
			break;
		case C64_H_CMEQ_D:
			rv_alu(e, R_A0, 4, R_T0, R_T1, 0);
			rv_put(e, rv_i(RV_IMM, R_A0, 3, R_A0, 1));
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		case C64_H_CMTST_D:
			rv_alu(e, R_A0, 7, R_T0, R_T1, 0);
			rv_alu(e, R_A0, 3, 0, R_A0, 0);
			rv_alu(e, R_A0, 0, 0, R_A0, 32u);
			break;
		default: break;
		}
		write_low64(e, d, R_A0);
		return;
	}
	if (h->id == C64_H_SLI_D) {
		bool left = (h->word & (1u << 12)) != 0;
		unsigned shift = h->shift;
		read_low64(e, n, R_T0);
		read_low64(e, d, R_T1);
		if (left) {
			if (shift == 0) {
				rv_alu(e, R_A0, 0, R_T0, 0, 0);
			} else {
				rv_shift_i(e, R_T0, R_T0, shift, C64_SHIFT_LSL);
				rv_li(e, R_A0, (UINT64_C(1) << shift) - 1u);
				rv_alu(e, R_T1, 7, R_T1, R_A0, 0);
				rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
			}
		} else if (shift >= 64) {
			rv_alu(e, R_A0, 0, R_T1, 0, 0);
		} else {
			rv_shift_i(e, R_T0, R_T0, shift, C64_SHIFT_LSR);
			rv_li(e, R_A0, ~((UINT64_C(1) << (64u - shift)) - 1u));
			rv_alu(e, R_T1, 7, R_T1, R_A0, 0);
			rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
		}
		write_low64(e, d, R_A0);
		return;
	}
	if (h->length == 8 &&
		(h->id == C64_H_VAND || h->id == C64_H_VBIC || h->id == C64_H_VORR ||
		h->id == C64_H_VEOR || h->id == C64_H_VNOT) &&
		!(e->q_loaded & (rv_v_bit(n) | (h->id == C64_H_VNOT ? 0u : rv_v_bit(m))))) {
		read_low64(e, n, R_T0);
		if (h->id != C64_H_VNOT)
			read_low64(e, m, R_T1);
		switch (h->id) {
		case C64_H_VAND: rv_alu(e, R_A0, 7, R_T0, R_T1, 0); break;
		case C64_H_VORR:
			if (h->word & rv_v_bit(22)) {
				if (rv_has(e, C64_ZBB))
					rv_put(e, rv_scalar(RV_ORN, R_A0, R_T0, R_T1));
				else {
					rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
					rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
				}
			} else {
				rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
			}
			break;
		case C64_H_VEOR: rv_alu(e, R_A0, 4, R_T0, R_T1, 0); break;
		case C64_H_VNOT: rv_put(e, rv_i(RV_IMM, R_A0, 4, R_T0, -1)); break;
		case C64_H_VBIC:
			if (rv_has(e, C64_ZBB))
				rv_put(e, rv_scalar(RV_ANDN, R_A0, R_T0, R_T1));
			else {
				rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
				rv_alu(e, R_A0, 7, R_T0, R_T1, 0);
			}
			break;
		default: break;
		}
		write_low64(e, d, R_A0);
		return;
	}
	unsigned size = h->size;
	if (h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_MSL || h->id == C64_H_VFIMM_S)
		size = 4;
	if (h->id == C64_H_MOVI_H)
		size = 2;
	if (h->id == C64_H_ADDP_SCALAR || h->id == C64_H_MOVI_D || h->id == C64_H_VFIMM_D)
		size = 8;
	if (h->id == C64_H_VFP_PRECISION)
		size = (h->word & rv_v_bit(22)) ? 8u : 4u;
	if (h->id == C64_H_CNT || h->id == C64_H_VRBIT || h->id == C64_H_EXT ||
		h->id == C64_H_TBL || h->id == C64_H_TBX)
		size = 1;
	if ((h->id >= C64_H_VAND && h->id <= C64_H_VEOR) || h->id == C64_H_VNOT ||
		h->id == C64_H_BIT || h->id == C64_H_BIF || h->id == C64_H_BSL)
		size = e->q_size ? e->q_size : 1;
	bool defer_vset =
		h->id == C64_H_XTN || h->id == C64_H_SHRN || h->id == C64_H_ADDHN ||
		h->id == C64_H_QXTN || h->id == C64_H_QSHRN || h->id == C64_H_UADDLP ||
		h->id == C64_H_UADDLV || h->id == C64_H_UADDW || h->id == C64_H_UMLAL ||
		h->id == C64_H_UMULL || h->id == C64_H_SMULL || h->id == C64_H_UADDL ||
		h->id == C64_H_SSUBL || h->id == C64_H_USHLL || h->id == C64_H_SSHLL ||
		h->id == C64_H_SHLL || h->id == C64_H_DOT || h->id == C64_H_DOT_ELEM ||
		h->id == C64_H_USDOT || h->id == C64_H_USDOT_ELEM || h->id == C64_H_MMLA ||
		h->id == C64_H_SQDMULL || h->id == C64_H_SQDMULL_ELEM ||
		((h->id == C64_H_UZP1 || h->id == C64_H_UZP2) && h->size <= 4u) ||
		((h->id == C64_H_ADDV || h->id == C64_H_UMINV || h->id == C64_H_UMAXV) &&
			h->length == 8);
	if (!defer_vset)
		rv_v_config(e, size);
	uint64_t reads = h->effects.read_vec;
	uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
	while (reads) {
		unsigned rq = (unsigned)__builtin_ctzll(reads);
		if (e->f_dirty & rv_v_bit(rq)) {
			if (rv_has(e, C64_RVV) && e->f_reg[rq]) {
				bool dbl = (e->f_double & rv_v_bit(rq)) != 0;
				rv_v_config(e, dbl ? 8u : 4u);
				rv_v_op(e, 23, VI, rq, 0, 0); /* vmv.v.i rq, 0 */
				rv_put(e, rv_vop(16, FVF, rq, 0, e->f_reg[rq])); /* vfmv.s.f rq, f_reg[rq] */
				e->f_dirty &= ~rv_v_bit(rq);
				e->q_loaded |= rv_v_bit(rq);
				e->q_dirty |= rv_v_bit(rq);
				rv_v_bcast_inv(e, rv_v_bit(rq));
				if (!defer_vset)
					rv_v_config(e, size);
			} else {
				rv_v_flush_scalar_one(e, rq);
				e->q_loaded &= ~rv_v_bit(rq);
			}
		}
		rv_v_load(e, rq);
		reads &= reads - 1u;
	}
	int r = rv_v_alu_emit_perm_arith(e, h, i, d, n, m, size, reserved);
	if (!r)
		r = rv_v_alu_emit_cmp_cvt(e, h, i, d, n, m, size, reserved);
	if (!r)
		r = rv_v_alu_emit_basic(e, h, i, d, n, m, size, reserved);
	if (r == 2)
		return;
	if (!r)
		rv_v_floating(e, h, i, reserved);
	bool full_result = h->id == C64_H_VFP_PRECISION ||
						h->id == C64_H_UMLAL || h->id == C64_H_UMULL || h->id == C64_H_SMULL ||
						h->id == C64_H_USHLL || h->id == C64_H_SSHLL || h->id == C64_H_SHLL ||
						h->id == C64_H_UADDW || h->id == C64_H_UADDL || h->id == C64_H_SSUBL ||
						h->id == C64_H_UABDL || h->id == C64_H_ABAL ||
						h->id == C64_H_SQDMULL || h->id == C64_H_SQDMULL_ELEM ||
						((h->id == C64_H_VMUL_ELEM || h->id == C64_H_MLA_ELEM) && (h->word & rv_v_bit(13)));
	bool skip_zero_hi = h->length == 8 && !full_result && rv_v_can_skip_zero_hi(e, d, i);
	if (h->length == 8 && !full_result && !skip_zero_hi &&
		h->id != C64_H_DUP_SCALAR && h->id != C64_H_UADDLV) {
		rv_v_config(e, 8);
		rv_v_op(e, 16, MVV, R_A0, d, 0);
		rv_v_op(e, 23, VI, d, 0, 0);
		rv_v_op(e, 16, MVX, d, 0, R_A0);
	}
	e->q_dirty |= rv_v_bit(d);
	e->q_loaded |= rv_v_bit(d);
	e->f_loaded &= ~rv_v_bit(d);
	e->f_dirty &= ~rv_v_bit(d);
}
