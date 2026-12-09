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


/* Unknown successors and cycles with no dominating overwrite keep NZCV live.
   Admission still preserves flags on budget, generation and link misses. */
void c64_cfg_liveness(c64_cfg_node *nodes, unsigned count) {
    if (count > C64_CFG_LIMIT)
        return;
    uint32_t successors[C64_CFG_LIMIT] = {0}, dead = 0;
    bool complete[C64_CFG_LIMIT] = {0};
    for (unsigned i = 0; i < count; ++i) {
        complete[i] = nodes[i].count != 0;
        if (nodes[i].kills_flags)
            dead |= UINT32_C(1) << i;
        for (unsigned s = 0; s < nodes[i].count; ++s) {
            unsigned j = 0;
            while (j < count && nodes[j].pc.value != nodes[i].successor[s].value)
                ++j;
            if (j == count)
                complete[i] = false;
            else {
                successors[i] |= UINT32_C(1) << j;
                nodes[j].predecessors |= UINT32_C(1) << i;
            }
        }
    }
    uint32_t previous;
    do {
        previous = dead;
        for (unsigned i = 0; i < count; ++i)
            if (!nodes[i].reads_flags && complete[i] && !(successors[i] & ~dead))
                dead |= UINT32_C(1) << i;
    } while (previous != dead);
    for (unsigned j = 0; j < count; ++j) {
        if (!((dead >> j) & 1))
            continue;
        for (unsigned i = 0; i < count; ++i) {
            if (!((nodes[j].predecessors >> i) & 1))
                continue;
            for (unsigned s = 0; s < nodes[i].count; ++s)
                if (nodes[i].successor[s].value == nodes[j].pc.value)
                    nodes[i].dead_edges |= (uint8_t)(1u << s);
        }
    }
}
