#include "jit/rv64/rv64.h"
#include <string.h>

/* The short-lived integer scratch registers are available between clobbers.
   Always leave the full helper ABI and terminal recovery operands intact. */
static bool scratch_fits(const rv_emitter *e, const c64_ir *u, unsigned reg, uint32_t def,
                         c64_value v) {
    if (!e->chain || (reg >= R_A5 && reg <= R_A7))
        return true;
    uint32_t end = e->last[v - 1];
    if (u->vector_prefix) {
        uint32_t from = u->ops[def].origin;
        uint32_t to = end < u->count ? u->ops[end].origin : u->instructions - 1;
        for (uint32_t k = from + 1; k <= to; ++k)
            if (u->origins[k].opcode == C64_OP_SIMD)
                return false;
    }
    bool direct = rv_has(e, C64_DIRECT_VA);
    bool argument = reg == R_A1 || reg == R_A2;
    bool temp_arg = reg == R_A3 || reg == R_A4;
    if (temp_arg && end >= u->count)
        return false;
    for (uint32_t i = def; i < u->count && i <= end; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i])
            continue;
        bool memory = p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE;
        if (memory && (!direct || temp_arg))
            return false;
        bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
        bool side_clobber = p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i];
        bool flag_clobber = p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred;
        if (argument && (p->tag == C64_IR_SELECT || flag_clobber || side_clobber))
            return false;
        if (temp_arg) {
            if (p->tag == C64_IR_SELECT || p->tag == C64_IR_SIDE_EXIT ||
                (p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS) ||
                p->tag == C64_IR_UNARY ||
                (p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_INSERT) ||
                (!rv_has(e, C64_ZBB) &&
                 (p->tag == C64_IR_ROR ||
                  (p->tag == C64_IR_SHIFT && p->mode == C64_SHIFT_ROR))))
                return false;
        }
        if (reg == R_T2 && p->c && p->c != v && e->locations[p->c - 1] <= 0)
            return false;
    }
    return true;
}

/* Hoist joint address-range and natural-alignment checks for SP-based multi-store
   blocks (e.g., prologues) and explicitly aligned loop stores without forcing
   alignment faults on unaligned general-purpose pointers. */
static void loop_alignment(rv_emitter *e, const c64_ir *u) {
    if (!rv_has(e, C64_GUARD))
        return;
    c64_guest_pc targets[2];
    size_t n = c64_ir_successors(&u->term, targets);
    bool self = false;
    for (size_t i = 0; i < n; ++i)
        self |= targets[i].value == u->entry.value;
    unsigned sp_stores = 0;
    uint32_t vec_writes = 0;
    if (u->vector_prefix) {
        for (uint32_t i = 0; i < u->instructions; ++i) {
            c64_helper h;
            if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h))
                vec_writes |= h.effects.write_gpr;
        }
    }
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        c64_pointer_proof proof;
        if (p->tag != C64_IR_STORE || p->size <= 1 || p->alignment > p->size ||
            !c64_ir_pointer_proof(u, p, false, &proof) || proof.constant ||
            (proof.offset & (p->size - 1)))
            continue;
        unsigned g = u->ops[u->definitions[proof.base - 1]].reg;
        if (vec_writes & (UINT32_C(1) << g))
            continue;
        if (g == 31)
            ++sp_stores;
    }
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        c64_pointer_proof proof;
        if (p->tag != C64_IR_STORE || p->size <= 1 || p->alignment > p->size ||
            !c64_ir_pointer_proof(u, p, false, &proof) || proof.constant ||
            (proof.offset & (p->size - 1)))
            continue;
        unsigned g = u->ops[u->definitions[proof.base - 1]].reg;
        if (vec_writes & (UINT32_C(1) << g))
            continue;
        bool hoist_sp = g == 31 && (self || sp_stores >= 2);
        bool hoist_aligned = self && p->alignment >= p->size;
        if (!hoist_sp && !hoist_aligned)
            continue;
        e->aligned[i] = true;
        e->aligned_bases |= UINT32_C(1) << g;
        if (p->size > e->alignment)
            e->alignment = p->size;
    }
    if (self && u->vector_prefix && !(vec_writes & (UINT32_C(1) << 31))) {
        for (uint32_t i = 0; i < u->instructions; ++i) {
            c64_helper h;
            if (u->origins[i].opcode == C64_OP_SIMD &&
                c64_helper_classify(u->origins[i].word, &h) && h.count > 1 && !h.load &&
                h.rn == 31 && !h.register_post && h.address_mode != C64_ADDR_REGISTER) {
                unsigned total = (unsigned)h.count * h.size;
                if (total <= 16 && (h.offset & ((uint64_t)total - 1)) == 0) {
                    e->aligned_bases |= UINT32_C(1) << 31;
                    if (total > e->alignment)
                        e->alignment = total;
                }
            }
        }
    }
}

static bool side_cond_fuses(const c64_ir_op *fp, c64_condition cond) {
    bool sign = cond == C64_MI || cond == C64_PL;
    bool order = cond == C64_CS || cond == C64_CC || (cond >= C64_HI && cond <= C64_LE);
    bool sub = (fp->tag == C64_IR_FLAGS || fp->tag == C64_IR_COND_FLAGS) && fp->mode;
    return cond <= C64_NE || sign || (sub && order);
}

/* Assign live intervals to available integer registers, then to reusable
   overflow locations. Checked-memory calls preserve the live registers. */
void rv_allocate(rv_emitter *e, const c64_ir *u) {
    uint32_t until[RV_VALUES];
    unsigned limit = u->values + RV_LOCAL_REGS;
    if (limit > RV_VALUES)
        limit = RV_VALUES;
    memset(until, 0, limit * sizeof(*until));
    unsigned pool[RV_LOCAL_REGS], size = 0;
    c64_ir_last_uses(u, e->last);
    rv_patterns(e, u);
    if (e->chain)
        c64_ir_dead_flags(u, e->dead_flags);
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) || !rv_has(e, C64_DIRECT_VA))
            continue;
        const c64_ir_op *addr = &u->ops[u->definitions[p->a - 1]];
        uint64_t off = 0;
        for (;;) {
            if (addr->tag == C64_IR_OFFSET) {
                off += addr->imm;
                addr = &u->ops[u->definitions[addr->a - 1]];
            } else if (addr->tag == C64_IR_ADDRESS) {
                addr = &u->ops[u->definitions[addr->a - 1]];
            } else if (addr->tag == C64_IR_ADD && addr->b &&
                       u->ops[u->definitions[addr->b - 1]].tag == C64_IR_CONST) {
                off += u->ops[u->definitions[addr->b - 1]].imm;
                addr = &u->ops[u->definitions[addr->a - 1]];
            } else if (addr->tag == C64_IR_SUB && addr->b &&
                       u->ops[u->definitions[addr->b - 1]].tag == C64_IR_CONST) {
                off -= u->ops[u->definitions[addr->b - 1]].imm;
                addr = &u->ops[u->definitions[addr->a - 1]];
            } else {
                break;
            }
        }
        if (off != c64_sign_extend(off, 12))
            continue;
        e->address_base[i] = addr->dst;
        e->displacement[i] = (int16_t)(int64_t)off;
        if (e->last[e->address_base[i] - 1] < i)
            e->last[e->address_base[i] - 1] = i;
    }
    if (e->chain) {
        for (unsigned r = R_A5; r <= (rv_has(e, C64_ZBA) ? R_A7 : R_A6); ++r) {
            bool free = true;
            for (unsigned g = 0; g < 32; ++g)
                free &= e->art->host[g] != r;
            if (free)
                pool[size++] = r;
        }
        loop_alignment(e, u);
        pool[size++] = R_T2;
        pool[size++] = R_A2;
        pool[size++] = R_A1;
        pool[size++] = R_A4;
        pool[size++] = R_A3;
        /* A terminal recipe is live until each admitted edge has either
           consumed it or established that its successor overwrites NZCV. */
        uint32_t simd_scanned = u->instructions;
        bool simd_barrier = false;
        for (uint32_t i = u->count; i--;) {
            const c64_ir_op *p = &u->ops[i];
            if (u->vector_prefix) {
                while (simd_scanned > p->origin + 1) {
                    --simd_scanned;
                    c64_helper h;
                    if (u->origins[simd_scanned].opcode == C64_OP_SIMD &&
                        (!c64_helper_classify(u->origins[simd_scanned].word, &h) ||
                         h.id == C64_H_ISB ||
                         rv_atomic_form(&h, e->art->key.flags) ||
                         (h.effects.read_state & C64_H_NZCV) ||
                         (h.effects.write_state & C64_H_NZCV) ||
                         (!rv_has(e, C64_DIRECT_VA) &&
                          ((h.effects.read_state | h.effects.write_state) & C64_H_MEM))))
                        simd_barrier = true;
                }
                if (simd_barrier)
                    break;
            }
            if (p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS) {
                bool direct = u->term.tag == C64_DIRECT || u->term.tag == C64_FALLTHROUGH ||
                              u->term.tag == C64_COMPARE_ZERO;
                bool sign = u->term.condition == C64_MI || u->term.condition == C64_PL;
                bool order = (u->term.condition == C64_CS || u->term.condition == C64_CC ||
                              (u->term.condition >= C64_HI && u->term.condition <= C64_LE));
                bool compare =
                    u->term.tag == C64_CONDITIONAL && (u->term.condition <= C64_NE || sign ||
                                                       (p->tag == C64_IR_FLAGS && p->mode && order));
                if (direct || compare) {
                    e->fused = true;
                    e->flag_op = i;
                    bool candidate = rv_has(e, C64_OPEN_BUDGET) && !e->local_mask &&
                        (rv_has(e, C64_DEAD_TAKEN) || rv_has(e, C64_DEAD_NEXT)) &&
                        u->entry.value != u->term.target.value && u->entry.value != u->term.next.value &&
                        u->origins[u->instructions - 1].opcode != C64_OP_BL;
                    e->edge_flags = candidate;
                }
                break;
            }
            if ((!rv_has(e, C64_DIRECT_VA) && (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE)) ||
                p->tag == C64_IR_COND_FLAGS || p->tag == C64_IR_SELECT || p->tag == C64_IR_SIDE_EXIT)
                break;
        }
        rv_dead_writes(e, u);
        /* Producer-driven fusion: fuse CMP/TST into all B.cond side-exits,
           CSEL/CINC/CSET (SELECT), and CCMP (COND_FLAGS) up to the next flag
           kill. Every consumer of a deferred/elided producer must be fused so
           packed ctx->nzcv is never read when a producer only wrote deferred
           flags or elided them. */
        bool has_ccmp = false;
        for (uint32_t found = 0; found < u->count; ++found) {
            const c64_ir_op *fp = &u->ops[found];
            if (fp->tag == C64_IR_COND_FLAGS)
                has_ccmp = true;
            if ((fp->tag != C64_IR_FLAGS && fp->tag != C64_IR_LOGIC_FLAGS) ||
                e->dead_flags[found] || (e->fused && found == e->flag_op))
                continue;
            uint32_t consumers[RV_VALUES];
            uint32_t count = 0;
            bool read = false, killed = false, saw_effect = false;
            uint32_t scanned = fp->origin + 1;
            for (uint32_t j = found + 1; j < u->count && !read && !killed; ++j) {
                const c64_ir_op *q = &u->ops[j];
                if (u->vector_prefix) {
                    while (scanned < q->origin) {
                        if (u->origins[scanned].opcode == C64_OP_SIMD) {
                            c64_helper h;
                            if (!c64_helper_classify(u->origins[scanned].word, &h) ||
                                (h.effects.read_state & C64_H_NZCV)) {
                                read = true;
                                break;
                            }
                            if (h.count || h.id == C64_H_ISB ||
                                (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
                                (h.effects.write_state & C64_H_MEM))
                                saw_effect = true;
                            if (h.effects.write_state & C64_H_NZCV) {
                                killed = true;
                                break;
                            }
                        }
                        ++scanned;
                    }
                    if (read || killed)
                        break;
                }
                if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
                    killed = true;
                } else if (q->tag == C64_IR_COND_FLAGS) {
                    has_ccmp = true;
                    if (side_cond_fuses(fp, q->condition)) {
                        consumers[count++] = j;
                        killed = true;
                    } else {
                        read = true;
                    }
                } else if (q->tag == C64_IR_SELECT) {
                    if (side_cond_fuses(fp, q->condition))
                        consumers[count++] = j;
                    else
                        read = true;
                } else if (q->tag == C64_IR_SIDE_EXIT) {
                    if (!q->mode) {
                        if (side_cond_fuses(fp, q->condition))
                            consumers[count++] = j;
                        else
                            read = true;
                    } else {
                        saw_effect = true;
                    }
                } else if (!rv_has(e, C64_DIRECT_VA) &&
                           (q->tag == C64_IR_LOAD || q->tag == C64_IR_STORE)) {
                    saw_effect = true;
                }
            }
            if (u->vector_prefix) {
                while (!read && !killed && scanned < u->instructions) {
                    if (u->origins[scanned].opcode == C64_OP_SIMD) {
                        c64_helper h;
                        if (!c64_helper_classify(u->origins[scanned].word, &h) ||
                            (h.effects.read_state & C64_H_NZCV))
                            read = true;
                        else {
                            if (h.count || h.id == C64_H_ISB ||
                                (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
                                (h.effects.write_state & C64_H_MEM))
                                saw_effect = true;
                            if (h.effects.write_state & C64_H_NZCV)
                                killed = true;
                        }
                    }
                    ++scanned;
                }
            }
            if (!killed && u->term.tag == C64_CONDITIONAL)
                read = true;
            if (!read && count) {
                for (uint32_t c = 0; c < count; ++c)
                    e->side_flag[consumers[c]] = (int32_t)(found + 1);
                if (killed && !saw_effect) {
                    e->flag_mode[found] = 2;
                    e->dead_flags[found] = true;
                } else {
                    e->flag_mode[found] = 1;
                }
            }
        }
        /* Fuse CMP + CCMP + B.cond side-exit into 2 direct RV64 branches. */
        if (has_ccmp) {
            uint32_t side_total = 0;
            for (uint32_t j = 0; j < u->count; ++j)
                side_total += u->ops[j].tag == C64_IR_SIDE_EXIT;
            for (uint32_t k = 0; k < u->count; ++k) {
                const c64_ir_op *cc = &u->ops[k];
                if (cc->tag != C64_IR_COND_FLAGS || e->side_flag[k] <= 0 || e->dead_flags[k])
                    continue;
                uint32_t exit_op = UINT32_MAX;
                bool read = false, killed = false, saw_effect = false;
                uint32_t scanned = cc->origin + 1;
                for (uint32_t j = k + 1; j < u->count && !read && !killed; ++j) {
                    const c64_ir_op *q = &u->ops[j];
                    if (u->vector_prefix) {
                        while (scanned < q->origin) {
                            if (u->origins[scanned].opcode == C64_OP_SIMD) {
                                c64_helper h;
                                if (!c64_helper_classify(u->origins[scanned].word, &h) ||
                                    (h.effects.read_state & C64_H_NZCV)) {
                                    read = true;
                                    break;
                                }
                                if (h.count || h.id == C64_H_ISB ||
                                    (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
                                    (h.effects.write_state & C64_H_MEM))
                                    saw_effect = true;
                                if (h.effects.write_state & C64_H_NZCV) {
                                    killed = true;
                                    break;
                                }
                            }
                            ++scanned;
                        }
                        if (read || killed)
                            break;
                    }
                    if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
                        killed = true;
                    } else if (q->tag == C64_IR_SIDE_EXIT && !q->mode && exit_op == UINT32_MAX &&
                               !saw_effect && side_cond_fuses(cc, q->condition)) {
                        exit_op = j;
                    } else if (q->tag == C64_IR_SELECT || q->tag == C64_IR_COND_FLAGS ||
                               (q->tag == C64_IR_SIDE_EXIT && !q->mode)) {
                        read = true;
                    } else if (q->tag == C64_IR_SIDE_EXIT || q->tag == C64_IR_LOAD ||
                               q->tag == C64_IR_STORE) {
                        saw_effect = true;
                    }
                }
                if (u->vector_prefix) {
                    while (!read && !killed && scanned < u->instructions) {
                        if (u->origins[scanned].opcode == C64_OP_SIMD) {
                            c64_helper h;
                            if (!c64_helper_classify(u->origins[scanned].word, &h) ||
                                (h.effects.read_state & C64_H_NZCV))
                                read = true;
                            else {
                                if (h.count || h.id == C64_H_ISB ||
                                    (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
                                    (h.effects.write_state & C64_H_MEM))
                                    saw_effect = true;
                                if (h.effects.write_state & C64_H_NZCV)
                                    killed = true;
                            }
                        }
                        ++scanned;
                    }
                }
                if (!killed && u->term.tag == C64_CONDITIONAL)
                    read = true;
                if (!read && exit_op != UINT32_MAX) {
                    bool fb_taken = c64_condition_holds(u->ops[exit_op].condition,
                                                        (uint32_t)cc->fallback << 28);
                    if (!fb_taken || side_total + 1 <= C64_LINKS - 2) {
                        if (fb_taken)
                            ++side_total;
                        e->flag_mode[k] = (killed && !saw_effect) ? 2 : 1;
                        e->dead_flags[k] = true;
                        e->side_flag[exit_op] = (int32_t)(k + 1);
                        e->ccmp_flag[exit_op] = e->side_flag[k];
                    }
                }
            }
        }
    } else {
        for (unsigned r = 19; r < 19 + 8; ++r)
            pool[size++] = r;
    }
    if (u->term.value)
        ++e->uses[u->term.value - 1];
    for (uint32_t i = u->count; i--;) {
        const c64_ir_op *p = &u->ops[i];
        if (p->dst && !e->uses[p->dst - 1] && p->tag != C64_IR_LOAD) {
            e->omit[p->dst - 1] = true;
            continue;
        }
        if (e->dead_flags[i] || e->dead_write[i])
            continue;
        if (e->ccmp_flag[i] > 0) {
            const c64_ir_op *fp1 = &u->ops[e->ccmp_flag[i] - 1];
            const c64_ir_op *cc = &u->ops[e->side_flag[i] - 1];
            ++e->uses[fp1->a - 1];
            if (fp1->b)
                ++e->uses[fp1->b - 1];
            if (fp1->c && ((!fp1->mode && cc->condition <= C64_NE) || cc->condition == C64_MI ||
                           cc->condition == C64_PL))
                ++e->uses[fp1->c - 1];
        }
        if (e->side_flag[i] > 0) {
            const c64_ir_op *fp = &u->ops[e->side_flag[i] - 1];
            ++e->uses[fp->a - 1];
            if (fp->b)
                ++e->uses[fp->b - 1];
            if (fp->c && ((!fp->mode && p->condition <= C64_NE) || p->condition == C64_MI ||
                          p->condition == C64_PL))
                ++e->uses[fp->c - 1];
            if (p->tag == C64_IR_SIDE_EXIT)
                continue;
        }
        c64_value a = p->a, b = p->b;
        if (e->patterns[i].valid) {
            a = e->patterns[i].a;
            b = e->patterns[i].b;
        }
        if (e->address_base[i])
            a = e->address_base[i];
        if (a)
            ++e->uses[a - 1];
        if (b)
            ++e->uses[b - 1];
        if (p->c) {
            bool sign = u->term.tag == C64_CONDITIONAL &&
                        (u->term.condition == C64_MI || u->term.condition == C64_PL);
            const c64_ir_op *result = &u->ops[u->definitions[p->c - 1]];
            if (e->fused && e->flag_op == i && !sign && p->mode && result->tag == C64_IR_SUB &&
                !e->uses[p->c - 1] && result->a == p->a && result->b == p->b) {
                /* Earlier uses still need the SSA result, so only defer a
                   definition immediately preceding this flags operation. */
                e->lazy_result = u->definitions[p->c - 1] + 1 == i;
            }
            bool deferred_sub = e->flag_mode[i] == 1 && p->tag == C64_IR_FLAGS && p->mode;
            if (!(e->fused && e->flag_op == i && e->lazy_result) && !deferred_sub)
                ++e->uses[p->c - 1];
        }
    }
    if (e->chain) {
        /* Last uses belong to selected operands. Eliminated views and folded
           address calculations have no machine lifetime. */
        for (uint32_t v = 0; v < u->values; ++v)
            e->last[v] = u->definitions[v];
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i] || e->dead_write[i])
                continue;
            if (e->ccmp_flag[i] > 0) {
                const c64_ir_op *fp1 = &u->ops[e->ccmp_flag[i] - 1];
                const c64_ir_op *cc = &u->ops[e->side_flag[i] - 1];
                e->last[fp1->a - 1] = i;
                if (fp1->b)
                    e->last[fp1->b - 1] = i;
                if (fp1->c && ((!fp1->mode && cc->condition <= C64_NE) || cc->condition == C64_MI ||
                               cc->condition == C64_PL))
                    e->last[fp1->c - 1] = i;
            }
            if (e->side_flag[i] > 0) {
                const c64_ir_op *fp = &u->ops[e->side_flag[i] - 1];
                e->last[fp->a - 1] = i;
                if (fp->b)
                    e->last[fp->b - 1] = i;
                if (fp->c && ((!fp->mode && p->condition <= C64_NE) || p->condition == C64_MI ||
                              p->condition == C64_PL))
                    e->last[fp->c - 1] = i;
                if (p->tag == C64_IR_SIDE_EXIT)
                    continue;
            }
            c64_value a = e->patterns[i].valid ? e->patterns[i].a : p->a;
            c64_value b = e->patterns[i].valid ? e->patterns[i].b : p->b;
            if (e->address_base[i])
                a = e->address_base[i];
            if (a)
                e->last[a - 1] = i;
            if (b)
                e->last[b - 1] = i;
            bool deferred_sub = e->flag_mode[i] == 1 && p->tag == C64_IR_FLAGS && p->mode;
            if (p->c && !(e->fused && i == e->flag_op && e->lazy_result) && !deferred_sub)
                e->last[p->c - 1] = i;
        }
        if (u->term.value)
            e->last[u->term.value - 1] = u->count;
        if (e->fused && (e->edge_flags || u->term.tag == C64_CONDITIONAL)) {
            const c64_ir_op *p = &u->ops[e->flag_op];
            e->last[p->a - 1] = u->count;
            if (p->b)
                e->last[p->b - 1] = u->count;
            if (p->c && !e->lazy_result)
                e->last[p->c - 1] = u->count;
        }
        for (uint32_t found = 0; found < u->count; ++found) {
            if (e->flag_mode[found] != 2)
                continue;
            const c64_ir_op *fp = &u->ops[found];
            uint32_t last_mem = found;
            for (uint32_t j = found + 1; j < u->count; ++j) {
                c64_ir_tag tag = u->ops[j].tag;
                if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS || tag == C64_IR_COND_FLAGS)
                    break;
                if (tag == C64_IR_LOAD || tag == C64_IR_STORE)
                    last_mem = j;
            }
            if (last_mem > found) {
                if (e->last[fp->a - 1] < last_mem)
                    e->last[fp->a - 1] = last_mem;
                if (fp->b && e->last[fp->b - 1] < last_mem)
                    e->last[fp->b - 1] = last_mem;
            }
        }
        rv_coalesce(e, u);
    }
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_value v = u->ops[i].dst;
        if (!v || e->omit[v - 1] ||
            (e->chain && (e->locations[v - 1] || u->ops[i].tag == C64_IR_CONST)))
            continue;
        unsigned slot = 0;
        while (slot < limit &&
               (until[slot] > i || (slot < size && !scratch_fits(e, u, pool[slot], i, v))))
            ++slot;
        if (slot == limit) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        /* The defining instruction consumes its inputs before writing rd.
           Non-chain helpers and multi-input expansions use separate scratches. */
        until[slot] = e->last[v - 1];
        if (slot < size) {
            e->locations[v - 1] = (int)pool[slot];
            if (slot >= e->registers)
                e->registers = slot + 1;
        } else {
            unsigned spill = slot - size + 1;
            e->locations[v - 1] = -(int)spill;
            if (spill > e->spills)
                e->spills = spill;
        }
    }
    /* An idle argument register can hold the generation table across a loop.
       Its address stays valid for the entire native call, including slow accesses. */
    if (e->chain && rv_has(e, C64_DIRECT_VA) &&
        !((rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact) &&
        !u->vector_prefix && e->registers < size &&
        pool[e->registers] >= R_A5 && pool[e->registers] <= R_A7) {
        c64_guest_pc successors[2];
        size_t n = c64_ir_successors(&u->term, successors);
        unsigned stores = 0;
        for (uint32_t i = 0; i < u->count; ++i)
            stores += u->ops[i].tag == C64_IR_STORE;
        if (stores > 1 || (stores && ((n && successors[0].value == u->entry.value) ||
                                      (n == 2 && successors[1].value == u->entry.value))))
            e->generation_reg = pool[e->registers];
    }
    e->frame_bytes = ((4 + e->registers + e->spills) * 8 + 15) & ~15u;
    if ((e->chain && e->spills > 184) || e->frame_bytes > 2032)
        e->status = C64_ERR_CAPACITY;
}
static int spill_offset(const rv_emitter *e, int loc) {
    if (e->chain)
        return (int)offsetof(c64_native_frame, slots) + (-loc - 1) * 8;
    return ((int)e->registers + 3 - loc) * 8;
}
unsigned rv_input(rv_emitter *e, c64_value v, unsigned temp) {
    if (!v)
        return 0;
    int loc = e->locations[v - 1];
    if (loc == 0) {
        uint64_t value = e->unit->ops[e->unit->definitions[v - 1]].imm;
        if (!value)
            return R_ZERO;
        rv_li(e, temp, value);
        return temp;
    }
    if (loc > 0)
        return (unsigned)loc;
    if (e->chain && -loc <= RV_FLOAT_SCRATCH)
        rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, temp, rv_float_scratch((unsigned)(-loc - 1)), 0));
    else
        rv_put(e, rv_i(RV_LOAD, temp, 3, e->chain ? R_FRAME : R_SP, spill_offset(e, loc)));
    return temp;
}
void rv_output(rv_emitter *e, c64_value v, unsigned src) {
    int loc = e->locations[v - 1];
    if (loc > 0)
        rv_move(e, (unsigned)loc, src);
    else if (e->chain && loc < 0 && -loc <= RV_FLOAT_SCRATCH)
        rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, rv_float_scratch((unsigned)(-loc - 1)), src, 0));
    else
        rv_put(e, rv_s(RV_STORE, 3, e->chain ? R_FRAME : R_SP, src, spill_offset(e, loc)));
}
