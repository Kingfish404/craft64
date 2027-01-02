#ifndef C64_COMPILE_BACKEND_RV64_BASELINE_H
#define C64_COMPILE_BACKEND_RV64_BASELINE_H

#include "compile/backend/rv64/emitter.h"
#include "core/abi/exec_state.h"
#include "core/abi/jit_layout.h"
#include "core/vm/layout.h"

typedef struct {
	bool valid;
	bool packed;
	bool is_logic;
	bool is_sub;
	bool word;
	bool in_regs;
	uint8_t reg_a;
	uint8_t reg_b;
} rv_base_flags;

typedef struct {
	c64_artifact *a;
	const c64_frozen *r;
	unsigned flags;
	bool has_zba, has_zbb, has_zbs, has_zicond;
	bool ok;
	unsigned guard_count;
	unsigned side_count;
	uint32_t call_push, call_full, call_mismatch, call_ret_miss;
	bool has_call, has_call_ret_miss;
	uint32_t pic_hit, pic_mega, pic_refill, pic_probe, pic_resume, pic_miss, pic_irq_miss;
	uint32_t pic_link_idx;
	bool has_pic, pic_is_call, has_pic_probe, has_pic_irq, pic_cold_mega;
	uint32_t tier_up_br;
	bool has_tier_up;
	bool cur_skip_wt;
	uint32_t zero_vreg;
	uint64_t skip_wt_mask;
	uint16_t side_spill_mask;
	uint8_t term_spill_edge;
	uint8_t dyn_reg[32];
	struct {
		uint32_t branch;
		uint32_t origin;
		bool had_store;
	} guards[64];
	bool deopt_had_store[C64_DEOPTS];
	struct {
		uint32_t branch;
		uint32_t retired;
		uint64_t target;
		bool had_store;
		bool spill_flags;
		rv_base_flags fs;
	} sides[16];
	struct {
		uint32_t dispatch;
		uint32_t irq_miss;
		uint32_t retired;
		bool has_irq_miss;
		bool is_call;
		unsigned kind;
	} links[C64_LINKS];
} rv_base;

static inline bool b_has(const rv_base *b, unsigned fl) {
	return (b->flags & fl) != 0;
}

static inline uint32_t b_off(const rv_base *b) {
	return 4u * b->a->word_count;
}

static inline void b_put(rv_base *b, uint32_t w) {
	if (!b->ok)
		return;
	if (!w || b->a->word_count >= C64_CODE_WORDS - 32u) {
		b->ok = false;
		return;
	}
	b->a->words[b->a->word_count++] = w;
}

static inline uint32_t b_edge(rv_base *b, uint32_t w) {
	c64_artifact *a = b->a;
	if (!b->ok || a->reloc_count >= C64_RELOCS - 4u) {
		b->ok = false;
		return UINT32_MAX;
	}
	uint32_t idx = a->reloc_count++;
	a->relocs[idx] = (c64_reloc){b_off(b), UINT32_MAX,
								(w & 127u) == RV_BRANCH ? C64_RELOC_BRANCH : C64_RELOC_JAL};
	b_put(b, w);
	return idx;
}

static inline void b_bind(rv_base *b, uint32_t edge, uint32_t off) {
	if (edge < b->a->reloc_count)
		b->a->relocs[edge].target = off;
}

static inline void b_addi(rv_base *b, unsigned rd, unsigned rs, int imm) {
	b_put(b, rv_i(RV_IMM, rd, 0, rs, imm));
}

static inline void b_mv(rv_base *b, unsigned rd, unsigned rs) {
	if (rd != rs)
		b_addi(b, rd, rs, 0);
}

static inline void b_alu(rv_base *b, unsigned rd, unsigned f3, unsigned a, unsigned c, unsigned f7) {
	b_put(b, rv_r(RV_OP, rd, f3, a, c, f7));
}

static inline void b_aluw(rv_base *b, unsigned rd, unsigned f3, unsigned a, unsigned c, unsigned f7) {
	b_put(b, rv_r(RV_OPW, rd, f3, a, c, f7));
}

static inline void b_shli(rv_base *b, unsigned rd, unsigned rs, unsigned sh) {
	if (!sh)
		b_mv(b, rd, rs);
	else
		b_put(b, rv_i(RV_IMM, rd, 1, rs, (int)sh));
}

static inline void b_srli(rv_base *b, unsigned rd, unsigned rs, unsigned sh) {
	if (!sh)
		b_mv(b, rd, rs);
	else
		b_put(b, rv_i(RV_IMM, rd, 5, rs, (int)sh));
}

static inline void b_srai(rv_base *b, unsigned rd, unsigned rs, unsigned sh) {
	if (!sh)
		b_mv(b, rd, rs);
	else
		b_put(b, rv_i(RV_IMM, rd, 5, rs, (int)(sh | 1024u)));
}

static inline void b_zext32(rv_base *b, unsigned rd, unsigned rs) {
	if (b->has_zba)
		b_put(b, rv_scalar(RV_ADD_UW, rd, rs, 0));
	else
		b_alu(b, rd, 7, rs, R_A7, 0);
}

static inline void b_sext32(rv_base *b, unsigned rd, unsigned rs) {
	b_put(b, rv_i(RV_IMMW, rd, 0, rs, 0));
}

static inline unsigned b_aperture_bits(const rv_base *b) {
	return c64_aperture_bits_from_flags(b->flags);
}

static inline bool b_sp_guarded(const rv_base *b) {
	return !b_has(b, C64_BIASED);
}

static inline bool b_use_hi_win(const rv_base *b) {
	return b_has(b, C64_HI_VA) && b_has(b, C64_FAST_STORES) && !b->r->key.exact &&
		!(b_has(b, C64_WIDE_APERTURE) && !b_has(b, C64_BIASED));
}

static inline void b_emit_sp_guard(rv_base *b, unsigned reg, uint32_t orig, bool has_store) {
	b_srli(b, R_A4, reg, b_aperture_bits(b));
	if (b->guard_count >= 62u) {
		b->ok = false;
		return;
	}
	b->guards[b->guard_count++] =
		(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), orig, has_store};
}

static inline void b_tramp_call(rv_base *b, unsigned scratch, int slot) {
	b_put(b, rv_i(RV_LOAD, scratch, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
	b_put(b, rv_i(RV_JALR, R_T0, 0, scratch, slot));
}

static inline void b_chain_ret(rv_base *b) {
	b_put(b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, exit)));
	b_put(b, rv_i(RV_JALR, 0, 0, R_T0, 0));
}

void rv_base_li(rv_base *b, unsigned rd, uint64_t value);
unsigned rv_base_read_reg(rv_base *b, c64_register r, unsigned scratch);
unsigned rv_base_dst_reg(const rv_base *b, c64_register r, unsigned scratch);
void rv_base_write_reg(rv_base *b, c64_register r, unsigned val, bool needs_zext32);
void rv_base_defer_flags(rv_base *b, bool is_logic, bool is_sub, bool word, unsigned a, unsigned c,
						bool skip_store, bool a_z32, bool c_z32);
bool rv_base_cond_branch_ops(rv_base *b, rv_base_flags *fs, c64_condition cond, unsigned *out_f3,
							unsigned *out_l, unsigned *out_r);
bool rv_base_cond_bool(rv_base *b, rv_base_flags *fs, c64_condition cond);
unsigned rv_base_apply_shift(rv_base *b, unsigned src, unsigned scratch, c64_shift sh, unsigned amt,
							bool word, bool need_zext);
unsigned rv_base_apply_extend(rv_base *b, unsigned src, unsigned scratch, c64_extend ext,
							unsigned amt);
void rv_base_emit_inline_link(rv_base *b, uint64_t target, unsigned kind, uint32_t retired);
void rv_base_emit_call(rv_base *b, c64_direct_link *direct_link, uint64_t expected, uint32_t retired);
void rv_base_emit_indirect(rv_base *b, bool is_call, uint64_t expected, uint32_t retired);
void rv_base_plan(rv_base *b, const c64_decoded *insns, uint32_t n, uint32_t body_n,
				uint64_t dead_flag[2], uint64_t unused_flag[2]);
void rv_base_emit_cold_stubs(rv_base *b, const c64_decoded *insns, uint32_t n);
bool rv_base_simd_supported(const c64_helper *h);
void rv_base_emit_simd(rv_base *b, const c64_decoded *d, uint32_t i, uint32_t *checked_gpr,
					uint32_t *zero32_gpr, bool *has_store);
void rv_base_emit_mem(rv_base *b, const c64_decoded *d, uint32_t i, bool sp_guarded,
					uint32_t *checked_gpr, uint32_t *adrp_gpr, uint32_t *zero32_gpr,
					bool *has_store);

#endif
