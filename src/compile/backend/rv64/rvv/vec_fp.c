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

/* Share one local routine per block. t0 is the alternate link register.
	On NV leave both fflags and the nonzero t1 intact for the caller's replay.
	Otherwise FPCR == 0 and all signaling self-compares passed, so the rounded
	results are final. Only NX without UF can still need a tininess probe. */
static void emit_fp_flags_stub(rv_emitter *e) {
	uint32_t skip = rv_edge(e, rv_j(0, 0));
	e->fp_flags_stub = rv_offset(e);
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_A0, 16));
	uint32_t invalid = rv_edge(e, rv_b(1, R_T2, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
	/* Index by DZ:OF:UF. Low to high nibbles contain the corresponding
		FPSR masks 0, 8, 4, 12, 2, 10, 6, 14. t1 already excludes NX. */
	rv_li(e, R_T2, c64_sign_extend(0xe6a2c480u, 32));
	rv_shift_i(e, R_T1, R_T1, 1, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 5, R_T2, R_T1, 0);
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, 14));
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A0, 1));
	rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 2));
	rv_alu(e, R_A0, 3, R_A0, R_T1, 0); /* sltu a0, UF, NX */
	rv_shift_i(e, R_T1, R_T1, 4, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
	rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T2, offsetof(c64_guest_context, fpsr)));
	rv_addi(e, R_T1, 0, 0);
	rv_bind(e, invalid, rv_offset(e));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	rv_bind(e, skip, rv_offset(e));
}

static uint32_t guard_arithmetic(rv_emitter *e, struct rv_vec_cold *vc) {
	read_fflags(e);
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A0, 0x1e));
	uint32_t ordinary = rv_edge(e, rv_b(0, R_T1, 0, 0));
	if (!e->fp_flags_stub)
		emit_fp_flags_stub(e);
	rv_bind(e, rv_edge(e, rv_j(R_T0, 0)), e->fp_flags_stub);
	/* The same branch handles NV and all tiny checks below. In the
		latter case t1 holds the nonzero minimum-normal comparison value. */
	uint32_t replay = rv_offset(e);
	vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	rv_bind(e, ordinary, rv_offset(e));
	return replay;
}

static void guard_tiny(rv_emitter *e, struct rv_vec_cold *vc, rv_fp_result r, uint32_t replay) {
	/* Only an inexact result rounded to exactly +/-min_normal can hide
		before-rounding tininess. Shift out the sign at the result width. */
	bool dbl = r.size == 8;
	if (dbl && rv_has(e, C64_ZBS))
		rv_put(e, rv_scalar(RV_BSETI, R_T1, 0, 53));
	else if (dbl) {
		rv_addi(e, R_T1, 0, 1);
		rv_shift_i(e, R_T1, R_T1, 53, C64_SHIFT_LSL);
	} else {
		rv_li(e, R_T1, 1u << 24);
	}
	while (r.tiny_dsts) {
		unsigned q = (unsigned)__builtin_ctz(r.tiny_dsts);
		r.tiny_dsts &= r.tiny_dsts - 1u;
		uint32_t branch;
		if (r.kind == RV_FP_SCALAR) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, R_T2, q, 0));
			rv_put(e, rv_i(dbl ? RV_IMM : RV_IMMW, R_T2, 1, R_T2, 1));
			branch = rv_edge(e, rv_b(0, R_T2, R_T1, 0));
		} else {
			rv_v_op(e, 37, VI, r.tmp, q, 1);          /* vsll.vi */
			rv_v_op(e, 24, VX, r.mask, r.tmp, R_T1); /* vmseq.vx */
			rv_v_op(e, 16, MVV, R_T0, r.mask, 16);   /* vcpop.m */
			branch = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if (replay == UINT32_MAX)
			vc->fail[vc->fail_count++] = branch;
		else
			rv_bind(e, branch, replay);
	}
}

void rv_v_finish_fp(rv_emitter *e, struct rv_vec_cold *vc, unsigned i, rv_fp_result result) {
	uint32_t replay = UINT32_MAX;
	if (result.kind == RV_FP_PRECISION || !result.sets_nx)
		rv_v_guard_fflags(e, vc);
	else
		replay = guard_arithmetic(e, vc);
	bool flush_nx_now = !e->loop_defers_fflags && i + 1 >= e->last_simd &&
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
	/* The ordinary path may retain NX. The exception path has already
		committed all sticky flags and leaves zero for any later drain. */
	e->fflags_pending = !flush_nx_now && (result.sets_nx || e->fflags_pending);
}

static void precision_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	bool widen = (h->word & rv_v_bit(12)) != 0, upper = h->length == 16;
	/* Keep dirty destinations, aliases and FCVTN2's low half intact until
		all guards pass. Allocate scratch before recording any cold spills. */
	bool direct = (widen || !upper) && h->rd != h->rn && !(e->q_dirty & rv_v_bit(h->rd));
	unsigned result = direct ? h->rd : rv_v_scratch(e, &reserved);
	unsigned mask = rv_v_scratch(e, &reserved);
	unsigned tmp = widen ? 0u : rv_v_scratch(e, &reserved);
	struct rv_vec_cold *vc = rv_v_fp_cold(e, i);
	if (!vc)
		return;
	unsigned src = h->rn;
	if (widen && upper) {
		rv_v_op(e, 15, VI, mask, src, 1); /* vslidedown.vi at e64,m1 */
		src = mask;
	} else if (!widen && !upper) {
		/* Tail-undisturbed narrowing keeps the high 64 bits zero. */
		rv_v_op(e, 23, VI, result, 0, 0);
	}
	/* VL=2, e32,mf2 makes the wide operand e64,m1 at every VLEN. */
	rv_v_set_word(e, rv_v_half_config(4), 0);
	rv_v_op(e, 18, FVV, result, src, widen ? RV_VFWCVT_F_F : RV_VFNCVT_F_F);
	if (widen)
		rv_v_config(e, 8);
	/* Signaling vmflt catches canonicalized quiet NaNs for payload replay. */
	rv_v_op(e, 27, FVV, mask, result, result);
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_PRECISION, .size = 4, .sets_nx = !widen,
											.tiny_dsts = widen ? 0u : rv_v_bit(result),
											.tmp = tmp, .mask = mask});
	if (!direct) {
		rv_v_config(e, 8);
		if (!widen && upper)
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

bool rv_v_is_vec_fp_op(const c64_helper *h) {
	return !h->count && h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS && rv_vector_form(h);
}

void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
	bool batchable = rv_v_is_vec_fp_op(h);
	bool elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool is_sqrt = h->id == C64_H_VUCVTF;
	bool is_acc = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
					h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
	bool needs_tiny = h->id == C64_H_VFMUL || h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
						h->id == C64_H_VFDIV || elem;
	unsigned op_fn;
	switch (h->id) {
	case C64_H_VFP_PRECISION: precision_emit(e, h, i, reserved); return;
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
	bool next_is_fp = false;
	c64_helper nh = {0};
	if (batchable && h->length == 16 && i + 1 < e->unit->instructions && !e->diamond_join[i + 1] &&
		e->unit->origins[i + 1].opcode == C64_OP_SIMD) {
		if (c64_helper_classify(e->unit->origins[i + 1].word, &nh) && rv_v_is_vec_fp_op(&nh) &&
			nh.size == h->size && nh.length == h->length)
			next_is_fp = true;
	}
	bool overwrites_mul =
		e->fp_batch_active && (e->fp_batch_mul_dsts & rv_v_bit(h->rd)) != 0;
	/* A clean in-place operand is recoverable from the guest context. */
	bool safe_defer_dst =
		batchable && !is_acc && !overwrites_mul &&
		!(h->id == C64_H_VFMUL && next_is_fp && nh.rd == h->rd) &&
		(e->fp_batch_active ? ((e->fp_batch_written & rv_v_bit(h->rd)) != 0)
							: !(e->q_dirty & rv_v_bit(h->rd)));
	bool defer_check = batchable && next_is_fp && safe_defer_dst;
	if (defer_check && !e->fp_batch_active) {
		if (!e->fpcr_checked && !rv_v_fp_cold(e, i))
			return;
		e->fp_batch_active = true;
		e->fp_batch_origin = i;
		e->fp_batch_q_dirty = e->q_dirty;
		e->fp_batch_f_dirty = e->f_dirty;
		e->fp_batch_f_double = e->f_double;
		e->fp_batch_written = 0;
		e->fp_batch_has_mul = false;
		e->fp_batch_mul_dsts = 0;
	}
	bool direct_dst = defer_check ||
						(!e->fp_batch_active && !(e->q_dirty & rv_v_bit(h->rd)) && h->rd != h->rn &&
						(is_sqrt || h->rd != h->rm) && !is_acc);
	/* Evicting a speculative result would publish it to the replay context. */
	if (e->fp_batch_active)
		reserved |= e->fp_batch_written;
	unsigned rhs = elem ? rv_v_scratch(e, &reserved) : (is_sqrt ? 0u : h->rm);
	unsigned result = direct_dst ? h->rd : rv_v_scratch(e, &reserved);
	unsigned mask = rv_v_scratch(e, &reserved);
	if (defer_check) {
		rv_v_op(e, op_fn, FVV, result, h->rn, rhs);
		/* Signaling self-compare folds even quiet NaNs into sticky NV. */
		rv_v_op(e, 27, FVV, mask, result, result);
		e->fp_batch_written |= rv_v_bit(h->rd);
		if (needs_tiny) {
			e->fp_batch_has_mul = true;
			e->fp_batch_mul_dsts |= rv_v_bit(result);
		}
		return;
	}
	bool was_batch = e->fp_batch_active;
	bool has_mul = needs_tiny || (was_batch && e->fp_batch_has_mul);
	uint32_t mul_dsts = (was_batch ? e->fp_batch_mul_dsts : 0u) |
						(needs_tiny ? rv_v_bit(result) : 0u);
	unsigned tmp = 0;
	if (has_mul) {
		uint32_t tmp_res = reserved | mul_dsts | rv_v_bit(result) | rv_v_bit(mask);
		tmp = rv_v_scratch(e, &tmp_res);
	}
	/* Scratch allocation may already have spilled old Q values. Only spill
		registers still dirty here that were also dirty at the replay origin. */
	struct rv_vec_cold *vc = rv_v_fp_cold(e, was_batch ? e->fp_batch_origin : i);
	if (!vc)
		return;
	if (was_batch) {
		vc->q_dirty &= e->fp_batch_q_dirty;
		vc->f_dirty = e->fp_batch_f_dirty;
		vc->f_double = e->fp_batch_f_double;
	}
	if (h->length == 8)
		rv_v_set_word(e, rv_v_two_s_config(), 0);
	if (elem)
		rv_v_op(e, 12, VI, rhs, h->rm, h->lane_index); /* vrgather.vi rhs, m, lane */
	if (is_acc)
		rv_v_op(e, 23, VV, result, 0, h->rd);
	rv_v_op(e, op_fn, FVV, result, h->rn, rhs);
	if (h->id == C64_H_VFP_MINMAX) {
		/* FMIN/FMAX can return the numeric operand for a quiet NaN. */
		rv_v_op(e, 27, FVV, mask, h->rn, h->rn);
		rv_v_op(e, 27, FVV, mask, h->rm, h->rm);
	} else {
		rv_v_op(e, 27, FVV, mask, result, result);
		e->fp_batch_active = false;
	}
	bool sets_nx = h->id != C64_H_VFP_MINMAXNM && h->id != C64_H_VFP_MINMAX;
	rv_v_finish_fp(e, vc, i, (rv_fp_result){.kind = RV_FP_VECTOR, .size = h->size, .sets_nx = sets_nx,
											.tiny_dsts = mul_dsts, .tmp = tmp, .mask = mask});
	if (!direct_dst)
		rv_v_op(e, 23, VV, h->rd, 0, result);
}
