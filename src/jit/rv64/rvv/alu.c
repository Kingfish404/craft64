#include "jit/rv64/rvv/internal.h"

static void reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved) {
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
static void pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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
static void unzip(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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


static void narrow_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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

static void widen_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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

static void elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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

static void permute_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64) {
		unsigned box = h->id == C64_H_REV64 ? 8u : h->id == C64_H_REV32 ? 4u : 2u;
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

static void shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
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


static void read_low64(rv_emitter *e, unsigned q, unsigned dst) {
	if (q < 8 && (e->f_loaded & rv_v_bit(q)) &&
		((e->f_double | e->f_dirty) & rv_v_bit(q))) {
		/* A scalar S write clears bits 63:32, a clean FLW cache fill
			leaves those bits in the backing guest context. */
		bool dbl = (e->f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, dst, 10u + q, 0));
		if (!dbl)
			rv_extend(e, dst, dst, 32, false);
	} else {
		rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), rv_v_vec_offset(q)));
	}
}

void rv_v_alu_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	if (h->length == 8 &&
		(h->id == C64_H_VAND || h->id == C64_H_VBIC || h->id == C64_H_VORR ||
		h->id == C64_H_VEOR || h->id == C64_H_VNOT) &&
		!(e->q_loaded & (rv_v_bit(n) | (h->id == C64_H_VNOT ? 0u : rv_v_bit(m))))) {
		read_low64(e, n, R_T0);
		if (h->id != C64_H_VNOT)
			read_low64(e, m, R_T1);
		switch (h->id) {
		case C64_H_VAND: rv_alu(e, R_A0, 7, R_T0, R_T1, 0); break;
		case C64_H_VORR: rv_alu(e, R_A0, 6, R_T0, R_T1, 0); break;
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
		if (d < 8) {
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, 10u + d, R_A0, 0));
			e->q_loaded &= ~rv_v_bit(d);
			e->q_dirty &= ~rv_v_bit(d);
			e->f_loaded |= (uint8_t)rv_v_bit(d);
			e->f_dirty |= (uint8_t)rv_v_bit(d);
			e->f_double |= (uint8_t)rv_v_bit(d);
			e->f_ever_used = true;
		} else {
			int off = rv_v_vec_offset(d);
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
			e->q_loaded &= ~rv_v_bit(d);
			e->q_dirty &= ~rv_v_bit(d);
		}
		return;
	}
	unsigned size = h->size;
	if (h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_MSL || h->id == C64_H_VFIMM_S)
		size = 4;
	if (h->id == C64_H_MOVI_H)
		size = 2;
	if (h->id == C64_H_ADDP_SCALAR || h->id == C64_H_MOVI_D || h->id == C64_H_VFIMM_D)
		size = 8;
	if (h->id == C64_H_CNT || h->id == C64_H_EXT || h->id == C64_H_TBL || h->id == C64_H_TBX)
		size = 1;
	if ((h->id >= C64_H_VAND && h->id <= C64_H_VEOR) || h->id == C64_H_VNOT ||
		h->id == C64_H_BIT || h->id == C64_H_BIF || h->id == C64_H_BSL)
		size = e->q_size ? e->q_size : 1;
	rv_v_config(e, size);
	uint32_t reads = h->effects.read_vec, reserved = reads | rv_v_bit(d);
	while (reads) {
		unsigned rq = (unsigned)__builtin_ctz(reads);
		if (rq < 8 && (e->f_dirty & rv_v_bit(rq))) {
			rv_v_flush_scalar_one(e, rq);
			e->q_loaded &= ~rv_v_bit(rq);
		}
		rv_v_load(e, rq);
		reads &= reads - 1;
	}
	switch (h->id) {
	case C64_H_UZP1:
	case C64_H_UZP2:
		unzip(e, h, reserved);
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
		permute_emit(e, h, reserved);
		break;
	case C64_H_XTN:
	case C64_H_SHRN:
	case C64_H_ADDHN:
	case C64_H_QXTN:
	case C64_H_QSHRN:
		narrow_emit(e, h, reserved);
		break;
	case C64_H_UMLAL:
	case C64_H_UMULL:
	case C64_H_SMULL:
	case C64_H_UADDW:
	case C64_H_UADDL:
	case C64_H_SSUBL:
	case C64_H_UABDL:
	case C64_H_ABAL:
		widen_emit(e, h, reserved);
		break;
	case C64_H_VMUL_ELEM:
	case C64_H_MLA_ELEM:
	case C64_H_QDMULH:
	case C64_H_QDMULH_ELEM:
		elem_int_emit(e, h, reserved);
		break;
	case C64_H_USHL:
		shift_var_emit(e, h, reserved);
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
		if (h->length == 8) {
			rv_put(e, rv_v_m1_half_config(size));
			e->q_size = 0;
		} else {
			rv_v_config(e, size);
		}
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
			rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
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
				rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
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
		rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
		if (scalar) {
			rv_put(e, rv_v_one_config(size));
			e->q_size = 0;
		} else if (h->length == 8) {
			rv_put(e, rv_v_m1_half_config(size));
			e->q_size = 0;
		}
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
	case C64_H_VRBIT: {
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
		rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a)); /* vxrm = rnu / rdn */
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
	case C64_H_VFCMP_ZERO: {
		if (e->q_dirty & 1u)
			rv_v_context_mem(e, true, 0);
		e->q_loaded &= ~1u;
		e->q_dirty &= ~1u;
		reserved |= 1u;
		unsigned z = rv_v_scratch(e, &reserved);
		unsigned out = d == 0 ? rv_v_scratch(e, &reserved) : d;
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			e->fpcr_checked = true;
		}
		if (h->length == 8) {
			rv_put(e, rv_v_two_s_config());
			e->q_size = 0;
		}
		rv_v_op(e, 23, VI, z, 0, 0);
		if (h->id == C64_H_VFCMEQ)
			rv_v_op(e, 24, FVV, 0, n, m);
		else if (h->id == C64_H_VFCMEQ_ZERO)
			rv_v_op(e, (h->word & rv_v_bit(29)) ? 25u : 24u, FVV, 0, n, z);
		else if (h->id == C64_H_VFCMP_REG)
			rv_v_op(e, (h->word & rv_v_bit(23)) ? 27u : 25u, FVV, 0, m, n);
		else {
			bool less = (h->word & rv_v_bit(13)) != 0;
			bool eq = (h->word & rv_v_bit(29)) != 0;
			if (less)
				rv_v_op(e, 27, FVV, 0, n, z);
			else
				rv_v_op(e, eq ? 25u : 27u, FVV, 0, z, n);
		}
		rv_put(e, rv_csr(R_A0, 2, 0, 1));
		e->scalar_fp_pending = false;
		e->rvv_fp_pending = false;
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_put(e, rv_vop(23, VI, out, z, 31) & ~rv_v_bit(25)); /* vmerge.vim out, z, -1, v0 */
		if (d == 0)
			rv_v_op(e, 23, VV, 0, 0, out);
		break;
	}
	case C64_H_VSCVTF:
	case C64_H_VUCVTF:
		if (h->id == C64_H_VUCVTF && (h->word & rv_v_bit(23))) {
			rv_v_floating(e, h, i, reserved);
			break;
		}
		if (!e->fpcr_checked) {
			struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
			if (!vc)
				return;
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			e->fpcr_checked = true;
		}
		if (h->length == 8) {
			rv_put(e, rv_v_two_s_config());
			e->q_size = 0;
		}
		rv_v_op(e, 18, FVV, d, n, h->id == C64_H_VSCVTF ? 3u : 2u);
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
		bool direct_dst = !(e->q_dirty & rv_v_bit(d)) && d != n;
		unsigned result = direct_dst ? d : rv_v_scratch(e, &reserved);
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return;
		if (!e->fpcr_checked) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			e->fpcr_checked = true;
		}
		if (h->length == 8) {
			rv_put(e, rv_v_two_s_config());
			e->q_size = 0;
		}
		unsigned frm = mode == 1u ? 3u : mode == 2u ? 2u : mode == 4u ? 4u : 0u;
		if (frm)
			rv_put(e, rv_csr(0, 5, frm, 2)); /* fsrmi rup / rdn / rmm */
		rv_v_op(e, 18, FVV, result, n, vs1);
		if (frm)
			rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi rne */
		rv_put(e, rv_csr(R_A0, 2, 0, 1));
		e->scalar_fp_pending = false;
		e->rvv_fp_pending = false;
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		e->fflags_pending = true;
		if (!direct_dst)
			rv_v_op(e, 23, VV, d, 0, result);
		break;
	}
	case C64_H_CNT: {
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
		unsigned t = rv_v_scratch(e, &reserved);
		rv_v_op(e, 11, VI, t, m, 31);
		rv_v_op(e, 9, VV, d, n, t);
		break;
	}
	case C64_H_VORR:
		rv_v_op(e, 10, VV, d, n, m);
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
		reduction(e, h, size, reserved);
		break;
	case C64_H_ADDP:
	case C64_H_UMINP:
	case C64_H_UMAXP:
		pairwise(e, h, reserved);
		break;
	case C64_H_UMOV: {
		unsigned t = n;
		if (h->lane_index) {
			t = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, t, n, h->lane_index);
		}
		rv_v_op(e, 16, MVV, R_A0, t, 0);
		rv_extend(e, R_A0, R_A0, 8u * h->size, false);
		if (d < 31)
			rv_v_write_gpr(e, d, R_A0);
		return;
	}
	default:
		rv_v_floating(e, h, i, reserved);
		break;
	}
	bool widens_128 = h->id == C64_H_UMLAL || h->id == C64_H_UMULL || h->id == C64_H_SMULL ||
						h->id == C64_H_USHLL || h->id == C64_H_SSHLL || h->id == C64_H_SHLL ||
						h->id == C64_H_UADDW || h->id == C64_H_UADDL || h->id == C64_H_SSUBL ||
						h->id == C64_H_UABDL || h->id == C64_H_ABAL ||
						((h->id == C64_H_VMUL_ELEM || h->id == C64_H_MLA_ELEM) && (h->word & rv_v_bit(13)));
	if (h->length == 8 && !widens_128 && h->id != C64_H_DUP_SCALAR && h->id != C64_H_UADDLV) {
		rv_v_config(e, 8);
		rv_v_op(e, 16, MVV, R_A0, d, 0);
		rv_v_op(e, 23, VI, d, 0, 0);
		rv_v_op(e, 16, MVX, d, 0, R_A0);
	}
	e->q_dirty |= rv_v_bit(d);
	e->q_loaded |= rv_v_bit(d);
	if (d < 8) {
		e->f_loaded &= (uint8_t)~rv_v_bit(d);
		e->f_dirty &= (uint8_t)~rv_v_bit(d);
	}
}
