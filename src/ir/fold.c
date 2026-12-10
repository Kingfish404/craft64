#include "ir/ir.h"

bool c64_condition_holds(c64_condition condition, uint32_t flags) {
    bool n = (flags >> 31) != 0, z = (flags & (1u << 30)) != 0;
    bool c = (flags & (1u << 29)) != 0, v = (flags & (1u << 28)) != 0;
    bool test;
    switch ((unsigned)condition / 2) {
    case 0: test = z; break;
    case 1: test = c; break;
    case 2: test = n; break;
    case 3: test = v; break;
    case 4: test = c && !z; break;
    case 5: test = n == v; break;
    case 6: test = n == v && !z; break;
    default: return true;
    }
    return test != (((unsigned)condition & 1) != 0);
}

uint32_t c64_ir_flags(uint64_t a, uint64_t b, uint64_t result, c64_ir_type type, bool subtract) {
    unsigned width = c64_ir_width(type);
    uint64_t mask = c64_low_mask(width), sign = UINT64_C(1) << (width - 1);
    a &= mask;
    b &= mask;
    result &= mask;
    bool carry = subtract ? a >= b : result < a;
    uint64_t overflow = (subtract ? a ^ b : ~(a ^ b)) & (a ^ result);
    return (uint32_t)((result & sign) != 0) << 31 | (uint32_t)(result == 0) << 30 |
           (uint32_t)carry << 29 | (uint32_t)((overflow & sign) != 0) << 28;
}

static uint64_t high_product(uint64_t a, uint64_t b, bool signed_op) {
    uint64_t al = (uint32_t)a, bl = (uint32_t)b, ah = a >> 32, bh = b >> 32;
    uint64_t mid = ah * bl + ((al * bl) >> 32);
    uint64_t high = ah * bh + (mid >> 32) + (((uint32_t)mid + al * bh) >> 32);
    if (signed_op && a >> 63)
        high -= b;
    if (signed_op && b >> 63)
        high -= a;
    return high;
}

static uint64_t shift(uint64_t a, unsigned n, unsigned width, unsigned mode) {
    if (!n)
        return a;
    switch (mode) {
    case C64_SHIFT_LSL: return a << n;
    case C64_SHIFT_LSR: return a >> n;
    case C64_SHIFT_ASR: return c64_sign_extend(a >> n, width - n);
    default: return (a >> n) | (a << (width - n));
    }
}

static uint64_t unary(uint64_t a, unsigned width, unsigned mode) {
    uint64_t result = 0;
    if (mode == C64_CLZ) {
        while (result < width && !(a & (UINT64_C(1) << (width - 1 - result))))
            ++result;
    } else if (mode == C64_REVERSE_BITS) {
        for (unsigned i = 0; i < width; ++i)
            result |= ((a >> i) & 1) << (width - 1 - i);
    } else {
        unsigned bytes = 1u << mode;
        for (unsigned i = 0; i < width / 8; ++i)
            result |= ((a >> (8 * i)) & 255) << (8 * (i ^ (bytes - 1)));
    }
    return result;
}

uint64_t c64_ir_evaluate(const c64_ir_op *op, uint64_t a, uint64_t b, uint32_t nzcv) {
    unsigned w = c64_ir_width(op->type);
    uint64_t mask = c64_low_mask(w), r;
    a &= mask;
    b &= mask;
    switch (op->tag) {
    case C64_IR_CONST: r = op->imm; break;
    case C64_IR_ADD: r = a + b; break;
    case C64_IR_SUB: r = a - b; break;
    case C64_IR_MUL: r = a * b; break;
    case C64_IR_MUL_HIGH: r = high_product(a, b, op->mode != 0); break;
    case C64_IR_AND: r = a & b; break;
    case C64_IR_OR: r = a | b; break;
    case C64_IR_XOR: r = a ^ b; break;
    case C64_IR_LSL:
    case C64_IR_LSR:
    case C64_IR_ASR:
    case C64_IR_ROR: r = shift(a, (unsigned)op->imm, w, (unsigned)op->tag - C64_IR_LSL); break;
    case C64_IR_SHIFT: r = shift(a, (unsigned)(b & (w - 1)), w, op->mode); break;
    case C64_IR_DIV: {
        uint64_t sign = UINT64_C(1) << (w - 1);
        bool na = op->mode && (a & sign), nb = op->mode && (b & sign);
        uint64_t dividend = na ? -a & mask : a, divisor = nb ? -b & mask : b;
        r = divisor ? dividend / divisor : 0;
        if (na != nb)
            r = -r;
        break;
    }
    case C64_IR_UNARY: r = unary(a, w, op->mode); break;
    case C64_IR_EXTEND: r = op->mode ? c64_sign_extend(a, op->bits) : a & c64_low_mask(op->bits); break;
    case C64_IR_BITFIELD: {
        unsigned rotate = (unsigned)op->imm, last = op->bits;
        unsigned from = rotate > last ? 0 : rotate;
        unsigned to = rotate > last ? w - rotate : 0;
        unsigned len = last - from + 1;
        uint64_t field = (a >> from) & c64_low_mask(len);
        if (op->mode == C64_FIELD_SIGNED)
            field = c64_sign_extend(field, len);
        r = field << to;
        if (op->mode == C64_FIELD_INSERT)
            r |= b & ~(c64_low_mask(len) << to);
        break;
    }
    case C64_IR_SELECT:
        if (c64_condition_holds(op->condition, nzcv))
            r = a;
        else if (op->mode == C64_INCREMENT)
            r = b + 1;
        else if (op->mode == C64_INVERT)
            r = ~b;
        else if (op->mode == C64_NEGATE)
            r = -b;
        else
            r = b;
        break;
    case C64_IR_ADDRESS: r = a; break;
    case C64_IR_OFFSET: r = a + op->imm; break;
    default: return 0;
    }
    return r & mask;
}

static void fold_constants(c64_ir *u) {
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_ir_op *p = &u->ops[i];
        if (p->tag <= C64_IR_IMPORT || p->tag >= C64_IR_LOAD || p->tag == C64_IR_SELECT)
            continue;
        const c64_ir_op *a = &u->ops[u->definitions[p->a - 1]];
        const c64_ir_op *b = p->b ? &u->ops[u->definitions[p->b - 1]] : nullptr;
        if (a->tag != C64_IR_CONST || (b && b->tag != C64_IR_CONST))
            continue;
        uint64_t value = c64_ir_evaluate(p, a->imm, b ? b->imm : 0, 0);
        *p = (c64_ir_op){.tag = C64_IR_CONST,
                         .type = p->type,
                         .dst = p->dst,
                         .imm = value,
                         .origin = p->origin,
                         .effect_in = p->effect_in,
                         .effect_out = p->effect_out};
    }
}

static bool same_expression(const c64_ir_op *a, const c64_ir_op *b) {
    return a->tag == b->tag && a->type == b->type && a->a == b->a && a->b == b->b && a->imm == b->imm &&
           a->mode == b->mode && a->bits == b->bits;
}

/* The input has been verified. During compaction definitions maps each old
   SSA ID to the surviving definition. Rebuild the dense index after the
   terminator has consumed the last old ID. */
void c64_ir_fold(c64_ir *u) {
    fold_constants(u);
    uint32_t count = 0, values = 0;
    for (uint32_t i = 0; i < u->count; ++i) {
        c64_ir_op op = u->ops[i];
        uint32_t left = op.a ? u->definitions[op.a - 1] : 0;
        uint32_t right = op.b ? u->definitions[op.b - 1] : 0;
        if (op.a)
            op.a = u->ops[left].dst;
        if (op.b)
            op.b = u->ops[right].dst;
        if (op.c)
            op.c = u->ops[u->definitions[op.c - 1]].dst;
        if (op.b &&
            (op.tag == C64_IR_ADD || op.tag == C64_IR_MUL || op.tag == C64_IR_AND ||
             op.tag == C64_IR_OR || op.tag == C64_IR_XOR) &&
            u->ops[left].tag == C64_IR_CONST && u->ops[right].tag != C64_IR_CONST) {
            uint32_t tmp = left;
            left = right;
            right = tmp;
            c64_value v = op.a;
            op.a = op.b;
            op.b = v;
        }
        if (op.a && op.tag < C64_IR_LOAD && op.tag != C64_IR_SELECT &&
            u->ops[left].tag == C64_IR_CONST && (!op.b || u->ops[right].tag == C64_IR_CONST)) {
            op.imm = c64_ir_evaluate(&op, u->ops[left].imm, op.b ? u->ops[right].imm : 0, 0);
            op.tag = C64_IR_CONST;
            op.a = op.b = 0;
        }
        uint32_t keep = count;
        if (op.dst && op.tag != C64_IR_IMPORT && op.tag != C64_IR_SELECT && op.tag != C64_IR_LOAD) {
            bool zero = op.b && u->ops[right].tag == C64_IR_CONST && !u->ops[right].imm;
            bool ones = op.b && u->ops[right].tag == C64_IR_CONST &&
                        u->ops[right].imm == c64_low_mask(c64_ir_width(op.type));
            bool one = op.b && u->ops[right].tag == C64_IR_CONST && u->ops[right].imm == 1;
            bool same = op.a && op.a == op.b;
            unsigned load_bits = op.a && u->ops[left].tag == C64_IR_LOAD &&
                                         u->ops[left].size > 0 && u->ops[left].size <= 2
                                     ? (unsigned)u->ops[left].size * 8u
                                     : 0u;
            bool subload_mask =
                load_bits && op.type == u->ops[left].type &&
                ((op.tag == C64_IR_AND && op.b && u->ops[right].tag == C64_IR_CONST &&
                  (u->ops[right].imm & c64_low_mask(load_bits)) == c64_low_mask(load_bits)) ||
                 (op.tag == C64_IR_EXTEND && !op.mode && op.bits >= load_bits));
            if ((op.tag == C64_IR_EXTEND && op.type == u->ops[left].type &&
                 op.bits == c64_ir_width(op.type)) ||
                subload_mask ||
                (ones && op.tag == C64_IR_AND) ||
                (one && (op.tag == C64_IR_MUL || op.tag == C64_IR_DIV)) ||
                (same && (op.tag == C64_IR_AND || op.tag == C64_IR_OR)) ||
                (zero && (op.tag == C64_IR_ADD || op.tag == C64_IR_SUB || op.tag == C64_IR_OR ||
                          op.tag == C64_IR_XOR)) ||
                (!op.imm &&
                 ((op.tag >= C64_IR_LSL && op.tag <= C64_IR_ROR) || op.tag == C64_IR_OFFSET)))
                keep = left;
            else if ((same && (op.tag == C64_IR_SUB || op.tag == C64_IR_XOR)) ||
                     (zero && (op.tag == C64_IR_AND || op.tag == C64_IR_MUL))) {
                op.tag = C64_IR_CONST;
                op.a = op.b = 0;
                op.imm = 0;
            } else {
                /* A bounded local search avoids a hash table on short units. */
                for (uint32_t j = count; j && count - j < 16; --j)
                    if (same_expression(&op, &u->ops[j - 1])) {
                        keep = j - 1;
                        break;
                    }
            }
        }
        if (op.dst) {
            u->definitions[op.dst - 1] = keep;
            if (keep != count)
                continue;
            op.dst = ++values;
        }
        u->ops[count++] = op;
    }
    if (u->term.value)
        u->term.value = u->ops[u->definitions[u->term.value - 1]].dst;
    u->count = count;
    u->values = values;
    for (uint32_t i = 0; i < count; ++i)
        if (u->ops[i].dst)
            u->definitions[u->ops[i].dst - 1] = i;
}
