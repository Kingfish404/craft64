#include "compile/backend/rv64/rvv/internal.h"

void rv_v_reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved) {
	bool is_signed = (h->id == C64_H_UMINV || h->id == C64_H_UMAXV) && !(h->word & (1u << 29));
	/* With tail-undisturbed vtype the zero seed is also the complete
		scalar destination, including the inactive upper lanes. */
	if (h->length == 16 && h->rd != h->rn && !is_signed && h->id != C64_H_UMINV) {
		rv_v_op(e, 23, VI, h->rd, 0, 0);
		rv_v_op(e, h->id == C64_H_UMAXV ? 6u : 0u, MVV, h->rd, h->rn, h->rd);
		return;
	}
	unsigned tmp = rv_v_scratch(e, &reserved);
	if (h->length == 8 && h->id != C64_H_ADDP_SCALAR)
		rv_v_set_word(e, rv_v_half_config(size), 0);
	if (is_signed) {
		uint64_t sbit = UINT64_C(1) << (size * 8u - 1u);
		rv_li(e, R_A0, h->id == C64_H_UMINV ? (sbit - 1u) : sbit);
		rv_v_op(e, 23, VX, tmp, 0, R_A0);
	} else {
		rv_v_op(e, 23, VI, tmp, 0, h->id == C64_H_UMINV ? 31u : 0u);
	}
	unsigned fn = h->id == C64_H_UMINV ? (is_signed ? 5u : 4u)
				: h->id == C64_H_UMAXV ? (is_signed ? 7u : 6u)
									: 0u;
	rv_v_op(e, fn, MVV, tmp, h->rn, tmp);
	rv_v_op(e, 16, MVV, R_A0, tmp, 0); /* vmv.x.s */
	rv_v_config(e, size);
	rv_v_op(e, 23, VI, h->rd, 0, 0);
	rv_v_op(e, 16, MVX, h->rd, 0, R_A0); /* vmv.s.x leaves the other lanes zero */
}
void rv_v_pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned idx = rv_v_scratch(e, &reserved), odd = rv_v_scratch(e, &reserved);
	unsigned a = rv_v_scratch(e, &reserved), b = rv_v_scratch(e, &reserved);
	bool is_signed = (h->id == C64_H_UMINP || h->id == C64_H_UMAXP) && !(h->word & (1u << 29));
	unsigned fn = h->id == C64_H_UMAXP ? (is_signed ? 7u : 6u)
				: h->id == C64_H_UMINP ? (is_signed ? 5u : 4u)
									: 0u;
	unsigned lanes = h->length / h->size;
	rv_v_op(e, 20, MVV, idx, 0, 17); /* vid.v */
	rv_v_op(e, 37, VI, idx, idx, 1);
	/* Repeated input needs two identical halves. Wrap the gather indices
		at the guest width, independent of the host vector length. */
	if (h->rn == h->rm)
		rv_v_op(e, 9, VI, idx, idx, lanes - 1);
	rv_v_op(e, 0, VI, odd, idx, 1);
	rv_v_op(e, 12, VV, a, h->rn, idx);
	rv_v_op(e, 12, VV, b, h->rn, odd);
	if (h->rn == h->rm) {
		rv_v_op(e, fn, VV, h->rd, a, b);
		return;
	}
	unsigned high = rv_v_scratch(e, &reserved);
	/* The last gather can reuse the dead even index. Both inputs are
		consumed before writing rd, and the two halves are independent. */
	rv_v_op(e, 12, VV, high, h->rm, idx);
	rv_v_op(e, 12, VV, idx, h->rm, odd);
	rv_v_op(e, fn, VV, h->rd, a, b);
	rv_v_op(e, fn, VV, high, high, idx);
	rv_v_op(e, 14, VI, h->rd, high, lanes / 2);
}
void rv_v_unzip(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	if (h->size <= 4u) {
		unsigned sh = h->id == C64_H_UZP2 ? h->size * 8u : 0u;
		bool direct_rd = h->rn != h->rm && h->rd != h->rn && h->rd != h->rm;
		unsigned first = direct_rd ? h->rd : rv_v_scratch(e, &reserved);
		unsigned second = h->rn == h->rm ? 0u : rv_v_scratch(e, &reserved);
		rv_v_set_word(e, rv_v_half_config(h->size), 0);
		if (h->rn == h->rm) {
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, 44, VX, first, h->rn, R_A0); /* vnsrl.wx */
			} else {
				rv_v_op(e, 44, VI, first, h->rn, sh); /* vnsrl.wi */
			}
			rv_v_config(e, h->size);
			if (!direct_rd)
				rv_v_op(e, 23, VV, h->rd, 0, first);
			rv_v_op(e, 14, VI, h->rd, first, h->length / (2u * h->size));
			return;
		}
		if (sh >= 32u) {
			rv_li(e, R_A0, sh);
			rv_v_op(e, 44, VX, first, h->rn, R_A0); /* vnsrl.wx */
			rv_v_op(e, 44, VX, second, h->rm, R_A0);
		} else {
			rv_v_op(e, 44, VI, first, h->rn, sh); /* vnsrl.wi */
			rv_v_op(e, 44, VI, second, h->rm, sh);
		}
		rv_v_config(e, h->size);
		rv_v_op(e, 14, VI, first, second, h->length / (2u * h->size));
		if (!direct_rd)
			rv_v_op(e, 23, VV, h->rd, 0, first);
		return;
	}
	unsigned index = rv_v_scratch(e, &reserved), first = rv_v_scratch(e, &reserved), second = rv_v_scratch(e, &reserved);
	rv_v_op(e, 20, MVV, index, 0, 17); /* vid.v */
	rv_v_op(e, 37, VI, index, index, 1);
	if (h->id == C64_H_UZP2)
		rv_v_op(e, 0, VI, index, index, 1);
	rv_v_op(e, 12, VV, first, h->rn, index);
	rv_v_op(e, 12, VV, second, h->rm, index);
	rv_v_op(e, 14, VI, first, second, h->length / (2u * h->size));
	rv_v_op(e, 23, VV, h->rd, 0, first);
}


void rv_v_narrow_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size, bits = size * 8u;
	bool upper = h->length == 16;
	unsigned dst = upper ? rv_v_scratch(e, &reserved) : d;
	if (h->id == C64_H_XTN) {
		rv_v_set_word(e, rv_v_half_config(size), 0);
		rv_v_op(e, 44, VI, dst, n, 0); /* vnsrl.wi */
	} else if (h->id == C64_H_SHRN) {
		unsigned src = n;
		unsigned sh = h->shift;
		if (h->word & rv_v_bit(11)) {
			/* RSHRN/RSHRN2: exact rounding shift right at 2*size, then truncate. */
			src = rv_v_scratch(e, &reserved);
			rv_v_config(e, 2u * size);
			rv_v_set_vxrm(e, 0); /* vxrm = rnu */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, 42, VX, src, n, R_A0); /* vssrl.vx */
			} else {
				rv_v_op(e, 42, VI, src, n, sh); /* vssrl.vi */
			}
			sh = 0;
		}
		rv_v_set_word(e, rv_v_half_config(size), 0);
		if (sh >= 32u) {
			rv_li(e, R_A0, sh);
			rv_v_op(e, 44, VX, dst, src, R_A0);
		} else {
			rv_v_op(e, 44, VI, dst, src, sh);
		}
	} else if (h->id == C64_H_ADDHN) {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_config(e, 2u * size);
		rv_v_op(e, (h->word & rv_v_bit(13)) ? 2u : 0u, VV, t, n, m); /* vsub.vv / vadd.vv */
		if (h->word & rv_v_bit(29)) {
			rv_li(e, R_A0, UINT64_C(1) << (bits - 1u));
			rv_v_op(e, 0, VX, t, t, R_A0); /* vadd.vx + half */
		}
		rv_v_set_word(e, rv_v_half_config(size), 0);
		if (bits >= 32u) {
			rv_li(e, R_A0, bits);
			rv_v_op(e, 44, VX, dst, t, R_A0);
		} else {
			rv_v_op(e, 44, VI, dst, t, bits);
		}
	} else if (h->id == C64_H_QXTN) {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		bool sqxtun = ((h->word >> 13) & 3u) == 1u;
		if (sqxtun) {
			unsigned sign = rv_v_scratch(e, &reserved);
			unsigned sign_sh = 2u * bits - 1u;
			rv_v_set_vxrm(e, 2); /* vxrm = rdn */
			rv_v_prep_vxsat(e);
			rv_v_set_word(e, rv_v_half_config(size), 0);
			if (sign_sh >= 32u) {
				rv_li(e, R_A0, sign_sh);
				rv_v_op(e, 45, VX, sign, n, R_A0); /* vnsra.wx */
			} else {
				rv_v_op(e, 45, VI, sign, n, sign_sh); /* vnsra.wi */
			}
			rv_v_op(e, 46, VI, dst, n, 0); /* vnclipu.wi (sets vxsat on < 0 or > MAX_U) */
			rv_v_op(e, 11, VV, dst, dst, sign); /* vxor.vv (clamps < 0 from MAX_U to 0) */
			rv_v_flush_vxsat_or(e, 0);
		} else {
			rv_v_set_vxrm(e, 2); /* vxrm = rdn */
			rv_v_prep_vxsat(e);
			rv_v_set_word(e, rv_v_half_config(size), 0);
			rv_v_op(e, unsign ? 46u : 47u, VI, dst, n, 0); /* vnclipu.wi / vnclip.wi */
			rv_v_flush_vxsat_or(e, 0);
		}
	} else { /* C64_H_QSHRN */
		bool round = (h->word & rv_v_bit(11)) != 0;
		bool dst_unsign = (h->word & rv_v_bit(29)) != 0;
		bool src_unsign = dst_unsign && ((h->word & rv_v_bit(12)) != 0);
		unsigned sh = h->shift;
		if (dst_unsign && !src_unsign) {
			unsigned sign = rv_v_scratch(e, &reserved);
			unsigned sign_sh = 2u * bits - 1u;
			unsigned src = n;
			unsigned clip_sh = sh;
			if (round || sh >= bits) {
				src = rv_v_scratch(e, &reserved);
				rv_v_config(e, 2u * size);
				if (round)
					rv_v_set_vxrm(e, 0); /* vxrm = rnu */
				unsigned sfn = round ? 43u : 41u; /* vssra / vsra */
				if (sh >= 32u) {
					rv_li(e, R_A0, sh);
					rv_v_op(e, sfn, VX, src, n, R_A0);
				} else {
					rv_v_op(e, sfn, VI, src, n, sh);
				}
				clip_sh = 0u;
			}
			rv_v_set_vxrm(e, 2); /* vxrm = rdn */
			rv_v_prep_vxsat(e);
			rv_v_set_word(e, rv_v_half_config(size), 0);
			if (sign_sh >= 32u) {
				rv_li(e, R_A0, sign_sh);
				rv_v_op(e, 45, VX, sign, src, R_A0); /* vnsra.wx */
			} else {
				rv_v_op(e, 45, VI, sign, src, sign_sh); /* vnsra.wi */
			}
			rv_v_op(e, 46, VI, dst, src, clip_sh); /* vnclipu.wi */
			rv_v_op(e, 11, VV, dst, dst, sign); /* vxor.vv */
			rv_v_flush_vxsat_or(e, 0);
		} else {
			rv_v_set_vxrm(e, round ? 0u : 2u);
			rv_v_prep_vxsat(e);
			rv_v_set_word(e, rv_v_half_config(size), 0);
			unsigned fn = src_unsign ? 46u : 47u; /* vnclipu / vnclip */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, fn, VX, dst, n, R_A0);
			} else {
				rv_v_op(e, fn, VI, dst, n, sh);
			}
			rv_v_flush_vxsat_or(e, 0);
		}
	}
	if (upper) {
		rv_v_config(e, 8);
		rv_v_op(e, 14, VI, d, dst, 1); /* vslideup.vi d, dst, 1 */
	}
}

void rv_v_widen_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	unsigned skip = h->length == 16 ? 8u / h->size : 0;
	bool unsign = (h->word & rv_v_bit(29)) != 0;
	if (h->id == C64_H_UADDW) {
		/* The .wv forms cannot read one register at two different EEWs. */
		if (skip || m == d || m == n) {
			rv_v_config(e, h->size);
			m = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, m, h->rm, skip);
		}
		rv_v_set_word(e, rv_v_half_config(h->size), 0);
		bool sub = (h->word & rv_v_bit(13)) != 0;
		unsigned fn = sub ? (unsign ? 54u : 55u) : (unsign ? 52u : 53u); /* vwsubu/vwsub/vwaddu/vwadd .wv */
		rv_v_op(e, fn, MVV, d, n, m);
		return;
	}
	if (h->id == C64_H_UABDL || h->id == C64_H_ABAL) {
		unsigned hi = rv_v_scratch(e, &reserved), lo = rv_v_scratch(e, &reserved);
		rv_v_op(e, unsign ? 6u : 7u, VV, hi, n, m); /* vmaxu / vmax */
		rv_v_op(e, unsign ? 4u : 5u, VV, lo, n, m); /* vminu / vmin */
		if (skip) {
			rv_v_op(e, 15, VI, hi, hi, skip);
			rv_v_op(e, 15, VI, lo, lo, skip);
		}
		unsigned dst = h->id == C64_H_ABAL ? rv_v_scratch(e, &reserved) : d;
		rv_v_set_word(e, rv_v_half_config(h->size), 0);
		rv_v_op(e, unsign ? 50u : 51u, MVV, dst, hi, lo); /* vwsubu.vv / vwsub.vv */
		if (h->id == C64_H_ABAL) {
			rv_v_config(e, 2u * h->size);
			rv_v_op(e, 0, VV, d, d, dst);
		}
		return;
	}
	if (skip || n == d) {
		rv_v_config(e, h->size);
		n = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, n, h->rn, skip);
	}
	if (m == h->rn)
		m = n;
	else if (skip || m == d) {
		rv_v_config(e, h->size);
		m = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, m, h->rm, skip);
	}
	if (h->id == C64_H_UMLAL && (h->word & rv_v_bit(13))) {
		/* UMLSL / SMLSL: multiply long into scratch then subtract from d. */
		unsigned p = rv_v_scratch(e, &reserved);
		rv_v_set_word(e, rv_v_half_config(h->size), 0);
		rv_v_op(e, unsign ? 56u : 59u, MVV, p, n, m);
		rv_v_config(e, 2u * h->size);
		rv_v_op(e, 2, VV, d, d, p);
		return;
	}
	rv_v_set_word(e, rv_v_half_config(h->size), 0);
	unsigned fn;
	switch (h->id) {
	case C64_H_UMLAL: fn = unsign ? 60u : 61u; break; /* vwmaccu.vv / vwmacc.vv */
	case C64_H_UMULL: fn = 56u; break;                /* vwmulu.vv */
	case C64_H_SMULL: fn = 59u; break;                /* vwmul.vv */
	case C64_H_UADDL: fn = unsign ? 48u : 49u; break; /* vwaddu.vv / vwadd.vv */
	default: fn = unsign ? 50u : 51u; break;          /* C64_H_SSUBL: vwsubu.vv / vwsub.vv */
	}
	rv_v_op(e, fn, MVV, d, n, m);
}

void rv_v_elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM) {
		bool round = h->id == C64_H_QDMULH ? ((h->word & rv_v_bit(29)) != 0)
											: ((h->word & rv_v_bit(12)) != 0);
		unsigned rhs = m;
		if (h->id == C64_H_QDMULH_ELEM)
			rhs = rv_v_bcast_get(e, m, h->lane_index, h->size, &reserved);
		rv_v_set_vxrm(e, round ? 0u : 2u); /* vxrm = rnu / rdn */
		rv_v_prep_vxsat(e);
		if (h->length == 8)
			rv_v_set_word(e, rv_v_m1_half_config(h->size), 0);
		rv_v_op(e, 39, VV, d, n, rhs); /* vsmul.vv */
		rv_v_flush_vxsat_or(e, 0);
		return;
	}
	unsigned rhs = rv_v_bcast_get(e, m, h->lane_index, h->size, &reserved);
	if (h->word & rv_v_bit(13)) {
		/* Widening UMULL/SMULL/UMLAL/SMLAL/UMLSL/SMLSL by element. */
		unsigned skip = h->length == 16 ? 8u / h->size : 0;
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		if (skip || n == d) {
			n = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, n, h->rn, skip);
		}
		if (h->id == C64_H_MLA_ELEM && (h->word & rv_v_bit(14))) {
			unsigned p = rv_v_scratch(e, &reserved);
			rv_v_set_word(e, rv_v_half_config(h->size), 0);
			rv_v_op(e, unsign ? 56u : 59u, MVV, p, n, rhs);
			rv_v_config(e, 2u * h->size);
			rv_v_op(e, 2, VV, d, d, p);
		} else {
			rv_v_set_word(e, rv_v_half_config(h->size), 0);
			unsigned fn = h->id == C64_H_VMUL_ELEM ? (unsign ? 56u : 59u)
													: (unsign ? 60u : 61u);
			rv_v_op(e, fn, MVV, d, n, rhs);
		}
		return;
	}
	if (h->id == C64_H_VMUL_ELEM)
		rv_v_op(e, 37, MVV, d, n, rhs);
	else
		rv_v_op(e, (h->word & rv_v_bit(14)) ? 47u : 45u, MVV, d, n, rhs); /* vnmsac / vmacc */
}

void rv_v_permute_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64) {
		unsigned box = h->id == C64_H_REV64 ? 8u : h->id == C64_H_REV32 ? 4u : 2u;
		if (h->size == 1 && rv_has(e, C64_ZVBB)) {
			rv_v_config(e, box);
			rv_v_op(e, 18, MVV, d, n, 9); /* vrev8.v */
			return;
		}
		unsigned per = box / h->size;
		unsigned idx = rv_v_scratch(e, &reserved);
		unsigned out = d == n ? rv_v_scratch(e, &reserved) : d;
		rv_v_op(e, 20, MVV, idx, 0, 17); /* vid.v */
		rv_v_op(e, 11, VI, idx, idx, per - 1u); /* vxor.vi */
		rv_v_op(e, 12, VV, out, n, idx); /* vrgather.vv */
		if (out != d)
			rv_v_op(e, 23, VV, d, 0, out);
		return;
	}
	if (h->id == C64_H_EXT) {
		unsigned imm = (h->word >> 11) & 15u;
		if (!imm) {
			if (d != n)
				rv_v_op(e, 23, VV, d, 0, n);
			return;
		}
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, t, n, imm); /* vslidedown.vi */
		rv_v_op(e, 14, VI, t, m, h->length - imm); /* vslideup.vi */
		rv_v_op(e, 23, VV, d, 0, t);
		return;
	}
	/* ZIP1/ZIP2/TRN1/TRN2/TBL/TBX use v0 as the merge mask. Preserve v0 if live. */
	if (d != 0 && (e->q_dirty & 1u))
		rv_v_context_mem(e, true, 0);
	reserved |= 1u;
	if (h->id == C64_H_TBL || h->id == C64_H_TBX) {
		unsigned nregs = h->second;
		unsigned v0_copy = 0;
		bool need_v0 = m == 0 || (h->id == C64_H_TBX && d == 0);
		for (unsigned r = 0; r < nregs; ++r)
			if (((n + r) & 31u) == 0)
				need_v0 = true;
		if (need_v0) {
			v0_copy = rv_v_scratch(e, &reserved);
			rv_v_op(e, 23, VV, v0_copy, 0, 0);
		}
		unsigned idx = (nregs > 1 || m == 0) ? rv_v_scratch(e, &reserved) : m;
		if (nregs > 1)
			rv_v_op(e, 23, VV, idx, 0, m == 0 ? v0_copy : m);
		else if (m == 0)
			idx = v0_copy;
		unsigned out = rv_v_scratch(e, &reserved);
		unsigned tmp = rv_v_scratch(e, &reserved);
		if (h->id == C64_H_TBX) {
			unsigned d_src = d == 0 ? v0_copy : d;
			if (out != d_src)
				rv_v_op(e, 23, VV, out, 0, d_src);
		} else {
			rv_v_op(e, 23, VI, out, 0, 0);
		}
		e->q_loaded &= ~1u;
		e->q_dirty &= ~1u;
		for (unsigned r = 0; r < nregs; ++r) {
			unsigned reg = (n + r) & 31u;
			unsigned src = reg == 0 ? v0_copy : reg;
			rv_v_op(e, 28, VI, 0, idx, 15); /* vmsleu.vi v0, idx, 15 */
			rv_v_op(e, 12, VV, tmp, src, idx); /* vrgather.vv tmp, src, idx */
			rv_put(e, rv_vop(23, VV, out, out, tmp) & ~rv_v_bit(25)); /* vmerge.vvm out, out, tmp, v0 */
			if (r + 1 < nregs)
				rv_v_op(e, 0, VI, idx, idx, 16); /* vadd.vi idx, idx, -16 (5-bit signed 16 == -16) */
		}
		if (out != d)
			rv_v_op(e, 23, VV, d, 0, out);
		return;
	}
	unsigned n_src = n, m_src = m;
	if (n == 0 || m == 0) {
		unsigned v0_copy = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, v0_copy, 0, 0);
		if (n == 0)
			n_src = v0_copy;
		if (m == 0)
			m_src = v0_copy;
	}
	unsigned idx = rv_v_scratch(e, &reserved), odd = rv_v_scratch(e, &reserved);
	unsigned a = rv_v_scratch(e, &reserved), b = rv_v_scratch(e, &reserved);
	unsigned out = d == 0 ? rv_v_scratch(e, &reserved) : d;
	rv_v_op(e, 20, MVV, idx, 0, 17); /* vid.v */
	rv_v_op(e, 9, VI, odd, idx, 1);
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	rv_v_op(e, 25, VI, 0, odd, 0); /* vmsne.vi v0, odd, 0 */
	if (h->id == C64_H_ZIP1 || h->id == C64_H_ZIP2) {
		rv_v_op(e, 40, VI, idx, idx, 1); /* vsrl.vi idx, idx, 1 */
		if (h->id == C64_H_ZIP2)
			rv_v_op(e, 0, VI, idx, idx, h->length / (2u * h->size));
	} else {
		rv_v_op(e, 9, VI, idx, idx, 30); /* vand.vi idx, idx, -2 */
		if (h->id == C64_H_TRN2)
			rv_v_op(e, 10, VI, idx, idx, 1); /* vor.vi idx, idx, 1 */
	}
	rv_v_op(e, 12, VV, a, n_src, idx);
	rv_v_op(e, 12, VV, b, m_src, idx);
	rv_put(e, rv_vop(23, VV, out, a, b) & ~rv_v_bit(25)); /* vmerge.vvm out, a, b, v0 */
	if (out != d)
		rv_v_op(e, 23, VV, d, 0, out);
}

static void emit_vshift(rv_emitter *e, unsigned fn, unsigned dst, unsigned src, unsigned amt) {
	if (amt < 32u) {
		rv_v_op(e, fn, VI, dst, src, amt);
	} else {
		rv_li(e, R_A0, amt);
		rv_v_op(e, fn, VX, dst, src, R_A0);
	}
}

void rv_v_shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size, bits = size * 8u;
	bool sat = h->id == C64_H_QSHL;
	bool unsign = (h->word & rv_v_bit(29)) != 0;
	bool round = (h->word & rv_v_bit(12)) != 0;
	if (d != 0 && (e->q_dirty & 1u))
		rv_v_context_mem(e, true, 0);
	reserved |= 1u;
	unsigned n_src = n, m_src = m;
	if (n == 0 || m == 0) {
		unsigned v0_copy = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, v0_copy, 0, 0);
		if (n == 0)
			n_src = v0_copy;
		if (m == 0)
			m_src = v0_copy;
	}
	unsigned sh = size == 1 ? m_src : rv_v_scratch(e, &reserved);
	unsigned left = rv_v_scratch(e, &reserved), right = rv_v_scratch(e, &reserved);
	unsigned r = rv_v_scratch(e, &reserved), zero = rv_v_scratch(e, &reserved);
	unsigned out = d == 0 ? rv_v_scratch(e, &reserved) : d;
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	if (sat && h->length == 8)
		rv_v_set_word(e, rv_v_m1_half_config(size), 0);
	if (size > 1) {
		rv_li(e, R_A0, bits - 8u);
		rv_v_op(e, 37, VX, sh, m_src, R_A0); /* vsll.vx */
		rv_v_op(e, 41, VX, sh, sh, R_A0);    /* vsra.vx */
	}
	rv_v_op(e, 23, VI, zero, 0, 0);
	rv_v_op(e, 37, VV, left, n_src, sh); /* vsll.vv */
	rv_li(e, R_A0, bits);
	rv_v_op(e, 27, VX, 0, sh, R_A0); /* vmslt.vx v0, sh, bits */
	rv_put(e, rv_vop(23, VV, left, zero, left) & ~rv_v_bit(25));
	if (sat) {
		unsigned chk = rv_v_scratch(e, &reserved);
		unsigned m_ovf = rv_v_scratch(e, &reserved);
		unsigned m_neg = rv_v_scratch(e, &reserved);
		unsigned m_ge = rv_v_scratch(e, &reserved);
		rv_v_op(e, unsign ? 40u : 41u, VV, chk, left, sh);
		rv_v_op(e, 25, VV, m_ovf, chk, n_src);
		rv_v_op(e, 25, VI, m_ge, n_src, 0);
		rv_v_op(e, 27, VX, 0, sh, R_A0);
		rv_v_op(e, 25, MVV, m_ovf, m_ovf, 0);
		rv_v_op(e, 24, MVV, m_ge, m_ge, 0);
		rv_v_op(e, 26, MVV, m_ovf, m_ovf, m_ge);
		rv_v_op(e, 27, VX, m_neg, sh, 0);
		rv_v_op(e, 24, MVV, 0, m_ovf, m_neg);
		rv_v_prep_vxsat(e);
		rv_v_op(e, 16, MVV, R_A1, 0, 16);
		if (unsign) {
			rv_put(e, rv_vop(23, VI, left, left, 31) & ~rv_v_bit(25));
		} else {
			emit_vshift(e, 41, chk, n_src, bits - 1u);
			rv_li(e, R_A2, (UINT64_C(1) << (bits - 1u)) - 1u);
			rv_v_op(e, 11, VX, chk, chk, R_A2);
			rv_put(e, rv_vop(23, VV, left, left, chk) & ~rv_v_bit(25));
		}
		rv_v_flush_vxsat_or(e, R_A1);
		rv_li(e, R_A0, bits);
	}
	rv_v_op(e, 3, VI, r, sh, 0); /* vrsub.vi r, sh, 0 => r = -sh */
	if (!round) {
		if (unsign) {
			rv_v_op(e, 40, VV, right, n_src, r); /* vsrl.vv */
			rv_v_op(e, 26, VX, 0, r, R_A0);      /* vmsltu.vx v0, r, bits */
			rv_put(e, rv_vop(23, VV, right, zero, right) & ~rv_v_bit(25));
		} else {
			rv_li(e, R_A1, bits - 1u);
			rv_v_op(e, 4, VX, r, r, R_A1);       /* vminu.vx r, r, bits - 1 */
			rv_v_op(e, 41, VV, right, n_src, r); /* vsra.vv */
		}
	} else {
		rv_v_set_vxrm(e, 0); /* vxrm = rnu */
		rv_v_op(e, unsign ? 42u : 43u, VV, right, n_src, r); /* vssrl.vv / vssra.vv */
		rv_v_op(e, 26, VX, 0, r, R_A0);                      /* vmsltu.vx v0, r, bits */
		rv_put(e, rv_vop(23, VV, right, zero, right) & ~rv_v_bit(25));
		if (unsign) {
			unsigned t = rv_v_scratch(e, &reserved);
			rv_li(e, R_A1, bits - 1u);
			rv_v_op(e, 40, VX, t, n_src, R_A1); /* (n >> (bits - 1)) & 1 */
			rv_v_op(e, 24, VX, 0, r, R_A0);     /* vmseq.vx v0, r, bits */
			rv_put(e, rv_vop(23, VV, right, right, t) & ~rv_v_bit(25));
		}
	}
	rv_v_op(e, 27, VX, 0, sh, 0); /* vmslt.vx v0, sh, 0 */
	rv_put(e, rv_vop(23, VV, out, left, right) & ~rv_v_bit(25));
	if (out != d)
		rv_v_op(e, 23, VV, d, 0, out);
}

void rv_v_qshl_imm_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, size = h->size, bits = size * 8u, sh = h->shift;
	bool dst_unsign = (h->word & rv_v_bit(29)) != 0;
	bool src_unsign = dst_unsign && ((h->word & rv_v_bit(12)) != 0);
	if (sh == 0 && (src_unsign || !dst_unsign)) {
		if (d != n)
			rv_v_op(e, 23, VV, d, 0, n);
		return;
	}
	if (d != 0 && (e->q_dirty & 1u))
		rv_v_context_mem(e, true, 0);
	reserved |= 1u;
	unsigned n_src = n;
	if (n == 0) {
		n_src = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, n_src, 0, 0);
	}
	unsigned out = (d == 0 || d == n_src) ? rv_v_scratch(e, &reserved) : d;
	unsigned tmp = rv_v_scratch(e, &reserved);
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	if (h->length == 8)
		rv_v_set_word(e, rv_v_m1_half_config(size), 0);
	rv_v_prep_vxsat(e);
	if (sh == 0) {
		rv_v_op(e, 27, VX, 0, n_src, 0);
		rv_v_op(e, 16, MVV, R_A1, 0, 16);
		rv_put(e, rv_vop(23, VI, out, n_src, 0) & ~rv_v_bit(25));
	} else if (src_unsign) {
		emit_vshift(e, 40, tmp, n_src, bits - sh);
		emit_vshift(e, 37, out, n_src, sh);
		rv_v_op(e, 25, VI, 0, tmp, 0);
		rv_v_op(e, 16, MVV, R_A1, 0, 16);
		rv_put(e, rv_vop(23, VI, out, out, 31) & ~rv_v_bit(25));
	} else if (dst_unsign) {
		emit_vshift(e, 40, tmp, n_src, bits - sh);
		emit_vshift(e, 37, out, n_src, sh);
		rv_v_op(e, 25, VI, 0, tmp, 0);
		rv_v_op(e, 16, MVV, R_A1, 0, 16);
		rv_put(e, rv_vop(23, VI, out, out, 31) & ~rv_v_bit(25));
		rv_v_op(e, 27, VX, 0, n_src, 0);
		rv_put(e, rv_vop(23, VI, out, out, 0) & ~rv_v_bit(25));
	} else {
		unsigned sat = rv_v_scratch(e, &reserved);
		emit_vshift(e, 37, out, n_src, sh);
		emit_vshift(e, 41, tmp, out, sh);
		rv_v_op(e, 25, VV, 0, tmp, n_src);
		rv_v_op(e, 16, MVV, R_A1, 0, 16);
		emit_vshift(e, 41, sat, n_src, bits - 1u);
		rv_li(e, R_A0, (UINT64_C(1) << (bits - 1u)) - 1u);
		rv_v_op(e, 11, VX, sat, sat, R_A0);
		rv_put(e, rv_vop(23, VV, out, out, sat) & ~rv_v_bit(25));
	}
	rv_v_flush_vxsat_or(e, R_A1);
	if (out != d)
		rv_v_op(e, 23, VV, d, 0, out);
}

void rv_v_sqdmull_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size;
	bool elem = h->id == C64_H_SQDMULL_ELEM;
	unsigned op = elem ? ((h->word >> 14) & 3u) : ((h->word >> 13) & 3u);
	unsigned skip = h->length == 16 ? 8u / size : 0u;
	if (d != 0 && (e->q_dirty & 1u))
		rv_v_context_mem(e, true, 0);
	reserved |= 1u;
	unsigned n_src = n, m_src = m, d_src = d;
	if (n == 0 || m == 0 || (op != 2u && d == 0)) {
		unsigned v0_copy = rv_v_scratch(e, &reserved);
		rv_v_config(e, 8);
		rv_v_op(e, 23, VV, v0_copy, 0, 0);
		if (n == 0)
			n_src = v0_copy;
		if (m == 0)
			m_src = v0_copy;
		if (op != 2u && d == 0)
			d_src = v0_copy;
	}
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	unsigned lhs = n_src, rhs = m_src;
	if (skip || elem)
		rv_v_config(e, size);
	if (skip) {
		lhs = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, lhs, n_src, skip);
	}
	if (elem) {
		rhs = rv_v_scratch(e, &reserved);
		rv_v_op(e, 12, VI, rhs, m_src, h->lane_index);
	} else if (skip) {
		rhs = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, rhs, m_src, skip);
	}
	unsigned prod = rv_v_scratch(e, &reserved);
	rv_v_set_word(e, rv_v_half_config(size), 0);
	rv_v_op(e, 59, MVV, prod, lhs, rhs); /* vwmul.vv */
	rv_v_config(e, 2u * size);
	rv_v_op(e, 37, VI, prod, prod, 1); /* vsll.vi 1 */
	rv_li(e, R_A0, size == 4 ? (UINT64_C(1) << 63) : UINT64_C(0xffffffff80000000));
	rv_v_op(e, 24, VX, 0, prod, R_A0); /* vmseq.vx v0, prod, INT2N_MIN */
	rv_v_op(e, 16, MVV, R_A1, 0, 16);  /* vcpop.m a1, v0 */
	rv_li(e, R_A0, size == 4 ? UINT64_C(0x7fffffffffffffff) : UINT64_C(0x7fffffff));
	rv_put(e, rv_vop(23, VX, prod, prod, R_A0) & ~rv_v_bit(25));
	rv_v_prep_vxsat(e);
	if (op == 2u) {
		rv_v_op(e, 23, VV, d, 0, prod);
	} else {
		rv_v_op(e, op == 1u ? 35u : 33u, VV, d, d_src, prod);
	}
	rv_v_flush_vxsat_or(e, R_A1);
}

static void emit_vwmul_bytes(rv_emitter *e, unsigned dst, unsigned a, unsigned b,
							bool a_uns, bool b_uns) {
	if (a_uns && b_uns)
		rv_v_op(e, 56, MVV, dst, a, b);      /* vwmulu.vv */
	else if (!a_uns && !b_uns)
		rv_v_op(e, 59, MVV, dst, a, b);      /* vwmul.vv */
	else if (a_uns)
		rv_v_op(e, 58, MVV, dst, b, a);      /* vwmulsu.vv (vs2=signed b, vs1=unsigned a) */
	else
		rv_v_op(e, 58, MVV, dst, a, b);      /* vwmulsu.vv (vs2=signed a, vs1=unsigned b) */
}

static void emit_dot_half(rv_emitter *e, unsigned dst, unsigned prod, unsigned hi, unsigned rfn) {
	rv_v_config(e, 4);
	rv_v_op(e, rfn, VI, hi, prod, 16);
	rv_v_op(e, 37, VI, dst, prod, 16);
	rv_v_op(e, rfn, VI, dst, dst, 16);
	rv_v_op(e, 0, VV, dst, dst, hi);
	rv_v_op(e, 15, VI, hi, dst, 1);
	rv_v_op(e, 0, VV, dst, dst, hi);
	rv_v_op(e, 15, VI, hi, dst, 2);
	rv_v_op(e, 14, VI, dst, hi, 1);
}

void rv_v_dot_mmla_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_MMLA) {
		bool a_uns = (h->word & rv_v_bit(29)) != 0 || (h->word & rv_v_bit(11)) != 0;
		bool b_uns = (h->word & rv_v_bit(29)) != 0;
		unsigned red_fn = (a_uns && b_uns) ? 48u : 49u; /* vwredsumu.vs / vwredsum.vs */
		unsigned r1 = rv_v_scratch(e, &reserved), c1 = rv_v_scratch(e, &reserved);
		unsigned p0 = rv_v_scratch(e, &reserved), p1 = rv_v_scratch(e, &reserved);
		unsigned p2 = rv_v_scratch(e, &reserved), p3 = rv_v_scratch(e, &reserved);
		rv_v_config(e, 8);
		rv_v_op(e, 15, VI, r1, n, 1); /* row 1 */
		rv_v_op(e, 15, VI, c1, m, 1); /* col 1 */
		rv_v_set_word(e, rv_v_half_config(1), 0);
		emit_vwmul_bytes(e, p0, n, m, a_uns, b_uns);
		emit_vwmul_bytes(e, p1, n, c1, a_uns, b_uns);
		emit_vwmul_bytes(e, p2, r1, m, a_uns, b_uns);
		emit_vwmul_bytes(e, p3, r1, c1, a_uns, b_uns);
		rv_v_config(e, 2);
		rv_v_op(e, 23, VI, r1, 0, 0);        /* zero scalar init (reused across all 4 reductions) */
		rv_v_op(e, red_fn, VV, c1, p0, r1);  /* c1[0] = dot(0, 0) */
		rv_v_op(e, red_fn, VV, p0, p1, r1);  /* p0[0] = dot(0, 1) */
		rv_v_op(e, red_fn, VV, p1, p2, r1);  /* p1[0] = dot(1, 0) */
		rv_v_op(e, red_fn, VV, p2, p3, r1);  /* p2[0] = dot(1, 1) */
		rv_v_config(e, 4);
		rv_v_op(e, 14, VI, c1, p0, 1); /* c1[0..1] = [dot(0,0), dot(0,1)] */
		rv_v_op(e, 14, VI, p1, p2, 1); /* p1[0..1] = [dot(1,0), dot(1,1)] */
		rv_v_op(e, 14, VI, c1, p1, 2); /* c1[0..3] */
		rv_v_op(e, 0, VV, d, d, c1);
		return;
	}
	bool elem = h->id == C64_H_DOT_ELEM || h->id == C64_H_USDOT_ELEM;
	bool is_us = h->id == C64_H_USDOT || h->id == C64_H_USDOT_ELEM;
	bool a_uns = is_us ? (!elem || (h->word & rv_v_bit(23)) != 0) : ((h->word & rv_v_bit(29)) != 0);
	bool b_uns = is_us ? !a_uns : a_uns;
	unsigned rfn = (a_uns && b_uns) ? 40u : 41u; /* vsrl.vi / vsra.vi */
	unsigned m_src = elem ? rv_v_bcast_get(e, m, h->lane_index, 4, &reserved) : m;
	if (h->length == 16) {
		unsigned n_hi = rv_v_scratch(e, &reserved);
		unsigned m_hi = elem ? m_src : (m == n ? n_hi : rv_v_scratch(e, &reserved));
		unsigned p0 = rv_v_scratch(e, &reserved);
		unsigned p1 = rv_v_scratch(e, &reserved);
		unsigned hi = rv_v_scratch(e, &reserved);
		rv_v_config(e, 8);
		rv_v_op(e, 15, VI, n_hi, n, 1);
		if (!elem && m != n)
			rv_v_op(e, 15, VI, m_hi, m, 1);
		rv_v_set_word(e, rv_v_half_config(1), 0);
		emit_vwmul_bytes(e, p0, n, m_src, a_uns, b_uns);
		emit_vwmul_bytes(e, p1, n_hi, m_hi, a_uns, b_uns);
		emit_dot_half(e, n_hi, p0, hi, rfn);
		emit_dot_half(e, p0, p1, hi, rfn);
		rv_v_op(e, 14, VI, n_hi, p0, 2);
		rv_v_op(e, 0, VV, d, d, n_hi);
		return;
	}
	unsigned lo = rv_v_scratch(e, &reserved), hi = rv_v_scratch(e, &reserved);
	unsigned p0 = rv_v_scratch(e, &reserved);
	rv_v_set_word(e, rv_v_half_config(1), 0);
	emit_vwmul_bytes(e, p0, n, m_src, a_uns, b_uns);
	emit_dot_half(e, lo, p0, hi, rfn);
	rv_v_op(e, 0, VV, d, d, lo);
}

bool rv_v_ins_element_emit(rv_emitter *e, const c64_helper *h) {
	unsigned size = h->size, rd = h->rd, rn = h->rn;
	if ((size != 4 && size != 8))
		return false;
	unsigned lanes = 16u / size;
	if (h->lane_index >= lanes || h->second >= lanes)
		return false;
	/* Fast 64-bit upper-half insert via vslideup.vi without touching v0. */
	if (rv_has(e, C64_RVV) && size == 8 && h->lane_index == 1 && h->second <= 1 &&
		!(e->f_dirty & (rv_v_bit(rn) | rv_v_bit(rd))) &&
		(e->q_loaded & (rv_v_bit(rn) | rv_v_bit(rd)))) {
		rv_v_config(e, 8);
		rv_v_load(e, rn);
		rv_v_load(e, rd);
		unsigned src = rn;
		if (h->second == 1 || rd == rn) {
			uint32_t reserved = rv_v_bit(rn) | rv_v_bit(rd);
			src = rv_v_scratch(e, &reserved);
			if (h->second == 1)
				rv_v_op(e, 15, VI, src, rn, 1); /* vslidedown.vi src, rn, 1 */
			else
				rv_v_op(e, 23, VV, src, 0, rn); /* vmv.v.v src, rn */
		}
		rv_v_op(e, 14, VI, rd, src, 1); /* vslideup.vi rd, src, 1 */
		rv_v_bcast_inv(e, rv_v_bit(rd));
		e->q_loaded |= rv_v_bit(rd);
		e->q_dirty |= rv_v_bit(rd);
		e->f_loaded &= ~rv_v_bit(rd);
		e->f_dirty &= ~rv_v_bit(rd);
		return true;
	}
	/* In-register RVV lane insert from scalar FP register (e.g. mov vD.s[1..3], vN.s[0]):
		avoids flushing vD to ctx->v[] and eliminates the fsw->vle store-to-load stall. */
	bool src_in_f = h->second == 0 && e->f_reg[rn] && (e->f_loaded & rv_v_bit(rn)) &&
					(bool)(e->f_double & rv_v_bit(rn)) == (size == 8);
	bool src_in_q = h->second == 0 && (e->q_loaded & rv_v_bit(rn)) && !(e->f_dirty & rv_v_bit(rn));
	if (rv_has(e, C64_RVV) && (src_in_f || src_in_q)) {
		if (e->f_dirty & rv_v_bit(rd)) {
			if (e->f_reg[rd] && (bool)(e->f_double & rv_v_bit(rd)) == (size == 8)) {
				rv_v_config(e, size);
				rv_v_op(e, 23, VI, rd, 0, 0); /* vmv.v.i rd, 0 */
				rv_put(e, rv_vop(16, FVF, rd, 0, e->f_reg[rd])); /* vfmv.s.f rd, f_reg[rd] */
				e->f_dirty &= ~rv_v_bit(rd);
				e->q_loaded |= rv_v_bit(rd);
			} else {
				rv_v_flush_scalar_one(e, rd);
				e->q_loaded &= ~rv_v_bit(rd);
				rv_v_load(e, rd);
			}
		} else {
			rv_v_load(e, rd);
		}
		if (h->lane_index == 0) {
			rv_v_set_word(e, rv_v_one_config(size), 0);
			if (src_in_f) {
				rv_put(e, rv_vop(16, FVF, rd, 0, e->f_reg[rn])); /* vfmv.s.f rd, f_reg[rn] */
			} else if (rn != rd) {
				rv_v_op(e, 23, VV, rd, 0, rn); /* vmv.v.v rd, rn (vl=1, tu) */
			}
		} else {
			unsigned src;
			if (src_in_f) {
				uint32_t reserved = rv_v_bit(rd);
				src = rv_v_scratch(e, &reserved);
				rv_v_set_word(e, rv_v_vl_config(size, h->lane_index + 1u),
							(h->lane_index + 1u == lanes) ? size : 0u);
				rv_put(e, rv_vop(16, FVF, src, 0, e->f_reg[rn])); /* vfmv.s.f src, f_reg[rn] */
			} else {
				rv_v_set_word(e, rv_v_vl_config(size, h->lane_index + 1u),
							(h->lane_index + 1u == lanes) ? size : 0u);
				src = rn;
				if (rn == rd) {
					uint32_t reserved = rv_v_bit(rd);
					src = rv_v_scratch(e, &reserved);
					rv_v_op(e, 23, VV, src, 0, rn);
				}
			}
			rv_v_op(e, 14, VI, rd, src, h->lane_index); /* vslideup.vi rd, src, lane_index (tu) */
		}
		rv_v_bcast_inv(e, rv_v_bit(rd));
		e->q_loaded |= rv_v_bit(rd);
		e->q_dirty |= rv_v_bit(rd);
		e->f_loaded &= ~rv_v_bit(rd);
		e->f_dirty &= ~rv_v_bit(rd);
		return true;
	}
	/* Direct scalar-FP store into ctx->v[rd][lane_index]: avoids flushing rn
		and eliminates the fsw->lw store-to-load forwarding stall. */
	if (src_in_f) {
		rv_v_flush_scalar_one(e, rd);
		rv_v_flush_one(e, rd);
		rv_put(e, rv_s(RV_FSTORE, size == 8 ? 3u : 2u, rv_ctx(e), e->f_reg[rn],
						rv_v_vec_offset(rd) + (int)(h->lane_index * size)));
		rv_v_bcast_inv(e, rv_v_bit(rd));
		e->q_loaded &= ~rv_v_bit(rd);
		e->q_dirty &= ~rv_v_bit(rd);
		e->f_loaded &= ~rv_v_bit(rd);
		e->f_dirty &= ~rv_v_bit(rd);
		return true;
	}
	return false;
}


