#include "jit/rv64/rv64.h"

static bool registers(unsigned a, unsigned b, unsigned c) {
    return (a | b | c) < 32;
}

uint32_t rv_r(unsigned op, unsigned rd, unsigned f, unsigned a, unsigned b, unsigned hi) {
    if (!registers(rd, a, b) || f >= 8 || hi >= 128 || op >= 128)
        return 0;
    return hi << 25 | b << 20 | a << 15 | f << 12 | rd << 7 | op;
}
uint32_t rv_i(unsigned op, unsigned rd, unsigned f, unsigned a, int n) {
    if (n < -2048 || n > 2047)
        return 0;
    unsigned imm = (unsigned)n & 4095;
    return rv_r(op, rd, f, a, imm & 31, imm >> 5);
}
uint32_t rv_s(unsigned op, unsigned f, unsigned a, unsigned b, int n) {
    if (n < -2048 || n > 2047)
        return 0;
    unsigned imm = (unsigned)n & 4095;
    return rv_r(op, imm & 31, f, a, b, imm >> 5);
}
uint32_t rv_b(unsigned f, unsigned a, unsigned b, int n) {
    if (!registers(0, a, b) || f == 2 || f == 3 || f >= 8 || n % 2 || n < -4096 || n > 4094)
        return 0;
    unsigned v = (unsigned)n;
    return ((v >> 12) & 1) << 31 | ((v >> 5) & 63) << 25 | b << 20 | a << 15 | f << 12 |
           ((v >> 1) & 15) << 8 | ((v >> 11) & 1) << 7 | RV_BRANCH;
}
uint32_t rv_j(unsigned rd, int n) {
    if (rd >= 32 || n % 2 || n < -1048576 || n > 1048574)
        return 0;
    unsigned v = (unsigned)n;
    return ((v >> 20) & 1) << 31 | ((v >> 1) & 1023) << 21 | ((v >> 11) & 1) << 20 | (v & 0xff000) |
           rd << 7 | RV_JAL;
}
uint32_t rv_u(unsigned op, unsigned rd, unsigned high20) {
    if ((op != RV_LUI && op != RV_AUIPC) || rd >= 32 || high20 >= (1u << 20))
        return 0;
    return high20 << 12 | rd << 7 | op;
}
uint32_t rv_r4(unsigned op, unsigned rd, unsigned rm, unsigned a, unsigned b, unsigned c,
               unsigned fmt) {
    if ((op != RV_MADD && op != RV_MSUB && op != RV_NMSUB && op != RV_NMADD) || (rm > 4 && rm != 7) ||
        c >= 32 || fmt > 1)
        return 0;
    return rv_r(op, rd, rm, a, b, c << 2 | fmt);
}
uint32_t rv_fence(unsigned pred, unsigned succ) {
    return (pred | succ) < 16 ? rv_i(RV_FENCE, 0, 0, 0, (int)(pred << 4 | succ)) : 0;
}

uint32_t rv_fence_tso(void) {
    return 0x8330000f;
}
uint32_t rv_fence_i(void) {
    return 0x100f;
}
uint32_t rv_csr(unsigned rd, unsigned function, unsigned source, unsigned address) {
    if (address >= 4096 || !function || function == 4)
        return 0;
    return rv_r(RV_SYSTEM, rd, function, source, address & 31, address >> 5);
}
uint32_t rv_atomic(unsigned rd, unsigned width, unsigned address, unsigned value, unsigned op,
                   bool acquire, bool release) {
    if ((width != 2 && width != 3) || op > 28 || (op >= 4 && (op & 3)) || (op == 2 && value))
        return 0;
    return rv_r(RV_AMO, rd, width, address, value,
                op << 2 | (unsigned)acquire << 1 | (unsigned)release);
}
uint32_t rv_float(rv_fp_family family, unsigned format, unsigned f, unsigned rd, unsigned a,
                  unsigned b) {
    if (format > 1 || f > 7)
        return 0;
    switch (family) {
    case RV_FSGNJ:
    case RV_FCOMPARE:
        if (f > 2)
            return 0;
        break;
    case RV_FMINMAX:
        if (f > 1)
            return 0;
        break;
    case RV_FMOVE_TO_INT:
        if (b || f > 1)
            return 0;
        break;
    case RV_FMOVE_FROM_INT:
        if (b || f)
            return 0;
        break;
    case RV_FCVT_TO_INT:
    case RV_FCVT_FROM_INT:
        if (b > 3)
            return 0;
        break;
    case RV_FCVT_FLOAT:
        if (b != 1 - format)
            return 0;
        break;
    case RV_FSQRT:
        if (b)
            return 0;
        break;
    case RV_FADD:
    case RV_FSUB:
    case RV_FMUL:
    case RV_FDIV:
        break;
    default:
        return 0;
    }
    if (f == 5 || f == 6)
        return 0;
    return rv_r(RV_FP, rd, f, a, b, (unsigned)family << 2 | format);
}

static bool compact(unsigned r) {
    return r >= 8 && r < 16;
}

/* Assemble the architectural quadrant, register fields and permuted
   displacement. Reserved encodings return the all-zero illegal halfword. */
uint16_t rv_compressed(rv_c_op op, unsigned r, unsigned s, int imm) {
    if (r >= 32 || s >= 32)
        return 0;
    unsigned v = (unsigned)imm, bits;
    unsigned ci = (v & 32) << 7 | (v & 31) << 2;
    switch (op) {
    case RV_C_ADDI4SPN:
        if (!compact(r) || s || imm <= 0 || v > 1020 || v % 4)
            return 0;
        bits = (v & 48) << 7 | (v & 960) << 1 | (v & 4) << 4 | (v & 8) << 2 | (r - 8) << 2;
        break;
    case RV_C_FLD:
    case RV_C_LW:
    case RV_C_LD:
    case RV_C_FSD:
    case RV_C_SW:
    case RV_C_SD: {
        bool word = op == RV_C_LW || op == RV_C_SW;
        if (!compact(r) || !compact(s) || v > (word ? 124u : 248u) || v % (word ? 4u : 8u))
            return 0;
        unsigned family = op <= RV_C_LD ? (unsigned)op : (unsigned)op + 1;
        bits = family << 13 | (v & 56) << 7 | (s - 8) << 7 | (r - 8) << 2;
        bits |= word ? (v & 4) << 4 | (v & 64) >> 1 : (v & 192) >> 1;
        break;
    }
    case RV_C_NOP:
    case RV_C_EBREAK:
        if (r || s || v)
            return 0;
        bits = op == RV_C_NOP ? 1u : 0x9002u;
        break;
    case RV_C_ADDI:
    case RV_C_ADDIW:
    case RV_C_LI:
    case RV_C_LUI:
        if (s || !r || imm < -32 || imm > 31 || (op == RV_C_LUI && (r == 2 || !imm)))
            return 0;
        bits = (op == RV_C_ADDI    ? 0u
                : op == RV_C_ADDIW ? 1u
                : op == RV_C_LI    ? 2u
                                   : 3u)
                   << 13 |
               ci | r << 7 | 1;
        break;
    case RV_C_ADDI16SP:
        if (r != 2 || s || !imm || imm < -512 || imm > 496 || v % 16)
            return 0;
        bits = 0x6101 | (v & 512) << 3 | (v & 16) << 2 | (v & 64) >> 1 | (v & 384) >> 4 | (v & 32) >> 3;
        break;
    case RV_C_SRLI:
    case RV_C_SRAI:
    case RV_C_ANDI:
        if (!compact(r) || s || (op == RV_C_ANDI ? imm < -32 || imm > 31 : v > 63))
            return 0;
        bits = 0x8001 | ((unsigned)op - RV_C_SRLI) << 10 | (r - 8) << 7 | ci;
        break;
    case RV_C_SUB:
    case RV_C_XOR:
    case RV_C_OR:
    case RV_C_AND:
    case RV_C_SUBW:
    case RV_C_ADDW: {
        if (!compact(r) || !compact(s) || imm)
            return 0;
        unsigned sub = (unsigned)op - RV_C_SUB;
        bits = 0x8c01 | (sub & 4) << 10 | (sub & 3) << 5 | (r - 8) << 7 | (s - 8) << 2;
        break;
    }
    case RV_C_J:
        if (r || s || imm < -2048 || imm > 2046 || v % 2)
            return 0;
        bits = 0xa001 | (v & 2048) << 1 | (v & 16) << 7 | (v & 768) << 1 | (v & 1024) >> 2 |
               (v & 64) << 1 | (v & 128) >> 1 | (v & 14) << 2 | (v & 32) >> 3;
        break;
    case RV_C_BEQZ:
    case RV_C_BNEZ:
        if (!compact(r) || s || imm < -256 || imm > 254 || v % 2)
            return 0;
        bits = (op == RV_C_BEQZ ? 0xc001u : 0xe001u) | (v & 256) << 4 | (v & 24) << 7 | (r - 8) << 7 |
               (v & 192) >> 1 | (v & 6) << 2 | (v & 32) >> 3;
        break;
    case RV_C_SLLI:
        if (!r || s || v > 63)
            return 0;
        bits = r << 7 | ci | 2;
        break;
    case RV_C_FLDSP:
    case RV_C_LWSP:
    case RV_C_LDSP: {
        bool word = op == RV_C_LWSP;
        if (s || (!r && op != RV_C_FLDSP) || v > (word ? 252u : 504u) || v % (word ? 4u : 8u))
            return 0;
        bits = ((unsigned)op - RV_C_FLDSP + 1) << 13 | (v & 32) << 7 | r << 7 | 2;
        bits |= word ? (v & 28) << 2 | (v & 192) >> 4 : (v & 24) << 2 | (v & 448) >> 4;
        break;
    }
    case RV_C_JR:
    case RV_C_JALR:
    case RV_C_MV:
    case RV_C_ADD:
        if (!r || imm || ((op == RV_C_JR || op == RV_C_JALR) != (s == 0)))
            return 0;
        bits = 0x8002 | (op == RV_C_JALR || op == RV_C_ADD ? 0x1000u : 0u) | r << 7 | s << 2;
        break;
    case RV_C_FSDSP:
    case RV_C_SWSP:
    case RV_C_SDSP: {
        bool word = op == RV_C_SWSP;
        if (s || v > (word ? 252u : 504u) || v % (word ? 4u : 8u))
            return 0;
        bits = ((unsigned)op - RV_C_FSDSP + 5) << 13 | r << 2 | 2;
        bits |= word ? (v & 60) << 7 | (v & 192) << 1 : (v & 56) << 7 | (v & 448) << 1;
        break;
    }
    default:
        return 0;
    }
    return (uint16_t)bits;
}

static unsigned element_code(unsigned bytes) {
    return bytes == 1 ? 0u : bytes == 2 ? 1u : bytes == 4 ? 2u : bytes == 8 ? 3u : 4u;
}
uint32_t rv_vset(unsigned size) {
    unsigned sew = element_code(size);
    return sew < 4 ? 0xc0007057u | (sew << 23) | ((16u / size) << 15) : 0;
}
uint32_t rv_vmem(bool store, unsigned size, unsigned reg, unsigned base) {
    unsigned sew = element_code(size);
    if (sew > 3 || reg >= 32 || base >= 32)
        return 0;
    unsigned width = sew ? 4 + sew : 0;
    return 1u << 25 | base << 15 | width << 12 | reg << 7 | (store ? RV_FSTORE : RV_FLOAD);
}
uint32_t rv_vseg(bool store, unsigned nf, unsigned size, unsigned reg, unsigned base) {
    unsigned sew = element_code(size);
    if (sew > 3 || nf < 1 || nf > 4 || reg >= 32 || base >= 32)
        return 0;
    unsigned width = sew ? 4 + sew : 0;
    return ((nf - 1u) << 29) | (1u << 25) | (base << 15) | (width << 12) | (reg << 7) |
           (store ? RV_FSTORE : RV_FLOAD);
}
uint32_t rv_vop(unsigned fn, unsigned mode, unsigned vd, unsigned vs2, unsigned vs1) {
    if (fn >= 64 || mode >= 7 || (vd | vs2 | vs1) >= 32)
        return 0;
    return fn << 26 | 1u << 25 | vs2 << 20 | vs1 << 15 | mode << 12 | vd << 7 | RV_VECTOR;
}
