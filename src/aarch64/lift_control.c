#include "aarch64/lift.h"

c64_terminator c64_lift_control(c64_builder *b, const c64_decoded *d) {
    c64_terminator t = {.next = {d->pc.value + 4}, .target = {c64_pc_target(d).value}};
    switch (d->info->form) {
    case C64_FORM_B26: t.tag = C64_DIRECT; break;
    case C64_FORM_BR_REG: {
        t.tag = C64_INDIRECT;
        t.value = c64_lift_read(b, d->rn);
        break;
    }
    case C64_FORM_CB19:
    case C64_FORM_TB14:
        t.tag = C64_COMPARE_ZERO;
        t.nonzero = d->info->opcode == C64_OP_CBNZ || d->info->opcode == C64_OP_TBNZ;
        t.value = c64_lift_read(b, d->rd);
        if (d->info->form == C64_FORM_TB14) {
            c64_ir_type type = c64_reg_type(d->rd);
            c64_value mask = c64_lift_const(b, type, UINT64_C(1) << d->bit_index);
            t.value = c64_lift_binary(b, C64_IR_AND, type, t.value, mask);
        }
        break;
    case C64_FORM_COND19:
        t.tag = C64_CONDITIONAL;
        t.condition = d->condition;
        break;
    case C64_FORM_SVC:
        t.tag = C64_SYSCALL;
        t.svc = (uint16_t)d->imm.value;
        t.target = d->pc;
        break;
    default: b->status = C64_ERR_INTERNAL; break;
    }
    if (d->info->effects & C64_EFFECT_LINK) {
        c64_value link = c64_lift_const(b, C64_I64, t.next.value);
        c64_lift_write(b, (c64_register){C64_REG_GPR, 30, 64}, link);
    }
    return t;
}
