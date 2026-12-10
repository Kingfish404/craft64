#include "ir/ir.h"

size_t c64_ir_successors(const c64_terminator *term, c64_guest_pc out[static 2]) {
    switch (term->tag) {
    case C64_FALLTHROUGH: out[0] = term->next; return 1;
    case C64_DIRECT: out[0] = term->target; return 1;
    case C64_CONDITIONAL:
    case C64_COMPARE_ZERO:
        out[0] = term->target;
        out[1] = term->next;
        return out[0].value == out[1].value ? 1 : 2;
    default: return 0;
    }
}
