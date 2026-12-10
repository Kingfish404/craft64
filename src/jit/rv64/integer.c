#include "jit/rv64/rv64.h"

/* Inputs are live SSA locations or t0/t1. a0 is the result. Scratch
   arguments a3..a7 are free at all integer and predicate operations. */
static void shift(rv_emitter *e, unsigned a, unsigned b, unsigned width, unsigned mode) {
    unsigned op = width == 32 ? RV_OPW : RV_OP;
    if (mode == C64_SHIFT_ROR) {
        if (rv_has(e, C64_ZBB)) {
            rv_put(e, rv_scalar(width == 32 ? RV_RORW : RV_ROR, R_A0, a, b));
            return;
        }
        rv_alu(e, R_A3, 0, 0, b, 32);
        rv_put(e, rv_r(op, R_A3, 1, a, R_A3, 0));
        rv_put(e, rv_r(op, R_A0, 5, a, b, 0));
        rv_alu(e, R_A0, 6, R_A0, R_A3, 0);
    } else {
        rv_put(e,
               rv_r(op, R_A0, mode == C64_SHIFT_LSL ? 1u : 5u, a, b, mode == C64_SHIFT_ASR ? 32u : 0u));
    }
}
static void unary(rv_emitter *e, unsigned a, unsigned width, unsigned mode) {
    if (mode == C64_CLZ && rv_has(e, C64_ZBB)) {
        rv_put(e, rv_scalar(width == 32 ? RV_CLZW : RV_CLZ, R_A0, a, 0));
        return;
    }
    if (rv_has(e, C64_ZBB) && (mode == C64_REVERSE64 || (width == 32 && mode == C64_REVERSE32))) {
        rv_put(e, rv_scalar(RV_REV8, R_A0, a, 0));
        if (width == 32)
            rv_shift_i(e, R_A0, R_A0, 32, C64_SHIFT_LSR);
        return;
    }
    if (mode == C64_CLZ) {
        rv_shift_i(e, R_A3, a, 64 - width, C64_SHIFT_LSL);
        rv_li(e, R_A0, 0);
        uint32_t loop = rv_offset(e);
        uint32_t done = rv_edge(e, rv_b(4, R_A3, 0, 0)); /* sign bit reached */
        rv_addi(e, R_A0, R_A0, 1);
        rv_shift_i(e, R_A3, R_A3, 1, C64_SHIFT_LSL);
        rv_li(e, R_A4, width);
        rv_bind(e, rv_edge(e, rv_b(1, R_A0, R_A4, 0)), loop);
        rv_bind(e, done, rv_offset(e));
        return;
    }
    /* Swap adjacent fields at successively larger power-of-two widths. */
    static const uint64_t masks[] = {UINT64_C(0x5555555555555555), UINT64_C(0x3333333333333333),
                                     UINT64_C(0x0f0f0f0f0f0f0f0f), UINT64_C(0x00ff00ff00ff00ff),
                                     UINT64_C(0x0000ffff0000ffff), UINT64_C(0xffffffff)};
    unsigned group = mode == C64_REVERSE_BITS ? width : 8u << mode;
    rv_move(e, R_A0, a);
    for (unsigned i = mode == C64_REVERSE_BITS ? 0u : 3u; (1u << i) < group; ++i) {
        unsigned n = 1u << i;
        rv_li(e, R_A4, masks[i]);
        rv_alu(e, R_A3, 7, R_A0, R_A4, 0);
        rv_shift_i(e, R_A3, R_A3, n, C64_SHIFT_LSL);
        rv_shift_i(e, R_A0, R_A0, n, C64_SHIFT_LSR);
        rv_alu(e, R_A0, 7, R_A0, R_A4, 0);
        rv_alu(e, R_A0, 6, R_A0, R_A3, 0);
    }
}
static unsigned bitfield(rv_emitter *e, const c64_ir_op *p, unsigned rd, unsigned a, unsigned b) {
    unsigned width = c64_ir_width(p->type), rotate = (unsigned)p->imm;
    unsigned from = rotate > p->bits ? 0 : rotate, to = rotate > p->bits ? width - rotate : 0;
    unsigned length = p->bits - from + 1;
    unsigned result = p->mode != C64_FIELD_INSERT ? rd : R_A0;
    if (from && p->bits + 1u == width && p->mode != C64_FIELD_INSERT) {
        bool sign = p->mode == C64_FIELD_SIGNED;
        rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, result, 5, a, (int)from + (sign ? 1024 : 0)));
    } else if (!from && to && p->mode == C64_FIELD_UNSIGNED && length + to == width) {
        rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, result, 1, a, (int)to));
    } else if (from && !to && from + length < 64 &&
               !(p->mode == C64_FIELD_UNSIGNED && length <= 11) &&
               !(rv_has(e, C64_ZBB) && (length == 8 || length == 16)) &&
               length != 32) {
        /* 2-shift UBFX/SBFX: (a << (64 - (from + length))) >> (64 - length) */
        rv_shift_i(e, result, a, 64u - (from + length), C64_SHIFT_LSL);
        rv_shift_i(e, result, result, 64u - length,
                   p->mode == C64_FIELD_SIGNED ? C64_SHIFT_ASR : C64_SHIFT_LSR);
    } else if (!from && to && p->mode != C64_FIELD_SIGNED && length + to < 64 &&
               length > 11 && !(rv_has(e, C64_ZBB) && (length == 8 || length == 16)) &&
               !(length == 32 && rv_has(e, C64_ZBA))) {
        /* 2-shift UBFIZ/BFI: (a << (64 - length)) >>u (64 - length - to) */
        rv_shift_i(e, result, a, 64u - length, C64_SHIFT_LSL);
        rv_shift_i(e, result, result, 64u - length - to, C64_SHIFT_LSR);
    } else {
        if (from)
            rv_shift_i(e, result, a, from, C64_SHIFT_LSR);
        rv_extend(e, result, from ? result : a, length, p->mode == C64_FIELD_SIGNED);
        if (to)
            rv_shift_i(e, result, result, to, C64_SHIFT_LSL);
    }
    if (p->mode == C64_FIELD_INSERT) {
        rv_li(e, R_A3, ~(c64_low_mask(length) << to));
        rv_alu(e, R_A3, 7, b, R_A3, 0);
        rv_alu(e, rd, 6, R_A0, R_A3, 0);
        return rd;
    }
    return result;
}

unsigned rv_integer(rv_emitter *e, const c64_ir_op *p, unsigned rd, unsigned a, unsigned b) {
    unsigned width = c64_ir_width(p->type);
    switch (p->tag) {
    case C64_IR_CONST:
        rv_li(e, rd, p->imm);
        return rd;
    case C64_IR_ADD:
        rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 0));
        return rd;
    case C64_IR_SUB:
        rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 32));
        return rd;
    case C64_IR_MUL:
        rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 1));
        return rd;
    case C64_IR_MUL_HIGH:
        rv_alu(e, rd, p->mode ? 1u : 3u, a, b, 1);
        return rd;
    case C64_IR_AND:
        rv_alu(e, rd, 7, a, b, 0);
        return rd;
    case C64_IR_OR:
        rv_alu(e, rd, 6, a, b, 0);
        return rd;
    case C64_IR_XOR:
        rv_alu(e, rd, 4, a, b, 0);
        return rd;
    case C64_IR_LSL:
    case C64_IR_LSR:
    case C64_IR_ASR:
    case C64_IR_ROR:
        if (p->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) {
            rv_put(e, rv_scalar(width == 32 ? RV_RORIW : RV_RORI, rd, a, (unsigned)p->imm));
            return rd;
        }
        if (p->tag == C64_IR_ROR) {
            rv_li(e, R_A4, p->imm);
            shift(e, a, R_A4, width, C64_SHIFT_ROR);
            return R_A0;
        }
        {
            unsigned func = p->tag == C64_IR_LSL ? 1u : 5u;
            rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, rd, func, a,
                           (int)p->imm + (p->tag == C64_IR_ASR ? 1024 : 0)));
            return rd;
        }
    case C64_IR_SHIFT:
        shift(e, a, b, width, p->mode);
        return R_A0;
    case C64_IR_DIV: {
        unsigned dst = (rd != a && rd != b) ? rd : R_A0;
        rv_li(e, dst, 0);
        uint32_t zero = rv_edge(e, rv_b(0, b, 0, 0));
        rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, dst, p->mode ? 4u : 5u, a, b, 1));
        rv_bind(e, zero, rv_offset(e));
        return dst;
    }
    case C64_IR_UNARY:
        unary(e, a, width, p->mode);
        return R_A0;
    case C64_IR_EXTEND:
        rv_extend(e, rd, a, p->bits, p->mode != 0);
        return rd;
    case C64_IR_BITFIELD:
        return bitfield(e, p, rd, a, b);
    case C64_IR_SELECT: {
        uint32_t op = (uint32_t)(p - e->unit->ops);
        const struct rv_sel_fold sf = e->sel_fold[op];
        bool invert_cond = !sf.op && p->mode == C64_INCREMENT && a == b && p->condition < C64_AL;
        bool swap_sel = false;
        if (!sf.op && !p->imm && p->mode == C64_SELECT && e->side_flag[op] > 0 &&
            p->condition < C64_AL &&
            !(e->pred_flag_op == (uint32_t)e->side_flag[op] && e->pred_cond == p->condition)) {
            if (e->pred_flag_op == (uint32_t)e->side_flag[op] &&
                e->pred_cond == (c64_condition)(p->condition ^ 1u)) {
                swap_sel = true;
            } else if (p->condition >= C64_CS && p->condition != C64_MI && p->condition != C64_PL &&
                       p->condition != C64_VS && p->condition != C64_VC) {
                const c64_ir_op *fp = &e->unit->ops[e->side_flag[op] - 1];
                const c64_ir_op *rb =
                    fp->b ? &e->unit->ops[e->unit->definitions[fp->b - 1]] : nullptr;
                bool sign = p->condition >= C64_GE;
                bool swap = p->condition == C64_GT || p->condition == C64_LE ||
                            p->condition == C64_HI || p->condition == C64_LS;
                bool imm_inv = false;
                if (rb && rb->tag == C64_IR_CONST) {
                    int64_t k = fp->type == C64_I32 ? (int64_t)(int32_t)rb->imm : (int64_t)rb->imm;
                    uint64_t uk = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
                    if (!fp->mode) {
                        k = -k;
                        uk = (uint64_t)k;
                    }
                    if (!swap && (sign ? (k >= -2048 && k <= 2047) : (uk <= 2047)))
                        imm_inv = p->condition == C64_CS || p->condition == C64_GE;
                    else if (swap && (sign ? (k >= -2049 && k < 2047) : (uk < 2047)))
                        imm_inv = p->condition == C64_GT || p->condition == C64_HI;
                    else
                        imm_inv = p->condition == C64_CS || p->condition == C64_LS ||
                                  p->condition == C64_GE || p->condition == C64_LE;
                } else {
                    imm_inv = p->condition == C64_CS || p->condition == C64_LS ||
                              p->condition == C64_GE || p->condition == C64_LE;
                }
                swap_sel = imm_inv;
            }
        }
        if (swap_sel) {
            unsigned tmp = a;
            a = b;
            b = tmp;
        }
        c64_condition cond =
            (invert_cond || swap_sel) ? (c64_condition)(p->condition ^ 1u) : p->condition;
        if (e->side_flag[op] > 0) {
            if (e->pred_flag_op != (uint32_t)e->side_flag[op] || e->pred_cond != cond) {
                rv_compare_predicate(e, &e->unit->ops[e->side_flag[op] - 1], cond);
                e->pred_flag_op = (uint32_t)e->side_flag[op];
                e->pred_cond = cond;
            }
        } else {
            e->pred_flag_op = 0;
            rv_predicate(e, cond);
        }
        if (p->imm && e->chain && !e->hoist_t3) {
            if (p->imm == 1)
                rv_alu(e, R_T3, 0, R_T3, rv_bool(e), 0);
            else if (p->imm == 2 && rv_has(e, C64_ZBA))
                rv_put(e, rv_scalar(RV_SH1ADD, R_T3, rv_bool(e), R_T3));
            else if (p->imm == 4 && rv_has(e, C64_ZBA))
                rv_put(e, rv_scalar(RV_SH2ADD, R_T3, rv_bool(e), R_T3));
            else {
                rv_shift_i(e, R_A0, rv_bool(e), p->imm == 4 ? 2u : 1u, C64_SHIFT_LSL);
                if (p->imm == 3)
                    rv_alu(e, R_A0, 0, R_A0, rv_bool(e), 0);
                rv_alu(e, R_T3, 0, R_T3, R_A0, 0);
            }
        }
        if (sf.op) {
            const c64_ir_op *dq = &e->unit->ops[e->unit->definitions[sf.delta - 1]];
            if (sf.op == RV_SF_ADD && dq->tag == C64_IR_CONST && dq->imm == 1) {
                if (sf.invert) {
                    rv_alu(e, rd, 0, a, rv_bool(e), 0);
                } else {
                    rv_put(e, rv_i(RV_IMM, R_A0, 4, rv_bool(e), 1));
                    rv_alu(e, rd, 0, a, R_A0, 0);
                }
                return rd;
            }
            rv_put(e, rv_scalar(sf.invert ? RV_CZERO_EQZ : RV_CZERO_NEZ, R_A0, b, rv_bool(e)));
            unsigned f = sf.op == RV_SF_OR ? 6u : sf.op == RV_SF_XOR ? 4u : 0u;
            unsigned hi = sf.op == RV_SF_SUB ? 32u : 0u;
            rv_alu(e, rd, f, a, R_A0, hi);
            return rd;
        }
        if (p->mode == C64_INCREMENT && a == b) {
            if (invert_cond) {
                if (a)
                    rv_alu(e, rd, 0, a, rv_bool(e), 0);
                else
                    rv_move(e, rd, rv_bool(e));
            } else {
                rv_put(e, rv_i(RV_IMM, R_A0, 4, rv_bool(e), 1));
                if (a)
                    rv_alu(e, rd, 0, a, R_A0, 0);
                else
                    rv_move(e, rd, R_A0);
            }
            return rd;
        }
        if (p->mode == C64_INVERT && !a && !b) {
            rv_addi(e, rd, rv_bool(e), -1);
            return rd;
        }
        if (p->mode == C64_SELECT && (!a || !b)) {
            if (rv_has(e, C64_ZICOND)) {
                rv_put(e, rv_scalar(a ? RV_CZERO_EQZ : RV_CZERO_NEZ, rd, a ? a : b, rv_bool(e)));
                return rd;
            }
            if (a)
                rv_alu(e, R_A0, 0, 0, rv_bool(e), 32);
            else
                rv_addi(e, R_A0, rv_bool(e), -1);
            rv_alu(e, rd, 7, a ? a : b, R_A0, 0);
            return rd;
        }
        if (!rv_has(e, C64_ZICOND)) {
            if (p->mode == C64_SELECT && rd == b && rd != a && rd != rv_bool(e)) {
                uint32_t keep = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
                rv_move(e, rd, a);
                rv_bind(e, keep, rv_offset(e));
                return rd;
            }
            unsigned out = (rd != b && rd != rv_bool(e)) ? rd : R_A0;
            rv_move(e, out, a);
            uint32_t yes = rv_edge(e, rv_b(1, rv_bool(e), 0, 0));
            switch (p->mode) {
            case C64_INCREMENT:
                rv_addi(e, out, b, 1);
                break;
            case C64_INVERT:
                rv_put(e, rv_i(RV_IMM, out, 4, b, -1));
                break;
            case C64_NEGATE:
                rv_alu(e, out, 0, 0, b, 32);
                break;
            default:
                rv_move(e, out, b);
                break;
            }
            rv_bind(e, yes, rv_offset(e));
            return out;
        }
        if (p->mode == C64_SELECT) {
            rv_put(e, rv_scalar(RV_CZERO_NEZ, R_A0, b, rv_bool(e)));
            rv_put(e, rv_scalar(RV_CZERO_EQZ, R_A3, a, rv_bool(e)));
            rv_alu(e, rd, 6, R_A0, R_A3, 0);
            return rd;
        }
        switch (p->mode) {
        case C64_INCREMENT:
            rv_addi(e, R_A0, b, 1);
            break;
        case C64_INVERT:
            rv_put(e, rv_i(RV_IMM, R_A0, 4, b, -1));
            break;
        case C64_NEGATE:
            rv_alu(e, R_A0, 0, 0, b, 32);
            break;
        default:
            rv_move(e, R_A0, b);
            break;
        }
        rv_put(e, rv_scalar(RV_CZERO_NEZ, R_A0, R_A0, rv_bool(e)));
        rv_put(e, rv_scalar(RV_CZERO_EQZ, R_A3, a, rv_bool(e)));
        rv_alu(e, rd, 6, R_A0, R_A3, 0);
        return rd;
    }
    case C64_IR_ADDRESS:
        rv_move(e, rd, a);
        return rd;
    case C64_IR_OFFSET:
        if (p->imm == c64_sign_extend(p->imm, 12))
            rv_addi(e, rd, a, (int)(int64_t)p->imm);
        else {
            rv_li(e, R_A0, p->imm);
            rv_alu(e, rd, 0, R_A0, a, 0);
        }
        return rd;
    default:
        e->status = C64_ERR_FORMAT;
        return R_A0;
    }
}
