#include "jit/rv64/rv64.h"

static int32_t signed_field(uint32_t bits, unsigned width) {
    uint32_t sign = 1u << (width - 1);
    return (int32_t)((bits ^ sign) - sign);
}
static bool fp_valid(rv_decoded d) {
    unsigned f = d.f3, family = d.f7 >> 2;
    bool rounding = f <= 4 || f == 7;
    if ((d.f7 & 3) > 1)
        return false;
    switch (family) {
    case 0:
    case 1:
    case 2:
    case 3:
        return rounding; /* add, sub, mul, div */
    case 4:
        return f <= 2; /* sign injection */
    case 5:
        return f <= 1; /* min/max */
    case 8:
        return rounding && d.rs2 == (1u ^ (d.f7 & 1)); /* S/D conversion */
    case 11:
        return rounding && !d.rs2; /* sqrt */
    case 20:
        return f <= 2; /* le, lt, eq */
    case 24:
    case 26:
        return rounding && d.rs2 <= 3; /* integer conversion */
    case 28:
        return !d.rs2 && f <= 1; /* move/class */
    case 30:
        return !d.rs2 && !f;
    default:
        return false;
    }
}

bool rv_decode(uint32_t w, rv_decoded *out) {
    rv_decoded d = {.opcode = w & 127,
                    .rd = (w >> 7) & 31,
                    .f3 = (w >> 12) & 7,
                    .rs1 = (w >> 15) & 31,
                    .rs2 = (w >> 20) & 31,
                    .f7 = w >> 25,
                    .rs3 = w >> 27};
    unsigned f = d.f3, h = d.f7;
    d.imm = signed_field(w >> 20, 12);
    bool valid;
    switch (d.opcode) {
    case RV_OP:
        valid = h <= 1 || (h == 32 && (f == 0 || f == 5));
        break;
    case RV_OPW:
        valid = (h == 0 && (f == 0 || f == 1 || f == 5)) || (h == 1 && (f == 0 || f >= 4)) ||
                (h == 32 && (f == 0 || f == 5));
        break;
    case RV_IMM:
        valid = f == 1 ? (h >> 1) == 0 : f != 5 || !(h >> 1) || (h >> 1) == 16;
        break;
    case RV_IMMW:
        valid = !f || (f == 1 && !h) || (f == 5 && (!h || h == 32));
        break;
    case RV_BRANCH:
        d.imm = signed_field(
            (w >> 31) << 12 | ((w >> 7) & 1) << 11 | ((w >> 25) & 63) << 5 | ((w >> 8) & 15) << 1, 13);
        valid = f != 2 && f != 3;
        break;
    case RV_STORE:
    case RV_FSTORE:
        d.imm = signed_field((w >> 25) << 5 | ((w >> 7) & 31), 12);
        valid = d.opcode == RV_STORE ? f < 4 : f == 2 || f == 3;
        break;
    case RV_LOAD:
        valid = f < 7;
        break;
    case RV_FLOAD:
        valid = f == 2 || f == 3;
        break;
    case RV_JAL:
        d.imm = signed_field(
            (w >> 31) << 20 | (w & 0xff000) | ((w >> 20) & 1) << 11 | ((w >> 21) & 1023) << 1, 21);
        valid = true;
        break;
    case RV_JALR:
        valid = f == 0;
        break;
    case RV_AUIPC:
    case RV_LUI:
        d.imm = (int32_t)(w & 0xfffff000u);
        valid = true;
        break;
    case RV_FENCE:
        valid = (!f && (w >> 28) == 0 && !d.rd && !d.rs1) || w == 0x100f || w == 0x8330000f;
        break;
    case RV_FP:
        valid = fp_valid(d);
        break;
    case RV_MADD:
    case RV_MSUB:
    case RV_NMSUB:
    case RV_NMADD:
        valid = (h & 3) <= 1 && (f <= 4 || f == 7);
        break;
    case RV_AMO: {
        unsigned kind = h >> 2;
        valid = (f == 2 || f == 3) &&
                (kind <= 3 || kind == 4 || kind == 8 || kind == 12 || kind == 16 || kind == 20 ||
                 kind == 24 || kind == 28) &&
                (kind != 2 || !d.rs2);
        break;
    }
    case RV_SYSTEM:
        valid = f ? f != 4 : w == 0x73 || w == 0x100073;
        break;
    default:
        valid = false;
    }
    if (valid && out)
        *out = d;
    return valid;
}

static uint64_t high_mul(uint64_t a, uint64_t b) {
    uint64_t product = 0, carry = 0;
    for (unsigned i = 0; i < 64; ++i) {
        if ((b >> i) & 1) {
            uint64_t low = a << i;
            carry += low;
            product += (carry < low) + (i ? a >> (64 - i) : 0);
        }
    }
    return product;
}

static uint64_t multiply_divide(unsigned f, uint64_t a, uint64_t b, unsigned width) {
    if (!f)
        return a * b;
    if (f < 4) {
        uint64_t high = high_mul(a, b);
        if (f != 3 && a >> 63)
            high -= b;
        if (f == 1 && b >> 63)
            high -= a;
        return high;
    }
    uint64_t mask = c64_low_mask(width), sign = UINT64_C(1) << (width - 1);
    a &= mask;
    b &= mask;
    bool neg_a = !(f & 1) && (a & sign), neg_b = !(f & 1) && (b & sign);
    if (!b)
        return f >= 6 ? a : mask;
    if (neg_a)
        a = -a & mask;
    if (neg_b)
        b = -b & mask;
    if (f >= 6)
        return neg_a ? -(a % b) : a % b;
    return neg_a != neg_b ? -(a / b) : a / b;
}

bool rv_model_step(rv_model *m, uint32_t word) {
    rv_decoded d;
    unsigned length = 4;
    if ((word & 3) != 3) {
        if (word > UINT16_MAX || !rv_expand_compressed((uint16_t)word, &word))
            return false;
        length = 2;
    }
    if (!m)
        return false;
    if (!rv_decode(word, &d)) {
        uint64_t result;
        if (!rv_decode_isa(word, C64_SCALAR_ISA, &d) ||
            !rv_scalar_eval(word, m->x[d.rs1], m->x[d.rs2], &result))
            return false;
        if (d.rd)
            m->x[d.rd] = result;
        m->pc += length;
        return true;
    }
    uint64_t a = d.rs1 ? m->x[d.rs1] : 0, b = d.rs2 ? m->x[d.rs2] : 0;
    uint64_t imm = (uint64_t)(int64_t)d.imm, next = m->pc + length, result = 0;
    unsigned f = d.f3;
    bool writes = true;
    switch (d.opcode) {
    case RV_OP:
    case RV_OPW:
    case RV_IMM:
    case RV_IMMW: {
        unsigned width = d.opcode == RV_OPW || d.opcode == RV_IMMW ? 32u : 64u;
        bool immediate = d.opcode == RV_IMM || d.opcode == RV_IMMW;
        if (immediate)
            b = imm;
        unsigned n = (unsigned)b & (width - 1);
        if (!immediate && d.f7 == 1)
            result = multiply_divide(f, a, b, width);
        else
            switch (f) {
            case 0:
                result = !immediate && d.f7 == 32 ? a - b : a + b;
                break;
            case 1:
                result = a << n;
                break;
            case 2:
                result = (int64_t)a < (int64_t)b;
                break;
            case 3:
                result = a < b;
                break;
            case 4:
                result = a ^ b;
                break;
            case 5:
                result = (a & c64_low_mask(width)) >> n;
                if (d.f7 & 32)
                    result = c64_sign_extend(result, width - n);
                break;
            case 6:
                result = a | b;
                break;
            default:
                result = a & b;
                break;
            }
        if (width == 32)
            result = c64_sign_extend(result, 32);
        break;
    }
    case RV_LUI:
        result = imm;
        break;
    case RV_AUIPC:
        result = m->pc + imm;
        break;
    case RV_JAL:
        result = next;
        next = m->pc + imm;
        break;
    case RV_JALR:
        result = next;
        next = (a + imm) & ~UINT64_C(1);
        break;
    case RV_BRANCH: {
        bool take = f < 2 ? a == b : f < 6 ? (int64_t)a < (int64_t)b : a < b;
        if (take != ((f & 1) != 0))
            next = m->pc + imm;
        writes = false;
        break;
    }
    case RV_LOAD:
    case RV_STORE: {
        unsigned size = 1u << (f & 3);
        writes = d.opcode == RV_LOAD;
        result = b;
        if (!m->memory || !m->memory(m->opaque, a + imm, size, !writes, &result))
            return false;
        result = f < 4 ? c64_sign_extend(result, size * 8) : result & c64_low_mask(size * 8);
        break;
    }
    case RV_FLOAD:
    case RV_FSTORE: {
        bool store = d.opcode == RV_FSTORE;
        result = m->f[d.rs2];
        if (!m->memory || !m->memory(m->opaque, a + imm, 1u << f, store, &result))
            return false;
        if (!store)
            m->f[d.rd] = f == 2 ? result | UINT64_C(0xffffffff00000000) : result;
        writes = false;
        break;
    }
    case RV_FENCE:
        writes = false;
        break;
    default:
        return false;
    }
    if (writes && d.rd)
        m->x[d.rd] = result;
    m->x[0] = 0;
    m->pc = next;
    return true;
}

bool rv_expand_compressed(uint16_t half, uint32_t *word) {
    unsigned w = half, quadrant = w & 3, f = w >> 13, r = w >> 7 & 31, s = w >> 2 & 31;
    unsigned small_r = 8 + (r & 7), small_s = 8 + (s & 7);
    unsigned ci = (w >> 12 & 1) << 5 | s;
    int simm = signed_field(ci, 6);
    uint32_t out = 0;
    if (quadrant == 0) {
        if (!f) {
            unsigned n =
                (w >> 7 & 15) << 6 | (w >> 11 & 3) << 4 | (w >> 5 & 1) << 3 | (w >> 6 & 1) << 2;
            if (n)
                out = rv_i(RV_IMM, small_s, 0, R_SP, (int)n);
        } else if (f != 4) {
            unsigned width = (f & 3) == 2 ? 2u : 3u;
            bool fp = (f & 3) == 1;
            unsigned n = (w >> 10 & 7) << 3;
            n |= width == 2 ? (w >> 6 & 1) << 2 | (w >> 5 & 1) << 6 : (w >> 5 & 3) << 6;
            out = f < 4 ? rv_i(fp ? RV_FLOAD : RV_LOAD, small_s, width, small_r, (int)n)
                        : rv_s(fp ? RV_FSTORE : RV_STORE, width, small_r, small_s, (int)n);
        }
    } else if (quadrant == 1) {
        switch (f) {
        case 0:
            out = rv_i(RV_IMM, r, 0, r, simm);
            break;
        case 1:
            if (r)
                out = rv_i(RV_IMMW, r, 0, r, simm);
            break;
        case 2:
            out = rv_i(RV_IMM, r, 0, 0, simm);
            break;
        case 3:
            if (!ci)
                break;
            if (r == R_SP) {
                unsigned n = (w >> 12 & 1) << 9 | (w >> 3 & 3) << 7 | (w >> 5 & 1) << 6 |
                             (w >> 2 & 1) << 5 | (w >> 6 & 1) << 4;
                out = rv_i(RV_IMM, r, 0, r, signed_field(n, 10));
            } else
                out = rv_u(RV_LUI, r, (unsigned)simm & 0xfffff);
            break;
        case 4: {
            unsigned sub = w >> 10 & 3;
            if (sub < 2)
                out = rv_i(RV_IMM, small_r, 5, small_r, (int)(ci + 1024 * sub));
            else if (sub == 2)
                out = rv_i(RV_IMM, small_r, 7, small_r, simm);
            else {
                unsigned op = w >> 5 & 3;
                if ((w & 4096) == 0) {
                    const unsigned funct[] = {0, 4, 6, 7};
                    out = rv_r(RV_OP, small_r, funct[op], small_r, small_s, op ? 0u : 32u);
                } else if (op <= 1)
                    out = rv_r(RV_OPW, small_r, 0, small_r, small_s, op ? 0u : 32u);
            }
            break;
        }
        case 5: {
            unsigned n = (w >> 12 & 1) << 11 | (w >> 8 & 1) << 10 | (w >> 9 & 3) << 8 |
                         (w >> 6 & 1) << 7 | (w >> 7 & 1) << 6 | (w >> 2 & 1) << 5 |
                         (w >> 11 & 1) << 4 | (w >> 3 & 7) << 1;
            out = rv_j(0, signed_field(n, 12));
            break;
        }
        default: {
            unsigned n = (w >> 12 & 1) << 8 | (w >> 5 & 3) << 6 | (w >> 2 & 1) << 5 |
                         (w >> 10 & 3) << 3 | (w >> 3 & 3) << 1;
            out = rv_b(f - 6, small_r, 0, signed_field(n, 9));
            break;
        }
        }
    } else if (quadrant == 2) {
        if (!f)
            out = rv_i(RV_IMM, r, 1, r, (int)ci);
        else if (f < 4) {
            unsigned n = (w >> 12 & 1) << 5;
            n |= f == 2 ? (w >> 2 & 3) << 6 | (w >> 4 & 7) << 2 : (w >> 2 & 7) << 6 | (w >> 5 & 3) << 3;
            if (r || f == 1)
                out = rv_i(f == 1 ? RV_FLOAD : RV_LOAD, r, f == 2 ? 2u : 3u, R_SP, (int)n);
        } else if (f == 4) {
            bool link = (w & 4096) != 0;
            if (s)
                out = rv_r(RV_OP, r, 0, link ? r : 0, s, 0);
            else if (r)
                out = rv_i(RV_JALR, link ? 1u : 0u, 0, r, 0);
            else if (link)
                out = 0x100073;
        } else {
            unsigned n = f == 6 ? (w >> 7 & 3) << 6 | (w >> 9 & 15) << 2
                                : (w >> 7 & 7) << 6 | (w >> 10 & 7) << 3;
            out = rv_s(f == 5 ? RV_FSTORE : RV_STORE, f == 6 ? 2u : 3u, R_SP, s, (int)n);
        }
    }
    if (!out || !word)
        return false;
    *word = out;
    return true;
}
