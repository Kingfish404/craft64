#ifndef C64_ABI_VA_H
#define C64_ABI_VA_H

#include "core/abi/isa.h"
#include "craft64/memory.h"

#define C64_APERTURE_BITS 35u
#define C64_APERTURE (UINT64_C(1) << C64_APERTURE_BITS)
#define C64_MID_APERTURE_BITS 36u
#define C64_MID_APERTURE_SIZE (UINT64_C(1) << C64_MID_APERTURE_BITS)
#define C64_WIDE_APERTURE_BITS 42u
#define C64_WIDE_APERTURE_SIZE (UINT64_C(1) << C64_WIDE_APERTURE_BITS)
#define C64_APERTURE_HEAD 65536u

static inline unsigned c64_aperture_bits_from_flags(unsigned flags) {
	if (flags & (unsigned)C64_WIDE_APERTURE)
		return (flags & (unsigned)C64_BIASED) ? C64_MID_APERTURE_BITS : C64_WIDE_APERTURE_BITS;
	return C64_APERTURE_BITS;
}

static inline uint64_t c64_aperture_from_flags(unsigned flags) {
	return UINT64_C(1) << c64_aperture_bits_from_flags(flags);
}

#endif
