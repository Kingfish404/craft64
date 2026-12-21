#define _GNU_SOURCE
#include "bridge/thunk/libm_checked.h"
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t f64_bits(double x) {
	uint64_t u;
	memcpy(&u, &x, sizeof(u));
	return u;
}

static inline uint32_t f32_bits(float x) {
	uint32_t u;
	memcpy(&u, &x, sizeof(u));
	return u;
}

#define C64_LIBM_DEF_U1(name) \
	double c64_libm_##name(double x) { \
		int saved = errno; \
		errno = 0; \
		double r = name(x); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	float c64_libm_##name##f(float x) { \
		int saved = errno; \
		errno = 0; \
		float r = name##f(x); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	}

#define C64_LIBM_DEF_U2(name) \
	double c64_libm_##name(double x, double y) { \
		int saved = errno; \
		errno = 0; \
		double r = name(x, y); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	float c64_libm_##name##f(float x, float y) { \
		int saved = errno; \
		errno = 0; \
		float r = name##f(x, y); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	}

#define C64_LIBM_DEF_ID(name) \
	double c64_libm_##name(int n, double x) { \
		int saved = errno; \
		errno = 0; \
		double r = name(n, x); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	float c64_libm_##name##f(int n, float x) { \
		int saved = errno; \
		errno = 0; \
		float r = name##f(n, x); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	}

#define C64_LIBM_DEF_DI(name) \
	double c64_libm_##name(double x, int n) { \
		int saved = errno; \
		errno = 0; \
		double r = name(x, n); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	float c64_libm_##name##f(float x, int n) { \
		int saved = errno; \
		errno = 0; \
		float r = name##f(x, n); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	}

/* Bit-level domain guards avoid frflags/fsflags CSR serialization and keep the
	fast path frameless (direct tail-call to host libm). */
#define C64_LIBM_DEF_U1_GUARD(name, cond_d, cond_f) \
	[[gnu::noinline]] static double c64_libm_##name##_slow(double x) { \
		int saved = errno; \
		errno = 0; \
		double r = name(x); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	double c64_libm_##name(double x) { \
		uint64_t u = f64_bits(x); \
		uint64_t ax = u & UINT64_C(0x7fffffffffffffff); \
		(void)u; \
		(void)ax; \
		if (cond_d) \
			return name(x); \
		return c64_libm_##name##_slow(x); \
	} \
	[[gnu::noinline]] static float c64_libm_##name##f_slow(float x) { \
		int saved = errno; \
		errno = 0; \
		float r = name##f(x); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	} \
	float c64_libm_##name##f(float x) { \
		uint32_t u = f32_bits(x); \
		uint32_t ax = u & UINT32_C(0x7fffffff); \
		(void)u; \
		(void)ax; \
		if (cond_f) \
			return name##f(x); \
		return c64_libm_##name##f_slow(x); \
	}

C64_LIBM_DEF_U1_GUARD(sin,
					ax == 0u || (ax > UINT64_C(0x03b0000000000000) && ax < UINT64_C(0x7ff0000000000000)),
					ax == 0u || (ax > UINT32_C(0x05000000) && ax < UINT32_C(0x7f800000)))
C64_LIBM_DEF_U1(tan)
C64_LIBM_DEF_U1(asin)
C64_LIBM_DEF_U1(acos)
C64_LIBM_DEF_U1_GUARD(atan,
					ax == 0u || (ax > UINT64_C(0x03b0000000000000) && ax < UINT64_C(0x7ff0000000000000)),
					ax == 0u || (ax > UINT32_C(0x05000000) && ax < UINT32_C(0x7f800000)))
C64_LIBM_DEF_U1(sinh)
C64_LIBM_DEF_U1(cosh)
C64_LIBM_DEF_U1_GUARD(tanh,
					ax == 0u || (ax > UINT64_C(0x03b0000000000000) && ax < UINT64_C(0x7ff0000000000000)),
					ax == 0u || (ax > UINT32_C(0x05000000) && ax < UINT32_C(0x7f800000)))
C64_LIBM_DEF_U1_GUARD(asinh,
					ax == 0u || (ax > UINT64_C(0x03b0000000000000) && ax < UINT64_C(0x7ff0000000000000)),
					ax == 0u || (ax > UINT32_C(0x05000000) && ax < UINT32_C(0x7f800000)))
C64_LIBM_DEF_U1(acosh)
C64_LIBM_DEF_U1(atanh)
C64_LIBM_DEF_U1_GUARD(exp, ax < UINT64_C(0x4086200000000000), ax < UINT32_C(0x42ae0000))
C64_LIBM_DEF_U1_GUARD(exp2, ax < UINT64_C(0x408fe80000000000), ax < UINT32_C(0x42fa0000))
C64_LIBM_DEF_U1(exp10)
C64_LIBM_DEF_U1(j0)
C64_LIBM_DEF_U1(j1)
C64_LIBM_DEF_U1(y0)
C64_LIBM_DEF_U1(y1)
C64_LIBM_DEF_U1(expm1)
C64_LIBM_DEF_U1_GUARD(log, u > 0u && u < UINT64_C(0x7ff0000000000000),
					u > 0u && u < UINT32_C(0x7f800000))
C64_LIBM_DEF_U1_GUARD(log2, u > 0u && u < UINT64_C(0x7ff0000000000000),
					u > 0u && u < UINT32_C(0x7f800000))
C64_LIBM_DEF_U1_GUARD(log10, u > 0u && u < UINT64_C(0x7ff0000000000000),
					u > 0u && u < UINT32_C(0x7f800000))
C64_LIBM_DEF_U1(log1p)
double c64_libm_sqrt(double x) {
	return x >= 0.0 ? sqrt(x) : (double)NAN;
}
float c64_libm_sqrtf(float x) {
	return x >= 0.0f ? sqrtf(x) : (float)NAN;
}
C64_LIBM_DEF_U1_GUARD(erf,
					ax == 0u || (ax > UINT64_C(0x03b0000000000000) && ax < UINT64_C(0x7ff0000000000000)),
					ax == 0u || (ax > UINT32_C(0x05000000) && ax < UINT32_C(0x7f800000)))
C64_LIBM_DEF_U1(erfc)
C64_LIBM_DEF_U1(tgamma)
C64_LIBM_DEF_U2(atan2)
C64_LIBM_DEF_U2(pow)
C64_LIBM_DEF_U2(hypot)
C64_LIBM_DEF_U2(fmod)
C64_LIBM_DEF_U2(remainder)
C64_LIBM_DEF_ID(jn)
C64_LIBM_DEF_ID(yn)
C64_LIBM_DEF_DI(ldexp)
C64_LIBM_DEF_DI(scalbn)
