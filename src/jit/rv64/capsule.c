#include "jit/rv64/rv64.h"
#include <string.h>

const uint8_t rv_core[32] = {[0] = 9,   [1] = 18,  [2] = 19,  [3] = 20,  [4] = 21,  [5] = 15,
                             [6] = 16,  [31] = 22, [19] = 23, [20] = 24, [21] = 25, [22] = 26,
                             [30] = 27, [23] = 30};

void rv_capsule_plan(rv_emitter *e, const c64_ir *u) {
    unsigned score[32] = {0}, pre_score[32] = {0};
    uint8_t *host = e->art->host;
    memcpy(host, rv_core, sizeof(rv_core));
    uint32_t writes = 0, read_before_write = 0;
    uint32_t first_side_origin = u->instructions;
    bool has_side = false;
    for (uint32_t i = 0; i < u->count; ++i)
        if (u->ops[i].tag == C64_IR_SIDE_EXIT) {
            first_side_origin = u->ops[i].origin;
            has_side = true;
            break;
        }
    for (uint32_t i = 0; i < u->instructions; ++i) {
        c64_helper h;
        if (u->origins[i].opcode != C64_OP_SIMD || !c64_helper_classify(u->origins[i].word, &h))
            continue;
        uint32_t rw = h.effects.read_gpr | h.effects.write_gpr;
        read_before_write |= rw; /* Conservative when SIMD/atomics are present. */
        writes |= h.effects.write_gpr;
        while (rw) {
            unsigned g = (unsigned)__builtin_ctz(rw);
            ++score[g];
            if (i < first_side_origin)
                ++pre_score[g];
            rw &= rw - 1;
        }
    }
    uint32_t seen_write = 0;
    bool past_side = false;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) {
            ++score[p->reg];
            if (!past_side)
                ++pre_score[p->reg];
        }
        if (p->tag == C64_IR_IMPORT) {
            uint32_t bit = UINT32_C(1) << p->reg;
            if (!(seen_write & bit))
                read_before_write |= bit;
        } else if (p->tag == C64_IR_WRITE) {
            uint32_t bit = UINT32_C(1) << p->reg;
            writes |= bit;
            seen_write |= bit;
        } else if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE || p->tag == C64_IR_SIDE_EXIT) {
            /* Before a faultable memory op or side exit, any register not yet
               unconditionally written must hold its entry value. */
            read_before_write |= ~seen_write;
            if (p->tag == C64_IR_SIDE_EXIT)
                past_side = true;
        }
    }
    bool loop = (u->term.tag == C64_DIRECT || u->term.tag == C64_CONDITIONAL ||
                 u->term.tag == C64_COMPARE_ZERO) &&
                u->term.target.value == u->entry.value;
    unsigned extra = 0;
    unsigned max_extra = rv_skip_budget(e) ? 2u : 1u;
    for (;;) {
        unsigned best = 32, high = 0;
        for (unsigned g = 0; g < 32; ++g)
            if (!host[g] && !rv_core[g] && score[g] > high &&
                (loop || !has_side || pre_score[g] > 0)) {
                best = g;
                high = score[g];
            }
        if (best == 32 || high < (loop ? 1u : 3u))
            break;
        unsigned r = 0;
        if (extra < max_extra) {
            if (!rv_has(e, C64_ZBA) && rv_skip_budget(e))
                r = extra == 0 ? R_T3 : R_A7;
            else
                r = extra == 0 ? R_A7 : R_T3;
            ++extra;
        } else {
            if (!loop && (u->instructions < 12 || high < 4))
                break;
            unsigned victim = 32;
            for (unsigned g = 0; g < 32; ++g)
                if (host[g] && host[g] == rv_core[g] && !score[g]) {
                    victim = g;
                    break;
                }
            if (victim == 32 && (loop || u->instructions >= 24)) {
                unsigned best_sc = UINT32_MAX;
                for (unsigned g = 0; g < 31; ++g)
                    if (host[g] && host[g] == rv_core[g] && score[g] < best_sc &&
                        ((loop || u->instructions >= 64) ? high >= score[g] * 2u + 4u
                                                         : (score[g] <= 1u && high >= 6u))) {
                        best_sc = score[g];
                        victim = g;
                    }
            }
            if (victim < 32) {
                r = host[victim];
                host[victim] = 0;
                e->displaced |= UINT32_C(1) << victim;
            }
        }
        if (!r)
            break;
        host[best] = (uint8_t)r;
        e->local_mask |= UINT32_C(1) << best;
    }
    e->dirty = e->local_mask & writes;
    e->local_load_mask = e->local_mask & read_before_write;
    e->word_mask = !rv_has(e, C64_ZBA) && (rv_skip_budget(e) ? extra < 2 : extra < 1);
}

void rv_capsule_exit(rv_emitter *e, uint32_t dirty_mask) {
    const uint8_t *host = e->art->host;
    uint32_t stores = e->dirty & dirty_mask;
    uint32_t loads = e->displaced;
    while (stores) {
        unsigned g = (unsigned)__builtin_ctz(stores);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), host[g], (int)g * 8));
        stores &= stores - 1;
    }
    while (loads) {
        unsigned g = (unsigned)__builtin_ctz(loads);
        rv_put(e, rv_i(RV_LOAD, rv_core[g], 3, rv_ctx(e), (int)g * 8));
        loads &= loads - 1;
    }
    if (!rv_has(e, C64_ZBA) && !e->word_mask) {
        rv_addi(e, R_A7, 0, -1);
        rv_shift_i(e, R_A7, R_A7, 32, C64_SHIFT_LSR);
    }
}

void rv_capsule_transfer(rv_emitter *e, bool enter) {
    if (!enter) {
        rv_capsule_exit(e, ~UINT32_C(0));
        return;
    }
    const uint8_t *host = e->art->host;
    uint32_t stores = e->displaced;
    uint32_t loads = e->local_load_mask;
    while (stores) {
        unsigned g = (unsigned)__builtin_ctz(stores);
        rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), rv_core[g], (int)g * 8));
        stores &= stores - 1;
    }
    while (loads) {
        unsigned g = (unsigned)__builtin_ctz(loads);
        rv_put(e, rv_i(RV_LOAD, host[g], 3, rv_ctx(e), (int)g * 8));
        loads &= loads - 1;
    }
}
