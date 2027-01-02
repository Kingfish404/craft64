#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"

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
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, fast_fp ? 0x3a7 : 0x387));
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

/* Resolve a single-page guest pointer gptr into host_out, validating either Direct-VA
	permissions[] or per-thread High-VA hi_tlb. Clobbers R_T0..R_T2, R_A3; preserves R_A2, R_A4. */
static void emit_resolve_mem_ptr(rv_emitter *e, unsigned gptr, unsigned host_out, bool write,
								bool allow_hi_tlb, uint32_t *fail, unsigned *nfail) {
	rv_shift_i(e, R_T0, gptr, rv_aperture_bits(e), C64_SHIFT_LSR);
	uint32_t hi_br = UINT32_MAX;
	if (allow_hi_tlb)
		hi_br = rv_edge(e, rv_b(1, R_T0, 0, 0));
	else
		fail[(*nfail)++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
	rv_shift_i(e, R_T0, gptr, 12, C64_SHIFT_LSR);
	rv_alu(e, R_T0, 0, R_A3, R_T0, 0);
	rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T0, 0));
	if (write) {
		rv_addi(e, R_T1, R_T1, -(int)(C64_PERM_READ | C64_PERM_WRITE));
		fail[(*nfail)++] = rv_edge(e, rv_b(1, R_T1, 0, 0)); /* RW, !EXEC, !aliased, !may_bus */
	} else {
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, C64_PERM_READ));
		fail[(*nfail)++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
	}
	if (rv_has(e, C64_BIASED)) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		rv_alu(e, host_out, 0, gptr, R_T0, 0);
	} else {
		rv_move(e, host_out, gptr);
	}
	if (allow_hi_tlb) {
		uint32_t done = rv_edge(e, rv_j(0, 0));
		rv_bind(e, hi_br, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
		fail[(*nfail)++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_shift_i(e, R_T1, gptr, 12, C64_SHIFT_LSR);
		rv_shift_i(e, R_T2, R_T1, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
		rv_shift_i(e, R_T2, R_T2, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T0, R_T2, 0);
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T0, offsetof(c64_hi_tlb_entry, tag)));
		rv_shift_i(e, R_A3, R_T1, C64_HI_TAG_SHIFT, C64_SHIFT_LSL);
		rv_alu(e, R_T2, 4, R_T2, R_A3, 0);
		rv_shift_i(e, R_A3, R_T2, C64_HI_TAG_SHIFT, C64_SHIFT_LSR);
		fail[(*nfail)++] = rv_edge(e, rv_b(1, R_A3, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, write ? C64_HI_FAST_WRITE : C64_HI_READ));
		fail[(*nfail)++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T0, offsetof(c64_hi_tlb_entry, host)));
		rv_alu(e, host_out, 0, R_T2, gptr, 0);
		rv_bind(e, done, rv_offset(e));
	}
}

static void rv_emit_rvv_small_mem(rv_emitter *e, uint16_t kind, uint32_t *fast_done) {
	/* Inline RVV e8/m8 fast path for single-page Direct-VA and High-VA (hi_tlb)
		memcpy/memmove/memset/bzero/memcmp and single-page strcmp/strncmp/strlen/strchr/memchr. */
	bool allow_hi_tlb = !e->art->key.exact;
	if (kind == C64_LIBC_STRCMP || kind == C64_LIBC_STRNCMP || kind == C64_LIBC_STRLEN) {
		bool is_strncmp = kind == C64_LIBC_STRNCMP;
		bool is_strcmp = kind == C64_LIBC_STRCMP || is_strncmp;
		uint32_t fail[16];
		unsigned nfail = 0;
		uint32_t zero_n = UINT32_MAX;
		if (is_strncmp)
			zero_n = rv_edge(e, rv_b(0, rv_core[2], 0, 0)); /* beqz x2, zero_n */
		rv_put(e, rv_u(RV_LUI, R_A2, 1)); /* a2 = 4096 */
		rv_addi(e, R_T2, R_A2, -1);       /* t2 = 4095 */
		if (is_strcmp) {
			rv_alu(e, R_T0, 7, rv_core[0], R_T2, 0); /* x0 & 4095 */
			rv_alu(e, R_T1, 7, rv_core[1], R_T2, 0); /* x1 & 4095 */
			if (rv_has(e, C64_ZBB)) {
				rv_put(e, rv_scalar(RV_MAXU, R_T0, R_T0, R_T1));
			} else {
				uint32_t keep_t0 = rv_edge(e, rv_b(7, R_T0, R_T1, 0));
				rv_move(e, R_T0, R_T1);
				rv_bind(e, keep_t0, rv_offset(e));
			}
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32); /* a2 = 4096 - max(x0 & 4095, x1 & 4095) */
			if (is_strncmp) {
				rv_move(e, R_A4, 0);
				uint32_t page_lim = rv_edge(e, rv_b(6, R_A2, rv_core[2], 0));
				rv_move(e, R_A2, rv_core[2]);
				rv_addi(e, R_A4, 0, 1);
				rv_bind(e, page_lim, rv_offset(e));
			}
			emit_resolve_mem_ptr(e, rv_core[0], R_A0, false, allow_hi_tlb, fail, &nfail);
			emit_resolve_mem_ptr(e, rv_core[1], R_A1, false, allow_hi_tlb, fail, &nfail);
		} else {
			rv_alu(e, R_T0, 7, rv_core[0], R_T2, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32); /* a2 = 4096 - (x0 & 4095) */
			emit_resolve_mem_ptr(e, rv_core[0], R_A0, false, allow_hi_tlb, fail, &nfail);
		}
		if (!rv_has(e, C64_RVV)) {
			if (is_strcmp) {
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
					fail[nfail++] = rv_edge(e, rv_b(0, R_A4, 0, 0));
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
		uint32_t vset_e8m1 = (0xc0u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		uint32_t vset_e8m4 = (0xc2u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		if (is_strcmp) {
			/* Low-latency e8/m1 first probe covers short strings (<= VLEN/8 bytes)
				in one vector uOp before stepping up to e8/m4 for long strings. */
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 1, R_A1));
			rv_put(e, rv_vop(25, VV, 8, 0, 1));      /* vmsne.vv v8, v0, v1 */
			rv_put(e, rv_vop(24, VI, 9, 0, 0));      /* vmseq.vi v9, v0, 0 */
			rv_put(e, rv_vop(26, MVV, 8, 8, 9));     /* vmor.mm v8, v8, v9 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found0 = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T0, 0);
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
				fail[nfail++] = rv_edge(e, rv_b(0, R_A4, 0, 0));
				rv_bind(e, zero_n, rv_offset(e));
				rv_move(e, rv_core[0], 0);
				eq_done = rv_edge(e, rv_j(0, 0));
			} else {
				fail[nfail++] = rv_edge(e, rv_j(0, 0));
			}
			rv_bind(e, found0, rv_offset(e));
			rv_bind(e, found, rv_offset(e));
			rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
			rv_alu(e, R_A1, 0, R_A1, R_T1, 0);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_A1, 0));
			rv_alu(e, rv_core[0], 0, R_T0, R_T1, 32);
			if (is_strncmp)
				rv_bind(e, eq_done, rv_offset(e));
		} else {
			rv_move(e, R_A1, R_A0);
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vop(24, VI, 8, 0, 0));      /* vmseq.vi v8, v0, 0 */
			rv_put(e, rv_vop(16, MVV, R_T1, 8, 17)); /* vfirst.m t1, v8 */
			uint32_t found0 = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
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
			rv_alu(e, rv_core[0], 0, R_A0, R_A1, 32);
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
		uint32_t fail[16];
		unsigned nfail = 0;
		uint32_t zero_n = UINT32_MAX;
		rv_put(e, rv_u(RV_LUI, R_A4, 1)); /* a4 = 4096 */
		rv_addi(e, R_T2, R_A4, -1);       /* t2 = 4095 */
		if (is_memchr) {
			zero_n = rv_edge(e, rv_b(0, rv_core[2], 0, 0)); /* beqz x2, zero_n */
			fail[nfail++] = rv_edge(e, rv_b(6, R_A4, rv_core[2], 0)); /* bltu 4096, n, fail */
		}
		rv_alu(e, R_T0, 7, rv_core[0], R_T2, 0); /* x0 & 4095 */
		if (is_memchr) {
			rv_alu(e, R_T0, 0, R_T0, rv_core[2], 0);
			fail[nfail++] = rv_edge(e, rv_b(6, R_A4, R_T0, 0)); /* bltu 4096, (x0&4095)+n, fail */
			rv_move(e, R_A2, rv_core[2]);
		} else {
			rv_alu(e, R_A2, 0, R_A4, R_T0, 32); /* a2 = 4096 - (x0 & 4095) */
		}
		emit_resolve_mem_ptr(e, rv_core[0], R_A0, false, allow_hi_tlb, fail, &nfail);
		rv_move(e, R_A1, R_A0); /* save original host base for guest offset calculation */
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
			rv_alu(e, R_A0, 0, R_A0, R_A1, 32);
			rv_alu(e, rv_core[0], 0, rv_core[0], R_A0, 0);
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
				rv_alu(e, R_A0, 0, R_A0, R_A1, 32);
				rv_alu(e, rv_core[0], 0, rv_core[0], R_A0, 0);
				rv_bind(e, done_null, rv_offset(e));
			} else {
				rv_bind(e, zero_n, rv_offset(e));
				rv_move(e, rv_core[0], 0);
				uint32_t done_null = rv_edge(e, rv_j(0, 0));
				rv_bind(e, found, rv_offset(e));
				rv_alu(e, R_A0, 0, R_A0, R_T1, 0);
				rv_alu(e, R_A0, 0, R_A0, R_A1, 32);
				rv_alu(e, rv_core[0], 0, rv_core[0], R_A0, 0);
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
	uint32_t fail[16];
	unsigned nfail = 0;
	uint32_t zero_n = rv_edge(e, rv_b(0, nreg, 0, 0)); /* beqz n, zero_n */
	rv_put(e, rv_u(RV_LUI, R_A4, 1)); /* a4 = 4096 */
	rv_addi(e, R_T2, R_A4, -1);       /* t2 = 4095 */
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
	/* Single-page check for x0 (and x1 when two_src): (ptr & 4095) + n <= 4096. */
	rv_alu(e, R_T0, 7, rv_core[0], R_T2, 0);
	rv_alu(e, R_T0, 0, R_T0, nreg, 0);
	fail[nfail++] = rv_edge(e, rv_b(6, R_A4, R_T0, 0));
	if (two_src) {
		rv_alu(e, R_T0, 7, rv_core[1], R_T2, 0);
		rv_alu(e, R_T0, 0, R_T0, nreg, 0);
		fail[nfail++] = rv_edge(e, rv_b(6, R_A4, R_T0, 0));
	}
	rv_move(e, R_A2, nreg); /* a2 = remaining n (preserved by emit_resolve_mem_ptr) */
	emit_resolve_mem_ptr(e, rv_core[0], R_A0, !is_cmp, allow_hi_tlb, fail, &nfail);
	if (two_src)
		emit_resolve_mem_ptr(e, rv_core[1], R_A1, false, allow_hi_tlb, fail, &nfail);
	if (!rv_has(e, C64_RVV)) {
		if (is_cpy) {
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
		uint32_t vset_e8m8 = (0xc3u << 20) | (R_A2 << 15) | (7u << 12) | (R_T0 << 7) | RV_VECTOR;
		if (is_cpy) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 17)); /* sltiu t0, a2, 17 (n <= 16) */
			uint32_t big = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A1));
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			uint32_t small_done = rv_edge(e, rv_j(0, 0));
			rv_bind(e, big, rv_offset(e));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m8);
			rv_put(e, rv_vmem(false, 1, 0, R_A1));
			rv_put(e, rv_vmem(true, 1, 0, R_A0));
			rv_alu(e, R_A1, 0, R_A1, R_T0, 0);
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
			rv_alu(e, R_A2, 0, R_A2, R_T0, 32);
			rv_bind(e, rv_edge(e, rv_b(1, R_A2, 0, 0)), loop);
			rv_bind(e, small_done, rv_offset(e));
		} else if (is_cmp) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A2, 17));
			uint32_t big = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_put(e, vset_e8m1);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 8, R_A1));
			rv_put(e, rv_vop(25, VV, 16, 0, 8));
			rv_put(e, rv_vop(16, MVV, R_T1, 16, 17));
			uint32_t sdiff = rv_edge(e, rv_b(5, R_T1, 0, 0));
			rv_move(e, rv_core[0], 0);
			uint32_t scmp_eq = rv_edge(e, rv_j(0, 0));
			rv_bind(e, big, rv_offset(e));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m8);
			rv_put(e, rv_vmem(false, 1, 0, R_A0));
			rv_put(e, rv_vmem(false, 1, 8, R_A1));
			rv_put(e, rv_vop(25, VV, 16, 0, 8));      /* vmsne.vv v16, v0, v8 */
			rv_put(e, rv_vop(16, MVV, R_T1, 16, 17)); /* vfirst.m t1, v16 */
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
			/* Hoist vmv.v.x before the e8/m8 store loop: initial vl >= all subsequent tail vls. */
			rv_put(e, vset_e8m8);
			rv_put(e, rv_vop(23, VX, 0, 0, fill_reg)); /* vmv.v.x v0, c */
			uint32_t store_entry = rv_edge(e, rv_j(0, 0));
			uint32_t loop = rv_offset(e);
			rv_put(e, vset_e8m8);
			rv_bind(e, store_entry, rv_offset(e));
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

void rv_libc_thunk_prefix(rv_emitter *e, uint16_t kind) {
	bool inline_mem = rv_has(e, C64_DIRECT_VA) && !e->art->key.exact &&
					rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES);
	bool inline_unbiased = inline_mem && !rv_has(e, C64_BIASED);
	if ((kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST) ||
		(inline_unbiased && (kind == C64_LIBC_SINCOS || kind == C64_LIBC_SINCOSF))) {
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
	bool use_inline = inline_mem && (inline_str_kind || inline_mem_kind);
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
	else if (inline_unbiased && (kind == C64_LIBC_MALLOC || kind == C64_LIBC_OP_NEW ||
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
