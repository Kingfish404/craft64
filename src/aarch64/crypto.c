#include "cpu/session.h"
#include "base/endian.h"
#include <string.h>

static const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t aes_inv_sbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (b & 1u)
            p ^= a;
        uint8_t hi = a & 0x80u;
        a = (uint8_t)(a << 1);
        if (hi)
            a ^= 0x1bu;
        b >>= 1;
    }
    return p;
}

static void v_to_bytes(c64_vector128 v, uint8_t b[16]) {
    c64_store_le64(b, v.lo);
    c64_store_le64(b + 8, v.hi);
}

static c64_vector128 bytes_to_v(const uint8_t b[16]) {
    return (c64_vector128){c64_load_le64(b), c64_load_le64(b + 8)};
}

static uint32_t rol32(uint32_t x, unsigned n) {
    return n ? ((x << n) | (x >> (32u - n))) : x;
}

static uint32_t ror32(uint32_t x, unsigned n) {
    return n ? ((x >> n) | (x << (32u - n))) : x;
}

static uint64_t rol64(uint64_t x, unsigned n) {
    return n ? ((x << n) | (x >> (64u - n))) : x;
}

static uint64_t ror64(uint64_t x, unsigned n) {
    return n ? ((x >> n) | (x << (64u - n))) : x;
}

static void v_to_u32(c64_vector128 v, uint32_t w[4]) {
    w[0] = (uint32_t)v.lo;
    w[1] = (uint32_t)(v.lo >> 32);
    w[2] = (uint32_t)v.hi;
    w[3] = (uint32_t)(v.hi >> 32);
}

static c64_vector128 u32_to_v(const uint32_t w[4]) {
    return (c64_vector128){(uint64_t)w[0] | ((uint64_t)w[1] << 32),
                           (uint64_t)w[2] | ((uint64_t)w[3] << 32)};
}

c64_exit_kind c64_crypto(c64_engine *e, const c64_helper *h, c64_fault *fault) {
    (void)fault;
    c64_guest_context *c = &e->context;
    c64_vector128 d = c->v[h->rd], n = c->v[h->rn], m = c->v[h->rm], a = c->v[h->ra];

    switch (h->id) {
    case C64_H_AES_ED: {
        bool dec = (h->word & (1u << 12)) != 0;
        static const uint8_t shift_enc[16] = {0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11};
        static const uint8_t shift_dec[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
        const uint8_t *sbox = dec ? aes_inv_sbox : aes_sbox;
        const uint8_t *perm = dec ? shift_dec : shift_enc;
        uint8_t state[16], key[16], out[16];
        v_to_bytes(d, state);
        v_to_bytes(n, key);
        for (unsigned i = 0; i < 16; ++i)
            state[i] ^= key[i];
        for (unsigned i = 0; i < 16; ++i)
            out[i] = sbox[state[perm[i]]];
        c->v[h->rd] = bytes_to_v(out);
        break;
    }
    case C64_H_AES_MC: {
        bool inv = (h->word & (1u << 12)) != 0;
        uint8_t in[16], out[16];
        v_to_bytes(n, in);
        for (unsigned col = 0; col < 4; ++col) {
            uint8_t s0 = in[4 * col + 0], s1 = in[4 * col + 1];
            uint8_t s2 = in[4 * col + 2], s3 = in[4 * col + 3];
            if (!inv) {
                out[4 * col + 0] = (uint8_t)(gf_mul(s0, 2) ^ gf_mul(s1, 3) ^ s2 ^ s3);
                out[4 * col + 1] = (uint8_t)(s0 ^ gf_mul(s1, 2) ^ gf_mul(s2, 3) ^ s3);
                out[4 * col + 2] = (uint8_t)(s0 ^ s1 ^ gf_mul(s2, 2) ^ gf_mul(s3, 3));
                out[4 * col + 3] = (uint8_t)(gf_mul(s0, 3) ^ s1 ^ s2 ^ gf_mul(s3, 2));
            } else {
                out[4 * col + 0] = (uint8_t)(gf_mul(s0, 14) ^ gf_mul(s1, 11) ^ gf_mul(s2, 13) ^ gf_mul(s3, 9));
                out[4 * col + 1] = (uint8_t)(gf_mul(s0, 9) ^ gf_mul(s1, 14) ^ gf_mul(s2, 11) ^ gf_mul(s3, 13));
                out[4 * col + 2] = (uint8_t)(gf_mul(s0, 13) ^ gf_mul(s1, 9) ^ gf_mul(s2, 14) ^ gf_mul(s3, 11));
                out[4 * col + 3] = (uint8_t)(gf_mul(s0, 11) ^ gf_mul(s1, 13) ^ gf_mul(s2, 9) ^ gf_mul(s3, 14));
            }
        }
        c->v[h->rd] = bytes_to_v(out);
        break;
    }
    case C64_H_PMULL_64: {
        bool high = (h->word & (1u << 30)) != 0;
        uint64_t x = high ? n.hi : n.lo;
        uint64_t y = high ? m.hi : m.lo;
        uint64_t lo = 0, hi = 0;
        for (unsigned i = 0; i < 64; ++i) {
            if ((y >> i) & 1u) {
                lo ^= x << i;
                if (i)
                    hi ^= x >> (64u - i);
            }
        }
        c->v[h->rd] = (c64_vector128){lo, hi};
        break;
    }
    case C64_H_SHA1_3: {
        unsigned op = (h->word >> 12) & 3u;
        uint32_t x[4], y[4], z[4];
        v_to_u32(d, x);
        v_to_u32(n, y);
        v_to_u32(m, z);
        if (op == 3) {
            /* SHA1SU0 */
            uint32_t out[4] = {x[2] ^ x[0] ^ z[0], x[3] ^ x[1] ^ z[1],
                               y[0] ^ x[2] ^ z[2], y[1] ^ x[3] ^ z[3]};
            c->v[h->rd] = u32_to_v(out);
        } else {
            /* SHA1C (0), SHA1P (1), SHA1M (2) */
            uint32_t e_val = y[0];
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t f = op == 0 ? ((x[1] & x[2]) | (~x[1] & x[3]))
                           : op == 1 ? (x[1] ^ x[2] ^ x[3])
                                     : ((x[1] & x[2]) | (x[1] & x[3]) | (x[2] & x[3]));
                uint32_t t = f + rol32(x[0], 5) + e_val + z[i];
                e_val = x[3];
                x[3] = x[2];
                x[2] = rol32(x[1], 30);
                x[1] = x[0];
                x[0] = t;
            }
            c->v[h->rd] = u32_to_v(x);
        }
        break;
    }
    case C64_H_SHA_2: {
        unsigned op = (h->word >> 12) & 3u;
        uint32_t x[4], y[4];
        v_to_u32(d, x);
        v_to_u32(n, y);
        if (op == 0) {
            /* SHA1H */
            uint32_t out[4] = {rol32(y[0], 30), 0, 0, 0};
            c->v[h->rd] = u32_to_v(out);
        } else if (op == 1) {
            /* SHA1SU1 */
            uint32_t t0 = x[0] ^ y[1], t1 = x[1] ^ y[2], t2 = x[2] ^ y[3];
            uint32_t o0 = rol32(t0, 1);
            uint32_t o1 = rol32(t1, 1);
            uint32_t o2 = rol32(t2, 1);
            uint32_t o3 = rol32(x[3] ^ o0, 1);
            uint32_t out[4] = {o0, o1, o2, o3};
            c->v[h->rd] = u32_to_v(out);
        } else {
            /* SHA256SU0 */
            uint32_t t[4] = {x[1], x[2], x[3], y[0]};
            uint32_t out[4];
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t s0 = ror32(t[i], 7) ^ ror32(t[i], 18) ^ (t[i] >> 3);
                out[i] = x[i] + s0;
            }
            c->v[h->rd] = u32_to_v(out);
        }
        break;
    }
    case C64_H_SHA256_3: {
        unsigned op = (h->word >> 12) & 3u;
        uint32_t x[4], y[4], z[4];
        v_to_u32(d, x);
        v_to_u32(n, y);
        v_to_u32(m, z);
        if (op == 2) {
            /* SHA256SU1 */
            uint32_t t0[4] = {y[1], y[2], y[3], z[0]};
            uint32_t out[4];
            for (unsigned i = 0; i < 2; ++i) {
                uint32_t s1 = ror32(z[i + 2], 17) ^ ror32(z[i + 2], 19) ^ (z[i + 2] >> 10);
                out[i] = x[i] + t0[i] + s1;
            }
            for (unsigned i = 2; i < 4; ++i) {
                uint32_t s1 = ror32(out[i - 2], 17) ^ ror32(out[i - 2], 19) ^ (out[i - 2] >> 10);
                out[i] = x[i] + t0[i] + s1;
            }
            c->v[h->rd] = u32_to_v(out);
        } else {
            /* SHA256H (0: Vd=abcd, Vn=efgh -> abcd), SHA256H2 (1: Vd=efgh, Vn=abcd -> efgh) */
            const uint32_t *pa = op == 1 ? y : x;
            const uint32_t *pb = op == 1 ? x : y;
            uint32_t a0[4] = {pa[0], pa[1], pa[2], pa[3]};
            uint32_t b0[4] = {pb[0], pb[1], pb[2], pb[3]};
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t ch = (b0[0] & b0[1]) ^ (~b0[0] & b0[2]);
                uint32_t maj = (a0[0] & a0[1]) ^ (a0[0] & a0[2]) ^ (a0[1] & a0[2]);
                uint32_t sig1 = ror32(b0[0], 6) ^ ror32(b0[0], 11) ^ ror32(b0[0], 25);
                uint32_t sig0 = ror32(a0[0], 2) ^ ror32(a0[0], 13) ^ ror32(a0[0], 22);
                uint32_t t1 = b0[3] + sig1 + ch + z[i];
                uint32_t t2 = sig0 + maj;
                b0[3] = b0[2];
                b0[2] = b0[1];
                b0[1] = b0[0];
                b0[0] = a0[3] + t1;
                a0[3] = a0[2];
                a0[2] = a0[1];
                a0[1] = a0[0];
                a0[0] = t1 + t2;
            }
            c->v[h->rd] = u32_to_v(op == 0 ? a0 : b0);
        }
        break;
    }
    case C64_H_SHA3_3: {
        bool bcax = (h->word & (1u << 21)) != 0;
        if (bcax)
            c->v[h->rd] = (c64_vector128){n.lo ^ (m.lo & ~a.lo), n.hi ^ (m.hi & ~a.hi)};
        else
            c->v[h->rd] = (c64_vector128){n.lo ^ m.lo ^ a.lo, n.hi ^ m.hi ^ a.hi};
        break;
    }
    case C64_H_RAX1:
        c->v[h->rd] = (c64_vector128){n.lo ^ rol64(m.lo, 1), n.hi ^ rol64(m.hi, 1)};
        break;
    case C64_H_XAR: {
        unsigned imm6 = (h->word >> 10) & 63u;
        c->v[h->rd] = (c64_vector128){ror64(n.lo ^ m.lo, imm6), ror64(n.hi ^ m.hi, imm6)};
        break;
    }
    default:
        return C64_EXIT_INTERNAL;
    }
    return C64_EXIT_BLOCK;
}
