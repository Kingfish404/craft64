#ifndef C64_RV64_H
#define C64_RV64_H
#include "artifact/artifact.h"
#include "ir/ir.h"
#include "aarch64/helpers.h"

/* The baseline emits four-byte GC instructions. Each format encoder returns
	zero for an unrepresentable field. Immediates are byte displacements. */
enum {
	RV_LOAD = 0x03,
	RV_FLOAD = 0x07,
	RV_FENCE = 0x0f,
	RV_IMM = 0x13,
	RV_AUIPC = 0x17,
	RV_IMMW = 0x1b,
	RV_STORE = 0x23,
	RV_FSTORE = 0x27,
	RV_AMO = 0x2f,
	RV_OP = 0x33,
	RV_LUI = 0x37,
	RV_OPW = 0x3b,
	RV_MADD = 0x43,
	RV_MSUB = 0x47,
	RV_NMSUB = 0x4b,
	RV_NMADD = 0x4f,
	RV_FP = 0x53,
	RV_BRANCH = 0x63,
	RV_JALR = 0x67,
	RV_JAL = 0x6f,
	RV_VECTOR = 0x57,
	RV_SYSTEM = 0x73
};
enum {
	R_ZERO = 0,
	R_RA = 1,
	R_SP = 2,
	R_T0 = 5,
	R_T1 = 6,
	R_T2 = 7,
	R_FRAME = 8,
	R_CTX = 9,
	R_A0 = 10,
	R_A1 = 11,
	R_A2 = 12,
	R_A3 = 13,
	R_A4 = 14,
	R_A5 = 15,
	R_A6 = 16,
	R_A7 = 17,
	R_LIMIT = 18,
	R_T3 = 28,
	R_T4 = 29,
	R_T5 = 30,
	R_T6 = 31
};
uint32_t rv_r(unsigned opcode, unsigned rd, unsigned f3, unsigned rs1, unsigned rs2, unsigned f7);
uint32_t rv_i(unsigned opcode, unsigned rd, unsigned f3, unsigned rs1, int imm);
uint32_t rv_s(unsigned opcode, unsigned f3, unsigned rs1, unsigned rs2, int imm);
uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int displacement);
uint32_t rv_j(unsigned rd, int displacement);
uint32_t rv_u(unsigned opcode, unsigned rd, unsigned high20);
uint32_t rv_r4(unsigned opcode, unsigned rd, unsigned rm, unsigned rs1, unsigned rs2, unsigned rs3,
				unsigned format);
uint32_t rv_fence(unsigned predecessor, unsigned successor);
uint32_t rv_fence_i(void);
uint32_t rv_fence_tso(void);
uint32_t rv_csr(unsigned rd, unsigned function, unsigned source, unsigned address);
uint32_t rv_atomic(unsigned rd, unsigned width, unsigned address, unsigned value, unsigned operation,
					bool acquire, bool release);
/* OP-FP function selects a family. The function3 field is a rounding mode
	for arithmetic/conversion, or the operation selector for compares/moves. */
typedef enum {
	RV_FADD = 0,
	RV_FSUB = 1,
	RV_FMUL = 2,
	RV_FDIV = 3,
	RV_FSGNJ = 4,
	RV_FMINMAX = 5,
	RV_FCVT_FLOAT = 8,
	RV_FSQRT = 11,
	RV_FCOMPARE = 20,
	RV_FCVT_TO_INT = 24,
	RV_FCVT_FROM_INT = 26,
	RV_FMOVE_TO_INT = 28,
	RV_FMOVE_FROM_INT = 30
} rv_fp_family;
uint32_t rv_float(rv_fp_family family, unsigned format, unsigned function3, unsigned rd, unsigned rs1,
					unsigned rs2);
typedef enum {
	RV_C_ADDI4SPN,
	RV_C_FLD,
	RV_C_LW,
	RV_C_LD,
	RV_C_FSD,
	RV_C_SW,
	RV_C_SD,
	RV_C_NOP,
	RV_C_ADDI,
	RV_C_ADDIW,
	RV_C_LI,
	RV_C_ADDI16SP,
	RV_C_LUI,
	RV_C_SRLI,
	RV_C_SRAI,
	RV_C_ANDI,
	RV_C_SUB,
	RV_C_XOR,
	RV_C_OR,
	RV_C_AND,
	RV_C_SUBW,
	RV_C_ADDW,
	RV_C_J,
	RV_C_BEQZ,
	RV_C_BNEZ,
	RV_C_SLLI,
	RV_C_FLDSP,
	RV_C_LWSP,
	RV_C_LDSP,
	RV_C_JR,
	RV_C_MV,
	RV_C_EBREAK,
	RV_C_JALR,
	RV_C_ADD,
	RV_C_FSDSP,
	RV_C_SWSP,
	RV_C_SDSP
} rv_c_op;
/* r is the destination, store value, or branch/jump source. s is the
	second register or memory base. Stack-relative forms imply sp. */
uint16_t rv_compressed(rv_c_op op, unsigned r, unsigned s, int imm);
bool rv_expand_compressed(uint16_t half, uint32_t *word);
typedef struct {
	unsigned opcode, rd, f3, rs1, rs2, rs3, f7;
	int32_t imm;
} rv_decoded;
bool rv_decode(uint32_t word, rv_decoded *out);

/* Portable integer execution uses a caller-owned address space. */
typedef struct {
	uint64_t x[32], f[32], pc;
	void *opaque;
	bool (*memory)(void *opaque, uint64_t address, unsigned size, bool write, uint64_t *value);
} rv_model;
bool rv_model_step(rv_model *m, uint32_t word);

typedef enum {
	RV_SH1ADD,
	RV_SH2ADD,
	RV_SH3ADD,
	RV_ADD_UW,
	RV_SLLI_UW,
	RV_ANDN,
	RV_ORN,
	RV_XNOR,
	RV_CLZ,
	RV_CLZW,
	RV_CTZ,
	RV_CTZW,
	RV_CPOP,
	RV_CPOPW,
	RV_MIN,
	RV_MAX,
	RV_MINU,
	RV_MAXU,
	RV_SEXT_B,
	RV_SEXT_H,
	RV_ZEXT_H,
	RV_ROL,
	RV_ROR,
	RV_ROLW,
	RV_RORW,
	RV_RORI,
	RV_RORIW,
	RV_REV8,
	RV_BSET,
	RV_BCLR,
	RV_BINV,
	RV_BEXT,
	RV_BSETI,
	RV_BCLRI,
	RV_BINVI,
	RV_BEXTI,
	RV_CZERO_EQZ,
	RV_CZERO_NEZ,
	RV_SH1ADD_UW,
	RV_SH2ADD_UW,
	RV_SH3ADD_UW,
	RV_SCALAR_COUNT
} rv_scalar_op;
uint32_t rv_scalar(rv_scalar_op op, unsigned rd, unsigned rs, unsigned operand);
bool rv_decode_isa(uint32_t word, unsigned isa, rv_decoded *d);
bool rv_scalar_eval(uint32_t word, uint64_t a, uint64_t b, uint64_t *result);
enum {
	RV_FLAGS_PACKED = -1, RV_FLAGS_SUB_X = -2, RV_FLAGS_ADD_W = -3, RV_FLAGS_ADD_X = -4,
	RV_FLAGS_LOGIC_W = -5, RV_FLAGS_LOGIC_X = -6,
	C64_GUARD_EXIT = 128,
	RV_CHAIN_BITS = 16,
	RV_CHAIN_SIZE = 1u << RV_CHAIN_BITS,
	RV_SHADOW_DEPTH = 128,
	C64_HI_TLB_BITS = 12,
	C64_HI_TLB_SIZE = 1u << C64_HI_TLB_BITS,
	C64_PIC_LOG_CAP = 1024
};
static inline size_t rv_chain_slot(uint64_t pc) {
	return (size_t)(((pc >> 2) ^ (pc >> (2 + RV_CHAIN_BITS))) & (RV_CHAIN_SIZE - 1));
}
typedef struct {
	uint64_t tag;   /* (vpn << 2) | flags (bit0=READ, bit1=FAST_WRITE); UINT64_MAX=empty */
	uintptr_t host; /* (uintptr_t)host_page - (vpn << 12) */
} c64_hi_tlb_entry;
static_assert(sizeof(c64_hi_tlb_entry) == 16 || sizeof(void *) != 8);
typedef struct {
	alignas(32) uint64_t pc;
	uint64_t count;
	void *entry;
	uint64_t kills_flags;
} c64_chain_entry;
static_assert(sizeof(c64_chain_entry) == 32 || sizeof(void *) != 8);
typedef struct c64_native_frame c64_native_frame;
typedef uint64_t (*c64_memory_fn)(c64_native_frame *, uint64_t, uint64_t, uint64_t);
typedef void (*c64_libm_fn)(void);
struct c64_native_frame {
	alignas(8) c64_guest_context *ctx;
	alignas(8) c64_vm *vm;
	alignas(8) c64_memory_fn slow;
	alignas(8) uint64_t hits, misses;
	c64_status status;
	c64_fault fault;
	struct c64_jit *jit;
	void *entry, *exit;
	c64_chain_entry *table;
	uintptr_t anchor, floor, bias;
	uint64_t *generations;
	const uint8_t *permissions;
	uint64_t remaining, source_pc, stop, exact;
	uint64_t blocks, chain_hits, chain_misses, direct_loads, direct_stores, direct_faults, direct_slow;
	uint64_t ras_hits, ras_mismatches, ras_overflows, ras_underflows;
	uint64_t body_words, measured_words, spill_reads, spill_writes, metric_scratch;
	void (*resolve_flags)(c64_native_frame *);
	uint64_t flag_kind, flag_left, flag_right, mutation;
	uint8_t *(*vector_address)(c64_native_frame *, uint64_t, unsigned);
	void *reservation;
	c64_hi_tlb_entry *hi_tlb;
	uint64_t (*libc_thunk)(c64_native_frame *, uint64_t, uint64_t, uint64_t, uint64_t);
	const c64_libm_fn *libm_table;
	uint64_t thunk_ret;
	uint64_t saved[13], slots[192];
	void *ras_exit, *memory_slow;
};
static_assert(offsetof(c64_native_frame, memory_slow) < 2048);
/* LP64D block entry receives the call frame in a0 and budget in a1.
	Guest memory and helper pointers are bound separately for every call. */
static_assert(offsetof(c64_native_frame, ctx) == 0 && offsetof(c64_native_frame, vm) == 8 &&
				offsetof(c64_native_frame, slow) == 16 && offsetof(c64_native_frame, hits) == 24 &&
				offsetof(c64_native_frame, status) == 40 && sizeof(c64_status) == 4);
typedef uint64_t (*c64_native_fn)(c64_native_frame *, uint64_t);
enum { RV_VALUES = 16 * C64_BLOCK_INSNS, RV_LOCAL_REGS = 10, RV_FLOAT_CALLEE = 12, RV_FLOAT_SCRATCH = 21, RV_SIDE_LIMIT = 40, RV_COLD_TRAMPS = 128 };
enum { RV_SF_ADD = 1, RV_SF_SUB = 2, RV_SF_OR = 3, RV_SF_XOR = 4 };
typedef struct {
	c64_artifact *art;
	const c64_ir *unit;
	uint32_t q_loaded, q_dirty;
	unsigned q_size;
	uint8_t f_loaded, f_dirty, f_double;
	bool word_mask, edge_flags, incoming_compare, fused, term_ccmp, lazy_result, chain, fpcr_checked,
		defer_mutation, f_ever_used, fflags_pending, stride_proven, fp_batch_active, hoist_t3;
	uint32_t fp_batch_origin, fp_batch_q_dirty, fp_batch_written, fp_batch_mul_dsts;
	uint8_t fp_batch_f_dirty, fp_batch_f_double;
	bool fp_batch_defer_flag, fp_batch_has_mul, loop_defers_fflags, scalar_fp_pending;
	uint32_t loop_q_pin;
	uint32_t cold_count, vec_cold_count, side_count, deferred_zext, deferred_zext_iter1, checked_gpr, written_gpr;
	uint32_t loop_flag_write_op;
	unsigned loop_flag_sreg, loop_flag_ra, loop_flag_rb, page_base_reg;
	int loop_flag_delta, const_mem_disp;
	uint64_t loop_flag_imm, page_base_hi;
	bool loop_flag_wide, loop_flag_swapped, loop_flag_has_imm, loop_flag_is_fp, loop_flag_save,
		const_mem_active, page_base_live;
	struct {
		uint32_t dispatch, admit, ready, kind, local, budget_miss, flag_op;
		bool has_budget_miss;
	} edge_path[C64_LINKS];
	uint32_t flag_op, loop, dirty, local_mask, local_load_mask, displaced, word_guards, nonneg32_guards;
	c64_status status;
	unsigned registers, spills, frame_bytes, alignment, generation_reg, pass1_guards;
	uint32_t aligned_bases;
	uint32_t exit_count, faults, pred_flag_op;
	c64_value a0_val;
	c64_condition pred_cond;
	unsigned tramp_count;
	uint16_t tramp_from[RV_COLD_TRAMPS], tramp_to[RV_COLD_TRAMPS];
	/* Arrays have per-block extents. Last uses, upper bits, exits, side exits
		and cold records are initialized by their producers. */
	uint8_t instrumentation[C64_CODE_WORDS];
	struct rv_side_exit {
		uint32_t op, origin, branch, tramp, flag_op, q_dirty, diamond_origin;
		uint64_t target;
		uint8_t f_dirty, f_double;
		bool defer_in_stub, fallback_nzcv, flush_fflags;
	} side[RV_SIDE_LIMIT];
	uint32_t origin_pc[C64_BLOCK_INSNS];
	uint32_t diamond_checked[C64_BLOCK_INSNS];
	uint16_t diamond_dst[RV_VALUES];
	bool diamond_join[C64_BLOCK_INSNS];
	struct rv_vec_cold {
		uint32_t origin, deopt[4], deopt_count, fail[8], fail_count, q_dirty;
		uint32_t hi_tlb_br, hi_tlb_resume;
		uint8_t f_dirty, f_double;
		bool sync_exit, flush_fflags, defer_flag;
		bool has_hi_tlb, hi_tlb_write, hi_tlb_keep_t0;
	} vec_cold[C64_BLOCK_INSNS];
	uint32_t last[RV_VALUES], uses[RV_VALUES];
	struct rv_pattern {
		rv_scalar_op op;
		c64_value a, b;
		unsigned immediate;
		bool valid;
	} patterns[RV_VALUES];
	struct rv_sel_fold {
		c64_value base, delta;
		uint8_t op, invert;
	} sel_fold[RV_VALUES];
	c64_value address_base[RV_VALUES];
	int16_t displacement[RV_VALUES];
	bool canonical_import[RV_VALUES], low_only[RV_VALUES], dead_write[RV_VALUES],
		word_store[RV_VALUES];
	bool aligned[RV_VALUES], signed_load[RV_VALUES], dead_flags[RV_VALUES], guarded[RV_VALUES],
		omit[RV_VALUES], checked_val[RV_VALUES];
	int32_t side_flag[RV_VALUES], ccmp_flag[RV_VALUES];
	uint16_t fault_zext_end[RV_VALUES];
	uint16_t dead_const_end[RV_VALUES];
	uint8_t flag_mode[RV_VALUES];
	struct rv_cold_access {
		uint32_t op, point, fault, resume, commit, bail, pair_second, slow[4];
		uint32_t q_dirty, q_loaded;
		unsigned count;
		uint8_t f_dirty, f_double, q_size;
		bool flush_fflags;
	} cold[C64_FAULTS];
	c64_upper upper[RV_VALUES];
	int locations[RV_VALUES];
	uint32_t exits[C64_RELOCS];
} rv_emitter;

/* LP64D callee-saved fs0..fs11 (0..11) and caller-saved ft0..ft8 (12..20)
	keep raw 64-bit SSA values without touching L1D slots. */
static inline unsigned rv_float_scratch(unsigned slot) {
	if (slot < 2)
		return 8u + slot;
	if (slot < RV_FLOAT_CALLEE)
		return 16u + slot;
	slot -= RV_FLOAT_CALLEE;
	return slot < 8 ? slot : slot + 20;
}
static inline bool rv_link_inline(const c64_artifact *a, c64_direct_link link) {
	return link.address == link.jump && link.address / 4 < a->word_count &&
			a->words[link.address / 4] == rv_u(RV_AUIPC, R_T1, 0);
}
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
bool rv_vector_form(const c64_helper *h);
bool rv_v_scalar_fp_form(const c64_helper *h);
static inline bool rv_crypto_form(c64_helper_id id) {
	return id == C64_H_PMULL_64 || id == C64_H_SHA256_3 || id == C64_H_SHA1_3 || id == C64_H_SHA_2;
}
bool rv_atomic_form(const c64_helper *h, unsigned flags);
bool rv_vector_word(uint32_t word);
uint32_t rv_vset(unsigned size);
uint32_t rv_vmem(bool store, unsigned size, unsigned reg, unsigned base);
uint32_t rv_vseg(bool store, unsigned nf, unsigned size, unsigned reg, unsigned base);
uint32_t rv_vop(unsigned fn, unsigned mode, unsigned vd, unsigned vs2, unsigned vs1);
void rv_vector_emit(rv_emitter *e, unsigned origin);
void rv_vector_flush(rv_emitter *e);
void rv_vector_pin(rv_emitter *e, uint32_t mask);
void rv_vector_loop_sync(rv_emitter *e);
void rv_vector_cold_reload(rv_emitter *e, uint32_t q_loaded, uint8_t q_size);
void rv_vector_cold_store(rv_emitter *e, uint32_t q_dirty);
void rv_vector_cold_state(rv_emitter *e, uint32_t q_dirty, uint8_t f_dirty, uint8_t f_double,
							bool flush_fflags);
void rv_vector_cold(rv_emitter *e);
uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t address, unsigned desc);
uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind);
const c64_libm_fn *c64_native_libm_table(void);
void rv_measure(rv_emitter *e);
void rv_count(rv_emitter *e, int offset);
void rv_adjust_count(rv_emitter *e, int offset, int delta);
void rv_capsule_plan(rv_emitter *e, const c64_ir *u);
void rv_capsule_transfer(rv_emitter *e, bool enter);
void rv_capsule_exit(rv_emitter *e, uint32_t dirty_mask);
extern const uint8_t rv_core[32];
void rv_patterns(rv_emitter *e, const c64_ir *u);
void rv_dead_writes(rv_emitter *e, const c64_ir *u);
void rv_coalesce(rv_emitter *e, const c64_ir *u);
void rv_defer_flags(rv_emitter *e, const c64_ir_op *p);
void rv_resolve_entry_flags(rv_emitter *e);
void c64_native_resolve_flags(c64_native_frame *f);
void rv_link_stubs(rv_emitter *e);
void rv_side_exit(rv_emitter *e, const c64_ir_op *p);
void rv_bind_diamonds(rv_emitter *e);
void rv_side_stubs(rv_emitter *e);
void rv_chain_tail(rv_emitter *e, const c64_ir *u);
void rv_chain_return(rv_emitter *e);
void rv_call_preserve(rv_emitter *e, bool restore);
void rv_chain_fault(rv_emitter *e, const c64_ir_op *p, uint32_t q_dirty,
					uint8_t f_dirty, uint8_t f_double, bool flush_fflags);
void rv_fault_defer_flags(rv_emitter *e, uint32_t fop);
void rv_fault_zext(rv_emitter *e, uint32_t fop);
void rv_fault_const_writes(rv_emitter *e, uint32_t fop);
void rv_fault_defer_flags_origin(rv_emitter *e, uint32_t orig);
void rv_loop_flag_reconstruct(rv_emitter *e, uint32_t fop);
c64_status rv_trampoline(c64_executable *rx, size_t *exit_offset, size_t *ras_offset,
						size_t *slow_offset);
c64_status c64_publish_words(const uint32_t *words, size_t count, c64_executable *out);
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
void rv_allocate(rv_emitter *e, const c64_ir *u);
static inline bool rv_is_sign32(const rv_emitter *e, c64_value v) {
	if (!v)
		return false;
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
void c64_native_commit_stores(c64_native_frame *f);
void rv_memory_cold(rv_emitter *e);
void rv_memory(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b);
unsigned rv_entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]);
void rv_plan_loop_flag(rv_emitter *e, const c64_ir *u);
void rv_plan_vector_loop(rv_emitter *e, const c64_ir *u);
void rv_plan_diamonds(rv_emitter *e, const c64_ir *u);
bool rv_try_branchless_diamond(rv_emitter *e, const c64_ir *u, uint32_t op, bool is_self_loop,
								uint32_t *next_op, uint32_t *next_i);
void rv_plan_page_base(rv_emitter *e, const c64_ir *u, bool is_self_loop);
void rv_select(rv_emitter *e, const c64_ir *u);
bool c64_baseline_matches(const c64_artifact *a);
c64_status rv_lower(const c64_ir *u, c64_artifact *a, bool seal);
c64_status rv_compile(const c64_ir *u, c64_artifact *a);
uint64_t c64_native_memory(c64_native_frame *f, uint64_t address, uint64_t value, uint64_t desc);
uint64_t c64_native_call(const c64_executable *rx, c64_native_frame *f, uint64_t limit);
#endif
