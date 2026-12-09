#include "jit/rv64/rv64.h"

typedef struct {
    uint32_t edge[8];
    unsigned count;
} misses;
static void reject(rv_emitter *e, misses *m, unsigned f, unsigned a, unsigned b) {
    m->edge[m->count++] = rv_edge(e, rv_b(f, a, b, 0));
}
static void bind_misses(rv_emitter *e, const misses *m) {
    for (unsigned i = 0; i < m->count; ++i)
        rv_bind(e, m->edge[i], rv_offset(e));
}
static void leave(rv_emitter *e, unsigned kind, bool known, uint64_t pc) {
    rv_capsule_transfer(e, false);
    if (known)
        rv_li(e, R_A1, pc);
    rv_li(e, R_A2, e->unit->entry.value);
    rv_li(e, R_A0, kind | (uint64_t)e->unit->instructions << 8);
    rv_chain_return(e);
}

/* t1 retains the validated cell, t2 its trusted RX entry. The table belongs
   to this engine/profile. Mapping changes clear it before re-entering RX. */
static c64_direct_link *lookup(rv_emitter *e, misses *m, bool known, uint64_t pc) {
    if (known) {
        if (e->art->link_count == C64_LINKS) {
            e->status = C64_ERR_CAPACITY;
            return nullptr;
        }
        unsigned index = e->art->link_count++;
        c64_direct_link *l = &e->art->links[index];
        *l = (c64_direct_link){.target = {pc}, .address = rv_offset(e)};
        e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
        e->edge_path[index].admit = e->art->reloc_count;
        reject(e, m, 4, R_T0, 0);
        e->edge_path[index].ready = rv_offset(e);
        return l;
    }
    rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
    rv_shift_i(e, R_T2, R_A1, RV_CHAIN_BITS, C64_SHIFT_LSR);
    rv_alu(e, R_T2, 4, R_T2, R_A1, 0);
    rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_BITS - 2, C64_SHIFT_LSL);
    rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_BITS, C64_SHIFT_LSR);
    rv_shift_i(e, R_T2, R_T2, 5, C64_SHIFT_LSL);
    rv_alu(e, R_T1, 0, R_T1, R_T2, 0);
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, pc)));
    reject(e, m, 1, R_T0, R_A1);
    rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
    reject(e, m, 0, R_T2, 0);
    if (!rv_has(e, C64_OPEN_BUDGET)) {
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, count)));
        reject(e, m, 6, R_T3, R_T0);
    }
    /* The owner validated each populated cell's source page in this mapping
       and code epoch. Both memory tiers stop the native chain on an executable
       write. The next entry validates the new epoch before another edge runs. */
    return nullptr;
}
static void edge(rv_emitter *e, unsigned kind, bool known, uint64_t pc, bool call) {
    const c64_ir *u = e->unit;
    misses miss = {0};
    unsigned effects = c64_opcode_metadata(u->origins[u->instructions - 1].opcode)->effects;
    if ((effects & C64_EFFECT_WRITE) &&
        !(e->cold_count && e->cold[e->cold_count - 1].commit && rv_has(e, C64_DIRECT_VA))) {
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, stop)));
        reject(e, &miss, 1, R_T0, 0);
    }
    if (known && pc == u->entry.value && !call) {
        if (!rv_has(e, C64_OPEN_BUDGET)) {
            rv_addi(e, R_T0, R_T3, -(int)u->instructions);
            reject(e, &miss, 4, R_T0, 0);
        }
        rv_count(e, offsetof(c64_native_frame, chain_hits));
        rv_bind(e, rv_edge(e, rv_j(0, 0)), e->loop);
    } else if (known && !call &&
               (rv_has(e, C64_OPEN_BUDGET) ||
                (rv_has(e, C64_FAST_STORES) && !e->art->key.exact))) {
        if (e->art->link_count == C64_LINKS) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        unsigned index = e->art->link_count++;
        unsigned hint = pc == u->term.target.value || u->term.tag == C64_FALLTHROUGH ?
                        C64_DEAD_TAKEN : C64_DEAD_NEXT;
        if (e->edge_flags) {
            if (rv_has(e, hint))
                e->art->deferred_edges |= 1u << index;
            else
                rv_defer_flags(e, &u->ops[e->flag_op]);
        }
        rv_capsule_transfer(e, false);
        rv_count(e, offsetof(c64_native_frame, chain_hits));
        if (!rv_has(e, C64_OPEN_BUDGET)) {
            rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
            e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->edge_path[index].has_budget_miss = true;
        }
        c64_direct_link *l = &e->art->links[index];
        *l = (c64_direct_link){.target = {pc}, .address = rv_offset(e), .jump = rv_offset(e)};
        if (!e->art->key.exact && !(e->art->deferred_edges & (1u << index))) {
            /* An unresolved edge reads its mutable target directly. The
               publisher can still replace the first word with a same-slab JAL. */
            rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
            rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
            rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
        } else
            e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
        e->edge_path[index].kind = kind;
        e->edge_path[index].local = u->instructions;
    } else {
        c64_direct_link *link = lookup(e, &miss, known, pc);
        rv_capsule_transfer(e, false);
        rv_count(e, offsetof(c64_native_frame, chain_hits));
        if (call) {
            uint32_t push = rv_offset(e);
            rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, floor)));
            rv_addi(e, R_T0, R_SP, -16);
            uint32_t full = rv_edge(e, rv_b(6, R_T0, R_T1, 0));
            rv_move(e, R_SP, R_T0);
            rv_put(e, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
            if (link)
                link->jump = rv_offset(e);
            rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T2, 0));
            /* RET delivers the actual guest target in a1 and the originating
               block and exit token in a2/a0. These survive all miss checks. */
            rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
            rv_addi(e, R_SP, R_SP, 16);
            uint64_t expected = u->term.next.value;
            rv_li(e, R_T1, expected);
            uint32_t mismatch = rv_edge(e, rv_b(1, R_A1, R_T1, 0));
            rv_count(e, offsetof(c64_native_frame, ras_hits));
            misses ret = {0};
            if (rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact) {
                if (e->art->link_count == C64_LINKS) {
                    e->status = C64_ERR_CAPACITY;
                    return;
                }
                unsigned index = e->art->link_count++;
                rv_count(e, offsetof(c64_native_frame, chain_hits));
                if (!rv_has(e, C64_OPEN_BUDGET)) {
                    rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
                    ret.edge[ret.count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
                }
                c64_direct_link *l = &e->art->links[index];
                *l = (c64_direct_link){.target = {expected},
                                       .address = rv_offset(e),
                                       .jump = rv_offset(e)};
                rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
                rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
                rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
                e->edge_path[index].kind = C64_EXIT_BRANCH;
                e->edge_path[index].local = u->instructions;
            } else {
                c64_direct_link *ret_link = lookup(e, &ret, true, expected);
                rv_count(e, offsetof(c64_native_frame, chain_hits));
                if (ret_link)
                    ret_link->jump = rv_offset(e);
                rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
            }
            rv_bind(e, mismatch, rv_offset(e));
            rv_count(e, offsetof(c64_native_frame, ras_mismatches));
            rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
            rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
            if (ret.count) {
                bind_misses(e, &ret);
                rv_count(e, offsetof(c64_native_frame, chain_misses));
                rv_chain_return(e);
            }
            rv_bind(e, full, rv_offset(e));
            rv_count(e, offsetof(c64_native_frame, ras_overflows));
            /* Discard outstanding predictions, retaining the architectural LR. */
            rv_put(e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
            rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
            rv_bind(e, rv_edge(e, rv_j(0, 0)), push);
        }
        if (!call && link)
            link->jump = rv_offset(e);
        rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
    }
    if (!miss.count)
        return;
    bind_misses(e, &miss);
    rv_count(e, offsetof(c64_native_frame, chain_misses));
    leave(e, kind, known, pc);
}

static unsigned compare_input(rv_emitter *e, c64_value v, unsigned scratch, bool load) {
    if (load || e->edge_flags)
        return rv_input(e, v, scratch);
    int loc = e->locations[v - 1];
    if (loc > 0)
        return (unsigned)loc;
    return !loc && !e->unit->ops[e->unit->definitions[v - 1]].imm ? 0 : scratch;
}

static unsigned compare_branch(rv_emitter *e, uint32_t flag_op, c64_condition cond, bool load,
                               unsigned *left, unsigned *right) {
    const c64_ir_op *p = &e->unit->ops[flag_op];
    if (cond == C64_MI || cond == C64_PL || ((!p->mode || !p->c) && cond <= C64_NE)) {
        *left = rv_input(e, p->c ? p->c : p->a, R_T0);
        *right = 0;
        if (cond <= C64_NE)
            return cond == C64_EQ ? 0u : 1u;
        if (p->type == C64_I32) {
            rv_extend(e, R_T0, *left, 32, true);
            *left = R_T0;
        }
        return cond == C64_MI ? 4u : 5u;
    }
    unsigned a = compare_input(e, p->a, R_T0, load), b = compare_input(e, p->b, R_T1, load);
    bool sign = cond >= C64_GE;
    if (sign && p->type == C64_I32) {
        if (a) {
            rv_extend(e, R_T0, a, 32, true);
            a = R_T0;
        }
        if (b) {
            rv_extend(e, R_T1, b, 32, true);
            b = R_T1;
        }
    }
    bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
    *left = swap ? b : a;
    *right = swap ? a : b;
    if (cond <= C64_NE)
        return cond == C64_EQ ? 0u : 1u;
    bool less = cond == C64_LT || cond == C64_GT || cond == C64_CC || cond == C64_HI;
    return (sign ? 4u : 6u) + (less ? 0u : 1u);
}

void rv_side_exit(rv_emitter *e, const c64_ir_op *p) {
    if (e->side_count == C64_LINKS) {
        e->status = C64_ERR_CAPACITY;
        return;
    }
    uint32_t op = (uint32_t)(p - e->unit->ops);
    unsigned value, right = 0, f;
    uint32_t flag_op = UINT32_MAX;
    bool defer_in_stub = false;
    if (p->mode) {
        value = rv_input(e, p->a, R_T0);
        f = p->mode == 2 ? 1u : 0u;
    } else if (e->ccmp_flag[op] > 0) {
        uint32_t cmp1 = (uint32_t)(e->ccmp_flag[op] - 1);
        flag_op = (uint32_t)(e->side_flag[op] - 1);
        const c64_ir_op *cc = &e->unit->ops[flag_op];
        bool fb_taken = c64_condition_holds(p->condition, (uint32_t)cc->fallback << 28);
        bool need_ft = e->flag_mode[flag_op] == 1;
        unsigned v1, r1 = 0, f1 = compare_branch(e, cmp1, cc->condition, true, &v1, &r1);
        if (fb_taken) {
            if (e->side_count + 1 >= C64_LINKS) {
                e->status = C64_ERR_CAPACITY;
                return;
            }
            uint32_t fb_br = rv_edge(e, rv_b(f1 ^ 1u, v1, r1, 0));
            f = compare_branch(e, flag_op, p->condition, true, &value, &right);
            uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
            if (need_ft)
                rv_defer_flags(e, cc);
            e->side[e->side_count++] = (struct rv_side_exit){.origin = p->origin,
                                                             .branch = fb_br,
                                                             .flag_op = flag_op,
                                                             .q_dirty = e->q_dirty,
                                                             .target = p->imm,
                                                             .f_dirty = e->f_dirty,
                                                             .f_double = e->f_double,
                                                             .fallback_nzcv = true,
                                                             .flush_fflags = e->fflags_pending ||
                                                                             e->loop_defers_fflags};
            e->side[e->side_count++] = (struct rv_side_exit){.origin = p->origin,
                                                             .branch = branch,
                                                             .flag_op = flag_op,
                                                             .q_dirty = e->q_dirty,
                                                             .target = p->imm,
                                                             .f_dirty = e->f_dirty,
                                                             .f_double = e->f_double,
                                                             .defer_in_stub = true,
                                                             .flush_fflags = e->fflags_pending ||
                                                                             e->loop_defers_fflags};
        } else {
            uint32_t fb_path = rv_edge(e, rv_b(f1 ^ 1u, v1, r1, 0));
            f = compare_branch(e, flag_op, p->condition, true, &value, &right);
            uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
            if (need_ft) {
                rv_defer_flags(e, cc);
                uint32_t done = rv_edge(e, rv_j(0, 0));
                rv_bind(e, fb_path, rv_offset(e));
                rv_li(e, R_A4, (uint64_t)cc->fallback << 28);
                rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
                rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
                rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A4, offsetof(c64_guest_context, nzcv)));
                rv_bind(e, done, rv_offset(e));
            } else {
                rv_bind(e, fb_path, rv_offset(e));
            }
            e->side[e->side_count++] = (struct rv_side_exit){.origin = p->origin,
                                                             .branch = branch,
                                                             .flag_op = flag_op,
                                                             .q_dirty = e->q_dirty,
                                                             .target = p->imm,
                                                             .f_dirty = e->f_dirty,
                                                             .f_double = e->f_double,
                                                             .defer_in_stub = true,
                                                             .flush_fflags = e->fflags_pending ||
                                                                             e->loop_defers_fflags};
        }
        return;
    } else if (e->side_flag[op] > 0) {
        flag_op = (uint32_t)(e->side_flag[op] - 1);
        const c64_ir_op *fp = &e->unit->ops[flag_op];
        if (fp->tag == C64_IR_FLAGS && fp->mode == 1) {
            const c64_ir_op *da = &e->unit->ops[e->unit->definitions[fp->a - 1]];
            const c64_ir_op *db = &e->unit->ops[e->unit->definitions[fp->b - 1]];
            bool known = (da->tag == C64_IR_CONST && db->tag == C64_IR_CONST) || fp->a == fp->b;
            if (known) {
                uint64_t va = da->tag == C64_IR_CONST ? da->imm : 0;
                uint64_t vb = db->tag == C64_IR_CONST ? db->imm : 0;
                uint32_t nzcv = c64_ir_flags(va, vb, va - vb, fp->type, true);
                if (!c64_condition_holds(p->condition, nzcv))
                    return;
            }
        }
        defer_in_stub = e->flag_mode[flag_op] == 2 || (e->fused && flag_op == e->flag_op);
        bool need_load = !(e->flag_mode[flag_op] == 1 && flag_op + 1 == op &&
                           e->unit->ops[flag_op].origin + 1 == p->origin);
        f = compare_branch(e, flag_op, p->condition, need_load, &value, &right);
    } else {
        rv_predicate(e, p->condition);
        value = rv_bool(e);
        f = 1u;
    }
    uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
    e->side[e->side_count++] = (struct rv_side_exit){.origin = p->origin,
                                                     .branch = branch,
                                                     .flag_op = flag_op,
                                                     .q_dirty = e->q_dirty,
                                                     .target = p->imm,
                                                     .f_dirty = e->f_dirty,
                                                     .f_double = e->f_double,
                                                     .defer_in_stub = defer_in_stub,
                                                     .flush_fflags = e->fflags_pending ||
                                                                     e->loop_defers_fflags};
}

void rv_side_stubs(rv_emitter *e) {
    const c64_ir *u = e->unit;
    for (uint32_t s = 0; s < e->side_count; ++s) {
        const struct rv_side_exit *se = &e->side[s];
        if (e->art->link_count == C64_LINKS) {
            e->status = C64_ERR_CAPACITY;
            return;
        }
        rv_bind(e, se->branch, rv_offset(e));
        rv_vector_cold_state(e, se->q_dirty, se->f_dirty, se->f_double, se->flush_fflags);
        if (se->fallback_nzcv) {
            rv_li(e, R_A4, (uint64_t)u->ops[se->flag_op].fallback << 28);
            rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
            rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
            rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A4, offsetof(c64_guest_context, nzcv)));
        } else if (se->defer_in_stub)
            rv_defer_flags(e, &u->ops[se->flag_op]);
        rv_addi(e, R_T3, R_T3, (int)(u->instructions - se->origin - 1));
        rv_capsule_transfer(e, false);
        rv_count(e, offsetof(c64_native_frame, chain_hits));
        unsigned index = e->art->link_count++;
        if (!e->art->key.exact && !rv_has(e, C64_OPEN_BUDGET)) {
            rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
            e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
            e->edge_path[index].has_budget_miss = true;
        }
        c64_direct_link *l = &e->art->links[index];
        *l = (c64_direct_link){.target = {se->target}, .address = rv_offset(e), .jump = rv_offset(e)};
        if (!e->art->key.exact) {
            rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
            rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
            rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
        } else
            e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
        e->edge_path[index].kind = C64_EXIT_BRANCH;
        e->edge_path[index].local = se->origin + 1;
    }
}

void rv_chain_tail(rv_emitter *e, const c64_ir *u) {
    const c64_terminator *t = &u->term;
    c64_opcode op = u->origins[u->instructions - 1].opcode;
    if (t->tag == C64_SYSCALL) {
        leave(e, C64_EXIT_SYSCALL, true, t->next.value);
        return;
    }
    if (t->tag == C64_INDIRECT) {
        rv_move(e, R_A1, rv_input(e, t->value, R_T0));
        if (op == C64_OP_RET) {
            rv_capsule_transfer(e, false);
            rv_li(e, R_A2, u->entry.value);
            rv_li(e, R_A0, C64_EXIT_BRANCH | (uint64_t)u->instructions << 8);
            if (e->art->key.exact) {
                uint32_t start = e->art->word_count;
                rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
                uint32_t pending = rv_edge(e, rv_b(1, R_SP, R_T0, 0));
                rv_count(e, offsetof(c64_native_frame, ras_underflows));
                rv_bind(e, pending, rv_offset(e));
                for (uint32_t i = start; i < e->art->word_count; ++i)
                    e->instrumentation[i] = 1;
            }
            rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0));
        } else
            edge(e, C64_EXIT_BRANCH, false, 0, op == C64_OP_BLR);
        return;
    }
    if (t->tag == C64_CONDITIONAL || t->tag == C64_COMPARE_ZERO) {
        bool self = (rv_has(e, C64_OPEN_BUDGET) || !e->art->key.exact) &&
                    (u->entry.value == t->target.value || u->entry.value == t->next.value);
        if (self)
            rv_count(e, offsetof(c64_native_frame, chain_hits));
        unsigned value, right = 0, f;
        bool defer_after_loop = false;
        if (t->tag == C64_COMPARE_ZERO) {
            value = rv_input(e, t->value, R_T0);
            f = t->nonzero ? 1u : 0u;
        } else if (e->fused) {
            bool killed = c64_ir_flags_killed(u);
            if (killed && u->vector_prefix) {
                for (uint32_t o = 0; o < u->ops[e->flag_op].origin; ++o)
                    if (u->origins[o].opcode == C64_OP_SIMD) {
                        killed = false;
                        break;
                    }
            }
            if (self && (killed || e->loop_flag_sreg)) {
                /* Back-edge re-enters a loop that overwrites NZCV before any
                   observation; defer flags only on the loop-exit path. */
                defer_after_loop = true;
            } else if (!e->edge_flags) {
                rv_defer_flags(e, &u->ops[e->flag_op]);
            }
            f = compare_branch(e, e->flag_op, t->condition, defer_after_loop, &value, &right);
        } else {
            rv_predicate(e, t->condition);
            value = rv_bool(e);
            f = 1;
        }
        if (self) {
            bool taken = u->entry.value == t->target.value;
            if (!rv_has(e, C64_OPEN_BUDGET)) {
                /* Bounded slices (multi-threaded desktop or --max-instructions)
                   re-enter the loop only while budget remains, keeping SIGURG
                   preemption responsive within a single iteration. */
                uint32_t exit_br = rv_edge(e, rv_b(taken ? (f ^ 1u) : f, value, right, 0));
                rv_addi(e, R_T0, R_T3, -(int)u->instructions);
                uint32_t low = rv_edge(e, rv_b(4, R_T0, 0, 0));
                rv_bind(e, rv_edge(e, rv_j(0, 0)), e->loop);
                rv_bind(e, low, rv_offset(e));
                rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
                if (e->defer_mutation)
                    rv_addi(e, R_T4, R_T4, 1);
                uint32_t zext_low = e->deferred_zext;
                while (zext_low) {
                    unsigned g = (unsigned)__builtin_ctz(zext_low);
                    unsigned r = e->art->host[g];
                    rv_extend(e, r, r, 32, false);
                    zext_low &= zext_low - 1;
                }
                if (defer_after_loop)
                    rv_defer_flags(e, &u->ops[e->flag_op]);
                if (e->loop_q_pin || e->loop_defers_fflags)
                    rv_vector_cold_state(e, e->q_dirty, 0, 0,
                                         e->fflags_pending || e->loop_defers_fflags);
                edge(e, taken ? C64_EXIT_BRANCH : C64_EXIT_BLOCK, true, u->entry.value, false);
                rv_bind(e, exit_br, rv_offset(e));
            } else {
                rv_bind(e, rv_edge(e, rv_b(taken ? f : f ^ 1u, value, right, 0)), e->loop);
            }
            rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
            if (e->defer_mutation)
                rv_addi(e, R_T4, R_T4, 1);
            if (e->loop_q_pin || e->loop_defers_fflags)
                rv_vector_cold_state(e, e->q_dirty, 0, 0,
                                     e->fflags_pending || e->loop_defers_fflags);
            uint32_t zext = e->deferred_zext;
            while (zext) {
                unsigned g = (unsigned)__builtin_ctz(zext);
                unsigned r = e->art->host[g];
                rv_extend(e, r, r, 32, false);
                zext &= zext - 1;
            }
            if (defer_after_loop && !rv_has(e, taken ? C64_DEAD_NEXT : C64_DEAD_TAKEN))
                rv_defer_flags(e, &u->ops[e->flag_op]);
            edge(e, taken ? C64_EXIT_BLOCK : C64_EXIT_BRANCH, true,
                 taken ? t->next.value : t->target.value, false);
            return;
        }
        uint32_t no = rv_edge(e, rv_b(f ^ 1u, value, right, 0));
        edge(e, C64_EXIT_BRANCH, true, t->target.value, false);
        rv_bind(e, no, rv_offset(e));
        edge(e, C64_EXIT_BLOCK, true, t->next.value, false);
    } else if (t->tag == C64_DIRECT)
        edge(e, C64_EXIT_BRANCH, true, t->target.value, op == C64_OP_BL);
    else
        edge(e, C64_EXIT_BLOCK, true, t->next.value, false);
}

void rv_loop_flag_reconstruct(rv_emitter *e, uint32_t fop) {
    if (!e->loop_flag_sreg)
        return;
    if (fop > e->loop_flag_write_op)
        rv_addi(e, R_T0, e->loop_flag_ra, -e->loop_flag_delta);
    else
        rv_move(e, R_T0, e->loop_flag_ra);
    if (!e->loop_flag_wide)
        rv_extend(e, R_T0, R_T0, 32, false);
    unsigned sreg = e->loop_flag_sreg;
    if (e->loop_flag_is_fp) {
        rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T1, sreg, 0));
        sreg = R_T1;
    }
    uint32_t first = rv_edge(e, rv_b(0, R_T0, sreg, 0));
    unsigned other = e->loop_flag_rb;
    if (e->loop_flag_has_imm) {
        rv_li(e, R_T1, e->loop_flag_wide ? e->loop_flag_imm : (e->loop_flag_imm & UINT32_MAX));
        other = R_T1;
    } else if (!e->loop_flag_wide && e->loop_flag_swapped) {
        rv_extend(e, R_T1, other, 32, false);
        other = R_T1;
    }
    unsigned left = e->loop_flag_swapped ? other : R_T0;
    unsigned right = e->loop_flag_swapped ? R_T0 : other;
    if (!e->loop_flag_wide) {
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_kind)));
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
    } else {
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_left)));
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
        rv_addi(e, R_T1, 0, RV_FLAGS_SUB_X);
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T1, offsetof(c64_native_frame, flag_kind)));
    }
    rv_bind(e, first, rv_offset(e));
}

void rv_fault_defer_flags_origin(rv_emitter *e, uint32_t orig) {
    const c64_ir *u = e->unit;
    uint32_t fop = 0;
    while (fop < u->count && u->ops[fop].origin < orig)
        ++fop;
    for (uint32_t k = fop; k--;) {
        c64_ir_tag tag = u->ops[k].tag;
        if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS || tag == C64_IR_COND_FLAGS) {
            bool simd_kill = false;
            for (uint32_t o = u->ops[k].origin + 1; u->vector_prefix && o < orig; ++o) {
                c64_helper h;
                if (u->origins[o].opcode == C64_OP_SIMD &&
                    c64_helper_classify(u->origins[o].word, &h) &&
                    (h.effects.write_state & C64_H_NZCV)) {
                    simd_kill = true;
                    break;
                }
            }
            if (!simd_kill &&
                (e->flag_mode[k] == 2 ||
                 (e->fused && k == e->flag_op &&
                  (e->edge_flags || u->term.tag == C64_CONDITIONAL))))
                rv_defer_flags(e, &u->ops[k]);
            return;
        }
    }
    rv_loop_flag_reconstruct(e, fop);
}

void rv_fault_defer_flags(rv_emitter *e, uint32_t fop) {
    const c64_ir *u = e->unit;
    uint32_t f_orig = fop < u->count ? u->ops[fop].origin : u->instructions;
    for (uint32_t k = fop; k--;) {
        c64_ir_tag tag = u->ops[k].tag;
        if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS || tag == C64_IR_COND_FLAGS) {
            bool simd_kill = false;
            for (uint32_t o = u->ops[k].origin + 1; u->vector_prefix && o < f_orig; ++o) {
                c64_helper h;
                if (u->origins[o].opcode == C64_OP_SIMD &&
                    c64_helper_classify(u->origins[o].word, &h) &&
                    (h.effects.write_state & C64_H_NZCV)) {
                    simd_kill = true;
                    break;
                }
            }
            if (!simd_kill &&
                (e->flag_mode[k] == 2 ||
                 (e->fused && k == e->flag_op &&
                  (e->edge_flags || u->term.tag == C64_CONDITIONAL))))
                rv_defer_flags(e, &u->ops[k]);
            return;
        }
    }
    rv_loop_flag_reconstruct(e, fop);
}

void rv_chain_fault(rv_emitter *e, const c64_ir_op *p, uint32_t q_dirty, uint8_t q_size,
                    uint8_t f_dirty, uint8_t f_double, bool flush_fflags) {
    rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - p->origin));
    if (q_dirty)
        rv_vector_cold_store(e, q_dirty, q_size);
    if (f_dirty || flush_fflags)
        rv_vector_cold_state(e, 0, f_dirty, f_double, flush_fflags);
    if (e->defer_mutation)
        rv_addi(e, R_T4, R_T4, 1);
    uint32_t fop = (uint32_t)(p - e->unit->ops);
    uint32_t zext = e->deferred_zext;
    for (uint32_t w = 0; w < fop; ++w)
        if (e->fault_zext_end[w] > fop)
            zext |= UINT32_C(1) << e->unit->ops[w].reg;
    while (zext) {
        unsigned g = (unsigned)__builtin_ctz(zext);
        unsigned r = e->art->host[g];
        rv_extend(e, r, r, 32, false);
        zext &= zext - 1;
    }
    rv_fault_defer_flags(e, fop);
    rv_capsule_transfer(e, false);
    rv_li(e, R_A1, e->unit->origins[p->origin].pc.value);
    rv_li(e, R_A2, e->unit->entry.value);
    rv_chain_return(e);
}

/* Cross-slab targets use bounded mutable cells. Within an immutable slab a
   same-page target shares its source lease and can use a constant budget
   test followed by a direct JAL. Both paths have their own measured edges. */
void rv_link_stubs(rv_emitter *e) {
    for (unsigned i = 0; i < e->art->link_count; ++i) {
        c64_direct_link *l = &e->art->links[i];
        bool in_place = rv_link_inline(e->art, *l);
        if (!in_place)
            rv_bind(e, e->edge_path[i].dispatch, rv_offset(e));
        if (e->art->deferred_edges & (1u << i))
            rv_defer_flags(e, &e->unit->ops[e->flag_op]);
        l->check = rv_offset(e);
        if (e->edge_path[i].has_budget_miss)
            rv_bind(e, e->edge_path[i].budget_miss, l->check);
        if (!in_place)
            rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
        if (l->address == l->jump) {
            if (!in_place) {
                rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
                rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
            }
            rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
            rv_count(e, offsetof(c64_native_frame, chain_misses));
            rv_li(e, R_A1, l->target.value);
            rv_li(e, R_A2, e->unit->entry.value);
            rv_li(e, R_A0, e->edge_path[i].kind | (uint64_t)e->edge_path[i].local << 8);
            rv_chain_return(e);
            /* Reserve the displaced jump's word so moving the cell into the
               hot path preserves the entry alignment of successive blocks. */
            if (in_place)
                rv_put(e, rv_i(RV_IMM, 0, 0, 0, 0));
            continue;
        }
        rv_addi(e, R_T1, R_T1, 0);
        rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
        uint32_t miss = e->art->relocs[e->edge_path[i].admit].target;
        rv_bind(e, rv_edge(e, rv_b(6, R_T3, R_T0, 0)), miss);
        rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 8));
        rv_bind(e, rv_edge(e, rv_j(0, 0)), e->edge_path[i].ready);
    }
}
