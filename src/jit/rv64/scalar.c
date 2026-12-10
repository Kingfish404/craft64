#include "jit/rv64/rv64.h"

/* The operand field is a register, fixed unary selector, or shift amount. */
#define REG   UINT32_C(0xfe00707f)
#define UNARY UINT32_C(0xfff0707f)
#define SHAMT UINT32_C(0xfc00707f)
typedef struct {
    uint32_t bits, mask, isa;
} scalar_form;
#define OP(code, f, h) ((uint32_t)(code) | (uint32_t)(f) << 12 | (uint32_t)(h) << 25)
#define RR(isa, code, f, h) {OP(code, f, h), REG, isa}
#define UI(code, f, imm) {(code) | (f) << 12 | (uint32_t)(imm) << 20, UNARY, C64_ZBB}
#define SI(isa, code, f, h) {OP(code, f, h), SHAMT, isa}
static const scalar_form forms[RV_SCALAR_COUNT] = {
    RR(C64_ZBA, RV_OP, 2, 16),   RR(C64_ZBA, RV_OP, 4, 16),  RR(C64_ZBA, RV_OP, 6, 16),
    RR(C64_ZBA, RV_OPW, 0, 4),   SI(C64_ZBA, RV_IMMW, 1, 4), RR(C64_ZBB, RV_OP, 7, 32),
    RR(C64_ZBB, RV_OP, 6, 32),   RR(C64_ZBB, RV_OP, 4, 32),  UI(RV_IMM, 1, 0x600),
    UI(RV_IMMW, 1, 0x600),       UI(RV_IMM, 1, 0x601),       UI(RV_IMMW, 1, 0x601),
    UI(RV_IMM, 1, 0x602),        UI(RV_IMMW, 1, 0x602),      RR(C64_ZBB, RV_OP, 4, 5),
    RR(C64_ZBB, RV_OP, 6, 5),    RR(C64_ZBB, RV_OP, 5, 5),   RR(C64_ZBB, RV_OP, 7, 5),
    UI(RV_IMM, 1, 0x604),        UI(RV_IMM, 1, 0x605),       {OP(RV_OPW, 4, 4), UNARY, C64_ZBB},
    RR(C64_ZBB, RV_OP, 1, 48),   RR(C64_ZBB, RV_OP, 5, 48),  RR(C64_ZBB, RV_OPW, 1, 48),
    RR(C64_ZBB, RV_OPW, 5, 48),  SI(C64_ZBB, RV_IMM, 5, 48), RR(C64_ZBB, RV_IMMW, 5, 48),
    UI(RV_IMM, 5, 0x6b8),        RR(C64_ZBS, RV_OP, 1, 20),  RR(C64_ZBS, RV_OP, 1, 36),
    RR(C64_ZBS, RV_OP, 1, 52),   RR(C64_ZBS, RV_OP, 5, 36),  SI(C64_ZBS, RV_IMM, 1, 20),
    SI(C64_ZBS, RV_IMM, 1, 36),  SI(C64_ZBS, RV_IMM, 1, 52), SI(C64_ZBS, RV_IMM, 5, 36),
    RR(C64_ZICOND, RV_OP, 5, 7), RR(C64_ZICOND, RV_OP, 7, 7), RR(C64_ZBA, RV_OPW, 2, 16),
    RR(C64_ZBA, RV_OPW, 4, 16),  RR(C64_ZBA, RV_OPW, 6, 16)};

uint32_t rv_scalar(rv_scalar_op op, unsigned rd, unsigned rs, unsigned operand) {
    if ((unsigned)op >= RV_SCALAR_COUNT || (rd | rs) >= 32)
        return 0;
    scalar_form f = forms[op];
    unsigned limit = f.mask == REG ? 32u : f.mask == SHAMT ? 64u : 1u;
    if (operand >= limit)
        return 0;
    return f.bits | rd << 7 | rs << 15 | operand << 20;
}
static unsigned identify(uint32_t w, unsigned isa) {
    for (unsigned i = 0; i < RV_SCALAR_COUNT; ++i)
        if ((forms[i].isa & isa) && (w & forms[i].mask) == forms[i].bits)
            return i;
    return RV_SCALAR_COUNT;
}
bool rv_decode_isa(uint32_t w, unsigned isa, rv_decoded *d) {
    if (rv_decode(w, d))
        return true;
    if (!((isa & C64_RVV) && rv_vector_word(w)) && identify(w, isa) == RV_SCALAR_COUNT)
        return false;
    if (d)
        *d = (rv_decoded){.opcode = w & 127,
                          .rd = w >> 7 & 31,
                          .f3 = w >> 12 & 7,
                          .rs1 = w >> 15 & 31,
                          .rs2 = w >> 20 & 31,
                          .f7 = w >> 25,
                          .imm = (int32_t)(w >> 20)};
    return true;
}
bool rv_scalar_eval(uint32_t w, uint64_t a, uint64_t b, uint64_t *result) {
    unsigned op = identify(w, C64_SCALAR_ISA);
    if (op == RV_SCALAR_COUNT)
        return false;
    unsigned width = (w & 127) == RV_OPW || (w & 127) == RV_IMMW ? 32u : 64u;
    unsigned n = (unsigned)(forms[op].mask == SHAMT || op == RV_RORIW ? w >> 20 : b) & 63;
    uint64_t bit = UINT64_C(1) << n, mask = c64_low_mask(width), r = 0;
    switch (op) {
    case RV_SH1ADD:
    case RV_SH2ADD:
    case RV_SH3ADD:
        r = (a << (op + 1)) + b;
        break;
    case RV_SH1ADD_UW:
    case RV_SH2ADD_UW:
    case RV_SH3ADD_UW:
        r = ((uint64_t)(uint32_t)a << (op - RV_SH1ADD_UW + 1)) + b;
        break;
    case RV_ADD_UW:
        r = (uint32_t)a + b;
        break;
    case RV_SLLI_UW:
        r = (uint64_t)(uint32_t)a << n;
        break;
    case RV_ANDN:
        r = a & ~b;
        break;
    case RV_ORN:
        r = a | ~b;
        break;
    case RV_XNOR:
        r = ~(a ^ b);
        break;
    case RV_CLZ:
    case RV_CLZW:
        while (r < width && !((a >> (width - 1 - r)) & 1))
            ++r;
        break;
    case RV_CTZ:
    case RV_CTZW:
        while (r < width && !((a >> r) & 1))
            ++r;
        break;
    case RV_CPOP:
    case RV_CPOPW:
        for (uint64_t v = a & mask; v; v &= v - 1)
            ++r;
        break;
    case RV_MIN:
        r = (int64_t)a < (int64_t)b ? a : b;
        break;
    case RV_MAX:
        r = (int64_t)a > (int64_t)b ? a : b;
        break;
    case RV_MINU:
        r = a < b ? a : b;
        break;
    case RV_MAXU:
        r = a > b ? a : b;
        break;
    case RV_SEXT_B:
    case RV_SEXT_H:
        r = c64_sign_extend(a, op == RV_SEXT_B ? 8u : 16u);
        break;
    case RV_ZEXT_H:
        r = a & 65535;
        break;
    case RV_ROL:
    case RV_ROLW:
    case RV_ROR:
    case RV_RORW:
    case RV_RORI:
    case RV_RORIW:
        n &= width - 1;
        if (op == RV_ROL || op == RV_ROLW)
            n = (0u - n) & (width - 1);
        r = ((a & mask) >> n) | a << ((0u - n) & (width - 1));
        if (width == 32)
            r = c64_sign_extend(r, 32);
        break;
    case RV_REV8:
        for (unsigned i = 0; i < 8; ++i)
            r = r << 8 | (a >> (8 * i) & 255);
        break;
    case RV_BSET:
    case RV_BSETI:
        r = a | bit;
        break;
    case RV_BCLR:
    case RV_BCLRI:
        r = a & ~bit;
        break;
    case RV_BINV:
    case RV_BINVI:
        r = a ^ bit;
        break;
    case RV_BEXT:
    case RV_BEXTI:
        r = (a >> n) & 1;
        break;
    case RV_CZERO_EQZ:
        r = b ? a : 0;
        break;
    case RV_CZERO_NEZ:
        r = b ? 0 : a;
        break;
    }
    *result = r;
    return true;
}

static const c64_ir_op *definition(const c64_ir *u, c64_value v) {
    return v ? &u->ops[u->definitions[v - 1]] : nullptr;
}
static bool constant(const c64_ir_op *p, uint64_t k) {
    return p && p->tag == C64_IR_CONST && p->imm == k;
}
static struct rv_pattern pattern(rv_scalar_op op, c64_value a, c64_value b, unsigned n) {
    return (struct rv_pattern){op, a, b, n, true};
}
static c64_value shifted_right(const c64_ir_op *p, unsigned n) {
    if (!p || p->imm != n)
        return 0;
    if (p->tag == C64_IR_LSR || (p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_UNSIGNED &&
                                 p->bits + 1u == c64_ir_width(p->type)))
        return p->a;
    return 0;
}
static c64_value masked(const c64_ir *u, const c64_ir_op *p, uint64_t mask) {
    if (!p || p->tag != C64_IR_AND)
        return 0;
    if (constant(definition(u, p->b), mask))
        return p->a;
    return constant(definition(u, p->a), mask) ? p->b : 0;
}

/* Recognize the scalar parallel population count by its complete dataflow,
   including the final multiply and width-specific extraction. */
static c64_value population(const c64_ir *u, const c64_ir_op *p, unsigned width) {
    uint64_t mask = c64_low_mask(width);
    const c64_ir_op *mul = definition(u, shifted_right(p, width - 8));
    if (!mul || mul->tag != C64_IR_MUL)
        return 0;
    uint64_t ones = UINT64_C(0x0101010101010101) & mask;
    c64_value v = constant(definition(u, mul->b), ones)   ? mul->a
                  : constant(definition(u, mul->a), ones) ? mul->b
                                                          : 0;
    const c64_ir_op *sum = definition(u, masked(u, definition(u, v), ones * 15));
    if (!sum || sum->tag != C64_IR_ADD)
        return 0;
    v = shifted_right(definition(u, sum->b), 4) == sum->a   ? sum->a
        : shifted_right(definition(u, sum->a), 4) == sum->b ? sum->b
                                                            : 0;
    const c64_ir_op *pairs = definition(u, v);
    if (!pairs || pairs->tag != C64_IR_ADD)
        return 0;
    uint64_t threes = ones * 51;
    c64_value l = masked(u, definition(u, pairs->a), threes),
              r = masked(u, definition(u, pairs->b), threes);
    if (!l || !r)
        return 0;
    v = shifted_right(definition(u, r), 2) == l ? l : shifted_right(definition(u, l), 2) == r ? r : 0;
    const c64_ir_op *sub = definition(u, v);
    if (!sub || sub->tag != C64_IR_SUB)
        return 0;
    v = masked(u, definition(u, sub->b), ones * 85);
    return shifted_right(definition(u, v), 1) == sub->a ? sub->a : 0;
}
static struct rv_pattern minmax(const c64_ir *u, const c64_ir_op *p) {
    if (p->mode != C64_SELECT)
        return (struct rv_pattern){0};
    size_t i = (size_t)(p - u->ops);
    while (i) {
        const c64_ir_op *f = &u->ops[--i];
        if (f->tag < C64_IR_FLAGS)
            continue;
        if (f->tag != C64_IR_FLAGS || !f->mode || p->type != f->type)
            break;
        bool reverse = p->a == f->b && p->b == f->a;
        if (!reverse && (p->a != f->a || p->b != f->b))
            break;
        bool sign = p->condition >= C64_GE && p->condition <= C64_LE;
        if (!sign && p->condition != C64_HI && p->condition != C64_CC && p->condition != C64_CS &&
            p->condition != C64_LS)
            break;
        bool min = p->condition == C64_LT || p->condition == C64_LE || p->condition == C64_CC ||
                   p->condition == C64_LS;
        return pattern(sign ? (min != reverse ? RV_MIN : RV_MAX) : (min != reverse ? RV_MINU : RV_MAXU),
                       p->a, p->b, 0);
    }
    return (struct rv_pattern){0};
}
static struct rv_pattern match(rv_emitter *e, const c64_ir *u, const c64_ir_op *p) {
    const c64_ir_op *a = definition(u, p->a), *b = definition(u, p->b);
    unsigned width = c64_ir_width(p->type);
    if (rv_has(e, C64_ZBB) && p->tag == C64_IR_SELECT)
        return minmax(u, p);
    if (rv_has(e, C64_ZBB) && (p->tag == C64_IR_LSR || p->tag == C64_IR_BITFIELD)) {
        c64_value source = population(u, p, width);
        if (source)
            return pattern(width == 32 ? RV_CPOPW : RV_CPOP, source, 0, 0);
    }
    if (rv_has(e, C64_ZBB) && p->tag == C64_IR_OR && a && b) {
        const c64_ir_op *l = a->tag == C64_IR_LSL ? a : b->tag == C64_IR_LSL ? b : nullptr;
        const c64_ir_op *r = a->tag == C64_IR_LSR ? a : b->tag == C64_IR_LSR ? b : nullptr;
        if (l && r && l->a == r->a && l->type == p->type && r->type == p->type &&
            l->imm + r->imm == width && r->imm > 0 && r->imm < width)
            return pattern(width == 32 ? RV_RORIW : RV_RORI, r->a, 0, (unsigned)r->imm);
    }
    if (rv_has(e, C64_ZBB) && p->tag == C64_IR_SHIFT && p->mode == C64_SHIFT_ROR &&
        b->tag == C64_IR_SUB && constant(definition(u, b->a), 0))
        return pattern(width == 32 ? RV_ROLW : RV_ROL, a->dst, b->b, 0);
    if (rv_has(e, C64_ZBB) && p->tag == C64_IR_UNARY && p->mode == C64_CLZ && a->tag == C64_IR_UNARY &&
        a->mode == C64_REVERSE_BITS)
        return pattern(width == 32 ? RV_CTZW : RV_CTZ, a->a, 0, 0);
    if (rv_has(e, C64_ZBS) && p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_UNSIGNED &&
        p->bits == p->imm)
        return pattern(RV_BEXTI, p->a, 0, p->bits);
    if (rv_has(e, C64_ZBA) && p->type == C64_I64 && p->tag == C64_IR_BITFIELD &&
        p->mode == C64_FIELD_UNSIGNED && p->bits == 31 && p->imm > 31)
        return pattern(RV_SLLI_UW, p->a, 0, 64 - (unsigned)p->imm);
    if (rv_has(e, C64_ZBA) && p->tag == C64_IR_LSL && p->type == C64_I64) {
        if (a->tag == C64_IR_EXTEND && !a->mode && a->bits == 32)
            return pattern(RV_SLLI_UW, a->a, 0, (unsigned)p->imm);
        if (a->type == C64_I32 && a->tag != C64_IR_CONST)
            return pattern(RV_SLLI_UW, p->a, 0, (unsigned)p->imm);
    }
    if (!b)
        return (struct rv_pattern){0};
    for (unsigned side = 0; side < 2; ++side) {
        const c64_ir_op *v = side ? a : b;
        c64_value other = side ? p->b : p->a;
        if (rv_has(e, C64_ZBA) && p->tag == C64_IR_ADD) {
            if (v->tag == C64_IR_LSL && v->imm >= 1 && v->imm <= 3) {
                const c64_ir_op *idx = definition(u, v->a);
                if (p->type == C64_I64 && v->type == C64_I64 && idx->tag == C64_IR_EXTEND &&
                    !idx->mode && idx->bits == 32)
                    return pattern((rv_scalar_op)(RV_SH1ADD_UW + v->imm - 1), idx->a, other, 0);
                if (p->type == C64_I64 && v->type == C64_I64 && idx->type == C64_I32)
                    return pattern((rv_scalar_op)(RV_SH1ADD_UW + v->imm - 1), v->a, other, 0);
                return pattern((rv_scalar_op)(RV_SH1ADD + v->imm - 1), v->a, other, 0);
            }
            if (v->tag == C64_IR_EXTEND && !v->mode && v->bits == 32)
                return pattern(RV_ADD_UW, v->a, other, 0);
            if (p->type == C64_I64 && v->type == C64_I32 && v->tag != C64_IR_CONST) {
                const c64_ir_op *o = definition(u, other);
                bool imm12 = o && o->tag == C64_IR_CONST && o->imm == c64_sign_extend(o->imm, 12);
                bool zero32 = (v->tag == C64_IR_LSR && v->imm != 0) ||
                              (v->tag == C64_IR_LOAD && !v->mode) ||
                              (v->tag == C64_IR_BITFIELD && v->mode == C64_FIELD_UNSIGNED &&
                               v->imm <= v->bits) ||
                              (v->tag == C64_IR_EXTEND && !v->mode && v->bits <= 32);
                if (!(imm12 && zero32))
                    return pattern(RV_ADD_UW, v->dst, other, 0);
            }
        }
        if (p->tag != C64_IR_AND && p->tag != C64_IR_OR && p->tag != C64_IR_XOR)
            continue;
        bool invert = v->tag == C64_IR_XOR && constant(definition(u, v->b), c64_low_mask(width));
        const c64_ir_op *arg = invert ? definition(u, v->a) : v;
        if (rv_has(e, C64_ZBS)) {
            if (v->tag == C64_IR_CONST) {
                uint64_t mask = p->tag == C64_IR_AND ? ~v->imm & c64_low_mask(width) : v->imm;
                if (mask && !(mask & (mask - 1))) {
                    unsigned n = 0;
                    while ((mask >> n) != 1)
                        ++n;
                    return pattern(p->tag == C64_IR_AND  ? RV_BCLRI
                                   : p->tag == C64_IR_OR ? RV_BSETI
                                                         : RV_BINVI,
                                   other, 0, n);
                }
            }
            if (v->tag == C64_IR_CONST && v->imm == 1 && p->tag == C64_IR_AND) {
                const c64_ir_op *src = definition(u, other);
                if (src->tag == C64_IR_LSR)
                    return pattern(RV_BEXTI, src->a, 0, (unsigned)src->imm);
                if (src->tag == C64_IR_SHIFT && src->mode == C64_SHIFT_LSR && width == 64)
                    return pattern(RV_BEXT, src->a, src->b, 0);
            }
            if (width == 64 && arg->tag == C64_IR_SHIFT && arg->mode == C64_SHIFT_LSL &&
                constant(definition(u, arg->a), 1) && invert == (p->tag == C64_IR_AND))
                return pattern(invert                ? RV_BCLR
                               : p->tag == C64_IR_OR ? RV_BSET
                                                     : RV_BINV,
                               other, arg->b, 0);
        }
        if (rv_has(e, C64_ZICOND) && p->tag == C64_IR_AND) {
            const c64_ir_op *bf = v;
            if (bf->tag == C64_IR_EXTEND && !bf->mode && bf->bits == 32)
                bf = definition(u, bf->a);
            if (bf && bf->tag == C64_IR_BITFIELD && bf->mode == C64_FIELD_SIGNED &&
                bf->imm == bf->bits && (bf->type == p->type || p->type == C64_I32) &&
                (bf->bits == 0 || rv_has(e, C64_ZBS)))
                return pattern(RV_CZERO_EQZ, other, bf->a, (unsigned)bf->bits);
        }
        if (rv_has(e, C64_ZBB) && invert)
            return pattern(p->tag == C64_IR_AND  ? RV_ANDN
                           : p->tag == C64_IR_OR ? RV_ORN
                                                 : RV_XNOR,
                           other, v->a, 0);
    }
    return (struct rv_pattern){0};
}

void rv_patterns(rv_emitter *e, const c64_ir *u) {
    if (!(e->art->key.flags & C64_SCALAR_ISA))
        return;
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (!p->dst)
            continue;
        struct rv_pattern m = match(e, u, p);
        if (!m.valid)
            continue;
        e->patterns[i] = m;
        if (e->last[m.a - 1] < i)
            e->last[m.a - 1] = i;
        if (m.b && e->last[m.b - 1] < i)
            e->last[m.b - 1] = i;
    }
}
