#include "ir/ir.h"
#include "vm/vm.h"

static const c64_ir_op *def(const c64_ir *u, c64_value v) {
    return &u->ops[u->definitions[v - 1]];
}

static bool unmodified_import_any(const c64_ir *u, const c64_ir_op *p) {
    if (p->tag != C64_IR_IMPORT)
        return false;
    for (uint32_t i = 0; i < u->definitions[p->dst - 1]; ++i)
        if (u->ops[i].tag == C64_IR_WRITE && u->ops[i].reg == p->reg)
            return false;
    return true;
}

static bool unmodified_import(const c64_ir *u, const c64_ir_op *p) {
    return p->type == C64_I64 && unmodified_import_any(u, p);
}

static const c64_ir_op *resolve_same_block_write(const c64_ir *u, const c64_ir_op *p) {
    if (u->vector_prefix || p->tag != C64_IR_IMPORT || unmodified_import_any(u, p))
        return p;
    uint32_t idx = u->definitions[p->dst - 1];
    for (uint32_t j = idx; j--;) {
        if (u->ops[j].tag == C64_IR_SIDE_EXIT)
            break;
        if (u->ops[j].tag == C64_IR_WRITE && u->ops[j].reg == p->reg)
            return def(u, u->ops[j].a);
    }
    return p;
}

static uint64_t value_bound(const c64_ir *u, const c64_ir_op *p, unsigned depth) {
    if (depth > 6)
        return UINT64_MAX;
    if (p->tag == C64_IR_CONST)
        return p->imm;
    if (p->type == C64_I32)
        return UINT32_MAX;
    if (p->tag == C64_IR_IMPORT) {
        if (u->vector_prefix)
            return UINT64_MAX;
        uint32_t idx = u->definitions[p->dst - 1];
        for (uint32_t j = idx; j--;) {
            if (u->ops[j].tag == C64_IR_SIDE_EXIT)
                break;
            if (u->ops[j].tag == C64_IR_WRITE && u->ops[j].reg == p->reg)
                return value_bound(u, def(u, u->ops[j].a), depth + 1);
        }
        return UINT64_MAX;
    }
    if (p->tag == C64_IR_EXTEND && !p->mode && p->bits <= 32)
        return c64_low_mask(p->bits);
    if (p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_UNSIGNED) {
        unsigned rotate = (unsigned)p->imm;
        unsigned from = rotate > p->bits ? 0 : rotate;
        unsigned to = rotate > p->bits ? c64_ir_width(p->type) - rotate : 0;
        unsigned len = p->bits - from + 1;
        if (len + to <= 35)
            return c64_low_mask(len) << to;
    }
    if (p->tag == C64_IR_AND && def(u, p->b)->tag == C64_IR_CONST)
        return def(u, p->b)->imm;
    if (p->tag == C64_IR_OR) {
        uint64_t ba = value_bound(u, def(u, p->a), depth + 1);
        uint64_t bb = value_bound(u, def(u, p->b), depth + 1);
        uint64_t m = ba | bb;
        return m ? (~UINT64_C(0) >> __builtin_clzll(m)) : 0;
    }
    if (p->tag == C64_IR_ADD) {
        uint64_t ba = value_bound(u, def(u, p->a), depth + 1);
        uint64_t bb = value_bound(u, def(u, p->b), depth + 1);
        return ba <= UINT64_MAX - bb ? ba + bb : UINT64_MAX;
    }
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
    uint8_t index_shift = 0;
    bool indexed = false, index_sxtw = false;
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
        if (!indexed_guard || offset > 16384)
            return false;
        const c64_ir_op *pa = def(u, p->a), *pb = def(u, p->b);
        bool matched = false;
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            const c64_ir_op *base_op = attempt ? pb : pa;
            const c64_ir_op *idx = attempt ? pa : pb;
            c64_value cand_index = 0;
            uint8_t cand_shift = 0;
            bool cand_sxtw = false;
            uint64_t cand_extra = 0;
            if (value_bound(u, idx, 0) > (UINT64_C(1) << 35)) {
                if (idx->tag == C64_IR_LSL && idx->imm <= 3) {
                    cand_shift = (uint8_t)idx->imm;
                    idx = def(u, idx->a);
                }
                idx = resolve_same_block_write(u, idx);
                while (idx->tag == C64_IR_EXTEND && !idx->mode && idx->bits == 64)
                    idx = def(u, idx->a);
                if ((idx->tag == C64_IR_EXTEND && idx->mode && idx->bits == 32) ||
                    (idx->tag == C64_IR_BITFIELD && idx->mode == C64_FIELD_SIGNED &&
                     idx->imm == 0 && idx->bits == 31)) {
                    const c64_ir_op *src = def(u, idx->a);
                    while (src->tag == C64_IR_EXTEND && !src->mode &&
                           (src->bits == 64 || src->bits == 32))
                        src = def(u, src->a);
                    if (!unmodified_import_any(u, src))
                        continue;
                    cand_index = src->dst;
                    cand_sxtw = true;
                } else if (idx->tag == C64_IR_ADD && idx->type == C64_I64 &&
                           def(u, idx->b)->tag == C64_IR_CONST && def(u, idx->b)->imm <= 512 &&
                           unmodified_import(u, def(u, idx->a))) {
                    cand_extra = def(u, idx->b)->imm << cand_shift;
                    if (offset + cand_extra > 16384)
                        continue;
                    cand_index = def(u, idx->a)->dst;
                } else {
                    if (!unmodified_import(u, idx))
                        continue;
                    cand_index = idx->dst;
                }
            }
            if ((base_op->tag == C64_IR_CONST && base_op->imm < C64_APERTURE) ||
                unmodified_import(u, base_op)) {
                index_reg = cand_index;
                index_shift = cand_shift;
                index_sxtw = cand_sxtw;
                offset += cand_extra;
                indexed = true;
                p = base_op;
                matched = true;
                break;
            }
        }
        if (!matched)
            return false;
    }
    if (offset > 16384 && offset < (uint64_t)-INT64_C(16384))
        return false;
    if (p->tag == C64_IR_CONST && p->imm < C64_APERTURE) {
        *proof = (c64_pointer_proof){p->dst, index_reg, (int64_t)offset, index_shift, indexed, true, index_sxtw};
        return true;
    }
    if (!unmodified_import(u, p))
        return false;
    *proof = (c64_pointer_proof){p->dst, index_reg, (int64_t)offset, index_shift, indexed, false, index_sxtw};
    return true;
}
