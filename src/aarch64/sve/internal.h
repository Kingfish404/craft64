#ifndef C64_AARCH64_SVE_INTERNAL_H
#define C64_AARCH64_SVE_INTERNAL_H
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

static inline void sve_pred_test(c64_guest_context *c, uint16_t mask, uint16_t res, unsigned sz) {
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

static inline unsigned sve_pattern_count(unsigned pat, unsigned sz) {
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

static inline uint64_t sve_sat_signed(int64_t val, unsigned bits) {
	int64_t smin = -(INT64_C(1) << (bits - 1u));
	int64_t smax = (INT64_C(1) << (bits - 1u)) - 1;
	if (val > smax)
		return (uint64_t)smax;
	if (val < smin)
		return (uint64_t)smin;
	return (uint64_t)val;
}

static inline uint64_t sve_sqadd(uint64_t a, uint64_t b, unsigned bits) {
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

static inline uint64_t sve_sqsub(uint64_t a, uint64_t b, unsigned bits) {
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

static inline uint64_t sve_uqadd(uint64_t a, uint64_t b, unsigned bits) {
	uint64_t mask = c64_low_mask(bits);
	uint64_t r = a + b;
	return (r < a || r > mask) ? mask : r;
}

static inline uint64_t sve_uqsub(uint64_t a, uint64_t b) { return a > b ? a - b : 0u; }

static inline uint64_t sve_mulh(uint64_t a, uint64_t b, unsigned bits, bool unsign) {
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

static inline uint64_t sve_fp_imm8(unsigned imm8, unsigned sz) {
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

static inline uint64_t sve_fp_const(unsigned sz, unsigned which) {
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

static inline bool sve_decode_bitmask(uint32_t w, uint64_t *out, unsigned *esize_out) {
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

static inline uint64_t sve_rbit(uint64_t v, unsigned bits) {
	uint64_t r = 0;
	for (unsigned i = 0; i < bits; ++i)
		if ((v >> i) & 1u)
			r |= UINT64_C(1) << (bits - 1u - i);
	return r;
}

static inline uint64_t sve_rev_bytes(uint64_t v, unsigned elem_bytes, unsigned sub_bytes) {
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

static inline uint64_t sve_poly_mul(uint64_t a, uint64_t b, unsigned bits) {
	uint64_t r = 0;
	for (unsigned i = 0; i < bits; ++i)
		if ((b >> i) & 1u)
			r ^= a << i;
	return r;
}

static inline bool sve_decode_tszh_imm(unsigned tsz_imm, unsigned *esize, unsigned *imm_raw,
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

c64_exit_kind c64_sve_dispatch_int(c64_engine *e, c64_helper *h, uint32_t w, bool *ok);
c64_exit_kind c64_sve_dispatch_pred(c64_engine *e, c64_helper *h, uint32_t w, bool *ok);
c64_exit_kind c64_sve_dispatch_sve2(c64_engine *e, c64_helper *h, uint32_t w, bool *ok);
c64_exit_kind c64_sve_dispatch_sve2_ext(c64_engine *e, c64_helper *h, uint32_t w, bool *ok);
c64_exit_kind c64_sve_dispatch_fp(c64_engine *e, c64_helper *h, uint32_t w, bool *ok);
c64_exit_kind c64_sve_dispatch_mem(c64_engine *e, c64_helper *h, uint32_t w,
									c64_fault *fault, bool *ok);
#endif
