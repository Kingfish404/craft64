#ifndef C64_LIBM_CHECKED_H
#define C64_LIBM_CHECKED_H

/* Errno-preserving libm wrappers for direct RV64 JIT native thunk calls.
	When host libm reports errno != 0 (e.g. ERANGE on finite underflow),
	return NaN so the JIT prefix falls back to the guest AArch64 libm. */
#define C64_LIBM_DECL_U1(name) \
	double c64_libm_##name(double x); \
	float c64_libm_##name##f(float x);
#define C64_LIBM_DECL_U2(name) \
	double c64_libm_##name(double x, double y); \
	float c64_libm_##name##f(float x, float y);
#define C64_LIBM_DECL_ID(name) \
	double c64_libm_##name(int n, double x); \
	float c64_libm_##name##f(int n, float x);
#define C64_LIBM_DECL_DI(name) \
	double c64_libm_##name(double x, int n); \
	float c64_libm_##name##f(float x, int n);

C64_LIBM_DECL_U1(sin)
C64_LIBM_DECL_U1(tan)
C64_LIBM_DECL_U1(asin)
C64_LIBM_DECL_U1(acos)
C64_LIBM_DECL_U1(atan)
C64_LIBM_DECL_U1(sinh)
C64_LIBM_DECL_U1(cosh)
C64_LIBM_DECL_U1(tanh)
C64_LIBM_DECL_U1(asinh)
C64_LIBM_DECL_U1(acosh)
C64_LIBM_DECL_U1(atanh)
C64_LIBM_DECL_U1(exp)
C64_LIBM_DECL_U1(exp2)
C64_LIBM_DECL_U1(exp10)
C64_LIBM_DECL_U1(j0)
C64_LIBM_DECL_U1(j1)
C64_LIBM_DECL_U1(y0)
C64_LIBM_DECL_U1(y1)
C64_LIBM_DECL_U1(expm1)
C64_LIBM_DECL_U1(log)
C64_LIBM_DECL_U1(log2)
C64_LIBM_DECL_U1(log10)
C64_LIBM_DECL_U1(log1p)
C64_LIBM_DECL_U1(sqrt)
C64_LIBM_DECL_U1(erf)
C64_LIBM_DECL_U1(erfc)
C64_LIBM_DECL_U1(tgamma)
C64_LIBM_DECL_U2(atan2)
C64_LIBM_DECL_U2(pow)
C64_LIBM_DECL_U2(hypot)
C64_LIBM_DECL_U2(fmod)
C64_LIBM_DECL_U2(remainder)
C64_LIBM_DECL_ID(jn)
C64_LIBM_DECL_ID(yn)
C64_LIBM_DECL_DI(ldexp)
C64_LIBM_DECL_DI(scalbn)

#undef C64_LIBM_DECL_U1
#undef C64_LIBM_DECL_U2
#undef C64_LIBM_DECL_ID
#undef C64_LIBM_DECL_DI
#endif
