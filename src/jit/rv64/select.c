#include "jit/rv64/rv64.h"
#include "vm/vm.h"
#include <string.h>

static bool val_upper_zero(const rv_emitter *e, c64_value v) {
    if (!v)
        return true;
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

static bool narrow_result(const c64_ir_op *p) {
    switch (p->tag) {
    case C64_IR_IMPORT:
    case C64_IR_LOAD:
    case C64_IR_CONST:
    case C64_IR_AND:
    case C64_IR_OR:
    case C64_IR_XOR:
        return true;
    case C64_IR_EXTEND:
        return !p->mode && p->bits <= 32;
    case C64_IR_LSR:
        return p->imm != 0;
    case C64_IR_UNARY:
        return p->mode != C64_REVERSE_BITS;
    case C64_IR_BITFIELD:
        return p->mode == C64_FIELD_UNSIGNED &&
               (p->imm <= p->bits ||
                (p->type == C64_I32 && (p->bits + 1u) + (32u - (unsigned)p->imm) < 32u));
    case C64_IR_SELECT:
        return p->mode == C64_SELECT || (p->mode == C64_INCREMENT && !p->a && !p->b);
    default:
        return false;
    }
}
static bool immediate(const c64_ir *u, const c64_ir_op *p, int *imm, unsigned *f) {
    if (!p->b || u->ops[u->definitions[p->b - 1]].tag != C64_IR_CONST)
        return false;
    uint64_t k = u->ops[u->definitions[p->b - 1]].imm;
    switch (p->tag) {
    case C64_IR_SUB:
        k = 0 - k;
        [[fallthrough]];
    case C64_IR_ADD:
        *f = 0;
        break;
    case C64_IR_AND:
        *f = 7;
        break;
    case C64_IR_OR:
        *f = 6;
        break;
    case C64_IR_XOR:
        *f = 4;
        break;
    default:
        return false;
    }
    if (p->type == C64_I32 && (p->tag == C64_IR_SUB || p->tag == C64_IR_ADD))
        k = c64_sign_extend(k, 32);
    if (k != c64_sign_extend(k, 12))
        return false;
    *imm = (int)(int64_t)k;
    return true;
}

static void operation(rv_emitter *e, const c64_ir_op *p) {
    if (e->dead_write[p - e->unit->ops] || e->dead_flags[p - e->unit->ops])
        return;
    if (p->dst && e->omit[p->dst - 1])
        return;
    if (e->chain && p->tag == C64_IR_CONST && !e->locations[p->dst - 1])
        return;
    if (e->fused && (size_t)(p - e->unit->ops) == e->flag_op) {
        if (!e->edge_flags && e->unit->term.tag != C64_CONDITIONAL) {
            e->a0_val = 0;
            rv_defer_flags(e, p);
        }
        return;
    }
    if ((p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS) &&
        e->flag_mode[p - e->unit->ops] == 1) {
        e->a0_val = 0;
        rv_defer_flags(e, p);
        return;
    }
    size_t op_idx = (size_t)(p - e->unit->ops);
    uint32_t op_start = e->art->word_count;
    bool a0_reuse =
        e->chain &&
        (p->tag == C64_IR_WRITE ||
         (p->tag >= C64_IR_ADD && p->tag <= C64_IR_XOR) ||
         (p->tag >= C64_IR_LSL && p->tag <= C64_IR_ASR) ||
         (p->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) ||
         p->tag == C64_IR_EXTEND ||
         (p->tag == C64_IR_LOAD && rv_has(e, C64_DIRECT_VA) && !e->unit->vector_prefix &&
          !e->art->key.exact && !rv_has(e, C64_BIASED) && e->guarded[op_idx] &&
          !e->displacement[op_idx]));
    if (!a0_reuse)
        e->a0_val = 0;
    unsigned rd = p->dst && e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
    if (p->tag != C64_IR_SELECT && (p->tag != C64_IR_WRITE || e->art->host[p->reg] == R_A1))
        e->pred_flag_op = 0;
    unsigned result = R_A0;
    struct rv_pattern pattern = e->patterns[p - e->unit->ops];
    unsigned f;
    int imm;
    if (pattern.valid) {
        unsigned a = rv_input(e, pattern.a, R_T0);
        unsigned b = pattern.b ? rv_input(e, pattern.b, R_T1) : pattern.immediate;
        if (pattern.op == RV_CZERO_EQZ) {
            if (pattern.immediate == 0)
                rv_put(e, rv_i(RV_IMM, R_T1, 7, b, 1));
            else
                rv_put(e, rv_scalar(RV_BEXTI, R_T1, b, pattern.immediate));
            b = R_T1;
        }
        if (p->type == C64_I32 && (pattern.op == RV_MIN || pattern.op == RV_MAX)) {
            rv_extend(e, R_T0, a, 32, true);
            rv_extend(e, R_T1, b, 32, true);
            a = R_T0;
            b = R_T1;
        }
        rv_put(e, rv_scalar(pattern.op, rd, a, b));
        result = rd;
    } else if (p->tag == C64_IR_AND && e->unit->ops[e->unit->definitions[p->b - 1]].tag == C64_IR_CONST &&
               (e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT16_MAX ||
                e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT32_MAX)) {
        unsigned bits = e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT16_MAX ? 16u : 32u;
        rv_extend(e, rd, rv_input(e, p->a, R_T0), bits, false);
        result = rd;
    } else if (immediate(e->unit, p, &imm, &f)) {
        unsigned a = rv_input(e, p->a, R_T0);
        rv_put(e, rv_i(p->type == C64_I32 && f == 0 ? RV_IMMW : RV_IMM, rd, f, a, imm));
        result = rd;
    } else {
        c64_value base = e->address_base[p - e->unit->ops];
        const struct rv_sel_fold sf = e->sel_fold[p - e->unit->ops];
        bool sf_inc1 = sf.op == RV_SF_ADD &&
                       e->unit->ops[e->unit->definitions[sf.delta - 1]].tag == C64_IR_CONST &&
                       e->unit->ops[e->unit->definitions[sf.delta - 1]].imm == 1;
        unsigned a = 0;
        bool const_mem = false;
        e->const_mem_disp = 0;
        e->const_mem_active = false;
        if ((p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE) && e->chain &&
            rv_has(e, C64_DIRECT_VA) && !rv_has(e, C64_BIASED) &&
            rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
            e->guarded[op_idx]) {
            c64_value av = base ? base : p->a;
            if (!e->locations[av - 1]) {
                const c64_ir_op *ad = &e->unit->ops[e->unit->definitions[av - 1]];
                uint64_t addr = ad->imm + (uint64_t)(int64_t)e->displacement[op_idx];
                if (ad->tag == C64_IR_CONST && addr < C64_APERTURE &&
                    (p->alignment <= 1 || (addr & (p->alignment - 1)) == 0)) {
                    uint64_t hi = (addr + 0x800u) & ~UINT64_C(0xfff);
                    int64_t lo = (int64_t)(addr - hi);
                    if ((int64_t)(int32_t)hi == (int64_t)hi && lo >= -2048 && lo <= 2047) {
                        if (e->page_base_reg && hi == e->page_base_hi) {
                            a = e->page_base_reg;
                            e->const_mem_disp = (int)lo;
                            e->const_mem_active = true;
                            const_mem = true;
                        } else if (lo != 0 && rv_has(e, C64_FAST_LUI_MEM)) {
                            rv_put(e, rv_u(RV_LUI, R_T0, (unsigned)(hi >> 12) & 0xfffffu));
                            a = R_T0;
                            e->const_mem_disp = (int)lo;
                            e->const_mem_active = true;
                            const_mem = true;
                        }
                    }
                }
            }
        }
        unsigned r = (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) ? e->art->host[p->reg] : 0;
        bool const_write = p->tag == C64_IR_WRITE && r && !e->locations[p->a - 1] &&
                           e->unit->ops[e->unit->definitions[p->a - 1]].tag == C64_IR_CONST;
        if (!const_mem && !const_write)
            a = rv_input(e, base ? base : sf.op ? sf.base : p->a, R_T0);
        unsigned b = rv_input(e, sf.op ? (sf_inc1 ? 0 : sf.delta) : p->b, R_T1);
        uint32_t start = e->art->word_count;
        switch (p->tag) {
        case C64_IR_IMPORT:
            if (p->type == C64_I64 && (e->checked_gpr & (UINT32_C(1) << p->reg)))
                e->checked_val[p->dst - 1] = true;
            if (r)
                rv_extend(e, rd, r, e->low_only[p->dst - 1] || e->canonical_import[p->dst - 1]
                                        ? 64 : c64_ir_width(p->type), false);
            else
                rv_put(e, rv_i(RV_LOAD, rd, p->type == C64_I32 ? 6u : 3u, rv_ctx(e), p->reg * 8));
            result = rd;
            break;
        case C64_IR_WRITE:
            e->written_gpr |= UINT32_C(1) << p->reg;
            e->checked_gpr &= ~(UINT32_C(1) << p->reg);
            if (p->type == C64_I64 && e->checked_val[p->a - 1])
                e->checked_gpr |= UINT32_C(1) << p->reg;
            if (r) {
                if (const_write) {
                    uint64_t cval = e->unit->ops[e->unit->definitions[p->a - 1]].imm;
                    rv_li(e, r, p->type == C64_I32 ? (cval & UINT32_MAX) : cval);
                } else
                    rv_move(e, r, a);
            } else if (e->word_store[p - e->unit->ops])
                rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), a, p->reg * 8));
            else
                rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), a, p->reg * 8));
            break;
        case C64_IR_FLAGS:
        case C64_IR_COND_FLAGS:
        case C64_IR_LOGIC_FLAGS:
            if (e->flag_mode[p - e->unit->ops] == 1)
                rv_defer_flags(e, p);
            else
                rv_flags(e, p, a, b, rv_input(e, p->c, R_T2));
            break;
        case C64_IR_SIDE_EXIT:
            rv_side_exit(e, p);
            break;
        case C64_IR_LOAD:
        case C64_IR_STORE:
            rv_memory(e, p, a, b);
            e->const_mem_disp = 0;
            e->const_mem_active = false;
            if (e->chain)
                result = rd;
            break;
        case C64_IR_EXTEND:
            if ((!p->mode && p->bits == 32 &&
                 (e->low_only[p->dst - 1] ||
                  (!e->low_only[p->a - 1] && e->upper[p->a - 1] == C64_UPPER_ZERO))) ||
                (p->mode && p->bits == 32 && rv_is_sign32(e, p->a))) {
                if (e->locations[p->dst - 1] == e->locations[p->a - 1] && e->locations[p->dst - 1] != 0) {
                    if (e->a0_val == p->a && e->locations[p->dst - 1] < 0)
                        e->a0_val = p->dst;
                    return;
                }
                result = a;
                break;
            }
            uint32_t adef = e->unit->definitions[p->a - 1];
            if (p->mode && e->signed_load[adef] && p->bits == 8u * e->unit->ops[adef].size) {
                result = a;
                break;
            }
            [[fallthrough]];
        default:
            result = rv_integer(e, p, rd, a, b);
            if (result == R_A0 && e->art->word_count == start + 1 &&
                (e->art->words[start] >> 7 & 31) == R_A0) {
                e->art->words[start] = (e->art->words[start] & ~(31u << 7)) | (rd << 7);
                result = rd;
            }
            break;
        }
    }
    if (p->dst) {
        if (e->locations[p->dst - 1] == R_A1)
            e->pred_flag_op = 0;
        bool andn_clean = pattern.valid &&
                          (pattern.op == RV_ANDN || pattern.op == RV_CZERO_EQZ) &&
                          val_upper_zero(e, pattern.a);
        bool dirty_bitwise = false;
        if (!pattern.valid && p->type == C64_I32 && !e->low_only[p->dst - 1]) {
            if (p->tag == C64_IR_AND)
                dirty_bitwise = !val_upper_zero(e, p->a) && !val_upper_zero(e, p->b);
            else if (p->tag == C64_IR_OR || p->tag == C64_IR_XOR ||
                     (p->tag == C64_IR_SELECT && p->mode == C64_SELECT &&
                      !e->sel_fold[op_idx].op))
                dirty_bitwise = !val_upper_zero(e, p->a) || !val_upper_zero(e, p->b);
        }
        bool nonneg_add32 = false;
        if (p->type == C64_I32 && p->tag == C64_IR_ADD && !pattern.valid && p->a && p->b) {
            uint32_t da = e->unit->definitions[p->a - 1];
            const c64_ir_op *oa = &e->unit->ops[da];
            const c64_ir_op *db = &e->unit->ops[e->unit->definitions[p->b - 1]];
            bool is_s8 = (e->signed_load[da] && oa->size == 1) ||
                         (oa->tag == C64_IR_EXTEND && oa->mode && oa->bits == 8);
            if (is_s8 && db->tag == C64_IR_CONST && db->imm >= 128 && db->imm <= 0x7fffff00u)
                nonneg_add32 = true;
        }
        if (p->type == C64_I32 && !e->low_only[p->dst - 1] && !nonneg_add32 &&
            (!narrow_result(p) || dirty_bitwise ||
             (pattern.valid &&
              (pattern.op == RV_ORN || pattern.op == RV_XNOR ||
               ((pattern.op == RV_ANDN || pattern.op == RV_CZERO_EQZ) && !andn_clean) ||
               pattern.op == RV_MIN || pattern.op == RV_MAX || pattern.op == RV_SH1ADD ||
               pattern.op == RV_SH2ADD || pattern.op == RV_SH3ADD || pattern.op == RV_RORIW)))) {
            rv_extend(e, rd, result, 32, false);
            result = rd;
        }
        rv_output(e, p->dst, result);
        if (e->chain && e->locations[p->dst - 1] < 0 && result == R_A0)
            e->a0_val = p->dst;
        else if (e->art->word_count != op_start)
            e->a0_val = 0;
    } else if (p->tag != C64_IR_WRITE) {
        e->a0_val = 0;
    }
}

static void terminate(rv_emitter *e, const c64_ir *u) {
    const c64_terminator *t = &u->term;
    unsigned value = rv_input(e, t->value, R_T0);
    unsigned kind = C64_EXIT_BRANCH;
    if (t->tag == C64_CONDITIONAL || t->tag == C64_COMPARE_ZERO) {
        unsigned yes = 1;
        if (t->tag == C64_CONDITIONAL) {
            rv_predicate(e, t->condition);
            value = R_A5;
        } else
            yes = t->nonzero ? 1u : 0u;
        uint32_t taken = rv_edge(e, rv_b(yes, value, 0, 0));
        rv_li(e, R_A1, t->next.value);
        rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)u->instructions << 8);
        uint32_t done = rv_edge(e, rv_j(0, 0));
        rv_bind(e, taken, rv_offset(e));
        rv_li(e, R_A1, t->target.value);
        rv_li(e, R_A0, C64_EXIT_BRANCH | (uint64_t)u->instructions << 8);
        rv_bind(e, done, rv_offset(e));
    } else {
        if (t->tag == C64_INDIRECT)
            rv_move(e, R_A1, value);
        else
            rv_li(e, R_A1, t->tag == C64_DIRECT ? t->target.value : t->next.value);
        if (t->tag == C64_SYSCALL)
            kind = C64_EXIT_SYSCALL;
        if (t->tag == C64_FALLTHROUGH)
            kind = C64_EXIT_BLOCK;
        rv_li(e, R_A0, kind | (uint64_t)u->instructions << 8);
    }
    rv_put(e, rv_s(RV_STORE, 3, R_CTX, R_A1, offsetof(c64_guest_context, pc)));
}

static void pointer_guard(rv_emitter *e, uint32_t check, unsigned mask, unsigned shift) {
    unsigned combined = 0;
    for (unsigned g = 0; g < 32; ++g) {
        if (!(check & (UINT32_C(1) << g)))
            continue;
        unsigned r = e->art->host[g];
        if (!r) {
            unsigned dst = combined ? R_T1 : R_T0;
            rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), (int)g * 8));
            if (!combined) {
                combined = R_T0;
                continue;
            }
            r = R_T1;
        }
        if (combined) {
            rv_alu(e, R_T0, 6, combined, r, 0);
            combined = R_T0;
        } else
            combined = r;
    }
    if (mask)
        rv_alu(e, R_T0, 7, combined, mask, 0);
    else
        rv_shift_i(e, R_T0, combined, shift, C64_SHIFT_LSR);
}

/* A single cold exit handles every failed entry proof before any guest
   instruction retires. Self edges bypass guards for invariant registers. */
static unsigned entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]) {
    uint32_t written = 0, pointers = 0, scaled_idx = 0, sxtw_idx = 0, small_idx = 0, vec_writes = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        c64_helper h;
        if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h))
            vec_writes |= h.effects.write_gpr;
    }
    e->word_guards |= (e->loop_flag_sreg && !e->loop_flag_save) ? 0u : e->deferred_zext_iter1;
    e->nonneg32_guards &= ~vec_writes;
    e->word_guards &= ~(vec_writes | e->nonneg32_guards);
    unsigned count = 0, words = 0;
    for (unsigned g = 0; g < 32; ++g) {
        if (!(e->word_guards & (UINT32_C(1) << g)))
            continue;
        unsigned r = e->art->host[g];
        if (words)
            rv_alu(e, R_T0, 6, words, r, 0);
        words = words ? R_T0 : r;
    }
    if (words) {
        rv_shift_i(e, R_T0, words, 32, C64_SHIFT_LSR);
        exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    }
    unsigned nn = 0;
    for (unsigned g = 0; g < 32; ++g) {
        if (!(e->nonneg32_guards & (UINT32_C(1) << g)))
            continue;
        unsigned r = e->art->host[g];
        if (nn)
            rv_alu(e, R_T0, 6, nn, r, 0);
        nn = nn ? R_T0 : r;
    }
    if (nn) {
        rv_shift_i(e, R_T0, nn, 31, C64_SHIFT_LSR);
        exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
    }
    c64_guest_pc targets[2];
    size_t nsucc = c64_ir_successors(&u->term, targets);
    bool self = false;
    for (size_t s = 0; s < nsucc; ++s)
        self |= targets[s].value == u->entry.value;
    if (rv_has(e, C64_GUARD)) {
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if (p->tag == C64_IR_WRITE)
                written |= UINT32_C(1) << p->reg;
            if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
                continue;
            if (!u->vector_prefix && !e->guarded[i])
                continue;
            c64_pointer_proof proof;
            if (!c64_ir_pointer_proof(u, p, rv_has(e, C64_INDEX_GUARD), &proof))
                continue;
            if (!proof.constant &&
                (vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg)))
                continue;
            if (proof.index &&
                (vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg)))
                continue;
            e->guarded[i] = true;
            if (!proof.constant)
                pointers |= UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg;
            if (proof.index) {
                unsigned ig = u->ops[u->definitions[proof.index - 1]].reg;
                uint32_t ibit = UINT32_C(1) << ig;
                pointers |= ibit;
                if (proof.index_sxtw)
                    sxtw_idx |= ibit;
                else if (proof.index_shift)
                    scaled_idx |= ibit;
            }
        }
        for (uint32_t i = 0; u->vector_prefix && i < u->instructions; ++i) {
            c64_helper h;
            if (u->origins[i].opcode == C64_OP_SIMD &&
                c64_helper_classify(u->origins[i].word, &h) && h.count &&
                !h.register_post && h.address_mode != C64_ADDR_REGISTER &&
                h.offset <= 2047 &&
                !((written | vec_writes) & (UINT32_C(1) << h.rn)))
                pointers |= UINT32_C(1) << h.rn;
        }
    }
    e->aligned_bases &= ~vec_writes;
    uint32_t loop_proven = 0;
    if (rv_has(e, C64_GUARD) && !e->art->key.exact) {
        uint32_t check_written = pointers & written & ~vec_writes & ~e->aligned_bases;
        while (check_written) {
            unsigned g = (unsigned)__builtin_ctz(check_written);
            check_written &= check_written - 1;
            uint32_t last_w = UINT32_MAX, w_cnt = 0;
            for (uint32_t i = 0; i < u->count; ++i)
                if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == g) {
                    last_w = i;
                    ++w_cnt;
                }
            if (last_w == UINT32_MAX || u->ops[last_w].type != C64_I64)
                continue;
            c64_value lv = u->ops[last_w].a;
            for (uint32_t j = last_w + 1; j < u->count; ++j) {
                const c64_ir_op *q = &u->ops[j];
                if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || e->guarded[j] ||
                    !q->origin)
                    continue;
                bool clean_origin = true;
                for (uint32_t m = j; m-- && u->ops[m].origin == q->origin;)
                    if (u->ops[m].tag == C64_IR_WRITE || u->ops[m].tag == C64_IR_LOAD ||
                        u->ops[m].tag == C64_IR_STORE)
                        clean_origin = false;
                if (!clean_origin)
                    continue;
                c64_value av = e->address_base[j] ? e->address_base[j] : q->a;
                const c64_ir_op *def = &u->ops[u->definitions[av - 1]];
                if (av == lv || (def->tag == C64_IR_IMPORT && def->type == C64_I64 &&
                                 def->reg == g && u->definitions[av - 1] > last_w)) {
                    loop_proven |= UINT32_C(1) << g;
                    break;
                }
            }
            /* Stride-proven loop pointer/index: checked once before the loop,
               modified by a bounded constant stride <= 4096 (<= 512 for scaled
               index) and unconditionally dereferenced every iteration so it
               cannot step past the 64 KiB PROT_NONE aperture guard without
               trapping SIGSEGV into rv_memory_cold's C64_GUARD_EXIT check. */
            if (self && !(loop_proven & (UINT32_C(1) << g)) && !rv_has(e, C64_BIASED) &&
                w_cnt == 1) {
                const c64_ir_op *step = &u->ops[u->definitions[lv - 1]];
                if ((step->tag == C64_IR_ADD || step->tag == C64_IR_SUB) &&
                    step->type == C64_I64 && step->a && step->b) {
                    const c64_ir_op *sa = &u->ops[u->definitions[step->a - 1]];
                    const c64_ir_op *sb = &u->ops[u->definitions[step->b - 1]];
                    if (sa->tag == C64_IR_IMPORT && sa->reg == g && sb->tag == C64_IR_CONST) {
                        int64_t raw = (int64_t)sb->imm;
                        uint64_t mag = raw < 0 ? (uint64_t)(-raw) : (uint64_t)raw;
                        if (mag > 0 && mag <= 4096) {
                            for (uint32_t j = 0; j < u->count; ++j) {
                                const c64_ir_op *q = &u->ops[j];
                                if (q->tag == C64_IR_SIDE_EXIT &&
                                    (e->diamond_dst[j] || q->imm == u->entry.value))
                                    break;
                                if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) ||
                                    !e->guarded[j])
                                    continue;
                                c64_pointer_proof proof;
                                if (!c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), &proof) ||
                                    proof.constant || proof.offset < -4096 || proof.offset > 4096)
                                    continue;
                                bool ok_ptr =
                                    !proof.indexed &&
                                    u->ops[u->definitions[proof.base - 1]].reg == g;
                                bool ok_idx =
                                    proof.index && !proof.index_sxtw && rv_has(e, C64_INDEX_GUARD) &&
                                    mag <= 512 &&
                                    u->ops[u->definitions[proof.index - 1]].reg == g &&
                                    !((written | vec_writes) &
                                      (UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg));
                                if (ok_ptr || ok_idx) {
                                    loop_proven |= UINT32_C(1) << g;
                                    e->stride_proven = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            /* Derived stride-proven loop pointer: g = inv_base + (stride_idx << shift)
               where inv_base < 32 GiB, stride_idx_0 < 4096, positive step << shift <= 4096,
               and g is unconditionally dereferenced each iteration (e.g. ud 0xb70). */
            if (self && !(loop_proven & (UINT32_C(1) << g)) && !rv_has(e, C64_BIASED)) {
                const c64_ir_op *add = &u->ops[u->definitions[lv - 1]];
                if (add->tag == C64_IR_ADD && add->type == C64_I64 && add->a && add->b) {
                    bool deref_ok = false;
                    for (uint32_t j = 0; j < u->count; ++j) {
                        const c64_ir_op *q = &u->ops[j];
                        if (q->tag == C64_IR_SIDE_EXIT &&
                            (e->diamond_dst[j] || q->imm == u->entry.value))
                            break;
                        if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || !e->guarded[j])
                            continue;
                        c64_pointer_proof proof;
                        if (c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), &proof) &&
                            !proof.constant && !proof.indexed && proof.offset >= -4096 &&
                            proof.offset <= 4096 &&
                            u->ops[u->definitions[proof.base - 1]].reg == g) {
                            deref_ok = true;
                            break;
                        }
                    }
                    for (unsigned side = 0; deref_ok && side < 2; ++side) {
                        c64_value vb = side ? add->b : add->a;
                        c64_value vi = side ? add->a : add->b;
                        const c64_ir_op *ob = &u->ops[u->definitions[vb - 1]];
                        if (ob->tag != C64_IR_IMPORT || ob->type != C64_I64 || ob->reg == g ||
                            ((written | vec_writes | e->aligned_bases) & (UINT32_C(1) << ob->reg)))
                            continue;
                        unsigned shift = 0;
                        const c64_ir_op *oi = &u->ops[u->definitions[vi - 1]];
                        if (oi->tag == C64_IR_LSL && oi->type == C64_I64 && oi->imm <= 3) {
                            shift = (unsigned)oi->imm;
                            oi = &u->ops[u->definitions[oi->a - 1]];
                        }
                        if (oi->tag != C64_IR_ADD || oi->type != C64_I64 || !oi->a || !oi->b)
                            continue;
                        const c64_ir_op *ia = &u->ops[u->definitions[oi->a - 1]];
                        const c64_ir_op *ib = &u->ops[u->definitions[oi->b - 1]];
                        if (ia->tag != C64_IR_IMPORT || ia->type != C64_I64 ||
                            ib->tag != C64_IR_CONST)
                            continue;
                        unsigned ig = ia->reg;
                        if (ig == g || ig == ob->reg ||
                            ((vec_writes | e->aligned_bases) & (UINT32_C(1) << ig)))
                            continue;
                        int64_t step = (int64_t)ib->imm;
                        if (step <= 0 || ((uint64_t)step << shift) > 4096)
                            continue;
                        unsigned iw_cnt = 0;
                        bool iw_match = false;
                        for (uint32_t j = 0; j < u->count; ++j)
                            if (u->ops[j].tag == C64_IR_WRITE && !e->dead_write[j] &&
                                u->ops[j].reg == ig) {
                                ++iw_cnt;
                                iw_match = u->ops[j].type == C64_I64 && u->ops[j].a == oi->dst;
                            }
                        if (iw_cnt != 1 || !iw_match)
                            continue;
                        if (!(pointers & (UINT32_C(1) << ig)))
                            loop_proven |= UINT32_C(1) << ig;
                        pointers |= (UINT32_C(1) << ob->reg) | (UINT32_C(1) << ig);
                        small_idx |= UINT32_C(1) << ig;
                        loop_proven |= UINT32_C(1) << g;
                        e->stride_proven = true;
                        break;
                    }
                }
            }
        }
    }
    for (unsigned pass = 0; pass < (self ? 2u : 1u); ++pass) {
        if (pass)
            e->loop = rv_offset(e);
        uint32_t check = !self ? pointers
                               : (pointers & (pass ? (written & ~loop_proven)
                                                   : (~written | loop_proven)));
        uint32_t natural = check & e->aligned_bases;
        if (natural) {
            rv_li(e, R_T2, (UINT64_MAX << C64_APERTURE_BITS) | (e->alignment - 1u));
            pointer_guard(e, natural, R_T2, 0);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        uint32_t small_c = (!pass ? (check & small_idx) : 0u);
        if (small_c) {
            pointer_guard(e, small_c, 0, 12);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        uint32_t sxtw_c = check & sxtw_idx & ~small_c;
        if (sxtw_c) {
            pointer_guard(e, sxtw_c, 0, 31);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        check &= ~(natural | small_c | sxtw_c);
        uint32_t scaled = check & scaled_idx;
        if (scaled) {
            pointer_guard(e, scaled, 0, 32);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        check &= ~scaled;
        if (check) {
            pointer_guard(e, check, 0, C64_APERTURE_BITS);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
    }
    if (!self)
        e->loop = rv_offset(e);
    e->checked_gpr |= pointers & ~written & ~vec_writes;
    return count;
}

static void plan_loop_flag(rv_emitter *e, const c64_ir *u) {
    if (!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact ||
        !rv_has(e, C64_DIRECT_VA) ||
        u->vector_prefix || !e->fused || e->edge_flags || u->term.tag != C64_CONDITIONAL ||
        (u->entry.value != u->term.target.value && u->entry.value != u->term.next.value) ||
        c64_ir_flags_killed(u))
        return;
    const c64_ir_op *fp = &u->ops[e->flag_op];
    if (fp->tag != C64_IR_FLAGS || fp->mode != 1 ||
        (fp->type != C64_I32 && fp->type != C64_I64))
        return;
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_ir_tag tag = u->ops[i].tag;
        if ((tag == C64_IR_SIDE_EXIT && !u->ops[i].mode) ||
            tag == C64_IR_SELECT || tag == C64_IR_COND_FLAGS ||
            ((tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS) && i != e->flag_op))
            return;
    }
    bool wide = fp->type == C64_I64;
    for (unsigned swap = 0; swap < 2; ++swap) {
        c64_value ind = swap ? fp->b : fp->a;
        c64_value inv = swap ? fp->a : fp->b;
        if (!ind || !inv || e->locations[ind - 1] <= 0)
            continue;
        unsigned ra = (unsigned)e->locations[ind - 1];
        unsigned ga = 32;
        for (unsigned g = 0; g < 32; ++g)
            if (e->art->host[g] == ra) {
                ga = g;
                break;
            }
        if (ga >= 32)
            continue;
        bool has_imm = false;
        uint64_t imm = 0;
        unsigned rb = 0, gb = 32;
        if (e->locations[inv - 1] == 0) {
            const c64_ir_op *inv_op = &u->ops[u->definitions[inv - 1]];
            if (inv_op->tag != C64_IR_CONST)
                continue;
            has_imm = true;
            imm = inv_op->imm;
        } else if (e->locations[inv - 1] > 0) {
            rb = (unsigned)e->locations[inv - 1];
            for (unsigned g = 0; g < 32; ++g)
                if (e->art->host[g] == rb) {
                    gb = g;
                    break;
                }
            if (gb >= 32 || gb == ga)
                continue;
        } else {
            continue;
        }
        uint32_t w_idx = UINT32_MAX, w_cnt = 0;
        bool gb_written = false;
        for (uint32_t i = 0; i < u->count; ++i) {
            if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i]) {
                if (!has_imm && u->ops[i].reg == gb)
                    gb_written = true;
                if (u->ops[i].reg == ga) {
                    w_idx = i;
                    ++w_cnt;
                }
            }
        }
        if (gb_written || w_cnt != 1 || w_idx >= e->flag_op || u->ops[w_idx].type != fp->type)
            continue;
        const c64_ir_op *ind_def = &u->ops[u->definitions[ind - 1]];
        bool ind_matches = (ind == u->ops[w_idx].a) ||
                           (ind_def->tag == C64_IR_IMPORT && ind_def->reg == ga &&
                            u->definitions[ind - 1] > w_idx);
        if (!ind_matches)
            continue;
        const c64_ir_op *step = &u->ops[u->definitions[u->ops[w_idx].a - 1]];
        if ((step->tag != C64_IR_ADD && step->tag != C64_IR_SUB) || step->type != fp->type)
            continue;
        const c64_ir_op *op_a = &u->ops[u->definitions[step->a - 1]];
        const c64_ir_op *op_b = &u->ops[u->definitions[step->b - 1]];
        if (op_a->tag != C64_IR_IMPORT || op_a->reg != ga || op_b->tag != C64_IR_CONST)
            continue;
        int64_t raw = (int64_t)(wide ? op_b->imm : c64_sign_extend(op_b->imm, 32));
        if (step->tag == C64_IR_SUB)
            raw = -raw;
        if (!raw || raw < -2047 || raw > 2047)
            continue;
        const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2, R_A1};
        unsigned sreg = 0;
        bool is_fp = false;
        for (unsigned c = 0; c < 6 && !sreg; ++c) {
            unsigned cand = cands[c];
            if ((cand == R_A7 && !rv_has(e, C64_ZBA)) || (cand == R_T3 && !rv_skip_budget(e)))
                continue;
            bool used = cand == e->generation_reg;
            for (unsigned g = 0; g < 32 && !used; ++g)
                used |= e->art->host[g] == cand;
            for (uint32_t v = 0; v < u->values && !used; ++v)
                used |= e->locations[v] == (int)cand;
            if (!used)
                sreg = cand;
        }
        if (!sreg) {
            /* f10 is untouched by scalar blocks and preserved by memory_slow. */
            sreg = 10u;
            is_fp = true;
        }
        if (is_fp) {
            unsigned src = ra;
            if (!wide) {
                rv_extend(e, R_T0, ra, 32, false);
                src = R_T0;
            }
            rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, sreg, src, 0));
        } else if (wide)
            rv_move(e, sreg, ra);
        else
            rv_extend(e, sreg, ra, 32, false);
        e->loop_flag_sreg = sreg;
        e->loop_flag_is_fp = is_fp;
        e->loop_flag_ra = ra;
        e->loop_flag_rb = rb;
        e->loop_flag_write_op = w_idx;
        e->loop_flag_delta = (int)raw;
        e->loop_flag_wide = wide;
        e->loop_flag_swapped = swap != 0;
        e->loop_flag_has_imm = has_imm;
        e->loop_flag_imm = imm;
        return;
    }
    /* General strict-inequality self-loop (e.g. linked-list search with CBZ
       before CMP + B.NE): back-edge guarantees ind != inv on every iteration
       after the first, so initializing sreg = inv before the loop and saving
       sreg = ind right before the back-edge distinguishes iteration 1 from
       iteration 2+ in cold fault/side-exit stubs with a single register move. */
    bool taken_back = u->entry.value == u->term.target.value;
    c64_condition back_cond =
        taken_back ? u->term.condition : (c64_condition)(u->term.condition ^ 1u);
    if (back_cond != C64_NE && back_cond != C64_LT && back_cond != C64_GT &&
        back_cond != C64_CC && back_cond != C64_HI)
        return;
    const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2, R_A1};
    unsigned sreg = 0;
    for (unsigned c = 0; c < 6 && !sreg; ++c) {
        unsigned cand = cands[c];
        if ((cand == R_A7 && !rv_has(e, C64_ZBA)) || (cand == R_T3 && !rv_skip_budget(e)))
            continue;
        bool used = cand == e->generation_reg;
        for (unsigned g = 0; g < 32 && !used; ++g)
            used |= e->art->host[g] == cand;
        for (uint32_t v = 0; v < u->values && !used; ++v)
            used |= e->locations[v] == (int)cand;
        if (!used)
            sreg = cand;
    }
    if (!sreg)
        return;
    for (unsigned swap = 0; swap < 2; ++swap) {
        c64_value ind = swap ? fp->b : fp->a;
        c64_value inv = swap ? fp->a : fp->b;
        if (!ind || !inv || e->locations[ind - 1] <= 0)
            continue;
        unsigned ra = (unsigned)e->locations[ind - 1];
        bool has_imm = false;
        uint64_t imm = 0;
        unsigned rb = 0, gb = 32;
        if (e->locations[inv - 1] == 0) {
            const c64_ir_op *inv_op = &u->ops[u->definitions[inv - 1]];
            if (inv_op->tag != C64_IR_CONST)
                continue;
            has_imm = true;
            imm = inv_op->imm;
        } else if (e->locations[inv - 1] > 0) {
            rb = (unsigned)e->locations[inv - 1];
            for (unsigned g = 0; g < 32; ++g)
                if (e->art->host[g] == rb) {
                    gb = g;
                    break;
                }
            if (gb >= 32 || rb == ra)
                continue;
        } else {
            continue;
        }
        bool gb_written = false;
        for (uint32_t i = 0; !has_imm && i < u->count; ++i)
            if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == gb)
                gb_written = true;
        if (gb_written)
            continue;
        if (has_imm)
            rv_li(e, sreg, wide ? imm : (imm & UINT32_MAX));
        else if (wide)
            rv_move(e, sreg, rb);
        else
            rv_extend(e, sreg, rb, 32, false);
        e->loop_flag_sreg = sreg;
        e->loop_flag_save = true;
        e->loop_flag_ra = ra;
        e->loop_flag_rb = rb;
        e->loop_flag_wide = wide;
        e->loop_flag_swapped = swap != 0;
        e->loop_flag_has_imm = has_imm;
        e->loop_flag_imm = imm;
        return;
    }
}

static void plan_vector_loop(rv_emitter *e, const c64_ir *u) {
    if (!u->vector_prefix || !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact ||
        !rv_has(e, C64_DIRECT_VA) || !rv_has(e, C64_GUARD) || !rv_has(e, C64_RVV) ||
        (u->term.tag != C64_CONDITIONAL && u->term.tag != C64_COMPARE_ZERO) ||
        (u->entry.value != u->term.target.value && u->entry.value != u->term.next.value))
        return;
    bool reads_fpsr = false;
    uint32_t vec_written = 0, scalar_touched = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        if (u->origins[i].opcode != C64_OP_SIMD)
            continue;
        c64_helper h;
        if (!c64_helper_classify(u->origins[i].word, &h) ||
            rv_atomic_form(&h, e->art->key.flags) || h.id == C64_H_ISB)
            return;
        if (h.effects.read_state & C64_H_FPSR)
            reads_fpsr = true;
        bool is_128 = (h.count && h.size == 16) ||
                      (!h.count && h.length == 16 && rv_vector_form(&h));
        if (is_128) {
            if (!h.count && h.id >= C64_H_VFADD && h.id <= C64_H_VFMUL)
                scalar_touched |= h.effects.write_vec;
            else
                vec_written |= h.effects.write_vec;
        } else
            scalar_touched |= h.effects.read_vec | h.effects.write_vec;
    }
    e->loop_defers_fflags = !reads_fpsr;
    uint32_t pin = vec_written & ~scalar_touched;
    unsigned pinned = 0;
    uint32_t kept = 0;
    for (unsigned q = 0; q < 32 && pinned < 16; ++q)
        if (pin & (UINT32_C(1) << q)) {
            kept |= UINT32_C(1) << q;
            ++pinned;
        }
    if (kept)
        rv_vector_pin(e, kept);
}

static bool diamond_val_bad(const c64_ir *u, c64_value v, uint32_t op, uint32_t first_dst) {
    if (!v)
        return false;
    uint32_t d = u->definitions[v - 1];
    return d > op && d < first_dst;
}

static bool diamond_load_proven(const rv_emitter *e, const c64_ir *u, uint32_t op, uint32_t ld) {
    const c64_ir_op *q = &u->ops[ld];
    if (q->tag != C64_IR_LOAD)
        return false;
    c64_value base = e->address_base[ld] ? e->address_base[ld] : q->a;
    int16_t disp = e->displacement[ld];
    if (!base)
        return false;
    const c64_ir_op *bdef = &u->ops[u->definitions[base - 1]];
    int base_gpr = -1;
    bool is_const = bdef->tag == C64_IR_CONST;
    uint64_t const_addr = is_const ? bdef->imm + (uint64_t)(int64_t)disp : 0;
    if (bdef->tag == C64_IR_IMPORT && bdef->type == C64_I64) {
        bool unmodified = true;
        for (uint32_t j = 0; j < u->definitions[base - 1]; ++j)
            if (u->ops[j].tag == C64_IR_WRITE && u->ops[j].reg == bdef->reg) {
                unmodified = false;
                break;
            }
        if (unmodified)
            base_gpr = (int)bdef->reg;
    }
    if (u->definitions[base - 1] >= op && base_gpr < 0 && !is_const)
        return false;
    for (uint32_t m = 0; m < op; ++m) {
        const c64_ir_op *pm = &u->ops[m];
        if (pm->tag != C64_IR_LOAD && pm->tag != C64_IR_STORE)
            continue;
        bool inside_prior = false;
        for (uint32_t d = 0; d < m; ++d)
            if (e->diamond_dst[d] && e->diamond_dst[d] > pm->origin) {
                inside_prior = true;
                break;
            }
        if (inside_prior)
            continue;
        c64_value mbase = e->address_base[m] ? e->address_base[m] : pm->a;
        if (!mbase)
            continue;
        if (is_const) {
            const c64_ir_op *mdef = &u->ops[u->definitions[mbase - 1]];
            if (mdef->tag == C64_IR_CONST &&
                mdef->imm + (uint64_t)(int64_t)e->displacement[m] == const_addr &&
                pm->size >= q->size && pm->alignment >= q->alignment)
                return true;
            continue;
        }
        bool same = mbase == base;
        if (!same && base_gpr >= 0) {
            const c64_ir_op *mdef = &u->ops[u->definitions[mbase - 1]];
            same = mdef->tag == C64_IR_IMPORT && mdef->type == C64_I64 &&
                   (int)mdef->reg == base_gpr;
        }
        if (same && e->displacement[m] == disp && pm->size >= q->size &&
            pm->alignment >= q->alignment)
            return true;
    }
    return false;
}

static void plan_diamonds(rv_emitter *e, const c64_ir *u) {
    memset(e->diamond_dst, 0, u->count * sizeof(e->diamond_dst[0]));
    memset(e->diamond_join, 0, u->instructions * sizeof(e->diamond_join[0]));
    for (uint32_t i = 0; i < u->instructions; ++i)
        e->diamond_checked[i] = ~UINT32_C(0);
    if (!e->chain || e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET) || u->vector_prefix)
        return;
    for (uint32_t op = 0; op < u->count; ++op) {
        const c64_ir_op *p = &u->ops[op];
        if (p->tag != C64_IR_SIDE_EXIT || e->ccmp_flag[op] > 0)
            continue;
        uint32_t o_dst = 0;
        for (uint32_t o = p->origin + 2; o < u->instructions; ++o)
            if (u->origins[o].pc.value == p->imm) {
                o_dst = o;
                break;
            }
        if (!o_dst)
            continue;
        uint32_t first_dst = op + 1;
        while (first_dst < u->count && u->ops[first_dst].origin < o_dst)
            ++first_dst;
        if (first_dst >= u->count)
            continue;
        bool bad = diamond_val_bad(u, u->term.value, op, first_dst);
        if (!bad && e->fused && (e->edge_flags || u->term.tag == C64_CONDITIONAL)) {
            if (e->flag_op > op && e->flag_op < first_dst)
                bad = true;
            else {
                const c64_ir_op *fp = &u->ops[e->flag_op];
                bad = diamond_val_bad(u, fp->a, op, first_dst) ||
                      diamond_val_bad(u, fp->b, op, first_dst) ||
                      diamond_val_bad(u, fp->c, op, first_dst);
            }
        }
        for (uint32_t w = 0; !bad && w < first_dst; ++w) {
            if (e->fault_zext_end[w] > op && e->fault_zext_end[w] <= first_dst) {
                unsigned g = u->ops[w].reg;
                bool overwritten_at_dst = false;
                for (uint32_t k = first_dst; k < u->count; ++k) {
                    const c64_ir_op *q = &u->ops[k];
                    if (q->tag == C64_IR_WRITE && !e->dead_write[k] && q->reg == g) {
                        overwritten_at_dst = true;
                        break;
                    }
                    if (q->tag == C64_IR_IMPORT && !e->omit[q->dst - 1] && q->reg == g)
                        break;
                    if (q->tag == C64_IR_SIDE_EXIT || q->tag == C64_IR_STORE ||
                        (q->tag == C64_IR_LOAD && !diamond_load_proven(e, u, op, k)))
                        break;
                }
                if (!overwritten_at_dst)
                    bad = true;
            }
        }
        for (uint32_t k = first_dst; !bad && k < u->count; ++k) {
            const c64_ir_op *q = &u->ops[k];
            if (e->dead_write[k] || e->dead_flags[k] || (q->dst && e->omit[q->dst - 1]))
                continue;
            if (diamond_val_bad(u, q->a, op, first_dst) ||
                diamond_val_bad(u, q->b, op, first_dst) ||
                diamond_val_bad(u, q->c, op, first_dst)) {
                bad = true;
                break;
            }
            if (e->patterns[k].valid &&
                (diamond_val_bad(u, e->patterns[k].a, op, first_dst) ||
                 diamond_val_bad(u, e->patterns[k].b, op, first_dst))) {
                bad = true;
                break;
            }
            if (e->sel_fold[k].op &&
                (diamond_val_bad(u, e->sel_fold[k].base, op, first_dst) ||
                 diamond_val_bad(u, e->sel_fold[k].delta, op, first_dst))) {
                bad = true;
                break;
            }
            if (e->address_base[k] && diamond_val_bad(u, e->address_base[k], op, first_dst)) {
                bad = true;
                break;
            }
            if (e->side_flag[k] > 0) {
                uint32_t fi = (uint32_t)(e->side_flag[k] - 1);
                if (fi > op && fi < first_dst) {
                    bad = true;
                    break;
                }
            }
            if (e->ccmp_flag[k] > 0) {
                uint32_t fi = (uint32_t)(e->ccmp_flag[k] - 1);
                if (fi > op && fi < first_dst) {
                    bad = true;
                    break;
                }
            }
        }
        if (bad)
            continue;
        uint32_t written_in_skip = 0, ctx_w_in_skip = 0;
        for (uint32_t m = op + 1; m < first_dst; ++m)
            if (u->ops[m].tag == C64_IR_WRITE) {
                uint32_t bit = UINT32_C(1) << u->ops[m].reg;
                written_in_skip |= bit;
                if (!e->art->host[u->ops[m].reg] && u->ops[m].type == C64_I32)
                    ctx_w_in_skip |= bit;
            }
        for (uint32_t k = first_dst; !bad && ctx_w_in_skip && k < u->count; ++k) {
            const c64_ir_op *q = &u->ops[k];
            if (q->tag != C64_IR_WRITE || e->dead_write[k] || e->art->host[q->reg])
                continue;
            uint32_t bit = UINT32_C(1) << q->reg;
            if (ctx_w_in_skip & bit) {
                if (e->word_store[k])
                    bad = true;
                else
                    ctx_w_in_skip &= ~bit;
            }
        }
        for (uint32_t o = o_dst; !bad && written_in_skip && o < u->instructions; ++o) {
            c64_decoded d;
            if (c64_decode(u->origins[o].pc, u->origins[o].word, &u->profile, &d) != C64_DECODED) {
                bad = true;
                break;
            }
            const c64_register rregs[3] = {d.rn, d.rm, d.ra};
            for (unsigned r = 0; r < 3; ++r)
                if ((rregs[r].role == C64_REG_GPR || rregs[r].role == C64_REG_SP) &&
                    (written_in_skip & (UINT32_C(1) << rregs[r].index))) {
                    bad = true;
                    break;
                }
            if (bad)
                break;
            bool reads_rd = (d.info->effects & C64_EFFECT_WRITE) != 0 ||
                            d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
                            d.info->opcode == C64_OP_MOVK || d.info->opcode == C64_OP_BFM;
            if (reads_rd && (d.rd.role == C64_REG_GPR || d.rd.role == C64_REG_SP) &&
                (written_in_skip & (UINT32_C(1) << d.rd.index))) {
                bad = true;
                break;
            }
            if ((d.info->effects & C64_EFFECT_WRITE) &&
                (d.rt2.role == C64_REG_GPR || d.rt2.role == C64_REG_SP) &&
                (written_in_skip & (UINT32_C(1) << d.rt2.index))) {
                bad = true;
                break;
            }
            if (!reads_rd && !(d.info->effects & C64_EFFECT_FLOW)) {
                if (d.rd.role == C64_REG_GPR || d.rd.role == C64_REG_SP)
                    written_in_skip &= ~(UINT32_C(1) << d.rd.index);
                if (d.rt2.role == C64_REG_GPR || d.rt2.role == C64_REG_SP)
                    written_in_skip &= ~(UINT32_C(1) << d.rt2.index);
            }
        }
        if (bad)
            continue;
        bool skipped_flag = false;
        for (uint32_t m = op + 1; m < first_dst; ++m) {
            c64_ir_tag tg = u->ops[m].tag;
            if (tg == C64_IR_FLAGS || tg == C64_IR_LOGIC_FLAGS || tg == C64_IR_COND_FLAGS) {
                skipped_flag = true;
                break;
            }
        }
        bool op_deferred = false;
        if (!p->mode && e->side_flag[op] > 0) {
            uint32_t fi = (uint32_t)(e->side_flag[op] - 1);
            op_deferred = e->flag_mode[fi] == 2 || (e->fused && fi == e->flag_op);
        }
        if (skipped_flag || op_deferred) {
            bool killed = false, saw_unproven_mem = false;
            for (uint32_t k = first_dst; k < u->count; ++k) {
                const c64_ir_op *q = &u->ops[k];
                if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
                    killed = true;
                    break;
                }
                if (q->tag == C64_IR_SELECT || q->tag == C64_IR_COND_FLAGS ||
                    (q->tag == C64_IR_SIDE_EXIT && !q->mode))
                    break;
                if (q->tag == C64_IR_STORE ||
                    (q->tag == C64_IR_LOAD && !diamond_load_proven(e, u, op, k)))
                    saw_unproven_mem = true;
            }
            if (!killed || saw_unproven_mem)
                continue;
        }
        e->diamond_dst[op] = (uint16_t)o_dst;
        e->diamond_join[o_dst] = true;
    }
}

static bool try_branchless_diamond(rv_emitter *e, const c64_ir *u, uint32_t op, bool is_self_loop,
                                   uint32_t *next_op, uint32_t *next_i) {
    if (!is_self_loop)
        return false;
    const c64_ir_op *p = &u->ops[op];
    uint32_t o_dst = e->diamond_dst[op];
    if (!o_dst || p->tag != C64_IR_SIDE_EXIT || p->mode || e->side_flag[op] <= 0 ||
        e->ccmp_flag[op] > 0)
        return false;
    uint32_t fi = (uint32_t)(e->side_flag[op] - 1);
    if (e->flag_mode[fi] != 2)
        return false;
    if (op + 1 >= u->count || u->ops[op + 1].origin == p->origin)
        return false;
    for (uint32_t o = p->origin + 1; o < o_dst; ++o)
        if (e->diamond_join[o] || u->origins[o].opcode == C64_OP_SIMD)
            return false;
    uint32_t first_dst = op + 1;
    while (first_dst < u->count && u->ops[first_dst].origin < o_dst)
        ++first_dst;
    if (first_dst >= u->count)
        return false;
    struct {
        unsigned g, rd, rb;
        bool is_sub, is_one;
    } upd[2];
    unsigned nupd = 0;
    uint32_t written_regs = 0;
    for (uint32_t k = op + 1; k < first_dst; ++k) {
        const c64_ir_op *q = &u->ops[k];
        if (e->dead_write[k] || e->dead_flags[k] || (q->dst && e->omit[q->dst - 1]))
            continue;
        if (q->tag == C64_IR_CONST)
            continue;
        if (q->tag == C64_IR_IMPORT && e->art->host[q->reg] &&
            e->locations[q->dst - 1] == (int)e->art->host[q->reg])
            continue;
        if ((q->tag == C64_IR_ADD || q->tag == C64_IR_SUB) && q->type == C64_I64 &&
            !e->patterns[k].valid && k + 1 < first_dst &&
            u->ops[k + 1].tag == C64_IR_WRITE && u->ops[k + 1].a == q->dst &&
            !e->dead_write[k + 1] && nupd < 2) {
            unsigned g = u->ops[k + 1].reg;
            unsigned r = e->art->host[g];
            if (!r || r == R_A1 || r == R_T0 || r == R_T1 ||
                (written_regs & (UINT32_C(1) << r)) ||
                e->locations[q->a - 1] != (int)r || e->locations[q->dst - 1] != (int)r ||
                e->last[q->dst - 1] != k + 1)
                return false;
            const c64_ir_op *db = &u->ops[u->definitions[q->b - 1]];
            if (db->tag == C64_IR_CONST && db->imm == 1) {
                upd[nupd].g = g;
                upd[nupd].rd = r;
                upd[nupd].rb = 0;
                upd[nupd].is_sub = q->tag == C64_IR_SUB;
                upd[nupd].is_one = true;
                ++nupd;
            } else if (e->locations[q->b - 1] > 0) {
                unsigned rb = (unsigned)e->locations[q->b - 1];
                if (rb == r || rb == R_A1 || rb == R_T0 || rb == R_T1 ||
                    (written_regs & (UINT32_C(1) << rb)))
                    return false;
                upd[nupd].g = g;
                upd[nupd].rd = r;
                upd[nupd].rb = rb;
                upd[nupd].is_sub = q->tag == C64_IR_SUB;
                upd[nupd].is_one = false;
                ++nupd;
            } else {
                return false;
            }
            written_regs |= UINT32_C(1) << r;
            ++k;
            continue;
        }
        return false;
    }
    if (!nupd)
        return false;
    rv_compare_predicate(e, &u->ops[fi], p->condition);
    e->pred_flag_op = 0;
    e->a0_val = 0;
    rv_addi(e, R_T0, rv_bool(e), -1);
    for (unsigned j = 0; j < nupd; ++j) {
        if (upd[j].is_one) {
            rv_alu(e, upd[j].rd, 0, upd[j].rd, R_T0, upd[j].is_sub ? 0u : 32u);
        } else {
            rv_alu(e, R_T1, 7, upd[j].rb, R_T0, 0);
            rv_alu(e, upd[j].rd, 0, upd[j].rd, R_T1, upd[j].is_sub ? 32u : 0u);
        }
        e->checked_gpr &= ~(UINT32_C(1) << upd[j].g);
        e->written_gpr |= UINT32_C(1) << upd[j].g;
    }
    *next_op = first_dst;
    *next_i = o_dst - 1;
    return true;
}

static void plan_page_base(rv_emitter *e, const c64_ir *u, bool is_self_loop) {
    if (!e->chain || u->vector_prefix || !rv_has(e, C64_DIRECT_VA) || rv_has(e, C64_BIASED) ||
        !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact)
        return;
    uint64_t pages[8] = {0};
    unsigned counts[8] = {0};
    unsigned np = 0;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) || !e->guarded[i])
            continue;
        c64_value av = e->address_base[i] ? e->address_base[i] : p->a;
        if (e->locations[av - 1])
            continue;
        const c64_ir_op *ad = &u->ops[u->definitions[av - 1]];
        uint64_t addr = ad->imm + (uint64_t)(int64_t)e->displacement[i];
        if (ad->tag != C64_IR_CONST || addr >= C64_APERTURE ||
            (p->alignment > 1 && (addr & (p->alignment - 1)) != 0))
            continue;
        uint64_t hi = (addr + 0x800u) & ~UINT64_C(0xfff);
        if ((int64_t)(int32_t)hi != (int64_t)hi)
            continue;
        unsigned slot = np;
        for (unsigned k = 0; k < np; ++k)
            if (pages[k] == hi) {
                slot = k;
                break;
            }
        if (slot < 8) {
            if (slot == np) {
                pages[np] = hi;
                counts[np] = 0;
                ++np;
            }
            ++counts[slot];
        }
    }
    unsigned best = 0;
    uint64_t best_hi = 0;
    for (unsigned k = 0; k < np; ++k)
        if (counts[k] > best) {
            best = counts[k];
            best_hi = pages[k];
        }
    if (best < (is_self_loop ? 1u : 3u))
        return;
    bool clobbers_a2 = false;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i])
            continue;
        bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
        if ((p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i]) ||
            (p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred) ||
            (p->tag == C64_IR_SELECT && e->side_flag[i] <= 0)) {
            clobbers_a2 = true;
            break;
        }
    }
    const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2};
    unsigned reg = 0;
    for (unsigned c = 0; c < 5 && !reg; ++c) {
        unsigned cand = cands[c];
        if ((cand == R_A7 && !rv_has(e, C64_ZBA)) || (cand == R_T3 && !rv_skip_budget(e)) ||
            (cand == R_A2 && clobbers_a2))
            continue;
        bool used = cand == e->generation_reg || cand == e->loop_flag_sreg;
        for (unsigned g = 0; g < 32 && !used; ++g)
            used |= e->art->host[g] == cand;
        for (uint32_t v = 0; v < u->values && !used; ++v)
            used |= e->locations[v] == (int)cand;
        if (!used)
            reg = cand;
    }
    if (!reg)
        return;
    rv_put(e, rv_u(RV_LUI, reg, (unsigned)(best_hi >> 12) & 0xfffffu));
    e->page_base_reg = reg;
    e->page_base_hi = best_hi;
    e->page_base_live = true;
}

void rv_select(rv_emitter *e, const c64_ir *u) {
    if (e->chain) {
        uint32_t exits[33];
        if (e->generation_reg)
            rv_put(e, rv_i(RV_LOAD, e->generation_reg, 3, R_FRAME, offsetof(c64_native_frame, generations)));
        bool skip_t3 = rv_no_budget_count(e);
        bool is_self_loop =
            (u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO) &&
            (u->entry.value == u->term.target.value || u->entry.value == u->term.next.value);
        e->hoist_t3 = rv_skip_budget(e);
        plan_loop_flag(e, u);
        plan_page_base(e, u, is_self_loop);
        plan_vector_loop(e, u);
        plan_diamonds(e, u);
        unsigned guards = entry_guards(e, u, exits);
        bool kills_flags = !u->libc_thunk && (!guards || !e->art->key.exact) &&
                           c64_ir_flags_killed_mem(u, !e->art->key.exact);
        if (kills_flags && u->vector_prefix) {
            uint32_t first_flag = u->instructions;
            for (uint32_t i = 0; i < u->count; ++i)
                if (u->ops[i].tag == C64_IR_FLAGS || u->ops[i].tag == C64_IR_LOGIC_FLAGS) {
                    first_flag = u->ops[i].origin;
                    break;
                }
            for (uint32_t o = 0; o < first_flag; ++o)
                if (u->origins[o].opcode == C64_OP_SIMD) {
                    kills_flags = false;
                    break;
                }
        }
        e->art->kills_entry_flags = kills_flags;
        rv_resolve_entry_flags(e);
        if (!skip_t3)
            rv_addi(e, R_T3, R_T3, -(int)u->instructions);
        if (rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
            rv_has(e, C64_DIRECT_VA) &&
            (!u->vector_prefix || rv_has(e, C64_GUARD))) {
            unsigned store_count = 0;
            bool has_atomic = false;
            for (uint32_t i = 0; i < u->count; ++i)
                store_count += u->ops[i].tag == C64_IR_STORE;
            for (uint32_t i = 0; u->vector_prefix && i < u->instructions && !has_atomic; ++i) {
                c64_helper h;
                if (u->origins[i].opcode == C64_OP_SIMD &&
                    c64_helper_classify(u->origins[i].word, &h)) {
                    if (rv_atomic_form(&h, e->art->key.flags))
                        has_atomic = true;
                    else if (h.count && !h.load)
                        ++store_count;
                }
            }
            e->defer_mutation = !has_atomic && (is_self_loop ? store_count >= 1 : store_count >= 2);
        }
        rv_count(e, offsetof(c64_native_frame, blocks));
        uint32_t last_simd = 0;
        if (u->vector_prefix)
            for (uint32_t i = 0; i < u->instructions; ++i)
                if (u->origins[i].opcode == C64_OP_SIMD)
                    last_simd = i + 1;
        uint32_t op = 0;
        for (uint32_t i = 0; i < u->instructions; ++i) {
            e->origin_pc[i] = rv_offset(e);
            if (e->diamond_join[i]) {
                e->checked_gpr &= e->diamond_checked[i];
                e->pred_flag_op = 0;
                e->a0_val = 0;
                for (uint32_t v = 0; v < u->values; ++v) {
                    if (!e->checked_val[v])
                        continue;
                    const c64_ir_op *dv = &u->ops[u->definitions[v]];
                    if (dv->tag != C64_IR_IMPORT || dv->type != C64_I64 ||
                        (e->written_gpr & (UINT32_C(1) << dv->reg)) ||
                        !(e->checked_gpr & (UINT32_C(1) << dv->reg)))
                        e->checked_val[v] = false;
                }
            }
            if (u->origins[i].opcode == C64_OP_SIMD) {
                e->pred_flag_op = 0;
                e->a0_val = 0;
                c64_helper h;
                if (c64_helper_classify(u->origins[i].word, &h)) {
                    e->checked_gpr &= ~h.effects.write_gpr;
                    e->written_gpr |= h.effects.write_gpr;
                } else {
                    e->checked_gpr = 0;
                    e->written_gpr = ~UINT32_C(0);
                }
                rv_vector_emit(e, i);
                continue;
            }
            bool store = false, skipped_diamond = false;
            while (op < u->count && u->ops[op].origin == i) {
                if (try_branchless_diamond(e, u, op, is_self_loop, &op, &i)) {
                    skipped_diamond = true;
                    break;
                }
                if ((u->ops[op].tag == C64_IR_LOAD || u->ops[op].tag == C64_IR_STORE) &&
                    (!rv_has(e, C64_DIRECT_VA) ||
                     (!e->loop_q_pin && i >= last_simd && (e->q_loaded || e->q_dirty || e->q_size)))) {
                    e->a0_val = 0;
                    rv_vector_flush(e);
                }
                store |= u->ops[op].tag == C64_IR_STORE;
                operation(e, &u->ops[op++]);
            }
            if (skipped_diamond)
                continue;
            unsigned form = c64_opcode_metadata(u->origins[i].opcode)->form;
            bool pair_cold = form == C64_FORM_PAIR && e->cold_count >= 2 &&
                             e->unit->ops[e->cold[e->cold_count - 2].op].origin == i;
            if (store && rv_has(e, C64_DIRECT_VA) && e->cold_count &&
                (form == C64_FORM_SINGLE || pair_cold)) {
                e->cold[e->cold_count - 1].commit = rv_offset(e);
                if (pair_cold) {
                    e->cold[e->cold_count - 2].pair_second = e->cold_count - 1;
                    e->cold[e->cold_count - 2].commit = rv_offset(e);
                }
            } else if (store && i + 1 < u->instructions) {
                e->a0_val = 0;
                /* Complete both elements and base writeback before leaving a
                   trace whose remaining frozen instructions may be stale. */
                rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, stop)));
                uint32_t clean = rv_edge(e, rv_b(0, R_A0, 0, 0));
                if (e->fused && (e->edge_flags || u->term.tag == C64_CONDITIONAL) &&
                    op > e->flag_op)
                    rv_defer_flags(e, &u->ops[e->flag_op]);
                rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
                                     e->fflags_pending || e->loop_defers_fflags);
                rv_capsule_transfer(e, false);
                if (!skip_t3)
                    rv_addi(e, R_T3, R_T3, (int)(u->instructions - i - 1));
                rv_li(e, R_A1, u->origins[i].pc.value + 4);
                rv_li(e, R_A2, u->entry.value);
                rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)(i + 1) << 8);
                rv_chain_return(e);
                rv_bind(e, clean, rv_offset(e));
            }
        }
        if (u->vector_prefix) {
            if (e->loop_q_pin || e->loop_defers_fflags)
                rv_vector_loop_sync(e);
            else
                rv_vector_flush(e);
        }
        if (e->defer_mutation && !is_self_loop)
            rv_addi(e, R_T4, R_T4, 1);
        uint32_t off = rv_offset(e);
        rv_checkpoint(e, (c64_deopt){.offset = off,
                                     .recovery = off,
                                     .instruction = u->instructions - 1,
                                     .reason = C64_DEOPT_CONTROL,
                                     .frontier = C64_AFTER_INSTRUCTION,
                                     .resume = C64_RESUME_DISPATCH});
        e->a0_val = 0;
        e->page_base_live = false;
        rv_chain_tail(e, u);
        rv_bind_diamonds(e);
        uint32_t guard_cold = UINT32_MAX;
        if (guards) {
            uint32_t tramp = rv_offset(e);
            for (unsigned i = 0; i < guards; ++i)
                rv_bind(e, exits[i], tramp);
            guard_cold = rv_edge(e, rv_j(0, 0));
        }
        rv_side_stubs(e);
        rv_split_cold(e);
        if (guards) {
            rv_bind(e, guard_cold, rv_offset(e));
            if (e->defer_mutation)
                rv_addi(e, R_T4, R_T4, 1);
            rv_vector_cold_state(e, e->loop_q_pin, 0, 0, e->loop_defers_fflags);
            rv_loop_flag_reconstruct(e, 0);
            uint32_t restore = e->displaced;
            while (restore) {
                unsigned g = (unsigned)__builtin_ctz(restore);
                rv_put(e, rv_i(RV_LOAD, rv_core[g], 3, rv_ctx(e), (int)g * 8));
                restore &= restore - 1;
            }
            if (!rv_has(e, C64_ZBA) && !e->word_mask) {
                rv_addi(e, R_A7, 0, -1);
                rv_shift_i(e, R_A7, R_A7, 32, C64_SHIFT_LSR);
            }
            rv_li(e, R_A2, u->entry.value);
            rv_move(e, R_A1, R_A2);
            rv_li(e, R_A0, C64_GUARD_EXIT);
            rv_chain_return(e);
        }
        rv_link_stubs(e);
        rv_vector_cold(e);
        rv_memory_cold(e);
        return;
    }
    uint32_t op = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        if (i) {
            /* A full-budget caller skips the short-prefix return. The prefix
               contains exactly i complete guest instructions, including NOPs. */
            rv_li(e, R_T0, i);
            uint32_t offset = rv_offset(e);
            rv_checkpoint(e, (c64_deopt){.offset = offset,
                                         .recovery = offset + 4,
                                         .instruction = i,
                                         .reason = C64_DEOPT_BUDGET,
                                         .frontier = C64_BEFORE_INSTRUCTION,
                                         .resume = C64_RESUME_DISPATCH});
            uint32_t proceed = rv_edge(e, rv_b(1, R_LIMIT, R_T0, 0));
            rv_li(e, R_A0, C64_EXIT_LIMIT | (uint64_t)i << 8);
            rv_leave(e);
            rv_bind(e, proceed, rv_offset(e));
        }
        while (op < u->count && u->ops[op].origin == i)
            operation(e, &u->ops[op++]);
    }
    terminate(e, u);
    uint32_t end = rv_offset(e);
    rv_checkpoint(e, (c64_deopt){.offset = end,
                                 .recovery = end,
                                 .instruction = u->instructions - 1,
                                 .reason = C64_DEOPT_CONTROL,
                                 .frontier = C64_AFTER_INSTRUCTION,
                                 .resume = C64_RESUME_DISPATCH});
}
