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
static void bitfield(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b) {
    unsigned width = c64_ir_width(p->type), rotate = (unsigned)p->imm;
    unsigned from = rotate > p->bits ? 0 : rotate, to = rotate > p->bits ? width - rotate : 0;
    unsigned length = p->bits - from + 1;
    unsigned result = R_A0;
    if (p->mode != C64_FIELD_INSERT && e->locations[p->dst - 1] > 0)
        result = (unsigned)e->locations[p->dst - 1];
    if (from && p->bits + 1u == width && p->mode != C64_FIELD_INSERT) {
        bool sign = p->mode == C64_FIELD_SIGNED;
        rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, result, 5, a, (int)from + (sign ? 1024 : 0)));
    } else if (!from && to && p->mode == C64_FIELD_UNSIGNED && length + to == width) {
        rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, result, 1, a, (int)to));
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
        rv_alu(e, R_A0, 6, R_A0, R_A3, 0);
    }
}

void rv_integer(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b) {
    unsigned width = c64_ir_width(p->type);
    switch (p->tag) {
    case C64_IR_CONST:
        rv_li(e, R_A0, p->imm);
        break;
    case C64_IR_ADD:
        rv_alu(e, R_A0, 0, a, b, 0);
        break;
    case C64_IR_SUB:
        rv_alu(e, R_A0, 0, a, b, 32);
        break;
    case C64_IR_MUL:
        rv_alu(e, R_A0, 0, a, b, 1);
        break;
    case C64_IR_MUL_HIGH:
        rv_alu(e, R_A0, p->mode ? 1u : 3u, a, b, 1);
        break;
    case C64_IR_AND:
        rv_alu(e, R_A0, 7, a, b, 0);
        break;
    case C64_IR_OR:
        rv_alu(e, R_A0, 6, a, b, 0);
        break;
    case C64_IR_XOR:
        rv_alu(e, R_A0, 4, a, b, 0);
        break;
    case C64_IR_LSL:
    case C64_IR_LSR:
    case C64_IR_ASR:
    case C64_IR_ROR:
        if (p->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) {
            rv_put(e, rv_scalar(width == 32 ? RV_RORIW : RV_RORI, R_A0, a, (unsigned)p->imm));
        } else if (p->tag == C64_IR_ROR) {
            rv_li(e, R_A4, p->imm);
            shift(e, a, R_A4, width, C64_SHIFT_ROR);
        } else {
            unsigned func = p->tag == C64_IR_LSL ? 1u : 5u;
            rv_put(e, rv_i(width == 32 && (p->tag == C64_IR_ASR || p->tag == C64_IR_LSR) ? RV_IMMW : RV_IMM, R_A0, func, a,
                           (int)p->imm + (p->tag == C64_IR_ASR ? 1024 : 0)));
        }
        break;
    case C64_IR_SHIFT:
        shift(e, a, b, width, p->mode);
        break;
    case C64_IR_DIV: {
        rv_li(e, R_A0, 0);
        uint32_t zero = rv_edge(e, rv_b(0, b, 0, 0));
        rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, R_A0, p->mode ? 4u : 5u, a, b, 1));
        rv_bind(e, zero, rv_offset(e));
        break;
    }
    case C64_IR_UNARY:
        unary(e, a, width, p->mode);
        break;
    case C64_IR_EXTEND:
        rv_extend(e, R_A0, a, p->bits, p->mode != 0);
        break;
    case C64_IR_BITFIELD:
        bitfield(e, p, a, b);
        break;
    case C64_IR_SELECT: {
        uint32_t op = (uint32_t)(p - e->unit->ops);
        if (e->side_flag[op] > 0)
            rv_compare_predicate(e, &e->unit->ops[e->side_flag[op] - 1], p->condition);
        else
            rv_predicate(e, p->condition);
        if (p->mode == C64_INCREMENT && a == b) {
            rv_put(e, rv_i(RV_IMM, R_A0, 4, rv_bool(e), 1));
            if (a)
                rv_alu(e, R_A0, 0, a, R_A0, 0);
            break;
        }
        if (p->mode == C64_INVERT && !a && !b) {
            rv_addi(e, R_A0, rv_bool(e), -1);
            break;
        }
        if (p->mode == C64_SELECT && rv_has(e, C64_ZICOND) && (!a || !b)) {
            rv_put(e, rv_scalar(a ? RV_CZERO_EQZ : RV_CZERO_NEZ, R_A0, a ? a : b, rv_bool(e)));
            break;
        }
        uint32_t yes = UINT32_MAX;
        if (!rv_has(e, C64_ZICOND)) {
            rv_move(e, R_A0, a);
            yes = rv_edge(e, rv_b(1, rv_bool(e), 0, 0));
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
        if (rv_has(e, C64_ZICOND)) {
            rv_put(e, rv_scalar(RV_CZERO_NEZ, R_A0, R_A0, rv_bool(e)));
            rv_put(e, rv_scalar(RV_CZERO_EQZ, R_A3, a, rv_bool(e)));
            rv_alu(e, R_A0, 6, R_A0, R_A3, 0);
        }
        rv_bind(e, yes, rv_offset(e));
        break;
    }
    case C64_IR_ADDRESS:
        rv_move(e, R_A0, a);
        break;
    case C64_IR_OFFSET:
        if (p->imm == c64_sign_extend(p->imm, 12))
            rv_addi(e, R_A0, a, (int)(int64_t)p->imm);
        else {
            rv_li(e, R_A0, p->imm);
            rv_alu(e, R_A0, 0, R_A0, a, 0);
        }
        break;
    default:
        e->status = C64_ERR_FORMAT;
        break;
    }
}
