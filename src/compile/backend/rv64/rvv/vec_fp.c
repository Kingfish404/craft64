#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"

uint32_t rv_v_fpcr_guard(rv_emitter *e, unsigned reg, unsigned scratch) {
	rv_put(e, rv_i(RV_LOAD, reg, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
	if (rv_has(e, C64_FP_FZ) || rv_has(e, C64_FAST_FP)) {
		if (rv_has(e, C64_ZBS)) {
			rv_put(e, rv_scalar(RV_BCLRI, reg, reg, 24));
			rv_put(e, rv_scalar(RV_BCLRI, reg, reg, 25));
		} else {
			rv_put(e, rv_u(RV_LUI, scratch, 0x03000));
			rv_put(e, rv_i(RV_IMM, scratch, 4, scratch, -1));
			rv_alu(e, reg, 7, reg, scratch, 0);
		}
	}
	return rv_edge(e, rv_b(1, reg, 0, 0));
}

void rv_v_emit_fz_guard(rv_emitter *e, struct rv_vec_cold *vc, unsigned v1, unsigned v2,
						unsigned v3, unsigned tmp, unsigned mask) {
	rv_v_op(e, 19, FVV, tmp, v1, 16); /* vfclass.v */
	if (v2 < 32u) {
		rv_v_op(e, 19, FVV, mask, v2, 16);
		rv_v_op(e, 10, VV, tmp, tmp, mask); /* vor.vv */
	}
	if (v3 < 32u) {
		rv_v_op(e, 19, FVV, mask, v3, 16);
		rv_v_op(e, 10, VV, tmp, tmp, mask);
	}
	rv_addi(e, R_T0, 0, 0x24);
	rv_v_op(e, 9, VX, tmp, tmp, R_T0);      /* vand.vx */
	rv_v_op(e, 25, VI, mask, tmp, 0);       /* vmsne.vi */
	rv_v_op(e, 16, MVV, R_T0, mask, 16);    /* vcpop.m */
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
}

void rv_v_scalar_fz_guard(rv_emitter *e, struct rv_vec_cold *vc, unsigned fmt,
						unsigned f1, unsigned f2, unsigned f3) {
	rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, f1, 0)); /* fclass.{s,d} */
	if (f2 < 32u) {
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T1, f2, 0));
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	}
	if (f3 < 32u) {
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T1, f3, 0));
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	}
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 0x24));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
}

struct rv_vec_cold *rv_v_fp_cold(rv_emitter *e, unsigned i) {
	struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
	if (vc && !e->fpcr_checked) {
		vc->fail[vc->fail_count++] = rv_v_fpcr_guard(e, R_A0, R_T0);
		e->fpcr_checked = true;
	}
	return vc;
}

static void read_fflags(rv_emitter *e) {
	rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
	e->loop_reads_fflags = true;
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}

/* Integer conversions and vector precision changes retain their replay guard. */
void rv_v_guard_fflags(rv_emitter *e, struct rv_vec_cold *vc) {
	read_fflags(e);
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
}

/* An earlier lane or operation can set NX before another forces replay.
	Save just the incoming flags in a3, which FP groups leave untouched. */
void rv_v_save_batch_nx(rv_emitter *e, unsigned i) {
	if (!e->fflags_pending && !e->loop_defers_fflags)
		return;
	if (i && e->nx_in_a3_at == i)
		return;
	if (i && e->nx_in_a0_at == i)
		rv_move(e, R_A3, R_A0);
	else
		rv_put(e, rv_csr(R_A3, 2, 0, 1));
}

/* One cold routine per block. t0 is the alternate link register. Invalid
	results and minimum-normal probe hits both arrive with t1 >= 16. */
void rv_v_fp_flags_stub(rv_emitter *e) {
	if (rv_has(e, C64_FP_FZ)) {
		/* Under FPCR.FZ, replay on NV / tiny probe (t1 >= 16) or UF (bit 1). */
		rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T1, 2));
		rv_shift_i(e, R_T2, R_T2, 3, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 6, R_T1, R_T2, 0);
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T2, 16)); /* sltiu */
	} else {
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T1, 16)); /* sltiu */
	}
	uint32_t invalid = rv_edge(e, rv_b(0, R_T2, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
	/* Index by DZ:OF:UF. Low to high nibbles contain the corresponding
		FPSR masks 0, 8, 4, 12, 2, 10, 6, 14. t1 already excludes NX. */
	rv_li(e, R_T2, c64_sign_extend(0xe6a2c480u, 32));
	rv_shift_i(e, R_T1, R_T1, 1, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 5, R_T2, R_T1, 0);
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, 14));
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A0, 1));
	rv_shift_i(e, R_T1, R_T1, 4, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
	rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T2, offsetof(c64_guest_context, fpsr)));
	if (e->art->key.exact)
		rv_addi(e, R_T1, 0, 0);
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	rv_bind(e, invalid, rv_offset(e));
	/* The resume JAL is pinned to four bytes by its relocation. Skip it
		on replay. Measured code inserts counters, so use a branch there. */
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, e->art->key.exact ? 0 : 4));
}

/* Shift away the sign at the result width. Only a rounded minimum normal
	can hide before-rounding tininess when RV64 reports NX without UF. */
static void min_normal(rv_emitter *e, unsigned rd, unsigned size) {
	if (size == 2)
		rv_li(e, rd, 1u << 11);
	else if (size == 4)
		rv_li(e, rd, 1u << 24);
	else if (rv_has(e, C64_ZBS))
		rv_put(e, rv_scalar(RV_BSETI, rd, 0, 53));
	else {
		rv_addi(e, rd, 0, 1);
		rv_shift_i(e, rd, rd, 53, C64_SHIFT_LSL);
	}
}

static void probe_result(rv_emitter *e, rv_fp_result *r, unsigned cmp) {
	uint64_t tiny = r->tiny_dsts;
	unsigned q = (unsigned)__builtin_ctzll(tiny);
	tiny &= tiny - 1u;
	if (r->kind == RV_FP_SCALAR) {
		r->tiny_dsts = (uint32_t)tiny;
		if (r->size == 2) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, 2u, 0, R_T0, q, 0));
			rv_shift_i(e, R_T0, R_T0, 49, C64_SHIFT_LSL);
			rv_shift_i(e, R_T0, R_T0, 48, C64_SHIFT_LSR);
		} else {
			bool dbl = r->size == 8;
			rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, R_T0, q, 0));
			rv_put(e, rv_i(dbl ? RV_IMM : RV_IMMW, R_T0, 1, R_T0, 1));
		}
	} else {
		rv_v_op(e, 37, VI, r->tmp, q, 1);         /* vsll.vi */
		rv_v_op(e, 24, VX, r->mask, r->tmp, cmp); /* vmseq.vx */
		/* OR the packed mask bits before crossing to integer registers.
			Only bits 0..VL-1 are observed by the final vcpop.m. */
		while (tiny) {
			q = (unsigned)__builtin_ctzll(tiny);
			tiny &= tiny - 1u;
			rv_v_op(e, 37, VI, r->tmp, q, 1);
			rv_v_op(e, 24, VX, r->tmp, r->tmp, cmp);
			rv_v_op(e, 10, VV, r->mask, r->mask, r->tmp);
		}
		r->tiny_dsts = 0;
		rv_v_op(e, 16, MVV, R_T0, r->mask, 16);
	}
}

static void guard_tiny(rv_emitter *e, struct rv_vec_cold *vc, rv_fp_result r, uint32_t replay) {
	min_normal(e, R_T1, r.size);
	while (r.tiny_dsts) {
		probe_result(e, &r, R_T1);
		uint32_t branch = rv_edge(e, r.kind == RV_FP_SCALAR ? rv_b(0, R_T0, R_T1, 0)
															: rv_b(1, R_T0, 0, 0));
		if (replay == UINT32_MAX)
			vc->fail[vc->fail_count++] = branch;
		else
			rv_bind(e, branch, replay);
	}
}

/* Fold a matching lane into the NV bit of t1 without a branch per product. */
static void cold_tiny(rv_emitter *e, rv_fp_result r) {
	min_normal(e, R_T2, r.size);
	while (r.tiny_dsts) {
		probe_result(e, &r, R_T2);
		if (r.kind == RV_FP_SCALAR) {
			rv_alu(e, R_T0, 4, R_T0, R_T2, 0);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1)); /* seqz */
		}
		rv_shift_i(e, R_T0, R_T0, 4, C64_SHIFT_LSL);
		rv_alu(e, R_T1, 6, R_T1, R_T0, 0);
	}
}

/* A failed load observes only the products retired before it. Restore VL
	and clear vstart after a possibly partial vector load. a3 still contains
	the incoming NX, while a0 holds NX for the ordinary load-PC exit. */
void rv_v_fp_fault(rv_emitter *e, rv_fp_result r, uint32_t replay) {
	rv_put(e, rv_csr(R_A0, 2, 0, 1));
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A0, 0x1e));
	if (r.tiny_dsts) {
		if (r.kind == RV_FP_VECTOR)
			rv_put(e, rv_vset(r.size));
		cold_tiny(e, r);
		/* A minimum normal alone is exact. Ignore it when fflags == 0. */
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_A0, 1));
		rv_addi(e, R_T2, R_T2, -1);
		rv_alu(e, R_T1, 7, R_T1, R_T2, 0);
	}
	if (!e->art->key.exact && rv_offset(e) - replay <= 4096) {
		rv_bind(e, rv_edge(e, rv_b(1, R_T1, 0, 0)), replay);
	} else {
		uint32_t ok = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), replay);
		rv_bind(e, ok, rv_offset(e));
	}
}

void rv_v_fp_dispatch(rv_emitter *e, const struct rv_vec_cold *vc, uint32_t stub) {
	rv_bind(e, vc->fp_branch, rv_offset(e));
	rv_fp_result r = vc->fp_probe;
	if (r.tiny_dsts) {
		/* OF/DZ can belong to a different operation or lane. Check for
			before-rounding tininess before publishing any of its flags.
			UF already entails UFC and IXC, so it never needs this probe. */
		rv_put(e, rv_i(RV_IMM, R_T2, 7, R_A0, 2));
		uint32_t uf = rv_edge(e, rv_b(1, R_T2, 0, 0));
		cold_tiny(e, r);
		rv_bind(e, uf, rv_offset(e));
	}
	rv_bind(e, rv_edge(e, rv_j(R_T0, 0)), stub);
	uint32_t invalid = UINT32_MAX;
	if (e->art->key.exact)
		invalid = rv_edge(e, rv_b(1, R_T1, 0, 0));
	rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->fp_resume);
	rv_bind(e, invalid, rv_offset(e));
	/* Only replay reaches here. The FPCR check precedes the FMA and
		jumps past this restore, while a successful dispatch resumed above. */
	if (vc->fp_acc != vc->fp_backup)
		rv_v_op(e, 23, VV, vc->fp_acc, 0, vc->fp_backup);
	if (vc->prior_fma.fn) {
		/* The first store is irrevocable. Recompute only the preceding
			FMA's NX in its private copy, without touching guest memory. */
		rv_fp_nx p = vc->prior_fma;
		rv_put(e, rv_csr(0, 5, 0, 1));
		rv_put(e, rv_vop(p.fn, FVV, p.acc, p.n, p.m));
		rv_put(e, rv_csr(R_A3, 2, 0, 1));
	}
}

void rv_v_finish_fp(rv_emitter *e, struct rv_vec_cold *vc, unsigned i, rv_fp_result result) {
	uint32_t replay = UINT32_MAX;
	bool arithmetic = result.kind != RV_FP_PRECISION && result.sets_nx;
	if (!arithmetic) {
		rv_v_guard_fflags(e, vc);
	} else {
		e->has_fp_flags = true;
		read_fflags(e);
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A0, 0x1e));
		/* The tiny probe leaves its nonzero comparison constant in t1.
			Reuse this branch and its split-code trampoline for replay. */
		replay = rv_offset(e);
		vc->fp_branch = rv_edge(e, rv_b(1, R_T1, 0, 0));
		if (vc->origin != i || result.kind == RV_FP_VECTOR) {
			vc->fp_probe = result;
			vc->saved_nx = vc->flush_fflags;
		}
	}
	/* Adjacent groups can reuse this read. The partial-vector epilogue
		uses a0 to zero the high half, so exclude those results. */
	if (result.kind != RV_FP_VECTOR || (e->unit->origins[i].word & rv_v_bit(30)))
		e->nx_in_a0_at = i + 1;
	/* A suffix of guarded indexed transfers cannot change fflags. Drain
		IXC with this read so a trailing store or loop exit sees it too. */
	unsigned next = i + 1;
	while (next < e->last_simd && e->vec_indexed[next])
		++next;
	bool flush_nx_now = !e->loop_defers_fflags && next >= e->last_simd &&
						(result.sets_nx || e->fflags_pending);
	if (result.tiny_dsts || flush_nx_now) {
		uint32_t exact = rv_edge(e, rv_b(0, R_A0, 0, 0));
		if (result.tiny_dsts)
			guard_tiny(e, vc, result, replay);
		if (flush_nx_now) {
			rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
			rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		}
		rv_bind(e, exact, rv_offset(e));
	}
	/* A successful cold dispatch cleared fflags and committed all sticky
		bits, so skip both the ordinary NX probes and the final IXC drain. */
	if (arithmetic)
		vc->fp_resume = rv_offset(e);
	e->fflags_pending = !flush_nx_now && (result.sets_nx || e->fflags_pending);
}

static void narrow_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	bool upper = h->length == 16;
	bool dbl = (h->word & rv_v_bit(22)) != 0;
	unsigned dst_size = dbl ? 4u : 2u;
	if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return;
		bool direct = !upper && h->rd != h->rn;
		unsigned result = direct ? h->rd : rv_v_scratch(e, &reserved);
		if (!upper)
			rv_v_op(e, 23, VI, result, 0, 0);
		rv_v_set_word(e, rv_v_half_config(dst_size), 0);
		rv_v_op(e, 18, FVV, result, h->rn, RV_VFNCVT_F_F);
		if (!direct) {
			rv_v_config(e, 8);
			if (upper)
				rv_v_op(e, 14, VI, h->rd, result, 1);
			else
				rv_v_op(e, 23, VV, h->rd, 0, result);
		}
		return;
	}
	/* Keep dirty destinations, aliases and FCVTN2's low half intact until
		all guards pass. Allocate scratch before recording any cold spills. */
	bool direct = !upper && h->rd != h->rn && !(e->q_dirty & rv_v_bit(h->rd));
	unsigned result = direct ? h->rd : rv_v_scratch(e, &reserved);
	unsigned mask = rv_v_scratch(e, &reserved);
	unsigned tmp = rv_v_scratch(e, &reserved);
	if (rv_has(e, C64_FP_FZ))
		rv_v_save_batch_nx(e, i);
	struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
	if (!vc)
		return;
	if (rv_has(e, C64_FP_FZ)) {
		vc->saved_nx = vc->flush_fflags;
		rv_v_emit_fz_guard(e, vc, h->rn, 32u, 32u, tmp, mask);
	}
	/* Tail-undisturbed narrowing keeps the high 64 bits zero. */
	if (!upper)
		rv_v_op(e, 23, VI, result, 0, 0);
	/* VL=2/e32,mf2 (2D->2S) or VL=4/e16,mf2 (4S->4H) makes wide operand m1 at every VLEN. */
	rv_v_set_word(e, rv_v_half_config(dst_size), 0);
	rv_v_op(e, 18, FVV, result, h->rn, RV_VFNCVT_F_F);
	/* Signaling vmflt catches canonicalized quiet NaNs for payload replay. */
	rv_v_op(e, 27, FVV, mask, result, result);
	if (rv_has(e, C64_FP_FZ))
		rv_v_emit_fz_guard(e, vc, result, 32u, 32u, tmp, mask);
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_PRECISION, .size = dst_size, .sets_nx = true,
											.tiny_dsts = rv_v_bit(result),
											.tmp = tmp, .mask = mask});
	if (!direct) {
		rv_v_config(e, 8);
		if (upper)
			rv_v_op(e, 14, VI, h->rd, result, 1); /* vslideup.vi preserves lane 0 */
		else
			rv_v_op(e, 23, VV, h->rd, 0, result);
	}
}

/* AdvSIMD scalar and vector mask comparisons share the same predicates.
	Only EQ is quiet. FCMLE #0 shares the FCMEQ_ZERO helper with FCMEQ #0. */
bool rv_v_prepare_cmp(rv_emitter *e, const c64_helper *h, unsigned i, rv_fp_cmp *cmp,
					struct rv_vec_cold **vc_out) {
	struct rv_vec_cold *vc = nullptr;
	if (!e->fpcr_checked || rv_has(e, C64_FP_FZ)) {
		vc = rv_v_fp_cold(e, i);
		if (!vc)
			return false;
	}
	if (vc_out)
		*vc_out = vc;
	bool u = (h->word & rv_v_bit(29)) != 0;
	switch (h->id) {
	case C64_H_VFCMEQ:
		*cmp = (rv_fp_cmp){.predicate = RV_CMP_EQ};
		break;
	case C64_H_VFCMEQ_ZERO:
		*cmp = (rv_fp_cmp){.zero = true, .predicate = u ? RV_CMP_LE : RV_CMP_EQ};
		break;
	case C64_H_VFCMP_REG:
		*cmp = (rv_fp_cmp){.reverse = true, .absolute = (h->word & rv_v_bit(11)) != 0,
							.predicate = (h->word & rv_v_bit(23)) ? RV_CMP_LT : RV_CMP_LE};
		break;
	case C64_H_VFCMP_ZERO:
		*cmp = (rv_fp_cmp){.zero = true, .reverse = !(h->word & rv_v_bit(13)),
							.predicate = u ? RV_CMP_LE : RV_CMP_LT};
		break;
	default: e->status = C64_ERR_FORMAT; return false;
	}
	return true;
}

void rv_v_cmp_flags(rv_emitter *e) {
	/* FEQ/VMFEQ signal only for sNaN, LT/LE for either NaN. Consume NV
		without disturbing NX from preceding arithmetic or guest sticky flags. */
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 16));
	uint32_t no_invalid = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_csr(0, 7, 16, 1)); /* csrci fflags, NV */
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 1)); /* FPSR.IOC */
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, no_invalid, rv_offset(e));
}

void rv_v_fp_cmp_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	if (h->rd)
		rv_v_flush_one(e, 0);
	reserved |= 1u;
	bool abs_cmp = h->id == C64_H_VFCMP_REG && (h->word & rv_v_bit(11)) != 0;
	bool zero_rhs = h->id == C64_H_VFCMEQ_ZERO || h->id == C64_H_VFCMP_ZERO;
	unsigned z = rv_v_scratch(e, &reserved);
	unsigned n = abs_cmp ? rv_v_scratch(e, &reserved) : h->rn;
	unsigned m = abs_cmp ? rv_v_scratch(e, &reserved) : zero_rhs ? z : h->rm;
	unsigned fz_tmp = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
	unsigned fz_mask = rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
	rv_fp_cmp cmp;
	struct rv_vec_cold *vc = nullptr;
	if (!rv_v_prepare_cmp(e, h, i, &cmp, &vc))
		return;
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (rv_has(e, C64_FP_FZ))
		rv_v_emit_fz_guard(e, vc, h->rn, cmp.zero ? 32u : h->rm, 32u, fz_tmp, fz_mask);
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	if (cmp.absolute) {
		rv_v_op(e, 10, FVV, n, h->rn, h->rn); /* vfabs.v */
		rv_v_op(e, 10, FVV, m, h->rm, h->rm);
	}
	rv_v_op(e, 23, VI, z, 0, 0);
	unsigned fn = cmp.predicate == RV_CMP_EQ ? 24u : cmp.predicate == RV_CMP_LT ? 27u : 25u;
	rv_v_op(e, fn, FVV, 0, cmp.reverse ? m : n, cmp.reverse ? n : m);
	if (!rv_has(e, C64_FAST_FP))
		rv_v_cmp_flags(e);
	unsigned out = h->rd ? h->rd : z;
	rv_put(e, rv_vop(23, VI, out, z, 31) & ~rv_v_bit(25)); /* vmerge.vim out, z, -1, v0 */
	if (!h->rd)
		rv_v_op(e, 23, VV, 0, 0, out);
}

void rv_v_vfrint_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	/* Bits U:23:12 select N, M, P, Z, A, X, reserved, I. With FPCR == 0
		both X and I use RNE, and only X reports inexact. */
	static const unsigned rmap[] = {0, 2, 3, 1, 4, 0, 0, 0};
	unsigned mode = ((h->word >> 27) & 4u) | ((h->word >> 22) & 2u) | ((h->word >> 12) & 1u);
	unsigned rm = rmap[mode];
	unsigned n = h->rn;
	bool fast_fp = rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ);
	unsigned saved_v0 = 32u;
	if (fast_fp && e->fpcr_checked && h->length == 16 && (e->q_loaded & 1u) &&
		reserved != UINT32_MAX) {
		saved_v0 = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, saved_v0, 0, 0); /* preserve v0 without memory roundtrip */
		if (!n)
			n = saved_v0;
	} else {
		rv_v_flush_one(e, 0);
		e->q_loaded &= ~1u;
		reserved |= 1u;
		if (!n) {
			n = rv_v_scratch(e, &reserved);
			rv_v_op(e, 23, VV, n, 0, 0); /* preserve the source before using v0 as mask */
		}
	}
	unsigned tmp = rv_v_scratch(e, &reserved);
	struct rv_vec_cold *vc = nullptr;
	if (!fast_fp || !e->fpcr_checked) {
		vc = rv_v_fp_cold(e, i);
		if (!vc)
			return;
	}
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (!fast_fp) {
		if (rv_has(e, C64_FP_FZ))
			rv_v_emit_fz_guard(e, vc, n, 32u, 32u, tmp, 0u);
		/* A quiet self-compare detects sNaNs for payload-preserving replay.
			Under C64_FP_FZ (which allows FPCR.DN), signal on qNaNs too.
			Save the incoming NX so suppressing IXC never loses an earlier exception. */
		rv_v_op(e, rv_has(e, C64_FP_FZ) ? 27u : 24u, FVV, 0, n, n);
		rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
		e->loop_reads_fflags = true;
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 16));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	}
	/* Only |x| < 2^fraction_bits can have a fractional part. With mask
		undisturbed, larger integers, infinities and NaNs retain their bits. */
	rv_v_op(e, 10, FVV, tmp, n, n); /* vfabs.v */
	rv_li(e, R_A0, h->size == 8 ? UINT64_C(0x4330000000000000) : UINT64_C(0x4b000000));
	rv_v_op(e, 26, VX, 0, tmp, R_A0); /* vmsltu.vx */
	if (rm > 1)
		rv_put(e, rv_csr(0, 5, rm, 2)); /* fsrmi */
	rv_put(e, rv_vop(18, FVV, tmp, n, rm == 1 ? 7u : 1u) & ~rv_v_bit(25)); /* vfcvt[.rtz].x.f.v */
	rv_put(e, rv_vop(18, FVV, tmp, tmp, 3) & ~rv_v_bit(25)); /* vfcvt.f.x.v, exact */
	if (rm > 1)
		rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi rne */
	rv_v_op(e, 8, FVV, h->rd, tmp, n); /* vfsgnj.vv also restores -0 */
	if (saved_v0 < 32u && h->rd != 0)
		rv_v_op(e, 23, VV, 0, 0, saved_v0);
	if (!fast_fp) {
		if (mode == 5) {
			e->fflags_pending = true;
		} else {
			rv_put(e, rv_csr(0, 1, R_T0, 1)); /* fsflags t0 */
			e->rvv_fp_pending = false;
		}
	}
}

static unsigned fp16_same_key(uint32_t w) {
	return (((w >> 29) & 1u) << 4) | (((w >> 23) & 1u) << 3) | ((w >> 11) & 7u);
}

/* Widening is exact except for NaN handling and produces full .2D/.4S vectors.
	Narrowing, partial results and changes of result width end the run. */
static unsigned batch_width(const c64_helper *h) {
	if (h->id == C64_H_VFP_PRECISION && (h->word & rv_v_bit(12)))
		return (h->word & rv_v_bit(22)) ? 8u : 4u;
	if (h->length == 16 && h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS &&
		!(h->id == C64_H_VFADD && (h->word & rv_v_bit(29))))
		return h->size;
	if (h->length == 16 && h->id == C64_H_VFP16_SAME) {
		unsigned key = fp16_same_key(h->word);
		if (key == 1u || key == 2u || key == 9u || key == 10u || key == 19u)
			return 2u;
	}
	return 0;
}

static bool product(const c64_helper *h) {
	if (h->id == C64_H_VFMUL || h->id == C64_H_VFMLA || h->id == C64_H_VFMLS)
		return true;
	if (h->id == C64_H_VFP16_SAME) {
		unsigned key = fp16_same_key(h->word);
		return key == 1u || key == 9u || key == 19u;
	}
	return false;
}

/* A store always ends speculation. When two double FMAs are separated
	by proven indexed transfers, the first can retire with a result range
	check. Keep its inputs available for reconstructing NX on cold replay. */
static bool before_store(const rv_emitter *e, unsigned i, uint32_t *reserved, uint32_t *written) {
	if (rv_has(e, C64_FP_FZ) || e->fflags_pending || e->loop_defers_fflags || !e->fpcr_checked ||
		e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) ||
		!rv_has(e, C64_ZBA) || !rv_has(e, C64_ZBS))
		return false;
	uint32_t touched = *reserved;
	bool store = false, next = false;
	for (unsigned k = i + 1; k < e->last_simd; ++k) {
		c64_helper h;
		if (e->diamond_join[k] || e->unit->origins[k].opcode != C64_OP_SIMD ||
			!rv_classify_helper(e->unit->origins[k].word, &h))
			return false;
		if (e->vec_indexed[k] == 8) {
			if (k == i + 1 && !h.load)
				store = true;
			if (!store)
				return false;
		} else if (store && !next && batch_width(&h) == 8 &&
					(h.id == C64_H_VFMLA || h.id == C64_H_VFMLS))
			next = true;
		else
			return false;
		touched |= h.effects.read_vec | h.effects.write_vec;
		*written |= h.effects.write_vec;
	}
	if (!next || __builtin_popcount(touched | e->q_loaded | e->loop_q_pin | e->loop_q_ro) > 26)
		return false;
	*reserved = touched;
	return true;
}

static void retire_fma(rv_emitter *e, const c64_helper *h, struct rv_vec_cold *vc,
						unsigned fn, unsigned tmp, unsigned mask, uint32_t written) {
	/* At FPCR=0, exponents 2..2046 exclude invalid, overflow, underflow
		and rounding up to minimum normal. Shift away the sign and add one
		exponent unit: infinity and NaN wrap into the low interval too. */
	min_normal(e, R_T1, 8);
	rv_put(e, rv_scalar(RV_SH1ADD, R_T2, R_T1, R_T1));
	rv_v_op(e, 37, VI, tmp, h->rd, 1);
	rv_v_op(e, 0, VX, tmp, tmp, R_T1);
	rv_v_op(e, 26, VX, mask, tmp, R_T2);
	rv_v_op(e, 16, MVV, R_T0, mask, 16);
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	vc->fp_saved = rv_v_bit(h->rd);
	vc->fp_copies = rv_v_bit(vc->fp_backup);
	rv_fp_nx p = {.fn = (uint8_t)fn, .acc = vc->fp_backup, .n = h->rn, .m = h->rm};
	if (written & rv_v_bit(h->rn)) {
		rv_v_op(e, 23, VV, tmp, 0, h->rn);
		p.n = (uint8_t)tmp;
	}
	if (written & rv_v_bit(h->rm)) {
		rv_v_op(e, 23, VV, mask, 0, h->rm);
		p.m = (uint8_t)mask;
	}
	e->prior_fma = p;
	e->fflags_pending = true;
}

/* One scratch mask can also receive a faulting Q load. The shifted
	result and any saved products must be distinct from every operand. */
static void plan_batch(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (rv_has(e, C64_FP_FZ))
		return;
	unsigned width = batch_width(h);
	if (!width)
		return;
	struct rv_fp_batch batch = {.origin = i, .size = width};
	uint32_t touched = 0, dsts = 0, fp = 0, tiny = 0, multi = 0;
	uint32_t reserved = 0, flush = 0;
	unsigned products = 0, copies = 0, keep = 0;
	bool loads = false, probe = false;
	c64_helper next;
	for (unsigned k = i;;) {
		uint32_t writes = h->effects.write_vec;
		touched |= h->effects.read_vec | writes;
		if (h->count) {
			if (!rv_v_batch_load(e, h, k, true) || (writes & fp))
				break;
			/* A multi-register load can partially overwrite several Qs.
				Only admit it if their initial state is already recoverable. */
			if (h->count > 1) {
				if (dsts & writes)
					break;
				multi |= writes;
			}
			loads = true;
		} else {
			if (batch_width(h) != width)
				break;
			if (tiny & writes) {
				if (!loads)
					break;
				++copies;
				tiny &= ~writes;
			}
			if (product(h)) {
				if (++products > RV_FP_TINY_LIMIT)
					break;
				tiny |= writes;
			}
			if ((unsigned)__builtin_popcount(touched) + copies + (products ? 2u : 1u) > 32u)
				break;
			fp |= writes;
			/* Never include trailing loads. Only an FP operation can
				finish the group and publish its accumulated flags. */
			batch.end = k + 1;
			batch.dsts = dsts | writes;
			batch.sets_nx |= h->id != C64_H_VFP_PRECISION;
			reserved = touched;
			flush = multi;
			keep = copies;
			probe = products != 0;
		}
		dsts |= writes;
		if (++k == e->unit->instructions || e->diamond_join[k] ||
			e->unit->origins[k].opcode != C64_OP_SIMD ||
			!c64_helper_classify(e->unit->origins[k].word, &next))
			break;
		c64_helper snh;
		unsigned spg;
		uint16_t spmask;
		if (rv_sve_as_neon(&next, &snh, &spg, &spmask)) {
			if (spg < 8u && (e->sve_p_checked[spg] & spmask) != spmask)
				break;
			next = snh;
		}
		if (!rv_vector_form(&next) && !(rv_has(e, C64_ZVFH) && rv_zvfh_form(&next)))
			break;
		h = &next;
	}
	if (batch.end <= i + 1)
		return;
	batch.mask = rv_v_scratch(e, &reserved);
	if (probe)
		batch.tmp = rv_v_scratch(e, &reserved);
	for (unsigned k = 0; k < keep; ++k)
		batch.spare |= rv_v_bit(rv_v_scratch(e, &reserved));

	/* Pre-flush each old destination once. With free registers, snapshot
		dirty Qs there instead so a pinned loop does not spill every iteration. */
	uint64_t dirty = batch.dsts & (e->q_dirty | e->f_dirty);
	uint32_t saved = 0, backups = 0;
	uint64_t free_q = (uint32_t)~(reserved | e->q_loaded | e->loop_q_pin | e->loop_q_ro);
	while (dirty) {
		unsigned q = (unsigned)__builtin_ctzll(dirty);
		dirty &= dirty - 1u;
		rv_v_flush_scalar_one(e, q);
		if (free_q && (e->q_dirty & ~flush & rv_v_bit(q))) {
			unsigned copy = (unsigned)__builtin_ctzll(free_q);
			free_q &= free_q - 1u;
			rv_v_op(e, 23, VV, copy, 0, q);
			saved |= rv_v_bit(q);
			backups |= rv_v_bit(copy);
		} else
			rv_v_flush_one(e, q);
	}
	if (batch.sets_nx)
		rv_v_save_batch_nx(e, i);
	batch.cold = e->vec_cold_count;
	struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
	if (!vc)
		return;
	vc->fp_saved = saved;
	vc->fp_copies = backups;
	e->fp_batch = batch;
}

static void widen_emit(rv_emitter *e, const c64_helper *h, struct rv_vec_cold *vc,
						unsigned result, unsigned mask, unsigned tmp, unsigned fz_mask) {
	bool dbl = (h->word & rv_v_bit(22)) != 0;
	unsigned src_size = dbl ? 4u : 2u;
	unsigned dst_size = dbl ? 8u : 4u;
	unsigned src = h->rn;
	if (h->length == 16) {
		rv_v_config(e, 8);
		rv_v_op(e, 15, VI, mask, src, 1); /* vslidedown.vi at e64,m1 */
		src = mask;
	} else if (src == result) {
		/* A widening conversion needs disjoint source and destination. */
		rv_v_op(e, 23, VV, mask, 0, src);
		src = mask;
	}
	rv_v_set_word(e, rv_v_half_config(src_size), 0);
	if (rv_has(e, C64_FP_FZ))
		rv_v_emit_fz_guard(e, vc, src, 32u, 32u, tmp, fz_mask);
	rv_v_op(e, 18, FVV, result, src, RV_VFWCVT_F_F);
	rv_v_config(e, dst_size);
}

static void recip_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
		return;
	bool is_step = h->id == C64_H_VFDIV;
	bool is_rsqrt = is_step ? ((h->word & rv_v_bit(23)) != 0) : (h->id == C64_H_VUCVTF);
	bool d64 = h->size == 8;
	unsigned n = h->rn, m = is_step ? h->rm : 0u;
	rv_v_flush_one(e, 0);
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	reserved |= 1u;
	if (!n) {
		n = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, n, 0, 0);
	}
	if (is_step && !m) {
		m = h->rn == 0 ? n : rv_v_scratch(e, &reserved);
		if (m != n)
			rv_v_op(e, 23, VV, m, 0, 0);
	}
	unsigned out = (h->rd && h->rd != n && (!is_step || h->rd != m))
						? h->rd
						: rv_v_scratch(e, &reserved);
	unsigned s1 = rv_v_scratch(e, &reserved);
	unsigned s2 = rv_v_scratch(e, &reserved);
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (is_step) {
		/* FRECPS: fma(-a, b, 2.0) with 0*inf -> 2.0;
			FRSQRTS: fma(-a, b, 3.0) * 0.5 with 0*inf -> 1.5. */
		uint64_t k_init = is_rsqrt ? (d64 ? UINT64_C(0x4008000000000000) : UINT64_C(0x40400000))
									: (d64 ? UINT64_C(0x4000000000000000) : UINT64_C(0x40000000));
		rv_li(e, R_A0, k_init);
		rv_v_op(e, 23, VX, out, 0, R_A0);
		rv_v_op(e, 47, FVV, out, n, m);
		if (is_rsqrt) {
			rv_li(e, R_A0, d64 ? UINT64_C(0x3fe0000000000000) : UINT64_C(0x3f000000));
			rv_v_op(e, 23, VX, s1, 0, R_A0);
			rv_v_op(e, 36, FVV, out, out, s1);
			rv_li(e, R_A0, d64 ? UINT64_C(0x3ff8000000000000) : UINT64_C(0x3fc00000));
		}
		rv_v_op(e, 24, FVV, s1, n, n);
		rv_v_op(e, 24, FVV, s2, m, m);
		rv_v_op(e, 25, MVV, s1, s1, s2);
		rv_v_op(e, 28, FVV, s2, out, out);
		rv_v_op(e, 25, MVV, 0, s1, s2);
		rv_put(e, rv_vop(23, VX, out, out, R_A0) & ~rv_v_bit(25));
	} else {
		/* FRECPE / FRSQRTE: hardware 7-bit estimate + 1 finite-guarded Newton step (~14-bit). */
		rv_v_op(e, 19, FVV, out, n, is_rsqrt ? 4u : 5u);
		if (is_rsqrt) {
			rv_v_op(e, 36, FVV, s2, out, out);
			rv_li(e, R_A0, d64 ? UINT64_C(0x4008000000000000) : UINT64_C(0x40400000));
			rv_v_op(e, 23, VX, s1, 0, R_A0);
			rv_v_op(e, 47, FVV, s1, n, s2);
			rv_li(e, R_A0, d64 ? UINT64_C(0x3fe0000000000000) : UINT64_C(0x3f000000));
			rv_v_op(e, 23, VX, s2, 0, R_A0);
			rv_v_op(e, 36, FVV, s1, s1, s2);
		} else {
			rv_li(e, R_A0, d64 ? UINT64_C(0x4000000000000000) : UINT64_C(0x40000000));
			rv_v_op(e, 23, VX, s1, 0, R_A0);
			rv_v_op(e, 47, FVV, s1, n, out);
		}
		rv_v_op(e, 2, FVV, s2, s1, s1);
		rv_v_op(e, 24, FVV, 0, s2, s2);
		rv_v_op(e, 36, FVV, s1, out, s1);
		rv_put(e, rv_vop(23, VV, out, out, s1) & ~rv_v_bit(25));
	}
	if (out != h->rd)
		rv_v_op(e, 23, VV, h->rd, 0, out);
}

void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	if (rv_fast_fp_vec_form(h)) {
		recip_emit(e, h, i, reserved);
		return;
	}
	bool widen = h->id == C64_H_VFP_PRECISION;
	if (widen && !(h->word & rv_v_bit(12))) {
		narrow_emit(e, h, i, reserved);
		return;
	}
	unsigned fp16_key = h->id == C64_H_VFP16_SAME ? fp16_same_key(h->word) : 0u;
	unsigned fp16_op4 = h->id == C64_H_VFP16_ELEM ? ((h->word >> 12) & 15u) : 0u;
	bool elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM ||
				h->id == C64_H_VFMLS_ELEM || h->id == C64_H_VFP16_ELEM;
	bool is_sqrt = h->id == C64_H_VUCVTF;
	bool is_acc = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
					h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM ||
					(h->id == C64_H_VFP16_ELEM && (fp16_op4 == 1u || fp16_op4 == 5u)) ||
					(h->id == C64_H_VFP16_SAME && (fp16_key == 1u || fp16_key == 9u));
	bool is_minmax = h->id == C64_H_VFP_MINMAX ||
					(h->id == C64_H_VFP16_SAME && (fp16_key == 6u || fp16_key == 14u));
	bool is_minmaxnm = h->id == C64_H_VFP_MINMAXNM ||
					(h->id == C64_H_VFP16_SAME && (fp16_key == 0u || fp16_key == 8u));
	bool is_fabd = (h->id == C64_H_VFSUB && (h->word & rv_v_bit(29))) ||
					(h->id == C64_H_VFP16_SAME && fp16_key == 26u);
	bool pair = (h->id == C64_H_VFADD || h->id == C64_H_VFP_MINMAX ||
				h->id == C64_H_VFP_MINMAXNM) && (h->word & rv_v_bit(29));
	bool needs_tiny = product(h) || h->id == C64_H_VFDIV || elem ||
					(h->id == C64_H_VFP16_SAME && fp16_key == 23u);
	unsigned op_fn;
	switch (h->id) {
	case C64_H_VFP_PRECISION: op_fn = 18; break;
	case C64_H_VFADD: op_fn = 0; break;
	case C64_H_VFSUB: op_fn = 2; break;
	case C64_H_VFMUL:
	case C64_H_VFMUL_ELEM: op_fn = 36; break;
	case C64_H_VFMLA:
	case C64_H_VFMLA_ELEM: op_fn = 44; break;
	case C64_H_VFMLS:
	case C64_H_VFMLS_ELEM: op_fn = 47; break;
	case C64_H_VFDIV: op_fn = 32; break;
	case C64_H_VFP_MINMAX:
	case C64_H_VFP_MINMAXNM: op_fn = (h->word & rv_v_bit(23)) ? 4u : 6u; break;
	case C64_H_VUCVTF: op_fn = 19; break;
	case C64_H_VFP16_ELEM:
		op_fn = fp16_op4 == 1u ? 44u : fp16_op4 == 5u ? 47u : 36u;
		break;
	case C64_H_VFP16_SAME:
		switch (fp16_key) {
		case 0u:
		case 6u: op_fn = 6u; break;
		case 8u:
		case 14u: op_fn = 4u; break;
		case 1u: op_fn = 44u; break;
		case 9u: op_fn = 47u; break;
		case 2u: op_fn = 0u; break;
		case 10u:
		case 26u: op_fn = 2u; break;
		case 19u: op_fn = 36u; break;
		case 23u: op_fn = 32u; break;
		default: e->status = C64_ERR_FORMAT; return;
		}
		break;
	default: e->status = C64_ERR_FORMAT; return;
	}
	if (rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ) && !is_minmax) {
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return;
		if (widen) {
			unsigned mask = rv_v_scratch(e, &reserved);
			widen_emit(e, h, nullptr, h->rd, mask, 0u, 0u);
			return;
		}
		if (pair && h->rn == h->rm && h->length == 16 && (h->size == 4 || h->size == 8)) {
			unsigned pa = rv_v_scratch(e, &reserved);
			rv_v_op(e, 15, VI, pa, h->rn, 1);
			rv_v_op(e, op_fn, FVV, pa, h->rn, pa);
			if (h->size == 4) {
				unsigned t1 = rv_v_scratch(e, &reserved);
				rv_v_op(e, 15, VI, t1, pa, 2);
				rv_v_op(e, 14, VI, pa, t1, 1);
				rv_v_op(e, 23, VV, h->rd, 0, pa);
				rv_v_op(e, 14, VI, h->rd, pa, 2);
			} else {
				rv_v_op(e, 12, VI, h->rd, pa, 0);
			}
			return;
		}
		unsigned pa = pair ? rv_v_scratch(e, &reserved) : h->rn;
		bool cache_elem = elem && !pair && h->length == 16;
		unsigned rhs = cache_elem ? rv_v_bcast_get(e, h->rm, h->lane_index, h->size, &reserved)
					: (elem || pair) ? rv_v_scratch(e, &reserved)
									: (is_sqrt ? 0u : h->rm);
		unsigned pair_idx = (pair && h->length == 16 && h->size == 4) ? rv_v_scratch(e, &reserved) : 0u;
		unsigned mask = pair ? rv_v_scratch(e, &reserved) : 0u;
		if (h->length == 8)
			rv_v_set_word(e, h->size == 2 ? rv_v_m1_half_config(2) : rv_v_two_s_config(), 0);
		if (elem && !cache_elem)
			rv_v_op(e, 12, VI, rhs, h->rm, h->lane_index);
		if (pair) {
			if (h->length == 16 && h->size == 4) {
				rv_v_op(e, 20, MVV, pair_idx, 0, 17);
				rv_v_op(e, 37, VI, pair_idx, pair_idx, 1);
				rv_v_op(e, 12, VV, pa, h->rn, pair_idx);
				rv_v_op(e, 12, VV, mask, h->rm, pair_idx);
				rv_v_op(e, 14, VI, pa, mask, 2);
				rv_v_op(e, 0, VI, pair_idx, pair_idx, 1);
				rv_v_op(e, 12, VV, rhs, h->rn, pair_idx);
				rv_v_op(e, 12, VV, mask, h->rm, pair_idx);
				rv_v_op(e, 14, VI, rhs, mask, 2);
			} else {
				rv_v_op(e, 23, VV, pa, 0, h->rn);
				rv_v_op(e, 14, VI, pa, h->rm, 1);
				rv_v_op(e, 15, VI, rhs, h->rn, 1);
				rv_v_op(e, 15, VI, mask, h->rm, 1);
				rv_v_op(e, 14, VI, rhs, mask, 1);
			}
		}
		rv_v_op(e, op_fn, FVV, h->rd, pa, rhs);
		if (is_fabd)
			rv_v_op(e, 10, FVV, h->rd, h->rd, h->rd);
		return;
	}
	if (i >= e->fp_batch.end)
		plan_batch(e, h, i);
	struct rv_fp_batch *batch = i < e->fp_batch.end ? &e->fp_batch : nullptr;
	bool finish = !batch || i + 1 == batch->end;
	bool nx = batch ? batch->sets_nx : !widen && !is_minmaxnm && !is_minmax;
	if (nx && !batch && !e->prior_fma.fn)
		rv_v_save_batch_nx(e, i);
	bool direct = batch || (!(e->q_dirty & rv_v_bit(h->rd)) &&
							((!is_minmax && !pair) || (h->rd != h->rn && h->rd != h->rm)));
	/* A standalone FMA can use its accumulator in place if we keep the
		old value for replay. Partial vectors also need the high half. */
	bool backup = is_acc && !direct && h->length == 16 && !rv_has(e, C64_FP_FZ);
	uint32_t written = 0;
	bool range = backup && !elem && h->size == 8 && h->rd != h->rn && h->rd != h->rm &&
				before_store(e, i, &reserved, &written);
	unsigned pa = pair ? rv_v_scratch(e, &reserved) : h->rn;
	unsigned rhs = (elem || pair) ? rv_v_scratch(e, &reserved) : (is_sqrt ? 0u : h->rm);
	unsigned pair_idx = (pair && h->length == 16 && h->size == 4) ? rv_v_scratch(e, &reserved) : 0u;
	unsigned scratch = direct ? 0u : rv_v_scratch(e, &reserved);
	unsigned result = direct || backup ? h->rd : scratch;
	unsigned mask = batch ? batch->mask : rv_v_scratch(e, &reserved);
	if (batch && (batch->tiny & rv_v_bit(result))) {
		/* A chain of FMLAs can round to minimum normal at any step. */
		uint64_t spare = batch->spare;
		unsigned copy = (unsigned)__builtin_ctzll(spare);
		batch->spare = (uint32_t)(spare & (spare - 1u));
		rv_v_op(e, 23, VV, copy, 0, result);
		batch->tiny = (batch->tiny & ~rv_v_bit(result)) | rv_v_bit(copy);
	}
	if (batch && needs_tiny)
		batch->tiny |= rv_v_bit(result);
	uint32_t tiny = batch ? batch->tiny : needs_tiny ? rv_v_bit(result) : 0u;
	unsigned tmp = batch ? batch->tmp : (tiny || rv_has(e, C64_FP_FZ)) ? rv_v_scratch(e, &reserved) : 0u;
	unsigned fz_mask = widen && rv_has(e, C64_FP_FZ) ? rv_v_scratch(e, &reserved) : 0u;
	struct rv_vec_cold *vc = nullptr;
	if (finish) {
		vc = batch ? &e->vec_cold[batch->cold] : rv_v_fp_cold(e, i);
		if (!vc)
			return;
		vc->prior_fma = e->prior_fma;
		e->prior_fma = (rv_fp_nx){0};
		if (backup) {
			vc->fp_acc = h->rd;
			vc->fp_backup = (uint8_t)scratch;
		}
	}
	if (widen) {
		widen_emit(e, h, vc, result, mask, tmp, fz_mask);
	} else {
		if (h->length == 8)
			rv_v_set_word(e, h->size == 2 ? rv_v_m1_half_config(2) : rv_v_two_s_config(), 0);
		if (elem)
			rv_v_op(e, 12, VI, rhs, h->rm, h->lane_index); /* vrgather.vi */
		if (pair) {
			if (h->length == 16 && h->size == 4) {
				rv_v_op(e, 20, MVV, pair_idx, 0, 17); /* vid.v */
				rv_v_op(e, 37, VI, pair_idx, pair_idx, 1);
				rv_v_op(e, 12, VV, pa, h->rn, pair_idx);
				rv_v_op(e, 12, VV, mask, h->rm, pair_idx);
				rv_v_op(e, 14, VI, pa, mask, 2);
				rv_v_op(e, 0, VI, pair_idx, pair_idx, 1);
				rv_v_op(e, 12, VV, rhs, h->rn, pair_idx);
				rv_v_op(e, 12, VV, mask, h->rm, pair_idx);
				rv_v_op(e, 14, VI, rhs, mask, 2);
			} else {
				rv_v_op(e, 23, VV, pa, 0, h->rn);
				rv_v_op(e, 14, VI, pa, h->rm, 1);
				rv_v_op(e, 15, VI, rhs, h->rn, 1);
				rv_v_op(e, 15, VI, mask, h->rm, 1);
				rv_v_op(e, 14, VI, rhs, mask, 1);
			}
		}
		if (rv_has(e, C64_FP_FZ))
			rv_v_emit_fz_guard(e, vc, pa, is_sqrt ? 32u : rhs, is_acc ? h->rd : 32u,
								tmp, mask);
		if (is_acc && !direct)
			rv_v_op(e, 23, VV, scratch, 0, h->rd);
		rv_v_op(e, op_fn, FVV, result, pa, rhs);
		if (is_fabd)
			rv_v_op(e, 10, FVV, result, result, result); /* vfabs.v */
	}
	if (range) {
		retire_fma(e, h, vc, op_fn, tmp, mask, written);
		return;
	}
	if (is_minmax) {
		/* FMIN/FMAX can return the numeric operand for a quiet NaN. */
		rv_v_op(e, 27, FVV, mask, pa, pa);
		rv_v_op(e, 27, FVV, mask, rhs, rhs);
	} else {
		/* Signal on every NaN, even if a later op overwrites the payload. */
		rv_v_op(e, 27, FVV, mask, result, result);
	}
	if (rv_has(e, C64_FP_FZ) && !widen && !is_minmax && !is_minmaxnm)
		rv_v_emit_fz_guard(e, vc, result, 32u, 32u, tmp, mask);
	if (!finish)
		return;
	unsigned dst_size = widen ? ((h->word & rv_v_bit(22)) ? 8u : 4u) : h->size;
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_VECTOR, .size = dst_size,
											.sets_nx = nx, .tiny_dsts = tiny, .tmp = tmp, .mask = mask});
	if (result != h->rd)
		rv_v_op(e, 23, VV, h->rd, 0, result);
}
