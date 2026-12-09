#include "jit/rv64/rv64.h"
#include "vm/vm.h"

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
        return p->mode == C64_FIELD_UNSIGNED && p->imm <= p->bits;
    case C64_IR_SELECT:
        return p->mode == C64_SELECT;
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
        if (!e->edge_flags && e->unit->term.tag != C64_CONDITIONAL)
            rv_defer_flags(e, p);
        return;
    }
    if ((p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS) &&
        e->flag_mode[p - e->unit->ops] == 1) {
        rv_defer_flags(e, p);
        return;
    }
    unsigned rd = p->dst && e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
    unsigned result = R_A0;
    struct rv_pattern pattern = e->patterns[p - e->unit->ops];
    unsigned f;
    int imm;
    if (pattern.valid) {
        unsigned a = rv_input(e, pattern.a, R_T0);
        unsigned b = pattern.b ? rv_input(e, pattern.b, R_T1) : pattern.immediate;
        if (p->type == C64_I32 && (pattern.op == RV_MIN || pattern.op == RV_MAX)) {
            rv_extend(e, R_T0, a, 32, true);
            rv_extend(e, R_T1, b, 32, true);
            a = R_T0;
            b = R_T1;
        }
        rv_put(e, rv_scalar(pattern.op, rd, a, b));
        result = rd;
    } else if (p->tag == C64_IR_AND && e->unit->ops[e->unit->definitions[p->b - 1]].tag == C64_IR_CONST &&
               e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT16_MAX) {
        rv_extend(e, rd, rv_input(e, p->a, R_T0), 16, false);
        result = rd;
    } else if (immediate(e->unit, p, &imm, &f)) {
        unsigned a = rv_input(e, p->a, R_T0);
        rv_put(e, rv_i(RV_IMM, rd, f, a, imm));
        result = rd;
    } else {
        c64_value base = e->address_base[p - e->unit->ops];
        unsigned a = rv_input(e, base ? base : p->a, R_T0), b = rv_input(e, p->b, R_T1);
        unsigned r = (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) ? e->art->host[p->reg] : 0;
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
            e->checked_gpr &= ~(UINT32_C(1) << p->reg);
            if (p->type == C64_I64 && e->checked_val[p->a - 1])
                e->checked_gpr |= UINT32_C(1) << p->reg;
            if (r)
                rv_move(e, r, a);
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
            if (e->chain)
                result = rd;
            break;
        case C64_IR_EXTEND:
            if (e->signed_load[e->unit->definitions[p->a - 1]] ||
                (!p->mode && p->bits == 32 &&
                 (e->low_only[p->dst - 1] ||
                  (!e->low_only[p->a - 1] && e->upper[p->a - 1] == C64_UPPER_ZERO)))) {
                result = a;
                break;
            }
            [[fallthrough]];
        default:
            rv_integer(e, p, a, b);
            if (p->tag == C64_IR_BITFIELD && p->mode != C64_FIELD_INSERT)
                result = rd;
            else if (e->art->word_count == start + 1 && (e->art->words[start] >> 7 & 31) == R_A0) {
                e->art->words[start] = (e->art->words[start] & ~(31u << 7)) | (rd << 7);
                result = rd;
            }
            break;
        }
    }
    if (p->dst) {
        if (p->type == C64_I32 && !e->low_only[p->dst - 1] &&
            (!narrow_result(p) ||
             (pattern.valid &&
              (pattern.op == RV_ORN || pattern.op == RV_XNOR || pattern.op == RV_ANDN ||
               pattern.op == RV_MIN || pattern.op == RV_MAX || pattern.op == RV_SH1ADD ||
               pattern.op == RV_SH2ADD || pattern.op == RV_SH3ADD || pattern.op == RV_RORIW)))) {
            rv_extend(e, rd, result, 32, false);
            result = rd;
        }
        rv_output(e, p->dst, result);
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

static void pointer_guard(rv_emitter *e, uint32_t check, unsigned mask) {
    unsigned combined = 0;
    for (unsigned g = 0; g < 32; ++g) {
        if (!(check & (UINT32_C(1) << g)))
            continue;
        unsigned r = e->art->host[g];
        if (!r) {
            rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), (int)g * 8));
            r = R_T1;
        }
        if (combined || r == R_T1) {
            rv_alu(e, R_T0, 6, combined, r, 0);
            combined = R_T0;
        } else
            combined = r;
    }
    if (mask)
        rv_alu(e, R_T0, 7, combined, mask, 0);
    else
        rv_shift_i(e, R_T0, combined, C64_APERTURE_BITS, C64_SHIFT_LSR);
}

/* A single cold exit handles every failed entry proof before any guest
   instruction retires. Self edges bypass guards for invariant registers. */
static unsigned entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]) {
    uint32_t written = 0, pointers = 0, vec_writes = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        c64_helper h;
        if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h))
            vec_writes |= h.effects.write_gpr;
    }
    e->word_guards &= ~vec_writes;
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
    if (rv_has(e, C64_GUARD)) {
        for (uint32_t i = 0; i < u->count; ++i) {
            const c64_ir_op *p = &u->ops[i];
            if (p->tag == C64_IR_WRITE)
                written |= UINT32_C(1) << p->reg;
            if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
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
            if (proof.index)
                pointers |= UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg;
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
    c64_guest_pc targets[2];
    size_t nsucc = c64_ir_successors(&u->term, targets);
    bool self = false;
    for (size_t s = 0; s < nsucc; ++s)
        self |= targets[s].value == u->entry.value;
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
                                if (q->tag == C64_IR_SIDE_EXIT)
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
                                    proof.index && rv_has(e, C64_INDEX_GUARD) && mag <= 512 &&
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
            pointer_guard(e, natural, R_T2);
            exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
        }
        check &= ~natural;
        if (check) {
            pointer_guard(e, check, 0);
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
        if (tag == C64_IR_SIDE_EXIT || tag == C64_IR_SELECT || tag == C64_IR_COND_FLAGS ||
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
        const unsigned cands[] = {R_A5, R_A6, R_A7, R_A2, R_A1};
        unsigned sreg = 0;
        bool is_fp = false;
        for (unsigned c = 0; c < 5 && !sreg; ++c) {
            unsigned cand = cands[c];
            if (cand == R_A7 && !rv_has(e, C64_ZBA))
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

void rv_select(rv_emitter *e, const c64_ir *u) {
    if (e->chain) {
        uint32_t exits[33];
        if (e->generation_reg)
            rv_put(e, rv_i(RV_LOAD, e->generation_reg, 3, R_FRAME, offsetof(c64_native_frame, generations)));
        bool hoist_t3 = rv_has(e, C64_OPEN_BUDGET) && !e->art->key.exact;
        if (hoist_t3)
            rv_addi(e, R_T3, R_T3, -(int)u->instructions);
        plan_loop_flag(e, u);
        plan_vector_loop(e, u);
        unsigned guards = entry_guards(e, u, exits);
        bool kills_flags = !u->libc_thunk && (!guards || !e->art->key.exact) &&
                           c64_ir_flags_killed(u);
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
        if (!hoist_t3)
            rv_addi(e, R_T3, R_T3, -(int)u->instructions);
        if (rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
            rv_has(e, C64_DIRECT_VA) &&
            (!u->vector_prefix || rv_has(e, C64_GUARD)) &&
            (u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO) &&
            (u->entry.value == u->term.target.value || u->entry.value == u->term.next.value)) {
            bool has_store = false, has_side = false;
            for (uint32_t i = 0; i < u->count; ++i) {
                has_store |= u->ops[i].tag == C64_IR_STORE;
                has_side |= u->ops[i].tag == C64_IR_SIDE_EXIT;
            }
            for (uint32_t i = 0; u->vector_prefix && i < u->instructions && !has_side; ++i) {
                c64_helper h;
                if (u->origins[i].opcode == C64_OP_SIMD &&
                    c64_helper_classify(u->origins[i].word, &h)) {
                    if (rv_atomic_form(&h, e->art->key.flags))
                        has_side = true;
                    else if (h.count && !h.load)
                        has_store = true;
                }
            }
            e->defer_mutation = has_store && !has_side;
        }
        rv_count(e, offsetof(c64_native_frame, blocks));
        uint32_t last_simd = 0;
        if (u->vector_prefix)
            for (uint32_t i = 0; i < u->instructions; ++i)
                if (u->origins[i].opcode == C64_OP_SIMD)
                    last_simd = i + 1;
        uint32_t op = 0;
        for (uint32_t i = 0; i < u->instructions; ++i) {
            if (u->origins[i].opcode == C64_OP_SIMD) {
                c64_helper h;
                if (c64_helper_classify(u->origins[i].word, &h))
                    e->checked_gpr &= ~h.effects.write_gpr;
                else
                    e->checked_gpr = 0;
                rv_vector_emit(e, i);
                continue;
            }
            bool store = false;
            while (op < u->count && u->ops[op].origin == i) {
                if ((u->ops[op].tag == C64_IR_LOAD || u->ops[op].tag == C64_IR_STORE) &&
                    (!rv_has(e, C64_DIRECT_VA) ||
                     (!e->loop_q_pin && i >= last_simd && (e->q_loaded || e->q_dirty || e->q_size))))
                    rv_vector_flush(e);
                store |= u->ops[op].tag == C64_IR_STORE;
                operation(e, &u->ops[op++]);
            }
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
        uint32_t off = rv_offset(e);
        rv_checkpoint(e, (c64_deopt){.offset = off,
                                     .recovery = off,
                                     .instruction = u->instructions - 1,
                                     .reason = C64_DEOPT_CONTROL,
                                     .frontier = C64_AFTER_INSTRUCTION,
                                     .resume = C64_RESUME_DISPATCH});
        rv_chain_tail(e, u);
        if (guards) {
            for (unsigned i = 0; i < guards; ++i)
                rv_bind(e, exits[i], rv_offset(e));
            if (hoist_t3)
                rv_addi(e, R_T3, R_T3, (int)u->instructions);
            if (e->defer_mutation)
                rv_addi(e, R_T4, R_T4, 1);
            rv_vector_cold_state(e, e->loop_q_pin, 0, 0, e->loop_defers_fflags);
            rv_loop_flag_reconstruct(e, 0);
            rv_capsule_transfer(e, false);
            rv_li(e, R_A2, u->entry.value);
            rv_move(e, R_A1, R_A2);
            rv_li(e, R_A0, C64_GUARD_EXIT);
            rv_chain_return(e);
        }
        rv_side_stubs(e);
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
