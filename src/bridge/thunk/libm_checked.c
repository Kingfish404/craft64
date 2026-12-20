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

#define C64_LIBM_DEF_U1_GUARD(name, cond_d, cond_f) \
	double c64_libm_##name(double x) { \
		if (cond_d) \
			return name(x); \
		int saved = errno; \
		errno = 0; \
		double r = name(x); \
		int err = errno; \
		errno = saved; \
		return err ? (double)NAN : r; \
	} \
	float c64_libm_##name##f(float x) { \
		if (cond_f) \
			return name##f(x); \
		int saved = errno; \
		errno = 0; \
		float r = name##f(x); \
		int err = errno; \
		errno = saved; \
		return err ? (float)NAN : r; \
	}

C64_LIBM_DEF_U1_GUARD(sin, (fabs(x) > 1e-290 && isfinite(x)) || x == 0.0,
					(fabsf(x) > 1e-35f && isfinite(x)) || x == 0.0f)
C64_LIBM_DEF_U1(tan)
C64_LIBM_DEF_U1(asin)
C64_LIBM_DEF_U1(acos)
C64_LIBM_DEF_U1_GUARD(atan, (fabs(x) > 1e-290 && isfinite(x)) || x == 0.0,
					(fabsf(x) > 1e-35f && isfinite(x)) || x == 0.0f)
C64_LIBM_DEF_U1(sinh)
C64_LIBM_DEF_U1(cosh)
C64_LIBM_DEF_U1_GUARD(tanh, (fabs(x) > 1e-290 && isfinite(x)) || x == 0.0,
					(fabsf(x) > 1e-35f && isfinite(x)) || x == 0.0f)
C64_LIBM_DEF_U1_GUARD(asinh, (fabs(x) > 1e-290 && isfinite(x)) || x == 0.0,
					(fabsf(x) > 1e-35f && isfinite(x)) || x == 0.0f)
C64_LIBM_DEF_U1(acosh)
C64_LIBM_DEF_U1(atanh)
C64_LIBM_DEF_U1_GUARD(exp, x > -708.0 && x < 709.0, x > -87.0f && x < 88.0f)
C64_LIBM_DEF_U1_GUARD(exp2, x > -1021.0 && x < 1023.0, x > -125.0f && x < 127.0f)
C64_LIBM_DEF_U1(exp10)
C64_LIBM_DEF_U1(j0)
C64_LIBM_DEF_U1(j1)
C64_LIBM_DEF_U1(y0)
C64_LIBM_DEF_U1(y1)
C64_LIBM_DEF_U1(expm1)
C64_LIBM_DEF_U1_GUARD(log, x > 0.0 && isfinite(x), x > 0.0f && isfinite(x))
C64_LIBM_DEF_U1_GUARD(log2, x > 0.0 && isfinite(x), x > 0.0f && isfinite(x))
C64_LIBM_DEF_U1_GUARD(log10, x > 0.0 && isfinite(x), x > 0.0f && isfinite(x))
C64_LIBM_DEF_U1(log1p)
double c64_libm_sqrt(double x) {
	return x >= 0.0 ? sqrt(x) : (double)NAN;
}
float c64_libm_sqrtf(float x) {
	return x >= 0.0f ? sqrtf(x) : (float)NAN;
}
C64_LIBM_DEF_U1_GUARD(erf, (fabs(x) > 1e-290 && isfinite(x)) || x == 0.0,
					(fabsf(x) > 1e-35f && isfinite(x)) || x == 0.0f)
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
