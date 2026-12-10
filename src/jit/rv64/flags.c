#include "jit/rv64/rv64.h"

static void bit(rv_emitter *e, unsigned dst, unsigned src, unsigned index) {
    if (rv_has(e, C64_ZBS)) {
        rv_put(e, rv_scalar(RV_BEXTI, dst, src, index));
        return;
    }
    rv_shift_i(e, dst, src, index, C64_SHIFT_LSR);
    rv_put(e, rv_i(RV_IMM, dst, 7, dst, 1));
}

/* Produce a canonical boolean in a5, leaving SSA values and t0..t2 intact. */
static void packed_predicate(rv_emitter *e, c64_condition cond) {
    if (cond >= C64_AL) {
        rv_li(e, rv_bool(e), 1);
        return;
    }
    rv_put(e, rv_i(RV_LOAD, (e->chain ? R_A3 : R_A7), 6, rv_ctx(e), offsetof(c64_guest_context, nzcv)));
    switch ((unsigned)cond / 2) {
    case 0:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 30);
        break;
    case 1:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 29);
        break;
    case 2:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 31);
        break;
    case 3:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 28);
        break;
    case 4:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 29);
        bit(e, (e->chain ? R_A2 : R_A6), (e->chain ? R_A3 : R_A7), 30);
        rv_alu(e, rv_bool(e), 3, (e->chain ? R_A2 : R_A6), rv_bool(e), 0);
        break;
    default:
        bit(e, rv_bool(e), (e->chain ? R_A3 : R_A7), 31);
        bit(e, (e->chain ? R_A2 : R_A6), (e->chain ? R_A3 : R_A7), 28);
        rv_alu(e, rv_bool(e), 4, rv_bool(e), (e->chain ? R_A2 : R_A6), 0);
        if (cond == C64_GT || cond == C64_LE) {
            bit(e, (e->chain ? R_A2 : R_A6), (e->chain ? R_A3 : R_A7), 30);
            rv_alu(e, rv_bool(e), 6, rv_bool(e), (e->chain ? R_A2 : R_A6), 0);
        }
        rv_put(e, rv_i(RV_IMM, rv_bool(e), 4, rv_bool(e), 1));
        break;
    }
    if ((unsigned)cond & 1)
        rv_put(e, rv_i(RV_IMM, rv_bool(e), 4, rv_bool(e), 1));
}

static void resolve_call(rv_emitter *e) {
    rv_vector_flush(e);
    rv_call_preserve(e, false);
    rv_move(e, R_A0, R_FRAME);
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, resolve_flags)));
    rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
    rv_call_preserve(e, true);
}

void rv_predicate(rv_emitter *e, c64_condition cond) {
    if (!e->incoming_compare) {
        packed_predicate(e, cond);
        return;
    }
    rv_put(e, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
    rv_move(e, R_T0, R_A4);
    uint32_t narrow = rv_edge(e, rv_b(5, R_A4, 0, 0));
    rv_addi(e, R_T0, R_A4, -RV_FLAGS_PACKED);
    uint32_t known = rv_edge(e, rv_b(0, R_T0, 0, 0));
    rv_addi(e, R_T0, R_A4, -RV_FLAGS_SUB_X);
    uint32_t other = rv_edge(e, rv_b(1, R_T0, 0, 0));
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
    rv_bind(e, narrow, rv_offset(e));
    rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
    unsigned out = rv_bool(e);
    if (cond <= C64_NE) {
        rv_alu(e, out, 4, R_T0, R_T1, 0);
        if (cond == C64_EQ)
            rv_put(e, rv_i(RV_IMM, out, 3, out, 1));
        else
            rv_alu(e, out, 3, 0, out, 0);
    } else {
        bool sign = cond >= C64_GE;
        bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
        if (sign) {
            uint32_t wide = rv_edge(e, rv_b(4, R_A4, 0, 0));
            rv_extend(e, R_T0, R_T0, 32, true);
            rv_extend(e, R_T1, R_T1, 32, true);
            rv_bind(e, wide, rv_offset(e));
        }
        rv_alu(e, out, sign ? 2u : 3u, swap ? R_T1 : R_T0, swap ? R_T0 : R_T1, 0);
        if (cond == C64_CS || cond == C64_LS || cond == C64_GE || cond == C64_LE)
            rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
    }
    uint32_t done = rv_edge(e, rv_j(0, 0));
    rv_bind(e, other, rv_offset(e));
    resolve_call(e);
    rv_bind(e, known, rv_offset(e));
    packed_predicate(e, cond);
    rv_bind(e, done, rv_offset(e));
}

void rv_compare_predicate(rv_emitter *e, const c64_ir_op *fp, c64_condition cond) {
    unsigned out = rv_bool(e);
    if (cond >= C64_AL) {
        rv_li(e, out, 1);
        return;
    }
    if (cond == C64_MI || cond == C64_PL) {
        unsigned v = rv_input(e, fp->c ? fp->c : fp->a, R_A3);
        bit(e, out, v, fp->type == C64_I32 ? 31u : 63u);
        if (cond == C64_PL)
            rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
        return;
    }
    if ((!fp->mode || !fp->c) && cond <= C64_NE) {
        unsigned v = rv_input(e, fp->c ? fp->c : fp->a, R_A3);
        if (cond == C64_EQ)
            rv_put(e, rv_i(RV_IMM, out, 3, v, 1)); /* seqz */
        else
            rv_alu(e, out, 3, 0, v, 0); /* snez */
        return;
    }
    const c64_ir_op *rb = fp->b ? &e->unit->ops[e->unit->definitions[fp->b - 1]] : nullptr;
    if (cond <= C64_NE) {
        unsigned l = rv_input(e, fp->a, R_A3);
        if (fp->type == C64_I32 && l && rv_is_sign32(e, fp->a)) {
            rv_extend(e, R_A3, l, 32, false);
            l = R_A3;
        }
        if (!fp->b || (rb && rb->tag == C64_IR_CONST && rb->imm == 0)) {
            if (cond == C64_EQ)
                rv_put(e, rv_i(RV_IMM, out, 3, l, 1));
            else
                rv_alu(e, out, 3, 0, l, 0);
        } else if (!fp->mode) {
            unsigned r = rv_input(e, fp->b, R_A4);
            if (fp->type == C64_I32)
                rv_put(e, rv_r(RV_OPW, out, 0, l, r, 0)); /* addw */
            else
                rv_alu(e, out, 0, l, r, 0); /* add */
            if (cond == C64_EQ)
                rv_put(e, rv_i(RV_IMM, out, 3, out, 1));
            else
                rv_alu(e, out, 3, 0, out, 0);
        } else if (rb && rb->tag == C64_IR_CONST && rb->imm <= 2047) {
            rv_put(e, rv_i(RV_IMM, out, 4, l, (int)rb->imm)); /* xori */
            if (cond == C64_EQ)
                rv_put(e, rv_i(RV_IMM, out, 3, out, 1));
            else
                rv_alu(e, out, 3, 0, out, 0);
        } else {
            unsigned r = rv_input(e, fp->b, R_A4);
            if (fp->type == C64_I32 && r && rv_is_sign32(e, fp->b)) {
                rv_extend(e, R_A4, r, 32, false);
                r = R_A4;
            }
            rv_alu(e, out, 4, l, r, 0);
            if (cond == C64_EQ)
                rv_put(e, rv_i(RV_IMM, out, 3, out, 1));
            else
                rv_alu(e, out, 3, 0, out, 0);
        }
        return;
    }
    bool sign = cond >= C64_GE;
    bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
    if (rb && rb->tag == C64_IR_CONST && (fp->mode || sign)) {
        int64_t k = fp->type == C64_I32 ? (int64_t)(int32_t)rb->imm : (int64_t)rb->imm;
        uint64_t uk = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
        bool cmn_min = !fp->mode && (fp->type == C64_I32 ? k == INT32_MIN : k == INT64_MIN);
        if (!cmn_min) {
            if (!fp->mode) {
                k = -k;
                uk = (uint64_t)k;
            }
            bool fits = false;
            int imm = 0;
            bool invert = false;
            if (!swap) {
                fits = sign ? (k >= -2048 && k <= 2047) : (uk <= 2047);
                imm = sign ? (int)k : (int)uk;
                invert = cond == C64_CS || cond == C64_GE;
            } else if (sign ? (k >= -2049 && k < 2047) : (uk < 2047)) {
                fits = true;
                imm = sign ? (int)(k + 1) : (int)(uk + 1);
                invert = cond == C64_GT || cond == C64_HI;
            }
            if (fits) {
                unsigned l = rv_input(e, fp->a, R_A3);
                if (fp->type == C64_I32 && l) {
                    if (sign && !rv_is_sign32(e, fp->a)) {
                        rv_extend(e, R_A3, l, 32, true);
                        l = R_A3;
                    } else if (!sign && rv_is_sign32(e, fp->a)) {
                        rv_extend(e, R_A3, l, 32, false);
                        l = R_A3;
                    }
                }
                rv_put(e, rv_i(RV_IMM, out, sign ? 2u : 3u, l, imm)); /* slti / sltiu */
                if (invert)
                    rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
                return;
            }
            if (!fp->mode) {
                unsigned l = rv_input(e, fp->a, R_A3);
                if (fp->type == C64_I32 && l && !rv_is_sign32(e, fp->a)) {
                    rv_extend(e, R_A3, l, 32, true);
                    l = R_A3;
                }
                rv_li(e, R_A4, (uint64_t)k);
                rv_alu(e, out, 2u, swap ? R_A4 : l, swap ? l : R_A4, 0);
                if (cond == C64_GE || cond == C64_LE)
                    rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
                return;
            }
        }
    }
    unsigned l = rv_input(e, fp->a, R_A3), r = rv_input(e, fp->b, R_A4);
    if (fp->type == C64_I32) {
        if (sign) {
            if (l && !rv_is_sign32(e, fp->a)) {
                rv_extend(e, R_A3, l, 32, true);
                l = R_A3;
            }
            if (r && !rv_is_sign32(e, fp->b)) {
                rv_extend(e, R_A4, r, 32, true);
                r = R_A4;
            }
        } else {
            if (l && rv_is_sign32(e, fp->a)) {
                rv_extend(e, R_A3, l, 32, false);
                l = R_A3;
            }
            if (r && rv_is_sign32(e, fp->b)) {
                rv_extend(e, R_A4, r, 32, false);
                r = R_A4;
            }
        }
    }
    rv_alu(e, out, sign ? 2u : 3u, swap ? r : l, swap ? l : r, 0);
    if (cond == C64_CS || cond == C64_LS || cond == C64_GE || cond == C64_LE)
        rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
}

void rv_flags(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b, unsigned result) {
    uint32_t use_fallback = UINT32_MAX;
    if (p->tag == C64_IR_COND_FLAGS) {
        uint32_t op = (uint32_t)(p - e->unit->ops);
        if (e->side_flag[op] > 0)
            rv_compare_predicate(e, &e->unit->ops[e->side_flag[op] - 1], p->condition);
        else
            rv_predicate(e, p->condition);
        rv_li(e, R_A4, (uint64_t)p->fallback << 28);
        use_fallback = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
    }
    unsigned sign = c64_ir_width(p->type) - 1;
    if (p->tag == C64_IR_LOGIC_FLAGS)
        result = a;
    bit(e, R_A4, result, sign);
    rv_shift_i(e, R_A4, R_A4, 31, C64_SHIFT_LSL);
    rv_put(e, rv_i(RV_IMM, rv_bool(e), 3, result, 1)); /* seqz */
    rv_shift_i(e, rv_bool(e), rv_bool(e), 30, C64_SHIFT_LSL);
    rv_alu(e, R_A4, 6, R_A4, rv_bool(e), 0);
    if (p->tag != C64_IR_LOGIC_FLAGS) {
        if (p->mode) {
            rv_alu(e, rv_bool(e), 3, a, b, 0);
            rv_put(e, rv_i(RV_IMM, rv_bool(e), 4, rv_bool(e), 1));
        } else
            rv_alu(e, rv_bool(e), 3, result, a, 0);
        rv_shift_i(e, rv_bool(e), rv_bool(e), 29, C64_SHIFT_LSL);
        rv_alu(e, R_A4, 6, R_A4, rv_bool(e), 0);
        rv_alu(e, (e->chain ? R_A2 : R_A6), 4, a, b, 0);
        if (!p->mode)
            rv_put(e, rv_i(RV_IMM, (e->chain ? R_A2 : R_A6), 4, (e->chain ? R_A2 : R_A6), -1));
        rv_alu(e, rv_bool(e), 4, a, result, 0);
        rv_alu(e, rv_bool(e), 7, rv_bool(e), (e->chain ? R_A2 : R_A6), 0);
        bit(e, rv_bool(e), rv_bool(e), sign);
        rv_shift_i(e, rv_bool(e), rv_bool(e), 28, C64_SHIFT_LSL);
        rv_alu(e, R_A4, 6, R_A4, rv_bool(e), 0);
    }
    rv_bind(e, use_fallback, rv_offset(e));
    if (e->chain) {
        rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
    }
    rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A4, offsetof(c64_guest_context, nzcv)));
}

/* Arithmetic flags may cross native edges, including a faulting successor.
   Keep the original operands until a condition or an architectural exit
   observes them. The descriptor distinguishes W and X arithmetic. */
void rv_defer_flags(rv_emitter *e, const c64_ir_op *p) {
    unsigned a = rv_input(e, p->a, R_T0);
    unsigned b = rv_input(e, p->b, R_T1);
    bool word = p->type == C64_I32;
    if (word && p->mode && (p->tag == C64_IR_FLAGS || p->tag == C64_IR_COND_FLAGS)) {
        /* A canonical W operand is itself the descriptor for a W compare. */
        if (rv_is_sign32(e, p->a)) {
            rv_extend(e, R_T0, a, 32, false);
            a = R_T0;
        }
        if (p->b && rv_is_sign32(e, p->b)) {
            rv_extend(e, R_T1, b, 32, false);
            b = R_T1;
        }
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, a, offsetof(c64_native_frame, flag_kind)));
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, b, offsetof(c64_native_frame, flag_right)));
        return;
    }
    int kind = p->tag == C64_IR_LOGIC_FLAGS ? (word ? RV_FLAGS_LOGIC_W : RV_FLAGS_LOGIC_X)
                : p->mode ? RV_FLAGS_SUB_X : (word ? RV_FLAGS_ADD_W : RV_FLAGS_ADD_X);
    rv_put(e, rv_s(RV_STORE, 3, R_FRAME, a, offsetof(c64_native_frame, flag_left)));
    if (p->b)
        rv_put(e, rv_s(RV_STORE, 3, R_FRAME, b, offsetof(c64_native_frame, flag_right)));
    rv_addi(e, R_A4, 0, kind);
    rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A4, offsetof(c64_native_frame, flag_kind)));
}

void c64_native_resolve_flags(c64_native_frame *f) {
    int64_t kind = (int64_t)f->flag_kind;
    if (kind == RV_FLAGS_PACKED)
        return;
    bool compare = kind >= 0 || kind == RV_FLAGS_SUB_X;
    bool logical = kind == RV_FLAGS_LOGIC_W || kind == RV_FLAGS_LOGIC_X;
    bool word = kind >= 0 || kind == RV_FLAGS_LOGIC_W || kind == RV_FLAGS_ADD_W;
    uint64_t a = kind >= 0 ? f->flag_kind : f->flag_left, b = f->flag_right;
    uint64_t result = logical ? a : compare ? a - b : a + b;
    f->ctx->nzcv = c64_ir_flags(a, b, result, word ? C64_I32 : C64_I64, compare);
    if (logical)
        f->ctx->nzcv &= UINT32_C(0xc0000000);
    f->flag_kind = (uint64_t)RV_FLAGS_PACKED;
}

void rv_resolve_entry_flags(rv_emitter *e) {
    const c64_ir *u = e->unit;
    bool read = u->term.tag == C64_CONDITIONAL;
    c64_condition cond = u->term.condition;
    bool simple = !u->vector_prefix && read && (cond <= C64_CC || (cond >= C64_HI && cond <= C64_LE));
    uint32_t first_flag_origin = u->instructions;
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_ir_tag tag = u->ops[i].tag;
        if (tag == C64_IR_SIDE_EXIT && u->ops[i].mode)
            continue;
        if (tag == C64_IR_SELECT || tag >= C64_IR_FLAGS) {
            simple = false;
            read = tag == C64_IR_SELECT || tag == C64_IR_COND_FLAGS || tag == C64_IR_SIDE_EXIT;
            first_flag_origin = u->ops[i].origin;
            break;
        }
    }
    if (u->vector_prefix) {
        for (uint32_t o = 0; o < first_flag_origin; ++o) {
            if (u->origins[o].opcode != C64_OP_SIMD)
                continue;
            c64_helper h;
            if (!c64_helper_classify(u->origins[o].word, &h) ||
                (h.effects.read_state & C64_H_NZCV)) {
                simple = false;
                read = true;
                break;
            }
            if (h.effects.write_state & C64_H_NZCV) {
                simple = false;
                read = false;
                break;
            }
        }
    }
    e->incoming_compare = simple;
    if (!read || simple)
        return;
    rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
    rv_addi(e, R_T0, R_T0, -RV_FLAGS_PACKED);
    uint32_t ready = rv_edge(e, rv_b(0, R_T0, 0, 0));
    resolve_call(e);
    rv_bind(e, ready, rv_offset(e));
}
