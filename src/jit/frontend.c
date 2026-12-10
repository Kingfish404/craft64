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
    uint32_t cap = 24 * r->key.count;
    if (cap > RV_VALUES)
        cap = RV_VALUES;
    c64_status st = c64_ir_begin(&builder, &unit, &arena, r->key.pc, r->key.count, cap);
    if (st != C64_OK)
        return st;
    unit.trace = (r->key.flags & C64_CHAIN) != 0;
    unit.profile = r->profile;
    unit.libc_thunk = r->libc_thunk;
    c64_terminator term = {0};
    c64_guest_pc pc = r->key.pc;
    /* Hoist live-in 64-bit GPR imports read inside diamond-branch regions and
       reused afterward so plan_diamonds sees their definition before the branch. */
    if (unit.trace && !r->key.exact && (r->key.flags & C64_OPEN_BUDGET) && r->key.count >= 4) {
        c64_guest_pc pcs[C64_BLOCK_INSNS];
        c64_guest_pc scan_pc = r->key.pc;
        uint64_t scan_lr = 0;
        for (uint32_t k = 0; k < r->key.count; ++k) {
            pcs[k] = scan_pc;
            scan_pc = c64_trace_step(scan_pc, r->key.source[k], &scan_lr);
        }
        uint32_t first_diamond = UINT32_MAX;
        bool has_simd = false;
        uint32_t written = 0, pre_read = 0, hoist_mask = 0;
        uint8_t post_reads[32] = {0};
        for (uint32_t k = 0; k < r->key.count; ++k) {
            c64_decoded d;
            c64_helper h;
            if (!c64_jit_decode_tier(pcs[k], r->key.source[k], &r->profile, r->key.flags, &d, &h)) {
                has_simd = true;
                break;
            }
            if (d.info->opcode == C64_OP_SIMD) {
                has_simd = true;
                break;
            }
            if (first_diamond == UINT32_MAX && (d.info->effects & C64_EFFECT_FLOW) &&
                (d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
                 d.info->form == C64_FORM_COND19)) {
                uint64_t tgt = c64_pc_target(&d).value;
                for (uint32_t j = k + 2; j < r->key.count; ++j)
                    if (pcs[j].value == tgt) {
                        first_diamond = k;
                        break;
                    }
            }
            const c64_register rregs[3] = {d.rn, d.rm, d.ra};
            for (unsigned ri = 0; ri < 3; ++ri) {
                if (rregs[ri].role == C64_REG_GPR && rregs[ri].index < 31 && rregs[ri].width == 64) {
                    uint32_t bit = UINT32_C(1) << rregs[ri].index;
                    if (first_diamond == UINT32_MAX)
                        pre_read |= bit;
                    else if (!(written & bit) && !(pre_read & bit)) {
                        if (++post_reads[rregs[ri].index] >= 2)
                            hoist_mask |= bit;
                    }
                }
            }
            bool reads_rd = (d.info->effects & C64_EFFECT_WRITE) != 0 ||
                            d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
                            d.info->opcode == C64_OP_MOVK || d.info->opcode == C64_OP_BFM;
            if (!reads_rd && !(d.info->effects & C64_EFFECT_FLOW)) {
                if (d.rd.role == C64_REG_GPR && d.rd.index < 31)
                    written |= UINT32_C(1) << d.rd.index;
                if (d.rt2.role == C64_REG_GPR && d.rt2.index < 31)
                    written |= UINT32_C(1) << d.rt2.index;
            }
            if (d.info->form == C64_FORM_SINGLE || d.info->form == C64_FORM_PAIR) {
                if (d.address_mode == C64_ADDR_PRE || d.address_mode == C64_ADDR_POST)
                    if (d.rn.role == C64_REG_GPR && d.rn.index < 31)
                        written |= UINT32_C(1) << d.rn.index;
            }
        }
        if (!has_simd && hoist_mask) {
            builder.origin = 0;
            unsigned emitted = 0;
            while (hoist_mask && emitted < 6) {
                unsigned g = (unsigned)__builtin_ctz(hoist_mask);
                hoist_mask &= hoist_mask - 1;
                (void)c64_lift_read(&builder, (c64_register){C64_REG_GPR, (uint8_t)g, 64});
                ++emitted;
            }
        }
    }
    uint64_t trace_lr = 0;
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
            /* If-convert short forward conditional skip over 1..4 pure ALU ops
               (e.g. aha-mont64 modular reduction) into branchless Zicond SELECTs. */
            bool if_converted = false;
            if (!r->key.exact && (r->key.flags & C64_OPEN_BUDGET) &&
                (r->key.flags & C64_ZICOND) && term.tag == C64_CONDITIONAL &&
                term.condition < C64_AL && term.target.value > pc.value + 4) {
                bool after_ccmp = false;
                for (uint32_t j = unit.count; j > 0; --j) {
                    c64_ir_tag tg = unit.ops[j - 1].tag;
                    if (tg == C64_IR_COND_FLAGS) {
                        after_ccmp = true;
                        break;
                    }
                    if (tg == C64_IR_FLAGS || tg == C64_IR_LOGIC_FLAGS)
                        break;
                }
                uint64_t diff = term.target.value - (pc.value + 4);
                if (!after_ccmp && (diff & 3) == 0 && diff >= 4 && diff <= 16) {
                    uint32_t skip = (uint32_t)(diff / 4);
                    if (i + skip < r->key.count) {
                        c64_decoded body[4];
                        c64_guest_pc spc = {pc.value + 4};
                        uint32_t wmask = 0;
                        bool pure = true;
                        for (uint32_t k = 0; k < skip; ++k) {
                            c64_helper sh;
                            if (!c64_jit_decode_tier(spc, r->key.source[i + 1 + k], &r->profile,
                                                     r->key.flags, &body[k], &sh) ||
                                body[k].info->opcode == C64_OP_SIMD ||
                                (body[k].info->effects &
                                 (C64_EFFECT_FLOW | C64_EFFECT_READ | C64_EFFECT_WRITE |
                                  C64_EFFECT_WFLAGS | C64_EFFECT_RFLAGS))) {
                                pure = false;
                                break;
                            }
                            if (body[k].rd.role == C64_REG_GPR && body[k].rd.index < 31)
                                wmask |= UINT32_C(1) << body[k].rd.index;
                            else if (body[k].rd.role != C64_REG_ZR) {
                                pure = false;
                                break;
                            }
                            spc = c64_trace_next(spc, r->key.source[i + 1 + k]);
                        }
                        if (pure && wmask && spc.value == term.target.value) {
                            c64_value old_v[31] = {0};
                            uint32_t m = wmask;
                            while (m) {
                                unsigned g = (unsigned)__builtin_ctz(m);
                                old_v[g] = c64_lift_read(
                                    &builder, (c64_register){C64_REG_GPR, (uint8_t)g, 64});
                                m &= m - 1;
                            }
                            c64_condition skip_cond = term.condition;
                            c64_guest_pc join_pc = term.target;
                            for (uint32_t k = 0; k < skip; ++k) {
                                builder.origin = i + 1 + k;
                                term = c64_lift_append(&builder, &body[k]);
                            }
                            m = wmask;
                            uint64_t skip_credit = skip;
                            while (m) {
                                unsigned g = (unsigned)__builtin_ctz(m);
                                c64_register reg = {C64_REG_GPR, (uint8_t)g, 64};
                                c64_value cur_v = c64_lift_read(&builder, reg);
                                c64_value sel = c64_ir_emit(
                                    &builder,
                                    (c64_ir_op){.tag = C64_IR_SELECT,
                                                .type = C64_I64,
                                                .a = old_v[g],
                                                .b = cur_v,
                                                .imm = skip_credit,
                                                .condition = skip_cond,
                                                .mode = C64_SELECT});
                                skip_credit = 0;
                                c64_lift_write(&builder, reg, sel);
                                m &= m - 1;
                            }
                            i += skip;
                            pc = join_pc;
                            if_converted = true;
                        }
                    }
                }
            }
            if (!if_converted) {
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
                pc = c64_trace_step(pc, r->key.source[i], &trace_lr);
            }
            continue;
        }
        pc = c64_trace_step(pc, r->key.source[i], &trace_lr);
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
