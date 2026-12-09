#include "ir/ir.h"
#include <string.h>

c64_status c64_ir_begin(c64_builder *b, c64_ir *u, c64_arena *arena, c64_guest_pc entry,
                        uint32_t instructions, uint32_t capacity) {
    if (!b || !u || !arena || !instructions || !capacity || capacity == UINT32_MAX)
        return C64_ERR_ARGUMENT;
    size_t mark = arena->used;
    *u = (c64_ir){.entry = entry,
                  .profile = c64_profile_default(),
                  .capacity = capacity,
                  .instructions = instructions,
                  .origin_capacity = instructions};
    u->origins = c64_arena_alloc(arena, instructions, sizeof(*u->origins), alignof(c64_origin));
    u->ops = c64_arena_alloc(arena, capacity, sizeof(*u->ops), alignof(c64_ir_op));
    u->definitions = c64_arena_alloc(arena, capacity, sizeof(uint32_t), alignof(uint32_t));
    *b = (c64_builder){.unit = u};
    if (!u->ops || !u->definitions || !u->origins) {
        arena->used = mark;
        *u = (c64_ir){0};
        return b->status = C64_ERR_CAPACITY;
    }
    memset(u->origins, 0, instructions * sizeof(*u->origins));
    return C64_OK;
}

bool c64_ir_has_value(c64_ir_tag tag) {
    return tag >= C64_IR_CONST && tag <= C64_IR_LOAD;
}

unsigned c64_ir_arity(const c64_ir_op *op) {
    switch (op->tag) {
    case C64_IR_CONST:
    case C64_IR_IMPORT: return 0;
    case C64_IR_LSL:
    case C64_IR_LSR:
    case C64_IR_ASR:
    case C64_IR_ROR:
    case C64_IR_UNARY:
    case C64_IR_EXTEND:
    case C64_IR_ADDRESS:
    case C64_IR_OFFSET:
    case C64_IR_LOAD:
    case C64_IR_WRITE:
    case C64_IR_LOGIC_FLAGS: return 1;
    case C64_IR_FLAGS:
    case C64_IR_COND_FLAGS: return 3;
    case C64_IR_BITFIELD: return op->mode == C64_FIELD_INSERT ? 2 : 1;
    case C64_IR_SIDE_EXIT: return op->mode ? 1u : 0u;
    default: return 2;
    }
}

c64_value c64_ir_emit(c64_builder *b, c64_ir_op op) {
    if (b->status != C64_OK)
        return 0;
    c64_ir *u = b->unit;
    if (u->term.tag || b->origin >= u->instructions || op.tag < C64_IR_CONST ||
        op.tag > C64_IR_SIDE_EXIT) {
        b->status = C64_ERR_FORMAT;
        return 0;
    }
    if (u->count == u->capacity) {
        b->status = C64_ERR_CAPACITY;
        return 0;
    }
    op.dst = 0;
    if (c64_ir_has_value(op.tag)) {
        u->definitions[u->values] = u->count;
        op.dst = ++u->values;
    }
    op.origin = b->origin;
    op.effect_in = u->effects;
    if (op.tag >= C64_IR_LOAD)
        ++u->effects;
    op.effect_out = u->effects;
    u->ops[u->count++] = op;
    return op.dst;
}

c64_status c64_ir_end(c64_builder *b, c64_terminator term) {
    if (b->status != C64_OK)
        return b->status;
    if (b->unit->term.tag || !term.tag)
        return b->status = C64_ERR_FORMAT;
    term.origin = b->origin;
    term.effect = b->unit->effects;
    b->unit->term = term;
    return C64_OK;
}
