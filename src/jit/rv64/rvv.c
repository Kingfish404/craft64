#include "jit/frontend.h"

enum { VV = 0, FVV = 1, MVV = 2, VI = 3, VX = 4, MVX = 6 };
static uint32_t bit(unsigned r) {
    return UINT32_C(1) << r;
}

/* Eight bytes at the narrow element width occupy half a vector register.
   The widening accumulator then occupies exactly one register at twice SEW. */
static uint32_t half_config(unsigned size) {
    return (rv_vset(size) & ~(31u << 15)) | (7u << 20) | ((8u / size) << 15);
}
/* Eight bytes at LMUL=1 (vl = 8/size) for 64-bit ops that need LMUL=1 or active-lane-only flags. */
static uint32_t m1_half_config(unsigned size) {
    return (rv_vset(size) & ~(31u << 15)) | ((8u / size) << 15);
}
/* Two 32-bit lanes at LMUL=1 for 64-bit (.2s) vector FP without inspecting upper lanes. */
static uint32_t two_s_config(void) {
    return m1_half_config(4);
}

static bool scalar_fp_form(const c64_helper *h) {
    switch (h->id) {
    case C64_H_FMOV:
    case C64_H_FABS:
    case C64_H_FNEG:
    case C64_H_FIMM:
    case C64_H_S_TO_W:
    case C64_H_W_TO_S:
    case C64_H_D_TO_X:
    case C64_H_X_TO_D:
    case C64_H_FADD:
    case C64_H_FSUB:
    case C64_H_FMUL:
    case C64_H_FDIV:
    case C64_H_FSQRT:
    case C64_H_FRINTN:
    case C64_H_FRINTP:
    case C64_H_FRINTM:
    case C64_H_FRINTZ:
    case C64_H_FRINTA:
    case C64_H_FMADD:
    case C64_H_FMSUB:
    case C64_H_FNMADD:
    case C64_H_FNMSUB:
    case C64_H_FCVT_TO_S:
    case C64_H_FCVT_TO_D:
    case C64_H_SCVTF:
    case C64_H_UCVTF:
    case C64_H_LANE_SCVTF:
    case C64_H_LANE_UCVTF:
    case C64_H_FCVTNS:
    case C64_H_FCVTNU:
    case C64_H_FCVTPS:
    case C64_H_FCVTPU:
    case C64_H_FCVTMS:
    case C64_H_FCVTMU:
    case C64_H_FCVTZS:
    case C64_H_FCVTZU:
    case C64_H_FCVTAS:
    case C64_H_FCVTAU:
    case C64_H_FMAX:
    case C64_H_FMIN:
    case C64_H_FMAXNM:
    case C64_H_FMINNM:
    case C64_H_FCMP:
    case C64_H_FCMP_ZERO:
    case C64_H_FCCMP:
    case C64_H_FCSEL:
        return h->size == 4 || h->size == 8;
    case C64_H_INS_ELEMENT:
    case C64_H_INS_GPR:
        return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
    default:
        return false;
    }
}

bool rv_atomic_form(const c64_helper *h, unsigned flags) {
    if (!(flags & C64_CHAIN))
        return false;
    if (h->id == C64_H_DMB || h->id == C64_H_DSB || h->id == C64_H_ISB || h->id == C64_H_CLREX ||
        h->id == C64_H_READ_TLS || h->id == C64_H_WRITE_TLS ||
        h->id == C64_H_READ_NZCV || h->id == C64_H_WRITE_NZCV ||
        h->id == C64_H_READ_CNTVCT ||
        h->id == C64_H_HINT ||
        h->id == C64_H_PRFUM || h->id == C64_H_PRFM_REG ||
        h->id == C64_H_ADC || h->id == C64_H_ADCS || h->id == C64_H_SBC || h->id == C64_H_SBCS)
        return true;
    if ((h->id == C64_H_CVAU || h->id == C64_H_CVAC || h->id == C64_H_CIVAC ||
         h->id == C64_H_IVAU) &&
        (flags & (C64_OPEN_BUDGET | C64_FAST_STORES)))
        return true;
    if (!(flags & C64_DIRECT_VA))
        return false;
    if (h->id == C64_H_LDAR || h->id == C64_H_STLR ||
        h->id == C64_H_LDXR || h->id == C64_H_LDAXR ||
        h->id == C64_H_STXR || h->id == C64_H_STLXR)
        return h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8;
    if (h->size != 4 && h->size != 8)
        return false;
    switch (h->id) {
    case C64_H_LDR_LITERAL:
    case C64_H_LDADD:
    case C64_H_LDCLR:
    case C64_H_LDEOR:
    case C64_H_LDSET:
    case C64_H_SWP:
    case C64_H_CAS:
        return true;
    default:
        return false;
    }
}

bool rv_vector_form(const c64_helper *h) {
    if (h->count) {
        if (h->id == C64_H_LD1R)
            return h->count >= 1 && h->count <= 4;
        if (h->lane)
            return h->id == C64_H_LD1_LANE && h->count >= 1 && h->count <= 4 &&
                   (h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8);
        if (h->id >= C64_H_LD1_ONE && h->id <= C64_H_LD1_FOUR)
            return h->size == 16 || h->size == 8;
        if (h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4)
            return h->rd + h->count <= 32 && (h->size == 8 || h->size == 16);
        return (h->id >= C64_H_V_SCALED && h->id <= C64_H_V_PAIR) &&
               (h->size == 1 || h->size == 2 || h->size == 4 || h->size == 8 || h->size == 16);
    }
    if (h->id == C64_H_UMOV && !(h->word & (1u << 12)))
        return false;
    if (h->id == C64_H_VORR && (h->word & (1u << 22)))
        return false;
    if ((h->id == C64_H_VFADD || h->id == C64_H_VFSUB ||
         h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM) && (h->word & (1u << 29)))
        return false;
    if ((h->id == C64_H_UMINV || h->id == C64_H_UMAXV || h->id == C64_H_UMINP || h->id == C64_H_UMAXP) &&
        !(h->word & (1u << 29)))
        return false;
    if (h->id == C64_H_XTN || h->id == C64_H_SHRN || h->id == C64_H_ADDHN ||
        h->id == C64_H_QXTN || h->id == C64_H_QSHRN)
        return true;
    if (scalar_fp_form(h))
        return true;
    if (h->id == C64_H_UZP1 || h->id == C64_H_UZP2 ||
        h->id == C64_H_ZIP1 || h->id == C64_H_ZIP2 ||
        h->id == C64_H_TRN1 || h->id == C64_H_TRN2 ||
        h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64 ||
        h->id == C64_H_EXT || h->id == C64_H_TBL || h->id == C64_H_TBX ||
        h->id == C64_H_UMLAL || h->id == C64_H_UMULL || h->id == C64_H_SMULL ||
        h->id == C64_H_VMUL_ELEM || h->id == C64_H_MLA_ELEM ||
        h->id == C64_H_UADDW || h->id == C64_H_UADDL || h->id == C64_H_SSUBL ||
        h->id == C64_H_UABD || h->id == C64_H_ABA || h->id == C64_H_UABDL || h->id == C64_H_ABAL ||
        h->id == C64_H_UADDLP || h->id == C64_H_UADDLV ||
        h->id == C64_H_URSHR || h->id == C64_H_USRA || h->id == C64_H_SSRA ||
        h->id == C64_H_UQADD_SUB || h->id == C64_H_UHADD ||
        h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM ||
        h->id == C64_H_USHL ||
        h->id == C64_H_USHLL || h->id == C64_H_SSHLL || h->id == C64_H_SHLL ||
        h->id == C64_H_DUP_SCALAR ||
        h->id == C64_H_MOVI_D || h->id == C64_H_MOVI_H || h->id == C64_H_MOVI_MSL ||
        h->id == C64_H_VFIMM_S || h->id == C64_H_VFIMM_D ||
        h->id == C64_H_VFP_SIGN || h->id == C64_H_DUP_ELEMENT ||
        h->id == C64_H_CNT || h->id == C64_H_BIT || h->id == C64_H_BIF || h->id == C64_H_BSL ||
        h->id == C64_H_VABS || h->id == C64_H_CMTST ||
        h->id == C64_H_CMEQ || h->id == C64_H_CMEQ_ZERO || h->id == C64_H_CMHS ||
        h->id == C64_H_CMHI || h->id == C64_H_CMGT || h->id == C64_H_CMGE ||
        h->id == C64_H_CMGT_ZERO || h->id == C64_H_CMGE_ZERO ||
        h->id == C64_H_CMLT_ZERO || h->id == C64_H_CMLE_ZERO)
        return true;
    if (h->id == C64_H_BIC_IMM || h->id == C64_H_BIC_WORD || h->id == C64_H_ORR_IMM)
        return true;
    if (h->length == 16 || (h->length == 8 && h->size == 4)) {
        if (h->id == C64_H_VFDIV)
            return (h->word & (1u << 29)) != 0;
        if (h->id == C64_H_VSCVTF)
            return !(h->word & (1u << 23));
        if (h->id == C64_H_VUCVTF)
            return !(h->word & (1u << 23)) || (h->word & (1u << 13)) != 0;
        if (h->id == C64_H_VFCVTZS || h->id == C64_H_VFCVTZU || h->id == C64_H_VFCVTA)
            return true;
        if (h->id == C64_H_VFRINTM)
            return !(h->word & (1u << 29)) || !(h->word & ((1u << 23) | (1u << 12)));
        if ((h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS) ||
            h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM ||
            h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM ||
            h->id == C64_H_VFCMEQ || h->id == C64_H_VFCMEQ_ZERO ||
            h->id == C64_H_VFCMP_ZERO ||
            (h->id == C64_H_VFCMP_REG && !(h->word & (1u << 11))))
            return true;
    }
    if (h->length != 16)
        return (h->id >= C64_H_VAND && h->id <= C64_H_VEOR) ||
               (h->id >= C64_H_VNOT && h->id <= C64_H_SSHR) ||
               h->id == C64_H_ADDP || h->id == C64_H_UMINP || h->id == C64_H_UMAXP || h->id == C64_H_UMOV ||
               h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_BYTE ||
               h->id == C64_H_ADDV || h->id == C64_H_UMINV || h->id == C64_H_UMAXV;
    return (h->id >= C64_H_VAND && h->id <= C64_H_VEOR) || (h->id >= C64_H_VNOT && h->id <= C64_H_UMAXV) ||
           h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_BYTE || h->id == C64_H_ADDP ||
           h->id == C64_H_ADDP_SCALAR || h->id == C64_H_UMOV || h->id == C64_H_UMINP ||
           h->id == C64_H_UMAXP;
}
bool rv_vector_word(uint32_t w) {
    unsigned op = w & 127, mode = w >> 12 & 7, fn = w >> 26;
    if (op == RV_FLOAD || op == RV_FSTORE)
        return ((w >> 20) & 0x1ffu) == 32u && (w >> 29) <= 3u && (mode == 0 || mode >= 5);
    if (op != RV_VECTOR)
        return false;
    if (mode == 7)
        return w == rv_vset(1) || w == rv_vset(2) || w == rv_vset(4) || w == rv_vset(8) ||
               w == half_config(1) || w == half_config(2) || w == half_config(4) ||
               w == m1_half_config(1) || w == m1_half_config(2) || w == m1_half_config(4);
    if (!(w & bit(25)))
        return (mode == VI || mode == VV) && fn == 23; /* vmerge.vim / vmerge.vvm */
    switch (mode) {
    case VV:
        return fn == 0 || fn == 2 || (fn >= 4 && fn <= 7) || (fn >= 9 && fn <= 12) || fn == 23 ||
               fn == 24 || (fn >= 26 && fn <= 29) || (fn >= 32 && fn <= 35) || fn == 37 ||
               fn == 39 || (fn >= 40 && fn <= 43) || fn == 48 || fn == 49;
    case VX:
        return fn == 0 || fn == 3 || fn == 4 || fn == 7 || (fn >= 9 && fn <= 11) || fn == 23 ||
               fn == 24 || fn == 26 || fn == 27 || fn == 37 || (fn >= 40 && fn <= 44) ||
               fn == 46 || fn == 47;
    case VI:
        return fn == 0 || fn == 3 || (fn >= 9 && fn <= 12) || fn == 14 || fn == 15 || fn == 23 ||
               fn == 24 || fn == 25 || fn == 28 || fn == 29 || fn == 31 || fn == 37 ||
               (fn >= 40 && fn <= 44) || fn == 46 || fn == 47;
    case MVV:
        return fn <= 11 || fn == 16 || fn == 18 || fn == 20 || fn == 37 || fn == 45 || fn == 47 ||
               (fn >= 48 && fn <= 56) || fn == 59 || fn == 60 || fn == 61;
    case MVX:
        return fn == 16;
    case FVV:
        return fn == 0 || fn == 2 || fn == 4 || fn == 6 || fn == 8 || fn == 18 || fn == 19 ||
               fn == 24 || fn == 25 || fn == 27 || fn == 28 || fn == 32 || fn == 36 || fn == 44 ||
               fn == 47;
    default:
        return false;
    }
}
static void config(rv_emitter *e, unsigned size) {
    if (e->q_size != size) {
        rv_put(e, rv_vset(size));
        e->q_size = size;
    }
}
static void op(rv_emitter *e, unsigned fn, unsigned mode, unsigned d, unsigned n, unsigned m) {
    rv_put(e, rv_vop(fn, mode, d, n, m));
}
static int vec_offset(unsigned q) {
    return (int)offsetof(c64_guest_context, v) + (int)q * 16;
}
static void context_mem(rv_emitter *e, bool store, unsigned q) {
    rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
    rv_put(e, rv_vmem(store, e->q_size, q, R_T0));
}
static void flush_scalar_one(rv_emitter *e, unsigned q) {
    if (q < 8 && (e->f_dirty & bit(q))) {
        int off = vec_offset(q);
        bool dbl = (e->f_double & bit(q)) != 0;
        rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), 10u + q, off));
        if (!dbl)
            rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
        e->f_dirty &= (uint8_t)~bit(q);
    }
}
static void flush_fflags_nx(rv_emitter *e) {
    if (!e->fflags_pending)
        return;
    rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
    uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
    rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
    rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
    rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
    rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
    rv_bind(e, exact, rv_offset(e));
    e->fflags_pending = false;
}
void rv_vector_cold_state(rv_emitter *e, uint32_t q_dirty, uint8_t f_dirty, uint8_t f_double,
                          bool flush_fflags) {
    if (q_dirty) {
        rv_put(e, rv_vset(1));
        for (unsigned q = 0; q < 32; ++q)
            if (q_dirty & bit(q)) {
                rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
                rv_put(e, rv_vmem(true, 1, q, R_T0));
            }
    }
    for (unsigned q = 0; q < 8; ++q)
        if (f_dirty & bit(q)) {
            int off = vec_offset(q);
            bool dbl = (f_double & bit(q)) != 0;
            rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), 10u + q, off));
            if (!dbl)
                rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
            rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
        }
    if (flush_fflags) {
        rv_put(e, rv_csr(R_T0, 2, 0, 1));          /* frflags t0 */
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 1)); /* NX bit only */
        uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
        rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
        rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
        rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16));
        rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
        rv_bind(e, exact, rv_offset(e));
    }
}
static void snapshot(rv_emitter *e) {
    if (!e->q_dirty)
        return;
    unsigned sz = e->q_size;
    if (!sz) {
        rv_put(e, rv_vset(1));
        sz = 1;
    }
    for (unsigned q = 0; q < 32; ++q)
        if (e->q_dirty & bit(q)) {
            rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
            rv_put(e, rv_vmem(true, sz, q, R_T0));
        }
}
void rv_vector_pin(rv_emitter *e, uint32_t mask) {
    if (!mask)
        return;
    rv_put(e, rv_vset(1));
    for (unsigned q = 0; q < 32; ++q)
        if (mask & bit(q)) {
            rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
            rv_put(e, rv_vmem(false, 1, q, R_T0));
        }
    e->loop_q_pin = mask;
    e->q_loaded = mask;
    e->q_dirty = mask;
    e->q_size = 0;
}
void rv_vector_loop_sync(rv_emitter *e) {
    uint32_t flush_q = e->q_dirty & ~e->loop_q_pin;
    uint32_t reload_q = e->loop_q_pin & ~e->q_loaded;
    if (flush_q || reload_q) {
        if (!e->q_size)
            config(e, 1);
        for (unsigned q = 0; q < 32; ++q)
            if (flush_q & bit(q))
                context_mem(e, true, q);
        for (unsigned q = 0; q < 32; ++q)
            if (reload_q & bit(q))
                context_mem(e, false, q);
    }
    for (unsigned q = 0; q < 8; ++q)
        flush_scalar_one(e, q);
    if (!e->loop_defers_fflags)
        flush_fflags_nx(e);
    e->q_loaded = e->loop_q_pin;
    e->q_dirty = e->loop_q_pin;
    e->q_size = 0;
    e->f_loaded = 0;
}
void rv_vector_cold_store(rv_emitter *e, uint32_t q_dirty, uint8_t q_size) {
    if (!q_dirty)
        return;
    unsigned sz = q_size;
    if (!sz) {
        rv_put(e, rv_vset(1));
        sz = 1;
    }
    for (unsigned q = 0; q < 32; ++q)
        if (q_dirty & bit(q)) {
            rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
            rv_put(e, rv_vmem(true, sz, q, R_T0));
        }
}
void rv_vector_cold_reload(rv_emitter *e, uint32_t q_loaded, uint8_t q_size) {
    if (!q_loaded)
        return;
    unsigned sz = q_size ? q_size : 1u;
    rv_put(e, rv_vset(sz));
    for (unsigned q = 0; q < 32; ++q)
        if (q_loaded & bit(q)) {
            rv_addi(e, R_T0, rv_ctx(e), vec_offset(q));
            rv_put(e, rv_vmem(false, sz, q, R_T0));
        }
}
void rv_vector_flush(rv_emitter *e) {
    if (e->q_dirty) {
        snapshot(e);
        e->q_dirty = 0;
    }
    for (unsigned q = 0; q < 8; ++q)
        flush_scalar_one(e, q);
    flush_fflags_nx(e);
    e->q_loaded = 0;
    e->q_size = 0;
    e->f_loaded = 0;
}
static void load(rv_emitter *e, unsigned q) {
    if (!(e->q_loaded & bit(q))) {
        context_mem(e, false, q);
        e->q_loaded |= bit(q);
    }
}
static unsigned scratch(rv_emitter *e, uint32_t *reserved) {
    uint32_t clean = ~(*reserved | e->q_loaded | e->q_dirty);
    unsigned q = clean ? (unsigned)__builtin_ctz(clean) : (unsigned)__builtin_ctz(~*reserved);
    if (e->q_dirty & bit(q))
        context_mem(e, true, q);
    e->q_loaded &= ~bit(q);
    e->q_dirty &= ~bit(q);
    *reserved |= bit(q);
    return q;
}
static unsigned gpr(rv_emitter *e, unsigned guest, unsigned temp, bool sp) {
    if (guest == 31 && !sp)
        return 0;
    if (e->art->host[guest])
        return e->art->host[guest];
    rv_put(e, rv_i(RV_LOAD, temp, 3, rv_ctx(e), (int)guest * 8));
    return temp;
}
static void write_gpr(rv_emitter *e, unsigned guest, unsigned src) {
    if (e->art->host[guest])
        rv_move(e, e->art->host[guest], src);
    else
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, (int)guest * 8));
}
static bool needs_defer_flag(const rv_emitter *e, unsigned i) {
    return e->fused && (e->edge_flags || e->unit->term.tag == C64_CONDITIONAL) &&
           i > e->unit->ops[e->flag_op].origin;
}
static void flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive) {
    uint32_t zext = e->deferred_zext;
    uint32_t op_limit = 0;
    while (op_limit < e->unit->count &&
           (inclusive ? e->unit->ops[op_limit].origin <= origin
                      : e->unit->ops[op_limit].origin < origin))
        ++op_limit;
    for (uint32_t w = 0; w < op_limit; ++w)
        if (e->fault_zext_end[w] > op_limit)
            zext |= UINT32_C(1) << e->unit->ops[w].reg;
    while (zext) {
        unsigned g = (unsigned)__builtin_ctz(zext);
        unsigned r = e->art->host[g];
        rv_extend(e, r, r, 32, false);
        zext &= zext - 1;
    }
}
/* A side exit refunds the suffix, then executes exactly the current guest
   instruction through the canonical helper (including cross-page stores). */
static void slow(rv_emitter *e, unsigned i) {
    if (e->defer_mutation)
        rv_addi(e, R_T4, R_T4, 1);
    flush_deferred_zext(e, i, false);
    rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
                         e->fflags_pending || e->loop_defers_fflags);
    rv_fault_defer_flags_origin(e, i);
    rv_capsule_transfer(e, false);
    if (!rv_no_budget_count(e))
        rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - i));
    rv_li(e, R_A1, e->unit->origins[i].pc.value);
    rv_li(e, R_A2, e->unit->entry.value);
    rv_li(e, R_A0, C64_GUARD_EXIT);
    rv_chain_return(e);
}
uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t addr, unsigned desc) {
    unsigned size = desc & 255;
    bool store = (desc & 256) != 0;
    bool valid = size && size <= 64 && (size < 16 ? !(size & (size - 1)) : !(size % 16));
    if (!valid || addr % C64_PAGE_SIZE > C64_PAGE_SIZE - size)
        return nullptr;
    c64_vm *vm = f->vm;
    c64_page *p = c64_translate_page(vm, addr / C64_PAGE_SIZE);
    if (!p || !(p->permissions & (store ? C64_PERM_WRITE : C64_PERM_READ)))
        return nullptr;
    if (store) {
        if (c64_page_aliased(p) || (p->permissions & C64_PERM_EXEC))
            return nullptr;
        if (!(f->exact & 1u) && __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
            c64_reservation *r = (c64_reservation *)f->reservation;
            if (r && (r->size || *r->address))
                c64_reservation_clear(r);
            return c64_page_data(vm, p) + addr % C64_PAGE_SIZE;
        }
        if (vm->direct.mapping)
            c64_native_commit_stores(f);
        if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX)
            return nullptr;
        c64_vm_mutated(vm);
        uint64_t version = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
        f->mutation = version;
        __atomic_store_n(&p->generation, version, __ATOMIC_RELAXED);
        if (vm->direct.generations && c64_in_aperture(p->number))
            __atomic_store_n(&vm->direct.generations[p->number], version, __ATOMIC_RELAXED);
    }
    if (!(f->exact & 1u) && f->hi_tlb && !c64_in_aperture(p->number)) {
        uint64_t vpn = p->number;
        uint64_t tlb_flags = (p->permissions & C64_PERM_READ) ? 1u : 0u;
        bool fast_stores = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE) ||
                           (f->jit && (f->jit->flags & C64_FAST_STORES));
        if (fast_stores && (p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
            !c64_page_aliased(p))
            tlb_flags |= 2u;
        if (tlb_flags) {
            c64_hi_tlb_entry *te = &f->hi_tlb[vpn & (C64_HI_TLB_SIZE - 1u)];
            te->tag = (vpn << 2) | tlb_flags;
            te->host = (uintptr_t)c64_page_data(vm, p) - (uintptr_t)(vpn << 12);
        }
    }
    return c64_page_data(vm, p) + addr % C64_PAGE_SIZE;
}
static bool writeback(const c64_helper *h) {
    return h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST;
}
static void address(rv_emitter *e, const c64_helper *h) {
    unsigned base = gpr(e, h->rn, R_T1, true);
    if (!h->register_post && h->address_mode != C64_ADDR_REGISTER &&
        (int64_t)h->offset >= -2048 && (int64_t)h->offset <= 2047) {
        if (h->address_mode == C64_ADDR_POST) {
            rv_addi(e, R_A2, base, (int)h->offset);
            rv_move(e, R_A1, base);
        } else {
            if (h->offset)
                rv_addi(e, R_A1, base, (int)h->offset);
            else
                rv_move(e, R_A1, base);
            if (writeback(h))
                rv_move(e, R_A2, R_A1);
        }
        return;
    }
    unsigned delta = R_T2;
    if (h->register_post || h->address_mode == C64_ADDR_REGISTER) {
        unsigned index = gpr(e, h->rm, R_T2, false);
        unsigned ext = h->word >> 13 & 7;
        if (h->address_mode == C64_ADDR_REGISTER && (ext == C64_UXTW || ext == C64_SXTW))
            rv_extend(e, delta, index, 32, ext == C64_SXTW);
        else
            rv_move(e, delta, index);
        if (h->shift)
            rv_shift_i(e, delta, delta, h->shift, C64_SHIFT_LSL);
    } else
        rv_li(e, delta, h->offset);
    rv_alu(e, R_A2, 0, base, delta, 0);
    rv_move(e, R_A1, h->address_mode == C64_ADDR_POST ? base : R_A2);
}
/* R_A1 holds the guest address, R_A2 the updated base. Guard both endpoints
   before touching any byte or destination register, including paired transfers. */
static void direct_address(rv_emitter *e, const c64_helper *h, unsigned i) {
    uint32_t fail[5];
    unsigned n = 0;
    unsigned total = (unsigned)h->count * h->size;
    rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
    fail[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
    if (total > 1) {
        rv_addi(e, R_T0, R_A1, (int)total - 1);
        rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
        fail[n++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
    }
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm, direct.permissions)));
    fail[n++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
    rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
    rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
    if (!h->load)
        fail[n++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
    rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, h->load ? C64_PERM_READ : C64_PERM_WRITE | C64_PERM_EXEC));
    rv_li(e, R_T1, h->load ? C64_PERM_READ : C64_PERM_WRITE);
    uint32_t ok = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
    for (unsigned k = 0; k < n; ++k)
        rv_bind(e, fail[k], rv_offset(e));
    slow(e, i);
    rv_bind(e, ok, rv_offset(e));
    if (rv_has(e, C64_BIASED)) {
        rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
        rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
    } else
        rv_move(e, R_A0, R_A1);
}
static void checked_address(rv_emitter *e, const c64_helper *h, unsigned i) {
    rv_vector_flush(e);
    address(e, h);
    uint32_t hi_done = UINT32_MAX;
    if (!e->art->key.exact) {
        /* Inline hi_tlb fast path avoids saving 20 registers and calling C on
           high-VA SIMD traffic (e.g. FEX x28 XMM state and V8 high-VA buffers). */
        uint32_t miss[6];
        unsigned nm = 0;
        unsigned total = (unsigned)h->size * h->count;
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
        miss[nm++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
        rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
        if (total > 1) {
            rv_addi(e, R_T1, R_A1, (int)total - 1);
            rv_shift_i(e, R_T1, R_T1, 12, C64_SHIFT_LSR);
            miss[nm++] = rv_edge(e, rv_b(1, R_T1, R_A3, 0));
        }
        rv_shift_i(e, R_T1, R_A3, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
        rv_shift_i(e, R_T1, R_T1, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
        rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, tag)));
        rv_shift_i(e, R_T2, R_A3, 2, C64_SHIFT_LSL);
        rv_alu(e, R_T1, 4, R_T1, R_T2, 0);
        rv_shift_i(e, R_T2, R_T1, 2, C64_SHIFT_LSR);
        miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
        rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, h->load ? 1 : 2));
        miss[nm++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
        if (!h->load) {
            rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
            rv_put(e, rv_i(RV_LOAD, R_T2, 6, R_T2, offsetof(c64_reservation, size)));
            miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
            rv_put(e, rv_i(RV_LOAD, R_T2, 3, rv_ctx(e), offsetof(c64_guest_context, exclusive_address)));
            miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
        }
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, host)));
        rv_alu(e, R_A0, 0, R_T1, R_A1, 0);
        hi_done = rv_edge(e, rv_j(0, 0));
        for (unsigned k = 0; k < nm; ++k)
            rv_bind(e, miss[k], rv_offset(e));
    }
    /* Save the computed writeback in a2's normal call-save slot. The spill
       slots can hold live scalar values across this vector instruction. */
    rv_call_preserve(e, false);
    rv_li(e, R_A2, (unsigned)h->size * h->count + (h->load ? 0u : 256u));
    rv_move(e, R_A0, R_FRAME);
    rv_addi(e, R_T0, R_T4, -1);
    rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vector_address)));
    rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
    rv_call_preserve(e, true);
    rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
    rv_addi(e, R_T4, R_T4, 1);
    e->q_loaded = e->q_size = 0;
    uint32_t ok = rv_edge(e, rv_b(1, R_A0, 0, 0));
    slow(e, i);
    rv_bind(e, ok, rv_offset(e));
    if (hi_done != UINT32_MAX)
        rv_bind(e, hi_done, rv_offset(e));
}
static void flush_one(rv_emitter *e, unsigned q) {
    if (e->q_dirty & bit(q)) {
        if (!e->q_size)
            config(e, 1);
        context_mem(e, true, q);
        e->q_dirty &= ~bit(q);
    }
}
static void vec_deopt(rv_emitter *e, struct rv_vec_cold *vc, const c64_helper *h, unsigned i, unsigned k) {
    if (!vc)
        return;
    if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS) {
        e->status = C64_ERR_CAPACITY;
        return;
    }
    uint32_t idx = e->art->deopt_count++;
    ++e->faults;
    e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
                                      .instruction = i,
                                      .element = k,
                                      .access = h->load ? C64_ACCESS_READ : C64_ACCESS_WRITE,
                                      .size = h->size,
                                      .reason = C64_DEOPT_MEMORY,
                                      .frontier = k ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION,
                                      .resume = C64_RESUME_GUEST_FAULT};
    vc->deopt[vc->deopt_count++] = idx;
}
void rv_vector_cold(rv_emitter *e) {
    for (uint32_t c = 0; c < e->vec_cold_count; ++c) {
        const struct rv_vec_cold *vc = &e->vec_cold[c];
        uint32_t slow_off = rv_offset(e);
        for (uint32_t k = 0; k < vc->fail_count; ++k)
            rv_bind(e, vc->fail[k], slow_off);
        for (uint32_t k = 0; k < vc->deopt_count; ++k) {
            e->art->deopts[vc->deopt[k]].slow = slow_off;
            e->art->deopts[vc->deopt[k]].recovery = slow_off;
        }
        if (vc->sync_exit) {
            if (e->defer_mutation)
                rv_addi(e, R_T4, R_T4, 1);
            flush_deferred_zext(e, vc->origin, true);
            rv_fault_defer_flags_origin(e, vc->origin + 1);
            rv_capsule_transfer(e, false);
            if (!rv_no_budget_count(e))
                rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin - 1));
            rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value + 4);
            rv_li(e, R_A2, e->unit->entry.value);
            rv_li(e, R_A0, C64_EXIT_BLOCK | ((uint64_t)(vc->origin + 1) << 8));
            rv_chain_return(e);
            continue;
        }
        if (e->defer_mutation)
            rv_addi(e, R_T4, R_T4, 1);
        flush_deferred_zext(e, vc->origin, false);
        rv_vector_cold_state(e, vc->q_dirty, vc->f_dirty, vc->f_double, vc->flush_fflags);
        rv_fault_defer_flags_origin(e, vc->origin);
        rv_capsule_transfer(e, false);
        if (!rv_no_budget_count(e))
            rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin));
        rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value);
        rv_li(e, R_A2, e->unit->entry.value);
        rv_li(e, R_A0, C64_GUARD_EXIT);
        rv_chain_return(e);
        if (vc->has_hi_tlb) {
            rv_bind(e, vc->hi_tlb_br, rv_offset(e));
            unsigned r_tbl = vc->hi_tlb_keep_t0 ? R_T1 : R_T0;
            unsigned r_idx = vc->hi_tlb_keep_t0 ? R_T2 : R_T1;
            unsigned r_tmp = vc->hi_tlb_keep_t0 ? R_A3 : R_T2;
            rv_put(e, rv_i(RV_LOAD, r_tbl, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
            rv_bind(e, rv_edge(e, rv_b(0, r_tbl, 0, 0)), slow_off);
            rv_shift_i(e, R_A2, R_A1, 12, C64_SHIFT_LSR);
            rv_shift_i(e, r_idx, R_A2, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
            rv_shift_i(e, r_idx, r_idx, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
            rv_alu(e, r_tbl, 0, r_tbl, r_idx, 0);
            rv_put(e, rv_i(RV_LOAD, r_idx, 3, r_tbl, offsetof(c64_hi_tlb_entry, tag)));
            rv_shift_i(e, r_tmp, R_A2, 2, C64_SHIFT_LSL);
            rv_alu(e, r_idx, 4, r_idx, r_tmp, 0);
            rv_shift_i(e, r_tmp, r_idx, 2, C64_SHIFT_LSR);
            rv_bind(e, rv_edge(e, rv_b(1, r_tmp, 0, 0)), slow_off);
            rv_put(e, rv_i(RV_IMM, r_idx, 7, r_idx, vc->hi_tlb_write ? 2 : 1));
            rv_bind(e, rv_edge(e, rv_b(0, r_idx, 0, 0)), slow_off);
            rv_put(e, rv_i(RV_LOAD, R_A2, 3, r_tbl, offsetof(c64_hi_tlb_entry, host)));
            rv_alu(e, R_A2, 0, R_A2, R_A1, 0);
            rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->hi_tlb_resume);
        }
    }
}
static void memory(rv_emitter *e, const c64_helper *h, unsigned i) {
    bool direct = rv_has(e, C64_DIRECT_VA);
    bool fast_guard = direct && rv_has(e, C64_GUARD);
    bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
    struct rv_vec_cold *vc = nullptr;
    /* Prepare operand registers before recording cold state so any fault
       or guard exit sees consistent architectural pre-instruction values. */
    uint32_t pre_overwritten = 0;
    if (fast_guard) {
        if (h->lane) {
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                flush_scalar_one(e, q);
                flush_one(e, q);
            }
        } else if (is_ldst || h->size == 16) {
            if (h->load) {
                unsigned limit = is_ldst ? h->count : h->count - 1u;
                for (unsigned k = 0; k < limit; ++k) {
                    unsigned q = c64_transfer_register(h, k);
                    flush_one(e, q);
                    flush_scalar_one(e, q);
                    pre_overwritten |= bit(q);
                }
            } else {
                for (unsigned k = 0; k < h->count; ++k) {
                    unsigned q = c64_transfer_register(h, k);
                    if (q < 8 && (e->f_dirty & bit(q))) {
                        flush_scalar_one(e, q);
                        e->q_loaded &= ~bit(q);
                    }
                }
                config(e, 1);
                for (unsigned k = 0; k < h->count; ++k)
                    load(e, c64_transfer_register(h, k));
            }
        } else if (h->id != C64_H_LD1R && !h->load) {
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
                                (e->f_loaded & bit(q)) &&
                                (bool)(e->f_double & bit(q)) == (h->size == 8);
                if (!cached_f) {
                    flush_scalar_one(e, q);
                    flush_one(e, q);
                }
            }
        }
        if (e->vec_cold_count == C64_BLOCK_INSNS) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        vc = &e->vec_cold[e->vec_cold_count++];
        *vc = (struct rv_vec_cold){.origin = i,
                                   .q_dirty = e->q_dirty & ~pre_overwritten,
                                   .f_dirty = (uint8_t)(e->f_dirty & ~pre_overwritten),
                                   .f_double = e->f_double,
                                   .flush_fflags = e->fflags_pending || e->loop_defers_fflags,
                                   .defer_flag = needs_defer_flag(e, i)};
        bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
        unsigned total = (unsigned)h->count * h->size;
        bool simple_off = !h->register_post && h->address_mode != C64_ADDR_REGISTER &&
                          h->offset <= 2047;
        bool gpr_checked = simple_off && (e->checked_gpr & bit(h->rn)) != 0;
        bool page_safe = h->load ||
                         (skip_gen && (h->count <= 1 ||
                                       (gpr_checked && (e->aligned_bases & bit(h->rn)) &&
                                        total <= e->alignment &&
                                        (h->offset & ((uint64_t)total - 1)) == 0)));
        if (gpr_checked && page_safe && !writeback(h) && !rv_has(e, C64_BIASED) &&
            (h->load || skip_gen)) {
            unsigned base = gpr(e, h->rn, R_A0, true);
            if (h->size < 16 && !is_ldst && !h->lane && h->id != C64_H_LD1R && h->count <= 2 &&
                h->offset + (uint64_t)total <= 2047) {
                /* Direct-offset scalar/pair FP access off an already-guarded base. */
                int base_disp = (int)h->offset;
                unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
                if (h->load) {
                    if (h->count == 1 && (h->size == 4 || h->size == 8) &&
                        c64_transfer_register(h, 0) < 8) {
                        unsigned q = c64_transfer_register(h, 0);
                        vec_deopt(e, vc, h, i, 0);
                        rv_put(e, rv_i(RV_FLOAD, 10u + q, h->size == 8 ? 3u : 2u, base, base_disp));
                        e->q_loaded &= ~bit(q);
                        e->q_dirty &= ~bit(q);
                        e->f_loaded |= (uint8_t)bit(q);
                        e->f_dirty |= (uint8_t)bit(q);
                        if (h->size == 8)
                            e->f_double |= (uint8_t)bit(q);
                        else
                            e->f_double &= (uint8_t)~bit(q);
                        e->f_ever_used = true;
                    } else {
                        for (unsigned k = 0; k < h->count; ++k) {
                            vec_deopt(e, vc, h, i, k);
                            rv_put(e, rv_i(RV_LOAD, k ? R_T1 : R_T0, w == 3 ? 3u : w + 4u, base,
                                           base_disp + (int)(k * h->size)));
                        }
                        for (unsigned k = 0; k < h->count; ++k) {
                            unsigned q = c64_transfer_register(h, k);
                            int voff = vec_offset(q);
                            rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), k ? R_T1 : R_T0, voff));
                            rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
                            e->q_loaded &= ~bit(q);
                            e->q_dirty &= ~bit(q);
                            if (q < 8) {
                                e->f_loaded &= (uint8_t)~bit(q);
                                e->f_dirty &= (uint8_t)~bit(q);
                            }
                        }
                    }
                } else {
                    for (unsigned k = 0; k < h->count; ++k) {
                        unsigned q = c64_transfer_register(h, k);
                        bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
                                        (e->f_loaded & bit(q)) &&
                                        (bool)(e->f_double & bit(q)) == (h->size == 8);
                        if (cached_f) {
                            vec_deopt(e, vc, h, i, k);
                            rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, base, 10u + q,
                                           base_disp + (int)(k * h->size)));
                        } else {
                            int voff = vec_offset(q);
                            flush_scalar_one(e, q);
                            flush_one(e, q);
                            rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
                            vec_deopt(e, vc, h, i, k);
                            rv_put(e, rv_s(RV_STORE, w, base, R_T0,
                                           base_disp + (int)(k * h->size)));
                        }
                    }
                    if (!e->defer_mutation)
                        rv_addi(e, R_T4, R_T4, 1);
                }
                rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
                                    : offsetof(c64_native_frame, direct_stores));
                return;
            }
            if (h->offset)
                rv_addi(e, R_A0, base, (int)h->offset);
            else
                rv_move(e, R_A0, base);
        } else {
            address(e, h);
            if (!gpr_checked) {
                rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
                vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            }
            if (!page_safe) {
                rv_addi(e, R_T0, R_A1, (int)total - 1);
                rv_alu(e, R_T0, 4, R_T0, R_A1, 0);
                if (rv_has(e, C64_ZBS))
                    rv_put(e, rv_scalar(RV_BEXTI, R_T0, R_T0, 12));
                else
                    rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
                vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            }
            if (!h->load && !skip_gen) {
                rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
                vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
            }
            if (rv_has(e, C64_BIASED)) {
                rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
                rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
            } else
                rv_move(e, R_A0, R_A1);
        }
    } else if (direct) {
        address(e, h);
        direct_address(e, h, i);
    } else
        checked_address(e, h, i);
    static const unsigned load_tmps[4] = {R_T0, R_T1, R_T2, R_A3};
    if (h->id == C64_H_LD1R) {
        unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
        for (unsigned k = 0; k < h->count; ++k) {
            vec_deopt(e, vc, h, i, k);
            rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
                           (int)(k * h->size)));
        }
        for (unsigned k = 0; k < h->count; ++k) {
            unsigned q = c64_transfer_register(h, k);
            config(e, h->size);
            op(e, 23, VX, q, 0, load_tmps[k]);
            if (h->length == 8) {
                config(e, 8);
                op(e, 16, MVV, R_T0, q, 0);
                op(e, 23, VI, q, 0, 0);
                op(e, 16, MVX, q, 0, R_T0);
            }
            e->q_dirty |= bit(q);
            e->q_loaded |= bit(q);
            if (q < 8) {
                e->f_loaded &= (uint8_t)~bit(q);
                e->f_dirty &= (uint8_t)~bit(q);
            }
        }
    } else if (h->lane) {
        unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
        int lane_disp = (int)(h->lane_index * h->size);
        if (h->load) {
            /* Flush dirty vector/FP state before loading into load_tmps[0] (R_T0),
               since flush_one() uses R_T0 as its context address scratch register. */
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                flush_scalar_one(e, q);
                flush_one(e, q);
            }
            for (unsigned k = 0; k < h->count; ++k) {
                vec_deopt(e, vc, h, i, k);
                rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
                               (int)(k * h->size)));
            }
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), load_tmps[k], vec_offset(q) + lane_disp));
                e->q_loaded &= ~bit(q);
                e->q_dirty &= ~bit(q);
                if (q < 8) {
                    e->f_loaded &= (uint8_t)~bit(q);
                    e->f_dirty &= (uint8_t)~bit(q);
                }
            }
        } else {
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                flush_scalar_one(e, q);
                flush_one(e, q);
                rv_put(e, rv_i(RV_LOAD, R_T0, w == 3 ? 3u : w + 4u, rv_ctx(e),
                               vec_offset(q) + lane_disp));
                vec_deopt(e, vc, h, i, k);
                rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
            }
        }
    } else if (is_ldst) {
        unsigned elem = 1u << ((h->word >> 10) & 3u);
        if (elem > 1) {
            /* Strict-alignment RVV cores (e.g. X60) raise SIGBUS (BUS_ADRALN)
               on vlseg/vsseg when the effective address is not elem-aligned. */
            rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)(elem - 1)));
            if (vc) {
                vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            } else {
                uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
                slow(e, i);
                rv_bind(e, aligned_ok, rv_offset(e));
            }
        }
        if (!h->load) {
            config(e, 1);
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                if (q < 8 && (e->f_dirty & bit(q))) {
                    flush_scalar_one(e, q);
                    e->q_loaded &= ~bit(q);
                }
                load(e, q);
            }
        }
        if (h->size == 8) {
            rv_put(e, m1_half_config(elem));
            e->q_size = 0;
        } else {
            config(e, elem);
        }
        vec_deopt(e, vc, h, i, 0);
        rv_put(e, rv_vseg(!h->load, h->count, elem, h->rd, R_A0));
        if (h->load) {
            if (h->size == 8) {
                config(e, 8);
                for (unsigned k = 0; k < h->count; ++k) {
                    unsigned q = h->rd + k;
                    op(e, 16, MVV, R_T0, q, 0);
                    op(e, 23, VI, q, 0, 0);
                    op(e, 16, MVX, q, 0, R_T0);
                }
            }
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = h->rd + k;
                e->q_dirty |= bit(q);
                e->q_loaded |= bit(q);
                if (q < 8) {
                    e->f_loaded &= (uint8_t)~bit(q);
                    e->f_dirty &= (uint8_t)~bit(q);
                }
            }
        }
    } else if (h->size < 16) {
        unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
        if (h->load) {
            if (h->count == 1 && (h->size == 4 || h->size == 8) &&
                c64_transfer_register(h, 0) < 8) {
                unsigned q = c64_transfer_register(h, 0);
                vec_deopt(e, vc, h, i, 0);
                rv_put(e, rv_i(RV_FLOAD, 10u + q, h->size == 8 ? 3u : 2u, R_A0, 0));
                e->q_loaded &= ~bit(q);
                e->q_dirty &= ~bit(q);
                e->f_loaded |= (uint8_t)bit(q);
                e->f_dirty |= (uint8_t)bit(q);
                if (h->size == 8)
                    e->f_double |= (uint8_t)bit(q);
                else
                    e->f_double &= (uint8_t)~bit(q);
                e->f_ever_used = true;
            } else {
                for (unsigned k = 0; k < h->count; ++k) {
                    vec_deopt(e, vc, h, i, k);
                    rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
                                   (int)(k * h->size)));
                }
                for (unsigned k = 0; k < h->count; ++k) {
                    unsigned q = c64_transfer_register(h, k);
                    int voff = vec_offset(q);
                    rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), load_tmps[k], voff));
                    rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
                    e->q_loaded &= ~bit(q);
                    e->q_dirty &= ~bit(q);
                    if (q < 8) {
                        e->f_loaded &= (uint8_t)~bit(q);
                        e->f_dirty &= (uint8_t)~bit(q);
                    }
                }
            }
        } else {
            for (unsigned k = 0; k < h->count; ++k) {
                unsigned q = c64_transfer_register(h, k);
                bool cached_f = q < 8 && (h->size == 4 || h->size == 8) &&
                                (e->f_loaded & bit(q)) &&
                                (bool)(e->f_double & bit(q)) == (h->size == 8);
                if (cached_f) {
                    vec_deopt(e, vc, h, i, k);
                    rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, R_A0, 10u + q,
                                   (int)(k * h->size)));
                } else {
                    int voff = vec_offset(q);
                    flush_scalar_one(e, q);
                    flush_one(e, q);
                    rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
                    vec_deopt(e, vc, h, i, k);
                    rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
                }
            }
        }
    } else {
        config(e, 1);
        for (unsigned k = 0; k < h->count; ++k) {
            unsigned q = c64_transfer_register(h, k);
            if (!h->load) {
                if (q < 8 && (e->f_dirty & bit(q))) {
                    flush_scalar_one(e, q);
                    e->q_loaded &= ~bit(q);
                }
                load(e, q);
            }
            if (k)
                rv_addi(e, R_A0, R_A0, 16);
            vec_deopt(e, vc, h, i, k);
            rv_put(e, rv_vmem(!h->load, 1, q, R_A0));
            if (h->load) {
                e->q_dirty |= bit(q);
                e->q_loaded |= bit(q);
                if (q < 8) {
                    e->f_loaded &= (uint8_t)~bit(q);
                    e->f_dirty &= (uint8_t)~bit(q);
                }
            }
        }
    }
    if (direct && !h->load) {
        if (!((rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact)) {
            rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, generations)));
            rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
            rv_alu(e, R_A0, 0, R_A0, R_A3, 0);
            rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T4, 0));
        }
        if (!e->defer_mutation)
            rv_addi(e, R_T4, R_T4, 1);
    }
    if (writeback(h))
        write_gpr(e, h->rn, R_A2);
    if (direct)
        rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
                            : offsetof(c64_native_frame, direct_stores));
}

static void reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved) {
    unsigned tmp = scratch(e, &reserved);
    if (h->length == 8 && h->id != C64_H_ADDP_SCALAR) {
        rv_put(e, half_config(size));
        e->q_size = 0;
    }
    op(e, 23, VI, tmp, 0, h->id == C64_H_UMINV ? 31u : 0u);
    unsigned fn = h->id == C64_H_UMINV ? 4 : h->id == C64_H_UMAXV ? 6 : 0;
    op(e, fn, MVV, tmp, h->rn, tmp);
    op(e, 16, MVV, R_A0, tmp, 0); /* vmv.x.s */
    config(e, size);
    op(e, 23, VI, h->rd, 0, 0);
    op(e, 16, MVX, h->rd, 0, R_A0); /* vmv.s.x leaves the other lanes zero */
}
static void pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned idx = scratch(e, &reserved), odd = scratch(e, &reserved);
    unsigned a = scratch(e, &reserved), b = scratch(e, &reserved), t = scratch(e, &reserved);
    unsigned fn = h->id == C64_H_UMAXP ? 6 : h->id == C64_H_UMINP ? 4 : 0;
    op(e, 20, MVV, idx, 0, 17); /* vid.v */
    op(e, 37, VI, idx, idx, 1);
    rv_li(e, R_A0, 1);
    op(e, 23, VX, odd, 0, R_A0);
    op(e, 0, VV, odd, odd, idx);
    op(e, 12, VV, a, h->rn, idx);
    op(e, 12, VV, t, h->rn, odd);
    op(e, fn, VV, a, a, t);
    op(e, 12, VV, b, h->rm, idx);
    op(e, 12, VV, t, h->rm, odd);
    op(e, fn, VV, b, b, t);
    op(e, 14, VI, a, b, h->length / (2u * h->size));
    op(e, 23, VV, h->rd, 0, a);
}
static void unzip(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned index = scratch(e, &reserved), first = scratch(e, &reserved), second = scratch(e, &reserved);
    op(e, 20, MVV, index, 0, 17); /* vid.v */
    op(e, 37, VI, index, index, 1);
    if (h->id == C64_H_UZP2)
        op(e, 0, VI, index, index, 1);
    op(e, 12, VV, first, h->rn, index);
    op(e, 12, VV, second, h->rm, index);
    op(e, 14, VI, first, second, h->length / (2u * h->size));
    op(e, 23, VV, h->rd, 0, first);
}

static struct rv_vec_cold *alloc_vec_cold(rv_emitter *e, unsigned i) {
    if (e->vec_cold_count == C64_BLOCK_INSNS) {
        e->status = C64_ERR_CAPACITY;
        return nullptr;
    }
    struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
    *vc = (struct rv_vec_cold){.origin = i,
                               .q_dirty = e->q_dirty,
                               .f_dirty = e->f_dirty,
                               .f_double = e->f_double,
                               .flush_fflags = e->fflags_pending || e->loop_defers_fflags,
                               .defer_flag = needs_defer_flag(e, i)};
    return vc;
}

static void flush_vxsat_or(rv_emitter *e, unsigned extra) {
    rv_put(e, rv_csr(R_T0, 1, 0, 0x009)); /* csrrw t0, vxsat, x0 */
    if (extra)
        rv_alu(e, R_T0, 6, R_T0, extra, 0);
    uint32_t ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
    rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
    rv_li(e, R_T1, 1u << 27);
    rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
    rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
    rv_bind(e, ok, rv_offset(e));
}

static void narrow_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size, bits = size * 8u;
    bool upper = h->length == 16;
    unsigned dst = upper ? scratch(e, &reserved) : d;
    if (h->id == C64_H_XTN) {
        rv_put(e, half_config(size));
        op(e, 44, VI, dst, n, 0); /* vnsrl.wi */
        e->q_size = 0;
    } else if (h->id == C64_H_SHRN) {
        unsigned src = n;
        unsigned sh = h->shift;
        if (h->word & bit(11)) {
            /* RSHRN/RSHRN2: exact rounding shift right at 2*size, then truncate. */
            src = scratch(e, &reserved);
            config(e, 2u * size);
            rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, 42, VX, src, n, R_A0); /* vssrl.vx */
            } else {
                op(e, 42, VI, src, n, sh); /* vssrl.vi */
            }
            sh = 0;
        }
        rv_put(e, half_config(size));
        if (sh >= 32u) {
            rv_li(e, R_A0, sh);
            op(e, 44, VX, dst, src, R_A0);
        } else {
            op(e, 44, VI, dst, src, sh);
        }
        e->q_size = 0;
    } else if (h->id == C64_H_ADDHN) {
        unsigned t = scratch(e, &reserved);
        config(e, 2u * size);
        op(e, (h->word & bit(13)) ? 2u : 0u, VV, t, n, m); /* vsub.vv / vadd.vv */
        if (h->word & bit(29)) {
            rv_li(e, R_A0, UINT64_C(1) << (bits - 1u));
            op(e, 0, VX, t, t, R_A0); /* vadd.vx + half */
        }
        rv_put(e, half_config(size));
        if (bits >= 32u) {
            rv_li(e, R_A0, bits);
            op(e, 44, VX, dst, t, R_A0);
        } else {
            op(e, 44, VI, dst, t, bits);
        }
        e->q_size = 0;
    } else if (h->id == C64_H_QXTN) {
        bool unsign = (h->word & bit(29)) != 0;
        bool sqxtun = ((h->word >> 13) & 3u) == 1u;
        if (sqxtun) {
            unsigned tmp = scratch(e, &reserved), mask = scratch(e, &reserved);
            config(e, 2u * size);
            op(e, 27, VX, mask, n, 0); /* vmslt.vx mask, n, 0 */
            op(e, 16, MVV, R_A1, mask, 16); /* vcpop.m a1, mask */
            op(e, 7, VX, tmp, n, 0); /* vmax.vx tmp, n, 0 */
            rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
            rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
            rv_put(e, half_config(size));
            op(e, 46, VI, dst, tmp, 0); /* vnclipu.wi */
            e->q_size = 0;
            flush_vxsat_or(e, R_A1);
        } else {
            rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
            rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
            rv_put(e, half_config(size));
            op(e, unsign ? 46u : 47u, VI, dst, n, 0); /* vnclipu.wi / vnclip.wi */
            e->q_size = 0;
            flush_vxsat_or(e, 0);
        }
    } else { /* C64_H_QSHRN */
        bool round = (h->word & bit(11)) != 0;
        bool dst_unsign = (h->word & bit(29)) != 0;
        bool src_unsign = dst_unsign && ((h->word & bit(12)) != 0);
        unsigned sh = h->shift;
        if (dst_unsign && !src_unsign) {
            unsigned tmp = scratch(e, &reserved), mask = scratch(e, &reserved);
            config(e, 2u * size);
            if (round)
                rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
            unsigned sfn = round ? 43u : 41u; /* vssra / vsra */
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, sfn, VX, tmp, n, R_A0);
            } else {
                op(e, sfn, VI, tmp, n, sh);
            }
            op(e, 27, VX, mask, tmp, 0); /* vmslt.vx mask, tmp, 0 */
            op(e, 16, MVV, R_A1, mask, 16);
            op(e, 7, VX, tmp, tmp, 0); /* vmax.vx tmp, tmp, 0 */
            rv_put(e, rv_csr(0, 5, 2, 0x00a)); /* vxrm = rdn */
            rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
            rv_put(e, half_config(size));
            op(e, 46, VI, dst, tmp, 0); /* vnclipu.wi */
            e->q_size = 0;
            flush_vxsat_or(e, R_A1);
        } else {
            rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a));
            rv_put(e, rv_csr(0, 5, 0, 0x009));
            rv_put(e, half_config(size));
            unsigned fn = src_unsign ? 46u : 47u; /* vnclipu / vnclip */
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, fn, VX, dst, n, R_A0);
            } else {
                op(e, fn, VI, dst, n, sh);
            }
            e->q_size = 0;
            flush_vxsat_or(e, 0);
        }
    }
    if (upper) {
        config(e, 8);
        op(e, 14, VI, d, dst, 1); /* vslideup.vi d, dst, 1 */
    }
}

static void widen_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, m = h->rm;
    unsigned skip = h->length == 16 ? 8u / h->size : 0;
    bool unsign = (h->word & bit(29)) != 0;
    if (h->id == C64_H_UADDW) {
        if (skip || m == d) {
            m = scratch(e, &reserved);
            op(e, 15, VI, m, h->rm, skip);
        }
        rv_put(e, half_config(h->size));
        bool sub = (h->word & bit(13)) != 0;
        unsigned fn = sub ? (unsign ? 54u : 55u) : (unsign ? 52u : 53u); /* vwsubu/vwsub/vwaddu/vwadd .wv */
        op(e, fn, MVV, d, n, m);
        e->q_size = 0;
        config(e, 2u * h->size);
        return;
    }
    if (h->id == C64_H_UABDL || h->id == C64_H_ABAL) {
        unsigned hi = scratch(e, &reserved), lo = scratch(e, &reserved);
        op(e, unsign ? 6u : 7u, VV, hi, n, m); /* vmaxu / vmax */
        op(e, unsign ? 4u : 5u, VV, lo, n, m); /* vminu / vmin */
        if (skip) {
            op(e, 15, VI, hi, hi, skip);
            op(e, 15, VI, lo, lo, skip);
        }
        unsigned dst = h->id == C64_H_ABAL ? scratch(e, &reserved) : d;
        rv_put(e, half_config(h->size));
        op(e, unsign ? 50u : 51u, MVV, dst, hi, lo); /* vwsubu.vv / vwsub.vv */
        e->q_size = 0;
        config(e, 2u * h->size);
        if (h->id == C64_H_ABAL)
            op(e, 0, VV, d, d, dst);
        return;
    }
    if (skip || n == d) {
        n = scratch(e, &reserved);
        op(e, 15, VI, n, h->rn, skip);
    }
    if (m == h->rn)
        m = n;
    else if (skip || m == d) {
        m = scratch(e, &reserved);
        op(e, 15, VI, m, h->rm, skip);
    }
    if (h->id == C64_H_UMLAL && (h->word & bit(13))) {
        /* UMLSL / SMLSL: multiply long into scratch then subtract from d. */
        unsigned p = scratch(e, &reserved);
        rv_put(e, half_config(h->size));
        op(e, unsign ? 56u : 59u, MVV, p, n, m);
        e->q_size = 0;
        config(e, 2u * h->size);
        op(e, 2, VV, d, d, p);
        return;
    }
    rv_put(e, half_config(h->size));
    unsigned fn;
    switch (h->id) {
    case C64_H_UMLAL: fn = unsign ? 60u : 61u; break; /* vwmaccu.vv / vwmacc.vv */
    case C64_H_UMULL: fn = 56u; break;                /* vwmulu.vv */
    case C64_H_SMULL: fn = 59u; break;                /* vwmul.vv */
    case C64_H_UADDL: fn = unsign ? 48u : 49u; break; /* vwaddu.vv / vwadd.vv */
    default: fn = unsign ? 50u : 51u; break;          /* C64_H_SSUBL: vwsubu.vv / vwsub.vv */
    }
    op(e, fn, MVV, d, n, m);
    e->q_size = 0;
    config(e, 2u * h->size);
}

static void elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, m = h->rm;
    if (h->id == C64_H_QDMULH || h->id == C64_H_QDMULH_ELEM) {
        bool round = h->id == C64_H_QDMULH ? ((h->word & bit(29)) != 0)
                                           : ((h->word & bit(12)) != 0);
        unsigned rhs = m;
        if (h->id == C64_H_QDMULH_ELEM) {
            rhs = scratch(e, &reserved);
            op(e, 12, VI, rhs, m, h->lane_index); /* vrgather.vi */
        }
        rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a)); /* vxrm = rnu / rdn */
        rv_put(e, rv_csr(0, 5, 0, 0x009));               /* vxsat = 0 */
        if (h->length == 8) {
            rv_put(e, m1_half_config(h->size));
            e->q_size = 0;
        }
        op(e, 39, VV, d, n, rhs); /* vsmul.vv */
        flush_vxsat_or(e, 0);
        return;
    }
    unsigned rhs = scratch(e, &reserved);
    op(e, 12, VI, rhs, m, h->lane_index); /* vrgather.vi */
    if (h->word & bit(13)) {
        /* Widening UMULL/SMULL/UMLAL/SMLAL/UMLSL/SMLSL by element. */
        unsigned skip = h->length == 16 ? 8u / h->size : 0;
        bool unsign = (h->word & bit(29)) != 0;
        if (skip || n == d) {
            n = scratch(e, &reserved);
            op(e, 15, VI, n, h->rn, skip);
        }
        if (h->id == C64_H_MLA_ELEM && (h->word & bit(14))) {
            unsigned p = scratch(e, &reserved);
            rv_put(e, half_config(h->size));
            op(e, unsign ? 56u : 59u, MVV, p, n, rhs);
            e->q_size = 0;
            config(e, 2u * h->size);
            op(e, 2, VV, d, d, p);
        } else {
            rv_put(e, half_config(h->size));
            unsigned fn = h->id == C64_H_VMUL_ELEM ? (unsign ? 56u : 59u)
                                                   : (unsign ? 60u : 61u);
            op(e, fn, MVV, d, n, rhs);
            e->q_size = 0;
            config(e, 2u * h->size);
        }
        return;
    }
    if (h->id == C64_H_VMUL_ELEM)
        op(e, 37, MVV, d, n, rhs);
    else
        op(e, (h->word & bit(14)) ? 47u : 45u, MVV, d, n, rhs); /* vnmsac / vmacc */
}

static void permute_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, m = h->rm;
    if (h->id == C64_H_REV16 || h->id == C64_H_REV32 || h->id == C64_H_REV64) {
        unsigned box = h->id == C64_H_REV64 ? 8u : h->id == C64_H_REV32 ? 4u : 2u;
        unsigned per = box / h->size;
        unsigned idx = scratch(e, &reserved);
        unsigned out = d == n ? scratch(e, &reserved) : d;
        op(e, 20, MVV, idx, 0, 17); /* vid.v */
        op(e, 11, VI, idx, idx, per - 1u); /* vxor.vi */
        op(e, 12, VV, out, n, idx); /* vrgather.vv */
        if (out != d)
            op(e, 23, VV, d, 0, out);
        return;
    }
    if (h->id == C64_H_EXT) {
        unsigned imm = (h->word >> 11) & 15u;
        if (!imm) {
            if (d != n)
                op(e, 23, VV, d, 0, n);
            return;
        }
        unsigned t = scratch(e, &reserved);
        op(e, 15, VI, t, n, imm); /* vslidedown.vi */
        op(e, 14, VI, t, m, h->length - imm); /* vslideup.vi */
        op(e, 23, VV, d, 0, t);
        return;
    }
    /* ZIP1/ZIP2/TRN1/TRN2/TBL/TBX use v0 as the merge mask. Preserve v0 if live. */
    if (d != 0 && (e->q_dirty & 1u))
        context_mem(e, true, 0);
    reserved |= 1u;
    if (h->id == C64_H_TBL || h->id == C64_H_TBX) {
        unsigned nregs = h->second;
        unsigned v0_copy = 0;
        bool need_v0 = m == 0 || (h->id == C64_H_TBX && d == 0);
        for (unsigned r = 0; r < nregs; ++r)
            if (((n + r) & 31u) == 0)
                need_v0 = true;
        if (need_v0) {
            v0_copy = scratch(e, &reserved);
            op(e, 23, VV, v0_copy, 0, 0);
        }
        unsigned idx = (nregs > 1 || m == 0) ? scratch(e, &reserved) : m;
        if (nregs > 1)
            op(e, 23, VV, idx, 0, m == 0 ? v0_copy : m);
        else if (m == 0)
            idx = v0_copy;
        unsigned out = (d == 0 || h->id == C64_H_TBL) ? scratch(e, &reserved) : d;
        unsigned tmp = scratch(e, &reserved);
        if (h->id == C64_H_TBX) {
            unsigned d_src = d == 0 ? v0_copy : d;
            if (out != d_src)
                op(e, 23, VV, out, 0, d_src);
        } else {
            op(e, 23, VI, out, 0, 0);
        }
        e->q_loaded &= ~1u;
        e->q_dirty &= ~1u;
        for (unsigned r = 0; r < nregs; ++r) {
            unsigned reg = (n + r) & 31u;
            unsigned src = reg == 0 ? v0_copy : reg;
            op(e, 28, VI, 0, idx, 15); /* vmsleu.vi v0, idx, 15 */
            op(e, 12, VV, tmp, src, idx); /* vrgather.vv tmp, src, idx */
            rv_put(e, rv_vop(23, VV, out, out, tmp) & ~bit(25)); /* vmerge.vvm out, out, tmp, v0 */
            if (r + 1 < nregs)
                op(e, 0, VI, idx, idx, 16); /* vadd.vi idx, idx, -16 (5-bit signed 16 == -16) */
        }
        if (out != d)
            op(e, 23, VV, d, 0, out);
        return;
    }
    unsigned n_src = n, m_src = m;
    if (n == 0 || m == 0) {
        unsigned v0_copy = scratch(e, &reserved);
        op(e, 23, VV, v0_copy, 0, 0);
        if (n == 0)
            n_src = v0_copy;
        if (m == 0)
            m_src = v0_copy;
    }
    unsigned idx = scratch(e, &reserved), odd = scratch(e, &reserved);
    unsigned a = scratch(e, &reserved), b = scratch(e, &reserved);
    unsigned out = d == 0 ? scratch(e, &reserved) : d;
    op(e, 20, MVV, idx, 0, 17); /* vid.v */
    op(e, 9, VI, odd, idx, 1);
    e->q_loaded &= ~1u;
    e->q_dirty &= ~1u;
    op(e, 25, VI, 0, odd, 0); /* vmsne.vi v0, odd, 0 */
    if (h->id == C64_H_ZIP1 || h->id == C64_H_ZIP2) {
        op(e, 40, VI, idx, idx, 1); /* vsrl.vi idx, idx, 1 */
        if (h->id == C64_H_ZIP2)
            op(e, 0, VI, idx, idx, h->length / (2u * h->size));
    } else {
        op(e, 9, VI, idx, idx, 30); /* vand.vi idx, idx, -2 */
        if (h->id == C64_H_TRN2)
            op(e, 10, VI, idx, idx, 1); /* vor.vi idx, idx, 1 */
    }
    op(e, 12, VV, a, n_src, idx);
    op(e, 12, VV, b, m_src, idx);
    rv_put(e, rv_vop(23, VV, out, a, b) & ~bit(25)); /* vmerge.vvm out, a, b, v0 */
    if (out != d)
        op(e, 23, VV, d, 0, out);
}

static void shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, m = h->rm, size = h->size, bits = size * 8u;
    bool unsign = (h->word & bit(29)) != 0;
    bool round = (h->word & bit(12)) != 0;
    if (d != 0 && (e->q_dirty & 1u))
        context_mem(e, true, 0);
    reserved |= 1u;
    unsigned n_src = n, m_src = m;
    if (n == 0 || m == 0) {
        unsigned v0_copy = scratch(e, &reserved);
        op(e, 23, VV, v0_copy, 0, 0);
        if (n == 0)
            n_src = v0_copy;
        if (m == 0)
            m_src = v0_copy;
    }
    unsigned sh = size == 1 ? m_src : scratch(e, &reserved);
    unsigned left = scratch(e, &reserved), right = scratch(e, &reserved);
    unsigned r = scratch(e, &reserved), zero = scratch(e, &reserved);
    unsigned out = d == 0 ? scratch(e, &reserved) : d;
    e->q_loaded &= ~1u;
    e->q_dirty &= ~1u;
    if (size > 1) {
        rv_li(e, R_A0, bits - 8u);
        op(e, 37, VX, sh, m_src, R_A0); /* vsll.vx */
        op(e, 41, VX, sh, sh, R_A0);    /* vsra.vx */
    }
    op(e, 23, VI, zero, 0, 0);
    op(e, 37, VV, left, n_src, sh); /* vsll.vv */
    rv_li(e, R_A0, bits);
    op(e, 27, VX, 0, sh, R_A0); /* vmslt.vx v0, sh, bits */
    rv_put(e, rv_vop(23, VV, left, zero, left) & ~bit(25));
    op(e, 3, VI, r, sh, 0); /* vrsub.vi r, sh, 0 => r = -sh */
    if (!round) {
        if (unsign) {
            op(e, 40, VV, right, n_src, r); /* vsrl.vv */
            op(e, 26, VX, 0, r, R_A0);      /* vmsltu.vx v0, r, bits */
            rv_put(e, rv_vop(23, VV, right, zero, right) & ~bit(25));
        } else {
            rv_li(e, R_A1, bits - 1u);
            op(e, 4, VX, r, r, R_A1);       /* vminu.vx r, r, bits - 1 */
            op(e, 41, VV, right, n_src, r); /* vsra.vv */
        }
    } else {
        rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
        op(e, unsign ? 42u : 43u, VV, right, n_src, r); /* vssrl.vv / vssra.vv */
        op(e, 26, VX, 0, r, R_A0);                      /* vmsltu.vx v0, r, bits */
        rv_put(e, rv_vop(23, VV, right, zero, right) & ~bit(25));
        if (unsign) {
            unsigned t = scratch(e, &reserved);
            rv_li(e, R_A1, bits - 1u);
            op(e, 40, VX, t, n_src, R_A1); /* (n >> (bits - 1)) & 1 */
            op(e, 24, VX, 0, r, R_A0);     /* vmseq.vx v0, r, bits */
            rv_put(e, rv_vop(23, VV, right, right, t) & ~bit(25));
        }
    }
    op(e, 27, VX, 0, sh, 0); /* vmslt.vx v0, sh, 0 */
    rv_put(e, rv_vop(23, VV, out, left, right) & ~bit(25));
    if (out != d)
        op(e, 23, VV, d, 0, out);
}

static void vfrint_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
    unsigned d = h->rd, n = h->rn, size = h->size;
    unsigned rm;
    if (h->word & bit(29)) {
        rm = 4u; /* FRINTA -> RMM */
    } else {
        static const unsigned rmap[4] = {0u, 2u, 3u, 1u}; /* N=RNE, M=RDN, P=RUP, Z=RTZ */
        unsigned mode = ((h->word >> 22) & 2u) | ((h->word >> 12) & 1u);
        rm = rmap[mode];
    }
    struct rv_vec_cold *vc = alloc_vec_cold(e, i);
    if (!vc)
        return;
    if (!e->fpcr_checked) {
        rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
        e->fpcr_checked = true;
    }
    if (e->fflags_pending)
        flush_fflags_nx(e);
    unsigned tmp = scratch(e, &reserved), mask = scratch(e, &reserved);
    unsigned lanes = h->length / size;
    if (h->length == 8) {
        rv_put(e, two_s_config());
        e->q_size = 0;
    }
    /* Guard: all lanes must be finite with |x| < 2^frac (integer conversion never overflows). */
    uint64_t abs_mask = size == 8 ? (UINT64_C(1) << 63) - 1u : (UINT64_C(1) << 31) - 1u;
    uint64_t limit = size == 8 ? UINT64_C(0x4330000000000000) : UINT64_C(0x4b000000);
    rv_li(e, R_A0, abs_mask);
    op(e, 9, VX, tmp, n, R_A0); /* vand.vx tmp, n, ~sign */
    rv_li(e, R_A0, limit);
    op(e, 26, VX, mask, tmp, R_A0); /* vmsltu.vx mask, |x|, 2^frac */
    op(e, 16, MVV, R_T0, mask, 16); /* vcpop.m t0, mask */
    rv_li(e, R_T1, lanes);
    vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
    if (rm)
        rv_put(e, rv_csr(0, 5, rm, 2)); /* fsrmi rm */
    op(e, 18, FVV, tmp, n, 1); /* vfcvt.x.f.v */
    op(e, 18, FVV, tmp, tmp, 3); /* vfcvt.f.x.v */
    if (rm)
        rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi 0 */
    op(e, 8, FVV, d, tmp, n); /* vfsgnj.vv preserves -0.0 */
    rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0: FRINT[NPMZA] never sets IXC */
}

static bool is_vec_fp_op(const c64_helper *h) {
    return !h->count && h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS && rv_vector_form(h);
}

static void floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved) {
    bool batchable = is_vec_fp_op(h);
    bool elem = h->id == C64_H_VFMUL_ELEM || h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
    bool is_sqrt = h->id == C64_H_VUCVTF;
    bool is_acc = h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
                  h->id == C64_H_VFMLA_ELEM || h->id == C64_H_VFMLS_ELEM;
    bool needs_tiny = h->id == C64_H_VFMUL || h->id == C64_H_VFMLA || h->id == C64_H_VFMLS ||
                      h->id == C64_H_VFDIV || elem;
    unsigned op_fn;
    switch (h->id) {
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
    case C64_H_VFP_MINMAXNM: op_fn = (h->word & bit(23)) ? 4u : 6u; break;
    case C64_H_VUCVTF: op_fn = 19; break;
    default: e->status = C64_ERR_FORMAT; return;
    }
    bool next_is_fp = false;
    c64_helper nh = {0};
    if (batchable && h->length == 16 && i + 1 < e->unit->instructions &&
        e->unit->origins[i + 1].opcode == C64_OP_SIMD) {
        if (c64_helper_classify(e->unit->origins[i + 1].word, &nh) && is_vec_fp_op(&nh) &&
            nh.size == h->size && nh.length == h->length)
            next_is_fp = true;
    }
    bool overwrites_mul =
        e->fp_batch_active && (e->fp_batch_mul_dsts & bit(h->rd)) != 0;
    bool safe_defer_dst =
        batchable && !is_acc && !overwrites_mul &&
        !(h->id == C64_H_VFMUL && next_is_fp && nh.rd == h->rd) &&
        (e->fp_batch_active ? ((e->fp_batch_written & bit(h->rd)) != 0)
                            : (!(e->q_dirty & bit(h->rd)) && h->rd != h->rn && h->rd != h->rm));
    bool defer_check = batchable && next_is_fp && safe_defer_dst;
    if (defer_check && !e->fp_batch_active) {
        if (!e->fpcr_checked) {
            struct rv_vec_cold *fvc = alloc_vec_cold(e, i);
            if (!fvc)
                return;
            rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            fvc->fail[fvc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
            e->fpcr_checked = true;
        }
        e->fp_batch_active = true;
        e->fp_batch_origin = i;
        e->fp_batch_q_dirty = e->q_dirty;
        e->fp_batch_f_dirty = e->f_dirty;
        e->fp_batch_f_double = e->f_double;
        e->fp_batch_defer_flag = needs_defer_flag(e, i);
        e->fp_batch_written = 0;
        e->fp_batch_has_mul = false;
        e->fp_batch_mul_dsts = 0;
    }
    bool direct_dst = defer_check ||
                      (!e->fp_batch_active && !(e->q_dirty & bit(h->rd)) && h->rd != h->rn &&
                       (is_sqrt || h->rd != h->rm) && !is_acc);
    unsigned rhs = elem ? scratch(e, &reserved) : (is_sqrt ? 0u : h->rm);
    unsigned result = direct_dst ? h->rd : scratch(e, &reserved);
    unsigned mask = scratch(e, &reserved);
    if (defer_check) {
        op(e, op_fn, FVV, result, h->rn, rhs);
        op(e, 28, FVV, mask, result, result);
        if (!e->fp_batch_written) {
            op(e, 16, MVV, R_A2, mask, 16);
        } else {
            op(e, 16, MVV, R_T0, mask, 16);
            rv_alu(e, R_A2, 6, R_A2, R_T0, 0);
        }
        e->fp_batch_written |= bit(h->rd);
        if (needs_tiny) {
            e->fp_batch_has_mul = true;
            e->fp_batch_mul_dsts |= bit(result);
        }
        return;
    }
    struct rv_vec_cold *vc;
    bool was_batch = e->fp_batch_active;
    if (was_batch) {
        if (e->vec_cold_count == C64_BLOCK_INSNS) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        vc = &e->vec_cold[e->vec_cold_count++];
        *vc = (struct rv_vec_cold){.origin = e->fp_batch_origin,
                                   .q_dirty = e->fp_batch_q_dirty,
                                   .f_dirty = e->fp_batch_f_dirty,
                                   .f_double = e->fp_batch_f_double,
                                   .flush_fflags = e->fflags_pending || e->loop_defers_fflags,
                                   .defer_flag = e->fp_batch_defer_flag};
    } else {
        vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
            e->fpcr_checked = true;
        }
    }
    bool has_mul = needs_tiny || (was_batch && e->fp_batch_has_mul);
    uint32_t mul_dsts = (was_batch ? e->fp_batch_mul_dsts : 0u) |
                        (needs_tiny ? bit(result) : 0u);
    unsigned tmp = 0;
    if (has_mul) {
        uint32_t tmp_res = reserved | mul_dsts | bit(result) | bit(mask);
        tmp = scratch(e, &tmp_res);
    }
    if (h->length == 8) {
        rv_put(e, two_s_config());
        e->q_size = 0;
    }
    if (elem)
        op(e, 12, VI, rhs, h->rm, h->lane_index); /* vrgather.vi rhs, m, lane */
    if (is_acc)
        op(e, 23, VV, result, 0, h->rd);
    op(e, op_fn, FVV, result, h->rn, rhs);
    if (h->id == C64_H_VFP_MINMAX) {
        op(e, 28, FVV, mask, h->rn, h->rn); /* vmfne.vv rejects any NaN input for FMIN/FMAX */
        op(e, 16, MVV, R_A2, mask, 16);
        op(e, 28, FVV, mask, h->rm, h->rm);
        op(e, 16, MVV, R_T0, mask, 16);
        rv_alu(e, R_A2, 6, R_A2, R_T0, 0);
    } else {
        op(e, 28, FVV, mask, result, result); /* vmfne.vv rejects payload-bearing NaNs */
        if (was_batch) {
            op(e, 16, MVV, R_T0, mask, 16);
            rv_alu(e, R_A2, 6, R_A2, R_T0, 0);
            e->fp_batch_active = false;
        } else {
            op(e, 16, MVV, R_A2, mask, 16); /* vcpop.m */
        }
    }
    rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
    rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
    rv_alu(e, R_T0, 6, R_T0, R_A2, 0);
    vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    if (has_mul) {
        /* Guard before-rounding tininess (|result| == min_normal) only when NX == 1. */
        uint32_t exact = rv_edge(e, rv_b(0, R_A0, 0, 0));
        uint64_t min_norm2 = h->size == 8 ? (UINT64_C(1) << 53) : (UINT64_C(1) << 24);
        rv_li(e, R_T1, min_norm2);
        while (mul_dsts) {
            unsigned q = (unsigned)__builtin_ctz(mul_dsts);
            mul_dsts &= mul_dsts - 1;
            op(e, 37, VI, tmp, q, 1);       /* vsll.vi tmp, q, 1 */
            op(e, 24, VX, mask, tmp, R_T1); /* vmseq.vx mask, tmp, min_norm << 1 */
            op(e, 16, MVV, R_T0, mask, 16); /* vcpop.m t0, mask */
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        rv_bind(e, exact, rv_offset(e));
    }
    if (h->id != C64_H_VFP_MINMAXNM && h->id != C64_H_VFP_MINMAX)
        e->fflags_pending = true;
    if (!direct_dst)
        op(e, 23, VV, h->rd, 0, result);
}
static unsigned get_scalar_fp(rv_emitter *e, unsigned q, unsigned size, unsigned fallback) {
    bool dbl = size == 8;
    if (q < 8) {
        if ((e->f_loaded & bit(q)) && ((bool)(e->f_double & bit(q)) == dbl))
            return 10u + q;
        flush_scalar_one(e, q);
        flush_one(e, q);
        rv_put(e, rv_i(RV_FLOAD, 10u + q, dbl ? 3u : 2u, rv_ctx(e), vec_offset(q)));
        e->f_loaded |= (uint8_t)bit(q);
        if (dbl)
            e->f_double |= (uint8_t)bit(q);
        else
            e->f_double &= (uint8_t)~bit(q);
        e->f_ever_used = true;
        return 10u + q;
    }
    flush_one(e, q);
    rv_put(e, rv_i(RV_FLOAD, fallback, dbl ? 3u : 2u, rv_ctx(e), vec_offset(q)));
    return fallback;
}
static void store_scalar_fp(rv_emitter *e, unsigned q, unsigned size, unsigned freg) {
    if (q < 8) {
        bool dbl = size == 8;
        if (freg != 10u + q)
            rv_put(e, rv_float(RV_FSGNJ, dbl ? 1u : 0u, 0, 10u + q, freg, freg));
        e->q_loaded &= ~bit(q);
        e->q_dirty &= ~bit(q);
        e->f_loaded |= (uint8_t)bit(q);
        e->f_dirty |= (uint8_t)bit(q);
        if (dbl)
            e->f_double |= (uint8_t)bit(q);
        else
            e->f_double &= (uint8_t)~bit(q);
        e->f_ever_used = true;
        return;
    }
    int off = vec_offset(q);
    rv_put(e, rv_s(RV_FSTORE, size == 8 ? 3u : 2u, rv_ctx(e), freg, off));
    if (size == 4)
        rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
    rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
    e->q_loaded &= ~bit(q);
    e->q_dirty &= ~bit(q);
}

static void scalar_fp_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
    switch (h->id) {
    case C64_H_FMOV:
    case C64_H_FABS:
    case C64_H_FNEG: {
        if (h->rd < 8 && h->rn < 8 && (e->f_loaded & bit(h->rn)) &&
            ((bool)(e->f_double & bit(h->rn)) == (h->size == 8))) {
            unsigned fmt = h->size == 8 ? 1u : 0u;
            unsigned f3 = h->id == C64_H_FMOV ? 0u : h->id == C64_H_FNEG ? 1u : 2u;
            rv_put(e, rv_float(RV_FSGNJ, fmt, f3, 10u + h->rd, 10u + h->rn, 10u + h->rn));
            e->q_loaded &= ~bit(h->rd);
            e->q_dirty &= ~bit(h->rd);
            e->f_loaded |= (uint8_t)bit(h->rd);
            e->f_dirty |= (uint8_t)bit(h->rd);
            if (fmt)
                e->f_double |= (uint8_t)bit(h->rd);
            else
                e->f_double &= (uint8_t)~bit(h->rd);
            e->f_ever_used = true;
            return;
        }
        flush_scalar_one(e, h->rn);
        flush_one(e, h->rn);
        rv_put(e, rv_i(RV_LOAD, R_A0, h->size == 8 ? 3u : 6u, rv_ctx(e), vec_offset(h->rn)));
        unsigned sign_bit = h->size == 8 ? 63u : 31u;
        if (h->id == C64_H_FABS) {
            if (rv_has(e, C64_ZBS))
                rv_put(e, rv_scalar(RV_BCLRI, R_A0, R_A0, sign_bit));
            else {
                rv_shift_i(e, R_A0, R_A0, 64u - sign_bit, C64_SHIFT_LSL);
                rv_shift_i(e, R_A0, R_A0, 64u - sign_bit, C64_SHIFT_LSR);
            }
        } else if (h->id == C64_H_FNEG) {
            if (rv_has(e, C64_ZBS))
                rv_put(e, rv_scalar(RV_BINVI, R_A0, R_A0, sign_bit));
            else {
                rv_li(e, R_T0, UINT64_C(1) << sign_bit);
                rv_alu(e, R_A0, 4, R_A0, R_T0, 0);
            }
        }
        int off = vec_offset(h->rd);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
        e->q_loaded &= ~bit(h->rd);
        e->q_dirty &= ~bit(h->rd);
        if (h->rd < 8) {
            e->f_loaded &= (uint8_t)~bit(h->rd);
            e->f_dirty &= (uint8_t)~bit(h->rd);
        }
        return;
    }
    case C64_H_FIMM: {
        unsigned imm = (h->word >> 13) & 255u;
        unsigned exp = (imm & 64u) ? (h->size == 4 ? 124u : 1020u) : (h->size == 4 ? 128u : 1024u);
        unsigned frac = h->size == 4 ? 23u : 52u;
        uint64_t sign = UINT64_C(1) << (h->size * 8u - 1u);
        uint64_t val = ((imm & 128u) ? sign : 0) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
                       ((uint64_t)(imm & 15u) << (frac - 4u));
        rv_li(e, R_A0, val);
        if (h->rd < 8) {
            unsigned fmt = h->size == 8 ? 1u : 0u;
            rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, 10u + h->rd, R_A0, 0));
            e->q_loaded &= ~bit(h->rd);
            e->q_dirty &= ~bit(h->rd);
            e->f_loaded |= (uint8_t)bit(h->rd);
            e->f_dirty |= (uint8_t)bit(h->rd);
            if (fmt)
                e->f_double |= (uint8_t)bit(h->rd);
            else
                e->f_double &= (uint8_t)~bit(h->rd);
            e->f_ever_used = true;
            return;
        }
        int off = vec_offset(h->rd);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
        e->q_loaded &= ~bit(h->rd);
        e->q_dirty &= ~bit(h->rd);
        return;
    }
    case C64_H_S_TO_W:
    case C64_H_D_TO_X: {
        bool dbl = h->id == C64_H_D_TO_X;
        if (h->rn < 8 && (e->f_loaded & bit(h->rn)) &&
            ((bool)(e->f_double & bit(h->rn)) == dbl)) {
            rv_put(e, rv_float(RV_FMOVE_TO_INT, dbl ? 1u : 0u, 0, R_A0, 10u + h->rn, 0));
            if (!dbl)
                rv_extend(e, R_A0, R_A0, 32, false);
            if (h->rd < 31)
                write_gpr(e, h->rd, R_A0);
            return;
        }
        flush_scalar_one(e, h->rn);
        flush_one(e, h->rn);
        rv_put(e, rv_i(RV_LOAD, R_A0, dbl ? 3u : 6u, rv_ctx(e), vec_offset(h->rn)));
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        return;
    }
    case C64_H_W_TO_S:
    case C64_H_X_TO_D: {
        bool dbl = h->id == C64_H_X_TO_D;
        unsigned src = gpr(e, h->rn, R_A0, false);
        if (h->rd < 8) {
            rv_put(e, rv_float(RV_FMOVE_FROM_INT, dbl ? 1u : 0u, 0, 10u + h->rd, src, 0));
            e->q_loaded &= ~bit(h->rd);
            e->q_dirty &= ~bit(h->rd);
            e->f_loaded |= (uint8_t)bit(h->rd);
            e->f_dirty |= (uint8_t)bit(h->rd);
            if (dbl)
                e->f_double |= (uint8_t)bit(h->rd);
            else
                e->f_double &= (uint8_t)~bit(h->rd);
            e->f_ever_used = true;
            return;
        }
        if (!dbl) {
            rv_extend(e, R_A0, src, 32, false);
            src = R_A0;
        }
        int off = vec_offset(h->rd);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, off));
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
        e->q_loaded &= ~bit(h->rd);
        e->q_dirty &= ~bit(h->rd);
        return;
    }
    case C64_H_INS_GPR: {
        flush_scalar_one(e, h->rd);
        flush_one(e, h->rd);
        unsigned val = gpr(e, h->rn, R_A0, false);
        unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
        rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), val, vec_offset(h->rd) + (int)(h->lane_index * h->size)));
        e->q_loaded &= ~bit(h->rd);
        e->q_dirty &= ~bit(h->rd);
        if (h->rd < 8) {
            e->f_loaded &= (uint8_t)~bit(h->rd);
            e->f_dirty &= (uint8_t)~bit(h->rd);
        }
        return;
    }
    case C64_H_INS_ELEMENT: {
        flush_scalar_one(e, h->rn);
        flush_one(e, h->rn);
        flush_scalar_one(e, h->rd);
        flush_one(e, h->rd);
        unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
        rv_put(e, rv_i(RV_LOAD, R_A0, w, rv_ctx(e), vec_offset(h->rn) + (int)(h->second * h->size)));
        rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), R_A0, vec_offset(h->rd) + (int)(h->lane_index * h->size)));
        e->q_loaded &= ~bit(h->rd);
        e->q_dirty &= ~bit(h->rd);
        if (h->rd < 8) {
            e->f_loaded &= (uint8_t)~bit(h->rd);
            e->f_dirty &= (uint8_t)~bit(h->rd);
        }
        return;
    }
    case C64_H_FCSEL: {
        enum { FS0 = 29, FS1 = 30, FS2 = 31 };
        if (e->incoming_compare)
            rv_vector_flush(e);
        rv_predicate(e, (c64_condition)((h->word >> 12) & 15));
        unsigned fmt = h->size == 8 ? 1u : 0u;
        unsigned fn = get_scalar_fp(e, h->rn, h->size, FS0);
        unsigned fm = get_scalar_fp(e, h->rm, h->size, FS1);
        unsigned dst = h->rd < 8 ? 10u + h->rd : FS2;
        uint32_t take_m = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
        if (dst != fn)
            rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fn, fn));
        uint32_t done = rv_edge(e, rv_j(0, 0));
        rv_bind(e, take_m, rv_offset(e));
        if (dst != fm)
            rv_put(e, rv_float(RV_FSGNJ, fmt, 0, dst, fm, fm));
        rv_bind(e, done, rv_offset(e));
        store_scalar_fp(e, h->rd, h->size, dst);
        return;
    }
    default:
        break;
    }

    enum { F0 = 29, F1 = 30, F2 = 31 };
    if (h->id == C64_H_FCMP || h->id == C64_H_FCMP_ZERO || h->id == C64_H_FCCMP) {
        uint32_t cond_false = 0, cond_done = 0;
        if (h->id == C64_H_FCCMP) {
            if (e->incoming_compare)
                rv_vector_flush(e);
            rv_predicate(e, (c64_condition)((h->word >> 12) & 15));
            cond_false = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
        }
        unsigned fmt = h->size == 8 ? 1u : 0u;
        unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
        unsigned fm;
        if (h->id == C64_H_FCMP || h->id == C64_H_FCCMP)
            fm = get_scalar_fp(e, h->rm, h->size, F1);
        else {
            rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, F1, 0, 0));
            fm = F1;
        }
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->fpcr_checked = true;
        }
        rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T0, fn, fm));
        rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, fn, fm));
        rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T2, fm, fn));
        rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
        rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_A0, 0, 0));
        rv_shift_i(e, R_A0, R_T0, 31, C64_SHIFT_LSL);
        rv_shift_i(e, R_T1, R_T1, 30, C64_SHIFT_LSL);
        rv_alu(e, R_A0, 6, R_A0, R_T1, 0);
        rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1));
        rv_shift_i(e, R_T0, R_T0, 29, C64_SHIFT_LSL);
        rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
        if (h->id == C64_H_FCCMP) {
            cond_done = rv_edge(e, rv_j(0, 0));
            rv_bind(e, cond_false, rv_offset(e));
            rv_li(e, R_A0, (uint64_t)(h->word & 15u) << 28);
            rv_bind(e, cond_done, rv_offset(e));
        }
        rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
        rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
        e->edge_flags = false;
        e->incoming_compare = false;
        return;
    }

    if (h->id == C64_H_SCVTF || h->id == C64_H_UCVTF || h->id == C64_H_LANE_SCVTF ||
        h->id == C64_H_LANE_UCVTF) {
        unsigned fmt = h->size == 8 ? 1u : 0u;
        bool lane_src = h->id == C64_H_LANE_SCVTF || h->id == C64_H_LANE_UCVTF;
        bool is64 = lane_src ? (h->size == 8) : ((h->word >> 31) != 0);
        bool uns = h->id == C64_H_UCVTF || h->id == C64_H_LANE_UCVTF;
        unsigned kind = (is64 ? 2u : 0u) | (uns ? 1u : 0u);
        unsigned src;
        if (lane_src) {
            flush_scalar_one(e, h->rn);
            flush_one(e, h->rn);
            rv_put(e, rv_i(RV_LOAD, R_T0, is64 ? 3u : 2u, rv_ctx(e), vec_offset(h->rn)));
            src = R_T0;
        } else {
            src = gpr(e, h->rn, R_T0, false);
        }
        if (!e->fpcr_checked) {
            struct rv_vec_cold *vc = alloc_vec_cold(e, i);
            if (!vc)
                return;
            rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
            e->fpcr_checked = true;
        }
        unsigned dst = h->rd < 8 ? 10u + h->rd : F0;
        rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, dst, src, kind));
        if (!(fmt == 1 && !is64))
            e->fflags_pending = true;
        store_scalar_fp(e, h->rd, h->size, dst);
        return;
    }

    if (h->id >= C64_H_FRINTN && h->id <= C64_H_FRINTA) {
        static const unsigned rmode[5] = {0u, 3u, 2u, 1u, 4u}; /* N, P, M, Z, A */
        unsigned fmt = h->size == 8 ? 1u : 0u;
        unsigned rm = rmode[h->id - C64_H_FRINTN];
        unsigned kind = fmt ? 2u : 0u;
        flush_fflags_nx(e);
        unsigned fn = get_scalar_fp(e, h->rn, h->size, F1);
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->fpcr_checked = true;
        }
        rv_put(e, rv_float(RV_FMOVE_TO_INT, fmt, 0, R_T1, fn, 0));
        rv_shift_i(e, R_T1, R_T1, fmt ? 52u : 23u, C64_SHIFT_LSR);
        rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, fmt ? 0x7ff : 0xff));
        rv_li(e, R_T2, fmt ? 1075u : 150u);
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(7, R_T1, R_T2, 0));
        rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T0, fn, kind));
        rv_put(e, rv_float(RV_FCVT_FROM_INT, fmt, 0, F0, R_T0, kind));
        rv_put(e, rv_float(RV_FSGNJ, fmt, 0, F0, F0, fn));
        rv_put(e, rv_csr(0, 5, 0, 1)); /* FRINT[NPMZA] never sets FPSR.IXC. */
        store_scalar_fp(e, h->rd, h->size, F0);
        return;
    }

    if (h->id == C64_H_FMAX || h->id == C64_H_FMIN || h->id == C64_H_FMAXNM || h->id == C64_H_FMINNM) {
        unsigned fmt = h->size == 8 ? 1u : 0u;
        unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
        unsigned fm = get_scalar_fp(e, h->rm, h->size, F1);
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->fpcr_checked = true;
        }
        rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T0, fn, fn)); /* feq fn, fn */
        rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, fm, fm)); /* feq fm, fm */
        rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
        unsigned f3 = (h->id == C64_H_FMAX || h->id == C64_H_FMAXNM) ? 1u : 0u;
        rv_put(e, rv_float(RV_FMINMAX, fmt, f3, F0, fn, fm));
        store_scalar_fp(e, h->rd, h->size, F0);
        return;
    }

    if (h->id == C64_H_FCVTNS || h->id == C64_H_FCVTNU || h->id == C64_H_FCVTPS ||
        h->id == C64_H_FCVTPU || h->id == C64_H_FCVTMS || h->id == C64_H_FCVTMU ||
        h->id == C64_H_FCVTZS || h->id == C64_H_FCVTZU || h->id == C64_H_FCVTAS ||
        h->id == C64_H_FCVTAU) {
        unsigned fmt = h->size == 8 ? 1u : 0u;
        bool is64 = (h->word >> 31) != 0;
        bool uns = h->id == C64_H_FCVTNU || h->id == C64_H_FCVTPU || h->id == C64_H_FCVTMU ||
                   h->id == C64_H_FCVTZU || h->id == C64_H_FCVTAU;
        unsigned rm = (h->id == C64_H_FCVTNS || h->id == C64_H_FCVTNU)   ? 0u
                      : (h->id == C64_H_FCVTZS || h->id == C64_H_FCVTZU) ? 1u
                      : (h->id == C64_H_FCVTMS || h->id == C64_H_FCVTMU) ? 2u
                      : (h->id == C64_H_FCVTPS || h->id == C64_H_FCVTPU) ? 3u
                                                                         : 4u;
        unsigned kind = (is64 ? 2u : 0u) | (uns ? 1u : 0u);
        unsigned fn = get_scalar_fp(e, h->rn, h->size, F0);
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->fpcr_checked = true;
        }
        rv_put(e, rv_float(RV_FCVT_TO_INT, fmt, rm, R_T2, fn, kind));
        rv_put(e, rv_csr(R_A0, 2, 0, 1)); /* frflags a0 */
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        e->fflags_pending = true;
        if (!is64)
            rv_extend(e, R_T2, R_T2, 32, false);
        if (h->rd < 31)
            write_gpr(e, h->rd, R_T2);
        return;
    }

    unsigned in_size = h->size;
    unsigned out_size = h->id == C64_H_FCVT_TO_S ? 4u : h->id == C64_H_FCVT_TO_D ? 8u : h->size;
    unsigned out_fmt = out_size == 8 ? 1u : 0u;
    bool fused = h->id == C64_H_FMADD || h->id == C64_H_FMSUB || h->id == C64_H_FNMADD ||
                 h->id == C64_H_FNMSUB;
    bool binary = fused || h->id == C64_H_FADD || h->id == C64_H_FSUB || h->id == C64_H_FMUL ||
                  h->id == C64_H_FDIV;
    unsigned fn = get_scalar_fp(e, h->rn, in_size, F0);
    unsigned fm = binary ? get_scalar_fp(e, h->rm, in_size, F1) : 0;
    unsigned fa = fused ? get_scalar_fp(e, h->ra, in_size, F2) : 0;
    struct rv_vec_cold *vc = alloc_vec_cold(e, i);
    if (!vc)
        return;
    if (!e->fpcr_checked) {
        rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        e->fpcr_checked = true;
    }
    switch (h->id) {
    case C64_H_FADD: rv_put(e, rv_float(RV_FADD, out_fmt, 0, F0, fn, fm)); break;
    case C64_H_FSUB: rv_put(e, rv_float(RV_FSUB, out_fmt, 0, F0, fn, fm)); break;
    case C64_H_FMUL: rv_put(e, rv_float(RV_FMUL, out_fmt, 0, F0, fn, fm)); break;
    case C64_H_FDIV: rv_put(e, rv_float(RV_FDIV, out_fmt, 0, F0, fn, fm)); break;
    case C64_H_FSQRT: rv_put(e, rv_float(RV_FSQRT, out_fmt, 0, F0, fn, 0)); break;
    case C64_H_FMADD: rv_put(e, rv_r4(RV_MADD, F0, 0, fn, fm, fa, out_fmt)); break;
    case C64_H_FMSUB: rv_put(e, rv_r4(RV_NMSUB, F0, 0, fn, fm, fa, out_fmt)); break;
    case C64_H_FNMADD: rv_put(e, rv_r4(RV_NMADD, F0, 0, fn, fm, fa, out_fmt)); break;
    case C64_H_FNMSUB: rv_put(e, rv_r4(RV_MSUB, F0, 0, fn, fm, fa, out_fmt)); break;
    case C64_H_FCVT_TO_S: rv_put(e, rv_float(RV_FCVT_FLOAT, 0, 0, F0, fn, 1)); break;
    case C64_H_FCVT_TO_D: rv_put(e, rv_float(RV_FCVT_FLOAT, 1, 0, F0, fn, 0)); break;
    default: e->status = C64_ERR_FORMAT; return;
    }
    rv_put(e, rv_float(RV_FCOMPARE, out_fmt, 2, R_T1, F0, F0)); /* 1 iff not NaN */
    rv_put(e, rv_csr(R_A0, 2, 0, 1));                           /* frflags a0 */
    vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
    rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
    vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    if (fused || h->id == C64_H_FMUL || h->id == C64_H_FDIV || h->id == C64_H_FCVT_TO_S) {
        /* Guard against before-rounding tininess at the min-normal exponent (exp == 1). */
        uint32_t exact = rv_edge(e, rv_b(0, R_A0, 0, 0));
        rv_put(e, rv_float(RV_FMOVE_TO_INT, out_fmt, 0, R_T2, F0, 0));
        rv_shift_i(e, R_T2, R_T2, out_fmt ? 52u : 23u, C64_SHIFT_LSR);
        rv_put(e, rv_i(RV_IMM, R_T2, 7, R_T2, out_fmt ? 0x7ff : 0xff));
        rv_put(e, rv_i(RV_IMM, R_T2, 3, R_T2, 2)); /* sltiu t2, exp, 2 */
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
        rv_bind(e, exact, rv_offset(e));
    }
    e->fflags_pending = true;
    store_scalar_fp(e, h->rd, out_size, F0);
}

static void atomic_deopt(rv_emitter *e, struct rv_vec_cold *vc, c64_access access,
                         unsigned size, unsigned i) {
    if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS) {
        e->status = C64_ERR_CAPACITY;
        return;
    }
    uint32_t idx = e->art->deopt_count++;
    ++e->faults;
    e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
                                      .instruction = i,
                                      .element = 0,
                                      .access = access,
                                      .size = (uint8_t)size,
                                      .reason = C64_DEOPT_MEMORY,
                                      .frontier = C64_BEFORE_INSTRUCTION,
                                      .resume = C64_RESUME_GUEST_FAULT};
    vc->deopt[vc->deopt_count++] = idx;
}

static void atomic_clear_monitor(rv_emitter *e) {
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
    rv_put(e, rv_s(RV_STORE, 2, R_T0, 0, offsetof(c64_reservation, size)));
    rv_put(e, rv_s(RV_STORE, 3, R_T0, 0, offsetof(c64_reservation, epoch)));
    rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, offsetof(c64_guest_context, exclusive_address)));
}

static void atomic_stamp_write(rv_emitter *e, bool skip_gen) {
    if (!skip_gen) {
        atomic_clear_monitor(e);
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, generations)));
        rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
        rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
        rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
        rv_put(e, rv_s(RV_STORE, 3, R_T0, R_T4, 0));
    }
    rv_addi(e, R_T4, R_T4, 1);
}

static void atomic_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
    if (h->id == C64_H_HINT || h->id == C64_H_PRFUM || h->id == C64_H_PRFM_REG)
        return;
    if (h->id == C64_H_ADC || h->id == C64_H_ADCS || h->id == C64_H_SBC || h->id == C64_H_SBCS) {
        bool wide = (h->word >> 31) != 0;
        bool sub = h->id == C64_H_SBC || h->id == C64_H_SBCS;
        bool set = h->id == C64_H_ADCS || h->id == C64_H_SBCS;
        if (e->incoming_compare)
            rv_vector_flush(e);
        rv_predicate(e, C64_CS);
        rv_move(e, R_A2, rv_bool(e));
        unsigned a = gpr(e, h->rn, R_T0, false);
        rv_move(e, R_T0, a);
        unsigned b = gpr(e, h->rm, R_T1, false);
        rv_move(e, R_T1, b);
        if (sub)
            rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
        if (!wide) {
            rv_extend(e, R_T0, R_T0, 32, false);
            rv_extend(e, R_T1, R_T1, 32, false);
        }
        rv_alu(e, R_A0, 0, R_T0, R_T1, 0); /* ab = a + b */
        rv_alu(e, R_A1, 0, R_A0, R_A2, 0); /* sum = ab + cin */
        if (wide)
            rv_move(e, R_A3, R_A1);
        else
            rv_extend(e, R_A3, R_A1, 32, false);
        if (set) {
            unsigned top = wide ? 63u : 31u;
            if (wide) {
                rv_alu(e, R_T2, 3, R_A0, R_T0, 0); /* ab < a */
                rv_alu(e, R_A2, 3, R_A1, R_A0, 0); /* sum < ab */
                rv_alu(e, R_T2, 6, R_T2, R_A2, 0); /* carry */
            } else {
                rv_shift_i(e, R_T2, R_A1, 32, C64_SHIFT_LSR);
            }
            rv_alu(e, R_A0, 4, R_T0, R_T1, 0); /* a ^ b */
            rv_put(e, rv_i(RV_IMM, R_A0, 4, R_A0, -1)); /* ~(a ^ b) */
            rv_alu(e, R_T0, 4, R_T0, R_A3, 0); /* a ^ res */
            rv_alu(e, R_A0, 7, R_A0, R_T0, 0);
            rv_shift_i(e, R_A0, R_A0, top, C64_SHIFT_LSR);
            rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 1));
            rv_shift_i(e, R_A0, R_A0, 28, C64_SHIFT_LSL); /* V */
            rv_shift_i(e, R_T2, R_T2, 29, C64_SHIFT_LSL); /* C */
            rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
            rv_shift_i(e, R_T0, R_A3, top, C64_SHIFT_LSR);
            rv_shift_i(e, R_T0, R_T0, 31, C64_SHIFT_LSL); /* N */
            rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
            rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A3, 1)); /* Z */
            rv_shift_i(e, R_T0, R_T0, 30, C64_SHIFT_LSL);
            rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
            rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
            rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
            rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
            e->edge_flags = false;
            e->incoming_compare = false;
        }
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A3);
        return;
    }
    if (h->id == C64_H_READ_TLS) {
        rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), offsetof(c64_guest_context, tpidr_el0)));
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        return;
    }
    if (h->id == C64_H_WRITE_TLS) {
        unsigned val = gpr(e, h->rd, R_A0, false);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), val, offsetof(c64_guest_context, tpidr_el0)));
        return;
    }
    if (h->id == C64_H_READ_NZCV) {
        rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, nzcv)));
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        return;
    }
    if (h->id == C64_H_WRITE_NZCV) {
        unsigned val = gpr(e, h->rd, R_A0, false);
        rv_li(e, R_T1, UINT64_C(0xf0000000));
        rv_alu(e, R_A0, 7, val, R_T1, 0);
        rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
        rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
        e->edge_flags = false;
        e->incoming_compare = false;
        return;
    }
    if (h->id == C64_H_READ_CNTVCT) {
        static_assert(offsetof(c64_jit, cntvct) < 2048);
        rv_vector_flush(e);
        rv_call_preserve(e, false);
        rv_move(e, R_A0, R_FRAME);
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, jit)));
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_jit, cntvct)));
        rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
        rv_call_preserve(e, true);
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        return;
    }
    if (h->id == C64_H_CVAU || h->id == C64_H_CVAC || h->id == C64_H_CIVAC) {
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), offsetof(c64_guest_context, invalidation_epoch)));
        rv_addi(e, R_T0, R_T0, 1);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, offsetof(c64_guest_context, invalidation_epoch)));
        return;
    }
    if (h->id == C64_H_IVAU) {
        static_assert(offsetof(c64_jit, last_ivau_page) < 2048 && offsetof(c64_jit, ic_ivau) < 2048);
        rv_vector_flush(e);
        unsigned addr = gpr(e, h->rd, R_A1, false);
        rv_shift_i(e, R_T0, addr, 12, C64_SHIFT_LSR);
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T1, offsetof(c64_jit, last_ivau_page)));
        uint32_t same = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
        rv_move(e, R_T2, addr);
        rv_call_preserve(e, false);
        rv_move(e, R_A0, R_FRAME);
        rv_move(e, R_A1, R_T2);
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, jit)));
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_jit, ic_ivau)));
        rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
        rv_call_preserve(e, true);
        rv_bind(e, same, rv_offset(e));
        return;
    }
    if (h->id == C64_H_DMB || h->id == C64_H_DSB) {
        rv_put(e, rv_fence(0xf, 0xf));
        return;
    }
    if (h->id == C64_H_ISB) {
        static_assert(offsetof(c64_vm, code_epoch) < 2048 && offsetof(c64_jit, code_epoch) < 2048);
        rv_put(e, rv_fence(0xf, 0xf));
        if (e->vec_cold_count == C64_BLOCK_INSNS) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        rv_vector_flush(e);
        struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
        *vc = (struct rv_vec_cold){.origin = i, .sync_exit = true};
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
        uint32_t no_jit = rv_edge(e, rv_b(0, R_T1, 0, 0));
        rv_addi(e, R_T0, 0, -1);
        rv_put(e, rv_s(RV_STORE, 3, R_T1, R_T0, offsetof(c64_jit, last_ivau_page)));
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm, code_epoch)));
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T1, offsetof(c64_jit, code_epoch)));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
        rv_bind(e, no_jit, rv_offset(e));
        return;
    }
    if (h->id == C64_H_CLREX) {
        atomic_clear_monitor(e);
        return;
    }
    if (e->vec_cold_count == C64_BLOCK_INSNS) {
        e->status = C64_ERR_CAPACITY;
        return;
    }
    rv_vector_flush(e);
    struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
    *vc = (struct rv_vec_cold){.origin = i};
    bool is_write = h->id != C64_H_LDAR && h->id != C64_H_LDXR && h->id != C64_H_LDAXR &&
                    h->id != C64_H_LDR_LITERAL;
    bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
    unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;

    /* Load base address into R_A1. */
    if (h->id == C64_H_LDR_LITERAL) {
        uint64_t lit_addr = e->unit->origins[i].pc.value + h->offset;
        if (lit_addr >= C64_APERTURE && !e->art->key.exact) {
            /* High-VA literal pool load (e.g. FEX JIT code above 64 GiB): use
               memory_slow (which hits hi_tlb inline) instead of deopting. */
            rv_li(e, R_A0, lit_addr);
            rv_li(e, R_A3, h->size | (UINT64_C(1) << 8));
            rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, memory_slow)));
            rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, 0));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
            if (h->size == 4 && (h->word >> 31))
                rv_extend(e, R_A0, R_A0, 32, true);
            if (h->rd < 31)
                write_gpr(e, h->rd, R_A0);
            rv_count(e, offsetof(c64_native_frame, direct_loads));
            return;
        }
        rv_li(e, R_A1, lit_addr);
    } else {
        unsigned base = gpr(e, h->rn, R_A1, true);
        rv_move(e, R_A1, base);
    }

    if (h->id == C64_H_STXR || h->id == C64_H_STLXR) {
        /* AArch64 STXR/STLXR checks the exclusive monitor before probing memory:
           a mismatch clears the monitor and returns status=1 without faulting. */
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
        rv_put(e, rv_i(RV_LOAD, R_T1, 6, R_T0, offsetof(c64_reservation, size)));
        rv_li(e, R_T2, h->size);
        uint32_t m_size = rv_edge(e, rv_b(1, R_T1, R_T2, 0));
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), offsetof(c64_guest_context, exclusive_address)));
        uint32_t m_addr = rv_edge(e, rv_b(1, R_T1, R_A1, 0));
        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, epoch)));
        rv_addi(e, R_T2, R_T4, -1);
        uint32_t m_epoch = rv_edge(e, rv_b(1, R_T1, R_T2, 0));

        /* Monitor matches. Validate Direct-VA bounds/alignment before mutating monitor
           so any C64_GUARD_EXIT / SIGSEGV fallback sees the intact monitor. */
        rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A1, (int)h->size - 1));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
        if (!skip_gen)
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));

        rv_shift_i(e, R_T1, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
        if (!e->art->key.exact) {
            vc->hi_tlb_br = rv_edge(e, rv_b(1, R_T1, 0, 0));
            vc->has_hi_tlb = true;
            vc->hi_tlb_write = true;
            vc->hi_tlb_keep_t0 = true;
            if (rv_has(e, C64_BIASED)) {
                rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
                rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
            } else
                rv_move(e, R_A2, R_A1);
            vc->hi_tlb_resume = rv_offset(e);
        } else {
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
            if (rv_has(e, C64_BIASED)) {
                rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
                rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
            } else
                rv_move(e, R_A2, R_A1);
        }

        rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, value)));
        if (w == 2)
            rv_extend(e, R_T1, R_T1, 32, true);

        unsigned des = gpr(e, h->rd, R_T2, false);
        bool st_rl = h->id == C64_H_STLXR;
        uint32_t m_val;
        if (h->size < 4) {
            rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A2, 3));
            rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
            rv_put(e, rv_i(RV_IMM, R_A2, 7, R_A2, -4));
            rv_li(e, R_T0, h->size == 1 ? 0xffu : 0xffffu);
            rv_alu(e, R_T2, 7, des, R_T0, 0);
            rv_alu(e, R_T2, 1, R_T2, R_A3, 0);
            rv_alu(e, R_T0, 1, R_T0, R_A3, 0);
            rv_alu(e, R_T1, 1, R_T1, R_A3, 0);
            uint32_t retry = rv_offset(e);
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_atomic(R_A0, 2, R_A2, 0, 2, false, false)); /* lr.w */
            rv_alu(e, R_A3, 7, R_A0, R_T0, 0);
            m_val = rv_edge(e, rv_b(1, R_A3, R_T1, 0));
            rv_alu(e, R_A0, 4, R_A0, R_A3, 0);
            rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_atomic(R_A3, 2, R_A2, R_A0, 3, st_rl, st_rl)); /* sc.w[.aqrl] */
            rv_bind(e, rv_edge(e, rv_b(1, R_A3, 0, 0)), retry);
        } else {
            uint32_t retry = rv_offset(e);
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_atomic(R_A0, w, R_A2, 0, 2, false, false)); /* lr.w/d */
            m_val = rv_edge(e, rv_b(1, R_A0, R_T1, 0));
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_atomic(R_T0, w, R_A2, des, 3, st_rl, st_rl)); /* sc.w/d[.aqrl] */
            rv_bind(e, rv_edge(e, rv_b(1, R_T0, 0, 0)), retry);
        }

        /* Store succeeded: clear monitor, stamp write, return status=0. */
        atomic_stamp_write(e, skip_gen);
        if (h->rm < 31)
            write_gpr(e, h->rm, 0);
        uint32_t done = rv_edge(e, rv_j(0, 0));

        /* Monitor mismatch or intervening write: clear monitor, return status=1. */
        uint32_t fail_off = rv_offset(e);
        rv_bind(e, m_size, fail_off);
        rv_bind(e, m_addr, fail_off);
        rv_bind(e, m_epoch, fail_off);
        rv_bind(e, m_val, fail_off);
        atomic_clear_monitor(e);
        if (h->rm < 31) {
            rv_addi(e, R_T0, 0, 1);
            write_gpr(e, h->rm, R_T0);
        }
        rv_bind(e, done, rv_offset(e));
        rv_count(e, offsetof(c64_native_frame, direct_stores));
        return;
    }

    /* Validate Direct-VA aperture + alignment (FEAT_LSE2 relaxes LDAR/STLR in
       non-exact desktop mode to any non-page-crossing access and probes hi_tlb
       for high-VA accesses). */
    bool lse2 = (h->id == C64_H_LDAR || (h->id == C64_H_STLR && w < 2)) && skip_gen;
    if (lse2 && h->size > 1) {
        rv_addi(e, R_T0, R_A1, (int)h->size - 1);
        rv_alu(e, R_T0, 4, R_T0, R_A1, 0);
        rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    } else if (h->size > 1) {
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, (int)h->size - 1));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    }
    if (is_write && !skip_gen)
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));

    /* Compute host pointer in R_A2 (with out-of-line hi_tlb fallback for high-VA). */
    bool ptr_checked = !e->art->key.exact && !rv_has(e, C64_BIASED) && rv_has(e, C64_GUARD) &&
                       h->id != C64_H_LDR_LITERAL && (e->checked_gpr & (UINT32_C(1) << h->rn));
    if (ptr_checked) {
        rv_move(e, R_A2, R_A1);
    } else {
        rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
        if (!e->art->key.exact) {
            vc->hi_tlb_br = rv_edge(e, rv_b(1, R_T0, 0, 0));
            vc->has_hi_tlb = true;
            vc->hi_tlb_write = is_write;
            if (rv_has(e, C64_BIASED)) {
                rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
                rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
            } else
                rv_move(e, R_A2, R_A1);
            vc->hi_tlb_resume = rv_offset(e);
        } else {
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
            if (rv_has(e, C64_BIASED)) {
                rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
                rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
            } else
                rv_move(e, R_A2, R_A1);
        }
    }

    switch (h->id) {
    case C64_H_LDR_LITERAL: {
        bool sign = (h->word >> 31) != 0;
        unsigned f3 = h->size == 8 ? 3u : (sign ? 2u : 6u);
        atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
        rv_put(e, rv_i(RV_LOAD, R_A0, f3, R_A2, 0));
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        rv_count(e, offsetof(c64_native_frame, direct_loads));
        return;
    }
    case C64_H_LDXR:
    case C64_H_LDAXR:
        atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
        rv_put(e, rv_i(RV_LOAD, R_A0, w == 3 ? 3u : (4u + w), R_A2, 0));
        if (h->id == C64_H_LDAXR)
            rv_put(e, rv_fence(0x2, 0x3)); /* fence r, rw */
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
        rv_addi(e, R_T1, R_T4, -1);
        rv_put(e, rv_s(RV_STORE, 3, R_T0, R_T1, offsetof(c64_reservation, epoch)));
        rv_addi(e, R_T1, 0, (int)h->size);
        rv_put(e, rv_s(RV_STORE, 2, R_T0, R_T1, offsetof(c64_reservation, size)));
        rv_put(e, rv_s(RV_STORE, 3, R_T0, R_A0, offsetof(c64_reservation, value)));
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, offsetof(c64_guest_context, exclusive_address)));
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        rv_count(e, offsetof(c64_native_frame, direct_loads));
        return;
    case C64_H_LDAR:
        atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
        rv_put(e, rv_i(RV_LOAD, R_A0, w == 3 ? 3u : (4u + w), R_A2, 0));
        rv_put(e, rv_fence(0x2, 0x3)); /* fence r, rw */
        if (h->rd < 31)
            write_gpr(e, h->rd, R_A0);
        rv_count(e, offsetof(c64_native_frame, direct_loads));
        return;
    case C64_H_STLR: {
        unsigned val = gpr(e, h->rd, R_T0, false);
        if (w >= 2 && !lse2) {
            /* Aligned 32/64-bit STLR: single RCsc amoswap.aqrl avoids two fences. */
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_atomic(0, w, R_A2, val, 1u, true, true));
        } else {
            rv_put(e, rv_fence(0x3, 0x1)); /* fence rw, w */
            atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
            rv_put(e, rv_s(RV_STORE, w, R_A2, val, 0));
            rv_put(e, rv_fence(0x3, 0x3)); /* fence rw, rw (RCsc) */
        }
        atomic_stamp_write(e, skip_gen);
        rv_count(e, offsetof(c64_native_frame, direct_stores));
        return;
    }
    case C64_H_LDADD:
    case C64_H_LDCLR:
    case C64_H_LDEOR:
    case C64_H_LDSET:
    case C64_H_SWP: {
        unsigned val = gpr(e, h->rm, R_T0, false);
        if (h->id == C64_H_LDCLR) {
            rv_put(e, rv_i(RV_IMM, R_T0, 4, val, -1)); /* not t0, val */
            val = R_T0;
        }
        unsigned amo_op = h->id == C64_H_LDADD ? 0u
                        : h->id == C64_H_SWP   ? 1u
                        : h->id == C64_H_LDEOR ? 4u
                        : h->id == C64_H_LDSET ? 8u
                                               : 12u;
        bool aq = (h->word & (1u << 23)) != 0;
        bool rl = (h->word & (1u << 22)) != 0;
        atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
        rv_put(e, rv_atomic(R_A0, w, R_A2, val, amo_op, aq || rl, rl));
        atomic_stamp_write(e, skip_gen);
        if (h->rd < 31) {
            if (w == 2)
                rv_extend(e, R_A0, R_A0, 32, false);
            write_gpr(e, h->rd, R_A0);
        }
        rv_count(e, offsetof(c64_native_frame, direct_stores));
        return;
    }
    case C64_H_CAS: {
        unsigned exp = gpr(e, h->rm, R_T1, false);
        if (w == 2) {
            rv_extend(e, R_T1, exp, 32, true);
            exp = R_T1;
        }
        unsigned des = gpr(e, h->rd, R_T2, false);
        bool aq = (h->word & (1u << 22)) != 0;
        bool rl = (h->word & (1u << 15)) != 0;
        uint32_t retry = rv_offset(e);
        atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
        rv_put(e, rv_atomic(R_A0, w, R_A2, 0, 2, aq, false)); /* lr.w/d[.aq] */
        uint32_t mismatch = rv_edge(e, rv_b(1, R_A0, exp, 0));
        atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
        rv_put(e, rv_atomic(R_T0, w, R_A2, des, 3, rl, rl)); /* sc.w/d[.aqrl] */
        rv_bind(e, rv_edge(e, rv_b(1, R_T0, 0, 0)), retry);
        atomic_stamp_write(e, skip_gen);
        uint32_t done = rv_edge(e, rv_j(0, 0));
        rv_bind(e, mismatch, rv_offset(e));
        /* Even when old != expected, AArch64 CAS still requires write permission
           on the target page. For high-VA hits, hi_tlb already verified FAST_WRITE
           above; only low-VA direct-aperture hits probe direct.permissions[]. */
        rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
        uint32_t hi_verified = rv_edge(e, rv_b(1, R_T0, 0, 0));
        rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
        rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
        rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_WRITE | C64_PERM_EXEC));
        rv_li(e, R_T1, C64_PERM_WRITE);
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
        rv_bind(e, hi_verified, rv_offset(e));
        atomic_clear_monitor(e);
        rv_bind(e, done, rv_offset(e));
        if (h->rm < 31) {
            if (w == 2)
                rv_extend(e, R_A0, R_A0, 32, false);
            write_gpr(e, h->rm, R_A0);
        }
        rv_count(e, offsetof(c64_native_frame, direct_stores));
        return;
    }
    default:
        e->status = C64_ERR_FORMAT;
        return;
    }
}

void rv_vector_emit(rv_emitter *e, unsigned i) {
    c64_helper h;
    if (!c64_helper_classify(e->unit->origins[i].word, &h)) {
        e->status = C64_ERR_FORMAT;
        return;
    }
    if (rv_atomic_form(&h, e->art->key.flags)) {
        atomic_emit(e, &h, i);
        return;
    }
    if (!rv_has(e, C64_RVV) || !rv_vector_form(&h)) {
        e->status = C64_ERR_FORMAT;
        return;
    }
    if (h.count) {
        memory(e, &h, i);
        return;
    }
    if (scalar_fp_form(&h)) {
        scalar_fp_emit(e, &h, i);
        return;
    }
    unsigned d = h.rd, n = h.rn, m = h.rm;
    if (h.length == 8 &&
        (h.id == C64_H_VAND || h.id == C64_H_VBIC || h.id == C64_H_VORR ||
         h.id == C64_H_VEOR || h.id == C64_H_VNOT) &&
        !(e->q_loaded & (bit(n) | (h.id == C64_H_VNOT ? 0u : bit(m))))) {
        if (n < 8 && (e->f_loaded & bit(n)) && (e->f_double & bit(n)))
            rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T0, 10u + n, 0));
        else {
            flush_scalar_one(e, n);
            flush_one(e, n);
            rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), vec_offset(n)));
        }
        if (h.id != C64_H_VNOT) {
            if (m < 8 && (e->f_loaded & bit(m)) && (e->f_double & bit(m)))
                rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T1, 10u + m, 0));
            else {
                flush_scalar_one(e, m);
                flush_one(e, m);
                rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), vec_offset(m)));
            }
        }
        switch (h.id) {
        case C64_H_VAND: rv_alu(e, R_A0, 7, R_T0, R_T1, 0); break;
        case C64_H_VORR: rv_alu(e, R_A0, 6, R_T0, R_T1, 0); break;
        case C64_H_VEOR: rv_alu(e, R_A0, 4, R_T0, R_T1, 0); break;
        case C64_H_VNOT: rv_put(e, rv_i(RV_IMM, R_A0, 4, R_T0, -1)); break;
        case C64_H_VBIC:
            if (rv_has(e, C64_ZBB))
                rv_put(e, rv_scalar(RV_ANDN, R_A0, R_T0, R_T1));
            else {
                rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
                rv_alu(e, R_A0, 7, R_T0, R_T1, 0);
            }
            break;
        default: break;
        }
        if (d < 8) {
            rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, 10u + d, R_A0, 0));
            e->q_loaded &= ~bit(d);
            e->q_dirty &= ~bit(d);
            e->f_loaded |= (uint8_t)bit(d);
            e->f_dirty |= (uint8_t)bit(d);
            e->f_double |= (uint8_t)bit(d);
            e->f_ever_used = true;
        } else {
            int off = vec_offset(d);
            rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, off));
            rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
            e->q_loaded &= ~bit(d);
            e->q_dirty &= ~bit(d);
        }
        return;
    }
    unsigned size = h.size;
    if (h.id == C64_H_MOVI_WORD || h.id == C64_H_MOVI_MSL || h.id == C64_H_VFIMM_S)
        size = 4;
    if (h.id == C64_H_MOVI_H)
        size = 2;
    if (h.id == C64_H_ADDP_SCALAR || h.id == C64_H_MOVI_D || h.id == C64_H_VFIMM_D)
        size = 8;
    if (h.id == C64_H_CNT || h.id == C64_H_EXT || h.id == C64_H_TBL || h.id == C64_H_TBX)
        size = 1;
    if ((h.id >= C64_H_VAND && h.id <= C64_H_VEOR) || h.id == C64_H_VNOT ||
        h.id == C64_H_BIT || h.id == C64_H_BIF || h.id == C64_H_BSL)
        size = e->q_size ? e->q_size : 1;
    config(e, size);
    uint32_t reads = h.effects.read_vec, reserved = reads | bit(d);
    while (reads) {
        unsigned rq = (unsigned)__builtin_ctz(reads);
        if (rq < 8 && (e->f_dirty & bit(rq))) {
            flush_scalar_one(e, rq);
            e->q_loaded &= ~bit(rq);
        }
        load(e, rq);
        reads &= reads - 1;
    }
    switch (h.id) {
    case C64_H_UZP1:
    case C64_H_UZP2:
        unzip(e, &h, reserved);
        break;
    case C64_H_ZIP1:
    case C64_H_ZIP2:
    case C64_H_TRN1:
    case C64_H_TRN2:
    case C64_H_REV16:
    case C64_H_REV32:
    case C64_H_REV64:
    case C64_H_EXT:
    case C64_H_TBL:
    case C64_H_TBX:
        permute_emit(e, &h, reserved);
        break;
    case C64_H_XTN:
    case C64_H_SHRN:
    case C64_H_ADDHN:
    case C64_H_QXTN:
    case C64_H_QSHRN:
        narrow_emit(e, &h, reserved);
        break;
    case C64_H_UMLAL:
    case C64_H_UMULL:
    case C64_H_SMULL:
    case C64_H_UADDW:
    case C64_H_UADDL:
    case C64_H_SSUBL:
    case C64_H_UABDL:
    case C64_H_ABAL:
        widen_emit(e, &h, reserved);
        break;
    case C64_H_VMUL_ELEM:
    case C64_H_MLA_ELEM:
    case C64_H_QDMULH:
    case C64_H_QDMULH_ELEM:
        elem_int_emit(e, &h, reserved);
        break;
    case C64_H_USHL:
        shift_var_emit(e, &h, reserved);
        break;
    case C64_H_VFRINTM:
        vfrint_emit(e, &h, i, reserved);
        break;
    case C64_H_UADDLP: {
        bool unsign = (h.word & bit(29)) != 0;
        bool acc = (h.word & bit(14)) != 0;
        unsigned sh = size * 8u;
        unsigned lo = scratch(e, &reserved), hi = scratch(e, &reserved);
        config(e, 2u * size);
        unsigned rfn = unsign ? 40u : 41u;
        if (sh >= 32u) {
            rv_li(e, R_A0, sh);
            op(e, 37, VX, lo, n, R_A0);
            op(e, rfn, VX, lo, lo, R_A0);
            op(e, rfn, VX, hi, n, R_A0);
        } else {
            op(e, 37, VI, lo, n, sh);
            op(e, rfn, VI, lo, lo, sh);
            op(e, rfn, VI, hi, n, sh);
        }
        if (acc) {
            op(e, 0, VV, lo, lo, hi);
            op(e, 0, VV, d, d, lo);
        } else {
            op(e, 0, VV, d, lo, hi);
        }
        break;
    }
    case C64_H_UADDLV: {
        bool unsign = (h.word & bit(29)) != 0;
        unsigned z = scratch(e, &reserved), tmp = scratch(e, &reserved);
        config(e, 2u * size);
        op(e, 23, VI, z, 0, 0);
        if (h.length == 8) {
            rv_put(e, m1_half_config(size));
            e->q_size = 0;
        } else {
            config(e, size);
        }
        op(e, unsign ? 48u : 49u, VV, tmp, n, z); /* vwredsumu.vs / vwredsum.vs */
        config(e, 2u * size);
        op(e, 16, MVV, R_A0, tmp, 0);
        if (2u * size < 8u)
            rv_extend(e, R_A0, R_A0, 16u * size, false);
        config(e, 8);
        op(e, 23, VI, d, 0, 0);
        op(e, 16, MVX, d, 0, R_A0);
        break;
    }
    case C64_H_URSHR: {
        bool unsign = (h.word & bit(29)) != 0;
        unsigned sh = h.shift;
        if (sh == size * 8u) {
            if (unsign) {
                unsigned s = sh - 1u;
                if (s >= 32u) {
                    rv_li(e, R_A0, s);
                    op(e, 40, VX, d, n, R_A0);
                } else {
                    op(e, 40, VI, d, n, s);
                }
            } else {
                op(e, 23, VI, d, 0, 0);
            }
        } else {
            rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
            unsigned fn = unsign ? 42u : 43u;  /* vssrl / vssra */
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, fn, VX, d, n, R_A0);
            } else {
                op(e, fn, VI, d, n, sh);
            }
        }
        break;
    }
    case C64_H_USRA:
    case C64_H_SSRA: {
        bool unsign = h.id == C64_H_USRA;
        bool round = (h.word & bit(13)) != 0;
        unsigned sh = h.shift;
        if (sh == size * 8u) {
            if (round && unsign) {
                unsigned t = scratch(e, &reserved), s = sh - 1u;
                if (s >= 32u) {
                    rv_li(e, R_A0, s);
                    op(e, 40, VX, t, n, R_A0);
                } else {
                    op(e, 40, VI, t, n, s);
                }
                op(e, 0, VV, d, d, t);
            } else if (!round && !unsign) {
                unsigned t = scratch(e, &reserved), s = sh - 1u;
                if (s >= 32u) {
                    rv_li(e, R_A0, s);
                    op(e, 41, VX, t, n, R_A0);
                } else {
                    op(e, 41, VI, t, n, s);
                }
                op(e, 0, VV, d, d, t);
            }
        } else {
            unsigned t = scratch(e, &reserved);
            if (round)
                rv_put(e, rv_csr(0, 5, 0, 0x00a)); /* vxrm = rnu */
            unsigned fn = round ? (unsign ? 42u : 43u) : (unsign ? 40u : 41u);
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, fn, VX, t, n, R_A0);
            } else {
                op(e, fn, VI, t, n, sh);
            }
            op(e, 0, VV, d, d, t);
        }
        break;
    }
    case C64_H_UQADD_SUB: {
        bool unsign = (h.word & bit(29)) != 0;
        bool sub = (h.word & bit(13)) != 0;
        rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
        if (h.length == 8) {
            rv_put(e, m1_half_config(size));
            e->q_size = 0;
        }
        op(e, sub ? (unsign ? 34u : 35u) : (unsign ? 32u : 33u), VV, d, n, m);
        flush_vxsat_or(e, 0);
        break;
    }
    case C64_H_UHADD: {
        bool unsign = (h.word & bit(29)) != 0;
        bool sub = (h.word & bit(13)) != 0;
        bool round = !sub && ((h.word & bit(12)) != 0);
        rv_put(e, rv_csr(0, 5, round ? 0u : 2u, 0x00a)); /* vxrm = rnu / rdn */
        op(e, sub ? (unsign ? 10u : 11u) : (unsign ? 8u : 9u), MVV, d, n, m);
        break;
    }
    case C64_H_UABD:
    case C64_H_ABA: {
        bool unsign = (h.word & bit(29)) != 0;
        unsigned hi = scratch(e, &reserved), lo = scratch(e, &reserved);
        op(e, unsign ? 6u : 7u, VV, hi, n, m);
        op(e, unsign ? 4u : 5u, VV, lo, n, m);
        if (h.id == C64_H_ABA) {
            op(e, 2, VV, hi, hi, lo);
            op(e, 0, VV, d, d, hi);
        } else {
            op(e, 2, VV, d, hi, lo);
        }
        break;
    }
    case C64_H_USHLL:
    case C64_H_SSHLL:
    case C64_H_SHLL: {
        unsigned src = n;
        unsigned skip = h.length == 16 ? 8u / size : 0;
        if (skip || src == d) {
            src = scratch(e, &reserved);
            op(e, 15, VI, src, n, skip);
        }
        config(e, 2u * size);
        op(e, 18, MVV, d, src, h.id == C64_H_SSHLL ? 7u : 6u); /* vsext.vf2 / vzext.vf2 */
        unsigned sh = h.id == C64_H_SHLL ? size * 8u : h.shift;
        if (sh) {
            if (sh >= 32u) {
                rv_li(e, R_A0, sh);
                op(e, 37, VX, d, d, R_A0);
            } else {
                op(e, 37, VI, d, d, sh);
            }
        }
        break;
    }
    case C64_H_DUP_SCALAR: {
        unsigned t = n;
        if (h.lane_index) {
            t = scratch(e, &reserved);
            op(e, 15, VI, t, n, h.lane_index);
        }
        op(e, 16, MVV, R_A0, t, 0);
        if (size < 8)
            rv_extend(e, R_A0, R_A0, 8u * size, false);
        config(e, 8);
        op(e, 23, VI, d, 0, 0);
        op(e, 16, MVX, d, 0, R_A0);
        break;
    }
    case C64_H_VAND:
        op(e, 9, VV, d, n, m);
        break;
    case C64_H_BIT: {
        unsigned t = scratch(e, &reserved);
        op(e, 11, VV, t, d, n);
        op(e, 9, VV, t, t, m);
        op(e, 11, VV, d, d, t);
        break;
    }
    case C64_H_BIF: {
        unsigned t = scratch(e, &reserved);
        op(e, 11, VV, t, n, d);
        op(e, 9, VV, t, t, m);
        op(e, 11, VV, d, n, t);
        break;
    }
    case C64_H_BSL: {
        unsigned t = scratch(e, &reserved);
        op(e, 11, VV, t, n, m);
        op(e, 9, VV, t, t, d);
        op(e, 11, VV, d, m, t);
        break;
    }
    case C64_H_VABS: {
        unsigned t = scratch(e, &reserved);
        op(e, 3, VX, t, n, 0);
        op(e, 7, VV, d, n, t);
        break;
    }
    case C64_H_VFP_SIGN: {
        uint64_t sbit = size == 4 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
        if (h.word & bit(29)) {
            rv_li(e, R_A0, sbit);
            op(e, 11, VX, d, n, R_A0); /* vxor.vx */
        } else {
            rv_li(e, R_A0, ~sbit);
            op(e, 9, VX, d, n, R_A0); /* vand.vx */
        }
        break;
    }
    case C64_H_VFIMM_S:
    case C64_H_VFIMM_D: {
        unsigned imm = c64_modified_immediate(h.word, 1);
        unsigned exp = (imm & 64u) ? (size == 4 ? 124u : 1020u) : (size == 4 ? 128u : 1024u);
        unsigned frac = size == 4 ? 23u : 52u;
        uint64_t sbit = size == 4 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
        uint64_t val = ((imm & 128u) ? sbit : 0) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
                       ((uint64_t)(imm & 15u) << (frac - 4u));
        rv_li(e, R_A0, val);
        op(e, 23, VX, d, 0, R_A0);
        break;
    }
    case C64_H_DUP_ELEMENT: {
        if (d == n) {
            unsigned t = scratch(e, &reserved);
            op(e, 12, VI, t, n, h.lane_index);
            op(e, 23, VV, d, 0, t);
        } else {
            op(e, 12, VI, d, n, h.lane_index);
        }
        break;
    }
    case C64_H_CMTST:
    case C64_H_CMEQ:
    case C64_H_CMEQ_ZERO:
    case C64_H_CMHS:
    case C64_H_CMHI:
    case C64_H_CMGT:
    case C64_H_CMGE:
    case C64_H_CMGT_ZERO:
    case C64_H_CMGE_ZERO:
    case C64_H_CMLT_ZERO:
    case C64_H_CMLE_ZERO: {
        if (d != 0 && (e->q_dirty & 1u))
            context_mem(e, true, 0);
        reserved |= 1u;
        unsigned z = scratch(e, &reserved);
        unsigned out = d == 0 ? scratch(e, &reserved) : d;
        op(e, 23, VI, z, 0, 0);
        switch (h.id) {
        case C64_H_CMTST: {
            unsigned t = scratch(e, &reserved);
            op(e, 9, VV, t, n, m);
            op(e, 25, VI, 0, t, 0);
            break;
        }
        case C64_H_CMEQ_ZERO: op(e, 24, VI, 0, n, 0); break;
        case C64_H_CMEQ: op(e, 24, VV, 0, n, m); break;
        case C64_H_CMHI: op(e, 26, VV, 0, m, n); break;
        case C64_H_CMHS: op(e, 28, VV, 0, m, n); break;
        case C64_H_CMGT: op(e, 27, VV, 0, m, n); break;
        case C64_H_CMGE: op(e, 29, VV, 0, m, n); break;
        case C64_H_CMGT_ZERO: op(e, 31, VI, 0, n, 0); break;
        case C64_H_CMGE_ZERO: op(e, 31, VI, 0, n, 31); break;
        case C64_H_CMLT_ZERO: op(e, 29, VI, 0, n, 31); break;
        default: op(e, 29, VI, 0, n, 0); break; /* C64_H_CMLE_ZERO */
        }
        e->q_loaded &= ~1u;
        e->q_dirty &= ~1u;
        rv_put(e, rv_vop(23, VI, out, z, 31) & ~bit(25)); /* vmerge.vim out, z, -1, v0 */
        if (d == 0)
            op(e, 23, VV, 0, 0, out);
        break;
    }
    case C64_H_VFCMEQ:
    case C64_H_VFCMEQ_ZERO:
    case C64_H_VFCMP_REG:
    case C64_H_VFCMP_ZERO: {
        if (e->q_dirty & 1u)
            context_mem(e, true, 0);
        e->q_loaded &= ~1u;
        e->q_dirty &= ~1u;
        reserved |= 1u;
        unsigned z = scratch(e, &reserved);
        unsigned out = d == 0 ? scratch(e, &reserved) : d;
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
            e->fpcr_checked = true;
        }
        if (h.length == 8) {
            rv_put(e, two_s_config());
            e->q_size = 0;
        }
        op(e, 23, VI, z, 0, 0);
        if (h.id == C64_H_VFCMEQ)
            op(e, 24, FVV, 0, n, m);
        else if (h.id == C64_H_VFCMEQ_ZERO)
            op(e, (h.word & bit(29)) ? 25u : 24u, FVV, 0, n, z);
        else if (h.id == C64_H_VFCMP_REG)
            op(e, (h.word & bit(23)) ? 27u : 25u, FVV, 0, m, n);
        else {
            bool less = (h.word & bit(13)) != 0;
            bool eq = (h.word & bit(29)) != 0;
            if (less)
                op(e, 27, FVV, 0, n, z);
            else
                op(e, eq ? 25u : 27u, FVV, 0, z, n);
        }
        rv_put(e, rv_csr(R_A0, 2, 0, 1));
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        rv_put(e, rv_vop(23, VI, out, z, 31) & ~bit(25)); /* vmerge.vim out, z, -1, v0 */
        if (d == 0)
            op(e, 23, VV, 0, 0, out);
        break;
    }
    case C64_H_VSCVTF:
    case C64_H_VUCVTF:
        if (h.id == C64_H_VUCVTF && (h.word & bit(23))) {
            floating(e, &h, i, reserved);
            break;
        }
        if (!e->fpcr_checked) {
            struct rv_vec_cold *vc = alloc_vec_cold(e, i);
            if (!vc)
                return;
            rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
            e->fpcr_checked = true;
        }
        if (h.length == 8) {
            rv_put(e, two_s_config());
            e->q_size = 0;
        }
        op(e, 18, FVV, d, n, h.id == C64_H_VSCVTF ? 3u : 2u);
        e->fflags_pending = true;
        break;
    case C64_H_VFCVTA:
    case C64_H_VFCVTZS:
    case C64_H_VFCVTZU: {
        unsigned mode = h.id == C64_H_VFCVTA
                            ? 4u
                            : (((h.word >> 11) & 2u) | ((h.word >> 23) & 1u));
        bool uns = h.id == C64_H_VFCVTA ? ((h.word & (1u << 29)) != 0) : (h.id == C64_H_VFCVTZU);
        unsigned vs1 = mode == 3u ? (uns ? 6u : 7u) : (uns ? 0u : 1u);
        bool direct_dst = !(e->q_dirty & bit(d)) && d != n;
        unsigned result = direct_dst ? d : scratch(e, &reserved);
        struct rv_vec_cold *vc = alloc_vec_cold(e, i);
        if (!vc)
            return;
        if (!e->fpcr_checked) {
            rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
            vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
            e->fpcr_checked = true;
        }
        if (h.length == 8) {
            rv_put(e, two_s_config());
            e->q_size = 0;
        }
        unsigned frm = mode == 1u ? 3u : mode == 2u ? 2u : mode == 4u ? 4u : 0u;
        if (frm)
            rv_put(e, rv_csr(0, 5, frm, 2)); /* fsrmi rup / rdn / rmm */
        op(e, 18, FVV, result, n, vs1);
        if (frm)
            rv_put(e, rv_csr(0, 5, 0, 2)); /* fsrmi rne */
        rv_put(e, rv_csr(R_A0, 2, 0, 1));
        rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, 0x1e));
        vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        e->fflags_pending = true;
        if (!direct_dst)
            op(e, 23, VV, d, 0, result);
        break;
    }
    case C64_H_CNT: {
        unsigned t = scratch(e, &reserved);
        rv_li(e, R_A0, 0x55);
        op(e, 40, VI, t, n, 1);
        op(e, 9, VX, t, t, R_A0);
        op(e, 2, VV, d, n, t);
        rv_li(e, R_A0, 0x33);
        op(e, 40, VI, t, d, 2);
        op(e, 9, VX, t, t, R_A0);
        op(e, 9, VX, d, d, R_A0);
        op(e, 0, VV, d, d, t);
        op(e, 40, VI, t, d, 4);
        op(e, 0, VV, d, d, t);
        op(e, 9, VI, d, d, 15);
        break;
    }
    case C64_H_MOVI_D: {
        uint32_t imm = c64_modified_immediate(h.word, 1);
        uint64_t mask = 0;
        for (unsigned b = 0; b < 8; ++b)
            if (imm & (1u << b))
                mask |= UINT64_C(255) << (8 * b);
        rv_li(e, R_A0, mask);
        op(e, 23, VX, d, 0, R_A0);
        break;
    }
    case C64_H_BIC_IMM:
    case C64_H_BIC_WORD:
    case C64_H_ORR_IMM: {
        uint64_t imm = c64_modified_immediate(h.word, size);
        bool set = h.id == C64_H_ORR_IMM;
        rv_li(e, R_A0, set ? imm : ~imm);
        op(e, set ? 10u : 9u, VX, d, d, R_A0);
        break;
    }
    case C64_H_VBIC: {
        unsigned t = scratch(e, &reserved);
        op(e, 11, VI, t, m, 31);
        op(e, 9, VV, d, n, t);
        break;
    }
    case C64_H_VORR:
        op(e, 10, VV, d, n, m);
        break;
    case C64_H_VEOR:
        op(e, 11, VV, d, n, m);
        break;
    case C64_H_VNOT:
        op(e, 11, VI, d, n, 31);
        break;
    case C64_H_VADD:
        op(e, 0, VV, d, n, m);
        break;
    case C64_H_VSUB:
        op(e, 2, VV, d, n, m);
        break;
    case C64_H_VMUL:
        op(e, 37, MVV, d, n, m);
        break;
    case C64_H_VMLA:
        op(e, 45, MVV, d, n, m);
        break;
    case C64_H_VMLS:
        op(e, 47, MVV, d, n, m);
        break;
    case C64_H_SMIN:
        op(e, 5, VV, d, n, m);
        break;
    case C64_H_SMAX:
        op(e, 7, VV, d, n, m);
        break;
    case C64_H_UMIN:
        op(e, 4, VV, d, n, m);
        break;
    case C64_H_UMAX:
        op(e, 6, VV, d, n, m);
        break;
    case C64_H_VNEG:
        op(e, 3, VX, d, n, 0);
        break;
    case C64_H_DUP:
        op(e, 23, VX, d, 0, gpr(e, n, R_A0, false));
        break;
    case C64_H_SHL:
    case C64_H_SSHR:
    case C64_H_USHR: {
        unsigned shift = h.shift;
        if (shift == size * 8 && h.id == C64_H_USHR)
            op(e, 23, VI, d, 0, 0);
        else {
            if (shift == size * 8)
                --shift;
            if (shift >= 32)
                rv_li(e, R_A0, shift);
            op(e,
               h.id == C64_H_SHL    ? 37
               : h.id == C64_H_SSHR ? 41
                                    : 40,
               shift >= 32 ? VX : VI, d, n, shift >= 32 ? R_A0 : shift);
        }
        break;
    }
    case C64_H_MOVI_BYTE:
    case C64_H_MOVI_H:
    case C64_H_MOVI_MSL:
    case C64_H_MOVI_WORD: {
        uint32_t imm;
        if (h.id == C64_H_MOVI_MSL) {
            unsigned sh = (h.word & bit(12)) ? 16u : 8u;
            imm = (c64_modified_immediate(h.word, 1) << sh) | (uint32_t)c64_low_mask(sh);
            if (h.word & bit(29))
                imm = ~imm;
        } else {
            imm = c64_modified_immediate(h.word, size);
            if ((h.id == C64_H_MOVI_WORD || h.id == C64_H_MOVI_H) && (h.word & bit(29)))
                imm = ~imm;
        }
        rv_li(e, R_A0, imm);
        op(e, 23, VX, d, 0, R_A0);
        break;
    }
    case C64_H_ADDV:
    case C64_H_UMINV:
    case C64_H_UMAXV:
    case C64_H_ADDP_SCALAR:
        reduction(e, &h, size, reserved);
        break;
    case C64_H_ADDP:
    case C64_H_UMINP:
    case C64_H_UMAXP:
        pairwise(e, &h, reserved);
        break;
    case C64_H_UMOV: {
        unsigned t = n;
        if (h.lane_index) {
            t = scratch(e, &reserved);
            op(e, 15, VI, t, n, h.lane_index);
        }
        op(e, 16, MVV, R_A0, t, 0);
        rv_extend(e, R_A0, R_A0, 8u * h.size, false);
        if (d < 31)
            write_gpr(e, d, R_A0);
        return;
    }
    default:
        floating(e, &h, i, reserved);
        break;
    }
    bool widens_128 = h.id == C64_H_UMLAL || h.id == C64_H_UMULL || h.id == C64_H_SMULL ||
                      h.id == C64_H_USHLL || h.id == C64_H_SSHLL || h.id == C64_H_SHLL ||
                      h.id == C64_H_UADDW || h.id == C64_H_UADDL || h.id == C64_H_SSUBL ||
                      h.id == C64_H_UABDL || h.id == C64_H_ABAL ||
                      ((h.id == C64_H_VMUL_ELEM || h.id == C64_H_MLA_ELEM) && (h.word & bit(13)));
    if (h.length == 8 && !widens_128 && h.id != C64_H_DUP_SCALAR && h.id != C64_H_UADDLV) {
        config(e, 8);
        op(e, 16, MVV, R_A0, d, 0);
        op(e, 23, VI, d, 0, 0);
        op(e, 16, MVX, d, 0, R_A0);
    }
    e->q_dirty |= bit(d);
    e->q_loaded |= bit(d);
    if (d < 8) {
        e->f_loaded &= (uint8_t)~bit(d);
        e->f_dirty &= (uint8_t)~bit(d);
    }
}
