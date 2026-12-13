#define _GNU_SOURCE
#include "craft64/thunk.h"
#include "executor/executor.h"
#include "jit/rv64/abi.h"
#include "loader/host_thunk.h"
#include "vm/vm.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

static bool pages_readable(const uint8_t *perm, uint64_t addr, uint64_t n) {
	if (!n)
		return true;
	if (addr >= C64_APERTURE || n > C64_APERTURE - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t p = first; p <= last; ++p)
		if (!(perm[p] & C64_PERM_READ))
			return false;
	return true;
}

static bool pages_writable(const uint8_t *perm, uint64_t addr, uint64_t n) {
	if (!n)
		return true;
	if (addr >= C64_APERTURE || n > C64_APERTURE - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t p = first; p <= last; ++p)
		if ((perm[p] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
			(C64_PERM_READ | C64_PERM_WRITE))
			return false;
	return true;
}

typedef struct {
	uint8_t *host;
	size_t first_idx;
} thunk_range;

static bool validate_range(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t n, bool write, thunk_range *out) {
	out->host = nullptr;
	out->first_idx = 0;
	if (!n)
		return true;
	if (n - 1 > UINT64_MAX - addr)
		return false;
	if (addr < C64_APERTURE && n <= C64_APERTURE - addr) {
		if (write ? !pages_writable(perm, addr, n) : !pages_readable(perm, addr, n))
			return false;
		out->host = (uint8_t *)(bias + addr);
		return true;
	}
	uint64_t first_num = addr >> 12, last_num = (addr + n - 1) >> 12;
	uint64_t count64 = last_num - first_num + 1;
	if (count64 > vm->count)
		return false;
	size_t count = (size_t)count64;
	size_t idx = c64_page_position(vm, first_num);
	if (idx + count > vm->count)
		return false;
	uint8_t *base = nullptr;
	bool contiguous = true;
	for (size_t i = 0; i < count; ++i) {
		c64_page *p = vm->pages[idx + i];
		if (p->number != first_num + i)
			return false;
		if (write) {
			if ((p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE ||
				c64_page_aliased(p) || !c64_page_materialize(vm, p))
				return false;
		} else if (!(p->permissions & C64_PERM_READ)) {
			return false;
		}
		uint8_t *data = c64_page_data(vm, p);
		if (!i)
			base = data;
		else if (contiguous && data != base + i * C64_PAGE_SIZE)
			contiguous = false;
	}
	out->first_idx = idx;
	if (contiguous)
		out->host = base + (addr & (C64_PAGE_SIZE - 1));
	return true;
}

static inline const uint8_t *readable_page_ptr(c64_vm *vm, const uint8_t *perm, uintptr_t bias,
												uint64_t addr) {
	if (addr < C64_APERTURE)
		return (perm[addr >> 12] & C64_PERM_READ) ? (const uint8_t *)(bias + addr) : nullptr;
	c64_page *p = c64_translate_page(vm, addr >> 12);
	if (!p || !(p->permissions & C64_PERM_READ))
		return nullptr;
	return c64_page_data(vm, p) + (addr & (C64_PAGE_SIZE - 1));
}

static bool guest_cstr_len(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t *len_out) {
	uint64_t cur = addr;
	for (;;) {
		const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
		if (!p)
			return false;
		size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
		const uint8_t *z = memchr(p, 0, chunk);
		if (z) {
			*len_out = (cur - addr) + (uint64_t)(size_t)(z - p);
			return true;
		}
		if ((uint64_t)chunk > UINT64_MAX - cur)
			return false;
		cur += chunk;
	}
}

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

static uint64_t dispatch_libm(c64_guest_context *c, uint64_t x0, c64_libc_kind kind) {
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
		case C64_LIBM_EXPM1: r = expm1(a); break;
		case C64_LIBM_LOG: r = log(a); break;
		case C64_LIBM_LOG2: r = log2(a); break;
		case C64_LIBM_LOG10: r = log10(a); break;
		case C64_LIBM_LOG1P: r = log1p(a); break;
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
		default: return 0;
		}
		if (!isfinite(r))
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
	case C64_LIBM_EXPM1F: r = expm1f(a); break;
	case C64_LIBM_LOGF: r = logf(a); break;
	case C64_LIBM_LOG2F: r = log2f(a); break;
	case C64_LIBM_LOG10F: r = log10f(a); break;
	case C64_LIBM_LOG1PF: r = log1pf(a); break;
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
	default: return 0;
	}
	if (!isfinite(r))
		return 0;
	write_sreg(c, 0, r);
	return 1;
}

const c64_libm_fn *c64_native_libm_table(void) {
	static const c64_libm_fn table[] = {
		[C64_LIBM_SIN - C64_LIBM_FIRST] = (c64_libm_fn)sin,
		[C64_LIBM_COS - C64_LIBM_FIRST] = (c64_libm_fn)cos,
		[C64_LIBM_TAN - C64_LIBM_FIRST] = (c64_libm_fn)tan,
		[C64_LIBM_ASIN - C64_LIBM_FIRST] = (c64_libm_fn)asin,
		[C64_LIBM_ACOS - C64_LIBM_FIRST] = (c64_libm_fn)acos,
		[C64_LIBM_ATAN - C64_LIBM_FIRST] = (c64_libm_fn)atan,
		[C64_LIBM_SINH - C64_LIBM_FIRST] = (c64_libm_fn)sinh,
		[C64_LIBM_COSH - C64_LIBM_FIRST] = (c64_libm_fn)cosh,
		[C64_LIBM_TANH - C64_LIBM_FIRST] = (c64_libm_fn)tanh,
		[C64_LIBM_ASINH - C64_LIBM_FIRST] = (c64_libm_fn)asinh,
		[C64_LIBM_ACOSH - C64_LIBM_FIRST] = (c64_libm_fn)acosh,
		[C64_LIBM_ATANH - C64_LIBM_FIRST] = (c64_libm_fn)atanh,
		[C64_LIBM_EXP - C64_LIBM_FIRST] = (c64_libm_fn)exp,
		[C64_LIBM_EXP2 - C64_LIBM_FIRST] = (c64_libm_fn)exp2,
		[C64_LIBM_EXPM1 - C64_LIBM_FIRST] = (c64_libm_fn)expm1,
		[C64_LIBM_LOG - C64_LIBM_FIRST] = (c64_libm_fn)log,
		[C64_LIBM_LOG2 - C64_LIBM_FIRST] = (c64_libm_fn)log2,
		[C64_LIBM_LOG10 - C64_LIBM_FIRST] = (c64_libm_fn)log10,
		[C64_LIBM_LOG1P - C64_LIBM_FIRST] = (c64_libm_fn)log1p,
		[C64_LIBM_CBRT - C64_LIBM_FIRST] = (c64_libm_fn)cbrt,
		[C64_LIBM_ERF - C64_LIBM_FIRST] = (c64_libm_fn)erf,
		[C64_LIBM_ERFC - C64_LIBM_FIRST] = (c64_libm_fn)erfc,
		[C64_LIBM_TGAMMA - C64_LIBM_FIRST] = (c64_libm_fn)tgamma,
		[C64_LIBM_FLOOR - C64_LIBM_FIRST] = (c64_libm_fn)floor,
		[C64_LIBM_CEIL - C64_LIBM_FIRST] = (c64_libm_fn)ceil,
		[C64_LIBM_TRUNC - C64_LIBM_FIRST] = (c64_libm_fn)trunc,
		[C64_LIBM_ROUND - C64_LIBM_FIRST] = (c64_libm_fn)round,
		[C64_LIBM_RINT - C64_LIBM_FIRST] = (c64_libm_fn)rint,
		[C64_LIBM_NEARBYINT - C64_LIBM_FIRST] = (c64_libm_fn)nearbyint,
		[C64_LIBM_ATAN2 - C64_LIBM_FIRST] = (c64_libm_fn)atan2,
		[C64_LIBM_POW - C64_LIBM_FIRST] = (c64_libm_fn)pow,
		[C64_LIBM_HYPOT - C64_LIBM_FIRST] = (c64_libm_fn)hypot,
		[C64_LIBM_FMOD - C64_LIBM_FIRST] = (c64_libm_fn)fmod,
		[C64_LIBM_REMAINDER - C64_LIBM_FIRST] = (c64_libm_fn)remainder,
		[C64_LIBM_COPYSIGN - C64_LIBM_FIRST] = (c64_libm_fn)copysign,
		[C64_LIBM_FMA - C64_LIBM_FIRST] = (c64_libm_fn)fma,
		[C64_LIBM_LDEXP - C64_LIBM_FIRST] = (c64_libm_fn)ldexp,
		[C64_LIBM_SCALBN - C64_LIBM_FIRST] = (c64_libm_fn)scalbn,
		[C64_LIBM_SINF - C64_LIBM_FIRST] = (c64_libm_fn)sinf,
		[C64_LIBM_COSF - C64_LIBM_FIRST] = (c64_libm_fn)cosf,
		[C64_LIBM_TANF - C64_LIBM_FIRST] = (c64_libm_fn)tanf,
		[C64_LIBM_ASINF - C64_LIBM_FIRST] = (c64_libm_fn)asinf,
		[C64_LIBM_ACOSF - C64_LIBM_FIRST] = (c64_libm_fn)acosf,
		[C64_LIBM_ATANF - C64_LIBM_FIRST] = (c64_libm_fn)atanf,
		[C64_LIBM_SINHF - C64_LIBM_FIRST] = (c64_libm_fn)sinhf,
		[C64_LIBM_COSHF - C64_LIBM_FIRST] = (c64_libm_fn)coshf,
		[C64_LIBM_TANHF - C64_LIBM_FIRST] = (c64_libm_fn)tanhf,
		[C64_LIBM_ASINHF - C64_LIBM_FIRST] = (c64_libm_fn)asinhf,
		[C64_LIBM_ACOSHF - C64_LIBM_FIRST] = (c64_libm_fn)acoshf,
		[C64_LIBM_ATANHF - C64_LIBM_FIRST] = (c64_libm_fn)atanhf,
		[C64_LIBM_EXPF - C64_LIBM_FIRST] = (c64_libm_fn)expf,
		[C64_LIBM_EXP2F - C64_LIBM_FIRST] = (c64_libm_fn)exp2f,
		[C64_LIBM_EXPM1F - C64_LIBM_FIRST] = (c64_libm_fn)expm1f,
		[C64_LIBM_LOGF - C64_LIBM_FIRST] = (c64_libm_fn)logf,
		[C64_LIBM_LOG2F - C64_LIBM_FIRST] = (c64_libm_fn)log2f,
		[C64_LIBM_LOG10F - C64_LIBM_FIRST] = (c64_libm_fn)log10f,
		[C64_LIBM_LOG1PF - C64_LIBM_FIRST] = (c64_libm_fn)log1pf,
		[C64_LIBM_CBRTF - C64_LIBM_FIRST] = (c64_libm_fn)cbrtf,
		[C64_LIBM_ERFF - C64_LIBM_FIRST] = (c64_libm_fn)erff,
		[C64_LIBM_ERFCF - C64_LIBM_FIRST] = (c64_libm_fn)erfcf,
		[C64_LIBM_TGAMMAF - C64_LIBM_FIRST] = (c64_libm_fn)tgammaf,
		[C64_LIBM_FLOORF - C64_LIBM_FIRST] = (c64_libm_fn)floorf,
		[C64_LIBM_CEILF - C64_LIBM_FIRST] = (c64_libm_fn)ceilf,
		[C64_LIBM_TRUNCF - C64_LIBM_FIRST] = (c64_libm_fn)truncf,
		[C64_LIBM_ROUNDF - C64_LIBM_FIRST] = (c64_libm_fn)roundf,
		[C64_LIBM_RINTF - C64_LIBM_FIRST] = (c64_libm_fn)rintf,
		[C64_LIBM_NEARBYINTF - C64_LIBM_FIRST] = (c64_libm_fn)nearbyintf,
		[C64_LIBM_ATAN2F - C64_LIBM_FIRST] = (c64_libm_fn)atan2f,
		[C64_LIBM_POWF - C64_LIBM_FIRST] = (c64_libm_fn)powf,
		[C64_LIBM_HYPOTF - C64_LIBM_FIRST] = (c64_libm_fn)hypotf,
		[C64_LIBM_FMODF - C64_LIBM_FIRST] = (c64_libm_fn)fmodf,
		[C64_LIBM_REMAINDERF - C64_LIBM_FIRST] = (c64_libm_fn)remainderf,
		[C64_LIBM_COPYSIGNF - C64_LIBM_FIRST] = (c64_libm_fn)copysignf,
		[C64_LIBM_FMAF - C64_LIBM_FIRST] = (c64_libm_fn)fmaf,
		[C64_LIBM_LDEXPF - C64_LIBM_FIRST] = (c64_libm_fn)ldexpf,
		[C64_LIBM_SCALBNF - C64_LIBM_FIRST] = (c64_libm_fn)scalbnf,
	};
	static_assert(sizeof(table) / sizeof(*table) == C64_LIBM_LAST - C64_LIBM_FIRST + 1);
	return table;
}

uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind) {
	if (kind >= C64_THUNK_HOST_BASE)
		return c64_host_thunk_dispatch(f, (uint16_t)kind);
	if (kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST)
		return dispatch_libm(f->ctx, x0, (c64_libc_kind)kind);
	c64_vm *vm = f->vm;
	const uint8_t *perm = vm->direct.permissions;
	if (!perm)
		return 0;
	uintptr_t bias = f->bias;
	switch ((c64_libc_kind)kind) {
	case C64_LIBC_MEMCPY_CHK:
	case C64_LIBC_MEMMOVE_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		kind = (c64_libc_kind)kind == C64_LIBC_MEMCPY_CHK ? C64_LIBC_MEMCPY : C64_LIBC_MEMMOVE;
		[[fallthrough]];
	case C64_LIBC_MEMCPY:
	case C64_LIBC_MEMMOVE: {
		thunk_range dst, src;
		if (!validate_range(vm, perm, bias, x0, x2, true, &dst) ||
			!validate_range(vm, perm, bias, x1, x2, false, &src))
			return 0;
		if (x2) {
			if (dst.host && src.host) {
				if ((c64_libc_kind)kind == C64_LIBC_MEMCPY &&
					(dst.host + x2 <= src.host || src.host + x2 <= dst.host))
					memcpy(dst.host, src.host, (size_t)x2);
				else
					memmove(dst.host, src.host, (size_t)x2);
			} else if (x0 != x1) {
				bool backward = x0 > x1 && x0 - x1 < x2;
				if (backward) {
					uint64_t rem = x2;
					uint64_t dst_end = x0 + x2;
					uint64_t src_end = x1 + x2;
					size_t di = dst.host ? 0
										: dst.first_idx + (size_t)(((dst_end - 1) >> 12) - (x0 >> 12));
					size_t si = src.host ? 0
										: src.first_idx + (size_t)(((src_end - 1) >> 12) - (x1 >> 12));
					size_t doff = (size_t)((dst_end - 1) & (C64_PAGE_SIZE - 1)) + 1u;
					size_t soff = (size_t)((src_end - 1) & (C64_PAGE_SIZE - 1)) + 1u;
					uint8_t *dp = dst.host ? dst.host + x2 : nullptr;
					const uint8_t *sp = src.host ? src.host + x2 : nullptr;
					while (rem) {
						size_t dc = dp ? (size_t)rem : doff;
						size_t sc = sp ? (size_t)rem : soff;
						size_t chunk = dc < sc ? dc : sc;
						if ((uint64_t)chunk > rem)
							chunk = (size_t)rem;
						if (dp)
							dp -= chunk;
						else
							doff -= chunk;
						if (sp)
							sp -= chunk;
						else
							soff -= chunk;
						uint8_t *dcur = dp ? dp : c64_page_data(vm, vm->pages[di]) + doff;
						const uint8_t *scur = sp ? sp : c64_page_data(vm, vm->pages[si]) + soff;
						memmove(dcur, scur, chunk);
						rem -= chunk;
						if (!dp && !doff && rem) {
							doff = C64_PAGE_SIZE;
							--di;
						}
						if (!sp && !soff && rem) {
							soff = C64_PAGE_SIZE;
							--si;
						}
					}
				} else {
					uint64_t rem = x2;
					size_t di = dst.first_idx, si = src.first_idx;
					size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
					size_t soff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
					uint8_t *dp = dst.host;
					const uint8_t *sp = src.host;
					while (rem) {
						size_t dc = dp ? (size_t)rem : C64_PAGE_SIZE - doff;
						size_t sc = sp ? (size_t)rem : C64_PAGE_SIZE - soff;
						size_t chunk = dc < sc ? dc : sc;
						if ((uint64_t)chunk > rem)
							chunk = (size_t)rem;
						uint8_t *dcur = dp ? dp : c64_page_data(vm, vm->pages[di]) + doff;
						const uint8_t *scur = sp ? sp : c64_page_data(vm, vm->pages[si]) + soff;
						memmove(dcur, scur, chunk);
						rem -= chunk;
						if (dp) {
							dp += chunk;
						} else {
							doff += chunk;
							if (doff == C64_PAGE_SIZE) {
								doff = 0;
								++di;
							}
						}
						if (sp) {
							sp += chunk;
						} else {
							soff += chunk;
							if (soff == C64_PAGE_SIZE) {
								soff = 0;
								++si;
							}
						}
					}
				}
			}
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_MEMSET_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		[[fallthrough]];
	case C64_LIBC_MEMSET: {
		thunk_range dst;
		if (!validate_range(vm, perm, bias, x0, x2, true, &dst))
			return 0;
		if (x2) {
			int byte = (int)(x1 & 0xffu);
			if (dst.host) {
				memset(dst.host, byte, (size_t)x2);
			} else {
				uint64_t rem = x2;
				size_t di = dst.first_idx;
				size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
				while (rem) {
					size_t chunk = C64_PAGE_SIZE - doff;
					if ((uint64_t)chunk > rem)
						chunk = (size_t)rem;
					memset(c64_page_data(vm, vm->pages[di]) + doff, byte, chunk);
					rem -= chunk;
					doff = 0;
					++di;
				}
			}
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_MEMCMP:
	case C64_LIBC_BCMP: {
		thunk_range a, b;
		if (!validate_range(vm, perm, bias, x0, x2, false, &a) ||
			!validate_range(vm, perm, bias, x1, x2, false, &b))
			return 0;
		int r = 0;
		if (x2) {
			if (a.host && b.host) {
				r = memcmp(a.host, b.host, (size_t)x2);
			} else {
				uint64_t rem = x2;
				size_t ai = a.first_idx, bi = b.first_idx;
				size_t aoff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
				size_t boff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
				const uint8_t *ap = a.host, *bp = b.host;
				while (rem) {
					size_t ac = ap ? (size_t)rem : C64_PAGE_SIZE - aoff;
					size_t bc = bp ? (size_t)rem : C64_PAGE_SIZE - boff;
					size_t chunk = ac < bc ? ac : bc;
					if ((uint64_t)chunk > rem)
						chunk = (size_t)rem;
					const uint8_t *acur = ap ? ap : c64_page_data(vm, vm->pages[ai]) + aoff;
					const uint8_t *bcur = bp ? bp : c64_page_data(vm, vm->pages[bi]) + boff;
					r = memcmp(acur, bcur, chunk);
					if (r)
						break;
					rem -= chunk;
					if (ap) {
						ap += chunk;
					} else {
						aoff += chunk;
						if (aoff == C64_PAGE_SIZE) {
							aoff = 0;
							++ai;
						}
					}
					if (bp) {
						bp += chunk;
					} else {
						boff += chunk;
						if (boff == C64_PAGE_SIZE) {
							boff = 0;
							++bi;
						}
					}
				}
			}
		}
		f->thunk_ret = (uint64_t)(int64_t)r;
		return 1;
	}
	case C64_LIBC_STRLEN: {
		uint64_t cur = x0;
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_STRNLEN: {
		uint64_t cur = x0, rem = x1;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		f->thunk_ret = x1;
		return 1;
	}
	case C64_LIBC_STRCMP: {
		uint64_t p1 = x0, p2 = x1;
		for (;;) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			const uint8_t *z = memchr(a, 0, chunk);
			size_t len = z ? (size_t)(z - a) + 1 : chunk;
			int r = memcmp(a, b, len);
			if (r || z) {
				f->thunk_ret = (uint64_t)(int64_t)r;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
		}
	}
	case C64_LIBC_STRNCMP: {
		uint64_t p1 = x0, p2 = x1, rem = x2;
		while (rem) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(a, 0, chunk);
			size_t len = z ? (size_t)(z - a) + 1 : chunk;
			int r = memcmp(a, b, len);
			if (r || z) {
				f->thunk_ret = (uint64_t)(int64_t)r;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_STRCHR: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			size_t search = z ? (size_t)(z - p) + 1 : chunk;
			const uint8_t *hit = memchr(p, ch, search);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if (z) {
				f->thunk_ret = 0;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_MEMCHR: {
		uint64_t cur = x0, rem = x2;
		int ch = (int)(x1 & 0xffu);
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *hit = memchr(p, ch, chunk);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_STRCHRNUL: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			size_t search = z ? (size_t)(z - p) + 1 : chunk;
			const uint8_t *hit = memchr(p, ch, search);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if (z) {
				f->thunk_ret = cur + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_STRRCHR: {
		uint64_t len = 0;
		if (!guest_cstr_len(vm, perm, bias, x0, &len))
			return 0;
		thunk_range src;
		if (!validate_range(vm, perm, bias, x0, len + 1, false, &src) || !src.host)
			return 0;
		int ch = (int)(x1 & 0xffu);
		const uint8_t *hit = memrchr(src.host, ch, (size_t)(len + 1));
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
		return 1;
	}
	case C64_LIBC_MEMRCHR: {
		thunk_range src;
		if (!validate_range(vm, perm, bias, x0, x2, false, &src))
			return 0;
		if (!x2) {
			f->thunk_ret = 0;
			return 1;
		}
		if (!src.host)
			return 0;
		const uint8_t *hit = memrchr(src.host, (int)(x1 & 0xffu), (size_t)x2);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
		return 1;
	}
	case C64_LIBC_RAWMEMCHR: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *hit = memchr(p, ch, chunk);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_STRCPY_CHK:
	case C64_LIBC_STPCPY_CHK:
	case C64_LIBC_STRCPY:
	case C64_LIBC_STPCPY: {
		uint64_t len = 0;
		if (!guest_cstr_len(vm, perm, bias, x1, &len))
			return 0;
		if ((kind == C64_LIBC_STRCPY_CHK || kind == C64_LIBC_STPCPY_CHK) && len + 1 > x2)
			return 0;
		thunk_range dst, src;
		if (!validate_range(vm, perm, bias, x0, len + 1, true, &dst) || !dst.host ||
			!validate_range(vm, perm, bias, x1, len + 1, false, &src) || !src.host)
			return 0;
		memmove(dst.host, src.host, (size_t)(len + 1));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = (kind == C64_LIBC_STPCPY || kind == C64_LIBC_STPCPY_CHK) ? x0 + len : x0;
		return 1;
	}
	case C64_LIBC_STRNCPY_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		[[fallthrough]];
	case C64_LIBC_STRNCPY: {
		thunk_range dst;
		if (!validate_range(vm, perm, bias, x0, x2, true, &dst))
			return 0;
		if (!x2) {
			f->thunk_ret = x0;
			return 1;
		}
		if (!dst.host)
			return 0;
		uint64_t cur = x1, rem = x2, slen = 0;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				slen += (uint64_t)(size_t)(z - p);
				break;
			}
			slen += chunk;
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		thunk_range src;
		if (!validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
			return 0;
		if (slen)
			memmove(dst.host, src.host, (size_t)slen);
		if (slen < x2)
			memset(dst.host + slen, 0, (size_t)(x2 - slen));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRCAT_CHK:
	case C64_LIBC_STRCAT: {
		uint64_t dlen = 0, slen = 0;
		if (!guest_cstr_len(vm, perm, bias, x0, &dlen) ||
			!guest_cstr_len(vm, perm, bias, x1, &slen))
			return 0;
		if (kind == C64_LIBC_STRCAT_CHK && (dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > x2))
			return 0;
		thunk_range dst, src;
		if (!validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
			!validate_range(vm, perm, bias, x1, slen + 1, false, &src) || !src.host)
			return 0;
		memmove(dst.host, src.host, (size_t)(slen + 1));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRNCAT_CHK:
	case C64_LIBC_STRNCAT: {
		uint64_t dlen = 0;
		if (!guest_cstr_len(vm, perm, bias, x0, &dlen))
			return 0;
		uint64_t cur = x1, rem = x2, slen = 0;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				slen += (uint64_t)(size_t)(z - p);
				break;
			}
			slen += chunk;
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		if (kind == C64_LIBC_STRNCAT_CHK &&
			(dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > f->ctx->x[3]))
			return 0;
		thunk_range dst, src;
		if (!validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
			!validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
			return 0;
		if (slen)
			memmove(dst.host, src.host, (size_t)slen);
		dst.host[slen] = 0;
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRSTR: {
		uint64_t hlen = 0, nlen = 0;
		if (!guest_cstr_len(vm, perm, bias, x1, &nlen))
			return 0;
		if (!nlen) {
			f->thunk_ret = x0;
			return 1;
		}
		if (!guest_cstr_len(vm, perm, bias, x0, &hlen))
			return 0;
		thunk_range hay, ndl;
		if (!validate_range(vm, perm, bias, x0, hlen + 1, false, &hay) || !hay.host ||
			!validate_range(vm, perm, bias, x1, nlen + 1, false, &ndl) || !ndl.host)
			return 0;
		const uint8_t *hit = memmem(hay.host, (size_t)hlen, ndl.host, (size_t)nlen);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
		return 1;
	}
	case C64_LIBC_MEMMEM: {
		uint64_t nlen = f->ctx->x[3];
		if (!nlen) {
			f->thunk_ret = x0;
			return 1;
		}
		if (x1 < nlen) {
			f->thunk_ret = 0;
			return 1;
		}
		thunk_range hay, ndl;
		if (!validate_range(vm, perm, bias, x0, x1, false, &hay) || !hay.host ||
			!validate_range(vm, perm, bias, x2, nlen, false, &ndl) || !ndl.host)
			return 0;
		const uint8_t *hit = memmem(hay.host, (size_t)x1, ndl.host, (size_t)nlen);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
		return 1;
	}
	case C64_LIBC_STRSPN:
	case C64_LIBC_STRCSPN:
	case C64_LIBC_STRPBRK: {
		uint64_t slen = 0, alen = 0;
		if (!guest_cstr_len(vm, perm, bias, x0, &slen) ||
			!guest_cstr_len(vm, perm, bias, x1, &alen))
			return 0;
		thunk_range s, a;
		if (!validate_range(vm, perm, bias, x0, slen + 1, false, &s) || !s.host ||
			!validate_range(vm, perm, bias, x1, alen + 1, false, &a) || !a.host)
			return 0;
		if (kind == C64_LIBC_STRSPN)
			f->thunk_ret = (uint64_t)strspn((const char *)s.host, (const char *)a.host);
		else if (kind == C64_LIBC_STRCSPN)
			f->thunk_ret = (uint64_t)strcspn((const char *)s.host, (const char *)a.host);
		else {
			const char *hit = strpbrk((const char *)s.host, (const char *)a.host);
			f->thunk_ret = hit ? x0 + (uint64_t)(size_t)((const uint8_t *)hit - s.host) : 0;
		}
		return 1;
	}
	case C64_LIBC_CLOCK_GETTIME: {
		if (!vm->wall_clock || !x1)
			return 0;
		uint8_t *dst = nullptr;
		if (x1 < C64_APERTURE - sizeof(struct timespec) &&
			(x1 >> 12) == ((x1 + sizeof(struct timespec) - 1) >> 12) &&
			(perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
			dst = (uint8_t *)(bias + x1);
		} else {
			thunk_range ts;
			if (!validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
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
		if (!vm->wall_clock)
			return 0;
		struct timespec res;
		if (clock_getres((clockid_t)(int32_t)x0, &res) != 0)
			return 0;
		if (x1) {
			thunk_range ts;
			if (!validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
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
		thunk_range rtv = {0}, rtz = {0};
		if (x0 && (!validate_range(vm, perm, bias, x0, sizeof(tv), true, &rtv) || !rtv.host))
			return 0;
		if (x1 && (!validate_range(vm, perm, bias, x1, sizeof(tz), true, &rtz) || !rtz.host))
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
	case C64_LIBC_BZERO: {
		thunk_range dst;
		if (!validate_range(vm, perm, bias, x0, x1, true, &dst))
			return 0;
		if (x1) {
			if (!dst.host)
				return 0;
			memset(dst.host, 0, (size_t)x1);
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_WMEMCPY:
	case C64_LIBC_WMEMMOVE: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		thunk_range dst, src;
		if (!validate_range(vm, perm, bias, x0, bytes, true, &dst) ||
			!validate_range(vm, perm, bias, x1, bytes, false, &src))
			return 0;
		if (bytes) {
			if (!dst.host || !src.host)
				return 0;
			if ((c64_libc_kind)kind == C64_LIBC_WMEMCPY &&
				(dst.host + bytes <= src.host || src.host + bytes <= dst.host))
				memcpy(dst.host, src.host, (size_t)bytes);
			else
				memmove(dst.host, src.host, (size_t)bytes);
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_WMEMSET: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		thunk_range dst;
		if (!validate_range(vm, perm, bias, x0, bytes, true, &dst))
			return 0;
		if (bytes) {
			if (!dst.host || ((uintptr_t)dst.host & 3u) != 0)
				return 0;
			wmemset((wchar_t *)(void *)dst.host, (wchar_t)(uint32_t)x1, (size_t)x2);
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_WMEMCMP: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		thunk_range a, b;
		if (!validate_range(vm, perm, bias, x0, bytes, false, &a) ||
			!validate_range(vm, perm, bias, x1, bytes, false, &b))
			return 0;
		int r = 0;
		if (bytes) {
			if (!a.host || !b.host || ((uintptr_t)a.host & 3u) != 0 ||
				((uintptr_t)b.host & 3u) != 0)
				return 0;
			r = wmemcmp((const wchar_t *)(const void *)a.host,
						(const wchar_t *)(const void *)b.host, (size_t)x2);
		}
		f->thunk_ret = (uint64_t)(int64_t)r;
		return 1;
	}
	case C64_LIBC_WCSLEN: {
		if (x0 & 3u)
			return 0;
		uint64_t cur = x0, total = 0;
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk_bytes = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			size_t nw = chunk_bytes / 4u;
			const uint32_t *wp = (const uint32_t *)(const void *)p;
			for (size_t i = 0; i < nw; ++i) {
				if (!wp[i]) {
					f->thunk_ret = total + i;
					return 1;
				}
			}
			total += nw;
			if ((uint64_t)chunk_bytes > UINT64_MAX - cur)
				return 0;
			cur += chunk_bytes;
		}
	}
	case C64_LIBC_STRCASECMP:
	case C64_LIBC_STRNCASECMP: {
		uint64_t p1 = x0, p2 = x1, rem = kind == C64_LIBC_STRNCASECMP ? x2 : UINT64_MAX;
		while (rem) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			for (size_t i = 0; i < chunk; ++i) {
				unsigned char ca = a[i], cb = b[i];
				if ((ca | cb) >= 0x80u)
					return 0; /* Defer non-ASCII bytes to guest locale. */
				if (ca >= 'A' && ca <= 'Z')
					ca = (unsigned char)(ca + ('a' - 'A'));
				if (cb >= 'A' && cb <= 'Z')
					cb = (unsigned char)(cb + ('a' - 'A'));
				if (ca != cb || !ca) {
					f->thunk_ret = (uint64_t)(int64_t)((int)ca - (int)cb);
					return 1;
				}
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_SINCOS: {
		double a = read_dreg(f->ctx, 0);
		if (!isfinite(a) || !x0 || !x1)
			return 0;
		thunk_range rs, rc;
		if (!validate_range(vm, perm, bias, x0, sizeof(double), true, &rs) || !rs.host ||
			!validate_range(vm, perm, bias, x1, sizeof(double), true, &rc) || !rc.host)
			return 0;
		double sv = sin(a), cv = cos(a);
		if (!isfinite(sv) || !isfinite(cv))
			return 0;
		memcpy(rs.host, &sv, sizeof(sv));
		memcpy(rc.host, &cv, sizeof(cv));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_SINCOSF: {
		float a = read_sreg(f->ctx, 0);
		if (!isfinite(a) || !x0 || !x1)
			return 0;
		thunk_range rs, rc;
		if (!validate_range(vm, perm, bias, x0, sizeof(float), true, &rs) || !rs.host ||
			!validate_range(vm, perm, bias, x1, sizeof(float), true, &rc) || !rc.host)
			return 0;
		float sv = sinf(a), cv = cosf(a);
		if (!isfinite(sv) || !isfinite(cv))
			return 0;
		memcpy(rs.host, &sv, sizeof(sv));
		memcpy(rc.host, &cv, sizeof(cv));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	default:
		return 0;
	}
}
