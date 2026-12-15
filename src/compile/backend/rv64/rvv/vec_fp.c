#include "compile/backend/rv64/rvv/internal.h"
#include "core/base/checked.h"

struct rv_vec_cold *rv_v_fp_cold(rv_emitter *e, unsigned i) {
	struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
	if (vc && !e->fpcr_checked) {
		rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
		e->fpcr_checked = true;
	}
	return vc;
}

static void read_fflags(rv_emitter *e) {
	rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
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
	rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T1, 16)); /* sltiu */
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
	if (size == 4)
		rv_li(e, rd, 1u << 24);
	else if (rv_has(e, C64_ZBS))
		rv_put(e, rv_scalar(RV_BSETI, rd, 0, 53));
	else {
		rv_addi(e, rd, 0, 1);
		rv_shift_i(e, rd, rd, 53, C64_SHIFT_LSL);
	}
}

static void probe_result(rv_emitter *e, rv_fp_result r, unsigned q, unsigned cmp) {
	if (r.kind == RV_FP_SCALAR) {
		bool dbl = r.size == 8;
		rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, R_T0, q, 0));
		rv_put(e, rv_i(dbl ? RV_IMM : RV_IMMW, R_T0, 1, R_T0, 1));
	} else {
		rv_v_op(e, 37, VI, r.tmp, q, 1);         /* vsll.vi */
		rv_v_op(e, 24, VX, r.mask, r.tmp, cmp); /* vmseq.vx */
		rv_v_op(e, 16, MVV, R_T0, r.mask, 16);  /* vcpop.m */
	}
}

static void guard_tiny(rv_emitter *e, struct rv_vec_cold *vc, rv_fp_result r, uint32_t replay) {
	min_normal(e, R_T1, r.size);
	uint64_t tiny = r.tiny_dsts;
	while (tiny) {
		unsigned q = (unsigned)__builtin_ctzll(tiny);
		tiny &= tiny - 1u;
		probe_result(e, r, q, R_T1);
		uint32_t branch = rv_edge(e, r.kind == RV_FP_SCALAR ? rv_b(0, R_T0, R_T1, 0)
															: rv_b(1, R_T0, 0, 0));
		if (replay == UINT32_MAX)
			vc->fail[vc->fail_count++] = branch;
		else
			rv_bind(e, branch, replay);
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
		min_normal(e, R_T2, r.size);
		uint64_t tiny = r.tiny_dsts;
		while (tiny) {
			unsigned q = (unsigned)__builtin_ctzll(tiny);
			tiny &= tiny - 1u;
			probe_result(e, r, q, R_T2);
			if (r.kind == RV_FP_SCALAR) {
				rv_alu(e, R_T0, 4, R_T0, R_T2, 0);
				rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T0, 1)); /* seqz */
			}
			/* A match forces the same replay as NV without another branch. */
			rv_shift_i(e, R_T0, R_T0, 4, C64_SHIFT_LSL);
			rv_alu(e, R_T1, 6, R_T1, R_T0, 0);
		}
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
	/* Keep dirty destinations, aliases and FCVTN2's low half intact until
		all guards pass. Allocate scratch before recording any cold spills. */
	bool direct = !upper && h->rd != h->rn && !(e->q_dirty & rv_v_bit(h->rd));
	unsigned result = direct ? h->rd : rv_v_scratch(e, &reserved);
	unsigned mask = rv_v_scratch(e, &reserved);
	unsigned tmp = rv_v_scratch(e, &reserved);
	struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
	if (!vc)
		return;
	/* Tail-undisturbed narrowing keeps the high 64 bits zero. */
	if (!upper)
		rv_v_op(e, 23, VI, result, 0, 0);
	/* VL=2, e32,mf2 makes the wide operand e64,m1 at every VLEN. */
	rv_v_set_word(e, rv_v_half_config(4), 0);
	rv_v_op(e, 18, FVV, result, h->rn, RV_VFNCVT_F_F);
	/* Signaling vmflt catches canonicalized quiet NaNs for payload replay. */
	rv_v_op(e, 27, FVV, mask, result, result);
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_PRECISION, .size = 4, .sets_nx = true,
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
bool rv_v_prepare_cmp(rv_emitter *e, const c64_helper *h, unsigned i, rv_fp_cmp *cmp) {
	if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
		return false;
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
	rv_fp_cmp cmp;
	if (!rv_v_prepare_cmp(e, h, i, &cmp))
		return;
	if (h->rd)
		rv_v_flush_one(e, 0);
	e->q_loaded &= ~1u;
	e->q_dirty &= ~1u;
	reserved |= 1u;
	unsigned z = rv_v_scratch(e, &reserved);
	unsigned n = cmp.absolute ? rv_v_scratch(e, &reserved) : h->rn;
	unsigned m = cmp.absolute ? rv_v_scratch(e, &reserved) : cmp.zero ? z : h->rm;
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (cmp.absolute) {
		rv_v_op(e, 10, FVV, n, h->rn, h->rn); /* vfabs.v */
		rv_v_op(e, 10, FVV, m, h->rm, h->rm);
	}
	rv_v_op(e, 23, VI, z, 0, 0);
	unsigned fn = cmp.predicate == RV_CMP_EQ ? 24u : cmp.predicate == RV_CMP_LT ? 27u : 25u;
	rv_v_op(e, fn, FVV, 0, cmp.reverse ? m : n, cmp.reverse ? n : m);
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
	rv_v_flush_one(e, 0);
	e->q_loaded &= ~1u;
	reserved |= 1u;
	if (!n) {
		n = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VV, n, 0, 0); /* preserve the source before using v0 as mask */
	}
	unsigned tmp = rv_v_scratch(e, &reserved);
	struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
	if (!vc)
		return;
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	/* A quiet self-compare detects sNaNs for payload-preserving replay.
		Save the incoming NX so suppressing IXC never loses an earlier exception. */
	rv_v_op(e, 24, FVV, 0, n, n);
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 16));
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	/* Only |x| < 2^fraction_bits can have a fractional part. With mask
		undisturbed, larger integers, infinities and qNaNs retain their bits. */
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
	if (mode == 5) {
		e->fflags_pending = true;
	} else {
		rv_put(e, rv_csr(0, 1, R_T0, 1)); /* fsflags t0 */
		e->rvv_fp_pending = false;
	}
}

/* Widening is exact except for NaN handling and produces full .2D vectors.
	Narrowing, partial results and changes of result width end the run. */
static unsigned batch_width(const c64_helper *h) {
	if (h->id == C64_H_VFP_PRECISION && (h->word & rv_v_bit(12)))
		return 8;
	if (h->length == 16 && h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS)
		return h->size;
	return 0;
}

static bool product(c64_helper_id id) {
	return id == C64_H_VFMUL || id == C64_H_VFMLA || id == C64_H_VFMLS;
}

static void plan_batch(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned width = batch_width(h);
	if (!width)
		return;
	struct rv_fp_batch batch = {.origin = i, .end = i};
	c64_helper next;
	for (;;) {
		uint32_t bit = rv_v_bit(h->rd);
		/* Keep each pending product live until its probe. Leave room for
			the next instruction's inputs, mask and shifted result scratch. */
		if ((batch.tiny & bit) || __builtin_popcount(batch.dsts | bit) > 24)
			break;
		if (product(h->id)) {
			if (__builtin_popcount(batch.tiny) == RV_FP_TINY_LIMIT)
				break;
			batch.tiny |= bit;
		}
		batch.dsts |= bit;
		batch.sets_nx |= h->id != C64_H_VFP_PRECISION;
		unsigned end = ++batch.end;
		if (end == e->unit->instructions || e->diamond_join[end] ||
			e->unit->origins[end].opcode != C64_OP_SIMD ||
			!c64_helper_classify(e->unit->origins[end].word, &next) ||
			batch_width(&next) != width || !rv_vector_form(&next))
			break;
		h = &next;
	}
	if (batch.end == i + 1)
		return;
	/* Save old accumulators once. All speculative writes, including FMLA
		and in-place conversions, can then use their guest Q registers. */
	uint64_t dirty = batch.dsts & (e->q_dirty | e->f_dirty);
	while (dirty) {
		unsigned q = (unsigned)__builtin_ctzll(dirty);
		dirty &= dirty - 1u;
		rv_v_flush_scalar_one(e, q);
		rv_v_flush_one(e, q);
	}
	if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
		return;
	e->fp_batch = batch;
}

static void widen_emit(rv_emitter *e, const c64_helper *h, unsigned result, unsigned mask) {
	unsigned src = h->rn;
	if (h->length == 16) {
		rv_v_op(e, 15, VI, mask, src, 1); /* vslidedown.vi at e64,m1 */
		src = mask;
	} else if (src == result) {
		/* A widening conversion needs disjoint source and destination. */
		rv_v_op(e, 23, VV, mask, 0, src);
		src = mask;
	}
	rv_v_set_word(e, rv_v_half_config(4), 0);
	rv_v_op(e, 18, FVV, result, src, RV_VFWCVT_F_F);
	rv_v_config(e, 8);
}

void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	bool widen = h->id == C64_H_VFP_PRECISION;
	if (widen && !(h->word & rv_v_bit(12))) {
		narrow_emit(e, h, i, reserved);
		return;
	}
	bool elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool is_sqrt = h->id == C64_H_VUCVTF;
	bool is_acc = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
					h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool needs_tiny = product(h->id) || h->id == C64_H_VFDIV || elem;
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
	default: e->status = C64_ERR_FORMAT; return;
	}
	if (i >= e->fp_batch.end)
		plan_batch(e, h, i);
	const struct rv_fp_batch *batch = i < e->fp_batch.end ? &e->fp_batch : nullptr;
	bool finish = !batch || i + 1 == batch->end;
	bool nx = batch ? batch->sets_nx : !widen && h->id != C64_H_VFP_MINMAXNM && h->id != C64_H_VFP_MINMAX;
	if (nx && (!batch || i == batch->origin))
		rv_v_save_batch_nx(e, i);
	if (batch)
		reserved |= batch->dsts; /* Never evict a speculative result to context. */
	bool direct = batch || (!(e->q_dirty & rv_v_bit(h->rd)) &&
							(h->id != C64_H_VFP_MINMAX || (h->rd != h->rn && h->rd != h->rm)));
	/* A load between products is a precise fault boundary. Keep the
		per-product probe, but use the accumulator itself as the result and
		reserve its old value for replay. Partial vectors need the high half. */
	bool backup = is_acc && !direct && h->length == 16;
	unsigned rhs = elem ? rv_v_scratch(e, &reserved) : (is_sqrt ? 0u : h->rm);
	unsigned scratch = direct ? 0u : rv_v_scratch(e, &reserved);
	unsigned result = direct || backup ? h->rd : scratch;
	unsigned mask = rv_v_scratch(e, &reserved);
	uint32_t tiny = batch ? batch->tiny : needs_tiny ? rv_v_bit(result) : 0u;
	unsigned tmp = finish && tiny ? rv_v_scratch(e, &reserved) : 0u;
	struct rv_vec_cold *vc = nullptr;
	if (finish) {
		/* Scratch spills and scalar input flushes have already committed.
			Exclude every speculative Q write from the replay snapshot. */
		vc = rv_v_fp_cold(e, batch ? batch->origin : i);
		if (!vc)
			return;
		if (batch)
			vc->q_dirty &= ~batch->dsts;
		if (backup) {
			vc->fp_acc = h->rd;
			vc->fp_backup = (uint8_t)scratch;
		}
	}
	if (widen) {
		widen_emit(e, h, result, mask);
	} else {
		if (h->length == 8)
			rv_v_set_word(e, rv_v_two_s_config(), 0);
		if (elem)
			rv_v_op(e, 12, VI, rhs, h->rm, h->lane_index); /* vrgather.vi */
		if (is_acc && !direct)
			rv_v_op(e, 23, VV, scratch, 0, h->rd);
		rv_v_op(e, op_fn, FVV, result, h->rn, rhs);
	}
	if (h->id == C64_H_VFP_MINMAX) {
		/* FMIN/FMAX can return the numeric operand for a quiet NaN. */
		rv_v_op(e, 27, FVV, mask, h->rn, h->rn);
		rv_v_op(e, 27, FVV, mask, h->rm, h->rm);
	} else {
		/* Signal on every NaN, even if a later op overwrites the payload. */
		rv_v_op(e, 27, FVV, mask, result, result);
	}
	if (!finish)
		return;
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_VECTOR, .size = widen ? 8u : h->size,
											.sets_nx = nx, .tiny_dsts = tiny, .tmp = tmp, .mask = mask});
	if (result != h->rd)
		rv_v_op(e, 23, VV, h->rd, 0, result);
}
