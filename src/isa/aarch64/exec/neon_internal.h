#ifndef C64_ISA_NEON_INTERNAL_H
#define C64_ISA_NEON_INTERNAL_H
#include "core/base/checked.h"
#include "isa/aarch64/exec/exec.h"

static inline uint64_t c64_neon_lane(c64_vector128 v, unsigned index, unsigned size) {
	unsigned bits = size * 8, shift = (index * bits) & 63u;
	return ((index * bits >= 64 ? v.hi : v.lo) >> shift) & c64_low_mask(bits);
}

static inline void c64_neon_put_lane(c64_vector128 *v, unsigned index, unsigned size, uint64_t value) {
	unsigned bits = size * 8, shift = (index * bits) & 63u;
	uint64_t mask = c64_low_mask(bits);
	uint64_t *half = index * bits >= 64 ? &v->hi : &v->lo;
	*half = (*half & ~(mask << shift)) | ((value & mask) << shift);
}

uint64_t c64_neon_integer_lane(const c64_helper *h, uint64_t n, uint64_t m, uint64_t d);
c64_exit_kind c64_neon_lane_loop(c64_guest_context *c, const c64_helper *h,
								c64_vector128 n, c64_vector128 m, c64_vector128 d);
#endif
