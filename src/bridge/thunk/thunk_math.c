#define _GNU_SOURCE
#include "bridge/thunk/libm_checked.h"
#include "bridge/thunk/thunk_libc_internal.h"
#include <errno.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static inline double read_dreg(const c64_guest_context *c, unsigned reg) {
	double v;
	memcpy(&v, &c->v[reg], sizeof(v));
	return v;
}

static inline void write_dreg(c64_guest_context *c, unsigned reg, double v) {
	uint64_t bits[2] = {0, 0};
	memcpy(&bits[0], &v, sizeof(v));
	memcpy(&c->v[reg], bits, sizeof(bits));
}

static inline float read_sreg(const c64_guest_context *c, unsigned reg) {
	float v;
	memcpy(&v, &c->v[reg], sizeof(v));
	return v;
}

static inline void write_sreg(c64_guest_context *c, unsigned reg, float v) {
	uint64_t bits[2] = {0, 0};
	memcpy(&bits[0], &v, sizeof(v));
	memcpy(&c->v[reg], bits, sizeof(bits));
}

uint64_t c64_thunk_dispatch_libm(c64_guest_context *c, uint64_t x0, c64_libc_kind kind) {
	if (c->fpcr != 0)
		return 0;
	if (kind <= C64_LIBM_SCALBN) {
		double a = read_dreg(c, 0), b = 0.0, d = 0.0, r = 0.0;
		if (!isfinite(a))
			return 0;
		if (kind >= C64_LIBM_ATAN2 && kind <= C64_LIBM_FMA) {
			b = read_dreg(c, 1);
			if (!isfinite(b))
				return 0;
		}
		if (kind == C64_LIBM_FMA) {
			d = read_dreg(c, 2);
			if (!isfinite(d))
				return 0;
		}
		int saved_errno = errno;
		errno = 0;
		switch (kind) {
		case C64_LIBM_SIN: r = sin(a); break;
		case C64_LIBM_COS: r = cos(a); break;
		case C64_LIBM_TAN: r = tan(a); break;
		case C64_LIBM_ASIN: r = asin(a); break;
		case C64_LIBM_ACOS: r = acos(a); break;
		case C64_LIBM_ATAN: r = atan(a); break;
		case C64_LIBM_SINH: r = sinh(a); break;
		case C64_LIBM_COSH: r = cosh(a); break;
		case C64_LIBM_TANH: r = tanh(a); break;
		case C64_LIBM_ASINH: r = asinh(a); break;
		case C64_LIBM_ACOSH: r = acosh(a); break;
		case C64_LIBM_ATANH: r = atanh(a); break;
		case C64_LIBM_EXP: r = exp(a); break;
		case C64_LIBM_EXP2: r = exp2(a); break;
		case C64_LIBM_EXP10: r = exp10(a); break;
		case C64_LIBM_J0: r = j0(a); break;
		case C64_LIBM_J1: r = j1(a); break;
		case C64_LIBM_Y0: r = y0(a); break;
		case C64_LIBM_Y1: r = y1(a); break;
		case C64_LIBM_JN: r = jn((int32_t)x0, a); break;
		case C64_LIBM_YN: r = yn((int32_t)x0, a); break;
		case C64_LIBM_EXPM1: r = expm1(a); break;
		case C64_LIBM_LOG: r = log(a); break;
		case C64_LIBM_LOG2: r = log2(a); break;
		case C64_LIBM_LOG10: r = log10(a); break;
		case C64_LIBM_LOG1P: r = log1p(a); break;
		case C64_LIBM_SQRT: r = sqrt(a); break;
		case C64_LIBM_CBRT: r = cbrt(a); break;
		case C64_LIBM_ERF: r = erf(a); break;
		case C64_LIBM_ERFC: r = erfc(a); break;
		case C64_LIBM_TGAMMA: r = tgamma(a); break;
		case C64_LIBM_FLOOR: r = floor(a); break;
		case C64_LIBM_CEIL: r = ceil(a); break;
		case C64_LIBM_TRUNC: r = trunc(a); break;
		case C64_LIBM_ROUND: r = round(a); break;
		case C64_LIBM_RINT: r = rint(a); break;
		case C64_LIBM_NEARBYINT: r = nearbyint(a); break;
		case C64_LIBM_ATAN2: r = atan2(a, b); break;
		case C64_LIBM_POW: r = pow(a, b); break;
		case C64_LIBM_HYPOT: r = hypot(a, b); break;
		case C64_LIBM_FMOD: r = fmod(a, b); break;
		case C64_LIBM_REMAINDER: r = remainder(a, b); break;
		case C64_LIBM_COPYSIGN: r = copysign(a, b); break;
		case C64_LIBM_FMA: r = fma(a, b, d); break;
		case C64_LIBM_LDEXP: r = ldexp(a, (int)(int32_t)x0); break;
		case C64_LIBM_SCALBN: r = scalbn(a, (int)(int32_t)x0); break;
		default: errno = saved_errno; return 0;
		}
		int err = errno;
		errno = saved_errno;
		if (!isfinite(r) || err != 0)
			return 0;
		write_dreg(c, 0, r);
		return 1;
	}
	float a = read_sreg(c, 0), b = 0.0f, d = 0.0f, r = 0.0f;
	if (!isfinite(a))
		return 0;
	if (kind >= C64_LIBM_ATAN2F && kind <= C64_LIBM_FMAF) {
		b = read_sreg(c, 1);
		if (!isfinite(b))
			return 0;
	}
	if (kind == C64_LIBM_FMAF) {
		d = read_sreg(c, 2);
		if (!isfinite(d))
			return 0;
	}
	int saved_errno = errno;
	errno = 0;
	switch (kind) {
	case C64_LIBM_SINF: r = sinf(a); break;
	case C64_LIBM_COSF: r = cosf(a); break;
	case C64_LIBM_TANF: r = tanf(a); break;
	case C64_LIBM_ASINF: r = asinf(a); break;
	case C64_LIBM_ACOSF: r = acosf(a); break;
	case C64_LIBM_ATANF: r = atanf(a); break;
	case C64_LIBM_SINHF: r = sinhf(a); break;
	case C64_LIBM_COSHF: r = coshf(a); break;
	case C64_LIBM_TANHF: r = tanhf(a); break;
	case C64_LIBM_ASINHF: r = asinhf(a); break;
	case C64_LIBM_ACOSHF: r = acoshf(a); break;
	case C64_LIBM_ATANHF: r = atanhf(a); break;
	case C64_LIBM_EXPF: r = expf(a); break;
	case C64_LIBM_EXP2F: r = exp2f(a); break;
	case C64_LIBM_EXP10F: r = exp10f(a); break;
	case C64_LIBM_J0F: r = j0f(a); break;
	case C64_LIBM_J1F: r = j1f(a); break;
	case C64_LIBM_Y0F: r = y0f(a); break;
	case C64_LIBM_Y1F: r = y1f(a); break;
	case C64_LIBM_JNF: r = jnf((int32_t)x0, a); break;
	case C64_LIBM_YNF: r = ynf((int32_t)x0, a); break;
	case C64_LIBM_EXPM1F: r = expm1f(a); break;
	case C64_LIBM_LOGF: r = logf(a); break;
	case C64_LIBM_LOG2F: r = log2f(a); break;
	case C64_LIBM_LOG10F: r = log10f(a); break;
	case C64_LIBM_LOG1PF: r = log1pf(a); break;
	case C64_LIBM_SQRTF: r = sqrtf(a); break;
	case C64_LIBM_CBRTF: r = cbrtf(a); break;
	case C64_LIBM_ERFF: r = erff(a); break;
	case C64_LIBM_ERFCF: r = erfcf(a); break;
	case C64_LIBM_TGAMMAF: r = tgammaf(a); break;
	case C64_LIBM_FLOORF: r = floorf(a); break;
	case C64_LIBM_CEILF: r = ceilf(a); break;
	case C64_LIBM_TRUNCF: r = truncf(a); break;
	case C64_LIBM_ROUNDF: r = roundf(a); break;
	case C64_LIBM_RINTF: r = rintf(a); break;
	case C64_LIBM_NEARBYINTF: r = nearbyintf(a); break;
	case C64_LIBM_ATAN2F: r = atan2f(a, b); break;
	case C64_LIBM_POWF: r = powf(a, b); break;
	case C64_LIBM_HYPOTF: r = hypotf(a, b); break;
	case C64_LIBM_FMODF: r = fmodf(a, b); break;
	case C64_LIBM_REMAINDERF: r = remainderf(a, b); break;
	case C64_LIBM_COPYSIGNF: r = copysignf(a, b); break;
	case C64_LIBM_FMAF: r = fmaf(a, b, d); break;
	case C64_LIBM_LDEXPF: r = ldexpf(a, (int)(int32_t)x0); break;
	case C64_LIBM_SCALBNF: r = scalbnf(a, (int)(int32_t)x0); break;
	default: errno = saved_errno; return 0;
	}
	int err = errno;
	errno = saved_errno;
	if (!isfinite(r) || err != 0)
		return 0;
	write_sreg(c, 0, r);
	return 1;
}

const c64_libm_fn *c64_native_libm_table(void) {
	static const c64_libm_fn table[] = {
		[C64_LIBM_SIN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sin,
		[C64_LIBM_COS - C64_LIBM_FIRST] = (c64_libm_fn)cos,
		[C64_LIBM_TAN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tan,
		[C64_LIBM_ASIN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_asin,
		[C64_LIBM_ACOS - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_acos,
		[C64_LIBM_ATAN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atan,
		[C64_LIBM_SINH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sinh,
		[C64_LIBM_COSH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_cosh,
		[C64_LIBM_TANH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tanh,
		[C64_LIBM_ASINH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_asinh,
		[C64_LIBM_ACOSH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_acosh,
		[C64_LIBM_ATANH - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atanh,
		[C64_LIBM_EXP - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_exp,
		[C64_LIBM_EXP2 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_exp2,
		[C64_LIBM_EXP10 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_exp10,
		[C64_LIBM_J0 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_j0,
		[C64_LIBM_J1 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_j1,
		[C64_LIBM_Y0 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_y0,
		[C64_LIBM_Y1 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_y1,
		[C64_LIBM_JN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_jn,
		[C64_LIBM_YN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_yn,
		[C64_LIBM_EXPM1 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_expm1,
		[C64_LIBM_LOG - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log,
		[C64_LIBM_LOG2 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log2,
		[C64_LIBM_LOG10 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log10,
		[C64_LIBM_LOG1P - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log1p,
		[C64_LIBM_SQRT - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sqrt,
		[C64_LIBM_CBRT - C64_LIBM_FIRST] = (c64_libm_fn)cbrt,
		[C64_LIBM_ERF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_erf,
		[C64_LIBM_ERFC - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_erfc,
		[C64_LIBM_TGAMMA - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tgamma,
		[C64_LIBM_FLOOR - C64_LIBM_FIRST] = (c64_libm_fn)floor,
		[C64_LIBM_CEIL - C64_LIBM_FIRST] = (c64_libm_fn)ceil,
		[C64_LIBM_TRUNC - C64_LIBM_FIRST] = (c64_libm_fn)trunc,
		[C64_LIBM_ROUND - C64_LIBM_FIRST] = (c64_libm_fn)round,
		[C64_LIBM_RINT - C64_LIBM_FIRST] = (c64_libm_fn)rint,
		[C64_LIBM_NEARBYINT - C64_LIBM_FIRST] = (c64_libm_fn)nearbyint,
		[C64_LIBM_ATAN2 - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atan2,
		[C64_LIBM_POW - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_pow,
		[C64_LIBM_HYPOT - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_hypot,
		[C64_LIBM_FMOD - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_fmod,
		[C64_LIBM_REMAINDER - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_remainder,
		[C64_LIBM_COPYSIGN - C64_LIBM_FIRST] = (c64_libm_fn)copysign,
		[C64_LIBM_FMA - C64_LIBM_FIRST] = (c64_libm_fn)fma,
		[C64_LIBM_LDEXP - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_ldexp,
		[C64_LIBM_SCALBN - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_scalbn,
		[C64_LIBM_SINF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sinf,
		[C64_LIBM_COSF - C64_LIBM_FIRST] = (c64_libm_fn)cosf,
		[C64_LIBM_TANF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tanf,
		[C64_LIBM_ASINF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_asinf,
		[C64_LIBM_ACOSF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_acosf,
		[C64_LIBM_ATANF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atanf,
		[C64_LIBM_SINHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sinhf,
		[C64_LIBM_COSHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_coshf,
		[C64_LIBM_TANHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tanhf,
		[C64_LIBM_ASINHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_asinhf,
		[C64_LIBM_ACOSHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_acoshf,
		[C64_LIBM_ATANHF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atanhf,
		[C64_LIBM_EXPF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_expf,
		[C64_LIBM_EXP2F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_exp2f,
		[C64_LIBM_EXP10F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_exp10f,
		[C64_LIBM_J0F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_j0f,
		[C64_LIBM_J1F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_j1f,
		[C64_LIBM_Y0F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_y0f,
		[C64_LIBM_Y1F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_y1f,
		[C64_LIBM_JNF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_jnf,
		[C64_LIBM_YNF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_ynf,
		[C64_LIBM_EXPM1F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_expm1f,
		[C64_LIBM_LOGF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_logf,
		[C64_LIBM_LOG2F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log2f,
		[C64_LIBM_LOG10F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log10f,
		[C64_LIBM_LOG1PF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_log1pf,
		[C64_LIBM_SQRTF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_sqrtf,
		[C64_LIBM_CBRTF - C64_LIBM_FIRST] = (c64_libm_fn)cbrtf,
		[C64_LIBM_ERFF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_erff,
		[C64_LIBM_ERFCF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_erfcf,
		[C64_LIBM_TGAMMAF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_tgammaf,
		[C64_LIBM_FLOORF - C64_LIBM_FIRST] = (c64_libm_fn)floorf,
		[C64_LIBM_CEILF - C64_LIBM_FIRST] = (c64_libm_fn)ceilf,
		[C64_LIBM_TRUNCF - C64_LIBM_FIRST] = (c64_libm_fn)truncf,
		[C64_LIBM_ROUNDF - C64_LIBM_FIRST] = (c64_libm_fn)roundf,
		[C64_LIBM_RINTF - C64_LIBM_FIRST] = (c64_libm_fn)rintf,
		[C64_LIBM_NEARBYINTF - C64_LIBM_FIRST] = (c64_libm_fn)nearbyintf,
		[C64_LIBM_ATAN2F - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_atan2f,
		[C64_LIBM_POWF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_powf,
		[C64_LIBM_HYPOTF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_hypotf,
		[C64_LIBM_FMODF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_fmodf,
		[C64_LIBM_REMAINDERF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_remainderf,
		[C64_LIBM_COPYSIGNF - C64_LIBM_FIRST] = (c64_libm_fn)copysignf,
		[C64_LIBM_FMAF - C64_LIBM_FIRST] = (c64_libm_fn)fmaf,
		[C64_LIBM_LDEXPF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_ldexpf,
		[C64_LIBM_SCALBNF - C64_LIBM_FIRST] = (c64_libm_fn)c64_libm_scalbnf,
	};
	static_assert(sizeof(table) / sizeof(*table) == C64_LIBM_LAST - C64_LIBM_FIRST + 1);
	return table;
}

/* Stage every lane before committing v0 so fallback sees the original arguments. */
static bool vector_double(c64_guest_context *ctx, double (*unary)(double),
						double (*binary)(double, double)) {
	double a[2], b[2];
	memcpy(a, &ctx->v[0], sizeof(a));
	memcpy(b, &ctx->v[1], sizeof(b));
	for (unsigned i = 0; i < 2; ++i)
		if (!isfinite(a[i]) || (binary && !isfinite(b[i])))
			return false;
	int saved_errno = errno;
	for (unsigned i = 0; i < 2; ++i) {
		a[i] = binary ? binary(a[i], b[i]) : unary(a[i]);
		if (!isfinite(a[i])) {
			errno = saved_errno;
			return false;
		}
	}
	errno = saved_errno;
	memcpy(&ctx->v[0], a, sizeof(a));
	return true;
}

static bool vector_float(c64_guest_context *ctx, float (*unary)(float),
						float (*binary)(float, float)) {
	float a[4], b[4];
	memcpy(a, &ctx->v[0], sizeof(a));
	memcpy(b, &ctx->v[1], sizeof(b));
	for (unsigned i = 0; i < 4; ++i)
		if (!isfinite(a[i]) || (binary && !isfinite(b[i])))
			return false;
	int saved_errno = errno;
	for (unsigned i = 0; i < 4; ++i) {
		a[i] = binary ? binary(a[i], b[i]) : unary(a[i]);
		if (!isfinite(a[i])) {
			errno = saved_errno;
			return false;
		}
	}
	errno = saved_errno;
	memcpy(&ctx->v[0], a, sizeof(a));
	return true;
}

static bool vector_float2(c64_guest_context *ctx, float (*unary)(float),
						float (*binary)(float, float)) {
	float a[2], b[2];
	memcpy(a, &ctx->v[0], sizeof(a));
	memcpy(b, &ctx->v[1], sizeof(b));
	for (unsigned i = 0; i < 2; ++i)
		if (!isfinite(a[i]) || (binary && !isfinite(b[i])))
			return false;
	int saved_errno = errno;
	for (unsigned i = 0; i < 2; ++i) {
		a[i] = binary ? binary(a[i], b[i]) : unary(a[i]);
		if (!isfinite(a[i])) {
			errno = saved_errno;
			return false;
		}
	}
	errno = saved_errno;
	uint64_t bits[2] = {0, 0};
	memcpy(&bits[0], a, sizeof(a));
	memcpy(&ctx->v[0], bits, sizeof(bits));
	return true;
}

bool c64_thunk_dispatch_libmvec(c64_guest_context *ctx, c64_libc_kind kind) {
	if (ctx->fpcr != 0)
		return false;
	switch (kind) {
#define C64_MV_UNARY(id, fn) \
	case C64_LIBMVEC_##id: return vector_double(ctx, fn, nullptr); \
	case C64_LIBMVEC_##id##F: return vector_float(ctx, fn##f, nullptr); \
	case C64_LIBMVEC_##id##F2: return vector_float2(ctx, fn##f, nullptr);
#define C64_MV_BINARY(id, fn) \
	case C64_LIBMVEC_##id: return vector_double(ctx, nullptr, fn); \
	case C64_LIBMVEC_##id##F: return vector_float(ctx, nullptr, fn##f); \
	case C64_LIBMVEC_##id##F2: return vector_float2(ctx, nullptr, fn##f);
#include "core/vm/libmvec.def"
#undef C64_MV_UNARY
#undef C64_MV_BINARY
	default: return false;
	}
}

uint64_t c64_thunk_dispatch_sincos_time(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
									uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
									c64_libc_kind kind) {
	(void)x2;
	switch (kind) {
	case C64_LIBC_CLOCK_GETTIME: {
		if (!vm->wall_clock || !x1 || (int32_t)x0 < 0)
			return 0;
		uint8_t *dst = nullptr;
		if (x1 < c64_vm_aperture(vm) - sizeof(struct timespec) &&
			(x1 >> 12) == ((x1 + sizeof(struct timespec) - 1) >> 12) &&
			(perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
			dst = (uint8_t *)(bias + x1);
		} else {
			c64_thunk_range ts;
			if (!c64_thunk_validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
				return 0;
			dst = ts.host;
		}
		if (((uintptr_t)dst & (_Alignof(struct timespec) - 1)) == 0) {
			if (clock_gettime((clockid_t)(int32_t)x0, (struct timespec *)(void *)dst) != 0)
				return 0;
		} else {
			struct timespec now;
			if (clock_gettime((clockid_t)(int32_t)x0, &now) != 0)
				return 0;
			memcpy(dst, &now, sizeof(now));
		}
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_CLOCK_GETRES: {
		if (!vm->wall_clock || (int32_t)x0 < 0)
			return 0;
		struct timespec res;
		if (clock_getres((clockid_t)(int32_t)x0, &res) != 0)
			return 0;
		if (x1) {
			c64_thunk_range ts;
			if (!c64_thunk_validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
				return 0;
			memcpy(ts.host, &res, sizeof(res));
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_GETTIMEOFDAY: {
		if (!vm->wall_clock)
			return 0;
		struct timeval tv;
		struct timezone tz;
		if (gettimeofday(&tv, &tz) != 0)
			return 0;
		c64_thunk_range rtv = {0}, rtz = {0};
		if (x0 && (!c64_thunk_validate_range(vm, perm, bias, x0, sizeof(tv), true, &rtv) || !rtv.host))
			return 0;
		if (x1 && (!c64_thunk_validate_range(vm, perm, bias, x1, sizeof(tz), true, &rtz) || !rtz.host))
			return 0;
		if (x0)
			memcpy(rtv.host, &tv, sizeof(tv));
		if (x1)
			memcpy(rtz.host, &tz, sizeof(tz));
		if ((x0 || x1) && f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_LGAMMA_R:
	case C64_LIBC_LGAMMAF_R: {
		if (f->ctx->fpcr != 0 || c64_vm_strict_fp(vm))
			return 0;
		int sign;
		void *dst = c64_thunk_g2h(f, x0, sizeof(sign), true);
		if (!dst)
			return 0;
		int saved_errno = errno;
		errno = 0;
		if (kind == C64_LIBC_LGAMMA_R) {
			double a = read_dreg(f->ctx, 0);
			if (!isfinite(a)) {
				errno = saved_errno;
				return 0;
			}
			double r = lgamma_r(a, &sign);
			int err = errno;
			errno = saved_errno;
			if (!isfinite(r) || err != 0)
				return 0;
			write_dreg(f->ctx, 0, r);
		} else {
			float a = read_sreg(f->ctx, 0);
			if (!isfinite(a)) {
				errno = saved_errno;
				return 0;
			}
			float r = lgammaf_r(a, &sign);
			int err = errno;
			errno = saved_errno;
			if (!isfinite(r) || err != 0)
				return 0;
			write_sreg(f->ctx, 0, r);
		}
		memcpy(dst, &sign, sizeof(sign));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_SINCOS: {
		if (f->ctx->fpcr != 0 || c64_vm_strict_fp(vm))
			return 0;
		double a = read_dreg(f->ctx, 0);
		if (!isfinite(a) || !x0 || !x1)
			return 0;
		void *rs = nullptr, *rc = nullptr;
		uint64_t ap = c64_vm_aperture(vm);
		if (perm && x0 < ap - sizeof(double) && x1 < ap - sizeof(double) &&
			(x0 >> 12) == ((x0 + sizeof(double) - 1u) >> 12) &&
			(x1 >> 12) == ((x1 + sizeof(double) - 1u) >> 12) &&
			(perm[x0 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
			(perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
			rs = (void *)(bias + x0);
			rc = (void *)(bias + x1);
		} else {
			rs = c64_thunk_g2h(f, x0, sizeof(double), true);
			rc = rs ? c64_thunk_g2h(f, x1, sizeof(double), true) : nullptr;
			if (!rc)
				return 0;
		}
		double sv = sin(a), cv = cos(a);
		if (!isfinite(sv) || !isfinite(cv))
			return 0;
		memcpy(rs, &sv, sizeof(sv));
		memcpy(rc, &cv, sizeof(cv));
		if (f->reservation && ((c64_reservation *)f->reservation)->size)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_SINCOSF: {
		if (f->ctx->fpcr != 0 || c64_vm_strict_fp(vm))
			return 0;
		float a = read_sreg(f->ctx, 0);
		if (!isfinite(a) || !x0 || !x1)
			return 0;
		void *rs = nullptr, *rc = nullptr;
		uint64_t ap = c64_vm_aperture(vm);
		if (perm && x0 < ap - sizeof(float) && x1 < ap - sizeof(float) &&
			(x0 >> 12) == ((x0 + sizeof(float) - 1u) >> 12) &&
			(x1 >> 12) == ((x1 + sizeof(float) - 1u) >> 12) &&
			(perm[x0 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
			(perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
			rs = (void *)(bias + x0);
			rc = (void *)(bias + x1);
		} else {
			rs = c64_thunk_g2h(f, x0, sizeof(float), true);
			rc = rs ? c64_thunk_g2h(f, x1, sizeof(float), true) : nullptr;
			if (!rc)
				return 0;
		}
		float sv = sinf(a), cv = cosf(a);
		if (!isfinite(sv) || !isfinite(cv))
			return 0;
		memcpy(rs, &sv, sizeof(sv));
		memcpy(rc, &cv, sizeof(cv));
		if (f->reservation && ((c64_reservation *)f->reservation)->size)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	default:
		return 0;
	}
}
