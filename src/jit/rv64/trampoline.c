#include "jit/rv64/rv64.h"

c64_status rv_trampoline(c64_executable *rx, size_t *exit_offset, size_t *ras_offset,
                         size_t *slow_offset) {
    c64_artifact a = {0};
    rv_emitter e = {.art = &a, .chain = true};
    const unsigned saved[] = {R_RA, R_FRAME, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
    rv_addi(&e, R_SP, R_SP, -208);
    for (unsigned i = 0; i < sizeof(saved) / sizeof(*saved); ++i)
        rv_put(&e, rv_s(RV_STORE, 3, R_SP, saved[i], (int)i * 8));
    rv_put(&e, rv_csr(R_T0, 1, 0, 3)); /* Save host FCSR, establish frm=0 (RNE) and fflags=0. */
    rv_put(&e, rv_s(RV_STORE, 3, R_SP, R_T0, 104));
    for (unsigned i = 0; i < RV_FLOAT_CALLEE; ++i)
        rv_put(&e, rv_s(RV_FSTORE, 3, R_SP, rv_float_scratch(i), 112 + (int)i * 8));
    rv_move(&e, R_FRAME, R_A0);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_SP, offsetof(c64_native_frame, anchor)));
    rv_addi(&e, R_T0, 0, RV_FLAGS_PACKED);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
    /* GC keeps a native zero-extension mask through calls and linked entries. */
    rv_addi(&e, R_A7, 0, -1);
    rv_shift_i(&e, R_A7, R_A7, 32, C64_SHIFT_LSR);
    rv_move(&e, R_T3, R_A1);
    rv_put(&e, rv_i(RV_LOAD, R_T6, 3, R_FRAME, offsetof(c64_native_frame, ctx)));
    rv_put(&e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
    rv_addi(&e, R_T4, R_T4, 1);
    for (unsigned g = 0; g < 32; ++g)
        if (rv_core[g])
            rv_put(&e, rv_i(RV_LOAD, rv_core[g], 3, R_T6, (int)g * 8));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, entry)));
    rv_addi(&e, R_T1, R_SP, -2048);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T1, offsetof(c64_native_frame, floor)));
    rv_put(&e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
    rv_put(&e, rv_i(RV_JALR, 0, 0, R_T0, 0));
    /* Shared RAS underflow/mismatch fallback: stay in native code via the chain
       table without clobbering R_RA, falling through to exit only on a miss. */
    *ras_offset = rv_offset(&e);
    rv_put(&e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
    rv_shift_i(&e, R_T2, R_A1, RV_CHAIN_BITS, C64_SHIFT_LSR);
    rv_alu(&e, R_T2, 4, R_T2, R_A1, 0);
    rv_shift_i(&e, R_T2, R_T2, 64 - RV_CHAIN_BITS - 2, C64_SHIFT_LSL);
    rv_shift_i(&e, R_T2, R_T2, 64 - RV_CHAIN_BITS, C64_SHIFT_LSR);
    rv_shift_i(&e, R_T2, R_T2, 5, C64_SHIFT_LSL);
    rv_alu(&e, R_T1, 0, R_T1, R_T2, 0);
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, pc)));
    uint32_t m0 = rv_edge(&e, rv_b(1, R_T0, R_A1, 0));
    rv_put(&e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
    uint32_t m1 = rv_edge(&e, rv_b(0, R_T2, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, exact)));
    uint32_t open_fast = rv_edge(&e, rv_b(0, R_T0, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, count)));
    uint32_t m2 = rv_edge(&e, rv_b(6, R_T3, R_T0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, exact)));
    rv_put(&e, rv_i(RV_IMM, R_T0, 7, R_T0, 1));
    uint32_t prod = rv_edge(&e, rv_b(0, R_T0, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, chain_hits)));
    rv_addi(&e, R_T0, R_T0, 1);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, chain_hits)));
    rv_bind(&e, open_fast, rv_offset(&e));
    rv_bind(&e, prod, rv_offset(&e));
    rv_put(&e, rv_i(RV_JALR, 0, 0, R_T2, 0));
    /* Cold RAS/chain-table miss: in open-budget non-exact mode RET omits a0/a2 on
       the hot path, so synthesize a valid C64_EXIT_BRANCH token before exit. */
    uint32_t ras_miss = rv_offset(&e);
    rv_bind(&e, m0, ras_miss);
    rv_bind(&e, m1, ras_miss);
    rv_bind(&e, m2, ras_miss);
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, exact)));
    uint32_t keep_exact = rv_edge(&e, rv_b(1, R_T0, 0, 0));
    rv_li(&e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
    rv_li(&e, R_A2, 0);
    *exit_offset = rv_offset(&e);
    rv_bind(&e, keep_exact, (uint32_t)*exit_offset);
    rv_addi(&e, R_T4, R_T4, -1);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T4, offsetof(c64_native_frame, mutation)));
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T3, offsetof(c64_native_frame, remaining)));
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_A2, offsetof(c64_native_frame, source_pc)));
    rv_put(&e, rv_s(RV_STORE, 3, R_T6, R_A1, offsetof(c64_guest_context, pc)));
    for (unsigned g = 0; g < 32; ++g)
        if (rv_core[g])
            rv_put(&e, rv_s(RV_STORE, 3, R_T6, rv_core[g], (int)g * 8));
    rv_put(&e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
    for (unsigned i = 0; i < RV_FLOAT_CALLEE; ++i)
        rv_put(&e, rv_i(RV_FLOAD, rv_float_scratch(i), 3, R_SP, 112 + (int)i * 8));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_SP, 104));
    rv_put(&e, rv_csr(0, 1, R_T0, 3)); /* Restore host FCSR. */
    for (unsigned i = 0; i < sizeof(saved) / sizeof(*saved); ++i)
        rv_put(&e, rv_i(RV_LOAD, saved[i], 3, R_SP, (int)i * 8));
    rv_addi(&e, R_SP, R_SP, 208);
    rv_put(&e, rv_i(RV_JALR, 0, 0, R_RA, 0));
    /* Shared cold slow-memory trampoline: inline per-thread high-VA TLB fast path
       (avoids saving 30 registers + C call on V8 Sandbox / >64 GiB accesses),
       falling back to f->slow(f, addr, val, desc) on TLB miss or special pages.
       Entry: a0=addr, a4=val, a3=desc, t0=return_pc.
       Exit:  a0=result, a4=f->status, t4=f->mutation+1. */
    *slow_offset = rv_offset(&e);
    const unsigned call_regs[] = {R_RA, R_T3, R_T4, R_T5, R_T6, R_A5, R_A6,
                                  R_A7, R_A1, R_A2, R_T1, R_T2, R_T0};
    static_assert(sizeof(call_regs) / sizeof(*call_regs) <=
                  sizeof(((c64_native_frame *)0)->saved) / sizeof(uint64_t));
    for (unsigned i = 8; i < 12; ++i)
        rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, call_regs[i],
                        (int)offsetof(c64_native_frame, saved) + (int)i * 8));
    uint32_t misses[16];
    unsigned nmiss = 0;
    uint32_t dones[8];
    unsigned ndone = 0;
    /* 1. Require active hi_tlb (null in exact/--jit-stats mode). */
    rv_put(&e, rv_i(RV_LOAD, R_A1, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
    misses[nmiss++] = rv_edge(&e, rv_b(0, R_A1, 0, 0));
    /* 2. Page-cross check: (addr & 4095) + size <= 4096. */
    rv_put(&e, rv_i(RV_IMM, R_T1, 7, R_A3, 255));
    rv_shift_i(&e, R_T2, R_A0, 52, C64_SHIFT_LSL);
    rv_shift_i(&e, R_T2, R_T2, 52, C64_SHIFT_LSR);
    rv_alu(&e, R_T2, 0, R_T2, R_T1, 0);
    rv_li(&e, R_A2, C64_PAGE_SIZE);
    misses[nmiss++] = rv_edge(&e, rv_b(6, R_A2, R_T2, 0)); /* bltu 4096, off+size */
    /* 3. Explicit alignment check: align != 0 && (addr & (align - 1)) == 0. */
    rv_shift_i(&e, R_T2, R_A3, 8, C64_SHIFT_LSR);
    rv_put(&e, rv_i(RV_IMM, R_T2, 7, R_T2, 255));
    misses[nmiss++] = rv_edge(&e, rv_b(0, R_T2, 0, 0));
    rv_addi(&e, R_T2, R_T2, -1);
    rv_alu(&e, R_A2, 7, R_A0, R_T2, 0);
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    /* 4. Direct-mapped hi_tlb probe: entry = hi_tlb[(addr >> 12) & (SIZE - 1)]. */
    rv_shift_i(&e, R_A2, R_A0, 12, C64_SHIFT_LSR);
    rv_shift_i(&e, R_T2, R_A2, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
    rv_shift_i(&e, R_T2, R_T2, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
    rv_alu(&e, R_A1, 0, R_A1, R_T2, 0);
    rv_put(&e, rv_i(RV_LOAD, R_T2, 3, R_A1, offsetof(c64_hi_tlb_entry, tag)));
    rv_shift_i(&e, R_A2, R_A2, 2, C64_SHIFT_LSL);
    rv_alu(&e, R_T2, 4, R_T2, R_A2, 0); /* t2 = flags if VPN matches, else upper bits != 0 */
    rv_shift_i(&e, R_A2, R_T2, 2, C64_SHIFT_LSR);
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    /* 5. Split load (desc >> 16 == 0) vs store (desc >> 16 == 1). */
    rv_shift_i(&e, R_A2, R_A3, 16, C64_SHIFT_LSR);
    uint32_t to_store = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    /* Fast load path: require READ (bit 0). */
    rv_put(&e, rv_i(RV_IMM, R_T2, 7, R_T2, 1));
    misses[nmiss++] = rv_edge(&e, rv_b(0, R_T2, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A2, 3, R_A1, offsetof(c64_hi_tlb_entry, host)));
    rv_alu(&e, R_A1, 0, R_A2, R_A0, 0);
    rv_addi(&e, R_A2, 0, 8);
    uint32_t not_ld8 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A0, 3, R_A1, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_ld8, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 4);
    uint32_t not_ld4 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A0, 6, R_A1, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_ld4, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 2);
    uint32_t not_ld2 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A0, 5, R_A1, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_ld2, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 1);
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A0, 4, R_A1, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    /* Fast store path: require desc>>16==1, FAST_WRITE (bit 1), and no active reservation. */
    rv_bind(&e, to_store, rv_offset(&e));
    rv_addi(&e, R_A2, R_A2, -1);
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    rv_put(&e, rv_i(RV_IMM, R_T2, 7, R_T2, 2));
    misses[nmiss++] = rv_edge(&e, rv_b(0, R_T2, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
    uint32_t no_res = rv_edge(&e, rv_b(0, R_A2, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A2, 6, R_A2, 16)); /* offsetof(c64_reservation, size) == 16 */
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    rv_put(&e, rv_i(RV_LOAD, R_A2, 3, R_T6, offsetof(c64_guest_context, exclusive_address)));
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_A2, 0, 0));
    rv_bind(&e, no_res, rv_offset(&e));
    rv_put(&e, rv_i(RV_LOAD, R_A2, 3, R_A1, offsetof(c64_hi_tlb_entry, host)));
    rv_alu(&e, R_A1, 0, R_A2, R_A0, 0);
    rv_addi(&e, R_A2, 0, 8);
    uint32_t not_st8 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_s(RV_STORE, 3, R_A1, R_A4, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_st8, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 4);
    uint32_t not_st4 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_s(RV_STORE, 2, R_A1, R_A4, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_st4, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 2);
    uint32_t not_st2 = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_s(RV_STORE, 1, R_A1, R_A4, 0));
    dones[ndone++] = rv_edge(&e, rv_j(0, 0));
    rv_bind(&e, not_st2, rv_offset(&e));
    rv_addi(&e, R_A2, 0, 1);
    misses[nmiss++] = rv_edge(&e, rv_b(1, R_T1, R_A2, 0));
    rv_put(&e, rv_s(RV_STORE, 0, R_A1, R_A4, 0));
    /* Fast completion: a4 = C64_OK (0), restore 4 scratch regs, return via t0. */
    uint32_t fast_done = rv_offset(&e);
    for (unsigned i = 0; i < ndone; ++i)
        rv_bind(&e, dones[i], fast_done);
    rv_addi(&e, R_A4, 0, 0);
    for (unsigned i = 8; i < 12; ++i)
        rv_put(&e, rv_i(RV_LOAD, call_regs[i], 3, R_FRAME,
                        (int)offsetof(c64_native_frame, saved) + (int)i * 8));
    rv_put(&e, rv_i(RV_JALR, 0, 0, R_T0, 0));
    /* Full C slow path: call_regs[8..11] are already saved in f->saved[8..11]. */
    uint32_t slow_miss = rv_offset(&e);
    for (unsigned i = 0; i < nmiss; ++i)
        rv_bind(&e, misses[i], slow_miss);
    for (unsigned i = 0; i < sizeof(call_regs) / sizeof(*call_regs); ++i)
        if (i < 8 || i >= 12)
            rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, call_regs[i],
                            (int)offsetof(c64_native_frame, saved) + (int)i * 8));
    for (unsigned i = RV_FLOAT_CALLEE; i < RV_FLOAT_SCRATCH; ++i)
        rv_put(&e, rv_s(RV_FSTORE, 3, R_FRAME, rv_float_scratch(i),
                        (int)offsetof(c64_native_frame, slots) + (int)i * 8));
    for (unsigned i = 0; i < 8; ++i)
        rv_put(&e, rv_s(RV_FSTORE, 3, R_FRAME, 10u + i,
                        (int)offsetof(c64_native_frame, slots) + (int)(184 + i) * 8));
    rv_move(&e, R_A1, R_A0);
    rv_move(&e, R_A2, R_A4);
    rv_move(&e, R_A0, R_FRAME);
    rv_addi(&e, R_T0, R_T4, -1);
    rv_put(&e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
    rv_put(&e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, slow)));
    rv_put(&e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
    for (unsigned i = 0; i < 8; ++i)
        rv_put(&e, rv_i(RV_FLOAD, 10u + i, 3, R_FRAME,
                        (int)offsetof(c64_native_frame, slots) + (int)(184 + i) * 8));
    for (unsigned i = RV_FLOAT_CALLEE; i < RV_FLOAT_SCRATCH; ++i)
        rv_put(&e, rv_i(RV_FLOAD, rv_float_scratch(i), 3, R_FRAME,
                        (int)offsetof(c64_native_frame, slots) + (int)i * 8));
    for (unsigned i = 0; i < sizeof(call_regs) / sizeof(*call_regs); ++i)
        rv_put(&e, rv_i(RV_LOAD, call_regs[i], 3, R_FRAME,
                        (int)offsetof(c64_native_frame, saved) + (int)i * 8));
    rv_put(&e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
    rv_addi(&e, R_T4, R_T4, 1);
    rv_put(&e, rv_i(RV_LOAD, R_A4, 6, R_FRAME, offsetof(c64_native_frame, status)));
    rv_put(&e, rv_i(RV_JALR, 0, 0, R_T0, 0));
    if (e.status != C64_OK)
        return e.status;
    for (uint32_t i = 0; i < a.reloc_count; ++i) {
        c64_reloc r = a.relocs[i];
        rv_decoded d;
        if (!rv_decode(a.words[r.offset / 4], &d) ||
            (r.kind != C64_RELOC_BRANCH && r.kind != C64_RELOC_JAL))
            return C64_ERR_FORMAT;
        int delta = (int)r.target - (int)r.offset;
        a.words[r.offset / 4] =
            r.kind == C64_RELOC_JAL ? rv_j(d.rd, delta) : rv_b(d.f3, d.rs1, d.rs2, delta);
    }
    return c64_publish_words(a.words, a.word_count, rx);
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
