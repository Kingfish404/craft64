#include "compile/backend/rv64/emitter.h"

#include "core/base/arena.h"
#include <string.h>
#include "core/abi/jit_layout.h"

/* t0 (x5) is the alternate link register throughout these leaf stubs.
	Neither the guest's x30 nor the pending native return in ra changes. */
static void stub_return(rv_emitter *e) {
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
}

/* Open/async calls already missed way zero. Bounded calls also enter
	here with its tag in t2 when the remaining budget may be too small.
	Leave a0/a1/a2 intact for PIC refill and RET. */
static void probe_set(rv_emitter *e, bool bounded) {
	uint32_t hit[RV_CHAIN_WAYS];
	if (bounded)
		hit[0] = rv_edge(e, rv_b(0, R_T2, R_A1, 0));
	for (unsigned w = 1; w < RV_CHAIN_WAYS; ++w) {
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, (int)(w * sizeof(c64_chain_entry))));
		hit[w] = rv_edge(e, rv_b(0, R_T2, R_A1, 0));
	}
	rv_move(e, R_T2, 0);
	stub_return(e);
	uint32_t found = rv_offset(e);
	uint32_t check = 0;
	if (bounded) {
		rv_bind(e, hit[0], found);
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
		rv_put(e, rv_i(RV_IMM, R_A4, 3, R_T3, C64_BLOCK_INSNS));
		check = rv_edge(e, rv_b(1, R_A4, 0, 0));
		stub_return(e);
	}
	for (unsigned w = 1; w < RV_CHAIN_WAYS; ++w) {
		int off = (int)(w * sizeof(c64_chain_entry));
		rv_bind(e, hit[w], rv_offset(e));
		if (!bounded) {
			/* Promote matched way w into way 0 (and swap parallel meta) so hot
				indirect targets hit way 0 inline without re-entering this stub. */
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, off + (int)offsetof(c64_chain_entry, entry)));
			uint32_t skip = rv_edge(e, rv_b(0, R_T2, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_T1, offsetof(c64_chain_entry, pc)));
			rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_T1, offsetof(c64_chain_entry, entry)));
			rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A1, offsetof(c64_chain_entry, pc)));
			rv_put(e, rv_s(RV_STORE, 3, R_T1, R_T2, offsetof(c64_chain_entry, entry)));
			rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A3, off + (int)offsetof(c64_chain_entry, pc)));
			rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A4, off + (int)offsetof(c64_chain_entry, entry)));
			rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, table)));
			rv_alu(e, R_A3, 0, R_T1, R_A4, 32);
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSR);
			rv_alu(e, R_A4, 0, R_A4, R_A3, 0);
			rv_li(e, R_A3, RV_CHAIN_TABLE_BYTES);
			rv_alu(e, R_A4, 0, R_A4, R_A3, 0);
			rv_put(e, rv_i(RV_LOAD, R_A3, 5, R_A4, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 5, R_A4, (int)(w * sizeof(c64_chain_meta))));
			rv_put(e, rv_s(RV_STORE, 1, R_A4, R_T2, 0));
			rv_put(e, rv_s(RV_STORE, 1, R_A4, R_A3, (int)(w * sizeof(c64_chain_meta))));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
			rv_bind(e, skip, rv_offset(e));
			stub_return(e);
		} else {
			rv_addi(e, R_T1, R_T1, off);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), found);
		}
	}
	if (bounded)
		rv_bind(e, check, rv_offset(e)); /* Fall through to the common short slice check. */
}

/* a0 is the engine-private PIC, a1 the validated tag and t2 the RX target.
	Log the first fill once. Overflow selects the full PIC walk at invalidation. */
static void refill_pic(rv_emitter *e) {
	rv_addi(e, R_A3, 0, 1);
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_A0, 16));
	uint32_t occupied = rv_edge(e, rv_b(1, R_T1, R_A3, 0));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
	uint32_t no_jit = rv_edge(e, rv_b(0, R_T1, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_T1, offsetof(c64_jit_hot, pic_log_len)));
	rv_li(e, R_A4, C64_PIC_LOG_CAP);
	rv_alu(e, R_A4, 3, R_A2, R_A4, 0);
	uint32_t full = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_T1, offsetof(c64_jit_hot, pic_log)));
	uint32_t missing = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_shift_i(e, R_A3, R_A2, 3, C64_SHIFT_LSL);
	rv_alu(e, R_A4, 0, R_A4, R_A3, 0);
	rv_put(e, rv_s(RV_STORE, 3, R_A4, R_A0, 0));
	rv_addi(e, R_A2, R_A2, 1);
	uint32_t logged = rv_edge(e, rv_j(0, 0));
	rv_bind(e, full, rv_offset(e));
	rv_bind(e, missing, rv_offset(e));
	rv_li(e, R_A2, C64_PIC_LOG_CAP + 1);
	rv_bind(e, logged, rv_offset(e));
	rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A2, offsetof(c64_jit_hot, pic_log_len)));
	uint32_t first = rv_offset(e);
	rv_bind(e, no_jit, first);
	rv_put(e, rv_s(RV_STORE, 3, R_A0, 0, 16));
	rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T2, 8));
	rv_put(e, rv_s(RV_STORE, 3, R_A0, R_A1, 16));
	stub_return(e);
	rv_bind(e, occupied, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_A0, 32));
	uint32_t empty = rv_edge(e, rv_b(0, R_T1, R_A3, 0));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_A0, 0));
	rv_addi(e, R_T1, R_T1, 1);
	rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T1, 0));
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, 1));
	rv_bind(e, rv_edge(e, rv_b(0, R_T1, 0, 0)), first);
	rv_bind(e, empty, rv_offset(e));
	rv_put(e, rv_s(RV_STORE, 3, R_A0, 0, 32));
	rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T2, 24));
	rv_put(e, rv_s(RV_STORE, 3, R_A0, R_A1, 32));
	stub_return(e);
}

/* Keep the youngest half on overflow. The oldest retained landing pad
	must pop ras_exit, just like the very first call in a fresh trampoline. */
static void compact_shadow(rv_emitter *e) {
	enum { half = 16 * RV_SHADOW_DEPTH / 2 };
	static_assert(half == 1024);
	rv_addi(e, R_T1, R_SP, half - 16);
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
	rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A3, half));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_T1, 8));
	rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A3, half + 8));
	uint32_t copy = rv_offset(e);
	rv_addi(e, R_T1, R_T1, -16);
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_T1, 0));
	rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A3, half));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_T1, 8));
	rv_put(e, rv_s(RV_STORE, 3, R_T1, R_A3, half + 8));
	rv_bind(e, rv_edge(e, rv_b(1, R_T1, R_SP, 0)), copy);
	rv_addi(e, R_SP, R_SP, half);
	stub_return(e);
}

/* Leaf flag materializer: resolves deferred flag_kind/flag_left/flag_right into
	ctx->nzcv and sets flag_kind = RV_FLAGS_PACKED.
	Preserves all registers except t0 (return address). */
static void resolve_flags(rv_emitter *e) {
	rv_addi(e, R_SP, R_SP, -48);
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_T1, 0));
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_T2, 8));
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_A2, 16));
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_A3, 24));
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_A4, 32));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
	rv_addi(e, R_A4, R_T1, -RV_FLAGS_PACKED);
	uint32_t already = rv_edge(e, rv_b(0, R_A4, 0, 0));
	uint32_t sub_w = rv_edge(e, rv_b(5, R_T1, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
	rv_addi(e, R_A4, R_T1, -RV_FLAGS_SUB_X);
	uint32_t sub_x = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_addi(e, R_A4, R_T1, -RV_FLAGS_ADD_X);
	uint32_t add_x = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_addi(e, R_A4, R_T1, -RV_FLAGS_ADD_W);
	uint32_t add_w = rv_edge(e, rv_b(0, R_A4, 0, 0));
	/* RV_FLAGS_LOGIC_W or RV_FLAGS_LOGIC_X: N/Z from flag_left, C=V=0. */
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
	rv_addi(e, R_A4, R_T1, -RV_FLAGS_LOGIC_W);
	uint32_t logic_x = rv_edge(e, rv_b(1, R_A4, 0, 0));
	rv_put(e, rv_i(RV_IMMW, R_A2, 0, R_A2, 0));
	rv_bind(e, logic_x, rv_offset(e));
	rv_shift_i(e, R_A3, R_A2, 63, C64_SHIFT_LSR);
	rv_shift_i(e, R_A3, R_A3, 31, C64_SHIFT_LSL);
	rv_put(e, rv_i(RV_IMM, R_A4, 3, R_A2, 1));
	rv_shift_i(e, R_A4, R_A4, 30, C64_SHIFT_LSL);
	rv_alu(e, R_A3, 6, R_A3, R_A4, 0);
	uint32_t store_logic = rv_edge(e, rv_j(0, 0));
	/* SUB_W: flag_kind >= 0 holds zext32(a), flag_right holds zext32(b). */
	rv_bind(e, sub_w, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T2, 32, C64_SHIFT_LSR);
	rv_put(e, rv_r(RV_OPW, R_A2, 0, R_T1, R_T2, 32));
	rv_alu(e, R_A4, 3, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_IMM, R_A4, 4, R_A4, 1));
	rv_alu(e, R_A3, 4, R_T1, R_T2, 0);
	rv_alu(e, R_T1, 4, R_T1, R_A2, 0);
	rv_alu(e, R_A3, 7, R_A3, R_T1, 0);
	rv_shift_i(e, R_A3, R_A3, 31, C64_SHIFT_LSR);
	rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A3, 1));
	rv_shift_i(e, R_A3, R_A3, 28, C64_SHIFT_LSL);
	uint32_t done_sub_w = rv_edge(e, rv_j(0, 0));
	/* SUB_X */
	rv_bind(e, sub_x, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
	rv_alu(e, R_A2, 0, R_T1, R_T2, 32);
	rv_alu(e, R_A4, 3, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_IMM, R_A4, 4, R_A4, 1));
	rv_alu(e, R_A3, 4, R_T1, R_T2, 0);
	rv_alu(e, R_T1, 4, R_T1, R_A2, 0);
	rv_alu(e, R_A3, 7, R_A3, R_T1, 0);
	rv_shift_i(e, R_A3, R_A3, 63, C64_SHIFT_LSR);
	rv_shift_i(e, R_A3, R_A3, 28, C64_SHIFT_LSL);
	uint32_t done_sub_x = rv_edge(e, rv_j(0, 0));
	/* ADD_W */
	rv_bind(e, add_w, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T1, R_T1, 32, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, 32, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T2, 32, C64_SHIFT_LSR);
	rv_alu(e, R_A2, 0, R_T1, R_T2, 0);
	rv_shift_i(e, R_A4, R_A2, 32, C64_SHIFT_LSR);
	rv_put(e, rv_i(RV_IMMW, R_A2, 0, R_A2, 0));
	rv_alu(e, R_A3, 4, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_IMM, R_A3, 4, R_A3, -1));
	rv_alu(e, R_T1, 4, R_T1, R_A2, 0);
	rv_alu(e, R_A3, 7, R_A3, R_T1, 0);
	rv_shift_i(e, R_A3, R_A3, 31, C64_SHIFT_LSR);
	rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A3, 1));
	rv_shift_i(e, R_A3, R_A3, 28, C64_SHIFT_LSL);
	uint32_t done_add_w = rv_edge(e, rv_j(0, 0));
	/* ADD_X */
	rv_bind(e, add_x, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
	rv_alu(e, R_A2, 0, R_T1, R_T2, 0);
	rv_alu(e, R_A4, 3, R_A2, R_T1, 0);
	rv_alu(e, R_A3, 4, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_IMM, R_A3, 4, R_A3, -1));
	rv_alu(e, R_T1, 4, R_T1, R_A2, 0);
	rv_alu(e, R_A3, 7, R_A3, R_T1, 0);
	rv_shift_i(e, R_A3, R_A3, 63, C64_SHIFT_LSR);
	rv_shift_i(e, R_A3, R_A3, 28, C64_SHIFT_LSL);
	/* Combine N, Z, C (a4) with V<<28 (a3) from sign-extended result in a2. */
	uint32_t finish = rv_offset(e);
	rv_bind(e, done_sub_w, finish);
	rv_bind(e, done_sub_x, finish);
	rv_bind(e, done_add_w, finish);
	rv_shift_i(e, R_A4, R_A4, 29, C64_SHIFT_LSL);
	rv_alu(e, R_A3, 6, R_A3, R_A4, 0);
	rv_shift_i(e, R_A4, R_A2, 63, C64_SHIFT_LSR);
	rv_shift_i(e, R_A4, R_A4, 31, C64_SHIFT_LSL);
	rv_alu(e, R_A3, 6, R_A3, R_A4, 0);
	rv_put(e, rv_i(RV_IMM, R_A4, 3, R_A2, 1));
	rv_shift_i(e, R_A4, R_A4, 30, C64_SHIFT_LSL);
	rv_alu(e, R_A3, 6, R_A3, R_A4, 0);
	rv_bind(e, store_logic, rv_offset(e));
	rv_put(e, rv_s(RV_STORE, 2, R_T6, R_A3, offsetof(c64_guest_context, nzcv)));
	rv_addi(e, R_A4, 0, RV_FLAGS_PACKED);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A4, offsetof(c64_native_frame, flag_kind)));
	rv_bind(e, already, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_SP, 0));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_SP, 8));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_SP, 16));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_SP, 24));
	rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_SP, 32));
	rv_addi(e, R_SP, R_SP, 48);
	stub_return(e);
}

c64_status rv_trampoline_emit(c64_artifact *a, size_t *exit_offset, size_t *ras_offset,
							size_t *slow_offset) {
	*a = (c64_artifact){0};
	size_t emark = 0;
	rv_emitter *e = c64_host_scratch_push(sizeof(*e), &emark);
	if (!e)
		return C64_ERR_NOMEM;
	memset(e, 0, sizeof(*e));
	e->art = a;
	e->chain = true;
	const unsigned saved[] = {R_RA, R_FRAME, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
	rv_addi(e, R_SP, R_SP, -208);
	for (unsigned i = 0; i < sizeof(saved) / sizeof(*saved); ++i)
		rv_put(e, rv_s(RV_STORE, 3, R_SP, saved[i], (int)i * 8));
	rv_put(e, rv_csr(R_T0, 1, 0, 3)); /* Save host FCSR, establish frm=0 (RNE) and fflags=0. */
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_T0, 104));
	for (unsigned i = 0; i < RV_FLOAT_CALLEE; ++i)
		rv_put(e, rv_s(RV_FSTORE, 3, R_SP, rv_float_scratch(i), 112 + (int)i * 8));
	rv_move(e, R_FRAME, R_A0);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_SP, offsetof(c64_native_frame, anchor)));
	rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
	/* Keep permanent R_A7 through calls and linked entries: a7_init when set
		(e.g. Zba+HI_VA hi_win_bias table), else 0xffffffff (RV64GC zero-extension mask). */
	rv_put(e, rv_i(RV_LOAD, R_A7, 3, R_FRAME, RV_A7_INIT_OFF));
	uint32_t have_a7 = rv_edge(e, rv_b(1, R_A7, 0, 0));
	rv_addi(e, R_A7, 0, -1);
	rv_shift_i(e, R_A7, R_A7, 32, C64_SHIFT_LSR);
	rv_bind(e, have_a7, rv_offset(e));
	rv_move(e, R_T3, R_A1);
	rv_put(e, rv_i(RV_LOAD, R_T6, 3, R_FRAME, offsetof(c64_native_frame, ctx)));
	rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
	rv_addi(e, R_T4, R_T4, 1);
	for (unsigned g = 0; g < 32; ++g)
		if (rv_core[g])
			rv_put(e, rv_i(RV_LOAD, rv_core[g], 3, R_T6, (int)g * 8));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, entry)));
	rv_addi(e, R_T1, R_SP, -16 * RV_SHADOW_DEPTH);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T1, offsetof(c64_native_frame, floor)));
	rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	/* Every generated block accesses the same slots via ras_exit. */
	static_assert(RV_SHADOW_COMPACT == -12 && RV_CHAIN_REFILL == -8 && RV_CHAIN_PROBE == -4);
	static_assert(RV_CHAIN_BOUNDED == -16 && RV_FAST_SYSCALL == -20 && RV_PIC_CALL_EMPTY == -24 &&
				RV_RESOLVE_FLAGS == -28 && RV_CHAIN_LOOKUP == -32);
	uint32_t lookup_fn = rv_edge(e, rv_j(0, 0));
	uint32_t res_flags = rv_edge(e, rv_j(0, 0));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0)); /* RV_PIC_CALL_EMPTY: return with a1==1 -> RAS mismatch */
	uint32_t fast_sys = rv_edge(e, rv_j(0, 0));
	uint32_t bounded = rv_edge(e, rv_j(0, 0));
	uint32_t compact = rv_edge(e, rv_j(0, 0));
	uint32_t refill = rv_edge(e, rv_j(0, 0));
	uint32_t probe = rv_edge(e, rv_j(0, 0));
	*ras_offset = rv_offset(e);
	/* Underflow and mismatch still have a live ra. Load the mode while
		computing rv_chain_slot and keep the open-budget hit contiguous. */
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
	rv_shift_i(e, R_T0, R_A1, 64 - 2 * RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_A1, 64 - RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 4, R_T2, R_T0, 0);
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, exact)));
	rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, RV_CHAIN_SET_SHIFT, C64_SHIFT_LSL);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, pc)));
	uint32_t secondary = rv_edge(e, rv_b(1, R_T0, R_A1, 0));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	uint32_t admit = rv_offset(e);
	uint32_t absent = rv_edge(e, rv_b(0, R_T2, 0, 0));
	uint32_t check = rv_edge(e, rv_b(1, R_A3, 0, 0));
	uint32_t jump = rv_offset(e);
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
	rv_bind(e, secondary, rv_offset(e));
	uint32_t other = rv_edge(e, rv_j(R_T0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, exact)));
	rv_bind(e, rv_edge(e, rv_j(0, 0)), admit);
	rv_bind(e, check, rv_offset(e));
	rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
	uint32_t enough = rv_edge(e, rv_b(0, R_T0, 0, 0));
	uint32_t short_slice = rv_edge(e, rv_j(R_T0, 0));
	uint32_t low = rv_edge(e, rv_b(0, R_T2, 0, 0));
	rv_bind(e, enough, rv_offset(e));
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A3, 1));
	rv_bind(e, rv_edge(e, rv_b(0, R_T0, 0, 0)), jump);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, chain_hits)));
	rv_addi(e, R_T0, R_T0, 1);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, chain_hits)));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
	/* Cold RAS/chain-table miss: in open-budget or async-IRQ non-exact mode RET
		omits a0/a2 on the hot path, so synthesize a valid C64_EXIT_BRANCH token. */
	uint32_t ras_miss = rv_offset(e);
	rv_bind(e, absent, ras_miss);
	rv_bind(e, low, ras_miss);
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A3, 3));
	uint32_t keep_exact = rv_edge(e, rv_b(1, R_T0, 0, 0));
	rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
	rv_li(e, R_A2, 0);
	*exit_offset = rv_offset(e);
	rv_bind(e, keep_exact, (uint32_t)*exit_offset);
	rv_addi(e, R_T4, R_T4, -1);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T4, offsetof(c64_native_frame, mutation)));
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T3, offsetof(c64_native_frame, remaining)));
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A2, offsetof(c64_native_frame, source_pc)));
	rv_put(e, rv_s(RV_STORE, 3, R_T6, R_A1, offsetof(c64_guest_context, pc)));
	for (unsigned g = 0; g < 32; ++g)
		if (rv_core[g])
			rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[g], (int)g * 8));
	rv_put(e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
	for (unsigned i = 0; i < RV_FLOAT_CALLEE; ++i)
		rv_put(e, rv_i(RV_FLOAD, rv_float_scratch(i), 3, R_SP, 112 + (int)i * 8));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_SP, 104));
	rv_put(e, rv_csr(0, 1, R_T0, 3)); /* Restore host FCSR. */
	for (unsigned i = 0; i < sizeof(saved) / sizeof(*saved); ++i)
		rv_put(e, rv_i(RV_LOAD, saved[i], 3, R_SP, (int)i * 8));
	rv_addi(e, R_SP, R_SP, 208);
	rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0));
	rv_bind(e, probe, rv_offset(e));
	rv_bind(e, other, rv_offset(e));
	uint32_t probe_body = rv_offset(e);
	probe_set(e, false);
	/* Shared open/async chain lookup (RV_CHAIN_LOOKUP): a1=guest_pc, t0=ret -> t2=entry or 0. */
	rv_bind(e, lookup_fn, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
	rv_shift_i(e, R_A4, R_A1, 64 - 2 * RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_A1, 64 - RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 4, R_T2, R_A4, 0);
	rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, RV_CHAIN_SET_SHIFT, C64_SHIFT_LSL);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, pc)));
	rv_bind(e, rv_edge(e, rv_b(1, R_T2, R_A1, 0)), probe_body);
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	stub_return(e);
	rv_bind(e, refill, rv_offset(e));
	refill_pic(e);
	rv_bind(e, compact, rv_offset(e));
	compact_shadow(e);
	rv_bind(e, bounded, rv_offset(e));
	probe_set(e, true);
	/* Compare the matched entry's instruction count with the remaining
		budget. Return a null target if we need an exact prefix. */
	rv_bind(e, short_slice, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, table)));
	rv_alu(e, R_T1, 0, R_T1, R_A4, 32);
	rv_shift_i(e, R_T1, R_T1, 3, C64_SHIFT_LSR);
	rv_alu(e, R_A4, 0, R_A4, R_T1, 0);
	rv_li(e, R_T1, RV_CHAIN_TABLE_BYTES);
	rv_alu(e, R_T1, 0, R_A4, R_T1, 0);
	rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T1, offsetof(c64_chain_meta, count)));
	uint32_t fits = rv_edge(e, rv_b(7, R_T3, R_T1, 0));
	rv_move(e, R_T2, 0);
	rv_bind(e, fits, rv_offset(e));
	stub_return(e);
	/* Shared cold slow-memory trampoline: inline per-thread high-VA TLB fast path
		(avoids saving 30 registers + C call on V8 Sandbox / >64 GiB accesses),
		falling back to f->slow(f, addr, val, desc) on TLB miss or special pages.
		Entry: a0=addr, a4=val, a3=desc, t0=return_pc.
		Exit:  a0=result, a4=f->status, t4=f->mutation+1. */
	*slow_offset = rv_offset(e);
	const unsigned call_regs[] = {R_RA, R_T3, R_T4, R_T5, R_T6, R_A5, R_A6,
									R_A7, R_A1, R_A2, R_T2, R_T1, R_T0};
	static_assert(sizeof(call_regs) / sizeof(*call_regs) <=
					sizeof(((c64_native_frame *)0)->saved) / sizeof(uint64_t));
	for (unsigned i = 8; i < 11; ++i)
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, call_regs[i],
						(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	uint32_t misses[16];
	unsigned nmiss = 0;
	uint32_t dones[8];
	unsigned ndone = 0;
	/* Require active hi_tlb (null in exact/--jit-stats mode). */
	rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
	misses[nmiss++] = rv_edge(e, rv_b(0, R_A1, 0, 0));
	/* All scalar widths fit if addr and addr+7 share a page. Let C handle
		the last seven offsets (including wraparound) and stricter alignments.
		Keep the VPN for the tag check. T1 stays live until a real miss. */
	rv_addi(e, R_T2, R_A0, 7);
	rv_shift_i(e, R_A2, R_A0, 12, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, 12, C64_SHIFT_LSR);
	misses[nmiss++] = rv_edge(e, rv_b(1, R_A2, R_T2, 0));
	rv_shift_i(e, R_T2, R_A2, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T2, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
	rv_alu(e, R_A1, 0, R_A1, R_T2, 0);
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_A1, offsetof(c64_hi_tlb_entry, tag)));
	rv_shift_i(e, R_A2, R_A2, C64_HI_TAG_SHIFT, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 4, R_T2, R_A2, 0); /* t2 = flags if VPN matches, else upper bits != 0 */
	/* Match the entire descriptor for loads (alignment 1, no store bit).
		Mask only FAST_WRITE in the tag, so the comparison also requires READ. */
	rv_shift_i(e, R_A2, R_A3, 16, C64_SHIFT_LSR);
	uint32_t to_store = rv_edge(e, rv_b(1, R_A2, 0, 0));
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, -3));
	rv_addi(e, R_T2, R_T2, -1);
	misses[nmiss++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_A1, offsetof(c64_hi_tlb_entry, host)));
	rv_alu(e, R_A1, 0, R_A2, R_A0, 0);
	for (unsigned width = 4; width-- > 0;) {
		rv_addi(e, R_A2, 0, 256 + (1 << width));
		uint32_t next = rv_edge(e, rv_b(1, R_A3, R_A2, 0));
		rv_put(e, rv_i(RV_LOAD, R_A0, width == 3 ? 3u : width + 4u, R_A1, 0));
		dones[ndone++] = rv_edge(e, rv_j(0, 0));
		if (width)
			rv_bind(e, next, rv_offset(e));
		else
			misses[nmiss++] = next;
	}
	/* Store descriptors have exactly one store bit and alignment 1.
		Ignore READ, require FAST_WRITE and check both reservation fields. */
	rv_bind(e, to_store, rv_offset(e));
	rv_shift_i(e, R_A2, R_A3, 8, C64_SHIFT_LSR);
	rv_addi(e, R_A2, R_A2, -257);
	misses[nmiss++] = rv_edge(e, rv_b(1, R_A2, 0, 0));
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, -2));
	rv_addi(e, R_T2, R_T2, -2);
	misses[nmiss++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
	uint32_t no_res = rv_edge(e, rv_b(0, R_A2, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A2, 6, R_A2, 16)); /* offsetof(c64_reservation, size) == 16 */
	misses[nmiss++] = rv_edge(e, rv_b(1, R_A2, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_T6, offsetof(c64_guest_context, exclusive_address)));
	misses[nmiss++] = rv_edge(e, rv_b(1, R_A2, 0, 0));
	rv_bind(e, no_res, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_A1, offsetof(c64_hi_tlb_entry, host)));
	rv_alu(e, R_A1, 0, R_A2, R_A0, 0);
	rv_put(e, rv_i(RV_IMM, R_T2, 7, R_A3, 255));
	for (unsigned width = 4; width-- > 0;) {
		rv_addi(e, R_A2, 0, 1 << width);
		uint32_t next = rv_edge(e, rv_b(1, R_T2, R_A2, 0));
		rv_put(e, rv_s(RV_STORE, width, R_A1, R_A4, 0));
		if (width) {
			dones[ndone++] = rv_edge(e, rv_j(0, 0));
			rv_bind(e, next, rv_offset(e));
		} else
			misses[nmiss++] = next;
	}
	uint32_t fast_done = rv_offset(e);
	for (unsigned i = 0; i < ndone; ++i)
		rv_bind(e, dones[i], fast_done);
	rv_addi(e, R_A4, 0, 0);
	for (unsigned i = 8; i < 11; ++i)
		rv_put(e, rv_i(RV_LOAD, call_regs[i], 3, R_FRAME,
						(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	/* Full C slow path: call_regs[8..10] are already saved. */
	uint32_t slow_miss = rv_offset(e);
	for (unsigned i = 0; i < nmiss; ++i)
		rv_bind(e, misses[i], slow_miss);
	for (unsigned i = 0; i < sizeof(call_regs) / sizeof(*call_regs); ++i)
		if (i < 8 || i >= 11)
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, call_regs[i],
							(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	for (unsigned i = RV_FLOAT_CALLEE; i < RV_FLOAT_SCRATCH; ++i)
		rv_put(e, rv_s(RV_FSTORE, 3, R_FRAME, rv_float_scratch(i),
						(int)offsetof(c64_native_frame, slots) + (int)i * 8));
	for (unsigned i = 0; i < 8; ++i)
		rv_put(e, rv_s(RV_FSTORE, 3, R_FRAME, 10u + i,
						(int)offsetof(c64_native_frame, slots) + (int)(184 + i) * 8));
	rv_move(e, R_A1, R_A0);
	rv_move(e, R_A2, R_A4);
	rv_move(e, R_A0, R_FRAME);
	rv_addi(e, R_T0, R_T4, -1);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, slow)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	for (unsigned i = 0; i < 8; ++i)
		rv_put(e, rv_i(RV_FLOAD, 10u + i, 3, R_FRAME,
						(int)offsetof(c64_native_frame, slots) + (int)(184 + i) * 8));
	for (unsigned i = RV_FLOAT_CALLEE; i < RV_FLOAT_SCRATCH; ++i)
		rv_put(e, rv_i(RV_FLOAD, rv_float_scratch(i), 3, R_FRAME,
						(int)offsetof(c64_native_frame, slots) + (int)i * 8));
	for (unsigned i = 0; i < sizeof(call_regs) / sizeof(*call_regs); ++i)
		rv_put(e, rv_i(RV_LOAD, call_regs[i], 3, R_FRAME,
						(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
	rv_addi(e, R_T4, R_T4, 1);
	rv_put(e, rv_i(RV_LOAD, R_A4, 6, R_FRAME, offsetof(c64_native_frame, status)));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	/* Fast in-native svc #0 stub: calls j->fast_syscall(f) without tearing down
		the trampoline frame, callee-saved FP regs, or host FCSR.
		Entry: a1 = next_pc, t0 = return address in JIT block.
		Exit:  a0 = 0 (not handled), 1 (handled, continue), 2 (handled, yield/exit). */
	rv_bind(e, fast_sys, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T1, offsetof(c64_jit_hot, fast_syscall)));
	uint32_t no_fast_sys = rv_edge(e, rv_b(0, R_T1, 0, 0));
	rv_put(e, rv_s(RV_STORE, 3, R_T6, R_A1, offsetof(c64_guest_context, pc)));
	for (unsigned g = 0; g <= 8u; ++g)
		if (rv_core[g])
			rv_put(e, rv_s(RV_STORE, 3, R_T6, rv_core[g], (int)g * 8));
	const unsigned sys_save[] = {R_RA, R_T3, R_T4, R_T5, R_T6, R_A5, R_A6, R_A7, R_T0};
	for (unsigned i = 0; i < sizeof(sys_save) / sizeof(*sys_save); ++i)
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, sys_save[i],
						(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	rv_move(e, R_A0, R_FRAME);
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T1, 0));
	for (unsigned i = 0; i < sizeof(sys_save) / sizeof(*sys_save); ++i)
		rv_put(e, rv_i(RV_LOAD, sys_save[i], 3, R_FRAME,
						(int)offsetof(c64_native_frame, saved) + (int)i * 8));
	uint32_t fast_sys_zero = rv_edge(e, rv_b(0, R_A0, 0, 0));
	rv_put(e, rv_i(RV_LOAD, rv_core[0], 3, R_T6, 0));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	rv_bind(e, no_fast_sys, rv_offset(e));
	rv_move(e, R_A0, 0);
	rv_bind(e, fast_sys_zero, rv_offset(e));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
	rv_bind(e, res_flags, rv_offset(e));
	resolve_flags(e);
	c64_status st = e->status;
	c64_host_scratch_pop(e, emark);
	if (st != C64_OK)
		return st;
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		c64_reloc r = a->relocs[i];
		rv_decoded d;
		if (!rv_decode(a->words[r.offset / 4], &d) ||
			(r.kind != C64_RELOC_BRANCH && r.kind != C64_RELOC_JAL))
			return C64_ERR_FORMAT;
		int delta = (int)r.target - (int)r.offset;
		a->words[r.offset / 4] =
			r.kind == C64_RELOC_JAL ? rv_j(d.rd, delta) : rv_b(d.f3, d.rs1, d.rs2, delta);
	}
	return C64_OK;
}

void rv_call_preserve(rv_emitter *e, bool restore) {
	if (!e->chain)
		return;
	const unsigned regs[] = {R_RA, R_T3, R_T4, R_T5, R_T6, R_A5, R_A6, R_A7, R_A1, R_A2, R_T1, R_T2};
	for (unsigned i = 0; i < sizeof(regs) / sizeof(*regs); ++i) {
		int offset = (int)offsetof(c64_native_frame, saved) + (int)i * 8;
		rv_put(e, restore ? rv_i(RV_LOAD, regs[i], 3, R_FRAME, offset)
							: rv_s(RV_STORE, 3, R_FRAME, regs[i], offset));
	}
	for (unsigned i = RV_FLOAT_CALLEE; i < e->spills && i < RV_FLOAT_SCRATCH; ++i) {
		unsigned reg = rv_float_scratch(i);
		int offset = (int)offsetof(c64_native_frame, slots) + (int)i * 8;
		rv_put(e, restore ? rv_i(RV_FLOAD, reg, 3, R_FRAME, offset)
							: rv_s(RV_FSTORE, 3, R_FRAME, reg, offset));
	}
	if (e->f_ever_used) {
		for (unsigned i = 0; i < 8; ++i) {
			int offset = (int)offsetof(c64_native_frame, slots) + (int)(184 + i) * 8;
			rv_put(e, restore ? rv_i(RV_FLOAD, 10u + i, 3, R_FRAME, offset)
								: rv_s(RV_FSTORE, 3, R_FRAME, 10u + i, offset));
		}
	}
}

void rv_chain_return(rv_emitter *e) {
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, exit)));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
}

/* t0 is scratch. Exact counters are absent from the production stream. */
void rv_adjust_count(rv_emitter *e, int offset, int delta) {
	if (!e->art->key.exact)
		return;
	uint32_t start = e->art->word_count;
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offset));
	rv_addi(e, R_T0, R_T0, delta);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offset));
	for (uint32_t i = start; i < e->art->word_count; ++i)
		e->instrumentation[i] = 1;
}

void rv_count(rv_emitter *e, int offset) {
	rv_adjust_count(e, offset, 1);
}
