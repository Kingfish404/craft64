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

/* High-VA 1 GiB direct-mapped sub-aperture windows for non-42-bit hosts (e.g. Sv39).
	Each valid table entry holds (int64_t)(host_base - guest_base) (page-aligned, bit 0 == 0);
	unmapped slots hold C64_HI_WIN_UNMAPPED (bit 0 == 1). Low slots [0, ap >> 30) mirror d->bias. */
#define C64_HI_WIN_SHIFT 30u
#define C64_HI_WIN_SIZE (UINT64_C(1) << C64_HI_WIN_SHIFT)
#define C64_HI_WIN_BITS 12u
#define C64_HI_WIN_SLOTS (1u << C64_HI_WIN_BITS)
#define C64_HI_WIN_PAGES (C64_HI_WIN_SIZE / C64_PAGE_SIZE)
#define C64_HI_WIN_UNMAPPED INT64_C(1)

static inline unsigned c64_aperture_bits_from_flags(unsigned flags) {
	if (flags & (unsigned)C64_WIDE_APERTURE)
		return (flags & (unsigned)C64_BIASED) ? C64_MID_APERTURE_BITS : C64_WIDE_APERTURE_BITS;
	return C64_APERTURE_BITS;
}

static inline uint64_t c64_aperture_from_flags(unsigned flags) {
	return UINT64_C(1) << c64_aperture_bits_from_flags(flags);
}

#endif
