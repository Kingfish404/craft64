#define _GNU_SOURCE
#include "bridge/thunk/libm_checked.h"
#include <errno.h>
#include <math.h>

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

C64_LIBM_DEF_U1(sin)
C64_LIBM_DEF_U1(tan)
C64_LIBM_DEF_U1(asin)
C64_LIBM_DEF_U1(acos)
C64_LIBM_DEF_U1(atan)
C64_LIBM_DEF_U1(sinh)
C64_LIBM_DEF_U1(cosh)
C64_LIBM_DEF_U1(tanh)
C64_LIBM_DEF_U1(asinh)
C64_LIBM_DEF_U1(acosh)
C64_LIBM_DEF_U1(atanh)
C64_LIBM_DEF_U1(exp)
C64_LIBM_DEF_U1(exp2)
C64_LIBM_DEF_U1(exp10)
C64_LIBM_DEF_U1(j0)
C64_LIBM_DEF_U1(j1)
C64_LIBM_DEF_U1(y0)
C64_LIBM_DEF_U1(y1)
C64_LIBM_DEF_U1(expm1)
C64_LIBM_DEF_U1(log)
C64_LIBM_DEF_U1(log2)
C64_LIBM_DEF_U1(log10)
C64_LIBM_DEF_U1(log1p)
C64_LIBM_DEF_U1(erf)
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
