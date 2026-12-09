#include "ir/ir.h"
#include "vm/vm.h"

static const c64_ir_op *def(const c64_ir *u, c64_value v) {
    return &u->ops[u->definitions[v - 1]];
}

static bool unmodified_import(const c64_ir *u, const c64_ir_op *p) {
    if (p->tag != C64_IR_IMPORT || p->type != C64_I64)
        return false;
    for (uint32_t i = 0; i < u->definitions[p->dst - 1]; ++i)
        if (u->ops[i].tag == C64_IR_WRITE && u->ops[i].reg == p->reg)
            return false;
    return true;
}

static uint64_t value_bound(const c64_ir *u, const c64_ir_op *p, unsigned depth) {
    if (depth > 4)
        return UINT64_MAX;
    if (p->tag == C64_IR_CONST)
        return p->imm;
    if (p->type == C64_I32)
        return UINT32_MAX;
    if (p->tag == C64_IR_EXTEND && !p->mode && p->bits <= 32)
        return c64_low_mask(p->bits);
    if (p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_UNSIGNED && p->bits <= 32)
        return c64_low_mask(p->bits);
    if (p->tag == C64_IR_AND && def(u, p->b)->tag == C64_IR_CONST)
        return def(u, p->b)->imm;
    if (p->tag == C64_IR_LSR && p->imm > 0 && p->imm < 64)
        return UINT64_MAX >> p->imm;
    if (p->tag == C64_IR_LSL && p->imm > 0 && p->imm < 64) {
        uint64_t inner = value_bound(u, def(u, p->a), depth + 1);
        return inner <= (UINT64_MAX >> p->imm) ? inner << p->imm : UINT64_MAX;
    }
    if (p->tag == C64_IR_ADDRESS)
        return value_bound(u, def(u, p->a), depth + 1);
    return UINT64_MAX;
}

/* Only an entry import or low constant can discharge an entry guard. An SSA
   definition derived after a guest write needs a fresh effective-address check. */
bool c64_ir_pointer_proof(const c64_ir *u, const c64_ir_op *access, bool indexed_guard,
                          c64_pointer_proof *proof) {
    const c64_ir_op *p = def(u, access->a);
    uint64_t offset = 0;
    c64_value index_reg = 0;
    bool indexed = false;
    for (;;) {
        if (p->tag == C64_IR_OFFSET) {
            offset += p->imm;
            p = def(u, p->a);
        } else if (p->tag == C64_IR_ADDRESS) {
            p = def(u, p->a);
        } else if (p->tag == C64_IR_ADD && def(u, p->b)->tag == C64_IR_CONST) {
            offset += def(u, p->b)->imm;
            p = def(u, p->a);
        } else if (p->tag == C64_IR_SUB && def(u, p->b)->tag == C64_IR_CONST) {
            offset -= def(u, p->b)->imm;
            p = def(u, p->a);
        } else {
            break;
        }
    }
    if (p->tag == C64_IR_ADD) {
        const c64_ir_op *idx = def(u, p->b);
        if (!indexed_guard || offset > 16384)
            return false;
        if (value_bound(u, idx, 0) > (UINT64_C(1) << 35)) {
            if (idx->tag == C64_IR_LSL && idx->imm <= 2)
                idx = def(u, idx->a);
            if (!unmodified_import(u, idx))
                return false;
            index_reg = idx->dst;
        }
        indexed = true;
        p = def(u, p->a);
    }
    if (offset > 16384 && offset < (uint64_t)-INT64_C(16384))
        return false;
    if (p->tag == C64_IR_CONST && p->imm < C64_APERTURE) {
        *proof = (c64_pointer_proof){p->dst, index_reg, (int64_t)offset, indexed, true};
        return true;
    }
    if (!unmodified_import(u, p))
        return false;
    *proof = (c64_pointer_proof){p->dst, index_reg, (int64_t)offset, indexed, false};
    return true;
}
