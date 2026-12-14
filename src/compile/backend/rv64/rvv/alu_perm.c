#include "compile/backend/rv64/rvv/internal.h"

void rv_v_reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved) {
	/* With tail-undisturbed vtype the zero seed is also the complete
		scalar destination, including the inactive upper lanes. */
	if (h->length == 16 && h->rd != h->rn && h->id != C64_H_UMINV) {
		rv_v_op(e, 23, VI, h->rd, 0, 0);
		rv_v_op(e, h->id == C64_H_UMAXV ? 6u : 0u, MVV, h->rd, h->rn, h->rd);
		return;
	}
	unsigned tmp = rv_v_scratch(e, &reserved);
	if (h->length == 8 && h->id != C64_H_ADDP_SCALAR) {
		rv_put(e, rv_v_half_config(size));
		e->q_size = 0;
	}
	rv_v_op(e, 23, VI, tmp, 0, h->id == C64_H_UMINV ? 31u : 0u);
	unsigned fn = h->id == C64_H_UMINV ? 4 : h->id == C64_H_UMAXV ? 6 : 0;
	rv_v_op(e, fn, MVV, tmp, h->rn, tmp);
	rv_v_op(e, 16, MVV, R_A0, tmp, 0); /* vmv.x.s */
	rv_v_config(e, size);
	rv_v_op(e, 23, VI, h->rd, 0, 0);
	rv_v_op(e, 16, MVX, h->rd, 0, R_A0); /* vmv.s.x leaves the other lanes zero */
}
void rv_v_pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned idx = rv_v_scratch(e, &reserved), odd = rv_v_scratch(e, &reserved);
	unsigned a = rv_v_scratch(e, &reserved), b = rv_v_scratch(e, &reserved);
	unsigned fn = h->id == C64_H_UMAXP ? 6 : h->id == C64_H_UMINP ? 4 : 0;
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
		rv_put(e, rv_v_half_config(size));
		rv_v_op(e, 44, VI, dst, n, 0); /* vnsrl.wi */
		e->q_size = 0;
	} else if (h->id == C64_H_SHRN) {
		unsigned src = n;
		unsigned sh = h->shift;
		if (h->word & rv_v_bit(11)) {
			/* RSHRN/RSHRN2: exact rounding shift right at 2*size, then truncate. */
			src = rv_v_scratch(e, &reserved);
			rv_v_config(e, 2u * size);
			rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, 42, VX, src, n, R_A0); /* vssrl.vx */
			} else {
				rv_v_op(e, 42, VI, src, n, sh); /* vssrl.vi */
			}
			sh = 0;
		}
		rv_put(e, rv_v_half_config(size));
		if (sh >= 32u) {
			rv_li(e, R_A0, sh);
			rv_v_op(e, 44, VX, dst, src, R_A0);
		} else {
			rv_v_op(e, 44, VI, dst, src, sh);
		}
		e->q_size = 0;
	} else if (h->id == C64_H_ADDHN) {
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_config(e, 2u * size);
		rv_v_op(e, (h->word & rv_v_bit(13)) ? 2u : 0u, VV, t, n, m); /* vsub.vv / vadd.vv */
		if (h->word & rv_v_bit(29)) {
			rv_li(e, R_A0, UINT64_C(1) << (bits - 1u));
			rv_v_op(e, 0, VX, t, t, R_A0); /* vadd.vx + half */
		}
		rv_put(e, rv_v_half_config(size));
		if (bits >= 32u) {
			rv_li(e, R_A0, bits);
			rv_v_op(e, 44, VX, dst, t, R_A0);
		} else {
			rv_v_op(e, 44, VI, dst, t, bits);
		}
		e->q_size = 0;
	} else if (h->id == C64_H_QXTN) {
		bool unsign = (h->word & rv_v_bit(29)) != 0;
		bool sqxtun = ((h->word >> 13) & 3u) == 1u;
		if (sqxtun) {
			unsigned tmp = rv_v_scratch(e, &reserved), mask = rv_v_scratch(e, &reserved);
			rv_v_config(e, 2u * size);
			rv_v_op(e, 27, VX, mask, n, 0); /* vmslt.vx mask, n, 0 */
			rv_v_op(e, 16, MVV, R_A1, mask, 16); /* vcpop.m a1, mask */
			rv_v_op(e, 7, VX, tmp, n, 0); /* vmax.vx tmp, n, 0 */
			rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
			rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
			rv_put(e, rv_v_half_config(size));
			rv_v_op(e, 46, VI, dst, tmp, 0); /* vnclipu.wi */
			e->q_size = 0;
			rv_v_flush_vxsat_or(e, R_A1);
		} else {
			rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
			rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
			rv_put(e, rv_v_half_config(size));
			rv_v_op(e, unsign ? 46u : 47u, VI, dst, n, 0); /* vnclipu.wi / vnclip.wi */
			e->q_size = 0;
			rv_v_flush_vxsat_or(e, 0);
		}
	} else { /* C64_H_QSHRN */
		bool round = (h->word & rv_v_bit(11)) != 0;
		bool dst_unsign = (h->word & rv_v_bit(29)) != 0;
		bool src_unsign = dst_unsign && ((h->word & rv_v_bit(12)) != 0);
		unsigned sh = h->shift;
		if (dst_unsign && !src_unsign) {
			unsigned tmp = rv_v_scratch(e, &reserved), mask = rv_v_scratch(e, &reserved);
			rv_v_config(e, 2u * size);
			if (round)
				rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
			unsigned sfn = round ? 43u : 41u; /* vssra / vsra */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, sfn, VX, tmp, n, R_A0);
			} else {
				rv_v_op(e, sfn, VI, tmp, n, sh);
			}
			rv_v_op(e, 27, VX, mask, tmp, 0); /* vmslt.vx mask, tmp, 0 */
			rv_v_op(e, 16, MVV, R_A1, mask, 16);
			rv_v_op(e, 7, VX, tmp, tmp, 0); /* vmax.vx tmp, tmp, 0 */
			rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
			rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
			rv_put(e, rv_v_half_config(size));
			rv_v_op(e, 46, VI, dst, tmp, 0); /* vnclipu.wi */
			e->q_size = 0;
			rv_v_flush_vxsat_or(e, R_A1);
		} else {
			rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a));
			rv_put(e, rv_csr(0, 5, 0, 0x009));
			rv_put(e, rv_v_half_config(size));
			unsigned fn = src_unsign ? 46u : 47u; /* vnclipu / vnclip */
			if (sh >= 32u) {
				rv_li(e, R_A0, sh);
				rv_v_op(e, fn, VX, dst, n, R_A0);
			} else {
				rv_v_op(e, fn, VI, dst, n, sh);
			}
			e->q_size = 0;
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
		if (skip || m == d) {
			m = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, m, h->rm, skip);
		}
		rv_put(e, rv_v_half_config(h->size));
		bool sub = (h->word & rv_v_bit(13)) != 0;
		unsigned fn = sub ? (unsign ? 54u : 55u) : (unsign ? 52u : 53u); /* vwsubu/vwsub/vwaddu/vwadd .wv */
		rv_v_op(e, fn, MVV, d, n, m);
		e->q_size = 0;
		rv_v_config(e, 2u * h->size);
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
		rv_put(e, rv_v_half_config(h->size));
		rv_v_op(e, unsign ? 50u : 51u, MVV, dst, hi, lo); /* vwsubu.vv / vwsub.vv */
		e->q_size = 0;
		rv_v_config(e, 2u * h->size);
		if (h->id == C64_H_ABAL)
			rv_v_op(e, 0, VV, d, d, dst);
		return;
	}
	if (skip || n == d) {
		n = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, n, h->rn, skip);
	}
	if (m == h->rn)
		m = n;
	else if (skip || m == d) {
		m = rv_v_scratch(e, &reserved);
		rv_v_op(e, 15, VI, m, h->rm, skip);
	}
	if (h->id == C64_H_UMLAL && (h->word & rv_v_bit(13))) {
		/* UMLSL / SMLSL: multiply long into scratch then subtract from d. */
		unsigned p = rv_v_scratch(e, &reserved);
		rv_put(e, rv_v_half_config(h->size));
		rv_v_op(e, unsign ? 56u : 59u, MVV, p, n, m);
		e->q_size = 0;
		rv_v_config(e, 2u * h->size);
		rv_v_op(e, 2, VV, d, d, p);
		return;
	}
	rv_put(e, rv_v_half_config(h->size));
	unsigned fn;
	switch (h->id) {
	case C64_H_UMLAL: fn = unsign ? 60u : 61u; break; /* vwmaccu.vv / vwmacc.vv */
	case C64_H_UMULL: fn = 56u; break;                /* vwmulu.vv */
	case C64_H_SMULL: fn = 59u; break;                /* vwmul.vv */
	case C64_H_UADDL: fn = unsign ? 48u : 49u; break; /* vwaddu.vv / vwadd.vv */
	default: fn = unsign ? 50u : 51u; break;          /* C64_H_SSUBL: vwsubu.vv / vwsub.vv */
	}
	rv_v_op(e, fn, MVV, d, n, m);
	e->q_size = 0;
	rv_v_config(e, 2u * h->size);
}

void rv_v_elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM) {
		bool round = h->id == C64_H_QDMULH ? ((h->word & rv_v_bit(29)) != 0)
											: ((h->word & rv_v_bit(12)) != 0);
		unsigned rhs = m;
		if (h->id == C64_H_QDMULH_ELEM) {
			rhs = rv_v_scratch(e, &reserved);
			rv_v_op(e, 12, VI, rhs, m, h->lane_index); /* vrgather.vi */
		}
		rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a)); /* vxrm = rnu / rdn */
		rv_put(e, rv_csr(0, 5, 0, 0x009));               /* vxsat = 0 */
		if (h->length == 8) {
			rv_put(e, rv_v_m1_half_config(h->size));
			e->q_size = 0;
		}
		rv_v_op(e, 39, VV, d, n, rhs); /* vsmul.vv */
		rv_v_flush_vxsat_or(e, 0);
		return;
	}
	unsigned rhs = rv_v_scratch(e, &reserved);
	rv_v_op(e, 12, VI, rhs, m, h->lane_index); /* vrgather.vi */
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
			rv_put(e, rv_v_half_config(h->size));
			rv_v_op(e, unsign ? 56u : 59u, MVV, p, n, rhs);
			e->q_size = 0;
			rv_v_config(e, 2u * h->size);
			rv_v_op(e, 2, VV, d, d, p);
		} else {
			rv_put(e, rv_v_half_config(h->size));
			unsigned fn = h->id == C64_H_VMUL_ELEM ? (unsign ? 56u : 59u)
													: (unsign ? 60u : 61u);
			rv_v_op(e, fn, MVV, d, n, rhs);
			e->q_size = 0;
			rv_v_config(e, 2u * h->size);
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

void rv_v_shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size, bits = size * 8u;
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
		rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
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


