#include "jit/rv64/rv64.h"
#include <string.h>

/* Guest W writes always zero the high word. On a self edge the final W
   writes are also facts about the next iteration. Check only the first
   entry and keep normal architectural values available at every fault. */
static void word_imports(rv_emitter *e, const c64_ir *u) {
    uint32_t final = 0, seen = 0, needed = 0, vec_writes = 0;
    if (u->vector_prefix) {
        for (uint32_t i = 0; i < u->instructions; ++i) {
            c64_helper h;
            if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h))
                vec_writes |= h.effects.write_gpr;
        }
    }
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (p->tag != C64_IR_IMPORT && p->tag != C64_IR_WRITE)
            continue;
        uint32_t bit = UINT32_C(1) << p->reg;
        if (p->tag == C64_IR_WRITE) {
            seen |= bit;
            final &= ~bit;
            if (e->upper[p->a - 1] == C64_UPPER_ZERO && !(e->deferred_zext & bit) &&
                !e->fault_zext_end[i])
                final |= bit;
        } else if (p->type == C64_I32 && !e->low_only[p->dst - 1] &&
                   e->art->host[p->reg] && !(seen & bit) && !(vec_writes & bit))
            needed |= bit;
    }
    c64_guest_pc successors[2];
    size_t count = c64_ir_successors(&u->term, successors);
    for (size_t k = 0; k < count; ++k)
        if (successors[k].value == u->entry.value && rv_has(e, C64_GUARD))
            e->word_guards = (final | ~seen) & needed & ~vec_writes;
    uint32_t known = e->word_guards, scanned = 0;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (u->vector_prefix) {
            while (scanned < p->origin) {
                c64_helper h;
                if (u->origins[scanned].opcode == C64_OP_SIMD &&
                    c64_helper_classify(u->origins[scanned].word, &h))
                    known &= ~h.effects.write_gpr;
                ++scanned;
            }
        }
        if (p->tag == C64_IR_WRITE) {
            uint32_t bit = UINT32_C(1) << p->reg;
            known &= ~bit;
            if (e->upper[p->a - 1] == C64_UPPER_ZERO && !(e->deferred_zext & bit) &&
                !e->fault_zext_end[i])
                known |= bit;
        } else if (p->tag == C64_IR_IMPORT && p->type == C64_I32)
            e->canonical_import[p->dst - 1] = (known & (UINT32_C(1) << p->reg)) != 0;
    }
}

void rv_dead_writes(rv_emitter *e, const c64_ir *u) {
    uint32_t overwritten = 0, overwritten_mem = 0, scanned = u->instructions;
    uint32_t overwrite_op[32] = {0};
    bool allow_const_defer = e->chain && !u->vector_prefix && rv_has(e, C64_DIRECT_VA);
    for (uint32_t i = u->count; i--;) {
        const c64_ir_op *p = &u->ops[i];
        if (u->vector_prefix) {
            while (scanned > p->origin + 1) {
                --scanned;
                c64_helper h;
                if (u->origins[scanned].opcode != C64_OP_SIMD ||
                    !c64_helper_classify(u->origins[scanned].word, &h))
                    continue;
                if (h.count || (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
                    (h.effects.write_state & C64_H_MEM))
                    overwritten = 0;
                else
                    overwritten &= ~h.effects.read_gpr;
            }
        }
        if (p->tag == C64_IR_SIDE_EXIT) {
            overwritten = 0;
            overwritten_mem = 0;
        } else if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE ||
                   (i + 1 < u->count && u->ops[i + 1].origin != p->origin &&
                    (c64_opcode_metadata(u->origins[p->origin].opcode)->effects & C64_EFFECT_WRITE)))
            overwritten = 0;
        if (p->tag == C64_IR_WRITE) {
            uint32_t bit = UINT32_C(1) << p->reg;
            if (overwritten & bit) {
                e->dead_write[i] = true;
            } else if (allow_const_defer && (overwritten_mem & bit) &&
                       u->ops[u->definitions[p->a - 1]].tag == C64_IR_CONST) {
                e->dead_write[i] = true;
                e->dead_const_end[i] = (uint16_t)overwrite_op[p->reg];
            }
            overwritten |= bit;
            overwritten_mem |= bit;
            overwrite_op[p->reg] = i;
        } else if (p->tag == C64_IR_IMPORT) {
            uint32_t bit = UINT32_C(1) << p->reg;
            overwritten &= ~bit;
            overwritten_mem &= ~bit;
        }
    }
}

static bool is_zext_ok(const rv_emitter *e, const c64_ir *u, c64_value av) {
    uint32_t didx = u->definitions[av - 1];
    const c64_ir_op *d = &u->ops[didx];
    return !e->low_only[av - 1] ||
           (d->tag == C64_IR_LOAD && !d->mode && !e->signed_load[didx]) ||
           (d->tag == C64_IR_CONST && d->imm <= INT32_MAX) ||
           (d->tag == C64_IR_EXTEND && !d->mode && d->bits < 32) ||
           (d->tag == C64_IR_LSR && d->type == C64_I32 && d->imm >= 1) ||
           (d->tag == C64_IR_AND && d->b &&
            u->ops[u->definitions[d->b - 1]].tag == C64_IR_CONST &&
            u->ops[u->definitions[d->b - 1]].imm <= INT32_MAX);
}

static bool is_nonneg32_val(const c64_ir *u, c64_value v) {
    if (!v)
        return true;
    const c64_ir_op *d = &u->ops[u->definitions[v - 1]];
    if (d->tag == C64_IR_CONST)
        return d->imm <= INT32_MAX;
    if (d->tag == C64_IR_LOAD)
        return !d->mode && d->size <= 2;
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
    return false;
}

static bool produces_sign32(const rv_emitter *e, const c64_ir *u, c64_value v) {
    if (!v)
        return false;
    uint32_t def = u->definitions[v - 1];
    if (e->signed_load[def])
        return true;
    const c64_ir_op *d = &u->ops[def];
    if (d->tag == C64_IR_EXTEND && d->mode && d->bits <= 32)
        return true;
    return d->type == C64_I32 && !e->patterns[def].valid &&
           (d->tag == C64_IR_ADD || d->tag == C64_IR_SUB || d->tag == C64_IR_MUL ||
            d->tag == C64_IR_LSL || d->tag == C64_IR_ASR ||
            (d->tag == C64_IR_ROR && rv_has(e, C64_ZBB)));
}

/* Record safe aliases before linear scan. An import may span an architectural
   write (BLR X30 and post-index pairs). Such a value needs an independent copy. */
void rv_coalesce(rv_emitter *e, const c64_ir *u) {
    /* Identify self-loop 32-bit registers whose writes occur after all memory
       ops and whose in-loop reads only consume the low 32 bits; their upper
       zero-extension can be deferred once to the loop exit. */
    uint32_t cand_zext = 0, wrote_before_mem = 0, read_before_write_loop = 0, written_all = 0;
    for (uint32_t i = 0; i < u->count; ++i)
        if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i])
            written_all |= UINT32_C(1) << u->ops[i].reg;
    bool self = false;
    if (e->chain && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !u->vector_prefix &&
        (u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO)) {
        c64_guest_pc succ[2];
        size_t sc = c64_ir_successors(&u->term, succ);
        for (size_t k = 0; k < sc; ++k)
            self |= succ[k].value == u->entry.value;
        bool has_side = false;
        int64_t last_mem = -1;
        for (uint32_t i = 0; i < u->count; ++i) {
            c64_ir_tag tag = u->ops[i].tag;
            if (tag == C64_IR_SIDE_EXIT)
                has_side = true;
            if (tag == C64_IR_LOAD || tag == C64_IR_STORE)
                last_mem = (int64_t)i;
        }
        if (self && !has_side) {
            uint32_t written = 0, bad = 0, read_before_write = 0;
            for (uint32_t i = 0; i < u->count; ++i) {
                const c64_ir_op *p = &u->ops[i];
                if (e->dead_write[i] || (p->dst && e->omit[p->dst - 1]))
                    continue;
                if (p->tag == C64_IR_WRITE) {
                    uint32_t bit = UINT32_C(1) << p->reg;
                    written |= bit;
                    if (!e->art->host[p->reg] || p->type != C64_I32)
                        bad |= bit;
                    else if ((int64_t)i <= last_mem)
                        wrote_before_mem |= bit;
                } else if (p->tag == C64_IR_IMPORT) {
                    uint32_t bit = UINT32_C(1) << p->reg;
                    if (p->type != C64_I32)
                        bad |= bit;
                    else if (!(written & bit))
                        read_before_write |= bit;
                }
            }
            read_before_write_loop = read_before_write;
            bool can_iter1 = rv_has(e, C64_GUARD) && !e->art->key.exact &&
                             u->term.tag == C64_CONDITIONAL && e->fused &&
                             !e->term_ccmp && u->ops[e->flag_op].tag == C64_IR_FLAGS;
            cand_zext = written & ~bad &
                        (~wrote_before_mem | (rv_has(e, C64_GUARD) ? read_before_write : 0u) |
                         (can_iter1 ? wrote_before_mem : 0u));
        }
    }
    bool cmp32_sign_a = false, cmp32_sign_b = false;
    uint32_t cmp32_nn_guard = 0;
    if (e->chain && e->fused && !e->term_ccmp && u->term.tag == C64_CONDITIONAL &&
        u->ops[e->flag_op].tag == C64_IR_FLAGS && u->ops[e->flag_op].mode == 1 &&
        u->ops[e->flag_op].type == C64_I32) {
        bool sole = true;
        for (uint32_t c = 0; c < u->count; ++c)
            if (e->side_flag[c] == (int32_t)(e->flag_op + 1) ||
                e->ccmp_flag[c] == (int32_t)(e->flag_op + 1)) {
                sole = false;
                break;
            }
        if (sole) {
            const c64_ir_op *fp = &u->ops[e->flag_op];
            bool a_s = produces_sign32(e, u, fp->a);
            bool b_s = fp->b && produces_sign32(e, u, fp->b);
            bool a_nn = is_nonneg32_val(u, fp->a);
            bool b_nn = !fp->b || is_nonneg32_val(u, fp->b);
            uint32_t g_a = 0, g_b = 0;
            if (!b_nn && !b_s && fp->b && self && !u->vector_prefix && rv_has(e, C64_GUARD)) {
                const c64_ir_op *db = &u->ops[u->definitions[fp->b - 1]];
                if (db->tag == C64_IR_IMPORT && db->type == C64_I32 && e->art->host[db->reg] &&
                    !(written_all & (UINT32_C(1) << db->reg))) {
                    g_b = UINT32_C(1) << db->reg;
                    b_nn = true;
                }
            }
            if (!a_nn && !a_s && self && !u->vector_prefix && rv_has(e, C64_GUARD)) {
                const c64_ir_op *da = &u->ops[u->definitions[fp->a - 1]];
                if (da->tag == C64_IR_IMPORT && da->type == C64_I32 && e->art->host[da->reg] &&
                    !(written_all & (UINT32_C(1) << da->reg))) {
                    g_a = UINT32_C(1) << da->reg;
                    a_nn = true;
                }
            }
            if (a_s && (b_nn || b_s)) {
                cmp32_sign_a = true;
                cmp32_nn_guard |= g_b;
            }
            if (b_s && (a_nn || a_s)) {
                cmp32_sign_b = true;
                cmp32_nn_guard |= g_a;
            }
        }
    }
    uint16_t fault_cand[RV_VALUES];
    memset(fault_cand, 0, u->count * sizeof(*fault_cand));
    if (e->chain && !u->vector_prefix) {
        for (uint32_t w = 0; w < u->count; ++w) {
            const c64_ir_op *pw = &u->ops[w];
            if (pw->tag != C64_IR_WRITE || e->dead_write[w] || pw->type != C64_I32 ||
                !e->art->host[pw->reg])
                continue;
            unsigned g = pw->reg;
            bool ok = true;
            uint32_t w2 = 0;
            for (uint32_t j = w + 1; j < u->count; ++j) {
                const c64_ir_op *q = &u->ops[j];
                if (q->tag == C64_IR_IMPORT && !e->omit[q->dst - 1] && q->reg == g &&
                    q->type != C64_I32) {
                    ok = false;
                    break;
                }
                if (q->tag == C64_IR_WRITE && !e->dead_write[j] && q->reg == g) {
                    w2 = j;
                    break;
                }
            }
            if (ok && w2 > w)
                fault_cand[w] = (uint16_t)w2;
        }
        uint32_t ctx_hi_zero = 0;
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if (p->tag == C64_IR_SIDE_EXIT) {
                ctx_hi_zero = 0;
                continue;
            }
            if (p->tag != C64_IR_WRITE || e->dead_write[i] || e->art->host[p->reg])
                continue;
            uint32_t bit = UINT32_C(1) << p->reg;
            if (p->type == C64_I32) {
                if (ctx_hi_zero & bit)
                    e->word_store[i] = true;
                else
                    ctx_hi_zero |= bit;
            } else {
                ctx_hi_zero &= ~bit;
            }
        }
    }
    for (;;) {
        for (uint32_t v = 0; v < u->values; ++v)
            e->low_only[v] = u->ops[u->definitions[v]].type == C64_I32;
        if (u->term.value) {
            if (u->term.tag == C64_COMPARE_ZERO && e->omit[u->term.value - 1]) {
                const c64_ir_op *d = &u->ops[u->definitions[u->term.value - 1]];
                if (u->ops[u->definitions[d->b - 1]].imm > UINT32_MAX)
                    e->low_only[d->a - 1] = false;
            } else {
                e->low_only[u->term.value - 1] = false;
            }
        }
        for (uint32_t i = u->count; i--;) {
            const c64_ir_op *p = &u->ops[i];
            if (e->dead_write[i] || e->dead_flags[i] || (p->dst && e->omit[p->dst - 1]))
                continue;
            if (e->ccmp_flag[i] > 0) {
                const c64_ir_op *fp1 = &u->ops[e->ccmp_flag[i] - 1];
                e->low_only[fp1->a - 1] = false;
                if (fp1->b)
                    e->low_only[fp1->b - 1] = false;
                if (fp1->c)
                    e->low_only[fp1->c - 1] = false;
            }
            if (e->side_flag[i] > 0) {
                const c64_ir_op *fp = &u->ops[e->side_flag[i] - 1];
                e->low_only[fp->a - 1] = false;
                if (fp->b)
                    e->low_only[fp->b - 1] = false;
                if (fp->c)
                    e->low_only[fp->c - 1] = false;
                if (p->tag == C64_IR_SIDE_EXIT)
                    continue;
            }
            if (p->tag == C64_IR_SIDE_EXIT && p->mode && p->a && e->omit[p->a - 1]) {
                const c64_ir_op *d = &u->ops[u->definitions[p->a - 1]];
                if (u->ops[u->definitions[d->b - 1]].imm > UINT32_MAX)
                    e->low_only[d->a - 1] = false;
                continue;
            }
            if (p->tag == C64_IR_WRITE &&
                ((cand_zext & (UINT32_C(1) << p->reg)) || fault_cand[i] || e->word_store[i]))
                continue;
            bool word = p->type == C64_I32;
            bool mask = p->tag == C64_IR_AND &&
                        u->ops[u->definitions[p->b - 1]].tag == C64_IR_CONST &&
                        u->ops[u->definitions[p->b - 1]].imm <= UINT32_MAX;
            bool low = word && (p->tag == C64_IR_ADD || p->tag == C64_IR_SUB ||
                                p->tag == C64_IR_MUL || p->tag == C64_IR_LSL ||
                                p->tag == C64_IR_ASR || p->tag == C64_IR_LSR ||
                                p->tag == C64_IR_ROR || p->tag == C64_IR_SHIFT ||
                                (p->tag == C64_IR_UNARY &&
                                 (p->mode == C64_CLZ ||
                                  (p->mode == C64_REVERSE32 && rv_has(e, C64_ZBB)))) ||
                                (p->tag >= C64_IR_AND && p->tag <= C64_IR_XOR) ||
                                (p->tag == C64_IR_SELECT && p->mode == C64_SELECT &&
                                 !e->sel_fold[i].op));
            if (p->a && !(low || mask || (p->tag == C64_IR_EXTEND && p->bits <= 32) ||
                          (p->tag == C64_IR_BITFIELD && p->mode != C64_FIELD_INSERT &&
                           (word || p->imm + p->bits <= 32)) ||
                          (e->fused && i == e->flag_op && cmp32_sign_a)))
                e->low_only[p->a - 1] = false;
            if (p->b && !(low || (p->tag == C64_IR_STORE && p->size <= 4) ||
                          p->tag == C64_IR_LSL || p->tag == C64_IR_LSR ||
                          p->tag == C64_IR_ASR || p->tag == C64_IR_ROR ||
                          p->tag == C64_IR_SHIFT ||
                          (e->fused && i == e->flag_op && cmp32_sign_b)))
                e->low_only[p->b - 1] = false;
            if (p->c)
                e->low_only[p->c - 1] = false;
            if (e->patterns[i].valid) {
                rv_scalar_op sop = e->patterns[i].op;
                bool uw = sop == RV_ADD_UW || sop == RV_SLLI_UW ||
                          (sop >= RV_SH1ADD_UW && sop <= RV_SH3ADD_UW);
                bool bit32 = word && (sop == RV_ANDN || sop == RV_ORN || sop == RV_XNOR ||
                                      (sop == RV_CZERO_EQZ && e->patterns[i].immediate < 32));
                bool rot32 = sop == RV_ROLW || sop == RV_RORW || sop == RV_RORIW;
                if (!uw && !bit32 && !rot32)
                    e->low_only[e->patterns[i].a - 1] = false;
                if (e->patterns[i].b && !bit32 && !rot32)
                    e->low_only[e->patterns[i].b - 1] = false;
            }
            if (e->address_base[i])
                e->low_only[e->address_base[i] - 1] = false;
        }
        uint32_t drop = 0;
        bool dropped_fault = false;
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if (p->tag == C64_IR_IMPORT && !e->omit[p->dst - 1] && !e->low_only[p->dst - 1]) {
                if (cand_zext & (UINT32_C(1) << p->reg))
                    drop |= UINT32_C(1) << p->reg;
                for (uint32_t w = 0; w < i; ++w) {
                    if (fault_cand[w] > i && u->ops[w].reg == p->reg) {
                        fault_cand[w] = 0;
                        dropped_fault = true;
                    }
                }
            }
        }
        if (!drop && !dropped_fault)
            break;
        cand_zext &= ~drop;
    }
    e->deferred_zext = cand_zext;
    e->deferred_zext_iter1 = cand_zext & wrote_before_mem & ~read_before_write_loop;
    if (cmp32_nn_guard && e->fused) {
        const c64_ir_op *fp = &u->ops[e->flag_op];
        if ((cmp32_sign_a && e->low_only[fp->a - 1]) ||
            (cmp32_sign_b && fp->b && e->low_only[fp->b - 1]))
            e->nonneg32_guards |= cmp32_nn_guard;
    }
    memcpy(e->fault_zext_end, fault_cand, u->count * sizeof(*fault_cand));
    if (e->chain && !u->vector_prefix) {
        /* A 32-bit load whose only uses are a fault-deferred W write and signed
           32-bit compares can emit `lw` directly, eliminating `sext.w`. */
        for (uint32_t ldef = 0; ldef < u->count; ++ldef) {
            const c64_ir_op *ld = &u->ops[ldef];
            if (ld->tag != C64_IR_LOAD || ld->size != 4 || ld->type != C64_I32 ||
                !ld->dst || e->omit[ld->dst - 1] || e->signed_load[ldef])
                continue;
            c64_value v1 = ld->dst;
            if (u->term.value == v1)
                continue;
            bool ok = true, saw_cmp = false;
            for (uint32_t k = ldef + 1; ok && k < u->count; ++k) {
                const c64_ir_op *q = &u->ops[k];
                if (e->dead_write[k] || (q->dst && e->omit[q->dst - 1]))
                    continue;
                if (q->tag == C64_IR_FLAGS && q->mode == 1 && q->type == C64_I32 &&
                    (q->a == v1 || q->b == v1)) {
                    if (e->flag_mode[k] != 2 && !(e->fused && e->flag_op == k && !e->term_ccmp)) {
                        ok = false;
                        break;
                    }
                    bool any_c = false;
                    if (e->fused && e->flag_op == k) {
                        if (u->term.tag != C64_CONDITIONAL || u->term.condition < C64_GE ||
                            u->term.condition > C64_LE) {
                            ok = false;
                            break;
                        }
                        any_c = true;
                    }
                    for (uint32_t c = k + 1; c < u->count; ++c) {
                        if (e->ccmp_flag[c] == (int32_t)(k + 1)) {
                            ok = false;
                            break;
                        }
                        if (e->side_flag[c] == (int32_t)(k + 1)) {
                            const c64_ir_op *co = &u->ops[c];
                            if ((co->tag != C64_IR_SIDE_EXIT && co->tag != C64_IR_SELECT) ||
                                co->condition < C64_GE || co->condition > C64_LE) {
                                ok = false;
                                break;
                            }
                            any_c = true;
                        }
                    }
                    if (ok && any_c)
                        saw_cmp = true;
                    continue;
                }
                if (e->dead_flags[k])
                    continue;
                if (q->tag == C64_IR_WRITE && q->a == v1) {
                    if (!e->fault_zext_end[k])
                        ok = false;
                    continue;
                }
                if (q->a == v1 || q->b == v1 || q->c == v1 ||
                    (e->patterns[k].valid && (e->patterns[k].a == v1 || e->patterns[k].b == v1)) ||
                    (e->sel_fold[k].op && (e->sel_fold[k].base == v1 || e->sel_fold[k].delta == v1)) ||
                    e->address_base[k] == v1)
                    ok = false;
            }
            if (ok && saw_cmp)
                e->signed_load[ldef] = true;
        }
    }
    if (e->chain) {
        /* Drop fault_zext_end and deferred_zext for writes whose source is
           already zero-extended in its destination register. */
        for (uint32_t w = 0; w < u->count; ++w) {
            if (e->fault_zext_end[w] && is_zext_ok(e, u, u->ops[w].a))
                e->fault_zext_end[w] = 0;
        }
        uint32_t need_def = 0;
        for (uint32_t w = 0; w < u->count; ++w) {
            const c64_ir_op *pw = &u->ops[w];
            if (pw->tag != C64_IR_WRITE || e->dead_write[w])
                continue;
            uint32_t bit = UINT32_C(1) << pw->reg;
            if ((e->deferred_zext & bit) && !is_zext_ok(e, u, pw->a))
                need_def |= bit;
        }
        e->deferred_zext &= need_def;
        e->deferred_zext_iter1 &= need_def;
    }
    word_imports(e, u);
    e->word_guards |= e->deferred_zext & wrote_before_mem & ~e->deferred_zext_iter1;
    uint32_t next[32], scanned = u->instructions;
    for (unsigned g = 0; g < 32; ++g)
        next[g] = u->count + 1;
    for (uint32_t i = u->count; i--;) {
        const c64_ir_op *p = &u->ops[i];
        if (u->vector_prefix) {
            while (scanned > p->origin + 1) {
                --scanned;
                c64_helper h;
                if (u->origins[scanned].opcode != C64_OP_SIMD ||
                    !c64_helper_classify(u->origins[scanned].word, &h))
                    continue;
                uint32_t w = h.effects.write_gpr;
                while (w) {
                    next[(unsigned)__builtin_ctz(w)] = i;
                    w &= w - 1;
                }
            }
        }
        if (e->dead_write[i] || (p->dst && e->omit[p->dst - 1]))
            continue;
        if (p->tag == C64_IR_EXTEND && p->mode && p->a) {
            uint32_t ldef = u->definitions[p->a - 1];
            if (u->ops[ldef].tag == C64_IR_LOAD && e->uses[p->a - 1] == 1 &&
                p->bits == 8u * u->ops[ldef].size)
                e->signed_load[ldef] = true;
        }
        if (p->tag != C64_IR_WRITE && p->tag != C64_IR_IMPORT)
            continue;
        unsigned r = e->art->host[p->reg];
        if (p->tag == C64_IR_IMPORT && !e->locations[p->dst - 1] && r &&
            (p->type == C64_I64 || e->low_only[p->dst - 1] || e->canonical_import[p->dst - 1]) &&
            e->last[p->dst - 1] <= next[p->reg])
            e->locations[p->dst - 1] = (int)r;
        if (p->tag != C64_IR_WRITE)
            continue;
        uint32_t def = u->definitions[p->a - 1];
        const c64_ir_op *value = &u->ops[def];
        const c64_ir_op *fl = (def + 2 == i) ? &u->ops[def + 1] : nullptr;
        bool fl_safe = false;
        if (fl) {
            if (fl->tag == C64_IR_LOGIC_FLAGS && fl->a == p->a)
                fl_safe = true;
            else if (fl->tag == C64_IR_FLAGS && fl->c == p->a) {
                /* Safe when flags are dead, or when fused at block exit (not emitted at
                   def+1) and operands either won't alias r (last > i) or aren't read past def. */
                bool a_ok = e->last[fl->a - 1] <= def || e->last[fl->a - 1] > i;
                bool b_ok = !fl->b || e->last[fl->b - 1] <= def || e->last[fl->b - 1] > i;
                fl_safe = e->dead_flags[def + 1] || (e->fused && def + 1 == e->flag_op && a_ok && b_ok);
            }
        }
        bool adjacent = value->origin == p->origin && (def + 1 == i || fl_safe);
        if (r && adjacent && e->last[p->a - 1] <= next[p->reg] &&
            (value->tag != C64_IR_IMPORT ||
             ((value->reg == p->reg || !e->art->host[value->reg]) && def + 1 == i &&
              value->type == p->type) ||
             e->last[p->a - 1] > next[value->reg])) {
            e->locations[p->a - 1] = (int)r;
            /* LDPSW and the signed single loads canonicalize each successful
               transfer before the next fault point. The hardware preserves rd
               on fault, so the load can target the same architectural slot. */
            if (def && value->tag == C64_IR_EXTEND && value->mode &&
                u->ops[def - 1].origin == value->origin &&
                u->ops[def - 1].tag == C64_IR_LOAD && u->ops[def - 1].dst == value->a &&
                e->last[value->a - 1] == def && value->bits == 8 * u->ops[def - 1].size) {
                e->locations[value->a - 1] = (int)r;
                e->signed_load[def - 1] = true;
            }
        }
        next[p->reg] = i;
    }
}
