#include "ir/ir.h"
#include "aarch64/helpers.h"
#include "base/checked.h"

static c64_verify_result verify_op(const c64_ir *u, const c64_ir_op *p, uint32_t seen) {
    if (p->tag < C64_IR_CONST || p->tag > C64_IR_SIDE_EXIT)
        return C64_VERIFY_OPERAND;
    if ((unsigned)p->type > C64_ADDRESS)
        return C64_VERIFY_TYPE;
    c64_value inputs[] = {p->a, p->b, p->c};
    c64_ir_type types[3] = {p->type, p->type, p->type};
    unsigned arity = c64_ir_arity(p);
    for (unsigned i = 0; i < 3; ++i) {
        if (i >= arity) {
            if (inputs[i])
                return C64_VERIFY_OPERAND;
            continue;
        }
        if (!inputs[i] || inputs[i] > seen)
            return C64_VERIFY_VALUE;
        types[i] = u->ops[u->definitions[inputs[i] - 1]].type;
    }
    unsigned width = c64_ir_width(p->type);
    if (p->tag == C64_IR_OFFSET || p->tag == C64_IR_ADDRESS) {
        if (p->type != C64_ADDRESS || types[0] != (p->tag == C64_IR_OFFSET ? C64_ADDRESS : C64_I64))
            return C64_VERIFY_TYPE;
        return C64_VERIFY_OK;
    }
    if (p->type == C64_ADDRESS && p->tag != C64_IR_CONST)
        return C64_VERIFY_TYPE;
    if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE) {
        if (types[0] != C64_ADDRESS || (arity == 2 && types[1] != p->type))
            return C64_VERIFY_TYPE;
        if (!c64_is_power_of_two(p->size) || p->size > width / 8 ||
            !c64_is_power_of_two(p->alignment) ||
            p->access != (p->tag == C64_IR_LOAD ? C64_ACCESS_READ : C64_ACCESS_WRITE))
            return C64_VERIFY_MEMORY;
        return C64_VERIFY_OK;
    }
    if (p->tag == C64_IR_EXTEND) {
        if (types[0] == C64_ADDRESS || !p->bits || p->bits > c64_ir_width(types[0]) ||
            p->bits > width || p->mode > 1)
            return C64_VERIFY_TYPE;
    } else {
        for (unsigned i = 0; i < arity; ++i)
            if (types[i] != p->type)
                return C64_VERIFY_TYPE;
    }
    if ((p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) && p->reg > 31)
        return C64_VERIFY_STATE;
    if ((p->tag >= C64_IR_LSL && p->tag <= C64_IR_ROR && p->imm >= width) ||
        (p->tag == C64_IR_SHIFT && p->mode > C64_SHIFT_ROR) ||
        (p->tag == C64_IR_MUL_HIGH && (p->mode > 1 || p->type != C64_I64)) ||
        (p->tag == C64_IR_DIV && p->mode > 1) ||
        (p->tag == C64_IR_UNARY && (p->mode > C64_CLZ || (p->mode == C64_REVERSE64 && width < 64))) ||
        (p->tag == C64_IR_BITFIELD &&
         (p->mode > C64_FIELD_INSERT || p->bits >= width || p->imm >= width)) ||
        (p->tag == C64_IR_SELECT && (p->mode > C64_NEGATE || (unsigned)p->condition > C64_NV)))
        return C64_VERIFY_OPERAND;
    if (p->tag == C64_IR_SIDE_EXIT) {
        if (!u->trace || p->mode > 2 || (p->imm & 3) ||
            (!p->mode && (unsigned)p->condition > C64_NV))
            return C64_VERIFY_OPERAND;
        for (uint32_t j = 0; j <= p->origin; ++j)
            if (u->origins[j].pc.value == p->imm)
                return C64_VERIFY_OPERAND;
        return C64_VERIFY_OK;
    }
    if (p->tag >= C64_IR_FLAGS) {
        const c64_opcode_info *owner = c64_opcode_metadata(u->origins[p->origin].opcode);
        bool logical = owner->form == C64_FORM_LOGIC_IMM || owner->form == C64_FORM_LOGIC_SHIFT;
        if (!(owner->effects & C64_EFFECT_WFLAGS) || p->mode > 1 ||
            (p->tag == C64_IR_LOGIC_FLAGS) != logical ||
            (p->tag == C64_IR_COND_FLAGS) != (owner->opcode == C64_OP_CCMP) ||
            (p->tag == C64_IR_COND_FLAGS && ((unsigned)p->condition > C64_NV || p->fallback > 15)))
            return C64_VERIFY_STATE;
    }
    return C64_VERIFY_OK;
}

c64_verify_result c64_ir_verify(const c64_ir *u) {
    if (!u || !u->ops || !u->definitions || !u->origins || !u->instructions || u->count > u->capacity ||
        u->values > u->count || u->vector_prefix > u->instructions || u->instructions > u->origin_capacity)
        return C64_VERIFY_BOUNDS;
    if ((u->entry.value & 3) || c64_profile_validate(&u->profile) != C64_OK)
        return C64_VERIFY_ORIGIN;
    c64_guest_pc expected = u->entry;
    uint64_t lr = 0;
    unsigned simd_count = 0;
    for (uint32_t i = 0; i < u->instructions; ++i) {
        const c64_origin *o = &u->origins[i];
        if (o->opcode == C64_OP_SIMD) {
            c64_helper h;
            if (!u->trace || o->pc.value != expected.value ||
                !c64_helper_classify(o->word, &h) ||
                (!(h.features & (C64_FEATURE_FP | C64_FEATURE_NEON)) &&
                 h.id != C64_H_DMB && h.id != C64_H_DSB && h.id != C64_H_ISB &&
                 h.id != C64_H_CLREX && h.id != C64_H_LDXR && h.id != C64_H_LDAXR &&
                 h.id != C64_H_STXR && h.id != C64_H_STLXR &&
                 h.id != C64_H_LDAR && h.id != C64_H_STLR && h.id != C64_H_CAS &&
                 h.id != C64_H_LDADD && h.id != C64_H_LDCLR && h.id != C64_H_LDEOR &&
                 h.id != C64_H_LDSET && h.id != C64_H_SWP &&
                 h.id != C64_H_READ_TLS && h.id != C64_H_WRITE_TLS &&
                 h.id != C64_H_READ_NZCV && h.id != C64_H_WRITE_NZCV &&
                 h.id != C64_H_READ_CNTVCT && h.id != C64_H_CVAU && h.id != C64_H_CVAC &&
                 h.id != C64_H_CIVAC && h.id != C64_H_IVAU &&
                 h.id != C64_H_HINT && h.id != C64_H_PRFUM && h.id != C64_H_PRFM_REG &&
                 h.id != C64_H_ADC && h.id != C64_H_ADCS &&
                 h.id != C64_H_SBC && h.id != C64_H_SBCS &&
                 h.id != C64_H_LDR_LITERAL) ||
                !c64_profile_supports(&u->profile, h.features))
                return C64_VERIFY_ORIGIN;
            ++simd_count;
            expected.value += 4;
            continue;
        }
        c64_decoded decoded;
        bool side_cond = false;
        if (o->pc.value != expected.value ||
            c64_decode(o->pc, o->word, &u->profile, &decoded) != C64_DECODED ||
            decoded.info->opcode != o->opcode)
            return C64_VERIFY_ORIGIN;
        if (decoded.info->form == C64_FORM_CB19 || decoded.info->form == C64_FORM_TB14 ||
            decoded.info->form == C64_FORM_COND19) {
            uint64_t tgt = c64_pc_target(&decoded).value;
            side_cond = true;
            for (uint32_t j = 0; j <= i; ++j)
                if (u->origins[j].pc.value == tgt) {
                    side_cond = false;
                    break;
                }
        }
        bool inline_call = decoded.info->opcode == C64_OP_BL && !lr;
        bool inline_ret = decoded.info->opcode == C64_OP_RET && o->word == 0xd65f03c0u && lr != 0;
        if ((decoded.info->effects & C64_EFFECT_FLOW) && i != u->instructions - 1 &&
            !(u->trace &&
              (decoded.info->opcode == C64_OP_B || side_cond || inline_call || inline_ret)))
            return C64_VERIFY_ORIGIN;
        expected = c64_trace_step(o->pc, o->word, &lr);
    }
    if (simd_count != u->vector_prefix)
        return C64_VERIFY_ORIGIN;
    uint32_t seen = 0, effect = 0, origin = 0;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (p->origin < origin || p->origin >= u->instructions ||
            u->origins[p->origin].opcode == C64_OP_SIMD)
            return C64_VERIFY_ORIGIN;
        origin = p->origin;
        if (p->effect_in != effect)
            return C64_VERIFY_EFFECT;
        if (p->tag >= C64_IR_LOAD)
            ++effect;
        if (p->effect_out != effect)
            return C64_VERIFY_EFFECT;
        c64_verify_result result = verify_op(u, p, seen);
        if (result != C64_VERIFY_OK)
            return result;
        if (c64_ir_has_value(p->tag)) {
            if (seen == u->values || u->definitions[seen] != i || p->dst != ++seen)
                return C64_VERIFY_VALUE;
        } else if (p->dst)
            return C64_VERIFY_VALUE;
    }
    if (seen != u->values)
        return C64_VERIFY_VALUE;
    const c64_terminator *t = &u->term;
    if (t->effect != effect || u->effects != effect)
        return C64_VERIFY_EFFECT;
    if (t->origin != u->instructions - 1 || t->tag < C64_FALLTHROUGH || t->tag > C64_CONDITIONAL)
        return C64_VERIFY_TERM;
    if ((t->target.value | t->next.value) & 3)
        return C64_VERIFY_TERM;
    if (t->tag == C64_SYSCALL && (u->origins[t->origin].opcode != C64_OP_SVC ||
                                  t->target.value != u->origins[t->origin].pc.value ||
                                  t->svc != ((u->origins[t->origin].word >> 5) & 65535)))
        return C64_VERIFY_TERM;
    if (t->tag != C64_SYSCALL && t->svc)
        return C64_VERIFY_TERM;
    if ((t->tag == C64_FALLTHROUGH || t->tag == C64_SYSCALL || t->tag == C64_COMPARE_ZERO ||
         t->tag == C64_CONDITIONAL) &&
        t->next.value != u->origins[t->origin].pc.value + 4)
        return C64_VERIFY_TERM;
    if (t->tag == C64_CONDITIONAL && (unsigned)t->condition > C64_NV)
        return C64_VERIFY_TERM;
    if (t->tag == C64_INDIRECT || t->tag == C64_COMPARE_ZERO) {
        if (!t->value || t->value > seen)
            return C64_VERIFY_VALUE;
        c64_ir_type type = u->ops[u->definitions[t->value - 1]].type;
        if (t->tag == C64_INDIRECT ? type != C64_I64 : type == C64_ADDRESS)
            return C64_VERIFY_TYPE;
    } else if (t->value)
        return C64_VERIFY_TERM;
    return C64_VERIFY_OK;
}
