#ifndef C64_RV64_EMITTER_H
#define C64_RV64_EMITTER_H
#include "compile/backend/rv64/rv64.h"
#include "core/abi/rv64_abi.h"
#include "core/abi/va.h"

/* Private state for lowering one already lifted unit. */
enum {
	RV_LOCAL_REGS = 10,
	RV_SIDE_LIMIT = 40,
	RV_COLD_TRAMPS = 128,
	RV_SPARSE_FAULT_OPS = 32,
	RV_LOOP_FLAG_SLOT_REG = 32,
	RV_LOOP_FLAG_SLOT = 2,
};
static_assert((unsigned)RV_LOOP_FLAG_SLOT >=
					(unsigned)RV_NEON_SCRATCH_FIRST + (unsigned)RV_NEON_SCRATCH_SLOTS &&
				(unsigned)RV_LOOP_FLAG_SLOT < (unsigned)RV_FLOAT_CALLEE);
#define RV_LOOP_FLAG_OFF \
	((int)(offsetof(c64_native_frame, slots) + (size_t)RV_LOOP_FLAG_SLOT * sizeof(uint64_t)))
enum { RV_SF_ADD = 1, RV_SF_SUB = 2, RV_SF_OR = 3, RV_SF_XOR = 4 };
enum { RV_FP_TINY_LIMIT = 8 };
typedef struct {
	enum { RV_FP_SCALAR, RV_FP_VECTOR, RV_FP_PRECISION } kind;
	unsigned size, tmp, mask;
	uint32_t tiny_dsts; /* Host F or V registers holding possible minimum normals. */
	bool sets_nx;
} rv_fp_result;
/* A range-checked FMA has retired. Its operands can reconstruct IXC if
	the next guard has to discard its own speculative flags. */
typedef struct {
	uint8_t fn, acc, n, m;
} rv_fp_nx;
typedef struct {
	c64_artifact *art;
	const c64_ir *unit;
	uint32_t q_loaded, q_dirty;
	unsigned q_size;
	uint32_t vset_word, vset_pos;
	uint8_t vxrm_mode;
	bool vxsat_pending, loop_defers_vxsat;
	struct {
		uint8_t src, lane, size, reg;
		bool valid;
	} v_bcast[4];
	uint8_t v_bcast_next;
	uint32_t f_loaded, f_dirty, f_double;
	uint8_t f_reg[32];
	bool word_mask, edge_flags, incoming_compare, fused, term_ccmp, lazy_result, chain, fpcr_checked,
		defer_mutation, f_ever_used, fflags_pending, stride_proven, hoist_t3;
	struct rv_fp_batch {
		uint32_t origin, end, dsts, tiny, spare;
		unsigned cold, size, tmp, mask;
		bool sets_nx;
	} fp_batch;
	rv_fp_nx prior_fma;
	bool loop_defers_fflags, scalar_fp_pending, rvv_fp_pending, loop_has_scalar_fp, loop_has_vec_fp,
		loop_reads_fflags;
	uint32_t loop_q_pin, loop_q_ro, loop_f_pin, loop_f_ro, loop_f_double, last_simd;
	uint32_t last_aes_origin, last_aes_word_off;
	uint8_t last_aes_rd;
	bool last_aes_valid, last_aes_dec;
	uint32_t fcmp_origin;
	uint8_t fcmp_rn, fcmp_rm, fcmp_fmt, fcmp_def_rn, fcmp_def_rm, fcmp_def_fmt;
	bool fcmp_fused, fcmp_invert, fcmp_zero, fcmp_deferred, fcmp_def_zero;
	uint32_t sfp_batch_end, sfp_batch_cold, sfp_batch_tiny, nx_in_a0_at, nx_in_a3_at;
	bool has_fp_flags;
	uint32_t cold_count, vec_cold_count, side_count, deferred_zext, deferred_zext_iter1, checked_gpr, written_gpr, zero32_gpr;
	uint32_t vec_idx_key[4];
	uint8_t vec_idx_count;
	uint32_t cold_ret_off, cold_guard_off, cold_bare_ret_off;
	uint32_t loop_flag_write_op;
	unsigned loop_flag_sreg, loop_flag_ra, loop_flag_rb, page_base_reg, loop_const_count;
	int loop_flag_delta, const_mem_disp;
	uint64_t loop_flag_imm, page_base_hi, t0_hi;
	struct {
		uint64_t val;
		uint8_t reg;
	} loop_const[4];
	c64_value gpr_val[32];
	bool loop_flag_wide, loop_flag_swapped, loop_flag_has_imm, loop_flag_is_fp, loop_flag_save,
		loop_flag_indexed, loop_flag_pre_step, const_mem_active, page_base_live, loop_const_live,
		t0_hi_live;
	struct {
		uint32_t dispatch, admit, ready, kind, local, budget_miss, flag_op;
		bool has_budget_miss;
	} edge_path[C64_LINKS];
	struct {
		uint32_t push, full, mismatch, ret_miss;
		bool active, has_ret_miss;
	} call_cold;
	struct {
		uint32_t hit, mega, refill, null_miss, probe, resume, miss, irq_miss, kind;
		bool active, shared, has_probe, has_irq_miss, call;
	} pic_cold;
	struct {
		uint32_t low_br, exit_off;
		unsigned f_stay, value, right;
		bool active, taken, defer_after_loop;
	} loop_irq_cold;
	uint32_t flag_op, loop, dirty, local_mask, local_load_mask, displaced, hi_win_displaced,
		word_guards, nonneg32_guards;
	c64_status status;
	unsigned registers, spills, frame_bytes, alignment, generation_reg, bias_reg, hi_win_reg,
		hi_win_cache_reg[2], pass1_guards, fp_entry_guards;
	uint32_t aligned_bases, rvv_vec_regs;
	uint32_t exit_count, faults, pred_flag_op;
	c64_value a0_val, hi_win_cached_val[2];
	uint8_t hi_win_cached_gpr[2], hi_win_cache_lru;
	c64_condition pred_cond;
	unsigned tramp_count;
	uint16_t fault_zext_count, dead_const_count;
	uint32_t sp_safe_write, sp_safe_write2;
	unsigned sp_cold_count;
	bool sp_guard_writes;
	bool has_deferred_flags;
	/* Per guest origin, zero means no indexed address proof. Otherwise
		the value is the permitted RVV element width in bytes. */
	uint8_t vec_indexed[C64_BLOCK_INSNS];
	uint8_t vec_q_elem[C64_BLOCK_INSNS];
	bool q_range_ok[C64_BLOCK_INSNS];
	/* Dynamic per-block scratch pointers (packed to u->count / u->values for L1D locality). */
	uint8_t *instrumentation;
	struct rv_vec_cold {
		uint32_t origin, deopt[8], deopt_count, fail[8], fail_count, q_dirty;
		uint32_t fp_branch, fp_resume;
		rv_fp_result fp_probe;
		rv_fp_nx prior_fma;
		uint32_t fp_saved, fp_copies; /* Guest and backup V registers in matching bit order. */
		unsigned fp_rewind; /* One-based index of the FP guard preceding this load. */
		uint8_t fp_acc, fp_backup; /* Distinct only for an in-place speculative FMA. */
		uint32_t hi_tlb_br, hi_tlb_resume;
		uint32_t page2_br, page2_resume;
		uint8_t page2_reg, page2_span;
		uint32_t f_dirty, f_double;
		uint8_t fcmp_rn, fcmp_rm, fcmp_fmt;
		bool sync_exit, flush_fflags, flush_vxsat, defer_flag, saved_nx, replay_fail;
		bool has_hi_tlb, hi_tlb_write, hi_tlb_keep_t0, fcmp_materialize, fcmp_zero;
	} *vec_cold;
	uint32_t *last, *uses;
	struct rv_pattern {
		rv_scalar_op op;
		c64_value a, b;
		unsigned immediate;
		bool valid;
	} *patterns;
	struct rv_sel_fold {
		c64_value base, delta;
		uint8_t op, invert;
	} *sel_fold;
	c64_value *address_base;
	int16_t *displacement;
	bool *canonical_import, *low_only, *dead_write, *word_store;
	bool *aligned, *signed_load, *dead_flags, *guarded, *omit, *checked_val, *preloaded_import;
	int32_t *side_flag, *ccmp_flag;
	uint16_t *fault_zext_end, *dead_const_end, *diamond_dst;
	uint8_t *flag_mode;
	c64_upper *upper;
	int *locations;
	uint32_t *exits;
	c64_helper *origin_helpers;
	uint16_t *origin_helper_idx;
	/* Uninitialized tail: initialized on demand by producers. */
	uint16_t fault_zext_ops[RV_SPARSE_FAULT_OPS], dead_const_ops[RV_SPARSE_FAULT_OPS];
	uint16_t tramp_from[RV_COLD_TRAMPS], tramp_to[RV_COLD_TRAMPS];
	struct {
		uint32_t branch, tramp, op, origin;
		uint32_t q_dirty, f_dirty, f_double;
		bool flush_fflags, flush_vxsat;
	} sp_cold[8];
	struct rv_side_exit {
		uint32_t op, origin, branch, tramp, flag_op, q_dirty, diamond_origin;
		uint64_t target;
		uint32_t f_dirty, f_double;
		uint8_t fcmp_rn, fcmp_rm, fcmp_fmt;
		bool defer_in_stub, fallback_nzcv, flush_fflags, flush_vxsat, fcmp_materialize, fcmp_zero;
	} side[RV_SIDE_LIMIT];
	uint32_t origin_pc[C64_BLOCK_INSNS];
	uint32_t diamond_checked[C64_BLOCK_INSNS];
	bool diamond_join[C64_BLOCK_INSNS];
	bool diamond_fpcr[C64_BLOCK_INSNS];
	int32_t simd_flag[C64_BLOCK_INSNS];
	uint16_t sve_p_checked[8];
	struct rv_cold_access {
		uint32_t op, point, fault, resume, commit, bail, misalign, pair_second, slow[6];
		uint32_t q_dirty, q_loaded;
		uint32_t f_dirty, f_double;
		unsigned count;
		uint8_t q_size, vxrm_mode, clear_hi_win_cache;
		uint32_t vset_word;
		bool flush_fflags, flush_vxsat, may_be_high;
	} cold[C64_FAULTS];
} rv_emitter;

static inline unsigned rv_ctx(const rv_emitter *e) {
	return e->chain ? R_T6 : R_CTX;
}
static inline unsigned rv_bool(const rv_emitter *e) {
	return e->chain ? R_A1 : R_A5;
}
static inline bool rv_has(const rv_emitter *e, unsigned flag) {
	return (e->art->key.flags & flag) != 0;
}
static inline bool rv_skip_budget(const rv_emitter *e) {
	return e->chain && rv_has(e, C64_OPEN_BUDGET) && !e->art->key.exact;
}
static inline bool rv_no_budget_count(const rv_emitter *e) {
	return e->chain && rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) && !e->art->key.exact;
}
static inline bool rv_a7_hi_win(const rv_emitter *e) {
	return e->chain && rv_has(e, C64_ZBA) && rv_has(e, C64_DIRECT_VA) && rv_has(e, C64_HI_VA) &&
			rv_has(e, C64_FAST_STORES) && !e->art->key.exact &&
			!(rv_has(e, C64_WIDE_APERTURE) && !rv_has(e, C64_BIASED));
}
static inline bool rv_a7_free(const rv_emitter *e) {
	return rv_has(e, C64_ZBA) && !rv_a7_hi_win(e);
}
void rv_vector_emit(rv_emitter *e, unsigned origin);
bool rv_try_vector_popcnt(rv_emitter *e, unsigned *originp, uint32_t *extra_write_gpr);
bool rv_v_crypto_native(const c64_helper *h, unsigned flags);
void rv_vector_flush(rv_emitter *e);
void rv_vector_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask);
void rv_vector_f_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask, uint32_t dbl_mask);
void rv_vector_loop_sync(rv_emitter *e);
void rv_v_materialize_fcmp_nzcv(rv_emitter *e, uint8_t rn, uint8_t rm, uint8_t fmt, bool zero);
void rv_vector_cold_reload(rv_emitter *e, uint32_t q_loaded, uint8_t q_size, uint32_t vset_word,
							uint8_t vxrm_mode, bool clear_vxsat);
void rv_vector_cold_f_reload(rv_emitter *e);
void rv_vector_cold_store(rv_emitter *e, uint32_t q_dirty);
void rv_vector_cold_state(rv_emitter *e, uint32_t q_dirty, uint32_t f_dirty, uint32_t f_double,
							bool flush_fflags, bool flush_vxsat);
void rv_vector_cold(rv_emitter *e);
void rv_measure(rv_emitter *e);
void rv_count(rv_emitter *e, int offset);
void rv_adjust_count(rv_emitter *e, int offset, int delta);
rv_emitter *rv_emitter_alloc(const c64_ir *u, c64_artifact *a, size_t *mark);
void rv_emitter_free(rv_emitter *e, size_t mark);
void rv_capsule_plan(rv_emitter *e, const c64_ir *u);
void rv_capsule_transfer(rv_emitter *e, bool enter);
void rv_capsule_exit(rv_emitter *e, uint32_t dirty_mask);
void rv_patterns(rv_emitter *e, const c64_ir *u);
void rv_dead_writes(rv_emitter *e, const c64_ir *u);
void rv_coalesce(rv_emitter *e, const c64_ir *u);
void rv_defer_flags(rv_emitter *e, const c64_ir_op *p);
void rv_resolve_entry_flags(rv_emitter *e);
void rv_link_stubs(rv_emitter *e);
void rv_tail_cold(rv_emitter *e);
void rv_tail_leave(rv_emitter *e, unsigned kind, bool known, uint64_t pc);
void rv_tail_edge(rv_emitter *e, unsigned kind, bool known, uint64_t pc, bool call);
unsigned rv_tail_compare_branch(rv_emitter *e, uint32_t flag_op, c64_condition cond, bool load,
								unsigned *left, unsigned *right);
unsigned rv_tail_test_zero_branch(rv_emitter *e, c64_value v, bool nonzero,
								unsigned *left, unsigned *right);
void rv_side_exit(rv_emitter *e, const c64_ir_op *p);
void rv_bind_diamonds(rv_emitter *e);
void rv_side_stubs(rv_emitter *e);
void rv_chain_tail(rv_emitter *e, const c64_ir *u);
void rv_chain_return(rv_emitter *e);
void rv_cold_return(rv_emitter *e, uint64_t pc, bool is_guard);
void rv_cold_return_written(rv_emitter *e, uint64_t pc, bool is_guard, uint32_t op_limit);
uint32_t rv_op_written_mask(const rv_emitter *e, uint32_t op_limit);
void rv_call_preserve(rv_emitter *e, bool restore);
void rv_chain_fault(rv_emitter *e, const c64_ir_op *p, uint32_t q_dirty,
					uint32_t f_dirty, uint32_t f_double, bool flush_fflags, bool flush_vxsat);
void rv_fault_defer_flags(rv_emitter *e, uint32_t fop);
void rv_fault_zext(rv_emitter *e, uint32_t fop);
void rv_fault_const_writes(rv_emitter *e, uint32_t fop);
void rv_fault_defer_flags_origin(rv_emitter *e, uint32_t orig);
void rv_loop_flag_reconstruct(rv_emitter *e, uint32_t fop);
void rv_put(rv_emitter *e, uint32_t word);
uint32_t rv_offset(const rv_emitter *e);
uint32_t rv_edge(rv_emitter *e, uint32_t template_word);
void rv_bind(rv_emitter *e, uint32_t edge, uint32_t offset);
void rv_split_cold(rv_emitter *e);
void rv_leave(rv_emitter *e);
void rv_checkpoint(rv_emitter *e, c64_deopt point);
void rv_li(rv_emitter *e, unsigned rd, uint64_t value);
void rv_move(rv_emitter *e, unsigned rd, unsigned src);
void rv_extend(rv_emitter *e, unsigned rd, unsigned src, unsigned bits, bool sign);
void rv_alu(rv_emitter *e, unsigned rd, unsigned f3, unsigned a, unsigned b, unsigned f7);
void rv_addi(rv_emitter *e, unsigned rd, unsigned src, int imm);
void rv_shift_i(rv_emitter *e, unsigned rd, unsigned src, unsigned n, unsigned mode);
unsigned rv_regalloc_prepare(rv_emitter *e, const c64_ir *u, uint8_t guest[32],
							unsigned pool[RV_LOCAL_REGS]);
void rv_allocate(rv_emitter *e, const c64_ir *u);
static inline bool rv_is_nonneg32(const rv_emitter *e, c64_value v) {
	if (!v)
		return true;
	const c64_ir *u = e->unit;
	uint32_t def = u->definitions[v - 1];
	const c64_ir_op *d = &u->ops[def];
	if (d->tag == C64_IR_IMPORT && (e->nonneg32_guards & (UINT32_C(1) << d->reg)))
		return true;
	if (d->tag == C64_IR_CONST)
		return d->imm <= INT32_MAX;
	if (d->tag == C64_IR_LOAD)
		return !e->signed_load[def] && d->size <= 2;
	if (e->patterns[def].valid)
		return false;
	if (d->tag == C64_IR_LSR)
		return d->type == C64_I32 && d->imm >= 1;
	if (d->tag == C64_IR_EXTEND)
		return !d->mode && d->bits <= 31;
	if (d->tag == C64_IR_AND && d->b) {
		const c64_ir_op *k = &u->ops[u->definitions[d->b - 1]];
		return k->tag == C64_IR_CONST && k->imm <= INT32_MAX;
	}
	if (d->tag == C64_IR_BITFIELD)
		return d->mode == C64_FIELD_UNSIGNED && d->imm <= d->bits && (d->bits - d->imm) < 31;
	if (d->tag == C64_IR_UNARY)
		return d->mode == C64_CLZ;
	return false;
}
static inline bool rv_is_sign32(const rv_emitter *e, c64_value v) {
	if (!v)
		return false;
	if (rv_is_nonneg32(e, v))
		return true;
	uint32_t def = e->unit->definitions[v - 1];
	if (e->signed_load[def])
		return true;
	const c64_ir_op *d = &e->unit->ops[def];
	if (d->tag == C64_IR_EXTEND && d->mode && d->bits <= 32 &&
		(d->type == C64_I64 || e->low_only[v - 1]))
		return true;
	if (d->type == C64_I32 && e->low_only[v - 1] && !e->patterns[def].valid &&
		(d->tag == C64_IR_ADD || d->tag == C64_IR_SUB || d->tag == C64_IR_MUL ||
		d->tag == C64_IR_LSL || d->tag == C64_IR_ASR ||
		(d->tag == C64_IR_ROR && rv_has(e, C64_ZBB))))
		return true;
	return false;
}
static inline bool rv_is_zero32(const rv_emitter *e, c64_value v) {
	if (!v)
		return true;
	if (rv_is_nonneg32(e, v))
		return true;
	if (rv_is_sign32(e, v))
		return false;
	if (!e->low_only[v - 1])
		return e->upper[v - 1] == C64_UPPER_ZERO;
	uint32_t def = e->unit->definitions[v - 1];
	const c64_ir_op *d = &e->unit->ops[def];
	if (d->tag == C64_IR_CONST && d->imm <= UINT32_MAX)
		return true;
	if (d->tag == C64_IR_LOAD && d->size <= 4 && !e->signed_load[def])
		return true;
	if (d->tag == C64_IR_IMPORT && d->type == C64_I32 &&
		(!e->art->host[d->reg] || e->canonical_import[v - 1]))
		return true;
	return false;
}
unsigned rv_input(rv_emitter *e, c64_value v, unsigned temp);
void rv_output(rv_emitter *e, c64_value v, unsigned src);
unsigned rv_integer(rv_emitter *e, const c64_ir_op *p, unsigned rd, unsigned a, unsigned b);
void rv_flags(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b, unsigned result);
void rv_predicate(rv_emitter *e, c64_condition cond);
void rv_compare_predicate(rv_emitter *e, const c64_ir_op *fp, c64_condition cond);
static inline c64_value rv_add_carry_operand(const c64_ir *u, const c64_ir_op *fp) {
	if (!fp->b || !fp->c)
		return fp->a;
	const c64_ir_op *da = &u->ops[u->definitions[fp->a - 1]];
	const c64_ir_op *db = &u->ops[u->definitions[fp->b - 1]];
	if (db->tag == C64_IR_CONST)
		return fp->a;
	if (da->tag == C64_IR_CONST)
		return fp->b;
	uint32_t c_def = u->definitions[fp->c - 1];
	unsigned dst_g = 32;
	for (uint32_t k = c_def + 1; k < u->count && u->ops[k].origin == fp->origin; ++k) {
		if (u->ops[k].tag == C64_IR_WRITE && u->ops[k].a == fp->c) {
			dst_g = u->ops[k].reg;
			break;
		}
	}
	if (dst_g >= 32)
		return fp->a;
	bool a_is_dst = da->tag == C64_IR_IMPORT && da->reg == dst_g;
	bool b_is_dst = db->tag == C64_IR_IMPORT && db->reg == dst_g;
	if (!a_is_dst) {
		for (uint32_t k = u->definitions[fp->a - 1] + 1; k < c_def; ++k)
			if (u->ops[k].tag == C64_IR_WRITE && u->ops[k].reg == dst_g)
				a_is_dst = u->ops[k].a == fp->a;
	}
	if (!b_is_dst) {
		for (uint32_t k = u->definitions[fp->b - 1] + 1; k < c_def; ++k)
			if (u->ops[k].tag == C64_IR_WRITE && u->ops[k].reg == dst_g)
				b_is_dst = u->ops[k].a == fp->b;
	}
	return (a_is_dst && !b_is_dst) ? fp->b : fp->a;
}
void rv_memory_cold(rv_emitter *e);
void rv_memory(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b);
unsigned rv_entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]);
void rv_plan_loop_flag(rv_emitter *e, const c64_ir *u);
static inline bool rv_sfp_batchable(c64_helper_id id) {
	return id == C64_H_FADD || id == C64_H_FSUB || id == C64_H_FABD || id == C64_H_FMUL ||
			id == C64_H_FNMUL || id == C64_H_FDIV || id == C64_H_FSQRT || id == C64_H_FMADD ||
			id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB;
}
void rv_plan_vector_loop(rv_emitter *e, const c64_ir *u);
void rv_plan_diamonds(rv_emitter *e, const c64_ir *u);
bool rv_try_branchless_diamond(rv_emitter *e, const c64_ir *u, uint32_t op, bool is_self_loop,
								uint32_t *next_op, uint32_t *next_i);
void rv_plan_scalar_fp(rv_emitter *e, const c64_ir *u);
void rv_plan_loop_consts(rv_emitter *e, const c64_ir *u, bool is_self_loop);
void rv_plan_page_base(rv_emitter *e, const c64_ir *u, bool is_self_loop);
void rv_select(rv_emitter *e, const c64_ir *u);
void rv_libc_thunk_prefix(rv_emitter *e, uint16_t kind);
uint32_t rv_v_fpcr_guard(rv_emitter *e, unsigned reg, unsigned scratch);
static inline void rv_f_mark_used(rv_emitter *e, unsigned fr) {
	if (fr >= 10u && fr < 18u)
		e->f_ever_used = true;
}
static inline unsigned rv_aperture_bits(const rv_emitter *e) {
	return c64_aperture_bits_from_flags(e->art->key.flags);
}
static inline uint64_t rv_aperture(const rv_emitter *e) {
	return c64_aperture_from_flags(e->art->key.flags);
}
static inline bool rv_origin_helper(const rv_emitter *e, uint32_t origin, c64_helper *out) {
	if (e->origin_helper_idx && origin < e->unit->instructions) {
		uint16_t idx = e->origin_helper_idx[origin];
		if (!idx)
			return false;
		*out = e->origin_helpers[idx - 1u];
		return true;
	}
	return c64_helper_classify(e->unit->origins[origin].word, out);
}
static inline bool rv_origin_classify(const rv_emitter *e, uint32_t origin, c64_helper *out) {
	if (!rv_origin_helper(e, origin, out))
		return false;
	if (out->id == C64_H_SVE_FP || out->id == C64_H_SVE_INT ||
		out->id == C64_H_SVE_LOAD || out->id == C64_H_SVE_STORE) {
		c64_helper nh;
		unsigned pg;
		uint16_t pmask;
		if (rv_sve_as_neon(out, &nh, &pg, &pmask))
			*out = nh;
	}
	return true;
}
#endif
