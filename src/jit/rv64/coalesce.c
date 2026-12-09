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
    uint32_t overwritten = 0, scanned = u->instructions;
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
        if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE || p->tag == C64_IR_SIDE_EXIT ||
            (i + 1 < u->count && u->ops[i + 1].origin != p->origin &&
             (c64_opcode_metadata(u->origins[p->origin].opcode)->effects & C64_EFFECT_WRITE)))
            overwritten = 0;
        if (p->tag == C64_IR_WRITE) {
            uint32_t bit = UINT32_C(1) << p->reg;
            e->dead_write[i] = (overwritten & bit) != 0;
            overwritten |= bit;
        } else if (p->tag == C64_IR_IMPORT)
            overwritten &= ~(UINT32_C(1) << p->reg);
    }
}

/* Record safe aliases before linear scan. An import may span an architectural
   write (BLR X30 and post-index pairs). Such a value needs an independent copy. */
void rv_coalesce(rv_emitter *e, const c64_ir *u) {
    /* Identify self-loop 32-bit registers whose writes occur after all memory
       ops and whose in-loop reads only consume the low 32 bits; their upper
       zero-extension can be deferred once to the loop exit. */
    uint32_t cand_zext = 0, wrote_before_mem = 0;
    if (e->chain && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !u->vector_prefix &&
        (u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO)) {
        c64_guest_pc succ[2];
        size_t sc = c64_ir_successors(&u->term, succ);
        bool self = false;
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
            cand_zext = written & ~bad &
                        (~wrote_before_mem | (rv_has(e, C64_GUARD) ? read_before_write : 0u));
        }
    }
    uint32_t fault_cand[RV_VALUES];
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
                if (q->tag == C64_IR_SIDE_EXIT) {
                    ok = false;
                    break;
                }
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
                fault_cand[w] = w2;
        }
    }
    for (;;) {
        for (uint32_t v = 0; v < u->values; ++v)
            e->low_only[v] = u->ops[u->definitions[v]].type == C64_I32;
        if (u->term.value)
            e->low_only[u->term.value - 1] = false;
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
            if (p->tag == C64_IR_WRITE &&
                ((cand_zext & (UINT32_C(1) << p->reg)) || fault_cand[i]))
                continue;
            bool word = p->type == C64_I32;
            bool mask = p->tag == C64_IR_AND &&
                        u->ops[u->definitions[p->b - 1]].tag == C64_IR_CONST &&
                        u->ops[u->definitions[p->b - 1]].imm <= UINT32_MAX;
            bool low = word && (p->tag == C64_IR_ADD || p->tag == C64_IR_SUB ||
                                p->tag == C64_IR_MUL || p->tag == C64_IR_LSL ||
                                p->tag == C64_IR_ASR || p->tag == C64_IR_LSR ||
                                (p->tag >= C64_IR_AND && p->tag <= C64_IR_XOR &&
                                 e->low_only[p->dst - 1]));
            if (p->a && !(low || mask || (p->tag == C64_IR_EXTEND && p->bits <= 32) ||
                          (p->tag == C64_IR_BITFIELD && p->mode != C64_FIELD_INSERT &&
                           (word || p->imm + p->bits <= 32))))
                e->low_only[p->a - 1] = false;
            if (p->b && !(low || (p->tag == C64_IR_STORE && p->size <= 4)))
                e->low_only[p->b - 1] = false;
            if (p->c)
                e->low_only[p->c - 1] = false;
            if (e->patterns[i].valid) {
                bool uw = e->patterns[i].op == RV_ADD_UW || e->patterns[i].op == RV_SLLI_UW ||
                          (e->patterns[i].op >= RV_SH1ADD_UW && e->patterns[i].op <= RV_SH3ADD_UW);
                if (!uw)
                    e->low_only[e->patterns[i].a - 1] = false;
                if (e->patterns[i].b)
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
    memcpy(e->fault_zext_end, fault_cand, u->count * sizeof(*fault_cand));
    word_imports(e, u);
    e->word_guards |= e->deferred_zext & wrote_before_mem;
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
        if (i && p->tag == C64_IR_EXTEND && p->mode && u->ops[i - 1].tag == C64_IR_LOAD &&
            u->ops[i - 1].dst == p->a && e->last[p->a - 1] == i &&
            p->bits == 8u * u->ops[i - 1].size)
            e->signed_load[i - 1] = true;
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
        bool adjacent = value->origin == p->origin &&
                        (def + 1 == i ||
                         (def + 2 == i && u->ops[def + 1].tag == C64_IR_LOGIC_FLAGS &&
                          u->ops[def + 1].a == p->a));
        if (r && adjacent && e->last[p->a - 1] <= next[p->reg] &&
            (value->tag != C64_IR_IMPORT || e->last[p->a - 1] > next[value->reg])) {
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
