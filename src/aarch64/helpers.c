#include "aarch64/helpers.h"
#include "cpu/session.h"
#include <string.h>

enum {
    XD = 1,
    XN = 2,
    XM = 4,
    BASE = 8,
    XD_OUT = 16,
    XM_OUT = 32,
    VD = 64,
    VN = 128,
    VM = 256,
    VA = 512,
    VD_OUT = 1024
};
typedef enum {
    PLAIN,
    LITERAL,
    MODIFIED_MASK,
    ATOMIC,
    SCALAR_FP,
    FIXED_FP,
    HALF_INPUT,
    SCALAR_D,
    LANE_CONVERT,
    LANE_FIXED,
    LANES,
    LANES3,
    REDUCTION,
    DUP_SIZE,
    SHIFT_IMM,
    NARROW,
    NARROW_SHIFT,
    WIDEN_SHIFT,
    EXTRACT,
    EXTRACT_LANE,
    COPY_LANE,
    TABLE,
    VECTOR_FP,
    VECTOR_FP_ELEM,
    VECTOR_INT_ELEM,
    SCALED,
    IMMEDIATE,
    INDEXED,
    PAIR,
    STRUCT_LANE,
    STRUCT_ONE,
    STRUCT_TWO,
    STRUCT_THREE,
    STRUCT_FOUR,
    SVE
} shape;
enum {
    MEM = C64_H_MEM,
    MONITOR = C64_H_MONITOR,
    NZCV = C64_H_NZCV,
    FPCR = C64_H_FPCR,
    FPSR = C64_H_FPSR,
    TLS = C64_H_TLS,
    ORDER = C64_H_ORDER,
    CACHE = C64_H_CACHE,
    CONFIG = C64_H_CONFIG
};
typedef struct {
    const char *name;
    c64_helper_fn *execute;
    uint32_t mask, value;
    shape layout;
    unsigned operands, reads, writes, features;
} form;
#define features_system C64_FEATURE_BASE
#define features_atomic C64_FEATURE_BASE
#define features_fp C64_FEATURE_FP
#define features_neon C64_FEATURE_NEON
#define features_crypto C64_FEATURE_NEON
#define features_sve (C64_FEATURE_FP | C64_FEATURE_NEON)
static const form forms[] = {
#define C64_HELPER(id, family, mask, value, layout, regs, reads, writes)                               \
    [C64_H_##id] = {#id, c64_##family, mask, value, layout, regs, reads, writes, features_##family},
#include "aarch64/helper_forms.def"
#undef C64_HELPER
};
static_assert(sizeof(forms) / sizeof(*forms) == C64_HELPER_COUNT);

static uint32_t bit(unsigned r) {
    return UINT32_C(1) << r;
}
static uint32_t gpr_bit(unsigned r) {
    return r == 31 ? 0 : bit(r);
}
static void register_effects(c64_helper *h, unsigned regs) {
    c64_helper_effects *e = &h->effects;
    if (regs & XD)
        e->read_gpr |= gpr_bit(h->rd);
    if (regs & XN)
        e->read_gpr |= gpr_bit(h->rn);
    if (regs & XM)
        e->read_gpr |= gpr_bit(h->rm);
    if (regs & BASE)
        e->read_gpr |= bit(h->rn);
    if (regs & XD_OUT)
        e->write_gpr |= gpr_bit(h->rd);
    if (regs & XM_OUT)
        e->write_gpr |= gpr_bit(h->rm);
    if (regs & VD)
        e->read_vec |= bit(h->rd);
    if (regs & VN)
        e->read_vec |= bit(h->rn);
    if (regs & VM)
        e->read_vec |= bit(h->rm);
    if (regs & VA)
        e->read_vec |= bit(h->ra);
    if (regs & VD_OUT)
        e->write_vec |= bit(h->rd);
}

static bool memory_shape(c64_helper *h, shape layout) {
    uint32_t w = h->word;
    unsigned size = w >> 30, mode = (w >> 10) & 3;
    h->count = 1;
    h->load = (w & (1u << 22)) != 0;
    if (layout >= STRUCT_LANE) {
        h->lane = layout == STRUCT_LANE;
        h->size = h->length;
        if (h->id == C64_H_LD1R) {
            h->size = (uint8_t)(1u << mode);
            h->count = (uint8_t)(1u + ((w >> 21) & 1u) + 2u * ((w >> 13) & 1u));
        }
        if ((h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4) &&
            mode == 3 && h->length == 8)
            return false;
        if (h->lane) {
            unsigned code = (w >> 14) & 3, index = ((w >> 27) & 8) | ((w >> 10) & 7);
            if (code == 0)
                h->size = 1;
            else if (code == 1 && !(index & 1))
                h->size = 2;
            else if (code == 2 && !(index & 3))
                h->size = 4;
            else if (code == 2 && (index & 7) == 1)
                h->size = 8;
            else
                return false;
            h->count = (uint8_t)(1 + ((w >> 21) & 1) + 2 * ((w >> 13) & 1));
            h->lane_index = (uint8_t)(index / h->size);
        }
        if (!h->lane && h->id != C64_H_LD1R)
            h->count = (uint8_t)(1 + layout - STRUCT_ONE);
        h->second = (uint8_t)((h->rd + 1) % 32);
        if (w & (1u << 23)) {
            h->address_mode = C64_ADDR_POST;
            h->register_post = h->rm != 31;
            h->offset = (unsigned)h->size * h->count;
        } else if (h->rm)
            return false;
    } else if (layout == PAIR) {
        mode = (w >> 23) & 3;
        if (size == 3)
            return false;
        h->count = 2;
        h->size = (uint8_t)(4u << size);
        h->second = h->ra;
        h->offset = c64_sign_extend((w >> 15) & 127, 7) * h->size;
        h->address_mode = mode == 1 ? C64_ADDR_POST : mode == 3 ? C64_ADDR_PRE : C64_ADDR_OFFSET;
    } else {
        if (w & (1u << 23)) {
            if (size)
                return false;
            size = 4;
        }
        h->size = (uint8_t)(1u << size);
        if (layout == SCALED) {
            h->address_mode = C64_ADDR_SCALED;
            h->offset = ((w >> 10) & 4095) * h->size;
        } else if (layout == INDEXED) {
            if (!(w & (1u << 14)))
                return false;
            h->address_mode = C64_ADDR_REGISTER;
            h->shift = (uint8_t)((w & 4096) ? size : 0);
        } else {
            if (mode == 2)
                return false;
            h->address_mode = mode == 1 ? C64_ADDR_POST : mode == 3 ? C64_ADDR_PRE : C64_ADDR_UNSCALED;
            h->offset = c64_sign_extend((w >> 12) & 511, 9);
        }
    }
    c64_helper_effects *e = &h->effects;
    if (h->register_post || h->address_mode == C64_ADDR_REGISTER)
        e->read_gpr |= gpr_bit(h->rm);
    if (h->address_mode == C64_ADDR_POST || h->address_mode == C64_ADDR_PRE)
        e->write_gpr |= bit(h->rn);
    uint32_t vectors = bit(h->rd);
    for (unsigned i = 1; i < h->count; ++i)
        vectors |= bit(c64_transfer_register(h, i));
    if (h->load) {
        e->read_state |= MEM;
        e->write_vec |= vectors;
        if (h->lane)
            e->read_vec |= vectors;
    } else {
        e->write_state |= MEM | MONITOR;
        e->read_vec |= vectors;
    }
    return true;
}

static bool resolve(c64_helper *h, shape layout) {
    uint32_t w = h->word;
    unsigned size = (w >> 22) & 3;
    switch (layout) {
    case PLAIN:
        if (h->id == C64_H_CRC32) {
            unsigned sf = w >> 31, sz = (w >> 10) & 3u;
            return (sf == 0 && sz < 3) || (sf == 1 && sz == 3);
        }
        if (h->id == C64_H_FJCVTZS) {
            h->size = 8;
            return true;
        }
        if (h->id == C64_H_DOT || h->id == C64_H_DOT_ELEM || h->id == C64_H_BFDOT ||
            h->id == C64_H_BFDOT_ELEM || h->id == C64_H_USDOT || h->id == C64_H_USDOT_ELEM) {
            h->size = 4;
            if (h->id == C64_H_DOT_ELEM || h->id == C64_H_BFDOT_ELEM || h->id == C64_H_USDOT_ELEM) {
                unsigned hi = (w >> 11) & 1u, lo = (w >> 21) & 1u;
                h->lane_index = (uint8_t)((hi << 1) | lo);
            }
            return true;
        }
        if (h->id == C64_H_BFMLAL_ELEM) {
            h->lane_index = (uint8_t)(((w >> 9) & 4u) | ((w >> 20) & 3u));
            h->rm &= 15u;
            return true;
        }
        if (h->id == C64_H_BFCVTN) {
            if (h->length == 16)
                h->effects.read_vec |= bit(h->rd);
            return true;
        }
        if (h->id == C64_H_MMLA)
            return !((w & (1u << 29)) && (w & (1u << 11)));
        if (h->id == C64_H_SHA_2 || h->id == C64_H_SHA256_3)
            return ((w >> 12) & 3u) != 3u;
        if (h->id == C64_H_FCADD || h->id == C64_H_FCMLA) {
            if (size < 2u || (size == 3u && h->length != 16))
                return false;
            h->size = (uint8_t)(1u << size);
            h->features |= C64_FEATURE_FP;
            return true;
        }
        if (h->id == C64_H_FCMLA_ELEM) {
            h->size = 4;
            h->lane_index = (uint8_t)((w >> 11) & 1u);
            h->features |= C64_FEATURE_FP;
            return true;
        }
        if (h->id == C64_H_MOPS_CPY) {
            if (((w >> 22) & 3u) == 3u)
                return false;
            unsigned op2 = (w >> 12) & 15u;
            if ((op2 & 3u) != 0u)
                return false;
            if (h->rd == 31 || h->rn == 31 || h->rm == 31 || h->rd == h->rn || h->rd == h->rm ||
                h->rn == h->rm)
                return false;
            h->effects.write_gpr |= gpr_bit(h->rn);
            return true;
        }
        if (h->id == C64_H_MOPS_SET) {
            unsigned op2 = (w >> 12) & 15u;
            if ((op2 & 3u) != 0u || op2 >= 12u)
                return false;
            if (h->rd == 31 || h->rn == 31 || h->rd == h->rn || h->rd == h->rm || h->rn == h->rm)
                return false;
            h->effects.write_gpr |= gpr_bit(h->rn);
            return true;
        }
        return true;
    case SVE: return c64_sve_classify(h);
    case LITERAL:
        if (h->id == C64_H_VLDR_LITERAL) {
            unsigned opc = w >> 30;
            if (opc == 3)
                return false;
            h->size = (uint8_t)(4u << opc);
            h->offset = c64_sign_extend((w >> 5) & 0x7ffffu, 19) << 2;
            return true;
        }
        h->size = (w >> 30) == 1 ? 8 : 4;
        h->offset = c64_sign_extend((w >> 5) & 0x7ffffu, 19) << 2;
        return (w >> 30) != 3;
    case MODIFIED_MASK:
        h->size = (w & (1u << 15)) ? 2 : 4;
        return ((w >> 12) & 15) < 12;
    case ATOMIC: {
        if (h->id == C64_H_CASP) {
            if ((h->rm & 1) || (h->rd & 1))
                return false;
            h->size = (w & (1u << 30)) ? 16 : 8;
        } else if (h->id == C64_H_LDXP || h->id == C64_H_STXP) {
            h->size = (w & (1u << 30)) ? 16 : 8;
            if (h->id == C64_H_LDXP)
                h->effects.write_gpr |= gpr_bit(h->ra);
            else
                h->effects.read_gpr |= gpr_bit(h->ra);
        } else if (h->id == C64_H_STLUR || h->id == C64_H_LDAPUR || h->id == C64_H_LDAPURS) {
            unsigned sz = w >> 30;
            if (h->id == C64_H_LDAPURS && sz == 3u)
                return false;
            if (h->id == C64_H_LDAPURS && sz == 2u && (w & (1u << 22)))
                return false;
            h->size = (uint8_t)(1u << sz);
            h->offset = c64_sign_extend((w >> 12) & 511u, 9);
        } else
            h->size = (uint8_t)(1u << (w >> 30));
        bool ordered =
            h->id == C64_H_LDAXR || h->id == C64_H_STLXR || h->id == C64_H_LDAR ||
            h->id == C64_H_STLR || h->id == C64_H_LDAPR;
        if (h->id == C64_H_LDXP || h->id == C64_H_STXP)
            ordered = (w & (1u << 15)) != 0;
        if (h->id == C64_H_CAS || h->id == C64_H_CASP)
            ordered = (w & 0x00408000) != 0;
        if (h->id == C64_H_SWP || h->id == C64_H_LDADD || h->id == C64_H_LDCLR ||
            h->id == C64_H_LDEOR || h->id == C64_H_LDSET || h->id == C64_H_LDSMAX ||
            h->id == C64_H_LDSMIN || h->id == C64_H_LDUMAX || h->id == C64_H_LDUMIN)
            ordered = (w & 0x00c00000) != 0;
        if (ordered) {
            h->effects.read_state |= ORDER;
            h->effects.write_state |= ORDER;
        }
        return true;
    }
    case SCALAR_D:
        h->size = h->length = 8;
        if (h->id == C64_H_USHR_D)
            h->shift = (uint8_t)(64 - ((w >> 16) & 63));
        else if (h->id == C64_H_SHL_D)
            h->shift = (uint8_t)((w >> 16) & 63);
        return true;
    case HALF_INPUT: h->size = 2; return true;
    case LANE_CONVERT:
        if (h->id == C64_H_FADDP_SCALAR) {
            unsigned op = (w >> 12) & 3u;
            bool scalar_pair = (w & (1u << 28)) != 0;
            if (op == 2u)
                return false;
            if (op == 1u && (!scalar_pair || (w & (1u << 23))))
                return false;
            if (!scalar_pair && (w & (1u << 22)))
                return false;
        }
        h->size = (w & (1u << 22)) ? 8 : 4;
        h->features |= C64_FEATURE_NEON;
        return true;
    case LANE_FIXED: {
        if (h->id == C64_H_VFIX_FCVT && (((w >> 11) & 3u) == 1u || ((w >> 11) & 3u) == 2u))
            return false;
        unsigned imm = (w >> 16) & 127;
        if (imm < 32)
            return false;
        h->size = imm >= 64 ? 8 : 4;
        h->shift = (uint8_t)(16u * h->size - imm);
        h->features |= C64_FEATURE_NEON;
        return true;
    }
    case FIXED_FP:
        h->shift = (uint8_t)(64 - ((w >> 10) & 63));
        if (!(w >> 31) && h->shift > 32)
            return false;
        [[fallthrough]];
    case SCALAR_FP:
    case VECTOR_FP:
        h->size = (size & 1) ? 8 : 4;
        if (layout == VECTOR_FP) {
            h->features |= C64_FEATURE_FP;
            if (h->id == C64_H_VFCMP_ZERO && (w & (1u << 29)) && (w & (1u << 13)))
                return false;
            if (h->id == C64_H_VFDIV && (w & (1u << 29)) && (w & (1u << 23)))
                return false;
            if (h->id == C64_H_VUCVTF && !(w & (1u << 23)) && (w & (1u << 13)))
                return false;
            if (h->id == C64_H_VFRINTM && (w & (1u << 29)) && (w & (1u << 23)) && !(w & (1u << 12)))
                return false;
            if (w & (1u << 28)) {
                if (h->length != 16)
                    return false;
                h->length = h->size;
                return true;
            }
        }
        return layout != VECTOR_FP || h->size < h->length;
    case VECTOR_INT_ELEM: {
        if (size != 1 && size != 2)
            return false;
        if (h->id == C64_H_VMUL_ELEM && (w & (1u << 29)) && !(w & (1u << 13)))
            return false;
        if (h->id == C64_H_MLA_ELEM && !(w & (1u << 29)) && !(w & (1u << 13)))
            return false;
        if (h->id == C64_H_SQRDMLAH_ELEM && (w & (1u << 28))) {
            if (h->length != 16)
                return false;
            h->length = (uint8_t)(1u << size);
        }
        unsigned index = ((w >> 10) & 2u) | ((w >> 21) & 1u);
        if (size == 1) {
            index = (index << 1) | (h->rm >> 4);
            h->rm &= 15u;
        }
        h->lane_index = (uint8_t)index;
        h->size = (uint8_t)(1u << size);
        return true;
    }
    case VECTOR_FP_ELEM: {
        unsigned sz = (w >> 22) & 1u, l = (w >> 21) & 1u, hi = (w >> 11) & 1u;
        h->size = sz ? 8 : 4;
        h->features |= C64_FEATURE_FP;
        if (sz && (h->length != 16 || l))
            return false;
        if (w & (1u << 28)) {
            if (h->length != 16)
                return false;
            h->length = h->size;
        }
        h->lane_index = (uint8_t)(sz ? hi : ((hi << 1) | l));
        return true;
    }
    case NARROW:
        if (size == 3)
            return false;
        if (h->id == C64_H_QXTN) {
            unsigned op = (w >> 13) & 3u;
            if (op != 2 && !(op == 1 && (w & (1u << 29))))
                return false;
        }
        h->size = (uint8_t)(1u << size);
        return true;
    case REDUCTION:
        if (h->length == 8 && size == 2)
            return false;
        [[fallthrough]];
    case LANES3:
        if (h->id == C64_H_SQRDMLAH) {
            if (size != 1 && size != 2)
                return false;
            h->size = (uint8_t)(1u << size);
            if (w & (1u << 28)) {
                if (h->length != 16)
                    return false;
                h->length = h->size;
                return true;
            }
            return h->size < h->length;
        }
        if (size == 3 || (h->id == C64_H_REV32 && size >= 2) || (h->id == C64_H_REV16 && size >= 1) ||
            (h->id == C64_H_QDMULH && size == 0) ||
            (h->id == C64_H_UHADD && (w & (1u << 13)) && (w & (1u << 12))))
            return false;
        [[fallthrough]];
    case LANES: h->size = (uint8_t)(1u << size); return h->size < h->length;
    case TABLE:
        h->second = (uint8_t)(1u + ((w >> 13) & 3u));
        for (unsigned k = 0; k < h->second; ++k)
            h->effects.read_vec |= bit((h->rn + k) & 31u);
        return true;
    case EXTRACT: return ((w >> 11) & 15) < h->length;
    case COPY_LANE: {
        unsigned bytes = h->rm & (0u - h->rm);
        if (!bytes || bytes > 8 || (bytes == 8 && h->length != 16))
            return false;
        h->size = (uint8_t)bytes;
        h->lane_index = (uint8_t)(h->rm / (2 * bytes));
        if (h->id == C64_H_INS_ELEMENT)
            h->second = (uint8_t)(((w >> 11) & 15) / bytes);
        return true;
    }
    case EXTRACT_LANE: {
        unsigned imm = h->rm, bytes = imm & -imm;
        bool signed_move = !(w & (1u << 12));
        if (!bytes || (signed_move ? bytes >= (h->length == 16 ? 8u : 4u)
                                   : bytes > 8 || (bytes == 8) != (h->length == 16)))
            return false;
        h->size = (uint8_t)bytes;
        h->lane_index = (uint8_t)(imm / (2 * bytes));
        return true;
    }
    case DUP_SIZE:
        h->size = h->rm;
        return h->size == 1 || h->size == 2 || h->size == 4 || (h->size == 8 && h->length == 16);
    case SHIFT_IMM:
    case WIDEN_SHIFT:
    case NARROW_SHIFT: {
        if ((h->id == C64_H_QSHL_IMM || h->id == C64_H_QSHL_IMM_SCALAR || h->id == C64_H_QSHRN) &&
            !(w & (1u << 29)) && !(w & (1u << 12)))
            return false;
        unsigned imm = (w >> 16) & 127;
        if (imm < 8)
            return false;
        unsigned width = imm >= 64 ? 64 : imm >= 32 ? 32 : imm >= 16 ? 16 : 8;
        bool scalar = h->id == C64_H_QSHL_IMM_SCALAR || h->id == C64_H_SHR_D ||
                      h->id == C64_H_SRA_D || h->id == C64_H_SLI_D;
        if (scalar)
            h->length = (uint8_t)(width / 8);
        else if (width == 64 && (h->length == 8 || layout != SHIFT_IMM))
            return false;
        h->size = (uint8_t)(width / 8);
        h->shift = (uint8_t)(h->id == C64_H_SHL || h->id == C64_H_QSHL_IMM ||
                                     h->id == C64_H_QSHL_IMM_SCALAR ||
                                     ((h->id == C64_H_SLI || h->id == C64_H_SLI_D) && (w & (1u << 12))) ||
                                     layout == WIDEN_SHIFT
                                 ? imm - width
                                 : 2 * width - imm);
        return true;
    }
    default: return memory_shape(h, layout);
    }
}

/* Preserve registry priority while indexing by top 8 bits plus bits [15:12]
   (4096 compact buckets, <= 21 entries per bucket, empty for common scalar ALU
   and branch encodings). Storing mask/value inline avoids striding 48-byte form
   records until an encoding actually matches. */
typedef struct {
    uint32_t mask, value;
    uint16_t id;
} helper_bucket_entry;
typedef struct {
    uint16_t start, count;
} helper_bucket;
enum { HELPER_BUCKETS = 4096, HELPER_ENTRIES_CAP = 8192 };
static_assert(C64_HELPER_COUNT <= UINT16_MAX);
static helper_bucket helper_buckets[HELPER_BUCKETS];
static helper_bucket_entry helper_entries[HELPER_ENTRIES_CAP];
static int helper_index_state;

static inline unsigned helper_key(uint32_t w) {
    return ((w >> 20) & 0xff0u) | ((w >> 12) & 0xfu);
}

static void index_helpers(void) {
    int expected = 0;
    if (!__atomic_compare_exchange_n(&helper_index_state, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&helper_index_state, __ATOMIC_ACQUIRE) != 2)
            ;
        return;
    }
    uint16_t counts[HELPER_BUCKETS] = {0};
    for (unsigned i = 0; i < C64_HELPER_COUNT; ++i) {
        unsigned km = helper_key(forms[i].mask);
        unsigned kv = helper_key(forms[i].value) & km;
        unsigned var = (~km) & (HELPER_BUCKETS - 1u);
        unsigned bits = var;
        for (;;) {
            ++counts[kv | bits];
            if (!bits)
                break;
            bits = (bits - 1u) & var;
        }
    }
    uint16_t total = 0;
    for (unsigned b = 0; b < HELPER_BUCKETS; ++b) {
        helper_buckets[b].start = total;
        helper_buckets[b].count = counts[b];
        total = (uint16_t)(total + counts[b]);
        counts[b] = 0;
    }
    for (unsigned i = 0; i < C64_HELPER_COUNT; ++i) {
        unsigned km = helper_key(forms[i].mask);
        unsigned kv = helper_key(forms[i].value) & km;
        unsigned var = (~km) & (HELPER_BUCKETS - 1u);
        unsigned bits = var;
        for (;;) {
            unsigned b = kv | bits;
            unsigned pos = helper_buckets[b].start + counts[b]++;
            if (pos < HELPER_ENTRIES_CAP)
                helper_entries[pos] = (helper_bucket_entry){
                    .mask = forms[i].mask, .value = forms[i].value, .id = (uint16_t)i};
            if (!bits)
                break;
            bits = (bits - 1u) & var;
        }
    }
    __atomic_store_n(&helper_index_state, 2, __ATOMIC_RELEASE);
}

bool c64_helper_classify(uint32_t w, c64_helper *out) {
    if (!out)
        return false;
    if (__builtin_expect(__atomic_load_n(&helper_index_state, __ATOMIC_ACQUIRE) != 2, 0))
        index_helpers();
    helper_bucket b = helper_buckets[helper_key(w)];
    if (!b.count)
        return false;
    const helper_bucket_entry *e = &helper_entries[b.start];
    for (unsigned k = 0; k < b.count; ++k) {
        if ((w & e[k].mask) != e[k].value)
            continue;
        unsigned i = e[k].id;
        const form *f = &forms[i];
        c64_helper h = {.word = w,
                        .id = (c64_helper_id)i,
                        .features = f->features,
                        .rd = (uint8_t)(w & 31),
                        .rn = (uint8_t)((w >> 5) & 31),
                        .rm = (uint8_t)((w >> 16) & 31),
                        .ra = (uint8_t)((w >> 10) & 31),
                        .size = 1,
                        .length = (w & (1u << 30)) ? 16 : 8,
                        .effects = {.read_state = f->reads, .write_state = f->writes}};
        if (h.length == 16 && (h.id == C64_H_XTN || h.id == C64_H_ADDHN || h.id == C64_H_SHRN ||
                               h.id == C64_H_QXTN || h.id == C64_H_QSHRN))
            h.effects.read_vec |= bit(h.rd);
        if (h.id == C64_H_VFP_PRECISION || h.id == C64_H_VFIX_FCVT || h.id == C64_H_FADDP_SCALAR)
            h.features |= C64_FEATURE_FP;
        if (!resolve(&h, f->layout) || (h.id == C64_H_VFIX_FCVT && h.size == h.length))
            continue;
        register_effects(&h, f->operands);
        *out = h;
        return true;
    }
    return false;
}

bool c64_helper_verify(const c64_helper *h) {
    c64_helper expected;
    if (!h || !c64_helper_classify(h->word, &expected))
        return false;
    return expected.id == h->id && expected.features == h->features &&
           !memcmp(&expected.effects, &h->effects, sizeof(h->effects)) &&
           expected.address_mode == h->address_mode && expected.offset == h->offset &&
           expected.rd == h->rd && expected.rn == h->rn && expected.rm == h->rm &&
           expected.ra == h->ra && expected.size == h->size && expected.length == h->length &&
           expected.shift == h->shift && expected.count == h->count && expected.second == h->second &&
           expected.load == h->load && expected.lane == h->lane &&
           expected.lane_index == h->lane_index && expected.register_post == h->register_post;
}
const char *c64_helper_name(c64_helper_id id) {
    return (unsigned)id < C64_HELPER_COUNT ? forms[id].name : "unknown";
}
c64_exit_kind c64_helper_execute(c64_engine *e, const c64_helper *h, c64_fault *fault) {
    if (!e || !fault || !c64_helper_verify(h))
        return C64_EXIT_INTERNAL;
    if (!c64_profile_supports(&e->profile, h->features))
        return C64_EXIT_UNSUPPORTED;
    return c64_helper_execute_verified(e, h, fault);
}
c64_exit_kind c64_helper_execute_verified(c64_engine *e, const c64_helper *h, c64_fault *fault) {
    return forms[h->id].execute(e, h, fault);
}
