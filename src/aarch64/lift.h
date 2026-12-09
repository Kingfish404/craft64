#ifndef C64_LIFT_H
#define C64_LIFT_H
#include "ir/ir.h"
#include "aarch64/helpers.h"

typedef struct {
    bool is_helper;
    union {
        c64_ir ir;
        c64_helper helper;
    };
} c64_translation;
c64_status c64_lift_word(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile,
                         c64_arena *arena, c64_translation *out);

c64_status c64_lift(const c64_decoded *decoded, c64_arena *arena, c64_ir *out);
c64_terminator c64_lift_append(c64_builder *b, const c64_decoded *d);
void c64_lift_integer(c64_builder *b, const c64_decoded *d);
void c64_lift_memory(c64_builder *b, const c64_decoded *d);
c64_terminator c64_lift_control(c64_builder *b, const c64_decoded *d);

static inline c64_ir_type c64_reg_type(c64_register reg) {
    return reg.width == 32 ? C64_I32 : C64_I64;
}
c64_value c64_lift_const(c64_builder *b, c64_ir_type type, uint64_t value);
c64_value c64_lift_read(c64_builder *b, c64_register reg);
void c64_lift_write(c64_builder *b, c64_register reg, c64_value value);
c64_value c64_lift_binary(c64_builder *b, c64_ir_tag tag, c64_ir_type t, c64_value a, c64_value rhs);
c64_value c64_lift_extended(c64_builder *b, const c64_decoded *d, c64_ir_type type);
#endif
