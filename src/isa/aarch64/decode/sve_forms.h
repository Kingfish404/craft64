#ifndef C64_AARCH64_SVE_FORMS_H
#define C64_AARCH64_SVE_FORMS_H
#include "isa/aarch64/decode/helpers.h"

static inline uint32_t sve_gpr_bit(unsigned r) {
	return r == 31u ? 0u : (UINT32_C(1) << r);
}
static inline uint32_t sve_base_bit(unsigned r) {
	return UINT32_C(1) << r;
}
static inline uint32_t sve_vec_bit(unsigned r) {
	return UINT32_C(1) << (r & 31u);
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

static inline bool sve_decode_tszh_imm(unsigned tsz_imm, unsigned *esize, unsigned *imm_raw,
									bool is_left) {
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

bool c64_sve_classify_sve2_ext(c64_helper *h, uint32_t w);
bool c64_sve_classify_sve2(c64_helper *h, uint32_t w);
bool c64_sve_classify_fp(c64_helper *h, uint32_t w);
#endif
