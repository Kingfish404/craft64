#include "jit/rv64/rv64.h"
#include <string.h>

const uint8_t rv_core[32] = {[0] = 9,   [1] = 18,  [2] = 19,  [3] = 20,  [4] = 21,  [31] = 22,
                             [19] = 23, [20] = 24, [21] = 25, [22] = 26, [30] = 27, [23] = 30};

void rv_capsule_plan(rv_emitter *e, const c64_ir *u) {
    unsigned score[32] = {0};
    uint8_t *host = e->art->host;
    memcpy(host, rv_core, sizeof(rv_core));
    uint32_t writes = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        c64_helper h;
        if (u->origins[i].opcode != C64_OP_SIMD || !c64_helper_classify(u->origins[i].word, &h))
            continue;
        uint32_t rw = h.effects.read_gpr | h.effects.write_gpr;
        writes |= h.effects.write_gpr;
        while (rw) {
            unsigned g = (unsigned)__builtin_ctz(rw);
            ++score[g];
            rw &= rw - 1;
        }
    }
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE)
            ++score[p->reg];
        if (p->tag == C64_IR_WRITE)
            writes |= UINT32_C(1) << p->reg;
    }
    c64_guest_pc edges[2];
    size_t count = c64_ir_successors(&u->term, edges);
    bool loop = false;
    for (size_t i = 0; i < count; ++i)
        loop |= edges[i].value == u->entry.value;
    unsigned extra = 0;
    for (;;) {
        unsigned best = 32, high = 0;
        for (unsigned g = 0; g < 32; ++g)
            if (!host[g] && !rv_core[g] && score[g] > high) {
                best = g;
                high = score[g];
            }
        if (best == 32 || high < (loop ? 1u : 3u))
            break;
        unsigned r = 0;
        if (extra < 3)
            r = R_A5 + extra++;
        else {
            if (!loop && (u->instructions < 12 || high < 4))
                break;
            for (unsigned g = 0; g < 32; ++g)
                if (host[g] && host[g] == rv_core[g] && !score[g]) {
                    r = host[g];
                    host[g] = 0;
                    e->displaced |= UINT32_C(1) << g;
                    break;
                }
        }
        if (!r)
            break;
        host[best] = (uint8_t)r;
        e->local_mask |= UINT32_C(1) << best;
    }
    e->dirty = e->local_mask & writes;
    e->word_mask = !rv_has(e, C64_ZBA) && extra < 3;
}

void rv_capsule_transfer(rv_emitter *e, bool enter) {
    const uint8_t *host = e->art->host;
    uint32_t stores = enter ? e->displaced : e->dirty;
    uint32_t loads = enter ? e->local_mask : e->displaced;
    while (stores) {
        unsigned g = (unsigned)__builtin_ctz(stores);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), enter ? rv_core[g] : host[g], (int)g * 8));
        stores &= stores - 1;
    }
    while (loads) {
        unsigned g = (unsigned)__builtin_ctz(loads);
        rv_put(e, rv_i(RV_LOAD, enter ? host[g] : rv_core[g], 3, rv_ctx(e), (int)g * 8));
        loads &= loads - 1;
    }
    if (!enter && !rv_has(e, C64_ZBA) && !e->word_mask) {
        rv_addi(e, R_A7, 0, -1);
        rv_shift_i(e, R_A7, R_A7, 32, C64_SHIFT_LSR);
    }
}
