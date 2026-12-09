#include "jit/frontend.h"
#include <string.h>

bool c64_jit_decode(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile, c64_decoded *d) {
    c64_helper h;
    return c64_jit_decode_tier(pc, word, profile, 0, d, &h);
}
bool c64_jit_decode_tier(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile, unsigned flags,
                         c64_decoded *d, c64_helper *h) {
    if (c64_helper_classify(word, h) && h->id != C64_H_HINT) {
        bool atomic_ok = rv_atomic_form(h, flags);
        bool vector_ok = (flags & (C64_CHAIN | C64_RVV)) == (C64_CHAIN | C64_RVV) && rv_vector_form(h);
        if ((!atomic_ok && !vector_ok) || !c64_profile_supports(profile, h->features))
            return false;
        *d = (c64_decoded){.pc = pc, .word = word, .info = c64_opcode_metadata(C64_OP_SIMD)};
        return true;
    }
    return c64_decode(pc, word, profile, d) == C64_DECODED;
}

/* Stitch verified one-instruction units without exposing any executor memory
   to selection. The builder renumbers effects and values in guest order. */
c64_status c64_jit_lower(const c64_frozen *r, c64_artifact *out, c64_guest_pc successors[2],
                           unsigned *count, bool seal) {
    if (!r || !out || !count || !successors || !r->key.count || r->key.count > C64_BLOCK_INSNS)
        return C64_ERR_ARGUMENT;
    alignas(c64_ir_op) uint8_t storage[RV_VALUES * (sizeof(c64_ir_op) + sizeof(uint32_t)) +
                                       C64_BLOCK_INSNS * sizeof(c64_origin) + 16];
    c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
    c64_ir unit;
    c64_builder builder;
    c64_status st = c64_ir_begin(&builder, &unit, &arena, r->key.pc, r->key.count, 24 * r->key.count);
    if (st != C64_OK)
        return st;
    unit.trace = (r->key.flags & C64_CHAIN) != 0;
    unit.profile = r->profile;
    unit.libc_thunk = r->libc_thunk;
    c64_terminator term = {0};
    c64_guest_pc pc = r->key.pc;
    for (uint32_t i = 0; i < r->key.count; ++i) {
        c64_decoded decoded;
        c64_helper h;
        if (!c64_jit_decode_tier(pc, r->key.source[i], &r->profile, r->key.flags, &decoded, &h))
            return C64_ERR_UNSUPPORTED;
        if (decoded.info->opcode == C64_OP_SIMD)
            ++unit.vector_prefix;
        builder.origin = i;
        term = c64_lift_append(&builder, &decoded);
        if (i + 1 < r->key.count && (term.tag == C64_COMPARE_ZERO || term.tag == C64_CONDITIONAL)) {
            c64_ir_type ty = term.tag == C64_COMPARE_ZERO
                                 ? unit.ops[unit.definitions[term.value - 1]].type
                                 : C64_I64;
            c64_ir_emit(&builder,
                        (c64_ir_op){.tag = C64_IR_SIDE_EXIT,
                                    .type = ty,
                                    .a = term.tag == C64_COMPARE_ZERO ? term.value : 0,
                                    .imm = term.target.value,
                                    .mode = term.tag == C64_CONDITIONAL ? 0u : term.nonzero ? 2u : 1u,
                                    .condition = term.condition});
        }
        pc = c64_trace_next(pc, r->key.source[i]);
    }
    st = c64_ir_end(&builder, term);
    if (st != C64_OK)
        return st;
#ifndef NDEBUG
    if (c64_ir_verify(&unit) != C64_VERIFY_OK)
        return C64_ERR_FORMAT;
#endif
    c64_region_forward(&unit);
    c64_ir_fold(&unit);
    *count = (unsigned)c64_ir_successors(&term, successors);
    out->key = r->key;
    return rv_lower(&unit, out, seal);
}

c64_status c64_jit_compile(const c64_frozen *r, c64_artifact *out, c64_guest_pc successors[2],
                           unsigned *count) {
    return c64_jit_lower(r, out, successors, count, true);
}

/* The baseline ABI has a deterministic lowering for every admitted source
   block. Bind executable bytes to that lowering even for rehashed wire input.
   The guest features affecting helper availability do not change scalar IR. */
bool c64_baseline_matches(const c64_artifact *a) {
    c64_frozen request = {.key = a->key, .profile = c64_profile_default()};
    c64_guest_pc successors[2];
    unsigned count;
    if (a->key.flags & C64_RVV)
        request.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
    c64_artifact expected;
    return c64_jit_compile(&request, &expected, successors, &count) == C64_OK &&
           !memcmp(expected.digest.bytes, a->digest.bytes, sizeof(a->digest.bytes));
}
