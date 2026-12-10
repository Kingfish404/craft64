#include "ir/ir.h"

void c64_ir_last_uses(const c64_ir *u, uint32_t *last) {
    for (uint32_t n = 0; n < u->count; ++n) {
        const c64_ir_op *op = &u->ops[n];
        if (op->dst)
            last[op->dst - 1] = n;
        const c64_value inputs[] = {op->a, op->b, op->c};
        for (unsigned i = 0; i < c64_ir_arity(op); ++i)
            last[inputs[i] - 1] = n;
    }
    if (u->term.value)
        last[u->term.value - 1] = u->count;
}

bool c64_ir_flags_killed_mem(const c64_ir *u, bool ignore_mem) {
    for (uint32_t i = 0; i < u->count; ++i) {
        switch (u->ops[i].tag) {
        case C64_IR_FLAGS:
        case C64_IR_LOGIC_FLAGS:
            return true;
        case C64_IR_LOAD:
        case C64_IR_STORE:
            if (!ignore_mem)
                return false;
            break;
        case C64_IR_COND_FLAGS:
        case C64_IR_SELECT:
        case C64_IR_SIDE_EXIT:
            return false;
        default:
            break;
        }
    }
    return false;
}

bool c64_ir_flags_killed(const c64_ir *u) {
    return c64_ir_flags_killed_mem(u, false);
}

void c64_ir_dead_flags(const c64_ir *u, bool *dead) {
    bool live = true;
    uint32_t simd = u->instructions;
    for (uint32_t i = u->count; i--;) {
        const c64_ir_op *p = &u->ops[i];
        while (u->vector_prefix && simd > p->origin + 1) {
            --simd;
            if (u->origins[simd].opcode == C64_OP_SIMD)
                live = true;
        }
        if (p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS || p->tag == C64_IR_COND_FLAGS) {
            dead[i] = !live;
            live = live && p->tag == C64_IR_COND_FLAGS;
        } else if (p->tag == C64_IR_SELECT || p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE ||
                   p->tag == C64_IR_SIDE_EXIT)
            live = true;
    }
}
