#include "jit/hi_tlb.h"
#include "jit/rv64/rvv/internal.h"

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
	if (h->id == C64_H_LDAR || h->id == C64_H_STLR ||
		h->id == C64_H_LDXR || h->id == C64_H_LDAXR ||
		h->id == C64_H_STXR || h->id == C64_H_STLXR)
		return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
	if (h->size != 4 && h->size != 8)
		return false;
	switch (h->id) {
	case C64_H_LDR_LITERAL:
	case C64_H_LDADD:
	case C64_H_LDCLR:
	case C64_H_LDEOR:
	case C64_H_LDSET:
	case C64_H_SWP:
	case C64_H_CAS:
		return true;
	default:
		return false;
	}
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
	if ((h->id == C64_H_VFADD || h->id == C64_H_VFSUB ||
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
	if (h->id == C64_H_UZP1 || h->id == C64_H_UZP2 ||
		h->id == C64_H_ZIP1 || h->id == C64_H_ZIP2 ||
		h->id == C64_H_TRN1 || h->id == C64_H_TRN2 ||
		h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64 ||
		h->id == C64_H_EXT || h->id == C64_H_TBL || h->id == C64_H_TBX ||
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
		h->id == C64_H_CNT || h->id == C64_H_VRBIT || h->id == C64_H_BIT || h->id == C64_H_BIF || h->id == C64_H_BSL ||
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
		if (h->id == C64_H_VFRINTM)
			return !(h->word & (1u << 29)) || !(h->word & ((1u << 23) | (1u << 12)));
		if ((h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS) ||
			h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM ||
			h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM ||
			h->id == C64_H_VFCMEQ || h->id == C64_H_VFCMEQ_ZERO ||
			h->id == C64_H_VFCMP_ZERO ||
			(h->id == C64_H_VFCMP_REG && !(h->word & (1u << 11))))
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
				w == rv_v_one_config(8);
	if (!(w & rv_v_bit(25)))
		return (mode == VI || mode == VV) && fn == 23; /* vmerge.vim / vmerge.vvm */
	switch (mode) {
	case VV:
		return fn == 0 || fn == 2 || (fn >= 4 && fn <= 7) || (fn >= 9 && fn <= 12) || fn == 23 ||
				fn == 24 || (fn >= 26 && fn <= 29) || (fn >= 32 && fn <= 35) || fn == 37 ||
				fn == 39 || (fn >= 40 && fn <= 43) || fn == 48 || fn == 49;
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
				(fn >= 48 && fn <= 56) || fn == 59 || fn == 60 || fn == 61;
	case MVX:
		return fn == 16;
	case FVV:
		return fn == 0 || fn == 2 || fn == 4 || fn == 6 || fn == 8 || fn == 18 || fn == 19 ||
				fn == 24 || fn == 25 || fn == 27 || fn == 28 || fn == 32 || fn == 36 || fn == 44 ||
				fn == 47;
	default:
		return false;
	}
}
void rv_v_config(rv_emitter *e, unsigned size) {
	if (e->q_size != size) {
		rv_put(e, rv_vset(size));
		e->q_size = size;
	}
}
void rv_v_op(rv_emitter *e, unsigned fn, unsigned mode, unsigned d, unsigned n, unsigned m) {
	/* On X100 a scalar FP writer can mask flags raised by a following vector FP
		operation (and vice versa). Serialize at the transition, once per group. */
	if (mode == FVV) {
		if (e->scalar_fp_pending) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
		}
		e->rvv_fp_pending = true;
		e->loop_has_vec_fp = true;
	}
	rv_put(e, rv_vop(fn, mode, d, n, m));
}
void rv_v_context_mem(rv_emitter *e, bool store, unsigned q) {
	rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
	rv_put(e, rv_vmem(store, e->q_size, q, R_T0));
}
void rv_v_flush_scalar_one(rv_emitter *e, unsigned q) {
	if (q < 8 && (e->f_dirty & rv_v_bit(q))) {
		int off = rv_v_vec_offset(q);
		bool dbl = (e->f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), 10u + q, off));
		if (!dbl)
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->f_dirty &= (uint8_t)~rv_v_bit(q);
	}
}
void rv_v_flush_fflags_nx(rv_emitter *e) {
	if (!e->fflags_pending) {
		if (e->scalar_fp_pending) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
		}
		return;
	}
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, exact, rv_offset(e));
	e->fflags_pending = false;
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}
void rv_vector_cold_state(rv_emitter *e, uint32_t q_dirty, uint8_t f_dirty, uint8_t f_double,
							bool flush_fflags) {
	if (q_dirty) {
		rv_put(e, rv_vset(1));
		for (unsigned q = 0; q < 32; ++q)
			if (q_dirty & rv_v_bit(q)) {
				rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
				rv_put(e, rv_vmem(true, 1, q, R_T0));
			}
	}
	for (unsigned q = 0; q < 8; ++q)
		if (f_dirty & rv_v_bit(q)) {
			int off = rv_v_vec_offset(q);
			bool dbl = (f_double & rv_v_bit(q)) != 0;
			rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), 10u + q, off));
			if (!dbl)
				rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		}
	if (flush_fflags) {
		rv_put(e, rv_csr(R_T0, 2, 0, 1));          /* frflags t0 */
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 1)); /* NX bit only */
		uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
		rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		rv_bind(e, exact, rv_offset(e));
	}
}
static void snapshot(rv_emitter *e) {
	if (!e->q_dirty)
		return;
	unsigned sz = e->q_size;
	if (!sz) {
		rv_put(e, rv_vset(1));
		sz = 1;
	}
	for (unsigned q = 0; q < 32; ++q)
		if (e->q_dirty & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(true, sz, q, R_T0));
		}
}
void rv_vector_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask) {
	uint32_t all = mask | ro_mask;
	if (!all)
		return;
	rv_put(e, rv_vset(1));
	for (unsigned q = 0; q < 32; ++q)
		if (all & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(false, 1, q, R_T0));
		}
	e->loop_q_pin = mask;
	e->loop_q_ro = ro_mask;
	e->q_loaded = all;
	e->q_dirty = mask;
	e->q_size = 0;
}
void rv_vector_loop_sync(rv_emitter *e) {
	/* Flush scalar-FP dirty cache BEFORE reloading pinned RVV vectors so a
		register written via fa0..fa7 is visible in ctx->v[] before reload_q. */
	for (unsigned q = 0; q < 8; ++q)
		rv_v_flush_scalar_one(e, q);
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t flush_q = e->q_dirty & ~e->loop_q_pin;
	uint32_t reload_q = all_pin & ~e->q_loaded;
	if (flush_q || reload_q) {
		if (!e->q_size)
			rv_v_config(e, 1);
		for (unsigned q = 0; q < 32; ++q)
			if (flush_q & rv_v_bit(q))
				rv_v_context_mem(e, true, q);
		for (unsigned q = 0; q < 32; ++q)
			if (reload_q & rv_v_bit(q))
				rv_v_context_mem(e, false, q);
	}
	if (!e->loop_defers_fflags) {
		rv_v_flush_fflags_nx(e);
	} else if ((e->scalar_fp_pending && e->loop_has_vec_fp) ||
				(e->rvv_fp_pending && e->loop_has_scalar_fp)) {
		/* Only serialize on a deferred-fflags backedge when the loop mixes
			scalar FP and RVV FP; loop exits always flush via frflags. */
		rv_put(e, rv_csr(0, 2, 0, 1));
		e->scalar_fp_pending = false;
		e->rvv_fp_pending = false;
	}
	e->q_loaded = all_pin;
	e->q_dirty = e->loop_q_pin;
	e->q_size = 0;
	e->f_loaded = 0;
}
void rv_vector_cold_store(rv_emitter *e, uint32_t q_dirty) {
	if (!q_dirty)
		return;
	rv_put(e, rv_vset(1));
	for (unsigned q = 0; q < 32; ++q)
		if (q_dirty & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(true, 1, q, R_T0));
		}
}
void rv_vector_cold_reload(rv_emitter *e, uint32_t q_loaded, uint8_t q_size) {
	if (!q_loaded)
		return;
	unsigned sz = q_size ? q_size : 1u;
	rv_put(e, rv_vset(sz));
	for (unsigned q = 0; q < 32; ++q)
		if (q_loaded & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(false, sz, q, R_T0));
		}
}
void rv_vector_flush(rv_emitter *e) {
	if (e->q_dirty) {
		snapshot(e);
		e->q_dirty = 0;
	}
	for (unsigned q = 0; q < 8; ++q)
		rv_v_flush_scalar_one(e, q);
	rv_v_flush_fflags_nx(e);
	e->q_loaded = 0;
	e->q_size = 0;
	e->f_loaded = 0;
}
void rv_v_load(rv_emitter *e, unsigned q) {
	if (!(e->q_loaded & rv_v_bit(q))) {
		rv_v_context_mem(e, false, q);
		e->q_loaded |= rv_v_bit(q);
	}
}
unsigned rv_v_scratch(rv_emitter *e, uint32_t *reserved) {
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t clean = ~(*reserved | e->q_loaded | e->q_dirty | all_pin);
	uint32_t nonpin = ~(*reserved | all_pin);
	unsigned q = clean  ? (unsigned)__builtin_ctz(clean)
				: nonpin ? (unsigned)__builtin_ctz(nonpin)
						: (unsigned)__builtin_ctz(~*reserved);
	if (e->q_dirty & rv_v_bit(q))
		rv_v_context_mem(e, true, q);
	e->q_loaded &= ~rv_v_bit(q);
	e->q_dirty &= ~rv_v_bit(q);
	*reserved |= rv_v_bit(q);
	return q;
}
unsigned rv_v_gpr(rv_emitter *e, unsigned guest, unsigned temp, bool sp) {
	if (guest == 31 && !sp)
		return 0;
	if (e->art->host[guest])
		return e->art->host[guest];
	rv_put(e, rv_i(RV_LOAD, temp, 3, rv_ctx(e), (int)guest * 8));
	return temp;
}
void rv_v_write_gpr(rv_emitter *e, unsigned guest, unsigned src) {
	if (e->art->host[guest])
		rv_move(e, e->art->host[guest], src);
	else
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, (int)guest * 8));
}
bool rv_v_needs_defer_flag(const rv_emitter *e, unsigned i) {
	return e->fused && (e->edge_flags || e->unit->term.tag == C64_CONDITIONAL) &&
			i > e->unit->ops[e->flag_op].origin;
}
void rv_v_flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive) {
	uint32_t zext = e->deferred_zext;
	uint32_t op_limit = 0;
	while (op_limit < e->unit->count &&
			(inclusive ? e->unit->ops[op_limit].origin <= origin
						: e->unit->ops[op_limit].origin < origin))
		++op_limit;
	for (uint32_t w = 0; w < op_limit; ++w)
		if (e->fault_zext_end[w] > op_limit)
			zext |= UINT32_C(1) << e->unit->ops[w].reg;
	while (zext) {
		unsigned g = (unsigned)__builtin_ctz(zext);
		unsigned r = e->art->host[g];
		rv_extend(e, r, r, 32, false);
		zext &= zext - 1;
	}
}
/* A side exit refunds the suffix, then executes exactly the current guest
	instruction through the canonical helper (including cross-page stores). */
void rv_v_slow(rv_emitter *e, unsigned i) {
	if (e->defer_mutation)
		rv_addi(e, R_T4, R_T4, 1);
	rv_v_flush_deferred_zext(e, i, false);
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
						e->fflags_pending || e->loop_defers_fflags);
	rv_fault_defer_flags_origin(e, i);
	rv_capsule_transfer(e, false);
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - i));
	rv_li(e, R_A1, e->unit->origins[i].pc.value);
	rv_li(e, R_A2, e->unit->entry.value);
	rv_li(e, R_A0, C64_GUARD_EXIT);
	rv_chain_return(e);
}
uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t addr, unsigned desc) {
	unsigned size = desc & 255;
	bool store = (desc & 256) != 0;
	bool valid = size && size <= 64 && (size < 16 ? !(size & (size - 1)) : !(size % 16));
	if (!valid || addr % C64_PAGE_SIZE > C64_PAGE_SIZE - size)
		return nullptr;
	c64_vm *vm = f->vm;
	c64_page *p = c64_translate_page(vm, addr / C64_PAGE_SIZE);
	if (!p || !(p->permissions & (store ? C64_PERM_WRITE : C64_PERM_READ)))
		return nullptr;
	if (store && (c64_page_aliased(p) || (p->permissions & C64_PERM_EXEC) ||
				!c64_page_materialize(vm, p)))
		return nullptr;
	bool threaded = !(f->exact & 1u) && __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (store && !threaded) {
		if (vm->direct.mapping)
			c64_native_commit_stores(f);
		if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX)
			return nullptr;
		c64_vm_mutated(vm);
		uint64_t version = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
		f->mutation = version;
		__atomic_store_n(&p->generation, version, __ATOMIC_RELAXED);
		if (vm->direct.generations && c64_in_aperture(p->number))
			__atomic_store_n(&vm->direct.generations[p->number], version, __ATOMIC_RELAXED);
	}
	if (!(f->exact & 1u) && f->jit && !c64_in_aperture(p->number)) {
		c64_hi_tlb_access(f->jit, vm, p, threaded);
		f->hi_tlb = f->jit->hi_tlb;
	}
	return c64_page_data(vm, p) + addr % C64_PAGE_SIZE;
}
static bool writeback(const c64_helper *h) {
	return h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST;
}
static void address(rv_emitter *e, const c64_helper *h) {
	unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
	if (!h->register_post && h->address_mode != C64_ADDR_REGISTER &&
		(int64_t)h->offset >= -2048 && (int64_t)h->offset <= 2047) {
		if (h->address_mode == C64_ADDR_POST) {
			rv_addi(e, R_A2, base, (int)h->offset);
			rv_move(e, R_A1, base);
		} else {
			if (h->offset)
				rv_addi(e, R_A1, base, (int)h->offset);
			else
				rv_move(e, R_A1, base);
			if (writeback(h))
				rv_move(e, R_A2, R_A1);
		}
		return;
	}
	unsigned delta = R_T2;
	if (h->register_post || h->address_mode == C64_ADDR_REGISTER) {
		unsigned index = rv_v_gpr(e, h->rm, R_T2, false);
		unsigned ext = h->word >> 13 & 7;
		if (h->address_mode == C64_ADDR_REGISTER && (ext == C64_UXTW || ext == C64_SXTW))
			rv_extend(e, delta, index, 32, ext == C64_SXTW);
		else
			rv_move(e, delta, index);
		if (h->shift)
			rv_shift_i(e, delta, delta, h->shift, C64_SHIFT_LSL);
	} else
		rv_li(e, delta, h->offset);
	rv_alu(e, R_A2, 0, base, delta, 0);
	rv_move(e, R_A1, h->address_mode == C64_ADDR_POST ? base : R_A2);
}
/* R_A1 holds the guest address, R_A2 the updated base. Guard both endpoints
	before touching any byte or destination register, including paired transfers. */
static void direct_address(rv_emitter *e, const c64_helper *h, unsigned i) {
	uint32_t fail[5];
	unsigned n = 0;
	unsigned total = (unsigned)h->count * h->size;
	rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
	fail[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
	if (total > 1) {
		rv_addi(e, R_T0, R_A1, (int)total - 1);
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
		fail[n++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
	}
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm, direct.permissions)));
	fail[n++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
	rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
	if (!h->load)
		fail[n++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, h->load ? C64_PERM_READ : C64_PERM_WRITE | C64_PERM_EXEC));
	rv_li(e, R_T1, h->load ? C64_PERM_READ : C64_PERM_WRITE);
	uint32_t ok = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
	for (unsigned k = 0; k < n; ++k)
		rv_bind(e, fail[k], rv_offset(e));
	rv_v_slow(e, i);
	rv_bind(e, ok, rv_offset(e));
	if (rv_has(e, C64_BIASED)) {
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
	} else
		rv_move(e, R_A0, R_A1);
}
static void checked_address(rv_emitter *e, const c64_helper *h, unsigned i) {
	rv_vector_flush(e);
	address(e, h);
	uint32_t hi_done = UINT32_MAX;
	if (!e->art->key.exact) {
		/* Inline hi_tlb fast path avoids saving 20 registers and calling C on
			high-VA SIMD traffic (e.g. FEX x28 XMM state and V8 high-VA buffers). */
		uint32_t miss[6];
		unsigned nm = 0;
		unsigned total = (unsigned)h->size * h->count;
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
		miss[nm++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
		if (total > 1) {
			rv_addi(e, R_T1, R_A1, (int)total - 1);
			rv_shift_i(e, R_T1, R_T1, 12, C64_SHIFT_LSR);
			miss[nm++] = rv_edge(e, rv_b(1, R_T1, R_A3, 0));
		}
		rv_shift_i(e, R_T1, R_A3, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
		rv_shift_i(e, R_T1, R_T1, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, tag)));
		rv_shift_i(e, R_T2, R_A3, 2, C64_SHIFT_LSL);
		rv_alu(e, R_T1, 4, R_T1, R_T2, 0);
		rv_shift_i(e, R_T2, R_T1, 2, C64_SHIFT_LSR);
		miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, h->load ? 1 : 2));
		miss[nm++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
		if (!h->load) {
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
			rv_put(e, rv_i(RV_LOAD, R_T2, 6, R_T2, offsetof(c64_reservation, size)));
			miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, rv_ctx(e), offsetof(c64_guest_context, exclusive_address)));
			miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
		}
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, host)));
		rv_alu(e, R_A0, 0, R_T1, R_A1, 0);
		hi_done = rv_edge(e, rv_j(0, 0));
		for (unsigned k = 0; k < nm; ++k)
			rv_bind(e, miss[k], rv_offset(e));
	}
	/* Save the computed writeback in a2's normal call-save slot. The spill
		slots can hold live scalar values across this vector instruction. */
	rv_call_preserve(e, false);
	rv_li(e, R_A2, (unsigned)h->size * h->count + (h->load ? 0u : 256u));
	rv_move(e, R_A0, R_FRAME);
	rv_addi(e, R_T0, R_T4, -1);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vector_address)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	rv_call_preserve(e, true);
	rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
	rv_addi(e, R_T4, R_T4, 1);
	e->q_loaded = e->q_size = 0;
	uint32_t ok = rv_edge(e, rv_b(1, R_A0, 0, 0));
	rv_v_slow(e, i);
	rv_bind(e, ok, rv_offset(e));
	if (hi_done != UINT32_MAX)
		rv_bind(e, hi_done, rv_offset(e));
}
void rv_v_flush_one(rv_emitter *e, unsigned q) {
	if (e->q_dirty & rv_v_bit(q)) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, true, q);
		e->q_dirty &= ~rv_v_bit(q);
	}
}
static void vec_deopt(rv_emitter *e, struct rv_vec_cold *vc, const c64_helper *h, unsigned i, unsigned k) {
	if (!vc)
		return;
	if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t idx = e->art->deopt_count++;
	++e->faults;
	bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
	uint8_t acc_size = (uint8_t)(is_ldst ? (unsigned)h->size * h->count : (unsigned)h->size);
	e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
										.instruction = i,
										.element = k,
										.access = h->load ? C64_ACCESS_READ : C64_ACCESS_WRITE,
										.size = acc_size,
										.reason = C64_DEOPT_MEMORY,
										.frontier = k ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION,
										.resume = C64_RESUME_GUEST_FAULT};
	vc->deopt[vc->deopt_count++] = idx;
}
void rv_vector_cold(rv_emitter *e) {
	for (uint32_t c = 0; c < e->vec_cold_count; ++c) {
		const struct rv_vec_cold *vc = &e->vec_cold[c];
		uint32_t slow_off = rv_offset(e);
		for (uint32_t k = 0; k < vc->fail_count; ++k)
			rv_bind(e, vc->fail[k], slow_off);
		for (uint32_t k = 0; k < vc->deopt_count; ++k) {
			e->art->deopts[vc->deopt[k]].slow = slow_off;
			e->art->deopts[vc->deopt[k]].recovery = slow_off;
		}
		if (vc->sync_exit) {
			if (e->defer_mutation)
				rv_addi(e, R_T4, R_T4, 1);
			rv_v_flush_deferred_zext(e, vc->origin, true);
			rv_fault_defer_flags_origin(e, vc->origin + 1);
			rv_capsule_transfer(e, false);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin - 1));
			rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value + 4);
			rv_li(e, R_A2, e->unit->entry.value);
			rv_li(e, R_A0, C64_EXIT_BLOCK | ((uint64_t)(vc->origin + 1) << 8));
			rv_chain_return(e);
			continue;
		}
		if (e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
		rv_v_flush_deferred_zext(e, vc->origin, false);
		rv_vector_cold_state(e, vc->q_dirty, vc->f_dirty, vc->f_double, vc->flush_fflags);
		rv_fault_defer_flags_origin(e, vc->origin);
		rv_capsule_transfer(e, false);
		if (!rv_no_budget_count(e))
			rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin));
		rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value);
		rv_li(e, R_A2, e->unit->entry.value);
		rv_li(e, R_A0, C64_GUARD_EXIT);
		rv_chain_return(e);
		if (vc->has_hi_tlb) {
			rv_bind(e, vc->hi_tlb_br, rv_offset(e));
			unsigned r_tbl = vc->hi_tlb_keep_t0 ? R_T1 : R_T0;
			unsigned r_idx = vc->hi_tlb_keep_t0 ? R_T2 : R_T1;
			unsigned r_tmp = vc->hi_tlb_keep_t0 ? R_A3 : R_T2;
			rv_put(e, rv_i(RV_LOAD, r_tbl, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
			rv_bind(e, rv_edge(e, rv_b(0, r_tbl, 0, 0)), slow_off);
			rv_shift_i(e, R_A2, R_A1, 12, C64_SHIFT_LSR);
			rv_shift_i(e, r_idx, R_A2, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
			rv_shift_i(e, r_idx, r_idx, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
			rv_alu(e, r_tbl, 0, r_tbl, r_idx, 0);
			rv_put(e, rv_i(RV_LOAD, r_idx, 3, r_tbl, offsetof(c64_hi_tlb_entry, tag)));
			rv_shift_i(e, r_tmp, R_A2, 2, C64_SHIFT_LSL);
			rv_alu(e, r_idx, 4, r_idx, r_tmp, 0);
			rv_shift_i(e, r_tmp, r_idx, 2, C64_SHIFT_LSR);
			rv_bind(e, rv_edge(e, rv_b(1, r_tmp, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_IMM, r_idx, 7, r_idx, vc->hi_tlb_write ? 2 : 1));
			rv_bind(e, rv_edge(e, rv_b(0, r_idx, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_LOAD, R_A2, 3, r_tbl, offsetof(c64_hi_tlb_entry, host)));
			rv_alu(e, R_A2, 0, R_A2, R_A1, 0);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->hi_tlb_resume);
		}
	}
}
static void memory(rv_emitter *e, const c64_helper *h, unsigned i) {
	bool direct = rv_has(e, C64_DIRECT_VA);
	bool fast_guard = direct && rv_has(e, C64_GUARD);
	bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
	struct rv_vec_cold *vc = nullptr;
	/* Prepare operand registers before recording cold state so any fault
		or guard exit sees consistent architectural pre-instruction values. */
	uint32_t pre_overwritten = 0;
	if (fast_guard) {
		if (h->lane) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
			}
		} else if (is_ldst || h->size == 16) {
			if (h->load) {
				/* RVV unit-stride and segment loads may partially overwrite vd
					before trapping on a page-crossing fault. Flush all targets
					first and exclude them from cold dirty-vector writeback. */
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					rv_v_flush_one(e, q);
					rv_v_flush_scalar_one(e, q);
					pre_overwritten |= rv_v_bit(q);
				}
			} else {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					if (q < 8 && (e->f_dirty & rv_v_bit(q))) {
						rv_v_flush_scalar_one(e, q);
						e->q_loaded &= ~rv_v_bit(q);
					}
				}
				rv_v_config(e, 1);
				for (unsigned k = 0; k < h->count; ++k)
					rv_v_load(e, c64_transfer_register(h, k));
			}
		} else if (h->id != C64_H_LD1R && !h->load) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
								(e->f_loaded & rv_v_bit(q)) &&
								(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
				if (!cached_f) {
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
				}
			}
		}
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = i,
									.q_dirty = e->q_dirty & ~pre_overwritten,
									.f_dirty = (uint8_t)(e->f_dirty & ~pre_overwritten),
									.f_double = e->f_double,
									.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
									.defer_flag = rv_v_needs_defer_flag(e, i)};
		bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
		unsigned total = (unsigned)h->count * h->size;
		bool simple_off = !h->register_post && h->address_mode != C64_ADDR_REGISTER &&
							h->offset <= 2047;
		bool gpr_checked = simple_off && (e->checked_gpr & rv_v_bit(h->rn)) != 0;
		bool page_safe = h->load ||
						(skip_gen && (h->count <= 1 ||
										(gpr_checked && (e->aligned_bases & rv_v_bit(h->rn)) &&
										total <= e->alignment &&
										(h->offset & ((uint64_t)total - 1)) == 0)));
		bool direct_off = page_safe && !writeback(h) && !rv_has(e, C64_BIASED) &&
							(h->load || skip_gen);
		if (!gpr_checked && direct_off && simple_off && h->size < 16 && !is_ldst &&
			!h->lane && h->id != C64_H_LD1R && h->count == 1) {
			/* Check the base, so adjacent scalar accesses can share the
				aperture proof until the next write to this GPR. */
			unsigned base = rv_v_gpr(e, h->rn, R_A0, true);
			rv_shift_i(e, R_T0, base, C64_APERTURE_BITS, C64_SHIFT_LSR);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->checked_gpr |= rv_v_bit(h->rn);
			gpr_checked = true;
		}
		if (gpr_checked && direct_off) {
			unsigned base = rv_v_gpr(e, h->rn, R_A0, true);
			if (h->size < 16 && !is_ldst && !h->lane && h->id != C64_H_LD1R && h->count <= 2 &&
				h->offset + (uint64_t)total <= 2047) {
				/* Direct-offset scalar/pair FP access off an already-guarded base. */
				int base_disp = (int)h->offset;
				unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
				if (h->load) {
					if (h->count == 1 && (h->size == 4 || h->size == 8) &&
						c64_transfer_register(h, 0) < 8) {
						unsigned q = c64_transfer_register(h, 0);
						vec_deopt(e, vc, h, i, 0);
						rv_put(e, rv_i(RV_FLOAD, 10u + q, h->size == 8 ? 3u : 2u, base, base_disp));
						e->q_loaded &= ~rv_v_bit(q);
						e->q_dirty &= ~rv_v_bit(q);
						e->f_loaded |= (uint8_t)rv_v_bit(q);
						e->f_dirty |= (uint8_t)rv_v_bit(q);
						if (h->size == 8)
							e->f_double |= (uint8_t)rv_v_bit(q);
						else
							e->f_double &= (uint8_t)~rv_v_bit(q);
						e->f_ever_used = true;
					} else {
						for (unsigned k = 0; k < h->count; ++k) {
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_i(RV_LOAD, k ? R_T1 : R_T0, w == 3 ? 3u : w + 4u, base,
											base_disp + (int)(k * h->size)));
						}
						for (unsigned k = 0; k < h->count; ++k) {
							unsigned q = c64_transfer_register(h, k);
							int voff = rv_v_vec_offset(q);
							rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), k ? R_T1 : R_T0, voff));
							rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
							e->q_loaded &= ~rv_v_bit(q);
							e->q_dirty &= ~rv_v_bit(q);
							if (q < 8) {
								e->f_loaded &= (uint8_t)~rv_v_bit(q);
								e->f_dirty &= (uint8_t)~rv_v_bit(q);
							}
						}
					}
				} else {
					for (unsigned k = 0; k < h->count; ++k) {
						unsigned q = c64_transfer_register(h, k);
						bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
										(e->f_loaded & rv_v_bit(q)) &&
										(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
						if (cached_f) {
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, base, 10u + q,
											base_disp + (int)(k * h->size)));
						} else {
							int voff = rv_v_vec_offset(q);
							rv_v_flush_scalar_one(e, q);
							rv_v_flush_one(e, q);
							rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_s(RV_STORE, w, base, R_T0,
											base_disp + (int)(k * h->size)));
						}
					}
					if (!e->defer_mutation)
						rv_addi(e, R_T4, R_T4, 1);
				}
				rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
									: offsetof(c64_native_frame, direct_stores));
				return;
			}
			if (h->offset)
				rv_addi(e, R_A0, base, (int)h->offset);
			else
				rv_move(e, R_A0, base);
		} else {
			address(e, h);
			if (!gpr_checked) {
				rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			}
			if (!page_safe) {
				rv_addi(e, R_T0, R_A1, (int)total - 1);
				rv_alu(e, R_T0, 4, R_T0, R_A1, 0);
				if (rv_has(e, C64_ZBS))
					rv_put(e, rv_scalar(RV_BEXTI, R_T0, R_T0, 12));
				else
					rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			}
			if (!h->load && !skip_gen) {
				rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
			}
			if (rv_has(e, C64_BIASED)) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
				rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
			} else
				rv_move(e, R_A0, R_A1);
		}
	} else if (direct) {
		address(e, h);
		direct_address(e, h, i);
	} else
		checked_address(e, h, i);
	static const unsigned load_tmps[4] = {R_T0, R_T1, R_T2, R_A3};
	if (h->id == C64_H_LD1R) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		for (unsigned k = 0; k < h->count; ++k) {
			vec_deopt(e, vc, h, i, k);
			rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
							(int)(k * h->size)));
		}
		for (unsigned k = 0; k < h->count; ++k) {
			unsigned q = c64_transfer_register(h, k);
			rv_v_config(e, h->size);
			rv_v_op(e, 23, VX, q, 0, load_tmps[k]);
			if (h->length == 8) {
				rv_v_config(e, 8);
				rv_v_op(e, 16, MVV, R_T0, q, 0);
				rv_v_op(e, 23, VI, q, 0, 0);
				rv_v_op(e, 16, MVX, q, 0, R_T0);
			}
			e->q_dirty |= rv_v_bit(q);
			e->q_loaded |= rv_v_bit(q);
			if (q < 8) {
				e->f_loaded &= (uint8_t)~rv_v_bit(q);
				e->f_dirty &= (uint8_t)~rv_v_bit(q);
			}
		}
	} else if (h->lane) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		int lane_disp = (int)(h->lane_index * h->size);
		if (h->load) {
			/* Flush dirty vector/FP state before loading into load_tmps[0] (R_T0),
				since rv_v_flush_one() uses R_T0 as its context address scratch register. */
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
			}
			for (unsigned k = 0; k < h->count; ++k) {
				vec_deopt(e, vc, h, i, k);
				rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
								(int)(k * h->size)));
			}
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), load_tmps[k], rv_v_vec_offset(q) + lane_disp));
				e->q_loaded &= ~rv_v_bit(q);
				e->q_dirty &= ~rv_v_bit(q);
				if (q < 8) {
					e->f_loaded &= (uint8_t)~rv_v_bit(q);
					e->f_dirty &= (uint8_t)~rv_v_bit(q);
				}
			}
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
				rv_put(e, rv_i(RV_LOAD, R_T0, w == 3 ? 3u : w + 4u, rv_ctx(e),
								rv_v_vec_offset(q) + lane_disp));
				vec_deopt(e, vc, h, i, k);
				rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
			}
		}
	} else if (is_ldst) {
		unsigned elem = 1u << ((h->word >> 10) & 3u);
		if (elem > 1) {
			/* Strict-alignment RVV cores (e.g. X60) raise SIGBUS (BUS_ADRALN)
				on vlseg/vsseg when the effective address is not elem-aligned. */
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)(elem - 1)));
			if (vc) {
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			} else {
				uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_v_slow(e, i);
				rv_bind(e, aligned_ok, rv_offset(e));
			}
		}
		if (!h->load) {
			rv_v_config(e, 1);
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				if (q < 8 && (e->f_dirty & rv_v_bit(q))) {
					rv_v_flush_scalar_one(e, q);
					e->q_loaded &= ~rv_v_bit(q);
				}
				rv_v_load(e, q);
			}
		}
		if (h->size == 8) {
			rv_put(e, rv_v_m1_half_config(elem));
			e->q_size = 0;
		} else {
			rv_v_config(e, elem);
		}
		vec_deopt(e, vc, h, i, 0);
		rv_put(e, rv_vseg(!h->load, h->count, elem, h->rd, R_A0));
		if (h->load) {
			if (h->size == 8) {
				rv_v_config(e, 8);
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = h->rd + k;
					rv_v_op(e, 16, MVV, R_T0, q, 0);
					rv_v_op(e, 23, VI, q, 0, 0);
					rv_v_op(e, 16, MVX, q, 0, R_T0);
				}
			}
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = h->rd + k;
				e->q_dirty |= rv_v_bit(q);
				e->q_loaded |= rv_v_bit(q);
				if (q < 8) {
					e->f_loaded &= (uint8_t)~rv_v_bit(q);
					e->f_dirty &= (uint8_t)~rv_v_bit(q);
				}
			}
		}
	} else if (h->size < 16) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		if (h->load) {
			if (h->count == 1 && (h->size == 4 || h->size == 8) &&
				c64_transfer_register(h, 0) < 8) {
				unsigned q = c64_transfer_register(h, 0);
				vec_deopt(e, vc, h, i, 0);
				rv_put(e, rv_i(RV_FLOAD, 10u + q, h->size == 8 ? 3u : 2u, R_A0, 0));
				e->q_loaded &= ~rv_v_bit(q);
				e->q_dirty &= ~rv_v_bit(q);
				e->f_loaded |= (uint8_t)rv_v_bit(q);
				e->f_dirty |= (uint8_t)rv_v_bit(q);
				if (h->size == 8)
					e->f_double |= (uint8_t)rv_v_bit(q);
				else
					e->f_double &= (uint8_t)~rv_v_bit(q);
				e->f_ever_used = true;
			} else {
				for (unsigned k = 0; k < h->count; ++k) {
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
									(int)(k * h->size)));
				}
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					int voff = rv_v_vec_offset(q);
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), load_tmps[k], voff));
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
					e->q_loaded &= ~rv_v_bit(q);
					e->q_dirty &= ~rv_v_bit(q);
					if (q < 8) {
						e->f_loaded &= (uint8_t)~rv_v_bit(q);
						e->f_dirty &= (uint8_t)~rv_v_bit(q);
					}
				}
			}
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
								(e->f_loaded & rv_v_bit(q)) &&
								(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
				if (cached_f) {
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, R_A0, 10u + q,
									(int)(k * h->size)));
				} else {
					int voff = rv_v_vec_offset(q);
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
					rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
				}
			}
		}
	} else {
		rv_v_config(e, 1);
		for (unsigned k = 0; k < h->count; ++k) {
			unsigned q = c64_transfer_register(h, k);
			if (!h->load) {
				if (q < 8 && (e->f_dirty & rv_v_bit(q))) {
					rv_v_flush_scalar_one(e, q);
					e->q_loaded &= ~rv_v_bit(q);
				}
				rv_v_load(e, q);
			}
			if (k)
				rv_addi(e, R_A0, R_A0, 16);
			vec_deopt(e, vc, h, i, k);
			rv_put(e, rv_vmem(!h->load, 1, q, R_A0));
			if (h->load) {
				e->q_dirty |= rv_v_bit(q);
				e->q_loaded |= rv_v_bit(q);
				if (q < 8) {
					e->f_loaded &= (uint8_t)~rv_v_bit(q);
					e->f_dirty &= (uint8_t)~rv_v_bit(q);
				}
			}
		}
	}
	if (direct && !h->load) {
		if (!((rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact)) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, generations)));
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 0, R_A0, R_A3, 0);
			rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T4, 0));
		}
		if (!e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
	}
	if (writeback(h))
		rv_v_write_gpr(e, h->rn, R_A2);
	if (direct)
		rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
							: offsetof(c64_native_frame, direct_stores));
}


struct rv_vec_cold *rv_v_alloc_vec_cold(rv_emitter *e, unsigned i) {
	if (e->vec_cold_count == C64_BLOCK_INSNS) {
		e->status = C64_ERR_CAPACITY;
		return nullptr;
	}
	struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
	*vc = (struct rv_vec_cold){.origin = i,
								.q_dirty = e->q_dirty,
								.f_dirty = e->f_dirty,
								.f_double = e->f_double,
								.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
								.defer_flag = rv_v_needs_defer_flag(e, i)};
	return vc;
}

void rv_v_flush_vxsat_or(rv_emitter *e, unsigned extra) {
	rv_put(e, rv_csr(R_T0, 1, 0, 0x009)); /* csrrw t0, vxsat, x0 */
	if (extra)
		rv_alu(e, R_T0, 6, R_T0, extra, 0);
	uint32_t ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_li(e, R_T1, 1u << 27);
	rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, ok, rv_offset(e));
}


void rv_vector_emit(rv_emitter *e, unsigned i) {
	c64_helper h;
	if (!c64_helper_classify(e->unit->origins[i].word, &h)) {
		e->status = C64_ERR_FORMAT;
		return;
	}
	if (rv_atomic_form(&h, e->art->key.flags)) {
		rv_v_atomic_emit(e, &h, i);
		return;
	}
	if (!rv_has(e, C64_RVV) || !rv_vector_form(&h)) {
		e->status = C64_ERR_FORMAT;
		return;
	}
	if (h.count) {
		memory(e, &h, i);
		return;
	}
	if (rv_v_scalar_fp_form(&h)) {
		rv_v_scalar_fp_emit(e, &h, i);
		return;
	}
	rv_v_alu_emit(e, &h, i);
}
