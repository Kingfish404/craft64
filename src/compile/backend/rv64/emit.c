#include "compile/backend/rv64/emitter.h"
#include "core/abi/exec_state.h"
#include "core/base/arena.h"
#include "core/vm/layout.h"
#include <string.h>

void rv_put(rv_emitter *e, uint32_t w) {
	if (e->status != C64_OK)
		return;
	if (!w)
		e->status = C64_ERR_FORMAT;
	else if (e->art->word_count == C64_CODE_WORDS)
		e->status = C64_ERR_CAPACITY;
	else
		e->art->words[e->art->word_count++] = w;
}
uint32_t rv_offset(const rv_emitter *e) {
	return 4 * e->art->word_count;
}

uint32_t rv_edge(rv_emitter *e, uint32_t w) {
	c64_artifact *a = e->art;
	if (a->reloc_count == C64_RELOCS) {
		e->status = C64_ERR_CAPACITY;
		return UINT32_MAX;
	}
	uint32_t index = a->reloc_count++;
	a->relocs[index] = (c64_reloc){rv_offset(e), UINT32_MAX,
									(w & 127) == RV_BRANCH ? C64_RELOC_BRANCH : C64_RELOC_JAL};
	rv_put(e, w);
	return index;
}
void rv_bind(rv_emitter *e, uint32_t edge, uint32_t offset) {
	if (e->tramp_count) {
		for (unsigned k = 0; k < e->tramp_count; ++k)
			if (e->tramp_from[k] == edge) {
				edge = e->tramp_to[k];
				break;
			}
	}
	if (edge < e->art->reloc_count) {
		e->art->relocs[edge].target = offset;
		if (offset == rv_offset(e))
			e->vset_pos = 0;
	}
}
void rv_split_cold(rv_emitter *e) {
	e->vset_word = 0;
	e->vset_pos = 0;
	e->vxrm_mode = 0;
	c64_artifact *a = e->art;
	if (!e->chain || a->key.exact)
		return;
	uint32_t orig_relocs = a->reloc_count;
	unsigned need = 0;
	for (uint32_t i = 0; i < orig_relocs; ++i)
		if (a->relocs[i].kind == C64_RELOC_BRANCH && a->relocs[i].target == UINT32_MAX)
			++need;
	if (need > RV_COLD_TRAMPS || a->reloc_count + need > C64_RELOCS ||
		a->word_count + need > C64_CODE_WORDS)
		return;
	for (uint32_t i = 0; i < orig_relocs; ++i) {
		if (a->relocs[i].kind != C64_RELOC_BRANCH || a->relocs[i].target != UINT32_MAX)
			continue;
		uint32_t tramp = rv_edge(e, rv_j(0, 0));
		if (tramp == UINT32_MAX)
			return;
		a->relocs[i].target = a->relocs[tramp].offset;
		e->tramp_from[e->tramp_count] = (uint16_t)i;
		e->tramp_to[e->tramp_count] = (uint16_t)tramp;
		++e->tramp_count;
	}
	a->cold_offset = rv_offset(e);
}
void rv_checkpoint(rv_emitter *e, c64_deopt point) {
	if (e->art->deopt_count == C64_DEOPTS)
		e->status = C64_ERR_CAPACITY;
	else
		e->art->deopts[e->art->deopt_count++] = point;
}
void rv_leave(rv_emitter *e) {
	if (e->exit_count == C64_RELOCS)
		e->status = C64_ERR_CAPACITY;
	else
		e->exits[e->exit_count++] = rv_edge(e, rv_j(0, 0));
}

void rv_addi(rv_emitter *e, unsigned rd, unsigned src, int imm) {
	rv_put(e, rv_i(RV_IMM, rd, 0, src, imm));
}
void rv_move(rv_emitter *e, unsigned rd, unsigned src) {
	if (rd != src)
		rv_addi(e, rd, src, 0);
}
void rv_alu(rv_emitter *e, unsigned rd, unsigned f, unsigned a, unsigned b, unsigned hi) {
	rv_put(e, rv_r(RV_OP, rd, f, a, b, hi));
}
void rv_shift_i(rv_emitter *e, unsigned rd, unsigned src, unsigned n, unsigned mode) {
	rv_put(e, rv_i(RV_IMM, rd, mode == C64_SHIFT_LSL ? 1u : 5u, src,
					(int)n + (mode == C64_SHIFT_ASR ? 1024 : 0)));
}
void rv_extend(rv_emitter *e, unsigned rd, unsigned src, unsigned bits, bool sign) {
	if (!sign && bits == 32 && rv_has(e, C64_ZBA))
		rv_put(e, rv_scalar(RV_ADD_UW, rd, src, 0));
	else if (e->word_mask && !sign && bits == 32)
		rv_alu(e, rd, 7, src, R_A7, 0);
	else if (rv_has(e, C64_ZBB) && ((sign && bits == 8) || bits == 16))
		rv_put(e, rv_scalar(bits == 8 ? RV_SEXT_B : sign ? RV_SEXT_H : RV_ZEXT_H, rd, src, 0));
	else if (!sign && bits <= 11)
		rv_put(e, rv_i(RV_IMM, rd, 7, src, (int)c64_low_mask(bits)));
	else if (bits == 64)
		rv_move(e, rd, src);
	else if (bits == 32 && sign)
		rv_put(e, rv_i(RV_IMMW, rd, 0, src, 0));
	else {
		rv_shift_i(e, rd, src, 64 - bits, C64_SHIFT_LSL);
		rv_shift_i(e, rd, rd, 64 - bits, sign ? C64_SHIFT_ASR : C64_SHIFT_LSR);
	}
}
void rv_li(rv_emitter *e, unsigned rd, uint64_t v) {
	int low = (int)(v & 4095);
	if (low >= 2048)
		low -= 4096;
	if (v == (uint64_t)(int64_t)low) {
		rv_addi(e, rd, 0, low);
		return;
	}
	if (e->page_base_live && e->page_base_reg && rd != e->page_base_reg) {
		int64_t diff = (int64_t)(v - e->page_base_hi);
		if (diff >= -2048 && diff <= 2047) {
			rv_addi(e, rd, e->page_base_reg, (int)diff);
			return;
		}
	}
	if (e->loop_const_live) {
		for (unsigned k = 0; k < e->loop_const_count; ++k) {
			unsigned reg = e->loop_const[k].reg;
			if (rd == reg)
				continue;
			int64_t diff = (int64_t)(v - e->loop_const[k].val);
			if (diff == 0) {
				rv_move(e, rd, reg);
				return;
			}
			if (diff >= -2048 && diff <= 2047) {
				rv_addi(e, rd, reg, (int)diff);
				return;
			}
		}
	}
	uint64_t upper = (v - (uint64_t)(int64_t)low) >> 12;
	if (v == c64_sign_extend(v, 32)) {
		rv_put(e, rv_u(RV_LUI, rd, (unsigned)upper & 0xfffff));
		if (low)
			rv_put(e, rv_i(RV_IMMW, rd, 0, rd, low));
	} else if (v <= UINT32_MAX && rv_has(e, C64_ZBA)) {
		rv_li(e, rd, c64_sign_extend(v, 32));
		rv_extend(e, rd, rd, 32, false);
	} else {
		unsigned tz = (unsigned)__builtin_ctzll(v);
		if (tz > 0) {
			int64_t s = (int64_t)v >> tz;
			if (s >= -2048 && s <= 2047) {
				rv_addi(e, rd, 0, (int)s);
				rv_shift_i(e, rd, rd, tz, C64_SHIFT_LSL);
				return;
			}
			if (s == (int64_t)(int32_t)s) {
				rv_li(e, rd, (uint64_t)s);
				rv_shift_i(e, rd, rd, tz, C64_SHIFT_LSL);
				return;
			}
		}
		rv_li(e, rd, c64_sign_extend(upper, 52));
		rv_shift_i(e, rd, rd, 12, C64_SHIFT_LSL);
		if (low)
			rv_addi(e, rd, rd, low);
	}
}

static void saved_registers(rv_emitter *e, bool restore) {
	const unsigned fixed[] = {R_RA, R_FRAME, R_CTX, R_LIMIT};
	for (unsigned i = 0; i < 4 + e->registers; ++i) {
		unsigned reg = i < 4 ? fixed[i] : 19 + i - 4;
		int off = (int)(i * 8);
		rv_put(e, restore ? rv_i(RV_LOAD, reg, 3, R_SP, off) : rv_s(RV_STORE, 3, R_SP, reg, off));
	}
}

/* Type-changing views remain explicit in verified IR. Once selected they
	share one machine interval whenever the register representation agrees. */
static void machine_views(c64_ir *u, const c64_upper *upper) {
	size_t amark = 0;
	c64_value *alias = c64_host_scratch_push(((size_t)u->values + 1u) * sizeof(*alias), &amark);
	if (!alias)
		return;
	alias[0] = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_op *p = &u->ops[i];
		p->a = alias[p->a];
		p->b = alias[p->b];
		p->c = alias[p->c];
		if (!p->dst)
			continue;
		alias[p->dst] = p->dst;
		if (p->tag == C64_IR_ADDRESS ||
			(p->tag == C64_IR_EXTEND && (p->bits == 64 ||
			(p->bits == 32 && !p->mode && upper[p->a - 1] == C64_UPPER_ZERO))))
			alias[p->dst] = p->a;
	}
	u->term.value = alias[u->term.value];
	c64_host_scratch_pop(alias, amark);
}

static bool libc_thunk_writes_mem(uint16_t kind) {
	switch (kind) {
	case C64_LIBC_MEMCPY:
	case C64_LIBC_MEMPCPY:
	case C64_LIBC_MEMMOVE:
	case C64_LIBC_BCOPY:
	case C64_LIBC_MEMSET:
	case C64_LIBC_STRCPY:
	case C64_LIBC_STPCPY:
	case C64_LIBC_STRNCPY:
	case C64_LIBC_STPNCPY:
	case C64_LIBC_STRCAT:
	case C64_LIBC_STRNCAT:
	case C64_LIBC_STRLCPY:
	case C64_LIBC_STRLCAT:
	case C64_LIBC_MEMCPY_CHK:
	case C64_LIBC_MEMPCPY_CHK:
	case C64_LIBC_MEMMOVE_CHK:
	case C64_LIBC_MEMSET_CHK:
	case C64_LIBC_STRCPY_CHK:
	case C64_LIBC_STPCPY_CHK:
	case C64_LIBC_STRNCPY_CHK:
	case C64_LIBC_STPNCPY_CHK:
	case C64_LIBC_STRCAT_CHK:
	case C64_LIBC_STRNCAT_CHK:
	case C64_LIBC_STRLCPY_CHK:
	case C64_LIBC_STRLCAT_CHK:
	case C64_LIBC_BZERO:
	case C64_LIBC_EXPLICIT_BZERO_CHK:
	case C64_LIBC_WMEMCPY:
	case C64_LIBC_WMEMPCPY:
	case C64_LIBC_WMEMMOVE:
	case C64_LIBC_WMEMSET:
	case C64_LIBC_WMEMCPY_CHK:
	case C64_LIBC_WMEMPCPY_CHK:
	case C64_LIBC_WMEMMOVE_CHK:
	case C64_LIBC_WMEMSET_CHK:
	case C64_LIBC_SINCOS:
	case C64_LIBC_SINCOSF:
	case C64_LIBC_LGAMMA_R:
	case C64_LIBC_LGAMMAF_R:
	case C64_LIBC_CLOCK_GETTIME:
	case C64_LIBC_GETTIMEOFDAY:
	case C64_LIBC_CLOCK_GETRES:
	case C64_LIBC_MALLOC:
	case C64_LIBC_FREE:
	case C64_LIBC_CALLOC:
	case C64_LIBC_REALLOC:
	case C64_LIBC_REALLOCARRAY:
	case C64_LIBC_OP_NEW:
	case C64_LIBC_OP_NEW_NOTHROW:
		return true;
	default:
		return kind >= C64_THUNK_HOST_BASE;
	}
}

static void rv_libm_thunk_prefix(rv_emitter *e, uint16_t kind) {
	bool is_sincos = kind == C64_LIBC_SINCOS || kind == C64_LIBC_SINCOSF;
	bool is_d = is_sincos ? (kind == C64_LIBC_SINCOS) : (kind <= C64_LIBM_SCALBN);
	unsigned fmt = is_d ? 1u : 0u;
	unsigned fwidth = is_d ? 3u : 2u;
	bool two_fp = !is_sincos && ((kind >= C64_LIBM_ATAN2 && kind <= C64_LIBM_FMA) ||
								(kind >= C64_LIBM_ATAN2F && kind <= C64_LIBM_FMAF));
	bool three_fp = !is_sincos && (kind == C64_LIBM_FMA || kind == C64_LIBM_FMAF);
	/* AAPCS64 and LP64D allocate integer and FP arguments independently. */
	bool int_arg = !is_sincos &&
					(kind == C64_LIBM_JN || kind == C64_LIBM_YN ||
					kind == C64_LIBM_JNF || kind == C64_LIBM_YNF ||
					kind == C64_LIBM_LDEXP || kind == C64_LIBM_SCALBN ||
					kind == C64_LIBM_LDEXPF || kind == C64_LIBM_SCALBNF);
	bool pos_norm_only = kind == C64_LIBM_LOG || kind == C64_LIBM_LOG2 || kind == C64_LIBM_LOG10 ||
						kind == C64_LIBM_LOGF || kind == C64_LIBM_LOG2F || kind == C64_LIBM_LOG10F;
	bool nonneg_sqrt = kind == C64_LIBM_SQRT || kind == C64_LIBM_SQRTF;
	uint32_t miss[12];
	unsigned nmiss = 0;
	bool fast_fp = rv_has(e, C64_FAST_FP) && !three_fp;
	int fclass_mask = fast_fp ? 0x3a5 : 0x381;
	/* Fall back to guest libm when strict FP is active (libm_table == nullptr)
		or FPCR has unsupported bits. In fast_fp mode, c64_jit_fp_modes() already
		guarantees (ctx->fpcr & ~0x03000000) == 0 across native execution. */
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, libm_table)));
	miss[nmiss++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
	if (!fast_fp) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, R_T6, (int)offsetof(c64_guest_context, fpcr)));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (is_sincos) {
		/* Validate both output pointers are non-null, naturally aligned, in aperture, and writable. */
		miss[nmiss++] = rv_edge(e, rv_b(0, rv_core[0], 0, 0));
		miss[nmiss++] = rv_edge(e, rv_b(0, rv_core[1], 0, 0));
		rv_alu(e, R_T0, 6, rv_core[0], rv_core[1], 0);
		rv_shift_i(e, R_T1, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, is_d ? 7 : 3));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
		rv_shift_i(e, R_T0, rv_core[0], 12, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T2, R_T0, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS));
		rv_addi(e, R_T1, R_T1, -(int)C64_PERM_WRITE);
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		rv_shift_i(e, R_T0, rv_core[1], 12, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T2, R_T0, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS));
		rv_addi(e, R_T1, R_T1, -(int)C64_PERM_WRITE);
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
	}
	/* Load fa0 (f10) directly from ctx->v[0]; fall back to guest libm on domain/class miss. */
	rv_put(e, rv_i(RV_FLOAD, 10u, fwidth, R_T6, (int)offsetof(c64_guest_context, v)));
	rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, 10u, 0)); /* fclass */
	if (pos_norm_only) {
		rv_addi(e, R_T0, R_T0, -0x40); /* positive normal only -> log never sets errno */
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (nonneg_sqrt) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fast_fp ? 0x3a7 : 0x387)); /* allow +norm, +/-0 (+sub if !fast_fp) */
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fclass_mask));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (two_fp) {
		rv_put(e, rv_i(RV_FLOAD, 11u, fwidth, R_T6, (int)(offsetof(c64_guest_context, v) + 16)));
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, 11u, 0)); /* fclass */
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fclass_mask));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (three_fp) {
		rv_put(e, rv_i(RV_FLOAD, 12u, fwidth, R_T6, (int)(offsetof(c64_guest_context, v) + 32)));
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, 12u, 0)); /* fclass */
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fclass_mask));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	unsigned save[8], nsave = 0;
	save[nsave++] = R_RA;
	if (!rv_no_budget_count(e))
		save[nsave++] = R_T3;
	save[nsave++] = R_T4;
	save[nsave++] = R_T5;
	save[nsave++] = R_A5;
	save[nsave++] = R_A6;
	if (!rv_a7_free(e))
		save[nsave++] = R_A7;
	for (unsigned i = 0; i < nsave; ++i)
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, save[i],
						(int)(offsetof(c64_native_frame, saved) + i * 8)));
	if (is_sincos) {
		rv_addi(e, R_SP, R_SP, -16);
		rv_move(e, R_A0, R_SP);
		rv_addi(e, R_A1, R_SP, 8);
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, libm_table)));
	} else if (int_arg) {
		rv_extend(e, R_A0, rv_core[0], 32, true);
	}
	unsigned slot = is_sincos ? (is_d ? C64_LIBM_TABLE_SINCOS : C64_LIBM_TABLE_SINCOSF)
								: (unsigned)(kind - C64_LIBM_FIRST);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T2, (int)(slot * 8u)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	for (unsigned i = 0; i < nsave; ++i)
		rv_put(e, rv_i(RV_LOAD, save[i], 3, R_FRAME,
						(int)(offsetof(c64_native_frame, saved) + i * 8)));
	rv_put(e, rv_i(RV_LOAD, R_T6, 3, R_FRAME, offsetof(c64_native_frame, ctx)));
	if (is_sincos) {
		rv_put(e, rv_i(RV_FLOAD, 10u, fwidth, R_SP, 0));
		rv_put(e, rv_i(RV_FLOAD, 11u, fwidth, R_SP, 8));
		rv_addi(e, R_SP, R_SP, 16);
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, 10u, 0));
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T1, 11u, 0));
		rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fclass_mask));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_put(e, rv_s(RV_FSTORE, fwidth, rv_core[0], 10u, 0));
		rv_put(e, rv_s(RV_FSTORE, fwidth, rv_core[1], 11u, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
		uint32_t no_res = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T1, 6, R_T0, offsetof(c64_reservation, size)));
		uint32_t res_zero = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_put(e, rv_s(RV_STORE, 2, R_T0, 0, offsetof(c64_reservation, size)));
		rv_put(e, rv_s(RV_STORE, 3, R_T0, 0, offsetof(c64_reservation, epoch)));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, address)));
		uint32_t no_addr = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_put(e, rv_s(RV_STORE, 3, R_T1, 0, 0));
		rv_bind(e, no_addr, rv_offset(e));
		rv_bind(e, res_zero, rv_offset(e));
		rv_bind(e, no_res, rv_offset(e));
		rv_addi(e, R_T4, R_T4, 1);
	} else {
		bool exp_underflow_check = kind == C64_LIBM_EXP || kind == C64_LIBM_EXP2 ||
									kind == C64_LIBM_EXPF || kind == C64_LIBM_EXP2F;
		int out_mask = exp_underflow_check ? (fclass_mask | 0x18) : fclass_mask;
		rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 1, R_T0, 10u, 0)); /* fclass result */
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, out_mask));
		miss[nmiss++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		if (is_d) {
			rv_put(e, rv_s(RV_FSTORE, 3, R_T6, 10u, (int)offsetof(c64_guest_context, v)));
			rv_put(e, rv_s(RV_STORE, 3, R_T6, 0, (int)(offsetof(c64_guest_context, v) + 8)));
		} else {
			rv_put(e, rv_s(RV_STORE, 3, R_T6, 0, (int)offsetof(c64_guest_context, v)));
			rv_put(e, rv_s(RV_STORE, 3, R_T6, 0, (int)(offsetof(c64_guest_context, v) + 8)));
			rv_put(e, rv_s(RV_FSTORE, 2, R_T6, 10u, (int)offsetof(c64_guest_context, v)));
		}
	}
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, -1);
	rv_move(e, R_A1, rv_core[30]);
	if (e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
		rv_li(e, R_A2, e->unit->entry.value);
		rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
	}
	rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0));
	for (unsigned i = 0; i < nmiss; ++i)
		rv_bind(e, miss[i], rv_offset(e));
}

static void rv_emit_rvv_small_mem(rv_emitter *e, uint16_t kind, uint32_t *fast_done) {
	/* Inline RVV e8/m4 fast path for single-page Direct-VA memcpy/memmove/memset/bzero/memcmp
		(32..256 B, or 1..256 B for MOPS) and single-page strcmp/strlen. Eliminates C thunk
		spill/reload and validation overhead while keeping <32 B fixed-size ops on guest scalar. */
	if (kind == C64_LIBC_STRCMP || kind == C64_LIBC_STRNCMP || kind == C64_LIBC_STRLEN) {
		bool is_strncmp = kind == C64_LIBC_STRNCMP;
		bool is_strcmp = kind == C64_LIBC_STRCMP || is_strncmp;
		uint32_t fail[8];
		unsigned nfail = 0;
		uint32_t zero_n = UINT32_MAX;
		if (is_strncmp)
			zero_n = rv_edge(e, rv_b(0, rv_core[2], 0, 0)); /* beqz x2, zero_n */
		if (is_strcmp) {
			/* Combine aperture, page-permission, and page-boundary checks for both pointers.
				Hide the 4095-mask ALU setup inside the permissions[] load shadow. */
			rv_alu(e, R_T0, 6, rv_core[0], rv_core[1], 0);
			rv_shift_i(e, R_T0, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
			fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
			rv_li(e, R_A2, 4096);
			rv_addi(e, R_A4, R_A2, -1); /* 4095 */
			rv_shift_i(e, R_T0, rv_core[0], 12, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
			rv_shift_i(e, R_T0, rv_core[1], 12, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T2, 4, R_T0, 0));
			rv_alu(e, R_A0, 7, rv_core[0], R_A4, 0); /* x0 & 4095 */
			rv_alu(e, R_A1, 7, rv_core[1], R_A4, 0); /* x1 & 4095 */
			rv_alu(e, R_T1, 7, R_T1, R_T2, 0);
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
			fail[nfail++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
			if (rv_has(e, C64_ZBB)) {
				rv_put(e, rv_scalar(RV_MAXU, R_T0, R_A0, R_A1));
			} else {
				rv_move(e, R_T0, R_A0);
				uint32_t keep_t0 = rv_edge(e, rv_b(7, R_T0, R_A1, 0));
				rv_move(e, R_T0, R_A1);
				rv_bind(e, keep_t0, rv_offset(e));
			}
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32); /* a2 = 4096 - max(x0 & 4095, x1 & 4095) */
			if (is_strncmp) {
				rv_move(e, R_T2, 0);
				uint32_t page_lim = rv_edge(e, rv_b(6, R_A2, rv_core[2], 0));
				rv_move(e, R_A2, rv_core[2]);
				rv_addi(e, R_T2, 0, 1);
				rv_bind(e, page_lim, rv_offset(e));
			}
		} else {
			rv_shift_i(e, R_T0, rv_core[0], rv_aperture_bits(e), C64_SHIFT_LSR);
			fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
			rv_li(e, R_A2, 4096);
			rv_addi(e, R_A4, R_A2, -1);
			rv_shift_i(e, R_T0, rv_core[0], 12, C64_SHIFT_LSR);
			rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
			rv_alu(e, R_T0, 7, rv_core[0], R_A4, 0);
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
			fail[nfail++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32); /* a2 = 4096 - (x0 & 4095) */
		}
		if (!rv_has(e, C64_RVV)) {
			if (rv_has(e, C64_BIASED)) {
				rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
				rv_alu(e, R_A0, 0, rv_core[0], R_A4, 0);
			} else {
				rv_move(e, R_A0, rv_core[0]);
			}
			if (is_strcmp) {
				if (rv_has(e, C64_BIASED))
					rv_alu(e, R_A1, 0, rv_core[1], R_A4, 0);
				else
					rv_move(e, R_A1, rv_core[1]);
				uint32_t loop = rv_offset(e);
				rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
				rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_A1, 0));
				uint32_t diff = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
				uint32_t nul = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_addi(e, R_A0, R_A0, 1);
				rv_addi(e, R_A1, R_A1, 1);
				rv_addi(e, R_A2, R_A2, -1);
				rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
				if (is_strncmp) {
					fail[nfail++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
					rv_bind(e, zero_n, rv_offset(e));
					rv_move(e, rv_core[0], 0);
					uint32_t eq_done = rv_edge(e, rv_j(0, 0));
					rv_bind(e, diff, rv_offset(e));
					rv_bind(e, nul, rv_offset(e));
					rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
					rv_bind(e, eq_done, rv_offset(e));
				} else {
					fail[nfail++] = rv_edge(e, rv_j(0, 0));
					rv_bind(e, diff, rv_offset(e));
					rv_bind(e, nul, rv_offset(e));
					rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
				}
			} else {
				rv_move(e, R_A1, R_A0);
				uint32_t loop = rv_offset(e);
				rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
				uint32_t found = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_addi(e, R_A0, R_A0, 1);
				rv_addi(e, R_A2, R_A2, -1);
				rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
				fail[nfail++] = rv_edge(e, rv_j(0, 0));
				rv_bind(e, found, rv_offset(e));
				rv_alu(e, rv_core[0], 0, R_A0, R_A1, 32);
			}
			*fast_done = rv_edge(e, rv_j(0, 0));
			for (unsigned i = 0; i < nfail; ++i)
				rv_bind(e, fail[i], rv_offset(e));
			return;
		}
		bool biased = rv_has(e, C64_BIASED);
		unsigned p0 = biased ? R_A0 : rv_core[0];
		unsigned p1 = biased ? R_A1 : rv_core[1];
		if (biased) {
			rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			rv_alu(e, R_A0, 0, rv_core[0], R_A4, 0);
		}
		uint32_t vset_e8m1 = (0xc0u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		uint32_t vset_e8m4 = (0xc2u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		if (is_strcmp) {
			if (biased)
				rv_alu(e, R_A1, 0, rv_core[1], R_A4, 0);
			/* Low-latency e8/m1 first probe covers short strings (<= VLEN/8 bytes)
				in one vector uOp before stepping up to e8/m4 for long strings. */
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, p0));
			rv_put(e, rv_vmem(false, 1, 1, p1));
			rv_put(e, rv_vop(25, VV, 8, 0, 1));      /* vmsne.vv v8, v0, v1 */
			rv_put(e, rv_vop(24, VI, 9, 0, 0));      /* vmseq.vi v9, v0, 0 */
			rv_put(e, rv_vop(26, MVV, 8, 8, 9));     /* vmor.mm v8, v8, v9 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found0 = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, p0, R_T0, 0);
			rv_alu(e, R_A1, 0, p1, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			uint32_t end0 = rv_edge(e, rv_b(0, R_A2, 0, 0));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 4, R_A1));
			rv_put(e, rv_vop(25, VV, 8, 0, 4));      /* vmsne.vv v8, v0, v4 */
			rv_put(e, rv_vop(24, VI, 9, 0, 0));      /* vmseq.vi v9, v0, 0 */
			rv_put(e, rv_vop(26, MVV, 8, 8, 9));     /* vmor.mm v8, v8, v9 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, end0, rv_offset(e));
			uint32_t eq_done = UINT32_MAX;
			if (is_strncmp) {
				fail[nfail++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
				rv_bind(e, zero_n, rv_offset(e));
				rv_move(e, rv_core[0], 0);
				eq_done = rv_edge(e, rv_j(0, 0));
			} else {
				fail[nfail++] = rv_edge(e, rv_j(0, 0));
			}
			rv_bind(e, found, rv_offset(e));
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T1, 0);
			if (!biased) {
				uint32_t load_diff = rv_edge(e, rv_j(0, 0));
				rv_bind(e, found0, rv_offset(e));
				rv_alu(e, R_A0, 0, rv_core[0], R_T1, 0);
				rv_alu(e, R_A1, 0, rv_core[1], R_T1, 0);
				rv_bind(e, load_diff, rv_offset(e));
			} else {
				rv_bind(e, found0, rv_offset(e) - 8);
			}
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_A1, 0));
			rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
			if (is_strncmp)
				rv_bind(e, eq_done, rv_offset(e));
		} else {
			if (biased)
				rv_move(e, R_A1, R_A0);
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, p0));
			rv_put(e, rv_vop(24, VI, 8, 0, 0));      /* vmseq.vi v8, v0, 0 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found0 = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, p0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			uint32_t end0 = rv_edge(e, rv_b(0, R_A2, 0, 0));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vop(24, VI, 8, 0, 0));      /* vmseq.vi v8, v0, 0 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, end0, rv_offset(e));
			fail[nfail++] = rv_edge(e, rv_j(0, 0));
			rv_bind(e, found, rv_offset(e));
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_alu(e, rv_core[0], 0, R_A0, biased ? R_A1 : rv_core[0], 32);
			uint32_t strlen_done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, found0, rv_offset(e));
			rv_move(e, rv_core[0], R_T1);
			rv_bind(e, strlen_done, rv_offset(e));
		}
		*fast_done = rv_edge(e, rv_j(0, 0));
		for (unsigned i = 0; i < nfail; ++i)
			rv_bind(e, fail[i], rv_offset(e));
		return;
	}
	if (kind == C64_LIBC_STRCHR || kind == C64_LIBC_MEMCHR) {
		bool is_memchr = kind == C64_LIBC_MEMCHR;
		uint32_t fail[6];
		unsigned nfail = 0;
		uint32_t zero_n = UINT32_MAX;
		if (is_memchr) {
			zero_n = rv_edge(e, rv_b(0, rv_core[2], 0, 0)); /* beqz x2, zero_n */
			rv_li(e, R_T1, 4097);
			fail[nfail++] = rv_edge(e, rv_b(7, rv_core[2], R_T1, 0)); /* bgeu n, 4097, fail */
		}
		rv_shift_i(e, R_T0, rv_core[0], rv_aperture_bits(e), C64_SHIFT_LSR);
		fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_shift_i(e, R_T0, rv_core[0], 52, C64_SHIFT_LSL);
		rv_shift_i(e, R_T0, R_T0, 52, C64_SHIFT_LSR);
		if (is_memchr) {
			rv_alu(e, R_T0, 0, R_T0, rv_core[2], 0); /* (x0 & 4095) + n */
			rv_li(e, R_T1, 4097);
			fail[nfail++] = rv_edge(e, rv_b(7, R_T0, R_T1, 0));
			rv_move(e, R_A2, rv_core[2]);
		} else {
			rv_li(e, R_A2, 4096);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32); /* a2 = 4096 - (x0 & 4095) */
		}
		rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
		rv_shift_i(e, R_T0, rv_core[0], 12, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
		fail[nfail++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_move(e, R_A0, rv_core[0]);
		rv_put(e, rv_i(RV_IMM, R_T2, 7, rv_core[1], 0xff)); /* t2 = (uint8_t)c */
		if (!rv_has(e, C64_RVV)) {
			uint32_t loop = rv_offset(e);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
			uint32_t found = rv_edge(e, rv_b(0, R_T0, R_T2, 0));
			uint32_t nul = UINT32_MAX;
			if (!is_memchr)
				nul = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_addi(e, R_A0, R_A0, 1);
			rv_addi(e, R_A2, R_A2, -1);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			if (!is_memchr) {
				fail[nfail++] = rv_edge(e, rv_j(0, 0));
				rv_bind(e, nul, rv_offset(e));
			} else {
				rv_bind(e, zero_n, rv_offset(e));
			}
			rv_move(e, rv_core[0], 0);
			uint32_t done_null = rv_edge(e, rv_j(0, 0));
			rv_bind(e, found, rv_offset(e));
			rv_move(e, rv_core[0], R_A0);
			rv_bind(e, done_null, rv_offset(e));
		} else {
			uint32_t vset_e8m4 = (0xc2u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vop(24, VX, 8, 0, R_T2)); /* vmseq.vx v8, v0, t2 */
			if (!is_memchr) {
				rv_put(e, rv_vop(24, VI, 9, 0, 0));   /* vmseq.vi v9, v0, 0 */
				rv_put(e, rv_vop(26, MVV, 8, 8, 9));  /* vmor.mm v8, v8, v9 */
			}
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			if (!is_memchr) {
				fail[nfail++] = rv_edge(e, rv_j(0, 0));
				rv_bind(e, found, rv_offset(e));
				rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
				rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
				uint32_t hit = rv_edge(e, rv_b(0, R_T0, R_T2, 0));
				rv_move(e, rv_core[0], 0);
				uint32_t done_null = rv_edge(e, rv_j(0, 0));
				rv_bind(e, hit, rv_offset(e));
				rv_move(e, rv_core[0], R_A0);
				rv_bind(e, done_null, rv_offset(e));
			} else {
				rv_bind(e, zero_n, rv_offset(e));
				rv_move(e, rv_core[0], 0);
				uint32_t done_null = rv_edge(e, rv_j(0, 0));
				rv_bind(e, found, rv_offset(e));
				rv_alu(e, rv_core[0], 0, R_A0, R_T1, 0);
				rv_bind(e, done_null, rv_offset(e));
			}
		}
		*fast_done = rv_edge(e, rv_j(0, 0));
		for (unsigned i = 0; i < nfail; ++i)
			rv_bind(e, fail[i], rv_offset(e));
		return;
	}
	bool is_cpy = kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMMOVE;
	bool is_bzero = kind == C64_LIBC_BZERO;
	bool is_cmp = kind == C64_LIBC_MEMCMP || kind == C64_LIBC_BCMP;
	bool two_src = is_cpy || is_cmp;
	unsigned nreg = is_bzero ? rv_core[1] : rv_core[2];
	uint32_t fail[10];
	unsigned nfail = 0;
	uint32_t zero_n = rv_edge(e, rv_b(0, nreg, 0, 0)); /* beqz n, zero_n */
	rv_put(e, rv_u(RV_LUI, R_A4, 1)); /* a4 = 4096 */
	rv_addi(e, R_T2, R_A4, -1); /* t2 = 4095 */
	if (rv_has(e, C64_RVV)) {
		fail[nfail++] = rv_edge(e, rv_b(6, R_A4, nreg, 0)); /* bltu 4096, n, fail */
	} else {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, nreg, 65)); /* sltiu t0, n, 65 */
		fail[nfail++] = rv_edge(e, rv_b(0, R_T0, 0, 0)); /* beqz t0, fail */
	}
	if (is_cpy) {
		rv_alu(e, R_T0, 0, rv_core[0], rv_core[1], 32); /* sub t0, dst, src */
		fail[nfail++] = rv_edge(e, rv_b(6, R_T0, nreg, 0)); /* bltu (dst-src), n, fail */
	}
	/* Combined aperture check for x0 (and x1 when two_src). */
	if (two_src) {
		rv_alu(e, R_T0, 6, rv_core[0], rv_core[1], 0);
		rv_shift_i(e, R_T0, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
	} else {
		rv_shift_i(e, R_T0, rv_core[0], rv_aperture_bits(e), C64_SHIFT_LSR);
	}
	fail[nfail++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	/* (x0 & 4095) + n <= 4096 */
	rv_alu(e, R_T0, 7, rv_core[0], R_T2, 0); /* x0 & 4095 */
	rv_alu(e, R_T0, 0, R_T0, nreg, 0); /* add t0, (x0 & 4095), n */
	fail[nfail++] = rv_edge(e, rv_b(6, R_A4, R_T0, 0)); /* bltu 4096, t0, fail */
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
	rv_shift_i(e, R_T0, rv_core[0], 12, C64_SHIFT_LSR);
	rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
	rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0)); /* lbu t1, permissions[x0 >> 12] */
	if (is_cmp) {
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
		fail[nfail++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
	} else {
		rv_addi(e, R_T1, R_T1, -(int)(C64_PERM_READ | C64_PERM_WRITE));
		fail[nfail++] = rv_edge(e, rv_b(1, R_T1, 0, 0)); /* needs RW, !EXEC, !aliased */
	}
	if (two_src) {
		rv_alu(e, R_T0, 7, rv_core[1], R_T2, 0); /* x1 & 4095 */
		rv_alu(e, R_T0, 0, R_T0, nreg, 0);
		fail[nfail++] = rv_edge(e, rv_b(6, R_A4, R_T0, 0)); /* bltu 4096, t0, fail */
		rv_shift_i(e, R_T0, rv_core[1], 12, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
		fail[nfail++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
	}
	if (rv_has(e, C64_BIASED)) {
		rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		rv_alu(e, R_A0, 0, rv_core[0], R_A4, 0); /* a0 = host x0 */
	} else {
		rv_move(e, R_A0, rv_core[0]);
	}
	rv_move(e, R_A2, nreg);                  /* a2 = remaining n */
	if (!rv_has(e, C64_RVV)) {
		if (is_cpy) {
			rv_move(e, R_A1, rv_core[1]);
			rv_alu(e, R_T0, 6, R_A0, R_A1, 0);
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 7));
			uint32_t byte_only = rv_edge(e, rv_b(1, R_T0, 0, 0));
			uint32_t wloop = rv_offset(e);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 8));
			uint32_t wdone = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A1, 0));
			rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T0, 0));
			rv_addi(e, R_A1, R_A1, 8);
			rv_addi(e, R_A0, R_A0, 8);
			rv_addi(e, R_A2, R_A2, -8);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), wloop);
			rv_bind(e, wdone, rv_offset(e));
			uint32_t all_done = rv_edge(e, rv_b(0, R_A2, 0, 0));
			rv_bind(e, byte_only, rv_offset(e));
			uint32_t bloop = rv_offset(e);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A1, 0));
			rv_put(e, rv_s(RV_STORE, 0, R_A0, R_T0, 0));
			rv_addi(e, R_A1, R_A1, 1);
			rv_addi(e, R_A0, R_A0, 1);
			rv_addi(e, R_A2, R_A2, -1);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), bloop);
			rv_bind(e, all_done, rv_offset(e));
		} else if (is_cmp) {
			rv_move(e, R_A1, rv_core[1]);
			rv_alu(e, R_T0, 6, R_A0, R_A1, 0);
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 7));
			uint32_t byte_only = rv_edge(e, rv_b(1, R_T0, 0, 0));
			uint32_t wloop = rv_offset(e);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 8));
			uint32_t wdone = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_A1, 0));
			uint32_t wdiff = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
			rv_addi(e, R_A0, R_A0, 8);
			rv_addi(e, R_A1, R_A1, 8);
			rv_addi(e, R_A2, R_A2, -8);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), wloop);
			rv_bind(e, wdone, rv_offset(e));
			uint32_t eq_early = rv_edge(e, rv_b(0, R_A2, 0, 0));
			rv_bind(e, byte_only, rv_offset(e));
			rv_bind(e, wdiff, rv_offset(e));
			uint32_t bloop = rv_offset(e);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_A1, 0));
			uint32_t diff = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
			rv_addi(e, R_A0, R_A0, 1);
			rv_addi(e, R_A1, R_A1, 1);
			rv_addi(e, R_A2, R_A2, -1);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), bloop);
			rv_bind(e, eq_early, rv_offset(e));
			rv_bind(e, zero_n, rv_offset(e));
			rv_move(e, rv_core[0], 0);
			uint32_t cmp_eq = rv_edge(e, rv_j(0, 0));
			rv_bind(e, diff, rv_offset(e));
			rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
			rv_bind(e, cmp_eq, rv_offset(e));
		} else {
			unsigned fill_reg = is_bzero ? 0u : rv_core[1];
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 7));
			uint32_t byte_only = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 8));
			uint32_t small_only = rv_edge(e, rv_b(1, R_T0, 0, 0));
			if (is_bzero) {
				rv_move(e, R_T1, 0);
			} else {
				rv_put(e, rv_i(RV_IMM, R_T1, 7, fill_reg, 0xff));
				rv_shift_i(e, R_T0, R_T1, 8, C64_SHIFT_LSL);
				rv_alu(e, R_T1, 6, R_T1, R_T0, 0);
				rv_shift_i(e, R_T0, R_T1, 16, C64_SHIFT_LSL);
				rv_alu(e, R_T1, 6, R_T1, R_T0, 0);
				rv_shift_i(e, R_T0, R_T1, 32, C64_SHIFT_LSL);
				rv_alu(e, R_T1, 6, R_T1, R_T0, 0);
			}
			uint32_t wloop = rv_offset(e);
			rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T1, 0));
			rv_addi(e, R_A0, R_A0, 8);
			rv_addi(e, R_A2, R_A2, -8);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 8));
			rv_bind(e, rv_edge(e, rv_b(0, R_T0, 0, 0)), wloop);
			uint32_t all_done = rv_edge(e, rv_b(0, R_A2, 0, 0));
			rv_bind(e, byte_only, rv_offset(e));
			rv_bind(e, small_only, rv_offset(e));
			uint32_t bloop = rv_offset(e);
			rv_put(e, rv_s(RV_STORE, 0, R_A0, fill_reg, 0));
			rv_addi(e, R_A0, R_A0, 1);
			rv_addi(e, R_A2, R_A2, -1);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), bloop);
			rv_bind(e, all_done, rv_offset(e));
		}
	} else {
		uint32_t vset_e8m1 = (0xc0u << 20) | (R_A2 << 15) | (7u << 12) | (0u << 7) | RV_VECTOR;
		uint32_t vset_e8m4 = (0xc2u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		if (is_cpy) {
			if (rv_has(e, C64_BIASED))
				rv_alu(e, R_A1, 0, rv_core[1], R_A4, 0); /* a1 = host src */
			else
				rv_move(e, R_A1, rv_core[1]);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 17)); /* sltiu t0, a2, 17 (n <= 16) */
			uint32_t big = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A1));
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			uint32_t small_done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, big, rv_offset(e));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vmem(false, 1, 0, R_A1));
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			rv_alu(e, R_A1, 0, R_A1, R_T0, 0);
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, small_done, rv_offset(e));
		} else if (is_cmp) {
			if (rv_has(e, C64_BIASED))
				rv_alu(e, R_A1, 0, rv_core[1], R_A4, 0); /* a1 = host s2 */
			else
				rv_move(e, R_A1, rv_core[1]);
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 17));
			uint32_t big = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 4, R_A1));
			rv_put(e, rv_vop(25, VV, 8, 0, 4));
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17));
			uint32_t sdiff = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_move(e, rv_core[0], 0);
			uint32_t scmp_eq = rv_edge(e, rv_j(0, 0));
			rv_bind(e, big, rv_offset(e));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 4, R_A1));
			rv_put(e, rv_vop(25, VV, 8, 0, 4));     /* vmsne.vv v8, v0, v4 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t diff = rv_edge(e, rv_b(5, R_T1, 0, 0)); /* bge t1, zero, diff */
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, zero_n, rv_offset(e));
			rv_move(e, rv_core[0], 0);
			uint32_t cmp_eq = rv_edge(e, rv_j(0, 0));
			rv_bind(e, sdiff, rv_offset(e));
			rv_bind(e, diff, rv_offset(e));
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_A1, 0));
			rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
			rv_bind(e, scmp_eq, rv_offset(e));
			rv_bind(e, cmp_eq, rv_offset(e));
		} else {
			unsigned fill_reg = is_bzero ? 0u : rv_core[1];
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 17));
			uint32_t big = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vop(23, VX, 0, 0, fill_reg));
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			uint32_t small_done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, big, rv_offset(e));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m4);
			rv_put(e, rv_vop(23, VX, 0, 0, fill_reg)); /* vmv.v.x v0, c */
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, small_done, rv_offset(e));
		}
	}
	if (!is_cmp) {
		/* Clear LL/SC reservation only when active to avoid shared-cache-line writes. */
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
		uint32_t no_res = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T1, 6, R_T0, offsetof(c64_reservation, size)));
		uint32_t res_zero = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_put(e, rv_s(RV_STORE, 2, R_T0, 0, offsetof(c64_reservation, size)));
		rv_put(e, rv_s(RV_STORE, 3, R_T0, 0, offsetof(c64_reservation, epoch)));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, address)));
		uint32_t no_addr = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_put(e, rv_s(RV_STORE, 3, R_T1, 0, 0));
		rv_bind(e, no_addr, rv_offset(e));
		rv_bind(e, res_zero, rv_offset(e));
		rv_bind(e, no_res, rv_offset(e));
		rv_bind(e, zero_n, rv_offset(e));
	}
	*fast_done = rv_edge(e, rv_j(0, 0));
	for (unsigned i = 0; i < nfail; ++i)
		rv_bind(e, fail[i], rv_offset(e));
}

static void rv_emit_gmalloc_fast(rv_emitter *e, uint16_t kind, uint32_t *done_out) {
	if (kind == C64_LIBC_MALLOC || kind == C64_LIBC_OP_NEW || kind == C64_LIBC_OP_NEW_NOTHROW) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, RV_GM_FAST_OFF));
		uint32_t m0 = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_addi(e, R_T1, rv_core[0], -1);
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T1, C64_GM_FAST_MAX));
		uint32_t m1 = rv_edge(e, rv_b(0, R_T2, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T1, 128));
		uint32_t mid = rv_edge(e, rv_b(0, R_T2, 0, 0));
		rv_shift_i(e, R_T1, R_T1, 4, C64_SHIFT_LSR);
		uint32_t have_cls0 = rv_edge(e, rv_j(0, 0));
		rv_bind(e, mid, rv_offset(e));
		rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T1, 256));
		uint32_t hi = rv_edge(e, rv_b(0, R_T2, 0, 0));
		rv_addi(e, R_T1, R_T1, -128);
		rv_shift_i(e, R_T1, R_T1, 5, C64_SHIFT_LSR);
		rv_addi(e, R_T1, R_T1, 8);
		uint32_t have_cls1 = rv_edge(e, rv_j(0, 0));
		rv_bind(e, hi, rv_offset(e));
		rv_addi(e, R_T1, R_T1, -256);
		rv_shift_i(e, R_T1, R_T1, 6, C64_SHIFT_LSR);
		rv_addi(e, R_T1, R_T1, 12);
		rv_bind(e, have_cls0, rv_offset(e));
		rv_bind(e, have_cls1, rv_offset(e));
		rv_shift_i(e, R_T2, R_T1, 3, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 0, R_T0, R_T2, 0);
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_T2, 0));
		uint32_t m2 = rv_edge(e, rv_b(0, R_A0, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_A0, 0));
		rv_put(e, rv_s(RV_STORE, 3, R_T2, R_A1, 0));
		rv_shift_i(e, R_T1, R_T1, 1, C64_SHIFT_LSL);
		rv_alu(e, R_T1, 0, R_T0, R_T1, 0);
		rv_put(e, rv_i(RV_LOAD, R_A1, 5, R_T1, (int)offsetof(c64_gm_fast_cache, count)));
		rv_addi(e, R_A1, R_A1, -1);
		rv_put(e, rv_s(RV_STORE, 1, R_T1, R_A1, (int)offsetof(c64_gm_fast_cache, count)));
		rv_move(e, rv_core[0], R_A0);
		*done_out = rv_edge(e, rv_j(0, 0));
		rv_bind(e, m0, rv_offset(e));
		rv_bind(e, m1, rv_offset(e));
		rv_bind(e, m2, rv_offset(e));
		return;
	}
	if (kind == C64_LIBC_FREE) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, RV_GM_FAST_OFF));
		uint32_t m0 = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_shift_i(e, R_T1, rv_core[0], 32, C64_SHIFT_LSR);
		rv_addi(e, R_T1, R_T1, -(int)C64_GM_BASE_HI32);
		uint32_t m1 = rv_edge(e, rv_b(1, R_T1, 0, 0));
		rv_shift_i(e, R_A2, rv_core[0], 48, C64_SHIFT_LSL);
		rv_shift_i(e, R_A2, R_A2, 48, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A2, 15));
		uint32_t m2 = rv_edge(e, rv_b(1, R_A3, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_A3, 3, R_A2, 64));
		uint32_t m3 = rv_edge(e, rv_b(1, R_A3, 0, 0));
		rv_shift_i(e, R_T2, rv_core[0], 16, C64_SHIFT_LSR);
		rv_shift_i(e, R_T1, R_T2, 16, C64_SHIFT_LSL);
		rv_shift_i(e, R_T2, R_T2, 48, C64_SHIFT_LSL);
		rv_shift_i(e, R_T2, R_T2, 48, C64_SHIFT_LSR);
		rv_shift_i(e, R_A0, R_T2, 6, C64_SHIFT_LSR);
		rv_shift_i(e, R_A0, R_A0, 3, C64_SHIFT_LSL);
		rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_T0, (int)offsetof(c64_gm_fast_cache, slab_bits)));
		rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_A0, 0));
		rv_alu(e, R_A0, 5, R_A0, R_T2, 0);
		rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 1));
		uint32_t m4 = rv_edge(e, rv_b(0, R_A0, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_T1, (int)C64_GM_SLAB_MAGIC_OFF));
		rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_T0, (int)offsetof(c64_gm_fast_cache, magic)));
		uint32_t m5 = rv_edge(e, rv_b(1, R_A0, R_A1, 0));
		rv_put(e, rv_i(RV_LOAD, R_A0, 5, R_T1, (int)C64_GM_SLAB_CLASS_OFF));
		rv_put(e, rv_i(RV_IMM, R_A1, 3, R_A0, C64_GM_FAST_CLASSES));
		uint32_t m6 = rv_edge(e, rv_b(0, R_A1, 0, 0));
		rv_shift_i(e, R_T2, R_A0, 1, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 0, R_T0, R_T2, 0);
		rv_put(e, rv_i(RV_LOAD, R_A1, 5, R_T2, (int)offsetof(c64_gm_fast_cache, count)));
		rv_put(e, rv_i(RV_IMM, R_A2, 3, R_A1, C64_GM_FAST_CAP));
		uint32_t m7 = rv_edge(e, rv_b(0, R_A2, 0, 0));
		rv_addi(e, R_A1, R_A1, 1);
		rv_put(e, rv_s(RV_STORE, 1, R_T2, R_A1, (int)offsetof(c64_gm_fast_cache, count)));
		rv_shift_i(e, R_T2, R_A0, 3, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 0, R_T0, R_T2, 0);
		rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_T2, 0));
		rv_put(e, rv_s(RV_STORE, 3, rv_core[0], R_A1, 0));
		rv_put(e, rv_s(RV_STORE, 3, R_T2, rv_core[0], 0));
		rv_move(e, rv_core[0], 0);
		*done_out = rv_edge(e, rv_j(0, 0));
		rv_bind(e, m0, rv_offset(e));
		rv_bind(e, m1, rv_offset(e));
		rv_bind(e, m2, rv_offset(e));
		rv_bind(e, m3, rv_offset(e));
		rv_bind(e, m4, rv_offset(e));
		rv_bind(e, m5, rv_offset(e));
		rv_bind(e, m6, rv_offset(e));
		rv_bind(e, m7, rv_offset(e));
	}
}

static void rv_libc_thunk_prefix(rv_emitter *e, uint16_t kind) {
	bool inline_fast = rv_has(e, C64_DIRECT_VA) && !rv_has(e, C64_BIASED) &&
						!e->art->key.exact && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES);
	if ((kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST) ||
		(inline_fast && (kind == C64_LIBC_SINCOS || kind == C64_LIBC_SINCOSF))) {
		rv_libm_thunk_prefix(e, kind);
		return;
	}
	bool is_leaf_host = (kind & C64_THUNK_HOST_LEAF) != 0;
	bool is_full = !is_leaf_host && kind >= C64_THUNK_HOST_BASE;
	uint32_t skip = UINT32_MAX;
	uint32_t zero_ret = UINT32_MAX;
	uint32_t rvv_done = UINT32_MAX;
	bool inline_mem_kind = kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMMOVE ||
							kind == C64_LIBC_MEMSET || kind == C64_LIBC_BZERO ||
							kind == C64_LIBC_MEMCMP || kind == C64_LIBC_BCMP;
	bool inline_str_kind = kind == C64_LIBC_STRCMP || kind == C64_LIBC_STRNCMP ||
							kind == C64_LIBC_STRLEN || kind == C64_LIBC_STRCHR ||
							kind == C64_LIBC_MEMCHR;
	bool use_inline = inline_fast && (inline_str_kind || inline_mem_kind);
	if (kind == C64_LIBC_FREE) {
		zero_ret = rv_edge(e, rv_b(0, rv_core[0], 0, 0)); /* beqz x0, zero_ret */
	} else if (e->unit->libc_thunk_mops) {
		if (kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMMOVE || kind == C64_LIBC_MEMSET)
			zero_ret = rv_edge(e, rv_b(0, rv_core[2], 0, 0)); /* beqz x2, zero_ret */
	} else if (use_inline) {
		/* Inline fast path handles small lengths directly without jumping to guest glibc. */
	} else if (kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMPCPY || kind == C64_LIBC_MEMMOVE ||
				kind == C64_LIBC_BCOPY || kind == C64_LIBC_MEMSET || kind == C64_LIBC_MEMCMP ||
				kind == C64_LIBC_BCMP || kind == C64_LIBC_STRNCPY || kind == C64_LIBC_STPNCPY ||
				kind == C64_LIBC_STRNCAT || kind == C64_LIBC_MEMCPY_CHK ||
				kind == C64_LIBC_MEMPCPY_CHK || kind == C64_LIBC_MEMMOVE_CHK ||
				kind == C64_LIBC_MEMSET_CHK || kind == C64_LIBC_STRNCPY_CHK ||
				kind == C64_LIBC_STPNCPY_CHK || kind == C64_LIBC_STRNCAT_CHK) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[2], 32)); /* sltiu t0, x2, 32 */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (kind == C64_LIBC_BZERO || kind == C64_LIBC_EXPLICIT_BZERO_CHK) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[1], 32)); /* sltiu t0, x1, 32 */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (kind == C64_LIBC_WMEMCPY || kind == C64_LIBC_WMEMPCPY || kind == C64_LIBC_WMEMMOVE ||
				kind == C64_LIBC_WMEMSET || kind == C64_LIBC_WMEMCMP ||
				kind == C64_LIBC_WMEMCPY_CHK || kind == C64_LIBC_WMEMPCPY_CHK ||
				kind == C64_LIBC_WMEMMOVE_CHK || kind == C64_LIBC_WMEMSET_CHK) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[2], 8)); /* sltiu t0, x2, 8 (32B) */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (kind == C64_LIBC_WMEMCHR) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[2], 4)); /* sltiu t0, x2, 4 (16B) */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (kind == C64_LIBC_STRNCMP || kind == C64_LIBC_STRNCASECMP ||
				kind == C64_LIBC_MEMCHR || kind == C64_LIBC_MEMRCHR) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[2], 16)); /* sltiu t0, x2, 16 */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else if (kind == C64_LIBC_STRNLEN) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, rv_core[1], 16)); /* sltiu t0, x1, 16 */
		skip = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (use_inline)
		rv_emit_rvv_small_mem(e, kind, &rvv_done);
	else if (inline_fast && (kind == C64_LIBC_MALLOC || kind == C64_LIBC_OP_NEW ||
							kind == C64_LIBC_OP_NEW_NOTHROW || kind == C64_LIBC_FREE))
		rv_emit_gmalloc_fast(e, kind, &rvv_done);
	unsigned save[8], nsave = 0;
	save[nsave++] = R_RA;
	if (!rv_no_budget_count(e))
		save[nsave++] = R_T3;
	save[nsave++] = R_T4;
	save[nsave++] = R_T5;
	save[nsave++] = R_T6;
	save[nsave++] = R_A5;
	save[nsave++] = R_A6;
	if (!rv_a7_free(e))
		save[nsave++] = R_A7;
	for (unsigned i = 0; i < nsave; ++i)
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, save[i],
						(int)(offsetof(c64_native_frame, saved) + i * 8)));
	if (is_full) {
		/* Sync all guest core registers and mutation epoch for general/callback host thunks. */
		for (unsigned g = 0; g < 32; ++g)
			if (rv_core[g])
				rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[g], (int)g * 8));
		rv_addi(e, R_T0, R_T4, -1);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
	} else if (is_leaf_host) {
		/* Leaf host thunk: only sync AAPCS64 arg/xr GPRs x0..x8 and SP (callee-saved
			x19..x30 remain intact in RV64 s-registers / save[] across the C call). */
		for (unsigned g = 0; g <= 8u; ++g)
			if (rv_core[g])
				rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[g], (int)g * 8));
		if (rv_core[31])
			rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[31], 31 * 8));
	} else if (kind == C64_LIBC_MEMMEM || kind == C64_LIBC_MEMCPY_CHK ||
				kind == C64_LIBC_MEMPCPY_CHK || kind == C64_LIBC_MEMMOVE_CHK ||
				kind == C64_LIBC_MEMSET_CHK || kind == C64_LIBC_STRNCPY_CHK ||
				kind == C64_LIBC_STPNCPY_CHK || kind == C64_LIBC_STRNCAT_CHK ||
				kind == C64_LIBC_STRLCPY_CHK || kind == C64_LIBC_STRLCAT_CHK ||
				kind == C64_LIBC_WMEMCPY_CHK || kind == C64_LIBC_WMEMPCPY_CHK ||
				kind == C64_LIBC_WMEMMOVE_CHK || kind == C64_LIBC_WMEMSET_CHK) {
		rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[3], 3 * 8));
	}
	rv_move(e, R_A0, R_FRAME);
	rv_move(e, R_A1, rv_core[0]);
	rv_move(e, R_A2, rv_core[1]);
	rv_move(e, R_A3, rv_core[2]);
	rv_li(e, R_A4, kind);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, libc_thunk)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	for (unsigned i = 0; i < nsave; ++i)
		rv_put(e, rv_i(RV_LOAD, save[i], 3, R_FRAME,
						(int)(offsetof(c64_native_frame, saved) + i * 8)));
	if (is_full) {
		for (unsigned g = 0; g < 32; ++g)
			if (rv_core[g])
				rv_put(e, rv_i(RV_LOAD, rv_core[g], 3, R_T6, (int)g * 8));
		rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
		rv_addi(e, R_T4, R_T4, 1);
	}
	uint32_t grow_br = UINT32_MAX;
	if (kind == C64_LIBC_MALLOC || kind == C64_LIBC_FREE || kind == C64_LIBC_CALLOC ||
		kind == C64_LIBC_REALLOC || kind == C64_LIBC_REALLOCARRAY ||
		kind == C64_LIBC_OP_NEW || kind == C64_LIBC_OP_NEW_NOTHROW) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A0, 2)); /* sltiu t0, a0, 2 */
		grow_br = rv_edge(e, rv_b(0, R_T0, 0, 0)); /* beqz t0, grow_exit (a0 >= 2) */
	}
	uint32_t miss = rv_edge(e, rv_b(0, R_A0, 0, 0));
	if (is_leaf_host)
		rv_put(e, rv_i(RV_LOAD, rv_core[0], 3, R_T6, 0));
	else if (!is_full)
		rv_put(e, rv_i(RV_LOAD, rv_core[0], 3, R_FRAME, offsetof(c64_native_frame, thunk_ret)));
	if (rvv_done != UINT32_MAX)
		rv_bind(e, rvv_done, rv_offset(e));
	if (libc_thunk_writes_mem(kind))
		rv_addi(e, R_T4, R_T4, 1);
	if (zero_ret != UINT32_MAX)
		rv_bind(e, zero_ret, rv_offset(e));
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, -1);
	rv_move(e, R_A1, rv_core[30]);
	if (e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
		rv_li(e, R_A2, e->unit->entry.value);
		rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
	}
	rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0));
	if (grow_br != UINT32_MAX) {
		rv_bind(e, grow_br, rv_offset(e));
		rv_li(e, R_A1, e->unit->entry.value);
		rv_li(e, R_A2, e->unit->entry.value);
		rv_li(e, R_A0, C64_GMALLOC_GROW_EXIT);
		rv_chain_return(e);
	}
	if (skip != UINT32_MAX)
		rv_bind(e, skip, rv_offset(e));
	rv_bind(e, miss, rv_offset(e));
}

rv_emitter *rv_emitter_alloc(const c64_ir *u, c64_artifact *a, size_t *mark) {
	size_t nops = u->count ? (size_t)u->count : 1u;
	size_t nvals = u->values ? (size_t)u->values : 1u;
	size_t dyn_bytes = 0;
	/* Order by decreasing alignment (8 -> 4 -> 2 -> 1) so every slice is naturally aligned. */
	size_t off_vec_cold = 0;
	if (u->vector_prefix) {
		off_vec_cold = dyn_bytes;
		dyn_bytes = (dyn_bytes + (size_t)C64_BLOCK_INSNS * sizeof(*((rv_emitter *)0)->vec_cold) + 7u) &
					~(size_t)7u;
	}
	size_t off_patterns = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(struct rv_pattern) + 7u) & ~(size_t)7u;
	size_t off_sel_fold = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(struct rv_sel_fold) + 7u) & ~(size_t)7u;
	size_t off_addr_base = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(c64_value) + 7u) & ~(size_t)7u;
	size_t off_side_flag = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int32_t) + 7u) & ~(size_t)7u;
	size_t off_ccmp_flag = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int32_t) + 7u) & ~(size_t)7u;
	size_t off_last = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(uint32_t) + 7u) & ~(size_t)7u;
	size_t off_uses = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(uint32_t) + 7u) & ~(size_t)7u;
	size_t off_locations = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(int) + 7u) & ~(size_t)7u;
	size_t off_upper = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(c64_upper) + 7u) & ~(size_t)7u;
	size_t off_exits = 0;
	if (!(a->key.flags & C64_CHAIN)) {
		off_exits = dyn_bytes;
		dyn_bytes += C64_RELOCS * sizeof(uint32_t);
	}
	size_t off_disp = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int16_t) + 1u) & ~(size_t)1u;
	size_t off_fz_end = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	size_t off_dc_end = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	size_t off_ddst = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	size_t off_fmode = dyn_bytes;
	dyn_bytes += nops * sizeof(uint8_t);
	size_t off_op_bools = dyn_bytes;
	dyn_bytes += nops * 6u * sizeof(bool);
	size_t off_val_bools = dyn_bytes;
	dyn_bytes += nvals * 5u * sizeof(bool);
	size_t off_inst = 0;
	if (a->key.exact) {
		off_inst = dyn_bytes;
		dyn_bytes += C64_CODE_WORDS * sizeof(uint8_t);
	}
	size_t ep_aligned = (sizeof(rv_emitter) + 7u) & ~(size_t)7u;
	uint8_t *ebuf = c64_host_scratch_push(ep_aligned + dyn_bytes, mark);
	if (!ebuf)
		return nullptr;
	rv_emitter *ep = (rv_emitter *)(void *)ebuf;
	memset(ep, 0, offsetof(rv_emitter, fault_zext_ops));
	uint8_t *dyn = ebuf + ep_aligned;
	memset(dyn, 0, dyn_bytes);
	ep->art = a;
	ep->unit = u;
	ep->chain = (a->key.flags & C64_CHAIN) != 0;
	ep->vec_cold = u->vector_prefix ? (struct rv_vec_cold *)(void *)(dyn + off_vec_cold) : nullptr;
	ep->patterns = (struct rv_pattern *)(void *)(dyn + off_patterns);
	ep->sel_fold = (struct rv_sel_fold *)(void *)(dyn + off_sel_fold);
	ep->address_base = (c64_value *)(void *)(dyn + off_addr_base);
	ep->side_flag = (int32_t *)(void *)(dyn + off_side_flag);
	ep->ccmp_flag = (int32_t *)(void *)(dyn + off_ccmp_flag);
	ep->last = (uint32_t *)(void *)(dyn + off_last);
	ep->uses = (uint32_t *)(void *)(dyn + off_uses);
	ep->locations = (int *)(void *)(dyn + off_locations);
	ep->upper = (c64_upper *)(void *)(dyn + off_upper);
	ep->exits = ep->chain ? nullptr : (uint32_t *)(void *)(dyn + off_exits);
	ep->displacement = (int16_t *)(void *)(dyn + off_disp);
	ep->fault_zext_end = (uint16_t *)(void *)(dyn + off_fz_end);
	ep->dead_const_end = (uint16_t *)(void *)(dyn + off_dc_end);
	ep->diamond_dst = (uint16_t *)(void *)(dyn + off_ddst);
	ep->flag_mode = dyn + off_fmode;
	bool *ob = (bool *)(void *)(dyn + off_op_bools);
	ep->dead_write = ob;
	ep->word_store = ob + nops;
	ep->aligned = ob + 2u * nops;
	ep->signed_load = ob + 3u * nops;
	ep->dead_flags = ob + 4u * nops;
	ep->guarded = ob + 5u * nops;
	bool *vb = (bool *)(void *)(dyn + off_val_bools);
	ep->canonical_import = vb;
	ep->low_only = vb + nvals;
	ep->omit = vb + 2u * nvals;
	ep->checked_val = vb + 3u * nvals;
	ep->preloaded_import = vb + 4u * nvals;
	ep->instrumentation = a->key.exact ? (dyn + off_inst) : nullptr;
	if (u->vector_prefix)
		memset(ep->simd_flag, 0, u->instructions * sizeof(ep->simd_flag[0]));
	return ep;
}

void rv_emitter_free(rv_emitter *e, size_t mark) {
	c64_host_scratch_pop(e, mark);
}

static c64_status rv_lower_impl(c64_ir *u_mut, const c64_ir *u, c64_artifact *a, bool seal,
								bool verify) {
	if (u && u->count > RV_VALUES)
		return C64_ERR_CAPACITY;
#if defined(C64_VERIFY_IR) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	verify = true;
#endif
	if (!u || !a || (verify && c64_ir_verify(u) != C64_VERIFY_OK) || u->values > RV_VALUES ||
		u->instructions != a->key.count || u->entry.value != a->key.pc.value)
		return C64_ERR_FORMAT;
	for (uint32_t i = 0; i < u->instructions; ++i)
		if (u->origins[i].word != a->key.source[i])
			return C64_ERR_FORMAT;
	a->link_count = a->word_count = a->reloc_count = a->deopt_count = 0;
	a->deferred_edges = 0;
	a->cold_offset = 0;
	a->kills_entry_flags = false;
	a->is_baseline = false;
	size_t emark = 0;
	rv_emitter *ep = rv_emitter_alloc(u, a, &emark);
	if (!ep)
		return C64_ERR_NOMEM;
	for (unsigned i = 0; i < 32; ++i)
		a->host[i] = 0;
	if (ep->chain)
		rv_capsule_plan(ep, u);
	c64_ir_upper_bits(u, ep->upper);
	if (ep->chain && u_mut)
		machine_views(u_mut, ep->upper);
	rv_allocate(ep, u);
	c64_status res = ep->status;
	if (res != C64_OK) {
		c64_host_scratch_pop(ep, emark);
		return res;
	}
	if (ep->chain) {
		if (u->libc_thunk) {
			uint32_t got_pfail = UINT32_MAX, got_vfail = UINT32_MAX;
			if (u->plt_got_guarded && u->plt_got_addr && !(u->plt_got_addr & 7u) &&
				u->plt_target && rv_has(ep, C64_DIRECT_VA) &&
				u->plt_got_addr + 8u <= rv_aperture(ep)) {
				rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
				rv_li(ep, R_T1, u->plt_got_addr >> 12);
				rv_alu(ep, R_T0, 0, R_T0, R_T1, 0);
				rv_put(ep, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
				rv_put(ep, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ));
				got_pfail = rv_edge(ep, rv_b(0, R_T0, 0, 0));
				rv_li(ep, R_T1, u->plt_got_addr);
				if (rv_has(ep, C64_BIASED)) {
					rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(ep, R_T1, 0, R_T1, R_T0, 0);
				}
				rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
				rv_li(ep, R_T1, u->plt_target);
				got_vfail = rv_edge(ep, rv_b(1, R_T0, R_T1, 0));
			}
			rv_libc_thunk_prefix(ep, u->libc_thunk);
			if (got_pfail != UINT32_MAX) {
				rv_bind(ep, got_pfail, rv_offset(ep));
				rv_bind(ep, got_vfail, rv_offset(ep));
			}
		}
		rv_capsule_transfer(ep, true);
		rv_select(ep, u);
		if (a->key.exact && ep->status == C64_OK)
			rv_measure(ep);
		for (uint32_t i = 0; i < a->reloc_count && ep->status == C64_OK; ++i) {
			c64_reloc r = a->relocs[i];
			int64_t delta = (int64_t)r.target - r.offset;
			if (r.kind == C64_RELOC_BRANCH && (delta < -4096 || delta > 4094))
				ep->status = C64_ERR_CAPACITY;
		}
		res = ep->status == C64_OK && seal ? c64_artifact_seal(a) : ep->status;
		c64_host_scratch_pop(ep, emark);
		return res;
	}
	rv_addi(ep, R_SP, R_SP, -(int)ep->frame_bytes);
	saved_registers(ep, false);
	rv_move(ep, R_FRAME, R_A0);
	rv_move(ep, R_LIMIT, R_A1);
	rv_put(ep, rv_i(RV_LOAD, R_CTX, 3, R_FRAME, offsetof(c64_native_frame, ctx)));
	rv_select(ep, u);
	for (uint32_t i = 0; i < ep->exit_count; ++i)
		rv_bind(ep, ep->exits[i], rv_offset(ep));
	saved_registers(ep, true);
	rv_addi(ep, R_SP, R_SP, (int)ep->frame_bytes);
	rv_put(ep, rv_i(RV_JALR, 0, 0, R_RA, 0));
	res = ep->status == C64_OK && seal ? c64_artifact_seal(a) : ep->status;
	c64_host_scratch_pop(ep, emark);
	return res;
}

c64_status rv_lower(const c64_ir *u, c64_artifact *a, bool seal) {
	if (u && u->count > RV_VALUES)
		return C64_ERR_CAPACITY;
	if (!u || !a || !(a->key.flags & C64_CHAIN))
		return rv_lower_impl(nullptr, u, a, seal, true);
	c64_ir machine = *u;
	size_t omark = 0;
	c64_ir_op *ops = c64_host_scratch_push(u->count * sizeof(*ops), &omark);
	if (!ops)
		return C64_ERR_NOMEM;
	machine.ops = memcpy(ops, u->ops, u->count * sizeof(*ops));
	c64_status st = rv_lower_impl(&machine, &machine, a, seal, true);
	c64_host_scratch_pop(ops, omark);
	return st;
}

c64_status rv_lower_inplace(c64_ir *u, c64_artifact *a, bool seal) {
	return rv_lower_impl(u, u, a, seal, false);
}

c64_status rv_compile(const c64_ir *u, c64_artifact *a) {
	if (c64_ir_verify(u) != C64_VERIFY_OK)
		return C64_ERR_FORMAT;
	return rv_lower(u, a, true);
}
