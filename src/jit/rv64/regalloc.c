#include "jit/rv64/rv64.h"
#include <string.h>

/* The short-lived integer scratch registers are available between clobbers.
   Always leave the full helper ABI and terminal recovery operands intact. */
static bool scratch_fits(const rv_emitter *e, const c64_ir *u, unsigned reg, uint32_t def,
                         c64_value v) {
    if (!e->chain || (reg >= R_A5 && reg <= R_A7) || reg == R_T3)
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
        if (memory) {
            if (!direct)
                return false;
            if (reg == R_A4) {
                bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) &&
                                !e->art->key.exact;
                if (u->vector_prefix || rv_has(e, C64_BIASED) || !e->guarded[i] ||
                    (p->alignment > 1 && !e->aligned[i]) ||
                    (p->tag == C64_IR_STORE && !skip_gen))
                    return false;
            }
        }
        bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
        bool side_clobber = p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i];
        bool flag_clobber = p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred;
        bool sel_clobber = p->tag == C64_IR_SELECT && (reg == R_A1 || e->side_flag[i] <= 0);
        if (argument && (sel_clobber || flag_clobber || side_clobber))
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
    bool skip_gen =
        (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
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
    if (!skip_gen) {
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
        /* In skip_gen mode scalar stores never need page-crossing checks, so only
           hoist explicit alignment requirements (p->alignment > 1). */
        bool hoist_sp = !skip_gen && g == 31 && (self || sp_stores >= 2);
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

static bool cmn_const_signed(const c64_ir *u, const c64_ir_op *fp, c64_condition cond) {
    if ((fp->tag != C64_IR_FLAGS && fp->tag != C64_IR_COND_FLAGS) || fp->mode || !fp->b)
        return false;
    if (cond < C64_GE || cond > C64_LE)
        return false;
    const c64_ir_op *rb = &u->ops[u->definitions[fp->b - 1]];
    if (rb->tag != C64_IR_CONST)
        return false;
    uint64_t val = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
    uint64_t msb = fp->type == C64_I32 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
    return val != msb;
}

static bool side_cond_fuses(const c64_ir *u, const c64_ir_op *fp, c64_condition cond) {
    bool sign = cond == C64_MI || cond == C64_PL;
    bool order = cond == C64_CS || cond == C64_CC || (cond >= C64_HI && cond <= C64_LE);
    bool sub = (fp->tag == C64_IR_FLAGS || fp->tag == C64_IR_COND_FLAGS) && fp->mode;
    return cond <= C64_NE || sign || (sub && order) || cmn_const_signed(u, fp, cond);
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
        if (rv_skip_budget(e)) {
            bool free = true;
            for (unsigned g = 0; g < 32; ++g)
                free &= e->art->host[g] != R_T3;
            if (free)
                pool[size++] = R_T3;
        }
        loop_alignment(e, u);
        if (!u->vector_prefix && rv_has(e, C64_GUARD)) {
            c64_guest_pc gt[2];
            size_t gn = c64_ir_successors(&u->term, gt);
            bool gself = false;
            for (size_t s = 0; s < gn; ++s)
                gself |= gt[s].value == u->entry.value;
            bool defer_post_side = !gself && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) &&
                                   !e->art->key.exact;
            bool past_side = false;
            uint32_t pre_side_ptrs = 0;
            for (uint32_t i = 0; i < u->count; ++i) {
                const c64_ir_op *p = &u->ops[i];
                if (p->tag == C64_IR_SIDE_EXIT) {
                    bool is_int = false;
                    for (uint32_t o = 0; o < u->instructions; ++o)
                        if (u->origins[o].pc.value == p->imm) {
                            is_int = true;
                            break;
                        }
                    if (!is_int)
                        past_side = true;
                    continue;
                }
                c64_pointer_proof proof;
                if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) ||
                    !c64_ir_pointer_proof(u, p, rv_has(e, C64_INDEX_GUARD), &proof))
                    continue;
                if (defer_post_side && past_side && !proof.constant && !proof.indexed &&
                    p->origin > 0) {
                    unsigned bg = u->ops[u->definitions[proof.base - 1]].reg;
                    if (!(pre_side_ptrs & (UINT32_C(1) << bg)) &&
                        !(e->aligned_bases & (UINT32_C(1) << bg)) &&
                        (!pre_side_ptrs || !e->art->host[bg]))
                        continue;
                }
                e->guarded[i] = true;
                if (!past_side) {
                    if (!proof.constant)
                        pre_side_ptrs |= UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg;
                    if (proof.index)
                        pre_side_ptrs |= UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg;
                }
            }
        }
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
                    u->term.tag == C64_CONDITIONAL &&
                    (u->term.condition <= C64_NE || sign ||
                     (p->tag == C64_IR_FLAGS && p->mode && order) ||
                     cmn_const_signed(u, p, u->term.condition));
                if (direct || compare) {
                    e->fused = true;
                    e->flag_op = i;
                    bool candidate = rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) &&
                        !e->art->key.exact && !e->displaced &&
                        (rv_has(e, C64_ZBA) || e->word_mask) &&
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
                    if (side_cond_fuses(u, fp, q->condition)) {
                        consumers[count++] = j;
                        killed = true;
                    } else {
                        read = true;
                    }
                } else if (q->tag == C64_IR_SELECT) {
                    if (side_cond_fuses(u, fp, q->condition))
                        consumers[count++] = j;
                    else
                        read = true;
                } else if (q->tag == C64_IR_SIDE_EXIT) {
                    if (!q->mode) {
                        if (side_cond_fuses(u, fp, q->condition))
                            consumers[count++] = j;
                        else
                            read = true;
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
                bool any_side_dead = false;
                if (!killed && !saw_effect && !e->fused && rv_has(e, C64_DEAD_SIDE_MASK)) {
                    unsigned ext_idx = 0;
                    for (uint32_t j = 0; j < u->count; ++j) {
                        if (u->ops[j].tag != C64_IR_SIDE_EXIT)
                            continue;
                        bool is_ext = true;
                        for (uint32_t o = 0; o < u->instructions; ++o)
                            if (u->origins[o].pc.value == u->ops[j].imm) {
                                is_ext = false;
                                break;
                            }
                        unsigned my_ext = is_ext ? ext_idx++ : 16u;
                        bool is_consumer = false;
                        for (uint32_t c = 0; c < count; ++c)
                            if (consumers[c] == j) {
                                is_consumer = true;
                                break;
                            }
                        if (is_consumer &&
                            (is_ext ? (my_ext < 10 &&
                                       (e->art->key.flags &
                                        (UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + my_ext))) != 0)
                                    : rv_has(e, C64_DEAD_INT_SIDES))) {
                            any_side_dead = true;
                            break;
                        }
                    }
                }
                if (killed && !saw_effect) {
                    e->flag_mode[found] = 2;
                    e->dead_flags[found] = true;
                } else if (!killed && !saw_effect && !e->fused &&
                           rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
                           !e->displaced && (rv_has(e, C64_ZBA) || e->word_mask) &&
                           (rv_has(e, C64_DEAD_TAKEN) || rv_has(e, C64_DEAD_NEXT) ||
                            any_side_dead) &&
                           (u->term.tag == C64_DIRECT || u->term.tag == C64_FALLTHROUGH ||
                            u->term.tag == C64_COMPARE_ZERO ||
                            (u->term.tag == C64_INDIRECT && any_side_dead)) &&
                           u->entry.value != u->term.target.value &&
                           u->entry.value != u->term.next.value &&
                           u->origins[u->instructions - 1].opcode != C64_OP_BL &&
                           u->origins[u->instructions - 1].opcode != C64_OP_BLR) {
                    e->fused = true;
                    e->flag_op = found;
                    e->edge_flags = true;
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
                               !saw_effect && side_cond_fuses(u, cc, q->condition)) {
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
                if (!killed && u->term.tag == C64_CONDITIONAL) {
                    if (exit_op == UINT32_MAX && !read && !saw_effect && !e->fused &&
                        e->flag_mode[e->side_flag[k] - 1] == 2 &&
                        side_cond_fuses(u, cc, u->term.condition) &&
                        side_total + 3 <= C64_LINKS) {
                        bool self = (rv_has(e, C64_OPEN_BUDGET) || !e->art->key.exact) &&
                                    (u->entry.value == u->term.target.value ||
                                     u->entry.value == u->term.next.value);
                        bool fb_taken = c64_condition_holds(u->term.condition,
                                                            (uint32_t)cc->fallback << 28);
                        if (!self || (rv_has(e, C64_OPEN_BUDGET) && !fb_taken)) {
                            e->fused = true;
                            e->flag_op = k;
                            e->term_ccmp = true;
                            continue;
                        }
                    }
                    read = true;
                }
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
        } else if (e->chain && rv_has(e, C64_ZICOND) && p->tag == C64_IR_SELECT &&
                   p->mode == C64_SELECT && p->type == C64_I64 && p->a && p->b) {
            for (unsigned side = 0; side < 2; ++side) {
                c64_value cand = side ? p->a : p->b;
                c64_value base_v = side ? p->b : p->a;
                if (e->uses[cand - 1] != 0)
                    continue;
                const c64_ir_op *q = &u->ops[u->definitions[cand - 1]];
                if (q->type != C64_I64 || !q->a || !q->b)
                    continue;
                uint8_t sfop = q->tag == C64_IR_ADD   ? RV_SF_ADD
                               : q->tag == C64_IR_SUB ? RV_SF_SUB
                               : q->tag == C64_IR_OR  ? RV_SF_OR
                               : q->tag == C64_IR_XOR ? RV_SF_XOR
                                                      : 0;
                if (!sfop)
                    continue;
                c64_value delta = 0;
                if (q->a == base_v)
                    delta = q->b;
                else if (sfop != RV_SF_SUB && q->b == base_v)
                    delta = q->a;
                if (!delta)
                    continue;
                e->sel_fold[i] = (struct rv_sel_fold){
                    .base = base_v, .delta = delta, .op = sfop, .invert = (uint8_t)side};
                a = base_v;
                b = delta;
                break;
            }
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
        /* Omit single-use single-bit AND masks feeding TBZ/TBNZ branches so
           tail.c can lower them directly to 1-2 insn bit-test branches. */
        if (u->term.tag == C64_COMPARE_ZERO && u->term.value && e->uses[u->term.value - 1] == 1) {
            const c64_ir_op *d = &u->ops[u->definitions[u->term.value - 1]];
            if (d->tag == C64_IR_AND && d->b) {
                const c64_ir_op *kb = &u->ops[u->definitions[d->b - 1]];
                if (kb->tag == C64_IR_CONST && kb->imm && !(kb->imm & (kb->imm - 1)))
                    e->omit[u->term.value - 1] = true;
            }
        }
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if (p->tag == C64_IR_SIDE_EXIT && p->mode && p->a && e->uses[p->a - 1] == 1) {
                const c64_ir_op *d = &u->ops[u->definitions[p->a - 1]];
                if (d->tag == C64_IR_AND && d->b) {
                    const c64_ir_op *kb = &u->ops[u->definitions[d->b - 1]];
                    if (kb->tag == C64_IR_CONST && kb->imm && !(kb->imm & (kb->imm - 1)))
                        e->omit[p->a - 1] = true;
                }
            }
        }
        /* Last uses belong to selected operands. Eliminated views and folded
           address calculations have no machine lifetime. */
        for (uint32_t v = 0; v < u->values; ++v)
            e->last[v] = u->definitions[v];
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i] || e->dead_write[i])
                continue;
            if (p->tag == C64_IR_SIDE_EXIT && p->mode && p->a && e->omit[p->a - 1]) {
                const c64_ir_op *d = &u->ops[u->definitions[p->a - 1]];
                e->last[d->a - 1] = i;
                continue;
            }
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
            c64_value a = e->patterns[i].valid  ? e->patterns[i].a
                          : e->sel_fold[i].op   ? e->sel_fold[i].base
                                                : p->a;
            c64_value b = e->patterns[i].valid  ? e->patterns[i].b
                          : e->sel_fold[i].op   ? e->sel_fold[i].delta
                                                : p->b;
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
        if (u->term.value) {
            if (u->term.tag == C64_COMPARE_ZERO && e->omit[u->term.value - 1]) {
                const c64_ir_op *d = &u->ops[u->definitions[u->term.value - 1]];
                e->last[d->a - 1] = u->count;
            } else {
                e->last[u->term.value - 1] = u->count;
            }
        }
        if (e->fused && (e->edge_flags || u->term.tag == C64_CONDITIONAL)) {
            const c64_ir_op *p = &u->ops[e->flag_op];
            bool need_ab = true;
            if (u->term.tag == C64_CONDITIONAL && p->c && !e->lazy_result && !e->omit[p->c - 1] &&
                (u->term.condition <= C64_NE || u->term.condition == C64_MI ||
                 u->term.condition == C64_PL)) {
                bool no_fault_after = true;
                for (uint32_t j = e->flag_op + 1; j < u->count; ++j)
                    if (u->ops[j].tag == C64_IR_LOAD || u->ops[j].tag == C64_IR_STORE ||
                        u->ops[j].tag == C64_IR_SIDE_EXIT) {
                        no_fault_after = false;
                        break;
                    }
                if (u->vector_prefix)
                    for (uint32_t o = p->origin + 1; o < u->instructions; ++o)
                        if (u->origins[o].opcode == C64_OP_SIMD) {
                            no_fault_after = false;
                            break;
                        }
                bool self_dead = false;
                if (rv_has(e, C64_OPEN_BUDGET) &&
                    (u->entry.value == u->term.target.value || u->entry.value == u->term.next.value)) {
                    bool taken = u->entry.value == u->term.target.value;
                    bool killed = c64_ir_flags_killed_mem(u, !e->art->key.exact);
                    if (killed && u->vector_prefix)
                        for (uint32_t o = 0; o < p->origin; ++o)
                            if (u->origins[o].opcode == C64_OP_SIMD) {
                                killed = false;
                                break;
                            }
                    self_dead = killed && rv_has(e, taken ? C64_DEAD_NEXT : C64_DEAD_TAKEN);
                }
                bool both_dead =
                    e->edge_flags && rv_has(e, C64_DEAD_TAKEN) && rv_has(e, C64_DEAD_NEXT);
                if (no_fault_after && (both_dead || self_dead))
                    need_ab = false;
            }
            if (need_ab) {
                e->last[p->a - 1] = u->count;
                if (p->b)
                    e->last[p->b - 1] = u->count;
            }
            if (p->c && !e->lazy_result)
                e->last[p->c - 1] = u->count;
            if (e->term_ccmp && e->side_flag[e->flag_op] > 0) {
                const c64_ir_op *fp1 = &u->ops[e->side_flag[e->flag_op] - 1];
                e->last[fp1->a - 1] = u->count;
                if (fp1->b)
                    e->last[fp1->b - 1] = u->count;
                if (fp1->c && ((!fp1->mode && p->condition <= C64_NE) || p->condition == C64_MI ||
                               p->condition == C64_PL))
                    e->last[fp1->c - 1] = u->count;
            }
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
                if (tag == C64_IR_LOAD || tag == C64_IR_STORE || tag == C64_IR_SIDE_EXIT)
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
    c64_value owner[RV_LOCAL_REGS] = {0};
    bool no_evict[RV_LOCAL_REGS] = {0};
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_value v = u->ops[i].dst;
        if (!v || e->omit[v - 1] ||
            (e->chain && (e->locations[v - 1] || u->ops[i].tag == C64_IR_CONST)))
            continue;
        bool noop_ext =
            e->chain && u->ops[i].tag == C64_IR_EXTEND && u->ops[i].bits == 32 &&
            ((!u->ops[i].mode &&
              (e->low_only[v - 1] ||
               (!e->low_only[u->ops[i].a - 1] && e->upper[u->ops[i].a - 1] == C64_UPPER_ZERO))) ||
             (u->ops[i].mode && rv_is_sign32(e, u->ops[i].a)));
        if (noop_ext) {
            c64_value src = u->ops[i].a;
            int sloc = e->locations[src - 1];
            uint32_t vend = e->last[v - 1];
            if (sloc > 0) {
                unsigned sidx = size;
                for (unsigned s = 0; s < size; ++s)
                    if (pool[s] == (unsigned)sloc) {
                        sidx = s;
                        break;
                    }
                if (sidx < size) {
                    if (owner[sidx] == src && scratch_fits(e, u, (unsigned)sloc, i, v)) {
                        e->locations[v - 1] = sloc;
                        if (until[sidx] < vend)
                            until[sidx] = vend;
                        no_evict[sidx] = true;
                        continue;
                    }
                } else {
                    /* Pinned guest register: safe to alias if that guest reg is not
                       overwritten before vend. */
                    unsigned g = 32;
                    for (unsigned k = 0; k < 32; ++k)
                        if (e->art->host[k] == (unsigned)sloc) {
                            g = k;
                            break;
                        }
                    if (g < 32) {
                        bool clob = false;
                        for (uint32_t j = i + 1; j < u->count && j <= vend; ++j)
                            if (u->ops[j].tag == C64_IR_WRITE && !e->dead_write[j] &&
                                u->ops[j].reg == g) {
                                clob = true;
                                break;
                            }
                        if (!clob && u->vector_prefix) {
                            uint32_t to = vend < u->count ? u->ops[vend].origin : u->instructions - 1;
                            for (uint32_t o = u->ops[i].origin + 1; o <= to; ++o) {
                                c64_helper h;
                                if (u->origins[o].opcode == C64_OP_SIMD &&
                                    (!c64_helper_classify(u->origins[o].word, &h) ||
                                     (h.effects.write_gpr & (UINT32_C(1) << g)))) {
                                    clob = true;
                                    break;
                                }
                            }
                        }
                        if (!clob) {
                            e->locations[v - 1] = sloc;
                            continue;
                        }
                    }
                }
            }
        }
        unsigned slot = 0;
        while (slot < limit &&
               (until[slot] > i || (slot < size && !scratch_fits(e, u, pool[slot], i, v))))
            ++slot;
        if (slot >= size && e->chain) {
            /* Furthest-end + use-count eviction into FP scratch: evict a long-lived
               or lower-use resident into f0..f20 so short-lived temporaries stay in
               integer registers instead of emitting back-to-back fmv.d.x/fmv.x.d. */
            unsigned best = size;
            unsigned best_uses = e->uses[v - 1];
            uint32_t best_end = 0;
            uint32_t v_end = e->last[v - 1];
            unsigned v_uses = e->uses[v - 1];
            for (unsigned s = 0; s < size; ++s) {
                c64_value cand = owner[s];
                if (!cand || no_evict[s] || until[s] <= i || !scratch_fits(e, u, pool[s], i, v))
                    continue;
                unsigned cu = e->uses[cand - 1];
                uint32_t ce = e->last[cand - 1];
                bool fewer_uses = cu < v_uses;
                bool much_longer =
                    ce > v_end + 4 &&
                    (cu <= v_uses + 1 ||
                     (v_uses == 1 && cu <= 3 && v_end <= i + 3 && ce > v_end + 12) ||
                     (v_end <= i + 8 && ce > v_end + 24));
                if (!fewer_uses && !much_longer)
                    continue;
                uint32_t cdef = u->definitions[cand - 1];
                bool is_flag_c = false;
                for (uint32_t k = cdef + 1; k <= ce && k < u->count; ++k)
                    if (u->ops[k].c == cand) {
                        is_flag_c = true;
                        break;
                    }
                if (is_flag_c)
                    continue;
                if (best == size || ce > best_end || (ce == best_end && cu < best_uses)) {
                    best = s;
                    best_uses = cu;
                    best_end = ce;
                }
            }
            if (best < size) {
                c64_value victim = owner[best];
                uint32_t vdef = u->definitions[victim - 1];
                uint32_t vend = e->last[victim - 1];
                unsigned sp_limit = size + RV_FLOAT_SCRATCH;
                if (sp_limit > limit)
                    sp_limit = limit;
                unsigned sp = size;
                while (sp < sp_limit && until[sp] > vdef)
                    ++sp;
                if (sp < sp_limit) {
                    unsigned spill = sp - size + 1;
                    until[sp] = vend;
                    e->locations[victim - 1] = -(int)spill;
                    if (spill > e->spills)
                        e->spills = spill;
                    slot = best;
                }
            }
        }
        if (slot >= size && e->chain && e->last[v - 1] < u->count) {
            /* 1-step R_A0 pass-through: if v is consumed immediately by the very
               next emitted op (and nowhere else), keep it in R_A0 instead of
               emitting a back-to-back fmv.d.x / fmv.x.d pair. */
            uint32_t nxt = i + 1;
            while (nxt < u->count) {
                const c64_ir_op *q = &u->ops[nxt];
                if (e->dead_write[nxt] || e->dead_flags[nxt] || (q->dst && e->omit[q->dst - 1]) ||
                    (q->tag == C64_IR_CONST && !e->locations[q->dst - 1]) ||
                    (q->tag == C64_IR_IMPORT && e->art->host[q->reg] &&
                     e->locations[q->dst - 1] == (int)e->art->host[q->reg]) ||
                    (e->fused && nxt == e->flag_op &&
                     (e->edge_flags || u->term.tag == C64_CONDITIONAL)) ||
                    e->flag_mode[nxt] == 2) {
                    ++nxt;
                    continue;
                }
                break;
            }
            if (nxt == e->last[v - 1]) {
                bool simd_between = false;
                if (u->vector_prefix)
                    for (uint32_t o = u->ops[i].origin + 1; o <= u->ops[nxt].origin; ++o)
                        if (u->origins[o].opcode == C64_OP_SIMD) {
                            simd_between = true;
                            break;
                        }
                const c64_ir_op *q = &u->ops[nxt];
                bool a0_safe =
                    !simd_between &&
                    (q->tag == C64_IR_WRITE ||
                     (q->tag >= C64_IR_ADD && q->tag <= C64_IR_XOR) ||
                     (q->tag >= C64_IR_LSL && q->tag <= C64_IR_ASR) ||
                     (q->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) ||
                     q->tag == C64_IR_EXTEND ||
                     (q->tag == C64_IR_LOAD && rv_has(e, C64_DIRECT_VA) && !u->vector_prefix &&
                      !e->art->key.exact && e->guarded[nxt] && !e->displacement[nxt]));
                if (a0_safe) {
                    e->locations[v - 1] = R_A0;
                    continue;
                }
            }
        }
        if (slot == limit) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        /* The defining instruction consumes its inputs before writing rd.
           Non-chain helpers and multi-input expansions use separate scratches. */
        until[slot] = e->last[v - 1];
        if (slot < size) {
            owner[slot] = v;
            no_evict[slot] = false;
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
    if ((e->chain && e->spills > 184) || e->frame_bytes > 2032 ||
        (e->chain && u->instructions > 96 && e->spills > RV_FLOAT_SCRATCH))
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
    if (e->chain && e->a0_val == v)
        return R_A0;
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
