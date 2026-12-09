#include "ir/ir.h"
#include "aarch64/helpers.h"

/* Forward guest state through a single-entry trace. A W import observes
   only the low word. A W write defines both architectural views. */
void c64_region_forward(c64_ir *u) {
    c64_value state[32] = {0};
    bool full[32] = {0};
    uint32_t scanned = 0;
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_ir_op *p = &u->ops[i];
        while (scanned < p->origin) {
            if (u->origins[scanned].opcode == C64_OP_SIMD) {
                c64_helper h;
                if (c64_helper_classify(u->origins[scanned].word, &h)) {
                    uint32_t writes = h.effects.write_gpr;
                    while (writes) {
                        unsigned g = (unsigned)__builtin_ctz(writes);
                        state[g] = 0;
                        full[g] = false;
                        writes &= writes - 1;
                    }
                }
            }
            ++scanned;
        }
        if (p->tag != C64_IR_IMPORT && p->tag != C64_IR_WRITE)
            continue;
        unsigned reg = p->reg;
        if (p->tag == C64_IR_WRITE) {
            state[reg] = p->a;
            full[reg] = true;
        } else if (state[reg] && (full[reg] || p->type == C64_I32)) {
            c64_ir_type src = u->ops[u->definitions[state[reg] - 1]].type;
            p->tag = C64_IR_EXTEND;
            p->a = state[reg];
            p->bits = (uint8_t)(src == C64_I32 || p->type == C64_I32 ? 32 : 64);
        } else {
            state[reg] = p->dst;
            full[reg] = p->type == C64_I64;
        }
    }
}
