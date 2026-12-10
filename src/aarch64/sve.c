#include "aarch64/helpers.h"
#include "base/endian.h"
#include "cpu/session.h"
#include <math.h>
#include <string.h>

/* ARMv9 SVE / SVE2 execution at fixed VL = 128 bits (16 bytes, 16 predicate bits).
   Z0..Z31 alias c64_guest_context.v[0..31]; P0..P15 and FFR live in c64_engine. */

static inline uint32_t gpr_bit(unsigned r) { return r == 31u ? 0u : (UINT32_C(1) << r); }
static inline uint32_t base_bit(unsigned r) { return UINT32_C(1) << r; }
static inline uint32_t vec_bit(unsigned r) { return UINT32_C(1) << (r & 31u); }

static inline uint64_t z_lane(c64_vector128 v, unsigned idx, unsigned sz) {
    unsigned pos = idx * sz;
    return ((pos < 8u ? v.lo : v.hi) >> ((pos & 7u) * 8u)) & c64_low_mask(sz * 8u);
}

static inline void z_put(c64_vector128 *v, unsigned idx, unsigned sz, uint64_t val) {
    unsigned pos = idx * sz;
    uint64_t *half = pos < 8u ? &v->lo : &v->hi;
    uint64_t mask = c64_low_mask(sz * 8u);
    unsigned sh = (pos & 7u) * 8u;
    *half = (*half & ~(mask << sh)) | ((val & mask) << sh);
}

static inline bool p_active(uint16_t p, unsigned idx, unsigned sz) {
    return (((unsigned)p >> (idx * sz)) & 1u) != 0;
}

static inline void p_set(uint16_t *p, unsigned idx, unsigned sz, bool val) {
    unsigned bit = idx * sz;
    if (val)
        *p = (uint16_t)(*p | (1u << bit));
    else
        *p = (uint16_t)(*p & ~(1u << bit));
}

static void sve_pred_test(c64_guest_context *c, uint16_t mask, uint16_t res, unsigned sz) {
    unsigned count = 16u / sz;
    bool first = false, any = false, last = false, seen = false;
    for (unsigned i = 0; i < count; ++i) {
        if (!p_active(mask, i, sz))
            continue;
        bool b = p_active(res, i, sz);
        if (!seen) {
            first = b;
            seen = true;
        }
        if (b)
            any = true;
        last = b;
    }
    uint32_t nzcv = (first ? (1u << 31) : 0u) | (!any ? (1u << 30) : 0u) |
                    (!last ? (1u << 29) : 0u);
    c->nzcv = nzcv;
}

static unsigned sve_pattern_count(unsigned pat, unsigned sz) {
    unsigned elems = 16u / sz;
    if (pat == 0u || pat == 31u)
        return elems;
    if (pat >= 1u && pat <= 8u)
        return elems >= pat ? pat : 0u;
    if (pat == 9u)
        return elems >= 16u ? 16u : 0u;
    if (pat == 29u)
        return elems - (elems % 4u);
    if (pat == 30u)
        return elems - (elems % 3u);
    return 0u;
}

static uint64_t sve_sat_signed(int64_t val, unsigned bits) {
    int64_t smin = -(INT64_C(1) << (bits - 1u));
    int64_t smax = (INT64_C(1) << (bits - 1u)) - 1;
    if (val > smax)
        return (uint64_t)smax;
    if (val < smin)
        return (uint64_t)smin;
    return (uint64_t)val;
}

static uint64_t sve_sqadd(uint64_t a, uint64_t b, unsigned bits) {
    if (bits == 64u) {
        int64_t sa = (int64_t)a, sb = (int64_t)b;
        int64_t r;
        if (__builtin_add_overflow(sa, sb, &r))
            return sa < 0 ? (UINT64_C(1) << 63) : INT64_MAX;
        return (uint64_t)r;
    }
    int64_t sa = (int64_t)c64_sign_extend(a, bits);
    int64_t sb = (int64_t)c64_sign_extend(b, bits);
    return sve_sat_signed(sa + sb, bits);
}

static uint64_t sve_sqsub(uint64_t a, uint64_t b, unsigned bits) {
    if (bits == 64u) {
        int64_t sa = (int64_t)a, sb = (int64_t)b;
        int64_t r;
        if (__builtin_sub_overflow(sa, sb, &r))
            return sa < 0 ? (UINT64_C(1) << 63) : INT64_MAX;
        return (uint64_t)r;
    }
    int64_t sa = (int64_t)c64_sign_extend(a, bits);
    int64_t sb = (int64_t)c64_sign_extend(b, bits);
    return sve_sat_signed(sa - sb, bits);
}

static uint64_t sve_uqadd(uint64_t a, uint64_t b, unsigned bits) {
    uint64_t mask = c64_low_mask(bits);
    uint64_t r = a + b;
    return (r < a || r > mask) ? mask : r;
}

static uint64_t sve_uqsub(uint64_t a, uint64_t b) { return a > b ? a - b : 0u; }

static uint64_t sve_mulh(uint64_t a, uint64_t b, unsigned bits, bool unsign) {
    if (bits < 64u) {
        if (unsign)
            return (a * b) >> bits;
        int64_t sa = (int64_t)c64_sign_extend(a, bits);
        int64_t sb = (int64_t)c64_sign_extend(b, bits);
        uint64_t p = (uint64_t)(sa * sb);
        return p >> bits;
    }
    /* 64x64->128 high half without __int128 for strict C23 -Wpedantic */
    uint64_t a0 = (uint32_t)a, a1 = a >> 32;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0;
    uint64_t p01 = a0 * b1;
    uint64_t p10 = a1 * b0;
    uint64_t p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    if (!unsign) {
        if ((int64_t)a < 0)
            hi -= b;
        if ((int64_t)b < 0)
            hi -= a;
    }
    return hi;
}

static uint64_t sve_fp_imm8(unsigned imm8, unsigned sz) {
    unsigned sign = (imm8 >> 7) & 1u;
    unsigned exp_hi = (imm8 >> 6) & 1u;
    unsigned exp_lo = (imm8 >> 4) & 3u;
    unsigned frac = imm8 & 15u;
    if (sz == 2u) {
        unsigned exp = (exp_hi ? 12u : 16u) + exp_lo;
        return ((uint64_t)sign << 15) | ((uint64_t)exp << 10) | ((uint64_t)frac << 6);
    }
    if (sz == 4u) {
        unsigned exp = (exp_hi ? 124u : 128u) + exp_lo;
        return ((uint64_t)sign << 31) | ((uint64_t)exp << 23) | ((uint64_t)frac << 19);
    }
    unsigned exp = (exp_hi ? 1020u : 1024u) + exp_lo;
    return ((uint64_t)sign << 63) | ((uint64_t)exp << 52) | ((uint64_t)frac << 48);
}

static uint64_t sve_fp_const(unsigned sz, unsigned which) {
    /* which: 0 = 0.0, 1 = 0.5, 2 = 1.0, 3 = 2.0 */
    if (which == 0u)
        return 0u;
    if (sz == 2u)
        return which == 1u ? 0x3800u : which == 2u ? 0x3c00u : 0x4000u;
    if (sz == 4u)
        return which == 1u ? 0x3f000000u : which == 2u ? 0x3f800000u : 0x40000000u;
    return which == 1u ? UINT64_C(0x3fe0000000000000)
         : which == 2u ? UINT64_C(0x3ff0000000000000)
                       : UINT64_C(0x4000000000000000);
}

static bool sve_decode_bitmask(uint32_t w, uint64_t *out, unsigned *esize_out) {
    unsigned n = (w >> 17) & 1u;
    unsigned immr = (w >> 11) & 63u;
    unsigned imms = (w >> 5) & 63u;
    unsigned len = 0;
    uint32_t pat = (n << 6) | ((~imms) & 63u);
    if (!pat)
        return false;
    for (unsigned b = 6; b > 0; --b) {
        if (pat & (1u << b)) {
            len = b;
            break;
        }
    }
    if (len < 1u)
        return false;
    unsigned esz = 1u << len;
    unsigned levels = esz - 1u;
    unsigned s = imms & levels;
    unsigned r = immr & levels;
    if (s == levels)
        return false;
    uint64_t welem = c64_low_mask(s + 1u);
    if (r)
        welem = ((welem >> r) | (welem << (esz - r))) & c64_low_mask(esz);
    uint64_t res = 0;
    for (unsigned pos = 0; pos < 64u; pos += esz)
        res |= welem << pos;
    *out = res;
    if (esize_out)
        *esize_out = esz / 8u;
    return true;
}

static uint64_t sve_rbit(uint64_t v, unsigned bits) {
    uint64_t r = 0;
    for (unsigned i = 0; i < bits; ++i)
        if ((v >> i) & 1u)
            r |= UINT64_C(1) << (bits - 1u - i);
    return r;
}

static uint64_t sve_rev_bytes(uint64_t v, unsigned elem_bytes, unsigned sub_bytes) {
    uint64_t r = 0;
    unsigned chunks = elem_bytes / sub_bytes;
    for (unsigned c = 0; c < chunks; ++c) {
        for (unsigned b = 0; b < sub_bytes; ++b) {
            unsigned src = c * sub_bytes + b;
            unsigned dst = c * sub_bytes + (sub_bytes - 1u - b);
            r |= ((v >> (src * 8u)) & 0xffu) << (dst * 8u);
        }
    }
    return r;
}

static uint64_t sve_poly_mul(uint64_t a, uint64_t b, unsigned bits) {
    uint64_t r = 0;
    for (unsigned i = 0; i < bits; ++i)
        if ((b >> i) & 1u)
            r ^= a << i;
    return r;
}

static bool sve_decode_tszh_imm(unsigned tsz_imm, unsigned *esize, unsigned *imm_raw,
                                bool is_left) {
    /* tsz_imm is 7 bits: [23:22] | [20:16] or [22:16] depending on encoding.
       Highest set bit selects esize: 1xxxxxx=D(8), 01xxxxx=S(4), 001xxxx=H(2), 0001xxx=B(1). */
    unsigned width = 0;
    if (tsz_imm & 64u)
        width = 64u;
    else if (tsz_imm & 32u)
        width = 32u;
    else if (tsz_imm & 16u)
        width = 16u;
    else if (tsz_imm & 8u)
        width = 8u;
    else
        return false;
    *esize = width / 8u;
    *imm_raw = is_left ? (tsz_imm - width) : (2u * width - tsz_imm);
    return true;
}

/* SVE contiguous LD1/ST1 dtype (bits[24:21]) lookup table */
typedef struct {
    uint8_t msz;
    uint8_t esz;
    bool sign_ext;
} sve_dtype;

static const sve_dtype sve_dtypes[16] = {
    [0] = {1, 1, false},  [1] = {1, 2, false},  [2] = {1, 4, false},  [3] = {1, 8, false},
    [4] = {4, 8, true},   [5] = {2, 2, false},  [6] = {2, 4, false},  [7] = {2, 8, false},
    [8] = {2, 8, true},   [9] = {2, 4, true},   [10] = {4, 4, false}, [11] = {4, 8, false},
    [12] = {1, 8, true},  [13] = {1, 4, true},  [14] = {1, 2, true},  [15] = {8, 8, false},
};

/* Classify/validate and execute share the same decoder via `exec` flag:
   when e == NULL, we only validate the word and populate h->effects. */
static c64_exit_kind sve_dispatch_int(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
    c64_guest_context *c = e ? &e->context : NULL;
    unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    unsigned pg = (w >> 10) & 7u;
    unsigned sz_bits = (w >> 22) & 3u;
    unsigned esz = 1u << sz_bits;
    unsigned bits = esz * 8u;
    unsigned count = 16u / esz;

    /* 1. Unpredicated integer binary: ADD/SUB/SQADD/UQADD/SQSUB/UQSUB (0x04200000) */
    if ((w & 0xff20e000u) == 0x04200000u) {
        unsigned op = (w >> 10) & 7u;
        if (op == 2u || op == 3u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), r = 0;
            switch (op) {
            case 0: r = a + b; break;
            case 1: r = a - b; break;
            case 4: r = sve_sqadd(a, b, bits); break;
            case 5: r = sve_uqadd(a, b, bits); break;
            case 6: r = sve_sqsub(a, b, bits); break;
            case 7: r = sve_uqsub(a, b); break;
            default: break;
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 2. Unpredicated bitwise: AND/ORR/EOR/BIC (0x04203000) */
    if ((w & 0xff20fc00u) == 0x04203000u) {
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res;
        switch (sz_bits) {
        case 0: res = (c64_vector128){vn.lo & vm.lo, vn.hi & vm.hi}; break;
        case 1: res = (c64_vector128){vn.lo | vm.lo, vn.hi | vm.hi}; break;
        case 2: res = (c64_vector128){vn.lo ^ vm.lo, vn.hi ^ vm.hi}; break;
        default: res = (c64_vector128){vn.lo & ~vm.lo, vn.hi & ~vm.hi}; break;
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 3. SVE2 bitwise ternary: EOR3/BCAX/BSL/BSL1N/BSL2N/NBSL (0x04203800) */
    if ((w & 0xff20f800u) == 0x04203800u) {
        unsigned op = ((w >> 21) & 6u) | ((w >> 10) & 1u);
        /* 0:EOR3, 1:BSL, 2:BCAX, 3:BSL1N, 5:BSL2N, 7:NBSL */
        if (op == 4u || op == 6u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        uint64_t dl = vd.lo, dh = vd.hi, nl = vn.lo, nh = vn.hi, ml = vm.lo, mh = vm.hi;
        switch (op) {
        case 0: res = (c64_vector128){dl ^ nl ^ ml, dh ^ nh ^ mh}; break;
        case 2: res = (c64_vector128){dl ^ (nl & ~ml), dh ^ (nh & ~mh)}; break;
        case 1: res = (c64_vector128){(nl & dl) | (ml & ~dl), (nh & dh) | (mh & ~dh)}; break;
        case 3: res = (c64_vector128){(~nl & dl) | (ml & ~dl), (~nh & dh) | (mh & ~dh)}; break;
        case 5: res = (c64_vector128){(nl & dl) | (~ml & ~dl), (nh & dh) | (~mh & ~dh)}; break;
        case 7: res = (c64_vector128){~((nl & dl) | (ml & ~dl)), ~((nh & dh) | (mh & ~dh))}; break;
        default: break;
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 4. SVE2 XAR (0x04203400, tsz:imm3 in [23:22,20:16]) */
    if ((w & 0xff20fc00u) == 0x04203400u || (w & 0xff00fc00u) == 0x04003400u) {
        unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
        unsigned xsz = 0, rot = 0;
        if (!sve_decode_tszh_imm(tsz_imm, &xsz, &rot, false))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned xbits = xsz * 8u, xcnt = 16u / xsz;
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < xcnt; ++i) {
            uint64_t x = (z_lane(vd, i, xsz) ^ z_lane(vn, i, xsz)) & c64_low_mask(xbits);
            unsigned r = rot % xbits;
            uint64_t v = r ? ((x >> r) | (x << (xbits - r))) : x;
            z_put(&res, i, xsz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 5. SVE2 SQDMULH / SQRDMULH unpredicated (0x04207000) */
    if ((w & 0xff20f800u) == 0x04207000u) {
        bool round = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
            int64_t sb = (int64_t)c64_sign_extend(z_lane(vm, i, esz), bits);
            int64_t smin = bits == 64u ? INT64_MIN : -(INT64_C(1) << (bits - 1u));
            int64_t smax = bits == 64u ? INT64_MAX : (INT64_C(1) << (bits - 1u)) - 1;
            uint64_t v;
            if (sa == smin && sb == smin) {
                v = (uint64_t)smax;
            } else if (bits < 64u) {
                int64_t prod = 2 * (sa * sb) + (round ? (INT64_C(1) << (bits - 1u)) : 0);
                v = prod >= 0 ? ((uint64_t)prod >> bits) : ~((~(uint64_t)prod) >> bits);
            } else {
                uint64_t lo = (uint64_t)sa * (uint64_t)sb;
                uint64_t hi = sve_mulh((uint64_t)sa, (uint64_t)sb, 64u, false);
                uint64_t carry = round ? (lo >> 62) & 1u : 0u;
                v = (hi << 1) | (lo >> 63);
                if (round && ((lo >> 62) & 1u)) {
                    /* Add 2^63 to 2*(sa*sb) = add 2^62 to sa*sb */
                    uint64_t lo2 = lo + (UINT64_C(1) << 62);
                    uint64_t hi2 = hi + (lo2 < lo ? 1u : 0u);
                    v = (hi2 << 1) | (lo2 >> 63);
                }
                (void)carry;
            }
            z_put(&res, i, esz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 6. Predicated integer binary (0x04000000, bit21=0, bits[15:13]=000) */
    if ((w & 0xff20e000u) == 0x04000000u) {
        unsigned op = (w >> 16) & 31u;
        if (op == 2u || (op >= 4u && op <= 7u) || op == 14u || op == 15u || op == 17u ||
            (op >= 28u))
            return C64_EXIT_UNSUPPORTED;
        if ((op >= 20u && op <= 23u) && (esz < 4u))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(vd, i, esz), b = z_lane(vn, i, esz), r = 0;
            int64_t sa = (int64_t)c64_sign_extend(a, bits);
            int64_t sb = (int64_t)c64_sign_extend(b, bits);
            switch (op) {
            case 0: r = a + b; break;
            case 1: r = a - b; break;
            case 3: r = b - a; break;
            case 8: r = sa > sb ? a : b; break;
            case 9: r = a > b ? a : b; break;
            case 10: r = sa < sb ? a : b; break;
            case 11: r = a < b ? a : b; break;
            case 12: {
                int64_t d = sa > sb ? sa - sb : sb - sa;
                r = (uint64_t)d;
                break;
            }
            case 13: r = a > b ? a - b : b - a; break;
            case 16: r = a * b; break;
            case 18: r = sve_mulh(a, b, bits, false); break;
            case 19: r = sve_mulh(a, b, bits, true); break;
            case 20: /* SDIV */
                if (sb == 0)
                    r = 0;
                else if (bits == 32u && sa == INT32_MIN && sb == -1)
                    r = (uint64_t)(uint32_t)INT32_MIN;
                else if (bits == 64u && sa == INT64_MIN && sb == -1)
                    r = (uint64_t)INT64_MIN;
                else
                    r = (uint64_t)(sa / sb);
                break;
            case 21: r = b == 0 ? 0 : a / b; break;
            case 22: /* SDIVR */
                if (sa == 0)
                    r = 0;
                else if (bits == 32u && sb == INT32_MIN && sa == -1)
                    r = (uint64_t)(uint32_t)INT32_MIN;
                else if (bits == 64u && sb == INT64_MIN && sa == -1)
                    r = (uint64_t)INT64_MIN;
                else
                    r = (uint64_t)(sb / sa);
                break;
            case 23: r = a == 0 ? 0 : b / a; break;
            case 24: r = a | b; break;
            case 25: r = a ^ b; break;
            case 26: r = a & b; break;
            case 27: r = a & ~b; break;
            default: break;
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 7. Predicated integer MLA/MLS/MAD/MSB (bits[15:13]: 010=MLA, 011=MLS, 110=MAD, 111=MSB) */
    if ((w & 0xff206000u) == 0x04004000u || (w & 0xff206000u) == 0x04006000u) {
        /* Wait: bits[15:13]: 010=MLA(0x4000), 011=MLS(0x6000), 110=MAD(0xc000), 111=MSB(0xe000) */
        unsigned op3 = (w >> 13) & 7u;
        if (op3 == 2u || op3 == 3u || op3 == 6u || op3 == 7u) {
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
            uint16_t p = e->sve_p[pg];
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                uint64_t d = z_lane(vd, i, esz), n = z_lane(vn, i, esz), m = z_lane(vm, i, esz);
                uint64_t r = 0;
                if (op3 == 2u)
                    r = d + n * m;
                else if (op3 == 3u)
                    r = d - n * m;
                else if (op3 == 6u)
                    r = m + d * n;
                else
                    r = m - d * n;
                z_put(&res, i, esz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
    }

    /* 8. Predicated integer shifts by immediate (0x04008000, bit21=0, bit20=0) */
    if ((w & 0xff20e000u) == 0x04008000u && ((w >> 19) & 3u) == 0u) {
        unsigned op = (w >> 16) & 7u;
        if (op == 2u || op >= 5u)
            return C64_EXIT_UNSUPPORTED;
        bool is_left = (op == 3u);
        unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 5) & 31u);
        unsigned ssz = 0, sh = 0;
        if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned sbits = ssz * 8u, scnt = 16u / ssz;
        c64_vector128 vd = c->v[rd], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < scnt; ++i) {
            if (!p_active(p, i, ssz))
                continue;
            uint64_t a = z_lane(vd, i, ssz), r = 0;
            if (op == 0u) { /* ASR */
                int64_t sa = (int64_t)c64_sign_extend(a, sbits);
                r = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
                                : (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
            } else if (op == 1u) { /* LSR */
                r = sh >= sbits ? 0u : (a >> sh);
            } else if (op == 3u) { /* LSL */
                r = sh >= sbits ? 0u : (a << sh);
            } else { /* ASRD: arithmetic shift right for divide (round toward 0) */
                int64_t sa = (int64_t)c64_sign_extend(a, sbits);
                if (sa >= 0)
                    r = sh >= sbits ? 0u : ((uint64_t)sa >> sh);
                else if (sh >= sbits)
                    r = 0u;
                else {
                    uint64_t mag = (uint64_t)(-(sa + 1)) + 1u;
                    r = (uint64_t)(-(int64_t)(mag >> sh));
                }
            }
            z_put(&res, i, ssz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 9. Predicated shifts by vector (0x04108000) */
    if ((w & 0xff38e000u) == 0x04108000u) {
        unsigned op = (w >> 16) & 7u;
        if (op == 2u || op == 6u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        bool rev = (op >= 4u);
        unsigned base_op = op & 3u;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(rev ? vn : vd, i, esz);
            uint64_t sh = z_lane(rev ? vd : vn, i, esz);
            uint64_t r = 0;
            if (base_op == 0u) {
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                r = sh >= bits ? (sa < 0 ? UINT64_MAX : 0u)
                               : (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
            } else if (base_op == 1u) {
                r = sh >= bits ? 0u : (a >> sh);
            } else {
                r = sh >= bits ? 0u : (a << sh);
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 10. Unpredicated shifts by immediate (0x04209000) */
    if ((w & 0xff20f000u) == 0x04209000u) {
        unsigned op = (w >> 10) & 3u;
        if (op == 2u)
            return C64_EXIT_UNSUPPORTED;
        bool is_left = (op == 3u);
        unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
        unsigned ssz = 0, sh = 0;
        if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned sbits = ssz * 8u, scnt = 16u / ssz;
        c64_vector128 vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < scnt; ++i) {
            uint64_t a = z_lane(vn, i, ssz), r = 0;
            if (op == 0u) {
                int64_t sa = (int64_t)c64_sign_extend(a, sbits);
                r = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
                                : (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
            } else if (op == 1u) {
                r = sh >= sbits ? 0u : (a >> sh);
            } else {
                r = sh >= sbits ? 0u : (a << sh);
            }
            z_put(&res, i, ssz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 11. Unpredicated shifts by wide 64-bit element (0x04208000) */
    if ((w & 0xff20f000u) == 0x04208000u) {
        unsigned op = (w >> 10) & 3u;
        if (op == 2u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, i, esz);
            uint64_t sh = z_lane(vm, (i * esz) / 8u, 8u);
            uint64_t r = 0;
            if (op == 0u) {
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                r = sh >= bits ? (sa < 0 ? UINT64_MAX : 0u)
                               : (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
            } else if (op == 1u) {
                r = sh >= bits ? 0u : (a >> sh);
            } else {
                r = sh >= bits ? 0u : (a << sh);
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 12. Predicated unary integer/bitwise/FP-sign (0x0410a000) */
    if ((w & 0xff30e000u) == 0x0410a000u) {
        unsigned op = (w >> 16) & 15u;
        if (op == 15u)
            return C64_EXIT_UNSUPPORTED;
        if ((op == 0u || op == 1u) && esz < 2u)
            return C64_EXIT_UNSUPPORTED;
        if ((op == 2u || op == 3u) && esz < 4u)
            return C64_EXIT_UNSUPPORTED;
        if ((op == 4u || op == 5u) && esz < 8u)
            return C64_EXIT_UNSUPPORTED;
        if ((op == 12u || op == 13u) && esz < 2u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz), r = 0;
            switch (op) {
            case 0: r = c64_sign_extend(a & 0xffu, 8u); break;
            case 1: r = a & 0xffu; break;
            case 2: r = c64_sign_extend(a & 0xffffu, 16u); break;
            case 3: r = a & 0xffffu; break;
            case 4: r = c64_sign_extend(a & 0xffffffffu, 32u); break;
            case 5: r = a & 0xffffffffu; break;
            case 6: {
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                r = sa < 0 ? (uint64_t)(0u - (uint64_t)sa) : (uint64_t)sa;
                break;
            }
            case 7: r = 0u - a; break;
            case 8: { /* CLS */
                uint64_t sign = UINT64_C(1) << (bits - 1u);
                uint64_t v = ((a & sign) ? ~a : a) & c64_low_mask(bits);
                r = v == 0u ? (bits - 1u)
                            : ((unsigned)__builtin_clzll(v) - (64u - bits) - 1u);
                break;
            }
            case 9: /* CLZ */
                r = a == 0u ? bits : ((unsigned)__builtin_clzll(a) - (64u - bits));
                break;
            case 10: r = (unsigned)__builtin_popcountll(a); break;
            case 11: r = a == 0u ? 1u : 0u; break;
            case 12: r = a & ~(UINT64_C(1) << (bits - 1u)); break;
            case 13: r = a ^ (UINT64_C(1) << (bits - 1u)); break;
            case 14: r = ~a; break;
            default: break;
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 13. Predicated reverse: REVB/REVH/REVW/RBIT (0x05248000..0x05e78000) */
    if ((w & 0xff3ce000u) == 0x05248000u) {
        unsigned op = (w >> 16) & 3u;
        if ((op == 0u && esz < 2u) || (op == 1u && esz < 4u) || (op == 2u && esz < 8u))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz), r = 0;
            if (op == 0u)
                r = sve_rev_bytes(a, esz, 2u);
            else if (op == 1u)
                r = sve_rev_bytes(a, esz, 4u);
            else if (op == 2u)
                r = sve_rev_bytes(a, esz, 8u);
            else
                r = sve_rbit(a, bits);
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 14. MOVPRFX unpredicated (0x0420bc00) and predicated /Z /M (0x04102000) */
    if ((w & 0xfffffc00u) == 0x0420bc00u) {
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c->v[rd] = c->v[rn];
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3ee000u) == 0x04102000u) {
        bool merging = (w & (1u << 16)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | (merging ? vec_bit(rd) : 0u);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], res = merging ? c->v[rd] : (c64_vector128){0};
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, i, esz, z_lane(vn, i, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 15. Predicated reductions: SADDV/UADDV/SMAXV/UMAXV/SMINV/UMINV/ORV/EORV/ANDV (0x04002000) */
    if ((w & 0xff20e000u) == 0x04002000u && ((w >> 16) & 31u) != 16u && ((w >> 16) & 31u) != 17u) {
        unsigned op = (w >> 16) & 31u;
        if (op != 0u && op != 1u && !(op >= 8u && op <= 11u) && !(op >= 24u && op <= 26u))
            return C64_EXIT_UNSUPPORTED;
        if (op == 0u && esz == 8u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p = e->sve_p[pg];
        uint64_t acc = 0;
        if (op == 8u)
            acc = UINT64_C(1) << (bits - 1u);
        else if (op == 10u)
            acc = (UINT64_C(1) << (bits - 1u)) - 1u;
        else if (op == 11u || op == 26u)
            acc = c64_low_mask(bits);
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz);
            switch (op) {
            case 0: acc += c64_sign_extend(a, bits); break;
            case 1: acc += a; break;
            case 8:
                if ((int64_t)c64_sign_extend(a, bits) > (int64_t)c64_sign_extend(acc, bits))
                    acc = a;
                break;
            case 9:
                if (a > acc)
                    acc = a;
                break;
            case 10:
                if ((int64_t)c64_sign_extend(a, bits) < (int64_t)c64_sign_extend(acc, bits))
                    acc = a;
                break;
            case 11:
                if (a < acc)
                    acc = a;
                break;
            case 24: acc |= a; break;
            case 25: acc ^= a; break;
            case 26: acc &= a; break;
            default: break;
            }
        }
        unsigned dsz = (op == 0u || op == 1u) ? 8u : esz;
        c->v[rd] = (c64_vector128){.lo = acc & c64_low_mask(dsz * 8u), .hi = 0};
        return C64_EXIT_BLOCK;
    }

    /* 16. INDEX (0x04204000) */
    if ((w & 0xff20f000u) == 0x04204000u) {
        unsigned mode = (w >> 10) & 3u;
        *ok = true;
        if (!e) {
            if (mode & 1u)
                h->effects.read_gpr |= gpr_bit(rn);
            if (mode & 2u)
                h->effects.read_gpr |= gpr_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint64_t start = (mode & 1u) ? c64_gpr(c, rn) : c64_sign_extend(rn, 5u);
        uint64_t step = (mode & 2u) ? c64_gpr(c, rm) : c64_sign_extend(rm, 5u);
        c64_vector128 res = {0};
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, start + (uint64_t)i * step);
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 17. RDVL / ADDVL / ADDPL (0x04205000) */
    if ((w & 0xfffff800u) == 0x04bf5000u || (w & 0xffa0f800u) == 0x04205000u) {
        bool is_rdvl = (w & 0xfffff800u) == 0x04bf5000u;
        bool is_addpl = !is_rdvl && ((w & (1u << 22)) != 0);
        *ok = true;
        if (!e) {
            if (is_rdvl)
                h->effects.write_gpr |= gpr_bit(rd);
            else {
                h->effects.read_gpr |= base_bit(rm);
                h->effects.write_gpr |= base_bit(rd);
            }
            return C64_EXIT_BLOCK;
        }
        int64_t imm = (int64_t)c64_sign_extend((w >> 5) & 63u, 6u);
        if (is_rdvl) {
            c64_set_gpr(c, rd, (uint64_t)(imm * 16));
        } else {
            uint64_t base = *c64_base_reg(c, rm);
            *c64_base_reg(c, rd) = base + (uint64_t)(imm * (is_addpl ? 2 : 16));
        }
        return C64_EXIT_BLOCK;
    }

    /* 18. CNT[BHWD], INC[BHWD], DEC[BHWD] (scalar & vector) & SQINC/UQINC/SQDEC/UQDEC */
    if ((w & 0xff20f000u) == 0x0420e000u || (w & 0xff30f800u) == 0x0430c000u ||
        (w & 0xff20e000u) == 0x0420c000u) {
        bool is_vec = ((w >> 13) & 1u) == 0u;
        unsigned op_top = (w >> 20) & 3u;
        unsigned op_lo = (w >> 10) & 3u;
        unsigned pat = (w >> 5) & 31u;
        unsigned imm4 = ((w >> 16) & 15u) + 1u;
        bool is_cnt = !is_vec && op_top == 2u && op_lo == 0u;
        bool is_incdec_scalar = !is_vec && op_top == 3u && (op_lo == 0u || op_lo == 1u);
        bool is_incdec_vec = is_vec && op_top == 3u && (op_lo == 0u || op_lo == 1u);
        bool is_sat_scalar = !is_vec && (op_top == 2u && op_lo >= 2u);
        (void)is_sat_scalar;
        if (is_cnt || is_incdec_scalar || is_incdec_vec) {
            if (is_incdec_vec && esz == 1u)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                if (is_incdec_vec) {
                    h->effects.read_vec |= vec_bit(rd);
                    h->effects.write_vec |= vec_bit(rd);
                } else {
                    if (!is_cnt)
                        h->effects.read_gpr |= gpr_bit(rd);
                    h->effects.write_gpr |= gpr_bit(rd);
                }
                return C64_EXIT_BLOCK;
            }
            uint64_t delta = (uint64_t)sve_pattern_count(pat, esz) * imm4;
            if (is_cnt) {
                c64_set_gpr(c, rd, delta);
            } else if (is_incdec_scalar) {
                uint64_t cur = c64_gpr(c, rd);
                c64_set_gpr(c, rd, op_lo == 0u ? cur + delta : cur - delta);
            } else {
                c64_vector128 vd = c->v[rd], res = {0};
                for (unsigned i = 0; i < count; ++i) {
                    uint64_t a = z_lane(vd, i, esz);
                    z_put(&res, i, esz, op_lo == 0u ? a + delta : a - delta);
                }
                c->v[rd] = res;
            }
            return C64_EXIT_BLOCK;
        }
    }

    /* 19. Bitwise immediate: ORR/EOR/AND/DUPM (0x05000000, bit21=0, bit20=0, bit19=0, bit18=0) */
    if ((w & 0xff3c0000u) == 0x05000000u) {
        uint64_t imm = 0;
        if (!sve_decode_bitmask(w, &imm, NULL))
            return C64_EXIT_UNSUPPORTED;
        unsigned opc = (w >> 22) & 3u;
        *ok = true;
        if (!e) {
            if (opc != 3u)
                h->effects.read_vec |= vec_bit(rd);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd];
        if (opc == 0u)
            c->v[rd] = (c64_vector128){vd.lo | imm, vd.hi | imm};
        else if (opc == 1u)
            c->v[rd] = (c64_vector128){vd.lo ^ imm, vd.hi ^ imm};
        else if (opc == 2u)
            c->v[rd] = (c64_vector128){vd.lo & imm, vd.hi & imm};
        else
            c->v[rd] = (c64_vector128){imm, imm};
        return C64_EXIT_BLOCK;
    }

    /* 20. DUP (GPR) 0x05203800, DUP (indexed) 0x05202000, REV 0x05383800,
           INSR (GPR/FP) 0x05243800/0x05343800, SUNPK/UUNPK 0x05303800..0x05333800 */
    if ((w & 0xff3ffc00u) == 0x05203800u) { /* DUP Zd.<T>, Rn */
        *ok = true;
        if (!e) {
            h->effects.read_gpr |= base_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint64_t v = *c64_base_reg(c, rn);
        c64_vector128 res = {0};
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, v);
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff20fc00u) == 0x05202000u) { /* DUP Zd.<T>, Zn.<T>[idx] */
        unsigned imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
        if (!imm)
            return C64_EXIT_UNSUPPORTED;
        unsigned dsz = imm & (0u - imm);
        if (dsz > 8u)
            return C64_EXIT_UNSUPPORTED;
        unsigned idx = imm / (2u * dsz);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned dcnt = 16u / dsz;
        uint64_t val = idx < dcnt ? z_lane(c->v[rn], idx, dsz) : 0u;
        c64_vector128 res = {0};
        for (unsigned i = 0; i < dcnt; ++i)
            z_put(&res, i, dsz, val);
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3ffc00u) == 0x05383800u) { /* REV Zd.<T>, Zn.<T> */
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, z_lane(vn, count - 1u - i, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff2ffc00u) == 0x05243800u) { /* INSR Zd.<T>, Rn / Vn */
        bool is_vec = (w & (1u << 20)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | (is_vec ? vec_bit(rn) : 0u);
            if (!is_vec)
                h->effects.read_gpr |= gpr_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], res = {0};
        uint64_t first = is_vec ? z_lane(c->v[rn], 0u, esz) : c64_gpr(c, rn);
        z_put(&res, 0u, esz, first);
        for (unsigned i = 1; i < count; ++i)
            z_put(&res, i, esz, z_lane(vd, i - 1u, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3cfc00u) == 0x05303800u) { /* SUNPKLO/HI, UUNPKLO/HI */
        if (esz == 1u)
            return C64_EXIT_UNSUPPORTED;
        bool hi = (w & (1u << 16)) != 0;
        bool uns = (w & (1u << 17)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned ssz = esz / 2u;
        c64_vector128 vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t v = z_lane(vn, hi ? (count + i) : i, ssz);
            if (!uns)
                v = c64_sign_extend(v, ssz * 8u);
            z_put(&res, i, esz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 21. PUNPKLO / PUNPKHI (0x05304000 / 0x05314000) */
    if ((w & 0xfffeff00u) == 0x05304000u && ((w >> 4) & 1u) == 0u && ((w >> 9) & 1u) == 0u) {
        bool hi = (w & (1u << 16)) != 0;
        *ok = true;
        if (!e)
            return C64_EXIT_BLOCK;
        uint16_t src = e->sve_p[rn & 15u];
        uint16_t dst = 0;
        for (unsigned i = 0; i < 8u; ++i)
            if (((unsigned)src >> (hi ? 8u + i : i)) & 1u)
                dst |= (uint16_t)(1u << (2u * i));
        e->sve_p[rd & 15u] = dst;
        return C64_EXIT_BLOCK;
    }

    /* 22. CPY (scalar GPR / SIMD / imm) */
    if ((w & 0xff3fe000u) == 0x0528a000u || (w & 0xff3fe000u) == 0x05208000u) {
        bool is_gpr = (w & (1u << 19)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | (is_gpr ? 0u : vec_bit(rn));
            if (is_gpr)
                h->effects.read_gpr |= base_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint64_t val = is_gpr ? *c64_base_reg(c, rn) : z_lane(c->v[rn], 0u, esz);
        c64_vector128 res = c->v[rd];
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, i, esz, val);
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff308000u) == 0x05100000u) { /* CPY Zd.<T>, Pg/{M,Z}, #imm8{, lsl #8} */
        unsigned pg4 = (w >> 16) & 15u;
        bool merging = (w & (1u << 14)) != 0;
        bool sh8 = (w & (1u << 13)) != 0;
        if (sh8 && esz == 1u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            if (merging)
                h->effects.read_vec |= vec_bit(rd);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint64_t imm = c64_sign_extend((w >> 5) & 255u, 8u) << (sh8 ? 8u : 0u);
        c64_vector128 res = merging ? c->v[rd] : (c64_vector128){0};
        uint16_t p = e->sve_p[pg4];
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, i, esz, imm);
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 23. SEL Zd, Pg, Zn, Zm (0x0520c000) */
    if ((w & 0xff20c000u) == 0x0520c000u) {
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        uint16_t p = e->sve_p[pg4];
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, z_lane(p_active(p, i, esz) ? vn : vm, i, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 24. EXT (0x05200000, bits[15:13]==000) */
    if ((w & 0xffe0e000u) == 0x05200000u) {
        unsigned idx = (((w >> 16) & 31u) << 3) | ((w >> 10) & 7u);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint8_t buf[32];
        c64_store_le64(buf, c->v[rd].lo);
        c64_store_le64(buf + 8, c->v[rd].hi);
        c64_store_le64(buf + 16, c->v[rn].lo);
        c64_store_le64(buf + 24, c->v[rn].hi);
        uint8_t out[16];
        for (unsigned i = 0; i < 16u; ++i)
            out[i] = (idx + i < 32u) ? buf[idx + i] : buf[(idx + i) & 31u];
        c->v[rd] = (c64_vector128){c64_load_le64(out), c64_load_le64(out + 8)};
        return C64_EXIT_BLOCK;
    }

    /* 25. TBL / TBX (0x05203000, 0x05202c00) */
    if ((w & 0xff20fc00u) == 0x05203000u || (w & 0xff20fc00u) == 0x05202c00u) {
        bool is_tbx = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm) | (is_tbx ? vec_bit(rd) : 0u);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = is_tbx ? c->v[rd] : (c64_vector128){0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t idx = z_lane(vm, i, esz);
            if (idx < count)
                z_put(&res, i, esz, z_lane(vn, (unsigned)idx, esz));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 26. ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2 (0x05206000) */
    if ((w & 0xff20e000u) == 0x05206000u) {
        unsigned op = (w >> 10) & 7u;
        if (op >= 6u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        unsigned half = count / 2u;
        for (unsigned i = 0; i < count; ++i) {
            uint64_t v = 0;
            switch (op) {
            case 0: v = z_lane((i & 1u) ? vm : vn, i / 2u, esz); break;
            case 1: v = z_lane((i & 1u) ? vm : vn, half + i / 2u, esz); break;
            case 2: v = z_lane(i < half ? vn : vm, 2u * (i % half), esz); break;
            case 3: v = z_lane(i < half ? vn : vm, 2u * (i % half) + 1u, esz); break;
            case 4: v = z_lane((i & 1u) ? vm : vn, i & ~1u, esz); break;
            case 5: v = z_lane((i & 1u) ? vm : vn, (i & ~1u) + 1u, esz); break;
            default: break;
            }
            z_put(&res, i, esz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 27. SPLICE (0x052c8000), COMPACT (0x05218000) */
    if ((w & 0xff3fe000u) == 0x052c8000u) {
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
        uint16_t p = e->sve_p[pg];
        int first = -1, last = -1;
        for (unsigned i = 0; i < count; ++i) {
            if (p_active(p, i, esz)) {
                if (first < 0)
                    first = (int)i;
                last = (int)i;
            }
        }
        unsigned out_i = 0;
        if (first >= 0) {
            for (unsigned i = (unsigned)first; i <= (unsigned)last; ++i)
                z_put(&res, out_i++, esz, z_lane(vd, i, esz));
        }
        for (unsigned j = 0; out_i < count; ++j)
            z_put(&res, out_i++, esz, z_lane(vn, j, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3fe000u) == 0x05218000u) {
        if (esz < 4u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], res = {0};
        uint16_t p = e->sve_p[pg];
        unsigned out_i = 0;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, out_i++, esz, z_lane(vn, i, esz));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 28. LASTA/LASTB & CLASTA/CLASTB (scalar GPR, scalar FP, vector) */
    if ((w & 0xff3ee000u) == 0x0520a000u || (w & 0xff3ee000u) == 0x05228000u ||
        (w & 0xff3ee000u) == 0x0530a000u || (w & 0xff3ee000u) == 0x052a8000u ||
        (w & 0xff3ee000u) == 0x05288000u) {
        bool is_b = (w & (1u << 16)) != 0;
        bool is_cond = (w & (1u << 19)) != 0 || (w & (1u << 20)) != 0;
        bool is_gpr = (w & (1u << 13)) != 0;
        bool is_vec = !is_gpr && is_cond && ((w & (1u << 17)) == 0);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            if (is_gpr) {
                if (is_cond)
                    h->effects.read_gpr |= gpr_bit(rd);
                h->effects.write_gpr |= gpr_bit(rd);
            } else {
                if (is_cond)
                    h->effects.read_vec |= vec_bit(rd);
                h->effects.write_vec |= vec_bit(rd);
            }
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p = e->sve_p[pg];
        int last = -1;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                last = (int)i;
        uint64_t val = 0;
        if (last >= 0) {
            unsigned idx = is_b ? (unsigned)last : (((unsigned)last + 1u) % count);
            val = z_lane(vn, idx, esz);
        } else if (!is_cond) {
            val = z_lane(vn, is_b ? (count - 1u) : 0u, esz);
        } else {
            if (is_gpr)
                val = c64_gpr(c, rd);
            else if (!is_vec)
                val = z_lane(c->v[rd], 0u, esz);
            else
                return C64_EXIT_BLOCK; /* CLASTA/B vector with no active lane keeps Zd */
        }
        if (is_gpr) {
            c64_set_gpr(c, rd, esz == 8u ? val : (uint32_t)val);
        } else if (is_vec) {
            c64_vector128 res = {0};
            for (unsigned i = 0; i < count; ++i)
                z_put(&res, i, esz, val);
            c->v[rd] = res;
        } else {
            c->v[rd] = (c64_vector128){.lo = val, .hi = 0};
        }
        return C64_EXIT_BLOCK;
    }

    return C64_EXIT_UNSUPPORTED;
}

static c64_exit_kind sve_dispatch_pred(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
    c64_guest_context *c = e ? &e->context : NULL;
    unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    unsigned pg = (w >> 10) & 7u;
    unsigned sz_bits = (w >> 22) & 3u;
    unsigned esz = 1u << sz_bits;
    unsigned bits = esz * 8u;
    unsigned count = 16u / esz;

    /* 1. Unpredicated integer immediate ALU & DUP/FDUP (0x2520c000) */
    if ((w & 0xff20c000u) == 0x2520c000u) {
        unsigned op = (w >> 16) & 31u;
        bool sh = (w & (1u << 13)) != 0;
        unsigned imm8 = (w >> 5) & 255u;
        if (op == 25u) { /* FDUP Zd.<T>, #imm8 */
            if (esz == 1u || sh)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            uint64_t fp = sve_fp_imm8(imm8, esz);
            c64_vector128 res = {0};
            for (unsigned i = 0; i < count; ++i)
                z_put(&res, i, esz, fp);
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
        if (op == 0u || op == 1u || op == 3u || (op >= 4u && op <= 11u) || op == 16u || op == 24u) {
            bool is_sh_op = (op <= 7u || op == 24u);
            if (sh && (!is_sh_op || esz == 1u))
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                if (op != 24u)
                    h->effects.read_vec |= vec_bit(rd);
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            bool uns_imm = (op <= 7u || op == 9u || op == 11u);
            uint64_t imm = (uns_imm ? (uint64_t)imm8 : c64_sign_extend(imm8, 8u)) << (sh ? 8u : 0u);
            c64_vector128 vd = c->v[rd], res = {0};
            for (unsigned i = 0; i < count; ++i) {
                uint64_t a = z_lane(vd, i, esz), r = 0;
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                int64_t si = (int64_t)c64_sign_extend(imm, bits);
                switch (op) {
                case 0: r = a + imm; break;
                case 1: r = a - imm; break;
                case 3: r = imm - a; break;
                case 4: r = sve_sqadd(a, imm, bits); break;
                case 5: r = sve_uqadd(a, imm, bits); break;
                case 6: r = sve_sqsub(a, imm, bits); break;
                case 7: r = sve_uqsub(a, imm); break;
                case 8: r = sa > si ? a : imm; break;
                case 9: r = a > imm ? a : imm; break;
                case 10: r = sa < si ? a : imm; break;
                case 11: r = a < imm ? a : imm; break;
                case 16: r = a * imm; break;
                case 24: r = imm; break;
                default: break;
                }
                z_put(&res, i, esz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
    }

    /* 2. PTRUE / PTRUES (0x2518e000) & PFALSE (0x2518e400) */
    if ((w & 0xff3efc10u) == 0x2518e000u) {
        bool sets_flags = (w & (1u << 16)) != 0;
        unsigned pat = (w >> 5) & 31u;
        *ok = true;
        if (!e) {
            if (sets_flags)
                h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        unsigned n = sve_pattern_count(pat, esz);
        uint16_t res = 0;
        for (unsigned i = 0; i < n; ++i)
            p_set(&res, i, esz, true);
        e->sve_p[rd & 15u] = res;
        if (sets_flags)
            sve_pred_test(c, 0xffffu, res, esz);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xfffffff0u) == 0x2518e400u) {
        *ok = true;
        if (!e)
            return C64_EXIT_BLOCK;
        e->sve_p[rd & 15u] = 0u;
        return C64_EXIT_BLOCK;
    }

    /* 3. WHILELT/LE/LO/LS/GE/GT/HI/HS/RW/WR (0x25200000..0x25e03c00) */
    if ((w & 0xff20c000u) == 0x25200000u) {
        unsigned op_hi = (w >> 11) & 7u;
        unsigned op_lo = (w >> 4) & 1u;
        bool sf = (w & (1u << 12)) != 0;
        bool is_cmp = (op_hi == 0u || op_hi == 1u || op_hi == 2u || op_hi == 3u) &&
                      ((w & (1u << 10)) != 0 || op_hi == 0u || op_hi == 2u || op_hi == 3u);
        bool is_rw = (op_hi == 6u) && sf && ((w & (1u << 10)) == 0);
        if (is_cmp || is_rw) {
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= gpr_bit(rn) | gpr_bit(rm);
                h->effects.write_state |= C64_H_NZCV;
                return C64_EXIT_BLOCK;
            }
            uint64_t op1 = c64_gpr(c, rn), op2 = c64_gpr(c, rm);
            if (!sf) {
                op1 = (uint32_t)op1;
                op2 = (uint32_t)op2;
            }
            uint16_t res = 0;
            bool active = true;
            for (unsigned i = 0; i < count; ++i) {
                if (active) {
                    if (is_rw) {
                        uint64_t diff = op2 - op1;
                        active = (diff >= (uint64_t)(i + 1u) * esz) || (diff == 0u && op_lo == 0u);
                        if (op_lo == 1u) /* WHILERW */
                            active = (op1 + i * esz < op2) || (op2 + esz <= op1);
                        else /* WHILEWR */
                            active = (op1 + i * esz < op2) || (op2 <= op1);
                    } else {
                        uint64_t cur = sf ? (op1 + i) : (uint32_t)(op1 + i);
                        bool uns = (op_hi & 1u) != 0 || ((w & (1u << 11)) != 0);
                        /* Exact decoding from objdump:
                           whilelt: bit11=0, bit10=1, bit4=0
                           whilele: bit11=0, bit10=1, bit4=1
                           whilelo: bit11=1, bit10=1, bit4=0
                           whilels: bit11=1, bit10=1, bit4=1
                           whilege: bit11=0, bit10=0, bit4=0
                           whilegt: bit11=0, bit10=0, bit4=1
                           whilehs: bit11=1, bit10=0, bit4=0
                           whilehi: bit11=1, bit10=0, bit4=1 */
                        bool lt_mode = (w & (1u << 10)) != 0;
                        uns = (w & (1u << 11)) != 0;
                        if (lt_mode) {
                            if (uns)
                                active = op_lo ? (cur <= op2) : (cur < op2);
                            else {
                                int64_t s1 = sf ? (int64_t)cur : (int64_t)(int32_t)cur;
                                int64_t s2 = sf ? (int64_t)op2 : (int64_t)(int32_t)op2;
                                active = op_lo ? (s1 <= s2) : (s1 < s2);
                            }
                            /* Check wrap on cur */
                            if (i > 0u) {
                                uint64_t prev = sf ? (op1 + i - 1u) : (uint32_t)(op1 + i - 1u);
                                if (uns && cur < prev)
                                    active = false;
                                if (!uns) {
                                    int64_t sp = sf ? (int64_t)prev : (int64_t)(int32_t)prev;
                                    int64_t sc = sf ? (int64_t)cur : (int64_t)(int32_t)cur;
                                    if (sc < sp)
                                        active = false;
                                }
                            }
                        } else {
                            uint64_t dec = sf ? (op1 - i) : (uint32_t)(op1 - i);
                            if (uns)
                                active = op_lo ? (dec > op2) : (dec >= op2);
                            else {
                                int64_t s1 = sf ? (int64_t)dec : (int64_t)(int32_t)dec;
                                int64_t s2 = sf ? (int64_t)op2 : (int64_t)(int32_t)op2;
                                active = op_lo ? (s1 > s2) : (s1 >= s2);
                            }
                        }
                    }
                }
                p_set(&res, i, esz, active);
            }
            e->sve_p[rd & 15u] = res;
            sve_pred_test(c, 0xffffu, res, esz);
            return C64_EXIT_BLOCK;
        }
    }

    /* 4. PTEST (0x2550c000) */
    if ((w & 0xffffc21fu) == 0x2550c000u) {
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t mask = e->sve_p[pg4];
        uint16_t pn = e->sve_p[rn & 15u];
        sve_pred_test(c, mask, (uint16_t)(pn & mask), 1u);
        return C64_EXIT_BLOCK;
    }

    /* 5. Predicate logical: AND/BIC/EOR/SEL/ORR/ORN/NOR/NAND + S (0x25004000) */
    if ((w & 0xff30c000u) == 0x25004000u && ((w >> 14) & 3u) == 1u) {
        /* Exclude BRKA/B/N which have bits[20:16] == 0x10 or 0x18 */
        if (((w >> 20) & 1u) == 0u) {
            unsigned pg4 = (w >> 10) & 15u;
            bool o2 = (w & (1u << 23)) != 0;
            bool sets_flags = (w & (1u << 22)) != 0;
            bool o3 = (w & (1u << 9)) != 0;
            bool o4 = (w & (1u << 4)) != 0;
            if (!o2 && sets_flags && o3 && o4)
                return C64_EXIT_UNSUPPORTED; /* SEL has no S form */
            *ok = true;
            if (!e) {
                if (sets_flags)
                    h->effects.write_state |= C64_H_NZCV;
                return C64_EXIT_BLOCK;
            }
            uint16_t p_g = e->sve_p[pg4];
            uint16_t p_n = e->sve_p[rn & 15u];
            uint16_t p_m = e->sve_p[rm & 15u];
            uint16_t res = 0;
            if (!o2 && !o3 && !o4)
                res = (uint16_t)(p_g & p_n & p_m); /* AND */
            else if (!o2 && !o3 && o4)
                res = (uint16_t)(p_g & p_n & ~p_m); /* BIC */
            else if (!o2 && o3 && !o4)
                res = (uint16_t)(p_g & (p_n ^ p_m)); /* EOR */
            else if (!o2 && o3 && o4)
                res = (uint16_t)((p_g & p_n) | (~p_g & p_m)); /* SEL */
            else if (o2 && !o3 && !o4)
                res = (uint16_t)(p_g & (p_n | p_m)); /* ORR */
            else if (o2 && !o3 && o4)
                res = (uint16_t)(p_g & (p_n | ~p_m)); /* ORN */
            else if (o2 && o3 && !o4)
                res = (uint16_t)(p_g & ~(p_n | p_m)); /* NOR */
            else
                res = (uint16_t)(p_g & ~(p_n & p_m)); /* NAND */
            e->sve_p[rd & 15u] = res;
            if (sets_flags)
                sve_pred_test(c, p_g, res, 1u);
            return C64_EXIT_BLOCK;
        }
    }

    /* 6. BRKA/BRKB (+S, /Z, /M), BRKPA/BRKPB (+S), BRKN (+S) */
    if ((w & 0xff3fc200u) == 0x25104000u) { /* BRKA/BRKB */
        bool is_b = (w & (1u << 23)) != 0;
        bool sets_flags = (w & (1u << 22)) != 0;
        bool merging = (w & (1u << 4)) != 0;
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            if (sets_flags)
                h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u];
        uint16_t res = merging ? e->sve_p[rd & 15u] : 0u;
        bool brk = false;
        for (unsigned i = 0; i < 16u; ++i) {
            if (p_active(p_g, i, 1u)) {
                if (is_b && p_active(p_n, i, 1u))
                    brk = true;
                p_set(&res, i, 1u, !brk);
                if (!is_b && p_active(p_n, i, 1u))
                    brk = true;
            }
        }
        e->sve_p[rd & 15u] = res;
        if (sets_flags)
            sve_pred_test(c, p_g, res, 1u);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffb0c200u) == 0x2500c000u) { /* BRKPA/BRKPB */
        bool is_b = (w & (1u << 4)) != 0;
        bool sets_flags = (w & (1u << 22)) != 0;
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            if (sets_flags)
                h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u], p_m = e->sve_p[rm & 15u];
        uint16_t res = 0;
        bool brk = false;
        for (unsigned i = 0; i < 16u; ++i)
            if (p_active(p_g, i, 1u) && p_active(p_n, i, 1u))
                brk = true;
        for (unsigned i = 0; i < 16u; ++i) {
            if (p_active(p_g, i, 1u)) {
                if (is_b && p_active(p_m, i, 1u))
                    brk = true;
                p_set(&res, i, 1u, !brk);
                if (!is_b && p_active(p_m, i, 1u))
                    brk = true;
            }
        }
        e->sve_p[rd & 15u] = res;
        if (sets_flags)
            sve_pred_test(c, p_g, res, 1u);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffbfc210u) == 0x25184000u) { /* BRKN */
        bool sets_flags = (w & (1u << 22)) != 0;
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            if (sets_flags)
                h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[pg4], p_n = e->sve_p[rn & 15u];
        bool last = false;
        for (unsigned i = 0; i < 16u; ++i)
            if (p_active(p_g, i, 1u))
                last = p_active(p_n, i, 1u);
        uint16_t res = last ? e->sve_p[rd & 15u] : 0u;
        e->sve_p[rd & 15u] = res;
        if (sets_flags)
            sve_pred_test(c, 0xffffu, res, 1u);
        return C64_EXIT_BLOCK;
    }

    /* 7. PFIRST (0x2558c000), PNEXT (0x2519c400) */
    if ((w & 0xfffffe10u) == 0x2558c000u) {
        *ok = true;
        if (!e) {
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[rn & 15u], res = e->sve_p[rd & 15u];
        for (unsigned i = 0; i < 16u; ++i) {
            if (p_active(p_g, i, 1u)) {
                p_set(&res, i, 1u, true);
                break;
            }
        }
        e->sve_p[rd & 15u] = res;
        sve_pred_test(c, p_g, res, 1u);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3ffe10u) == 0x2519c400u) {
        *ok = true;
        if (!e) {
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[rn & 15u], p_d = e->sve_p[rd & 15u], res = 0;
        int next = 0;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p_d, i, esz))
                next = (int)i + 1;
        for (unsigned i = (unsigned)next; i < count; ++i) {
            if (p_active(p_g, i, esz)) {
                p_set(&res, i, esz, true);
                break;
            }
        }
        e->sve_p[rd & 15u] = res;
        sve_pred_test(c, p_g, res, esz);
        return C64_EXIT_BLOCK;
    }

    /* 8. RDFFR / RDFFRS / WRFFR / SETFFR */
    if ((w & 0xfffffff0u) == 0x2519f000u) { /* RDFFR unpred */
        *ok = true;
        if (e)
            e->sve_p[rd & 15u] = e->sve_ffr;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffbffe10u) == 0x2518f000u) { /* RDFFR(S) pred */
        bool sets_flags = (w & (1u << 22)) != 0;
        *ok = true;
        if (!e) {
            if (sets_flags)
                h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        uint16_t p_g = e->sve_p[rn & 15u];
        uint16_t res = (uint16_t)(e->sve_ffr & p_g);
        e->sve_p[rd & 15u] = res;
        if (sets_flags)
            sve_pred_test(c, p_g, res, 1u);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xfffffe1fu) == 0x25289000u) { /* WRFFR */
        *ok = true;
        if (e)
            e->sve_ffr = e->sve_p[rn & 15u];
        return C64_EXIT_BLOCK;
    }
    if (w == 0x252c9000u) { /* SETFFR */
        *ok = true;
        if (e)
            e->sve_ffr = 0xffffu;
        return C64_EXIT_BLOCK;
    }

    /* 9. CNTP / INCP / DECP */
    if ((w & 0xff3fc200u) == 0x25208000u) { /* CNTP Xd, Pg, Pn.<T> */
        unsigned pg4 = (w >> 10) & 15u;
        *ok = true;
        if (!e) {
            h->effects.write_gpr |= gpr_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint16_t mask = (uint16_t)(e->sve_p[pg4] & e->sve_p[rn & 15u]);
        unsigned cnt = 0;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(mask, i, esz))
                ++cnt;
        c64_set_gpr(c, rd, cnt);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff3ef600u) == 0x252c8000u) { /* INCP / DECP scalar & vector */
        bool is_dec = (w & (1u << 16)) != 0;
        bool is_gpr = (w & (1u << 11)) != 0;
        if (!is_gpr && esz == 1u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            if (is_gpr) {
                h->effects.read_gpr |= gpr_bit(rd);
                h->effects.write_gpr |= gpr_bit(rd);
            } else {
                h->effects.read_vec |= vec_bit(rd);
                h->effects.write_vec |= vec_bit(rd);
            }
            return C64_EXIT_BLOCK;
        }
        uint16_t pm = e->sve_p[rn & 15u];
        uint64_t cnt = 0;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(pm, i, esz))
                ++cnt;
        if (is_gpr) {
            uint64_t cur = c64_gpr(c, rd);
            c64_set_gpr(c, rd, is_dec ? cur - cnt : cur + cnt);
        } else {
            c64_vector128 vd = c->v[rd], res = {0};
            for (unsigned i = 0; i < count; ++i) {
                uint64_t a = z_lane(vd, i, esz);
                z_put(&res, i, esz, is_dec ? a - cnt : a + cnt);
            }
            c->v[rd] = res;
        }
        return C64_EXIT_BLOCK;
    }

    /* 10. Integer vector compares: reg-reg (0x24000000), reg-wide (0x24002000),
           reg-simm5 (0x25000000), reg-uimm7 (0x2420c000) */
    if ((w & 0xff200000u) == 0x24000000u) {
        bool bit15 = (w & (1u << 15)) != 0;
        bool bit14 = (w & (1u << 14)) != 0;
        bool bit13 = (w & (1u << 13)) != 0;
        bool o2 = (w & (1u << 4)) != 0;
        bool is_wide = bit13;
        if (!bit15 && !bit14 && !bit13) { /* CMPHS / CMPHI */
            *ok = true;
        } else if (bit15 && !bit14 && !bit13) { /* CMPGE / CMPGT */
            *ok = true;
        } else if (bit15 && !bit14 && bit13) { /* CMPEQ / CMPNE (wait: bit15=1,14=0,13=1 -> a420) */
            *ok = true;
            is_wide = false;
        } else if (!bit15 && bit13) { /* wide signed/eq: 0x24002000=EQ/NE, 4000=GE/GT, 6000=LT/LE */
            if (esz == 8u)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
        } else if (!bit15 && bit14 && !bit13) { /* wide signed GE/GT */
            if (esz == 8u)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            is_wide = true;
        } else if (bit15 && bit14) { /* wide unsigned HS/HI/LO/LS */
            if (esz == 8u)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            is_wide = true;
        }
        if (*ok) {
            if (!e) {
                h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
                h->effects.write_state |= C64_H_NZCV;
                return C64_EXIT_BLOCK;
            }
            c64_vector128 vn = c->v[rn], vm = c->v[rm];
            uint16_t p_g = e->sve_p[pg], res = 0;
            unsigned op3 = (w >> 13) & 7u;
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p_g, i, esz))
                    continue;
                uint64_t a = z_lane(vn, i, esz);
                uint64_t b = is_wide ? z_lane(vm, (i * esz) / 8u, 8u) : z_lane(vm, i, esz);
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                int64_t sb = is_wide ? (int64_t)b : (int64_t)c64_sign_extend(b, bits);
                bool cmp = false;
                if (!is_wide) {
                    if (op3 == 0u)
                        cmp = o2 ? (a > b) : (a >= b);
                    else if (op3 == 4u)
                        cmp = o2 ? (sa > sb) : (sa >= sb);
                    else
                        cmp = o2 ? (a != b) : (a == b);
                } else {
                    if (op3 == 1u)
                        cmp = o2 ? (sa != sb) : (sa == sb);
                    else if (op3 == 2u)
                        cmp = o2 ? (sa > sb) : (sa >= sb);
                    else if (op3 == 3u)
                        cmp = o2 ? (sa <= sb) : (sa < sb);
                    else if (op3 == 6u)
                        cmp = o2 ? (a > b) : (a >= b);
                    else
                        cmp = o2 ? (a <= b) : (a < b);
                }
                p_set(&res, i, esz, cmp);
            }
            e->sve_p[rd & 15u] = res;
            sve_pred_test(c, p_g, res, esz);
            return C64_EXIT_BLOCK;
        }
    }

    /* 11. Integer vector compares with immediate: signed (0x25000000/2000/8000), unsigned (0x2420c000/e000) */
    if ((w & 0xff204000u) == 0x25000000u && (((w >> 13) & 7u) == 0u || ((w >> 13) & 7u) == 1u ||
                                             ((w >> 13) & 7u) == 4u)) {
        unsigned op3 = (w >> 13) & 7u;
        bool o2 = (w & (1u << 4)) != 0;
        int64_t imm = (int64_t)c64_sign_extend((w >> 16) & 31u, 5u);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p_g = e->sve_p[pg], res = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p_g, i, esz))
                continue;
            int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
            bool cmp = false;
            if (op3 == 0u)
                cmp = o2 ? (sa > imm) : (sa >= imm);
            else if (op3 == 1u)
                cmp = o2 ? (sa <= imm) : (sa < imm);
            else
                cmp = o2 ? (sa != imm) : (sa == imm);
            p_set(&res, i, esz, cmp);
        }
        e->sve_p[rd & 15u] = res;
        sve_pred_test(c, p_g, res, esz);
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff20c000u) == 0x2420c000u) { /* CMPHS/HI/LO/LS with uimm7 */
        bool is_lo = (w & (1u << 13)) != 0;
        bool o2 = (w & (1u << 4)) != 0;
        uint64_t imm = (w >> 14) & 127u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p_g = e->sve_p[pg], res = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p_g, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz);
            bool cmp = is_lo ? (o2 ? (a <= imm) : (a < imm)) : (o2 ? (a > imm) : (a >= imm));
            p_set(&res, i, esz, cmp);
        }
        e->sve_p[rd & 15u] = res;
        sve_pred_test(c, p_g, res, esz);
        return C64_EXIT_BLOCK;
    }

    return C64_EXIT_UNSUPPORTED;
}

static c64_exit_kind sve_dispatch_sve2(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
    c64_guest_context *c = e ? &e->context : NULL;
    unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    unsigned pg = (w >> 10) & 7u;
    unsigned sz_bits = (w >> 22) & 3u;
    unsigned esz = 1u << sz_bits;
    unsigned bits = esz * 8u;
    unsigned count = 16u / esz;

    /* 1. SDOT / UDOT / USDOT (unindexed & indexed) */
    if ((w & 0xffa0f800u) == 0x44800000u || (w & 0xffe0fc00u) == 0x44807800u) {
        /* 0x44800000=SDOT(.S/.D), 0x44800400=UDOT(.S/.D), 0x44807800=USDOT(.S) */
        bool is_us = (w & 0x00007800u) == 0x00007800u;
        bool is_u = !is_us && ((w & (1u << 10)) != 0);
        unsigned dsz = (w & (1u << 22)) ? 8u : 4u;
        unsigned ssz = dsz / 4u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        unsigned dcnt = 16u / dsz;
        for (unsigned i = 0; i < dcnt; ++i) {
            uint64_t sum = z_lane(vd, i, dsz);
            for (unsigned k = 0; k < 4u; ++k) {
                uint64_t a = z_lane(vn, 4u * i + k, ssz);
                uint64_t b = z_lane(vm, 4u * i + k, ssz);
                int64_t va = (is_u || is_us) ? (int64_t)a : (int64_t)c64_sign_extend(a, ssz * 8u);
                int64_t vb = is_u ? (int64_t)b : (int64_t)c64_sign_extend(b, ssz * 8u);
                sum += (uint64_t)(va * vb);
            }
            z_put(&res, i, dsz, sum);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffa0e000u) == 0x44a00000u) { /* Indexed SDOT/UDOT/USDOT/SUDOT */
        unsigned op = (w >> 10) & 7u;
        /* 0:SDOT, 1:UDOT, 6:USDOT, 7:SUDOT */
        if (op != 0u && op != 1u && op != 6u && op != 7u)
            return C64_EXIT_UNSUPPORTED;
        bool is_d = (w & (1u << 22)) != 0;
        if (is_d && op >= 6u)
            return C64_EXIT_UNSUPPORTED;
        unsigned dsz = is_d ? 8u : 4u;
        unsigned ssz = dsz / 4u;
        unsigned zm_reg = is_d ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
        unsigned idx = is_d ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
        unsigned dcnt = 16u / dsz;
        for (unsigned i = 0; i < dcnt; ++i) {
            uint64_t sum = z_lane(vd, i, dsz);
            for (unsigned k = 0; k < 4u; ++k) {
                uint64_t a = z_lane(vn, 4u * i + k, ssz);
                uint64_t b = z_lane(vm, 4u * idx + k, ssz);
                bool a_u = (op == 1u || op == 6u);
                bool b_u = (op == 1u || op == 7u);
                int64_t va = a_u ? (int64_t)a : (int64_t)c64_sign_extend(a, ssz * 8u);
                int64_t vb = b_u ? (int64_t)b : (int64_t)c64_sign_extend(b, ssz * 8u);
                sum += (uint64_t)(va * vb);
            }
            z_put(&res, i, dsz, sum);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 2. SMMLA / UMMLA / USMMLA (0x45009800, 0x45c09800, 0x45809800) */
    if ((w & 0xff20fc00u) == 0x45009800u && sz_bits != 1u) {
        bool a_uns = (sz_bits == 2u || sz_bits == 3u);
        bool b_uns = (sz_bits == 3u);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned r = 0; r < 2u; ++r) {
            for (unsigned k = 0; k < 2u; ++k) {
                uint32_t sum = (uint32_t)z_lane(vd, 2u * r + k, 4u);
                for (unsigned j = 0; j < 8u; ++j) {
                    uint8_t ba = (uint8_t)z_lane(vn, 8u * r + j, 1u);
                    uint8_t bb = (uint8_t)z_lane(vm, 8u * k + j, 1u);
                    int32_t va = a_uns ? (int32_t)ba : (int32_t)(int8_t)ba;
                    int32_t vb = b_uns ? (int32_t)bb : (int32_t)(int8_t)bb;
                    sum += (uint32_t)(va * vb);
                }
                z_put(&res, 2u * r + k, 4u, sum);
            }
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 3. SABA / UABA (0x4500f800) */
    if ((w & 0xff20f800u) == 0x4500f800u) {
        bool uns = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), diff;
            if (uns)
                diff = a > b ? a - b : b - a;
            else {
                int64_t sa = (int64_t)c64_sign_extend(a, bits);
                int64_t sb = (int64_t)c64_sign_extend(b, bits);
                diff = (uint64_t)(sa > sb ? sa - sb : sb - sa);
            }
            z_put(&res, i, esz, z_lane(vd, i, esz) + diff);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 4. SVE2 widening long/wide/mul/pmull (0x45000000..0x45007c00) & MLA/MLS long (0x44004000..5c00) */
    if ((w & 0xff208000u) == 0x45000000u && ((w >> 12) & 7u) <= 7u) {
        unsigned op3 = (w >> 12) & 7u;
        unsigned sub = (w >> 10) & 3u; /* bit11=uns, bit10=top */
        bool uns = (sub & 2u) != 0;
        bool top = (sub & 1u) != 0;
        if (op3 == 0u || op3 == 1u || op3 == 4u || op3 == 5u || op3 == 7u ||
            (op3 == 6u && uns)) {
            if (esz == 1u)
                return C64_EXIT_UNSUPPORTED;
            if (op3 == 6u && esz == 4u)
                return C64_EXIT_UNSUPPORTED; /* PMULLB/T only H/D/Q */
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            unsigned ssz = esz / 2u;
            c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
            for (unsigned i = 0; i < count; ++i) {
                uint64_t b_raw = z_lane(vm, 2u * i + (top ? 1u : 0u), ssz);
                uint64_t b = uns ? b_raw : c64_sign_extend(b_raw, ssz * 8u);
                uint64_t a;
                if (op3 == 4u || op3 == 5u) {
                    a = z_lane(vn, i, esz);
                } else {
                    uint64_t a_raw = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
                    a = uns ? a_raw : c64_sign_extend(a_raw, ssz * 8u);
                }
                uint64_t r = 0;
                if (op3 == 0u || op3 == 4u)
                    r = a + b;
                else if (op3 == 1u || op3 == 5u)
                    r = a - b;
                else if (op3 == 7u)
                    r = a * b;
                else
                    r = sve_poly_mul(z_lane(vn, 2u * i + (top ? 1u : 0u), ssz), b_raw, ssz * 8u);
                z_put(&res, i, esz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
    }
    if ((w & 0xff20e000u) == 0x44004000u) { /* SMLALB/T, UMLALB/T, SMLSLB/T, UMLSLB/T */
        if (esz == 1u)
            return C64_EXIT_UNSUPPORTED;
        bool is_sub = (w & (1u << 12)) != 0;
        bool uns = (w & (1u << 11)) != 0;
        bool top = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned ssz = esz / 2u;
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, 2u * i + (top ? 1u : 0u), ssz);
            uint64_t b = z_lane(vm, 2u * i + (top ? 1u : 0u), ssz);
            if (!uns) {
                a = c64_sign_extend(a, ssz * 8u);
                b = c64_sign_extend(b, ssz * 8u);
            }
            uint64_t p = a * b;
            uint64_t d = z_lane(vd, i, esz);
            z_put(&res, i, esz, is_sub ? d - p : d + p);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 5. SVE2 predicated halving/saturating (0x44108000) & pairwise (0x4410a000) */
    if ((w & 0xff30e000u) == 0x44108000u) {
        unsigned op = (w >> 16) & 15u;
        if (op == 6u || op == 7u || op >= 12u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t a = z_lane(vd, i, esz), b = z_lane(vn, i, esz), r = 0;
            if (op == 0u || op == 4u) { /* SHADD / SRHADD */
                uint64_t rnd = (op == 4u) ? 1u : 0u;
                if (bits < 64u) {
                    int64_t sum = (int64_t)c64_sign_extend(a, bits) +
                                  (int64_t)c64_sign_extend(b, bits) + (int64_t)rnd;
                    r = sum >= 0 ? ((uint64_t)sum >> 1) : ~((~(uint64_t)sum) >> 1);
                } else {
                    int64_t sa = (int64_t)a, sb = (int64_t)b;
                    int64_t half = (sa >> 1) + (sb >> 1) + ((sa & 1) && (sb & 1) ? 1 : 0);
                    if (rnd && ((sa ^ sb) & 1))
                        half += 1;
                    r = (uint64_t)half;
                }
            } else if (op == 1u || op == 5u) { /* UHADD / URHADD */
                uint64_t rnd = (op == 5u) ? 1u : 0u;
                r = (a >> 1) + (b >> 1) + (((a & 1u) + (b & 1u) + rnd) >> 1);
            } else if (op == 2u) { /* SHSUB */
                if (bits < 64u) {
                    int64_t d = (int64_t)c64_sign_extend(a, bits) -
                                (int64_t)c64_sign_extend(b, bits);
                    r = d >= 0 ? ((uint64_t)d >> 1) : ~((~(uint64_t)d) >> 1);
                } else {
                    int64_t sa = (int64_t)a, sb = (int64_t)b;
                    int64_t half = (sa >> 1) - (sb >> 1) - ((!(sa & 1) && (sb & 1)) ? 1 : 0);
                    r = (uint64_t)half;
                }
            } else if (op == 3u) { /* UHSUB */
                r = (a >> 1) - (b >> 1) - ((!(a & 1u) && (b & 1u)) ? 1u : 0u);
            } else if (op == 8u) {
                r = sve_sqadd(a, b, bits);
            } else if (op == 9u) {
                r = sve_uqadd(a, b, bits);
            } else if (op == 10u) {
                r = sve_sqsub(a, b, bits);
            } else {
                r = sve_uqsub(a, b);
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff38e000u) == 0x4410a000u) { /* ADDP/SMAXP/UMAXP/SMINP/UMINP */
        unsigned op = (w >> 16) & 7u;
        if (op != 1u && !(op >= 4u && op <= 7u))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            unsigned half = count / 2u;
            c64_vector128 src = i < half ? vd : vn;
            unsigned pair = 2u * (i % half);
            uint64_t a = z_lane(src, pair, esz), b = z_lane(src, pair + 1u, esz), r = 0;
            int64_t sa = (int64_t)c64_sign_extend(a, bits);
            int64_t sb = (int64_t)c64_sign_extend(b, bits);
            if (op == 1u)
                r = a + b;
            else if (op == 4u)
                r = sa > sb ? a : b;
            else if (op == 5u)
                r = a > b ? a : b;
            else if (op == 6u)
                r = sa < sb ? a : b;
            else
                r = a < b ? a : b;
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 6. SVE2 SQXTNB/T, UQXTNB/T (0x45204000) & SHRNB/T, RSHRNB/T (0x45201000) */
    if ((w & 0xff27f000u) == 0x45204000u) {
        unsigned tsz = ((w >> 21) & 4u) | ((w >> 19) & 3u);
        unsigned dsz = tsz == 1u ? 1u : tsz == 2u ? 2u : tsz == 4u ? 4u : 0u;
        if (!dsz)
            return C64_EXIT_UNSUPPORTED;
        bool uns = (w & (1u << 11)) != 0;
        bool top = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned ssz = dsz * 2u, scnt = 16u / ssz;
        c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
        for (unsigned i = 0; i < scnt; ++i) {
            uint64_t a = z_lane(vn, i, ssz), r;
            if (uns) {
                uint64_t umax = c64_low_mask(dsz * 8u);
                r = a > umax ? umax : a;
            } else {
                int64_t sa = (int64_t)c64_sign_extend(a, ssz * 8u);
                r = sve_sat_signed(sa, dsz * 8u);
            }
            z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff20f000u) == 0x45201000u) { /* SHRNB/T, RSHRNB/T */
        unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
        unsigned dsz = 0, sh = 0;
        if (!sve_decode_tszh_imm(tsz_imm, &dsz, &sh, false) || dsz == 8u)
            return C64_EXIT_UNSUPPORTED;
        bool round = (w & (1u << 11)) != 0;
        bool top = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | (top ? vec_bit(rd) : 0u);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned ssz = dsz * 2u, scnt = 16u / ssz;
        c64_vector128 vn = c->v[rn], res = top ? c->v[rd] : (c64_vector128){0};
        for (unsigned i = 0; i < scnt; ++i) {
            uint64_t a = z_lane(vn, i, ssz);
            uint64_t r = (a >> sh) + (round && sh > 0u ? ((a >> (sh - 1u)) & 1u) : 0u);
            z_put(&res, 2u * i + (top ? 1u : 0u), dsz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 7. SVE2 SSRA/USRA/SRI/SLI (0x4500e000..f400) */
    if ((w & 0xff00e800u) == 0x4500e000u) {
        bool is_si = (w & (1u << 12)) != 0;
        bool op2 = (w & (1u << 10)) != 0;
        bool is_left = is_si && op2;
        unsigned tsz_imm = (((w >> 22) & 3u) << 5) | ((w >> 16) & 31u);
        unsigned ssz = 0, sh = 0;
        if (!sve_decode_tszh_imm(tsz_imm, &ssz, &sh, is_left))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        unsigned sbits = ssz * 8u, scnt = 16u / ssz;
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < scnt; ++i) {
            uint64_t d = z_lane(vd, i, ssz), a = z_lane(vn, i, ssz), r = 0;
            if (!is_si) { /* SSRA / USRA */
                uint64_t shifted;
                if (op2)
                    shifted = sh >= sbits ? 0u : (a >> sh);
                else {
                    int64_t sa = (int64_t)c64_sign_extend(a, sbits);
                    shifted = sh >= sbits ? (sa < 0 ? UINT64_MAX : 0u)
                                          : (sa >= 0 ? ((uint64_t)sa >> sh) : ~((~(uint64_t)sa) >> sh));
                }
                r = d + shifted;
            } else if (is_left) { /* SLI */
                uint64_t mask = sh >= sbits ? 0u : (c64_low_mask(sbits) << sh);
                r = (d & ~mask) | ((a << sh) & mask);
            } else { /* SRI */
                uint64_t mask = sh >= sbits ? 0u : c64_low_mask(sbits - sh);
                r = (d & ~mask) | ((a >> sh) & mask);
            }
            z_put(&res, i, ssz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 8. SVE2 SQRDMLAH / SQRDMLSH (0x44007000) */
    if ((w & 0xff20f800u) == 0x44007000u) {
        bool sub = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            int64_t sa = (int64_t)c64_sign_extend(z_lane(vn, i, esz), bits);
            int64_t sb = (int64_t)c64_sign_extend(z_lane(vm, i, esz), bits);
            int64_t sd = (int64_t)c64_sign_extend(z_lane(vd, i, esz), bits);
            uint64_t r = 0;
            if (bits < 64u) {
                int64_t q = sub ? -(sa * sb) : (sa * sb);
                int64_t t = q + (INT64_C(1) << (bits - 2u));
                int64_t addend = t >= 0 ? (int64_t)((uint64_t)t >> (bits - 1u))
                                        : (int64_t)~((~(uint64_t)t) >> (bits - 1u));
                r = sve_sat_signed(sd + addend, bits);
            } else {
                uint64_t lo = (uint64_t)sa * (uint64_t)sb;
                uint64_t hi = sve_mulh((uint64_t)sa, (uint64_t)sb, 64u, false);
                if (sub) {
                    lo = ~lo + 1u;
                    hi = ~hi + (lo == 0u ? 1u : 0u);
                }
                uint64_t lo2 = lo + (UINT64_C(1) << 62);
                uint64_t hi2 = hi + (lo2 < lo ? 1u : 0u);
                int64_t addend = (int64_t)((hi2 << 1) | (lo2 >> 63));
                int64_t sum;
                if (__builtin_add_overflow(sd, addend, &sum))
                    r = addend > 0 ? INT64_MAX : (UINT64_C(1) << 63);
                else
                    r = (uint64_t)sum;
            }
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 9. SVE2 ADCLB/T, SBCLB/T (0x4500d000) */
    if ((w & 0xff20f800u) == 0x4500d000u && (sz_bits == 0u || sz_bits == 2u)) {
        bool is_sub = (sz_bits == 2u);
        bool top = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < 2u; ++i) {
            uint64_t carry = z_lane(vd, 2u * i, 4u) & 1u;
            uint64_t a = z_lane(vn, 2u * i + (top ? 1u : 0u), 4u);
            uint64_t b = z_lane(vm, 2u * i + (top ? 1u : 0u), 4u);
            if (is_sub)
                b = (~b) & 0xffffffffu;
            uint64_t sum = a + b + carry;
            z_put(&res, i, 8u, sum);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 10. SVE2 MATCH / NMATCH (0x45208000) */
    if ((w & 0xff20e000u) == 0x45208000u && (esz == 1u || esz == 2u)) {
        bool neg = (w & (1u << 4)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_state |= C64_H_NZCV;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm];
        uint16_t p_g = e->sve_p[pg], res = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p_g, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz);
            bool found = false;
            for (unsigned j = 0; j < count; ++j) {
                if (z_lane(vm, j, esz) == a) {
                    found = true;
                    break;
                }
            }
            p_set(&res, i, esz, neg ? !found : found);
        }
        e->sve_p[rd & 15u] = res;
        sve_pred_test(c, p_g, res, esz);
        return C64_EXIT_BLOCK;
    }

    /* 11. SVE2 HISTCNT (0x4520c000) & HISTSEG (0x4520a000) */
    if ((w & 0xff20e000u) == 0x4520c000u && esz >= 4u) {
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        uint16_t p_g = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p_g, i, esz))
                continue;
            uint64_t a = z_lane(vn, i, esz);
            uint64_t cnt = 0;
            for (unsigned j = 0; j <= i; ++j)
                if (p_active(p_g, j, esz) && z_lane(vm, j, esz) == a)
                    ++cnt;
            z_put(&res, i, esz, cnt);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffe0fc00u) == 0x4520a000u) { /* HISTSEG */
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < 16u; ++i) {
            uint64_t a = z_lane(vn, i, 1u), cnt = 0;
            for (unsigned j = 0; j < 16u; ++j)
                if (z_lane(vm, j, 1u) == a)
                    ++cnt;
            z_put(&res, i, 1u, cnt);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 12. SVE2 EORTB / EORBT (0x45009000) */
    if ((w & 0xff20f800u) == 0x45009000u && esz >= 2u) {
        bool is_tb = (w & (1u << 10)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, i, esz);
            uint64_t b = z_lane(vm, i, esz);
            uint64_t v = is_tb ? (a ^ (b >> (bits / 2u))) : (a ^ (b << (bits / 2u)));
            z_put(&res, i, esz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    return C64_EXIT_UNSUPPORTED;
}

static uint64_t sve_fp_bin(c64_guest_context *c, unsigned op, unsigned esz, uint64_t a,
                           uint64_t b) {
    uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
    switch (op) {
    case 0: return c64_fp_arithmetic(c, C64_H_FADD, esz, a, b, 0);
    case 1: return c64_fp_arithmetic(c, C64_H_FSUB, esz, a, b, 0);
    case 2: return c64_fp_arithmetic(c, C64_H_FMUL, esz, a, b, 0);
    case 3: return c64_fp_arithmetic(c, C64_H_FSUB, esz, b, a, 0);
    case 4: return c64_fp_arithmetic(c, C64_H_FMAXNM, esz, a, b, 0);
    case 5: return c64_fp_arithmetic(c, C64_H_FMINNM, esz, a, b, 0);
    case 6: return c64_fp_arithmetic(c, C64_H_FMAX, esz, a, b, 0);
    case 7: return c64_fp_arithmetic(c, C64_H_FMIN, esz, a, b, 0);
    case 8: return c64_fp_arithmetic(c, C64_H_FSUB, esz, a, b, 0) & ~sign;
    case 10: { /* FMULX */
        uint64_t p = c64_fp_arithmetic(c, C64_H_FMUL, esz, a, b, 0);
        if (esz == 4u) {
            float fa, fb;
            uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
            memcpy(&fa, &ua, 4);
            memcpy(&fb, &ub, 4);
            if ((fa == 0.0f && isinf(fb)) || (isinf(fa) && fb == 0.0f))
                return ((a ^ b) & sign) | 0x40000000u; /* ±2.0f */
        } else if (esz == 8u) {
            double da, db;
            memcpy(&da, &a, 8);
            memcpy(&db, &b, 8);
            if ((da == 0.0 && isinf(db)) || (isinf(da) && db == 0.0))
                return ((a ^ b) & sign) | UINT64_C(0x4000000000000000);
        }
        return p;
    }
    case 12: return c64_fp_arithmetic(c, C64_H_FDIV, esz, b, a, 0);
    case 13: return c64_fp_arithmetic(c, C64_H_FDIV, esz, a, b, 0);
    default: return 0;
    }
}

static c64_exit_kind sve_dispatch_fp(c64_engine *e, c64_helper *h, uint32_t w, bool *ok) {
    c64_guest_context *c = e ? &e->context : NULL;
    unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    unsigned pg = (w >> 10) & 7u;
    unsigned sz_bits = (w >> 22) & 3u;
    unsigned esz = 1u << sz_bits;
    unsigned count = 16u / esz;

    /* 1. SVE BF16: BFDOT, BFDOT_ELEM, BFMMLA, BFMLALB/T, BFCVT, BFCVTNT */
    if ((w & 0xffe0fc00u) == 0x64608000u) { /* BFDOT vec */
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < 4u; ++i) {
            uint16_t a[2] = {(uint16_t)z_lane(vn, 2u * i, 2u),
                             (uint16_t)z_lane(vn, 2u * i + 1u, 2u)};
            uint16_t b[2] = {(uint16_t)z_lane(vm, 2u * i, 2u),
                             (uint16_t)z_lane(vm, 2u * i + 1u, 2u)};
            z_put(&res, i, 4u, c64_bf16_dot((uint32_t)z_lane(vd, i, 4u), a, b, 2u));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffe0fc00u) == 0x64604000u) { /* BFDOT elem */
        unsigned zm_reg = (w >> 16) & 7u;
        unsigned idx = (w >> 19) & 3u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(zm_reg);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
        uint16_t b[2] = {(uint16_t)z_lane(vm, 2u * idx, 2u),
                         (uint16_t)z_lane(vm, 2u * idx + 1u, 2u)};
        for (unsigned i = 0; i < 4u; ++i) {
            uint16_t a[2] = {(uint16_t)z_lane(vn, 2u * i, 2u),
                             (uint16_t)z_lane(vn, 2u * i + 1u, 2u)};
            z_put(&res, i, 4u, c64_bf16_dot((uint32_t)z_lane(vd, i, 4u), a, b, 2u));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffe0fc00u) == 0x6460e400u) { /* BFMMLA */
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned r = 0; r < 2u; ++r) {
            for (unsigned k = 0; k < 2u; ++k) {
                uint16_t a[4], b[4];
                for (unsigned j = 0; j < 4u; ++j) {
                    a[j] = (uint16_t)z_lane(vn, 4u * r + j, 2u);
                    b[j] = (uint16_t)z_lane(vm, 4u * k + j, 2u);
                }
                z_put(&res, 2u * r + k, 4u,
                      c64_bf16_dot((uint32_t)z_lane(vd, 2u * r + k, 4u), a, b, 4u));
            }
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xffe0f800u) == 0x64e08000u) { /* BFMLALB / BFMLALT */
        unsigned top = (w >> 10) & 1u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < 4u; ++i)
            z_put(&res, i, 4u,
                  c64_bf16_mla((uint32_t)z_lane(vd, i, 4u),
                               (uint16_t)z_lane(vn, 2u * i + top, 2u),
                               (uint16_t)z_lane(vm, 2u * i + top, 2u)));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xfeffe000u) == 0x648aa000u) { /* BFCVT (0x658aa000) / BFCVTNT (0x648aa000) */
        bool top = (w & (1u << 24)) == 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < 4u; ++i) {
            if (!p_active(p, i, 4u))
                continue;
            uint16_t bf = c64_bf16_convert(c, (uint32_t)z_lane(vn, i, 4u));
            if (top)
                z_put(&res, 2u * i + 1u, 2u, bf);
            else
                z_put(&res, i, 4u, bf);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* Require S or D (or H for convert) for remaining FP ops */
    bool is_f32_f64 = (esz == 4u || esz == 8u);

    /* 2. Unpredicated FP binary: FADD/FSUB/FMUL/FRECPS/FRSQRTS (0x65000000) */
    if ((w & 0xff20e000u) == 0x65000000u && is_f32_f64) {
        unsigned op = (w >> 10) & 7u;
        if (op != 0u && op != 1u && op != 2u && op != 6u && op != 7u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], vm = c->v[rm], res = {0};
        for (unsigned i = 0; i < count; ++i) {
            uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz), r;
            if (op <= 2u)
                r = sve_fp_bin(c, op, esz, a, b);
            else
                r = c64_fp_recip_step(c, esz, a, b, op == 7u);
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 3. Predicated FP binary reg (0x65008000) & imm (0x65188000) */
    if ((w & 0xff30e000u) == 0x65008000u && is_f32_f64) {
        unsigned op = (w >> 16) & 15u;
        if (op == 9u || op == 11u || op >= 14u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, i, esz, sve_fp_bin(c, op, esz, z_lane(vd, i, esz), z_lane(vn, i, esz)));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff38e3c0u) == 0x65188000u && is_f32_f64) {
        unsigned op = (w >> 16) & 7u;
        unsigned i1 = (w >> 5) & 1u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        unsigned which = (op == 2u) ? (i1 ? 3u : 1u)
                       : (op < 4u)  ? (i1 ? 2u : 1u)
                                    : (i1 ? 2u : 0u);
        uint64_t imm = sve_fp_const(esz, which);
        c64_vector128 vd = c->v[rd], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                z_put(&res, i, esz, sve_fp_bin(c, op, esz, z_lane(vd, i, esz), imm));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 4. Predicated FP FMA: FMLA/FMLS/FNMLA/FNMLS/FMAD/FMSB/FNMAD/FNMSB (0x65200000) */
    if ((w & 0xff200000u) == 0x65200000u && is_f32_f64) {
        unsigned op3 = (w >> 13) & 7u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        static const c64_helper_id fma_ops[4] = {C64_H_FMADD, C64_H_FMSUB, C64_H_FNMSUB,
                                                 C64_H_FNMADD};
        bool is_mad = (op3 >= 4u);
        c64_helper_id fop = fma_ops[op3 & 3u];
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
        uint16_t p = e->sve_p[pg];
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            uint64_t d = z_lane(vd, i, esz), n = z_lane(vn, i, esz), m = z_lane(vm, i, esz);
            uint64_t r = is_mad ? c64_fp_arithmetic(c, fop, esz, d, n, m)
                                : c64_fp_arithmetic(c, fop, esz, n, m, d);
            z_put(&res, i, esz, r);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 5. Indexed FMUL/FMLA/FMLS (0x64200000 / 0x64202000) */
    if (((w & 0xff20f800u) == 0x64200000u || (w & 0xff20fc00u) == 0x64202000u) && is_f32_f64) {
        bool is_mul = (w & (1u << 13)) != 0;
        bool is_sub = !is_mul && ((w & (1u << 10)) != 0);
        unsigned zm_reg = esz == 8u ? ((w >> 16) & 15u) : ((w >> 16) & 7u);
        unsigned idx = esz == 8u ? ((w >> 20) & 1u) : ((w >> 19) & 3u);
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | vec_bit(zm_reg) | (is_mul ? 0u : vec_bit(rd));
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[zm_reg], res = {0};
        uint64_t elem = z_lane(vm, idx, esz);
        c64_helper_id fop = is_mul ? C64_H_FMUL : (is_sub ? C64_H_FMSUB : C64_H_FMADD);
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, c64_fp_arithmetic(c, fop, esz, z_lane(vn, i, esz), elem,
                                                  z_lane(vd, i, esz)));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 6. FP unary: FRINT*, FSQRT, FCVT, SCVTF, UCVTF, FCVTZS, FCVTZU (0x6500a000) */
    if ((w & 0xff20e000u) == 0x6500a000u) {
        unsigned op = (w >> 16) & 31u;
        if ((op <= 7u && op != 5u) || op == 13u) { /* FRINT* / FSQRT */
            if (!is_f32_f64)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
                h->effects.write_vec |= vec_bit(rd);
                h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
                h->effects.write_state |= C64_H_FPSR;
                return C64_EXIT_BLOCK;
            }
            static const c64_helper_id rmodes[8] = {
                C64_H_FRINTN, C64_H_FRINTP, C64_H_FRINTM, C64_H_FRINTZ,
                C64_H_FRINTA, C64_H_FRINTN, C64_H_FRINTX, C64_H_FRINTI,
            };
            c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
            uint16_t p = e->sve_p[pg];
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                uint64_t a = z_lane(vn, i, esz);
                uint64_t r = op == 13u ? c64_fp_arithmetic(c, C64_H_FSQRT, esz, a, 0, 0)
                                       : c64_fp_round(c, rmodes[op], esz, a);
                z_put(&res, i, esz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
        if (op == 8u || op == 9u || op == 10u || op == 11u) { /* FCVT */
            unsigned ssz = 0, dsz = 0, csz = esz;
            if (sz_bits == 2u && op == 8u) {
                ssz = 4u;
                dsz = 2u;
            } else if (sz_bits == 2u && op == 9u) {
                ssz = 2u;
                dsz = 4u;
            } else if (sz_bits == 3u && op == 8u) {
                ssz = 8u;
                dsz = 2u;
            } else if (sz_bits == 3u && op == 9u) {
                ssz = 2u;
                dsz = 8u;
            } else if (sz_bits == 3u && op == 10u) {
                ssz = 8u;
                dsz = 4u;
            } else if (sz_bits == 3u && op == 11u) {
                ssz = 4u;
                dsz = 8u;
            } else
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
                h->effects.write_vec |= vec_bit(rd);
                h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
                h->effects.write_state |= C64_H_FPSR;
                return C64_EXIT_BLOCK;
            }
            c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
            uint16_t p = e->sve_p[pg];
            unsigned ccnt = 16u / csz;
            for (unsigned i = 0; i < ccnt; ++i) {
                if (!p_active(p, i, csz))
                    continue;
                uint64_t a = z_lane(vn, i, csz) & c64_low_mask(ssz * 8u);
                uint64_t r = c64_fp_precision(c, ssz, dsz, a);
                z_put(&res, i, csz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
        if (op >= 16u && op <= 31u) { /* SCVTF / UCVTF / FCVTZS / FCVTZU */
            bool to_int = (op >= 24u);
            bool uns = (op & 1u) != 0;
            unsigned sub = (op >> 1) & 3u;
            unsigned isz = 0, fsz = 0, csz = esz;
            if (sz_bits == 2u && sub == 2u) {
                isz = 4u;
                fsz = 4u;
            } else if (sz_bits == 3u && sub == 3u) {
                isz = 8u;
                fsz = 8u;
            } else if (sz_bits == 3u && sub == 0u) {
                isz = 4u;
                fsz = 8u;
            } else if (sz_bits == 3u && sub == 2u) {
                isz = 8u;
                fsz = 4u;
            } else
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
                h->effects.write_vec |= vec_bit(rd);
                h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
                h->effects.write_state |= C64_H_FPSR;
                return C64_EXIT_BLOCK;
            }
            c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
            uint16_t p = e->sve_p[pg];
            unsigned ccnt = 16u / csz;
            for (unsigned i = 0; i < ccnt; ++i) {
                if (!p_active(p, i, csz))
                    continue;
                uint64_t a = z_lane(vn, i, csz);
                uint64_t r = c64_fp_int_convert(c, fsz, isz, to_int, uns,
                                                a & c64_low_mask((to_int ? fsz : isz) * 8u));
                z_put(&res, i, csz, r);
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
    }

    /* 7. FRECPE / FRSQRTE unpredicated (0x650e3000 / 0x650f3000) */
    if ((w & 0xff3efc00u) == 0x650e3000u && is_f32_f64) {
        bool is_sqrt = (w & (1u << 16)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn], res = {0};
        for (unsigned i = 0; i < count; ++i)
            z_put(&res, i, esz, c64_fp_recip(c, esz, z_lane(vn, i, esz), is_sqrt));
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 8. FP compares: reg-reg (0x65004000/6000/c000/e000) & reg-zero (0x65102000) */
    if ((w & 0xff204000u) == 0x65004000u && is_f32_f64) {
        unsigned op3 = (w >> 13) & 7u;
        bool o2 = (w & (1u << 4)) != 0;
        if (op3 == 2u || op3 == 3u || op3 == 6u || (op3 == 7u && o2)) {
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rn) | vec_bit(rm);
                h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
                h->effects.write_state |= C64_H_FPSR;
                return C64_EXIT_BLOCK;
            }
            c64_vector128 vn = c->v[rn], vm = c->v[rm];
            uint16_t p_g = e->sve_p[pg], res = 0;
            uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p_g, i, esz))
                    continue;
                uint64_t a = z_lane(vn, i, esz), b = z_lane(vm, i, esz);
                if (op3 == 6u && o2) {
                    a &= ~sign;
                    b &= ~sign;
                }
                if (op3 == 7u) {
                    a &= ~sign;
                    b &= ~sign;
                }
                uint32_t fl = c64_fp_compare(c, esz, a, b, op3 == 2u || op3 == 7u || (op3 == 6u && o2));
                bool eq = (fl & (1u << 30)) != 0;
                bool lt = (fl & (1u << 31)) != 0;
                bool uo = (fl & (1u << 28)) != 0;
                bool gt = !eq && !lt && !uo;
                bool cmp = false;
                if (op3 == 2u)
                    cmp = o2 ? gt : (gt || eq);
                else if (op3 == 3u)
                    cmp = o2 ? !eq : eq;
                else if (op3 == 6u)
                    cmp = o2 ? (gt || eq) : uo;
                else
                    cmp = gt;
                p_set(&res, i, esz, cmp);
            }
            e->sve_p[rd & 15u] = res;
            return C64_EXIT_BLOCK;
        }
    }
    if ((w & 0xff3ce000u) == 0x65102000u && is_f32_f64) { /* FCMP with #0.0 */
        unsigned op = ((w >> 15) & 6u) | ((w >> 4) & 1u);
        if (op == 5u || op == 7u)
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p_g = e->sve_p[pg], res = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p_g, i, esz))
                continue;
            uint32_t fl = c64_fp_compare(c, esz, z_lane(vn, i, esz), 0u, op < 4u);
            bool eq = (fl & (1u << 30)) != 0;
            bool lt = (fl & (1u << 31)) != 0;
            bool uo = (fl & (1u << 28)) != 0;
            bool gt = !eq && !lt && !uo;
            bool cmp = op == 0u ? (gt || eq)
                     : op == 1u ? gt
                     : op == 2u ? lt
                     : op == 3u ? (lt || eq)
                     : op == 4u ? eq
                                : !eq;
            p_set(&res, i, esz, cmp);
        }
        e->sve_p[rd & 15u] = res;
        return C64_EXIT_BLOCK;
    }

    /* 9. FP reductions: FADDV/FADDA/FMAXV/FMINV/FMAXNMV/FMINNMV (0x65002000) */
    if ((w & 0xff20e000u) == 0x65002000u && is_f32_f64) {
        unsigned op = (w >> 16) & 31u;
        if (op != 0u && op != 24u && !(op >= 4u && op <= 7u))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rn) | (op == 24u ? vec_bit(rd) : 0u);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vn = c->v[rn];
        uint16_t p_g = e->sve_p[pg];
        uint64_t acc = 0;
        if (op == 24u) {
            acc = z_lane(c->v[rd], 0u, esz);
            for (unsigned i = 0; i < count; ++i)
                if (p_active(p_g, i, esz))
                    acc = c64_fp_arithmetic(c, C64_H_FADD, esz, acc, z_lane(vn, i, esz), 0);
        } else {
            uint64_t elems[4];
            uint64_t ident = op == 0u ? 0u
                           : op == 4u ? (esz == 4u ? 0x7fc00000u : UINT64_C(0x7ff8000000000000))
                           : op == 5u ? (esz == 4u ? 0x7fc00000u : UINT64_C(0x7ff8000000000000))
                           : op == 6u ? (esz == 4u ? 0xff800000u : UINT64_C(0xfff0000000000000))
                                      : (esz == 4u ? 0x7f800000u : UINT64_C(0x7ff0000000000000));
            for (unsigned i = 0; i < count; ++i)
                elems[i] = p_active(p_g, i, esz) ? z_lane(vn, i, esz) : ident;
            c64_helper_id fop = op == 0u ? C64_H_FADD
                              : op == 4u ? C64_H_FMAXNM
                              : op == 5u ? C64_H_FMINNM
                              : op == 6u ? C64_H_FMAX
                                         : C64_H_FMIN;
            /* Tree reduction matching ARMv9 SVE */
            for (unsigned step = count / 2u; step >= 1u; step /= 2u)
                for (unsigned i = 0; i < step; ++i)
                    elems[i] = c64_fp_arithmetic(c, fop, esz, elems[2u * i], elems[2u * i + 1u], 0);
            acc = elems[0];
        }
        c->v[rd] = (c64_vector128){.lo = acc, .hi = 0};
        return C64_EXIT_BLOCK;
    }

    /* 10. SVE2 FP pairwise: FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP (0x64108000) */
    if ((w & 0xff38e000u) == 0x64108000u && is_f32_f64) {
        unsigned op = (w >> 16) & 7u;
        if (op != 0u && !(op >= 4u && op <= 7u))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_helper_id fop = op == 0u ? C64_H_FADD
                          : op == 4u ? C64_H_FMAXNM
                          : op == 5u ? C64_H_FMINNM
                          : op == 6u ? C64_H_FMAX
                                     : C64_H_FMIN;
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        unsigned half = count / 2u;
        for (unsigned i = 0; i < count; ++i) {
            if (!p_active(p, i, esz))
                continue;
            c64_vector128 src = i < half ? vd : vn;
            unsigned pair = 2u * (i % half);
            z_put(&res, i, esz,
                  c64_fp_arithmetic(c, fop, esz, z_lane(src, pair, esz),
                                    z_lane(src, pair + 1u, esz), 0));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 11. SVE FCADD (0x64008000) & FCMLA (0x64000000, bit15=0, bit14=0, bit13=0/1) */
    if ((w & 0xff3ee000u) == 0x64008000u && is_f32_f64) {
        bool rot270 = (w & (1u << 16)) != 0;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], res = vd;
        uint16_t p = e->sve_p[pg];
        uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
        for (unsigned i = 0; i < count; i += 2u) {
            uint64_t a0 = z_lane(vd, i, esz), a1 = z_lane(vd, i + 1u, esz);
            uint64_t b0 = z_lane(vn, i, esz), b1 = z_lane(vn, i + 1u, esz);
            if (p_active(p, i, esz))
                z_put(&res, i, esz,
                      c64_fp_arithmetic(c, C64_H_FADD, esz, a0, rot270 ? b1 : (b1 ^ sign), 0));
            if (p_active(p, i + 1u, esz))
                z_put(&res, i + 1u, esz,
                      c64_fp_arithmetic(c, C64_H_FADD, esz, a1, rot270 ? (b0 ^ sign) : b0, 0));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }
    if ((w & 0xff208000u) == 0x64000000u && is_f32_f64) {
        unsigned rot = (w >> 13) & 3u;
        *ok = true;
        if (!e) {
            h->effects.read_vec |= vec_bit(rd) | vec_bit(rn) | vec_bit(rm);
            h->effects.write_vec |= vec_bit(rd);
            h->effects.read_state |= C64_H_FPCR | C64_H_FPSR;
            h->effects.write_state |= C64_H_FPSR;
            return C64_EXIT_BLOCK;
        }
        c64_vector128 vd = c->v[rd], vn = c->v[rn], vm = c->v[rm], res = vd;
        uint16_t p = e->sve_p[pg];
        uint64_t sign = UINT64_C(1) << (esz * 8u - 1u);
        for (unsigned i = 0; i < count; i += 2u) {
            uint64_t n_re = z_lane(vn, i, esz), n_im = z_lane(vn, i + 1u, esz);
            uint64_t m_re = z_lane(vm, i, esz), m_im = z_lane(vm, i + 1u, esz);
            uint64_t e1 = (rot & 1u) ? n_im : n_re;
            uint64_t e2 = rot == 0u ? m_re
                        : rot == 1u ? (m_im ^ sign)
                        : rot == 2u ? (m_re ^ sign)
                                    : m_im;
            uint64_t e4 = rot == 0u ? m_im
                        : rot == 1u ? m_re
                        : rot == 2u ? (m_im ^ sign)
                                    : (m_re ^ sign);
            if (p_active(p, i, esz))
                z_put(&res, i, esz,
                      c64_fp_arithmetic(c, C64_H_FMADD, esz, e1, e2, z_lane(vd, i, esz)));
            if (p_active(p, i + 1u, esz))
                z_put(&res, i + 1u, esz,
                      c64_fp_arithmetic(c, C64_H_FMADD, esz, e1, e4, z_lane(vd, i + 1u, esz)));
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    return C64_EXIT_UNSUPPORTED;
}

static uint64_t sve_load_elem(const uint8_t *buf, unsigned msz, bool sign_ext) {
    uint64_t v = 0;
    for (unsigned b = 0; b < msz; ++b)
        v |= (uint64_t)buf[b] << (b * 8u);
    if (sign_ext)
        v = c64_sign_extend(v, msz * 8u);
    return v;
}

static void sve_store_elem(uint8_t *buf, uint64_t v, unsigned msz) {
    for (unsigned b = 0; b < msz; ++b)
        buf[b] = (uint8_t)((v >> (b * 8u)) & 0xffu);
}

static c64_exit_kind sve_dispatch_mem(c64_engine *e, c64_helper *h, uint32_t w,
                                      c64_fault *fault, bool *ok) {
    c64_guest_context *c = e ? &e->context : NULL;
    unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
    unsigned pg = (w >> 10) & 7u;
    unsigned top = w >> 29; /* 4=0x84, 5=0xa4, 6=0xc4, 7=0xe4 */

    /* 1. Unpredicated spill/fill: LDR Zt/Pt (0x85804000 / 0x85800000), STR Zt/Pt (0xe5804000 / 0xe5800000) */
    if ((w & 0xffc0a000u) == 0x85800000u || (w & 0xffc0a000u) == 0xe5800000u) {
        bool is_load = (top == 4u);
        bool is_z = (w & (1u << 14)) != 0;
        if (!is_z && ((w & (1u << 4)) != 0))
            return C64_EXIT_UNSUPPORTED;
        *ok = true;
        if (!e) {
            h->effects.read_gpr |= base_bit(rn);
            if (is_load) {
                h->effects.read_state |= C64_H_MEM;
                if (is_z)
                    h->effects.write_vec |= vec_bit(rd);
            } else {
                h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
                if (is_z)
                    h->effects.read_vec |= vec_bit(rd);
            }
            return C64_EXIT_BLOCK;
        }
        unsigned imm9_u = (((w >> 16) & 63u) << 3) | ((w >> 10) & 7u);
        int64_t imm9 = (int64_t)c64_sign_extend(imm9_u, 9u);
        uint64_t addr = *c64_base_reg(c, rn) + (uint64_t)(imm9 * (is_z ? 16 : 2));
        if (is_z) {
            uint8_t buf[16];
            if (is_load) {
                if (c64_vm_read(e->vm, addr, buf, 16u, fault) != C64_OK)
                    return C64_EXIT_FAULT;
                c->v[rd] = (c64_vector128){c64_load_le64(buf), c64_load_le64(buf + 8)};
            } else {
                c64_store_le64(buf, c->v[rd].lo);
                c64_store_le64(buf + 8, c->v[rd].hi);
                c64_status st = c64_vm_write(e->vm, addr, buf, 16u, fault);
                if (st != C64_OK)
                    return c64_memory_exit(st);
            }
        } else {
            uint8_t buf[2];
            if (is_load) {
                if (c64_vm_read(e->vm, addr, buf, 2u, fault) != C64_OK)
                    return C64_EXIT_FAULT;
                e->sve_p[rd & 15u] = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
            } else {
                uint16_t p = e->sve_p[rd & 15u];
                buf[0] = (uint8_t)(p & 0xffu);
                buf[1] = (uint8_t)(p >> 8);
                c64_status st = c64_vm_write(e->vm, addr, buf, 2u, fault);
                if (st != C64_OK)
                    return c64_memory_exit(st);
            }
        }
        return C64_EXIT_BLOCK;
    }

    /* 2. LD1R* (broadcast element load: 0x84408000) */
    if ((w & 0xfe408000u) == 0x84408000u) {
        unsigned a = (w >> 23) & 3u, b = (w >> 13) & 3u;
        bool sign_ext = b < a;
        unsigned msz = 1u << (sign_ext ? (3u - a) : a);
        unsigned esz = 1u << (sign_ext ? (3u - b) : b);
        uint64_t imm = (uint64_t)((w >> 16) & 63u) * msz;
        *ok = true;
        if (!e) {
            h->effects.read_gpr |= base_bit(rn);
            h->effects.read_state |= C64_H_MEM;
            h->effects.write_vec |= vec_bit(rd);
            return C64_EXIT_BLOCK;
        }
        uint16_t p = e->sve_p[pg];
        unsigned count = 16u / esz;
        bool any = false;
        for (unsigned i = 0; i < count; ++i)
            if (p_active(p, i, esz))
                any = true;
        c64_vector128 res = {0};
        if (any) {
            uint8_t buf[8] = {0};
            if (c64_vm_read(e->vm, *c64_base_reg(c, rn) + imm, buf, msz, fault) != C64_OK)
                return C64_EXIT_FAULT;
            uint64_t v = sve_load_elem(buf, msz, sign_ext);
            for (unsigned i = 0; i < count; ++i)
                if (p_active(p, i, esz))
                    z_put(&res, i, esz, v);
        }
        c->v[rd] = res;
        return C64_EXIT_BLOCK;
    }

    /* 3. Contiguous LD1 / LDFF1 / LDNF1 (0xa4/0xa5) */
    if (top == 5u) {
        unsigned op3 = (w >> 13) & 7u;
        unsigned dtype = (w >> 21) & 15u;
        /* LD1 scalar+imm (op3=5, bit20=0), LDNF1 scalar+imm (op3=5, bit20=1),
           LD1 scalar+reg (op3=2, rm!=31), LDFF1 scalar+reg (op3=3) */
        if (op3 == 5u || (op3 == 2u && rm != 31u) || op3 == 3u) {
            bool is_imm = (op3 == 5u);
            bool is_nf = is_imm && ((w & (1u << 20)) != 0);
            bool is_ff = (op3 == 3u);
            sve_dtype dt = sve_dtypes[dtype];
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
                h->effects.read_state |= C64_H_MEM;
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / dt.esz;
            uint64_t base = *c64_base_reg(c, rn);
            uint64_t addr;
            if (is_imm) {
                int64_t imm4 = (int64_t)c64_sign_extend((w >> 16) & 15u, 4u);
                addr = base + (uint64_t)(imm4 * (int64_t)(count * dt.msz));
            } else {
                addr = base + (c64_gpr(c, rm) * dt.msz);
            }
            uint16_t p = e->sve_p[pg];
            c64_vector128 res = {0};
            bool faulted = false;
            bool first_active = true;
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, dt.esz))
                    continue;
                if (faulted) {
                    if (is_ff || is_nf)
                        p_set(&e->sve_ffr, i, dt.esz, false);
                    continue;
                }
                uint8_t buf[8] = {0};
                c64_fault tmp_fault = {0};
                c64_status st = c64_vm_read(e->vm, addr + (uint64_t)i * dt.msz, buf, dt.msz,
                                            (is_nf || (is_ff && !first_active)) ? &tmp_fault : fault);
                if (st != C64_OK) {
                    if (is_nf || (is_ff && !first_active)) {
                        faulted = true;
                        for (unsigned k = i; k < count; ++k)
                            p_set(&e->sve_ffr, k, dt.esz, false);
                        break;
                    }
                    return C64_EXIT_FAULT;
                }
                first_active = false;
                z_put(&res, i, dt.esz, sve_load_elem(buf, dt.msz, dt.sign_ext));
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
        /* LD1RQ (scalar+imm: op3=1, bit20=0; scalar+reg: op3=0, rm!=31) */
        if ((op3 == 1u && ((w & (1u << 20)) == 0) && ((w & (1u << 22)) == 0)) ||
            (op3 == 0u && rm != 31u && ((w & (1u << 22)) == 0))) {
            unsigned msz_bits = (w >> 23) & 3u;
            unsigned esz = 1u << msz_bits;
            bool is_imm = (op3 == 1u);
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
                h->effects.read_state |= C64_H_MEM;
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            uint64_t addr = *c64_base_reg(c, rn);
            if (is_imm)
                addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u);
            else
                addr += c64_gpr(c, rm) * esz;
            uint16_t p = e->sve_p[pg];
            unsigned count = 16u / esz;
            c64_vector128 res = {0};
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                uint8_t buf[8] = {0};
                if (c64_vm_read(e->vm, addr + (uint64_t)i * esz, buf, esz, fault) != C64_OK)
                    return C64_EXIT_FAULT;
                z_put(&res, i, esz, sve_load_elem(buf, esz, false));
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
        /* LD2/LD3/LD4 (scalar+imm: op3=7, bit20=1; scalar+reg: op3=6, rm!=31) */
        if ((op3 == 7u && ((w & (1u << 20)) != 0)) || (op3 == 6u && rm != 31u)) {
            unsigned nreg = ((w >> 21) & 3u) + 1u;
            if (nreg < 2u)
                return C64_EXIT_UNSUPPORTED;
            unsigned esz = 1u << ((w >> 23) & 3u);
            bool is_imm = (op3 == 7u);
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
                h->effects.read_state |= C64_H_MEM;
                for (unsigned r = 0; r < nreg; ++r)
                    h->effects.write_vec |= vec_bit(rd + r);
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / esz;
            uint64_t addr = *c64_base_reg(c, rn);
            if (is_imm)
                addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u * nreg);
            else
                addr += c64_gpr(c, rm) * esz;
            uint16_t p = e->sve_p[pg];
            c64_vector128 res[4] = {{0}};
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                for (unsigned r = 0; r < nreg; ++r) {
                    uint8_t buf[8] = {0};
                    uint64_t ea = addr + (uint64_t)(i * nreg + r) * esz;
                    if (c64_vm_read(e->vm, ea, buf, esz, fault) != C64_OK)
                        return C64_EXIT_FAULT;
                    z_put(&res[r], i, esz, sve_load_elem(buf, esz, false));
                }
            }
            for (unsigned r = 0; r < nreg; ++r)
                c->v[(rd + r) & 31u] = res[r];
            return C64_EXIT_BLOCK;
        }
    }

    /* 4. Gather loads: 32-bit offsets (0x84/0x85) & 64-bit offsets (0xc4/0xc5) */
    if ((top == 4u && ((w & (1u << 15)) == 0 || ((w & (1u << 22)) == 0))) || top == 6u) {
        bool is_64 = (top == 6u);
        unsigned op3 = (w >> 13) & 7u;
        bool is_vec_imm = is_64 ? ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0))
                                : ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0));
        /* Check exact forms from objdump:
           32-bit scalar+vec: 0x84000000..0x857f5fff: bits[15:13] in {0, 2}, bit22=xs(0=uxtw,1=sxtw), bit21=scaled
           32-bit vec+imm:    0x84208000..0x853fdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1
           64-bit scalar+vec64: 0xc4408000..0xc5ffdf00: bits[15:13] in {4, 6}, bit22=1
           64-bit scalar+vec32: 0xc4000000..0xc57f5fff: bits[15:13] in {0, 2}
           64-bit vec+imm:    0xc4208000..0xc5bfdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1 */
        (void)is_vec_imm;
        unsigned msz_bits = (w >> 23) & 3u;
        unsigned msz = 1u << msz_bits;
        unsigned esz = is_64 ? 8u : 4u;
        bool uns = (w & (1u << 14)) != 0;
        bool is_ff = (w & (1u << 13)) != 0;
        bool sign_ext = !uns;
        if (msz > esz || (msz == esz && sign_ext))
            return C64_EXIT_UNSUPPORTED;

        bool vec_plus_imm = ((w & (1u << 15)) != 0) && ((w & (1u << 22)) == 0) &&
                            ((w & (1u << 21)) != 0);
        bool sc_plus_vec64 = is_64 && ((w & (1u << 15)) != 0) && ((w & (1u << 22)) != 0);
        bool sc_plus_vec32 = ((w & (1u << 15)) == 0);
        if (vec_plus_imm || sc_plus_vec64 || sc_plus_vec32) {
            *ok = true;
            if (!e) {
                if (vec_plus_imm)
                    h->effects.read_vec |= vec_bit(rn);
                else {
                    h->effects.read_gpr |= base_bit(rn);
                    h->effects.read_vec |= vec_bit(rm);
                }
                h->effects.read_state |= C64_H_MEM;
                h->effects.write_vec |= vec_bit(rd);
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / esz;
            uint16_t p = e->sve_p[pg];
            c64_vector128 res = {0};
            bool faulted = false, first_active = true;
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                if (faulted) {
                    if (is_ff)
                        p_set(&e->sve_ffr, i, esz, false);
                    continue;
                }
                uint64_t ea = 0;
                if (vec_plus_imm) {
                    uint64_t vbase = z_lane(c->v[rn], i, esz);
                    uint64_t imm5 = (w >> 16) & 31u;
                    ea = vbase + imm5 * msz;
                } else {
                    uint64_t base = *c64_base_reg(c, rn);
                    uint64_t idx = z_lane(c->v[rm], i, esz);
                    bool scaled = (w & (1u << 21)) != 0;
                    if (sc_plus_vec32) {
                        bool sxtw = (w & (1u << 22)) != 0;
                        idx = sxtw ? c64_sign_extend((uint32_t)idx, 32u) : (uint32_t)idx;
                    }
                    ea = base + (scaled ? (idx << msz_bits) : idx);
                }
                uint8_t buf[8] = {0};
                c64_fault tmp_fault = {0};
                c64_status st = c64_vm_read(e->vm, ea, buf, msz,
                                            (is_ff && !first_active) ? &tmp_fault : fault);
                if (st != C64_OK) {
                    if (is_ff && !first_active) {
                        faulted = true;
                        for (unsigned k = i; k < count; ++k)
                            p_set(&e->sve_ffr, k, esz, false);
                        break;
                    }
                    return C64_EXIT_FAULT;
                }
                first_active = false;
                z_put(&res, i, esz, sve_load_elem(buf, msz, sign_ext));
            }
            c->v[rd] = res;
            return C64_EXIT_BLOCK;
        }
    }

    /* 5. Stores: contiguous ST1, ST2/3/4, scatter ST1 (0xe4/0xe5) */
    if (top == 7u) {
        unsigned op3 = (w >> 13) & 7u;
        unsigned dtype = (w >> 21) & 15u;
        /* Contiguous ST1 scalar+imm (op3=7, bit20=0) or scalar+reg (op3=2, rm!=31) */
        if ((op3 == 7u && ((w & (1u << 20)) == 0)) || (op3 == 2u && rm != 31u)) {
            sve_dtype dt = sve_dtypes[dtype];
            if (dt.sign_ext)
                return C64_EXIT_UNSUPPORTED;
            bool is_imm = (op3 == 7u);
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
                h->effects.read_vec |= vec_bit(rd);
                h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / dt.esz;
            uint64_t addr = *c64_base_reg(c, rn);
            if (is_imm)
                addr += c64_sign_extend((w >> 16) & 15u, 4u) * (uint64_t)(count * dt.msz);
            else
                addr += c64_gpr(c, rm) * dt.msz;
            uint16_t p = e->sve_p[pg];
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, dt.esz))
                    continue;
                uint8_t buf[8];
                sve_store_elem(buf, z_lane(c->v[rd], i, dt.esz), dt.msz);
                c64_status st = c64_vm_write(e->vm, addr + (uint64_t)i * dt.msz, buf, dt.msz, fault);
                if (st != C64_OK)
                    return c64_memory_exit(st);
            }
            return C64_EXIT_BLOCK;
        }
        /* ST2/ST3/ST4 (scalar+imm: op3=7, bit20=1; scalar+reg: op3=3, rm!=31) */
        if ((op3 == 7u && ((w & (1u << 20)) != 0)) || (op3 == 3u && rm != 31u)) {
            unsigned nreg = ((w >> 21) & 3u) + 1u;
            if (nreg < 2u)
                return C64_EXIT_UNSUPPORTED;
            unsigned esz = 1u << ((w >> 23) & 3u);
            bool is_imm = (op3 == 7u);
            *ok = true;
            if (!e) {
                h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
                for (unsigned r = 0; r < nreg; ++r)
                    h->effects.read_vec |= vec_bit(rd + r);
                h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / esz;
            uint64_t addr = *c64_base_reg(c, rn);
            if (is_imm)
                addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u * nreg);
            else
                addr += c64_gpr(c, rm) * esz;
            uint16_t p = e->sve_p[pg];
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                for (unsigned r = 0; r < nreg; ++r) {
                    uint8_t buf[8];
                    sve_store_elem(buf, z_lane(c->v[(rd + r) & 31u], i, esz), esz);
                    uint64_t ea = addr + (uint64_t)(i * nreg + r) * esz;
                    c64_status st = c64_vm_write(e->vm, ea, buf, esz, fault);
                    if (st != C64_OK)
                        return c64_memory_exit(st);
                }
            }
            return C64_EXIT_BLOCK;
        }
        /* Scatter stores:
           32-bit scalar+vec32: op3 in {4, 6}, bit22=1 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
           64-bit scalar+vec32: op3 in {4, 6}, bit22=0 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
           64-bit scalar+vec64: op3=5, bit22=0 (bit21=scaled)
           32-bit vec+imm:      op3=5, bit22=1, bit21=1
           64-bit vec+imm:      op3=5, bit22=1, bit21=0 */
        if (op3 == 4u || op3 == 5u || op3 == 6u) {
            unsigned msz_bits = (w >> 23) & 3u;
            unsigned msz = 1u << msz_bits;
            bool bit22 = (w & (1u << 22)) != 0;
            bool bit21 = (w & (1u << 21)) != 0;
            bool vec_plus_imm = (op3 == 5u && bit22);
            bool is_64 = vec_plus_imm ? !bit21 : !bit22;
            unsigned esz = is_64 ? 8u : 4u;
            if (msz > esz)
                return C64_EXIT_UNSUPPORTED;
            *ok = true;
            if (!e) {
                h->effects.read_vec |= vec_bit(rd);
                if (vec_plus_imm)
                    h->effects.read_vec |= vec_bit(rn);
                else {
                    h->effects.read_gpr |= base_bit(rn);
                    h->effects.read_vec |= vec_bit(rm);
                }
                h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
                return C64_EXIT_BLOCK;
            }
            unsigned count = 16u / esz;
            uint16_t p = e->sve_p[pg];
            for (unsigned i = 0; i < count; ++i) {
                if (!p_active(p, i, esz))
                    continue;
                uint64_t ea = 0;
                if (vec_plus_imm) {
                    ea = z_lane(c->v[rn], i, esz) + ((uint64_t)((w >> 16) & 31u) * msz);
                } else {
                    uint64_t base = *c64_base_reg(c, rn);
                    uint64_t idx = z_lane(c->v[rm], i, esz);
                    if (op3 != 5u) {
                        bool sxtw = (op3 == 6u);
                        idx = sxtw ? c64_sign_extend((uint32_t)idx, 32u) : (uint32_t)idx;
                    }
                    ea = base + (bit21 ? (idx << msz_bits) : idx);
                }
                uint8_t buf[8];
                sve_store_elem(buf, z_lane(c->v[rd], i, esz), msz);
                c64_status st = c64_vm_write(e->vm, ea, buf, msz, fault);
                if (st != C64_OK)
                    return c64_memory_exit(st);
            }
            return C64_EXIT_BLOCK;
        }
    }

    return C64_EXIT_UNSUPPORTED;
}

static c64_exit_kind sve_dispatch(c64_engine *e, c64_helper *h, c64_fault *fault, bool *ok) {
    uint32_t w = h->word;
    *ok = false;
    switch (h->id) {
    case C64_H_SVE_INT: return sve_dispatch_int(e, h, w, ok);
    case C64_H_SVE_PRED: return sve_dispatch_pred(e, h, w, ok);
    case C64_H_SVE2_INT: return sve_dispatch_sve2(e, h, w, ok);
    case C64_H_SVE_FP: return sve_dispatch_fp(e, h, w, ok);
    case C64_H_SVE_LOAD32:
    case C64_H_SVE_LOAD:
    case C64_H_SVE_LOAD64:
    case C64_H_SVE_STORE: return sve_dispatch_mem(e, h, w, fault, ok);
    default: return C64_EXIT_UNSUPPORTED;
    }
}

bool c64_sve_classify(c64_helper *h) {
    bool ok = false;
    sve_dispatch(NULL, h, NULL, &ok);
    return ok;
}

c64_exit_kind c64_sve(c64_engine *e, const c64_helper *h, c64_fault *fault) {
    c64_helper copy = *h;
    bool ok = false;
    c64_exit_kind kind = sve_dispatch(e, &copy, fault, &ok);
    return ok ? kind : C64_EXIT_UNSUPPORTED;
}
