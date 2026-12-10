#include "aarch64/lift.h"

static c64_value alu(c64_builder *b, const c64_decoded *d, c64_ir_type t, c64_value a) {
    c64_operand_form form = d->info->form;
    c64_value rhs;
    if (form == C64_FORM_EXT)
        rhs = c64_lift_extended(b, d, t);
    else if (form == C64_FORM_ARITH_SHIFT || form == C64_FORM_LOGIC_SHIFT) {
        rhs = c64_lift_read(b, d->rm);
        if (d->amount)
            rhs = c64_ir_emit(b, (c64_ir_op){.tag = (c64_ir_tag)(C64_IR_LSL + (unsigned)d->shift),
                                             .type = t,
                                             .a = rhs,
                                             .imm = d->amount});
        if (d->inverted) {
            c64_value ones = c64_lift_const(b, t, UINT64_MAX);
            rhs = c64_lift_binary(b, C64_IR_XOR, t, rhs, ones);
        }
    } else
        rhs = c64_lift_const(b, t, d->imm.value);

    bool logical = form == C64_FORM_LOGIC_IMM || form == C64_FORM_LOGIC_SHIFT;
    bool sub = (d->word & (1u << 30)) != 0;
    const c64_ir_tag bit_ops[] = {C64_IR_AND, C64_IR_OR, C64_IR_XOR, C64_IR_AND};
    c64_ir_tag tag = logical ? bit_ops[(d->word >> 29) & 3] : (sub ? C64_IR_SUB : C64_IR_ADD);
    c64_value result = c64_lift_binary(b, tag, t, a, rhs);
    if (d->info->effects & C64_EFFECT_WFLAGS) {
        if (logical)
            c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_LOGIC_FLAGS, .type = t, .a = result});
        else if (!sub && form != C64_FORM_EXT && form != C64_FORM_ARITH_SHIFT) {
            unsigned w = c64_ir_width(t);
            uint64_t imm = d->imm.value & c64_low_mask(w);
            if (imm && imm != (UINT64_C(1) << (w - 1))) {
                c64_value neg = c64_lift_const(b, t, (uint64_t)(0 - imm));
                c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_FLAGS,
                                           .type = t,
                                           .a = a,
                                           .b = neg,
                                           .c = result,
                                           .mode = 1});
            } else {
                c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_FLAGS,
                                           .type = t,
                                           .a = a,
                                           .b = rhs,
                                           .c = result,
                                           .mode = 0});
            }
        } else
            c64_ir_emit(
                b, (c64_ir_op){
                       .tag = C64_IR_FLAGS, .type = t, .a = a, .b = rhs, .c = result, .mode = sub});
    }
    return result;
}

static c64_value multiply(c64_builder *b, const c64_decoded *d, c64_ir_type t, c64_value a) {
    c64_value rhs = c64_lift_read(b, d->rm);
    if (d->info->form == C64_FORM_LONG_MUL) {
        bool sign = d->info->opcode == C64_OP_SMADDL || d->info->opcode == C64_OP_SMSUBL;
        c64_ir_op ext = {.tag = C64_IR_EXTEND, .type = t, .bits = 32, .mode = sign, .a = a};
        a = c64_ir_emit(b, ext);
        ext.a = rhs;
        rhs = c64_ir_emit(b, ext);
    }
    c64_value product = c64_lift_binary(b, C64_IR_MUL, t, a, rhs);
    if (!(d->word & 0x8000) && d->ra.role == C64_REG_ZR)
        return product;
    c64_value acc = c64_lift_read(b, d->ra);
    return c64_lift_binary(b, (d->word & 0x8000) ? C64_IR_SUB : C64_IR_ADD, t, acc, product);
}

void c64_lift_integer(c64_builder *b, const c64_decoded *d) {
    c64_opcode op = d->info->opcode;
    c64_ir_type t = c64_reg_type(d->rd);
    c64_value a = d->rn.role != C64_REG_NONE ? c64_lift_read(b, d->rn) : 0;
    c64_value result;
    switch (d->info->form) {
    case C64_FORM_PC21: result = c64_lift_const(b, t, c64_pc_target(d).value); break;
    case C64_FORM_WIDE:
        result = c64_lift_const(b, t, d->imm.value);
        if (op == C64_OP_MOVK) {
            c64_value old = c64_lift_read(b, d->rd);
            c64_value keep = c64_lift_const(b, t, ~(UINT64_C(0xffff) << d->imm.shift));
            old = c64_lift_binary(b, C64_IR_AND, t, old, keep);
            result = c64_lift_binary(b, C64_IR_OR, t, old, result);
        }
        break;
    case C64_FORM_ADD_IMM:
    case C64_FORM_EXT:
    case C64_FORM_ARITH_SHIFT:
    case C64_FORM_LOGIC_IMM:
    case C64_FORM_LOGIC_SHIFT: result = alu(b, d, t, a); break;
    case C64_FORM_BITFIELD: {
        c64_ir_op field = {.tag = C64_IR_BITFIELD, .type = t, .a = a, .imm = d->immr, .bits = d->imms};
        if (op == C64_OP_BFM) {
            field.mode = C64_FIELD_INSERT;
            field.b = c64_lift_read(b, d->rd);
        }
        if (op == C64_OP_SBFM)
            field.mode = C64_FIELD_SIGNED;
        result = c64_ir_emit(b, field);
        break;
    }
    case C64_FORM_EXTRACT: {
        result = c64_lift_read(b, d->rm);
        if (d->imm.value) {
            a = c64_ir_emit(
                b, (c64_ir_op){
                       .tag = C64_IR_LSL, .type = t, .a = a, .imm = c64_ir_width(t) - d->imm.value});
            result = c64_ir_emit(
                b, (c64_ir_op){.tag = C64_IR_LSR, .type = t, .a = result, .imm = d->imm.value});
            result = c64_lift_binary(b, C64_IR_OR, t, a, result);
        }
        break;
    }
    case C64_FORM_COMPARE: {
        t = c64_reg_type(d->rn);
        c64_value rhs =
            d->rm.role != C64_REG_NONE ? c64_lift_read(b, d->rm) : c64_lift_const(b, t, d->imm.value);
        result = c64_lift_binary(b, d->subtract ? C64_IR_SUB : C64_IR_ADD, t, a, rhs);
        c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_COND_FLAGS,
                                   .type = t,
                                   .a = a,
                                   .b = rhs,
                                   .c = result,
                                   .mode = d->subtract,
                                   .condition = d->condition,
                                   .fallback = d->fallback_nzcv});
        return;
    }
    case C64_FORM_SELECT: {
        c64_value rhs = c64_lift_read(b, d->rm);
        result = c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_SELECT,
                                            .type = t,
                                            .a = a,
                                            .b = rhs,
                                            .condition = d->condition,
                                            .mode = (uint8_t)d->select_kind});
        break;
    }
    case C64_FORM_MUL:
    case C64_FORM_LONG_MUL: result = multiply(b, d, t, a); break;
    case C64_FORM_UNARY:
        result = c64_ir_emit(
            b,
            (c64_ir_op){.tag = C64_IR_UNARY, .type = t, .a = a, .mode = (uint8_t)(op - C64_OP_RBIT)});
        break;
    case C64_FORM_BINARY: {
        c64_ir_op p = {.type = t, .a = a, .b = c64_lift_read(b, d->rm)};
        if (op == C64_OP_UMULH || op == C64_OP_SMULH) {
            p.tag = C64_IR_MUL_HIGH;
            p.mode = op == C64_OP_SMULH;
        } else if (op == C64_OP_SDIV || op == C64_OP_UDIV) {
            p.tag = C64_IR_DIV;
            p.mode = op == C64_OP_SDIV;
        } else {
            p.tag = C64_IR_SHIFT;
            p.mode = (uint8_t)(op - C64_OP_LSLV);
        }
        result = c64_ir_emit(b, p);
        break;
    }
    default: b->status = C64_ERR_UNSUPPORTED; return;
    }
    c64_lift_write(b, d->rd, result);
}
