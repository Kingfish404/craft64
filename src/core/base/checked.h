#ifndef C64_CHECKED_H
#define C64_CHECKED_H

#include <stddef.h>
#include <stdint.h>

/* Accept ASCII digits only. Publish the result only after both bounds hold. */
[[nodiscard]] static inline bool c64_decimal(const char *s, uint64_t min, uint64_t max, uint64_t *out) {
	if (!s || !*s) return false;
	uint64_t n = 0;
	for (; *s; ++s) {
		if (*s < '0' || *s > '9') return false;
		unsigned digit = (unsigned)(*s - '0');
		if (n > max / 10 || (n == max / 10 && digit > max % 10)) return false;
		n = n * 10 + digit;
	}
	if (n < min) return false;
	*out = n;
	return true;
}

/* Return true on success and leave the output untouched on overflow. */
[[nodiscard]] static inline bool c64_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
	if (b > UINT64_MAX - a) return false;
	*out = a + b;
	return true;
}

[[nodiscard]] static inline bool c64_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
	if (a != 0 && b > UINT64_MAX / a) return false;
	*out = a * b;
	return true;
}

[[nodiscard]] static inline bool c64_add_size(size_t a, size_t b, size_t *out) {
	if (b > SIZE_MAX - a) return false;
	*out = a + b;
	return true;
}

[[nodiscard]] static inline bool c64_mul_size(size_t a, size_t b, size_t *out) {
	if (a != 0 && b > SIZE_MAX / a) return false;
	*out = a * b;
	return true;
}

[[nodiscard]] static inline bool c64_is_power_of_two(size_t n) {
	return n != 0 && (n & (n - 1)) == 0;
}

[[nodiscard]] static inline bool c64_align_size(size_t n, size_t alignment, size_t *out) {
	size_t rounded;
	if (!c64_is_power_of_two(alignment) || !c64_add_size(n, alignment - 1, &rounded))
		return false;
	*out = rounded & ~(alignment - 1);
	return true;
}

static inline uint64_t c64_low_mask(unsigned bits) {
	return UINT64_MAX >> (64 - bits);
}

static inline uint64_t c64_sign_extend(uint64_t v, unsigned n) {
	uint64_t sign = UINT64_C(1) << (n - 1);
	return ((v & c64_low_mask(n)) ^ sign) - sign;
}

#endif
