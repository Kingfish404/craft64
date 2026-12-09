#include "aarch64/lift.h"

c64_status c64_lift_word(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile,
                         c64_arena *arena, c64_translation *out) {
    if (!profile || !arena || !out || (pc.value & 3))
        return C64_ERR_ARGUMENT;
    if (c64_helper_classify(word, &out->helper)) {
        out->is_helper = true;
        if (!c64_profile_supports(profile, out->helper.features))
            return C64_ERR_UNSUPPORTED;
        return c64_helper_verify(&out->helper) ? C64_OK : C64_ERR_INTERNAL;
    }
    out->is_helper = false;
    c64_decoded d;
    switch (c64_decode(pc, word, profile, &d)) {
    case C64_DECODED: {
        c64_status status = c64_lift(&d, arena, &out->ir);
        if (status == C64_OK)
            out->ir.profile = *profile;
        return status;
    }
    case C64_DECODE_UNALLOCATED: return C64_ERR_FORMAT;
    case C64_DECODE_UNSUPPORTED_FEATURE: return C64_ERR_UNSUPPORTED;
    default: return C64_ERR_INTERNAL;
    }
}

c64_value c64_lift_const(c64_builder *b, c64_ir_type t, uint64_t value) {
    return c64_ir_emit(
        b, (c64_ir_op){.tag = C64_IR_CONST, .type = t, .imm = value & c64_low_mask(c64_ir_width(t))});
}
c64_value c64_lift_read(c64_builder *b, c64_register r) {
    if (r.role == C64_REG_ZR)
        return c64_lift_const(b, c64_reg_type(r), 0);
    return c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_IMPORT, .type = c64_reg_type(r), .reg = r.index});
}
void c64_lift_write(c64_builder *b, c64_register r, c64_value v) {
    if (r.role != C64_REG_ZR)
        c64_ir_emit(b,
                    (c64_ir_op){.tag = C64_IR_WRITE, .type = c64_reg_type(r), .reg = r.index, .a = v});
}
c64_value c64_lift_binary(c64_builder *b, c64_ir_tag tag, c64_ir_type t, c64_value a, c64_value rhs) {
    return c64_ir_emit(b, (c64_ir_op){.tag = tag, .type = t, .a = a, .b = rhs});
}
c64_value c64_lift_extended(c64_builder *b, const c64_decoded *d, c64_ir_type t) {
    c64_value v = c64_lift_read(b, d->rm);
    uint8_t bits = (uint8_t)(8u << ((unsigned)d->extend & 3));
    v = c64_ir_emit(
        b, (c64_ir_op){
               .tag = C64_IR_EXTEND, .type = t, .a = v, .bits = bits, .mode = d->extend >= C64_SXTB});
    if (d->amount)
        v = c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_LSL, .type = t, .a = v, .imm = d->amount});
    return v;
}

c64_status c64_lift(const c64_decoded *d, c64_arena *arena, c64_ir *out) {
    if (!d || !d->info || d->schema != C64_DECODER_SCHEMA || !arena || !out)
        return C64_ERR_ARGUMENT;
    size_t mark = arena->used;
    c64_builder b;
    c64_status status = c64_ir_begin(&b, out, arena, d->pc, 1, 24);
    if (status != C64_OK)
        return status;
    c64_terminator term = c64_lift_append(&b, d);
    status = c64_ir_end(&b, term);
    if (status == C64_OK && c64_ir_verify(out) != C64_VERIFY_OK)
        status = C64_ERR_INTERNAL;
    if (status != C64_OK) {
        arena->used = mark;
        *out = (c64_ir){0};
    }
    return status;
}

c64_terminator c64_lift_append(c64_builder *b, const c64_decoded *d) {
    b->unit->origins[b->origin] = (c64_origin){d->pc, d->word, d->info->opcode};
    c64_terminator term = {.tag = C64_FALLTHROUGH, .next = {d->pc.value + 4}};
    if (d->info->effects & C64_EFFECT_FLOW)
        term = c64_lift_control(b, d);
    else if (d->info->form == C64_FORM_PAIR || d->info->form == C64_FORM_SINGLE)
        c64_lift_memory(b, d);
    else if (d->info->form != C64_FORM_HINT)
        c64_lift_integer(b, d);
    return term;
}
