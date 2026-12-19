#include "isa/aarch64/exec/exec.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <string.h>

#if defined(__clang__)
#pragma STDC FENV_ACCESS ON
#endif

static_assert(FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128 && sizeof(float) == 4);
static_assert(DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024 && sizeof(double) == 8);

enum {
	IOC = 1,
	DZC = 2,
	OFC = 4,
	UFC = 8,
	IXC = 16,
	IDC = 128,
	FZ16 = 1u << 19,
	FZ = 1u << 24,
	DN = 1u << 25
};
typedef struct {
	uint64_t sign, exponent, fraction, quiet;
} format;
static format layout(unsigned size) {
	if (size == 2)
		return (format){0x8000, 0x7c00, 0x3ff, 0x200};
	return size == 4 ? (format){0x80000000, 0x7f800000, 0x7fffff, 0x400000}
					: (format){UINT64_C(1) << 63, UINT64_C(0x7ff0000000000000),
								UINT64_C(0xfffffffffffff), UINT64_C(1) << 51};
}
static uint64_t pack32(float v) {
	uint32_t u;
	memcpy(&u, &v, 4);
	return u;
}
static uint64_t pack64(double v) {
	uint64_t u;
	memcpy(&u, &v, 8);
	return u;
}
static float unpack32(uint64_t u) {
	uint32_t lo = (uint32_t)u;
	float v;
	memcpy(&v, &lo, 4);
	return v;
}
static double unpack64(uint64_t u) {
	double v;
	memcpy(&v, &u, 8);
	return v;
}
static inline uint64_t fp16_to_f64_bits(uint64_t h) {
	unsigned exp = (unsigned)((h >> 10) & 0x1fu);
	if (exp - 1u < 30u)
		return ((h & 0x8000u) << 48) | (((h & 0x7fffu) + (1008u << 10)) << 42);
	uint64_t sign = (h & 0x8000u) << 48;
	uint64_t frac = h & 0x3ffu;
	if (exp == 0x1fu)
		return sign | UINT64_C(0x7ff0000000000000) | (frac << 42);
	if (!frac)
		return sign;
	unsigned lz = (unsigned)__builtin_clz((unsigned)frac) - 21u;
	return sign | ((uint64_t)(1009u - lz) << 52) | (((frac << lz) & 0x3ffu) << 42);
}
static double number(uint64_t u, unsigned size) {
	if (size == 2)
		return unpack64(fp16_to_f64_bits(u));
	return size == 4 ? (double)unpack32(u) : unpack64(u);
}

static unsigned guest_round(const c64_guest_context *c) {
	return (c->fpcr >> 22) & 3;
}
#if defined(__riscv)
typedef uint32_t c64_fp_env;
static void set_round(unsigned mode) {
	static const uint32_t rv_rm[4] = {0u, 3u, 2u, 1u};
	uint32_t rm = rv_rm[mode];
	__asm__ volatile("fsrm %0" : : "r"(rm) : "memory");
}
static void enter_fp(const c64_guest_context *c, c64_fp_env *saved) {
	static const uint32_t rv_rm[4] = {0u, 3u, 2u, 1u};
	uint32_t fcsr = rv_rm[guest_round(c)] << 5;
	uint32_t old;
	__asm__ volatile("csrrw %0, fcsr, %1" : "=r"(old) : "r"(fcsr) : "memory");
	*saved = old;
}
static void leave_fp(const c64_fp_env *saved) {
	uint32_t old = *saved;
	__asm__ volatile("csrw fcsr, %0" : : "r"(old) : "memory");
}
static uint32_t exceptions(void) {
	uint32_t flags;
	__asm__ volatile("frflags %0" : "=r"(flags) : : "memory");
	return (flags & 16u ? IOC : 0u) | (flags & 8u ? DZC : 0u) |
			(flags & 4u ? OFC : 0u) | (flags & 2u ? UFC : 0u) |
			(flags & 1u ? IXC : 0u);
}
#else
typedef fenv_t c64_fp_env;
static void set_round(unsigned mode) {
	const int modes[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
	fesetround(modes[mode]);
}
static void enter_fp(const c64_guest_context *c, c64_fp_env *saved) {
	fegetenv(saved);
	fesetenv(FE_DFL_ENV);
	set_round(guest_round(c));
}
static void leave_fp(const c64_fp_env *saved) {
	fesetenv(saved);
}
static uint32_t exceptions(void) {
	int flags = fetestexcept(FE_ALL_EXCEPT);
	return (flags & FE_INVALID ? IOC : 0u) | (flags & FE_DIVBYZERO ? DZC : 0u) |
			(flags & FE_OVERFLOW ? OFC : 0u) | (flags & FE_UNDERFLOW ? UFC : 0u) |
			(flags & FE_INEXACT ? IXC : 0u);
}
#endif
static bool nan_bits(uint64_t v, format f) {
	return (v & f.exponent) == f.exponent && (v & f.fraction);
}
static bool snan(uint64_t v, format f) {
	return nan_bits(v, f) && !(v & f.quiet);
}
static uint64_t quiet_nan(c64_guest_context *c, uint64_t v, format f) {
	if (snan(v, f))
		c->fpsr |= IOC;
	return (c->fpcr & DN) ? f.exponent | f.quiet : v | f.quiet;
}
static bool fz_enabled(const c64_guest_context *c, format f) {
	return (c->fpcr & (f.exponent == 0x7c00u ? FZ16 : FZ)) != 0;
}
static uint64_t operand(c64_guest_context *c, uint64_t v, format f) {
	v &= f.sign | f.exponent | f.fraction;
	if (fz_enabled(c, f) && !(v & f.exponent) && (v & f.fraction)) {
		c->fpsr |= IDC;
		return v & f.sign;
	}
	return v;
}
static uint64_t finish(c64_guest_context *c, uint64_t v, format f, uint32_t raised) {
	if (fz_enabled(c, f) && !(v & f.exponent) && ((v & f.fraction) || (raised & UFC))) {
		raised = (raised & ~(uint32_t)IXC) | UFC;
		v &= f.sign;
	}
	c->fpsr |= raised;
	return v;
}

static uint64_t double_to_fp16(c64_guest_context *c, uint64_t dbits);

static uint64_t ordered_key(uint64_t bits, format f) {
	return (bits & f.sign) ? ~bits & (f.sign | f.exponent | f.fraction) : bits ^ f.sign;
}

static uint64_t host_arithmetic(c64_helper_id id, unsigned size, uint64_t n, uint64_t m,
								uint64_t addend) {
	if (size == 4) {
		float x = unpack32(n), y = unpack32(m), v;
		switch (id) {
		case C64_H_FADD: v = x + y; break;
		case C64_H_FSUB: v = x - y; break;
		case C64_H_FMUL:
		case C64_H_FNMUL: v = x * y; break;
		case C64_H_FDIV: v = x / y; break;
		case C64_H_FSQRT: v = sqrtf(x); break;
		default: v = fmaf(x, y, unpack32(addend)); break;
		}
		return pack32(v);
	} else {
		double x = unpack64(n), y = unpack64(m), v;
		switch (id) {
		case C64_H_FADD: v = x + y; break;
		case C64_H_FSUB: v = x - y; break;
		case C64_H_FMUL:
		case C64_H_FNMUL: v = x * y; break;
		case C64_H_FDIV: v = x / y; break;
		case C64_H_FSQRT: v = sqrt(x); break;
		default: v = fma(x, y, unpack64(addend)); break;
		}
		return pack64(v);
	}
}

/* All host arithmetic is confined to the saved rounding environment. Select
	guest NaNs before calling libm, including addend-first fused propagation. */
uint64_t c64_fp_arithmetic(c64_guest_context *c, c64_helper_id id, unsigned size, uint64_t n,
							uint64_t m, uint64_t addend) {
	format f = layout(size);
	n = operand(c, n, f);
	m = id == C64_H_FSQRT ? 0 : operand(c, m, f);
	bool fused = id == C64_H_FMADD || id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB;
	addend = fused ? operand(c, addend, f) : 0;
	if (id == C64_H_FMSUB || id == C64_H_FNMADD)
		n ^= f.sign;
	if (id == C64_H_FNMSUB || id == C64_H_FNMADD)
		addend ^= f.sign;
	bool minimum = id == C64_H_FMIN || id == C64_H_FMINNM;
	bool numeric = id == C64_H_FMAXNM || id == C64_H_FMINNM;
	if (numeric && !snan(n, f) && !snan(m, f) && nan_bits(n, f) != nan_bits(m, f))
		return nan_bits(n, f) ? m : n;
	if (fused && nan_bits(addend, f) && !snan(addend, f) &&
		(((n & ~f.sign) == f.exponent && !(m & ~f.sign)) ||
		((m & ~f.sign) == f.exponent && !(n & ~f.sign)))) {
		c->fpsr |= IOC;
		return f.exponent | f.quiet;
	}
	uint64_t args[3] = {addend, n, m};
	for (unsigned pass = 0; pass < 2; ++pass)
		for (unsigned i = fused ? 0u : 1u; i < 3; ++i)
			if (pass ? nan_bits(args[i], f) : snan(args[i], f)) {
				uint64_t v = quiet_nan(c, args[i], f);
				return id == C64_H_FNMUL ? v ^ f.sign : v;
			}
	if (minimum || numeric || id == C64_H_FMAX) {
		bool less = ordered_key(n, f) < ordered_key(m, f);
		return (minimum ? less : !less) ? n : m;
	}
	if (size == 2) {
		uint64_t dn = fp16_to_f64_bits(n);
		uint64_t dm = id == C64_H_FSQRT ? 0 : fp16_to_f64_bits(m);
		uint64_t da = fused ? fp16_to_f64_bits(addend) : 0;
		bool exact_in_f64 = id == C64_H_FADD || id == C64_H_FSUB || id == C64_H_FMUL ||
							id == C64_H_FNMUL;
#if defined(__riscv)
		/* Finite FP16 inputs promoted to double are exact for add/sub/mul, and
			exact for FMA whenever product and addend exponents are within [-20, 30]
			(<= 43-bit span <= 53-bit significand). Static RNE avoids all fcsr CSR
			flushes and leaves host frm and fflags untouched. */
		if (guest_round(c) == 0u && (n & 0x7c00u) != 0x7c00u && (m & 0x7c00u) != 0x7c00u &&
			(exact_in_f64 || (fused && (addend & 0x7c00u) != 0x7c00u))) {
			bool fast = exact_in_f64;
			if (fused) {
				uint64_t an = dn & UINT64_C(0x7fffffffffffffff);
				uint64_t am = dm & UINT64_C(0x7fffffffffffffff);
				uint64_t aa = da & UINT64_C(0x7fffffffffffffff);
				if (!an || !am || !aa) {
					fast = true;
				} else {
					int diff = (int)((an >> 52) + (am >> 52)) - 1023 - (int)(aa >> 52);
					fast = diff >= -20 && diff <= 30;
				}
			}
			if (fast) {
				double x = unpack64(dn), y = unpack64(dm), v;
				if (id == C64_H_FADD)
					__asm__("fadd.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
				else if (id == C64_H_FSUB)
					__asm__("fsub.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
				else if (id == C64_H_FMUL || id == C64_H_FNMUL)
					__asm__("fmul.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
				else {
					double z = unpack64(da);
					__asm__("fmadd.d %0, %1, %2, %3, rne" : "=f"(v) : "f"(x), "f"(y), "f"(z));
				}
				uint64_t d = pack64(v);
				unsigned dexp = (unsigned)((d >> 52) & 0x7ffu);
				uint64_t res;
				if (dexp >= 1009u && dexp <= 1037u) {
					uint64_t rem = d & UINT64_C(0x3ffffffffff);
					uint64_t frac = (d >> 42) & 0x3ffu;
					uint64_t half = UINT64_C(1) << 41;
					uint64_t inc = (rem > half || (rem == half && (frac & 1u))) ? 1u : 0u;
					if (rem)
						c->fpsr |= IXC;
					res = ((d >> 48) & 0x8000u) | ((((uint64_t)(dexp - 1008u) << 10) | frac) + inc);
				} else if ((d & UINT64_C(0x7fffffffffffffff)) == 0) {
					res = (d >> 48) & 0x8000u;
				} else {
					res = double_to_fp16(c, d);
				}
				if (id == C64_H_FNMUL)
					res ^= 0x8000u;
				return res;
			}
		}
#endif
		c64_fp_env saved;
		enter_fp(c, &saved);
		if (!exact_in_f64)
			set_round(3);
#if defined(__riscv)
		__asm__ volatile("" : "+r"(dn), "+r"(dm), "+r"(da) : : "memory");
#endif
		uint64_t d = host_arithmetic(id, 8, dn, dm, da);
#if defined(__riscv)
		__asm__ volatile("" : "+r"(d) : : "memory");
#endif
		uint32_t raised = exceptions();
		if (!exact_in_f64 && !(raised & IXC) && (d & UINT64_C(0x7fffffffffffffff)) == 0 &&
			guest_round(c) == 2u) {
			set_round(2);
			volatile uint64_t probe = dn;
			d = host_arithmetic(id, 8, probe, dm, da);
		}
		leave_fp(&saved);
		c->fpsr |= raised & (IOC | DZC);
		if (nan_bits(d, layout(8))) {
			uint64_t q = 0x7e00u;
			return id == C64_H_FNMUL ? q ^ 0x8000u : q;
		}
		if ((raised & IXC) && (d & UINT64_C(0x7ff0000000000000)) != UINT64_C(0x7ff0000000000000))
			d |= 1u;
		uint64_t res = double_to_fp16(c, d);
		if (id == C64_H_FNMUL)
			res ^= 0x8000u;
		return res;
	}
	c64_fp_env saved;
	enter_fp(c, &saved);
#if defined(__riscv)
	__asm__ volatile("" : "+r"(n), "+r"(m), "+r"(addend) : : "memory");
#endif
	uint64_t result = host_arithmetic(id, size, n, m, addend);
#if defined(__riscv)
	__asm__ volatile("" : "+r"(result) : : "memory");
#endif
	uint32_t raised = exceptions();
	uint64_t smallest_normal = f.fraction + 1;
	if ((raised & IXC) && (result & ~f.sign) == smallest_normal) {
		/* Detect tininess before rounding, including hosts which only signal
			it after rounding. A second directed rounding distinguishes an
			exact value just below the boundary from one just above it. */
		set_round(3);
		volatile uint64_t probe = n;
		uint64_t toward_zero = host_arithmetic(id, size, probe, m, addend);
		if ((toward_zero & ~f.sign) < smallest_normal) {
			raised |= UFC;
			if (c->fpcr & FZ)
				result &= f.sign;
		}
	}
	leave_fp(&saved);
	if (nan_bits(result, f))
		result = f.exponent | f.quiet;
	if (id == C64_H_FNMUL)
		result ^= f.sign;
	return finish(c, result, f, raised);
}

#if defined(__riscv)
static bool fp_rvv_enabled, fp_zvfh_enabled;

static inline bool fp16_vec_has_special(c64_vector128 v) {
	uint64_t e0 = v.lo & UINT64_C(0x7c007c007c007c00);
	uint64_t e1 = v.hi & UINT64_C(0x7c007c007c007c00);
	return (((e0 + UINT64_C(0x0400040004000400)) |
			(e1 + UINT64_C(0x0400040004000400))) &
			UINT64_C(0x8000800080008000)) != 0;
}

static inline bool fp16_vec_has_min_normal(c64_vector128 v) {
	uint64_t x0 = (v.lo & UINT64_C(0x7fff7fff7fff7fff)) ^ UINT64_C(0x0400040004000400);
	uint64_t x1 = (v.hi & UINT64_C(0x7fff7fff7fff7fff)) ^ UINT64_C(0x0400040004000400);
	uint64_t z0 = (x0 - UINT64_C(0x0001000100010001)) & ~x0 & UINT64_C(0x8000800080008000);
	uint64_t z1 = (x1 - UINT64_C(0x0001000100010001)) & ~x1 & UINT64_C(0x8000800080008000);
	return (z0 | z1) != 0;
}

static bool fp16_vec_zvfh(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va,
						uint8_t lane_mask, bool fused) {
	if (!lane_mask)
		return true;
	if (fp16_vec_has_special(vn) || fp16_vec_has_special(vm) ||
		(fused && fp16_vec_has_special(va)))
		return false;
	bool full = (lane_mask == 0xffu);
	if (!full && fused && (va.lo != res->lo || va.hi != res->hi))
		return false;
	c64_vector128 tmp = fused ? va : *res;
	unsigned old_fcsr, new_ff;
	__asm__ volatile("frcsr %0" : "=r"(old_fcsr));
	if (old_fcsr)
		__asm__ volatile("fscsr zero" ::: "memory");
#define ZVFH_UNMASKED(op) \
	__asm__ volatile(".option push\n.option arch, +v, +zvfh\n" \
					"vsetivli zero, 8, e16, m1, ta, ma\n" \
					"vle16.v v1, (%1)\nvle16.v v2, (%2)\n" \
					op "\nvse16.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm) : "memory")
#define ZVFH_FMA_UNMASKED(op) \
	__asm__ volatile(".option push\n.option arch, +v, +zvfh\n" \
					"vsetivli zero, 8, e16, m1, ta, ma\n" \
					"vle16.v v3, (%0)\nvle16.v v1, (%1)\nvle16.v v2, (%2)\n" \
					op "\nvse16.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm) : "memory")
#define ZVFH_MASKED(op) \
	__asm__ volatile(".option push\n.option arch, +v, +zvfh\n" \
					"vsetivli zero, 8, e16, m1, tu, mu\n" \
					"vlm.v v0, (%3)\nvle16.v v3, (%0)\nvle16.v v1, (%1)\nvle16.v v2, (%2)\n" \
					op "\nvse16.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm), "r"(&lane_mask) : "memory")
	if (full) {
		switch (id) {
		case C64_H_FADD: ZVFH_UNMASKED("vfadd.vv v3, v1, v2"); break;
		case C64_H_FSUB: ZVFH_UNMASKED("vfsub.vv v3, v1, v2"); break;
		case C64_H_FMUL: ZVFH_UNMASKED("vfmul.vv v3, v1, v2"); break;
		case C64_H_FMADD: ZVFH_FMA_UNMASKED("vfmacc.vv v3, v1, v2"); break;
		case C64_H_FMSUB: ZVFH_FMA_UNMASKED("vfnmsac.vv v3, v1, v2"); break;
		case C64_H_FNMADD: ZVFH_FMA_UNMASKED("vfnmacc.vv v3, v1, v2"); break;
		case C64_H_FNMSUB: ZVFH_FMA_UNMASKED("vfmsac.vv v3, v1, v2"); break;
		default: break;
		}
	} else {
		switch (id) {
		case C64_H_FADD: ZVFH_MASKED("vfadd.vv v3, v1, v2, v0.t"); break;
		case C64_H_FSUB: ZVFH_MASKED("vfsub.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMUL: ZVFH_MASKED("vfmul.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMADD: ZVFH_MASKED("vfmacc.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMSUB: ZVFH_MASKED("vfnmsac.vv v3, v1, v2, v0.t"); break;
		case C64_H_FNMADD: ZVFH_MASKED("vfnmacc.vv v3, v1, v2, v0.t"); break;
		case C64_H_FNMSUB: ZVFH_MASKED("vfmsac.vv v3, v1, v2, v0.t"); break;
		default: break;
		}
	}
#undef ZVFH_UNMASKED
#undef ZVFH_FMA_UNMASKED
#undef ZVFH_MASKED
	__asm__ volatile("frflags %0" : "=r"(new_ff));
	if (old_fcsr)
		__asm__ volatile("fscsr %0" :: "r"(old_fcsr) : "memory");
	else if (new_ff)
		__asm__ volatile("fsflags zero" ::: "memory");
	if ((new_ff & 0x1au) || ((new_ff & 1u) && fp16_vec_has_min_normal(tmp)))
		return false;
	if (new_ff & 4u)
		c->fpsr |= OFC;
	if (new_ff & 1u)
		c->fpsr |= IXC;
	*res = tmp;
	return true;
}
#endif

void c64_fp_set_caps(bool rvv, bool zvfh) {
#if defined(__riscv)
	__atomic_store_n(&fp_rvv_enabled, rvv, __ATOMIC_RELEASE);
	__atomic_store_n(&fp_zvfh_enabled, zvfh, __ATOMIC_RELEASE);
#else
	(void)rvv;
	(void)zvfh;
#endif
}

void c64_fp16_vec_arith(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va, uint8_t lane_mask) {
	bool fused = id == C64_H_FMADD || id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB;
#if defined(__riscv)
	if (guest_round(c) == 0u && !(c->fpcr & FZ16) &&
		(fused || id == C64_H_FADD || id == C64_H_FSUB || id == C64_H_FMUL)) {
		if (__atomic_load_n(&fp_zvfh_enabled, __ATOMIC_ACQUIRE) &&
			fp16_vec_zvfh(c, id, res, vn, vm, va, lane_mask, fused))
			return;
		uint16_t a[8], b[8], d[8], out[8];
		memcpy(a, &vn, 16);
		memcpy(b, &vm, 16);
		memcpy(d, &va, 16);
		memcpy(out, res, 16);
		uint64_t any_inexact = 0;
		for (unsigned k = 0; k < 8u; ++k) {
			if (lane_mask != 0xffu && !(lane_mask & (1u << k)))
				continue;
			uint64_t n = a[k], m = b[k], add = fused ? d[k] : 0u;
			if ((n & 0x7c00u) != 0x7c00u && (m & 0x7c00u) != 0x7c00u &&
				(!fused || (add & 0x7c00u) != 0x7c00u)) {
				uint64_t sn = (id == C64_H_FMSUB || id == C64_H_FNMADD) ? (n ^ 0x8000u) : n;
				uint64_t sa = (id == C64_H_FNMSUB || id == C64_H_FNMADD) ? (add ^ 0x8000u) : add;
				uint64_t dn = fp16_to_f64_bits(sn);
				uint64_t dm = fp16_to_f64_bits(m);
				uint64_t da = fused ? fp16_to_f64_bits(sa) : 0u;
				bool fast = !fused;
				if (fused) {
					unsigned en = (unsigned)((n >> 10) & 31u);
					unsigned em = (unsigned)((m >> 10) & 31u);
					unsigned ea = (unsigned)((add >> 10) & 31u);
					if (en && em && ea) {
						int diff = (int)(en + em) - 15 - (int)ea;
						fast = diff >= -20 && diff <= 30;
					} else {
						uint64_t an = dn & UINT64_C(0x7fffffffffffffff);
						uint64_t am = dm & UINT64_C(0x7fffffffffffffff);
						uint64_t aa = da & UINT64_C(0x7fffffffffffffff);
						if (!an || !am || !aa)
							fast = true;
						else {
							int diff = (int)((an >> 52) + (am >> 52)) - 1023 - (int)(aa >> 52);
							fast = diff >= -20 && diff <= 30;
						}
					}
				}
				if (fast) {
					double x = unpack64(dn), y = unpack64(dm), v;
					if (id == C64_H_FADD)
						__asm__("fadd.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
					else if (id == C64_H_FSUB)
						__asm__("fsub.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
					else if (id == C64_H_FMUL)
						__asm__("fmul.d %0, %1, %2, rne" : "=f"(v) : "f"(x), "f"(y));
					else {
						double z = unpack64(da);
						__asm__("fmadd.d %0, %1, %2, %3, rne" : "=f"(v) : "f"(x), "f"(y), "f"(z));
					}
					uint64_t r = pack64(v);
					unsigned dexp = (unsigned)((r >> 52) & 0x7ffu);
					if (dexp >= 1009u && dexp <= 1037u) {
						uint64_t rem = r & UINT64_C(0x3ffffffffff);
						uint64_t frac = (r >> 42) & 0x3ffu;
						uint64_t half = UINT64_C(1) << 41;
						uint64_t inc = (rem > half || (rem == half && (frac & 1u))) ? 1u : 0u;
						any_inexact |= rem;
						out[k] = (uint16_t)(((r >> 48) & 0x8000u) |
											((((uint64_t)(dexp - 1008u) << 10) | frac) + inc));
					} else if ((r & UINT64_C(0x7fffffffffffffff)) == 0) {
						out[k] = (uint16_t)((r >> 48) & 0x8000u);
					} else {
						out[k] = (uint16_t)double_to_fp16(c, r);
					}
					continue;
				}
			}
			out[k] = (uint16_t)c64_fp_arithmetic(c, id, 2u, n, m, add);
		}
		if (any_inexact)
			c->fpsr |= IXC;
		memcpy(res, out, 16);
		return;
	}
#endif
	uint16_t a[8], b[8], d[8], out[8];
	memcpy(a, &vn, 16);
	memcpy(b, &vm, 16);
	memcpy(d, &va, 16);
	memcpy(out, res, 16);
	for (unsigned k = 0; k < 8u; ++k)
		if (lane_mask & (1u << k))
			out[k] = (uint16_t)c64_fp_arithmetic(c, id, 2u, a[k], b[k], fused ? d[k] : 0u);
	memcpy(res, out, 16);
}

#if defined(__riscv)
static inline bool fp32_vec_has_special(c64_vector128 v) {
	uint64_t e0 = v.lo & UINT64_C(0x7f8000007f800000);
	uint64_t e1 = v.hi & UINT64_C(0x7f8000007f800000);
	return (((e0 + UINT64_C(0x0080000000800000)) |
			(e1 + UINT64_C(0x0080000000800000))) &
			UINT64_C(0x8000000080000000)) != 0;
}

static bool fp32_vec_rvv(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va,
						uint8_t lane_mask, bool fused) {
	if (!lane_mask)
		return true;
	if (fp32_vec_has_special(vn) || fp32_vec_has_special(vm) ||
		(fused && fp32_vec_has_special(va)))
		return false;
	bool full = (lane_mask == 0x0fu);
	if (!full && fused && (va.lo != res->lo || va.hi != res->hi))
		return false;
	c64_vector128 tmp = fused ? va : *res;
	unsigned old_fcsr, new_ff;
	__asm__ volatile("frcsr %0" : "=r"(old_fcsr));
	if (old_fcsr)
		__asm__ volatile("fscsr zero" ::: "memory");
#define RVV32_BIN(op) \
	__asm__ volatile(".option push\n.option arch, +v\n" \
					"vsetivli zero, 4, e32, m1, ta, ma\n" \
					"vle32.v v1, (%1)\nvle32.v v2, (%2)\n" \
					op "\nvse32.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm) : "memory")
#define RVV32_FMA(op) \
	__asm__ volatile(".option push\n.option arch, +v\n" \
					"vsetivli zero, 4, e32, m1, ta, ma\n" \
					"vle32.v v3, (%0)\nvle32.v v1, (%1)\nvle32.v v2, (%2)\n" \
					op "\nvse32.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm) : "memory")
#define RVV32_MASK(op) \
	__asm__ volatile(".option push\n.option arch, +v\n" \
					"vsetivli zero, 4, e32, m1, tu, mu\n" \
					"vlm.v v0, (%3)\nvle32.v v3, (%0)\nvle32.v v1, (%1)\nvle32.v v2, (%2)\n" \
					op "\nvse32.v v3, (%0)\n.option pop" \
					:: "r"(&tmp), "r"(&vn), "r"(&vm), "r"(&lane_mask) : "memory")
	if (full) {
		switch (id) {
		case C64_H_FADD: RVV32_BIN("vfadd.vv v3, v1, v2"); break;
		case C64_H_FSUB: RVV32_BIN("vfsub.vv v3, v1, v2"); break;
		case C64_H_FMUL: RVV32_BIN("vfmul.vv v3, v1, v2"); break;
		case C64_H_FMADD: RVV32_FMA("vfmacc.vv v3, v1, v2"); break;
		case C64_H_FMSUB: RVV32_FMA("vfnmsac.vv v3, v1, v2"); break;
		case C64_H_FNMADD: RVV32_FMA("vfnmacc.vv v3, v1, v2"); break;
		case C64_H_FNMSUB: RVV32_FMA("vfmsac.vv v3, v1, v2"); break;
		default: break;
		}
	} else {
		switch (id) {
		case C64_H_FADD: RVV32_MASK("vfadd.vv v3, v1, v2, v0.t"); break;
		case C64_H_FSUB: RVV32_MASK("vfsub.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMUL: RVV32_MASK("vfmul.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMADD: RVV32_MASK("vfmacc.vv v3, v1, v2, v0.t"); break;
		case C64_H_FMSUB: RVV32_MASK("vfnmsac.vv v3, v1, v2, v0.t"); break;
		case C64_H_FNMADD: RVV32_MASK("vfnmacc.vv v3, v1, v2, v0.t"); break;
		case C64_H_FNMSUB: RVV32_MASK("vfmsac.vv v3, v1, v2, v0.t"); break;
		default: break;
		}
	}
#undef RVV32_BIN
#undef RVV32_FMA
#undef RVV32_MASK
	__asm__ volatile("frflags %0" : "=r"(new_ff));
	if (old_fcsr)
		__asm__ volatile("fscsr %0" :: "r"(old_fcsr) : "memory");
	else if (new_ff)
		__asm__ volatile("fsflags zero" ::: "memory");
	bool min_norm = (new_ff & 1u) != 0 &&
					(((tmp.lo & 0x7fffffffu) == 0x00800000u) ||
					(((tmp.lo >> 32) & 0x7fffffffu) == 0x00800000u) ||
					((tmp.hi & 0x7fffffffu) == 0x00800000u) ||
					(((tmp.hi >> 32) & 0x7fffffffu) == 0x00800000u));
	if ((new_ff & 0x1au) || min_norm)
		return false;
	if (new_ff & 4u)
		c->fpsr |= OFC;
	if (new_ff & 1u)
		c->fpsr |= IXC;
	*res = tmp;
	return true;
}
#endif

void c64_fp32_vec_arith(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va, uint8_t lane_mask) {
	bool fused = id == C64_H_FMADD || id == C64_H_FMSUB || id == C64_H_FNMADD || id == C64_H_FNMSUB;
	bool fz = (c->fpcr & FZ) != 0;
#if defined(__riscv)
	if (guest_round(c) == 0u && !fz &&
		(fused || id == C64_H_FADD || id == C64_H_FSUB || id == C64_H_FMUL) &&
		__atomic_load_n(&fp_rvv_enabled, __ATOMIC_ACQUIRE) &&
		fp32_vec_rvv(c, id, res, vn, vm, va, lane_mask, fused))
		return;
#endif
	uint32_t a[4], b[4], d[4], out[4];
	memcpy(a, &vn, 16);
	memcpy(b, &vm, 16);
	memcpy(d, &va, 16);
	memcpy(out, res, 16);
	bool ok = (fused || id == C64_H_FADD || id == C64_H_FSUB || id == C64_H_FMUL);
	for (unsigned k = 0; ok && k < 4u; ++k) {
		if (!(lane_mask & (1u << k)))
			continue;
		uint32_t u0 = a[k] & 0x7fffffffu, u1 = b[k] & 0x7fffffffu, u2 = fused ? (d[k] & 0x7fffffffu) : 0u;
		if (u0 >= 0x7f800000u || u1 >= 0x7f800000u || u2 >= 0x7f800000u)
			ok = false;
		else if (fz && ((u0 && u0 < 0x00800000u) || (u1 && u1 < 0x00800000u) ||
						(u2 && u2 < 0x00800000u)))
			ok = false;
	}
	if (ok) {
		c64_fp_env saved;
		enter_fp(c, &saved);
		bool slow = false;
		for (unsigned k = 0; k < 4u; ++k) {
			if (!(lane_mask & (1u << k)))
				continue;
			uint32_t sn = (id == C64_H_FMSUB || id == C64_H_FNMADD) ? (a[k] ^ 0x80000000u) : a[k];
			uint32_t sa = (id == C64_H_FNMSUB || id == C64_H_FNMADD) ? (d[k] ^ 0x80000000u) : d[k];
			uint32_t r = (uint32_t)host_arithmetic(id, 4u, sn, b[k], sa);
			uint32_t mag = r & 0x7fffffffu;
			if (mag >= 0x7f800000u || (mag && mag <= 0x00800000u)) {
				slow = true;
				break;
			}
			out[k] = r;
		}
		uint32_t raised = exceptions();
		leave_fp(&saved);
		if (!slow && !(raised & (IOC | DZC | OFC | UFC))) {
			c->fpsr |= raised;
			memcpy(res, out, 16);
			return;
		}
		memcpy(out, res, 16);
	}
	for (unsigned k = 0; k < 4u; ++k)
		if (lane_mask & (1u << k))
			out[k] = (uint32_t)c64_fp_arithmetic(c, id, 4u, a[k], b[k], fused ? d[k] : 0u);
	memcpy(res, out, 16);
}

static unsigned fraction_bits(unsigned size) {
	return size == 8 ? 52u : size == 4 ? 23u : 10u;
}

/* Round an exact significand once, including shifts exceeding its storage. */
static uint64_t round_significand(uint64_t value, int discard, unsigned mode, bool neg, bool *inexact) {
	if (discard <= 0)
		return value << (unsigned)(-discard);
	unsigned shift = (unsigned)discard;
	uint64_t whole = shift < 64 ? value >> shift : 0;
	uint64_t rem = shift < 64 ? value & c64_low_mask(shift) : value;
	*inexact = rem != 0;
	bool up = mode == 1 ? !neg : mode == 2 && neg;
	if (!mode && shift <= 64) {
		uint64_t half = UINT64_C(1) << (shift - 1);
		up = rem > half || (rem == half && (whole & 1));
	}
	return whole + (uint64_t)(*inexact && up);
}

uint64_t c64_fp_precision(c64_guest_context *c, unsigned size, unsigned dest, uint64_t bits) {
	format from = layout(size), to = layout(dest);
	unsigned src_frac = fraction_bits(size), dst_frac = fraction_bits(dest);
	int src_bias = (int)(from.exponent >> (src_frac + 1)),
		dst_bias = (int)(to.exponent >> (dst_frac + 1));
	bool alt = (c->fpcr & (1u << 26)) != 0;
	bits = size == 2 ? (uint16_t)bits : operand(c, bits, from);
	bool negative = (bits & from.sign) != 0;
	uint64_t sign = negative ? to.sign : 0, fraction = bits & from.fraction;
	uint64_t exp = (bits & from.exponent) >> src_frac;
	if ((bits & from.exponent) == from.exponent && !(size == 2 && alt)) {
		if (dest == 2 && alt) {
			c->fpsr |= IOC;
			return sign | (fraction ? 0 : 0x7fffu);
		}
		if (!fraction)
			return sign | to.exponent;
		if (snan(bits, from))
			c->fpsr |= IOC;
		if (c->fpcr & DN)
			return to.exponent | to.quiet;
		uint64_t payload =
			src_frac > dst_frac ? fraction >> (src_frac - dst_frac) : fraction << (dst_frac - src_frac);
		return sign | to.exponent | to.quiet | payload;
	}
	if (!exp && !fraction)
		return sign;
	int exponent = exp ? (int)exp - src_bias : 1 - src_bias;
	uint64_t hidden = UINT64_C(1) << src_frac;
	if (exp)
		fraction |= hidden;
	while (fraction < hidden) {
		fraction <<= 1;
		--exponent;
	}
	int minimum = 1 - dst_bias;
	bool tiny = exponent < minimum;
	if (tiny && dest != 2 && (c->fpcr & FZ)) {
		c->fpsr |= UFC;
		return sign;
	}
	int discard = (int)src_frac - (int)dst_frac + (tiny ? minimum - exponent : 0);
	bool inexact = false;
	unsigned mode = guest_round(c);
	uint64_t mantissa = round_significand(fraction, discard, mode, negative, &inexact);
	if (tiny) {
		if (inexact)
			c->fpsr |= UFC | IXC;
		return sign | mantissa;
	}
	if (mantissa == (UINT64_C(2) << dst_frac)) {
		mantissa >>= 1;
		++exponent;
	}
	if (exponent > dst_bias + (dest == 2 && alt ? 1 : 0)) {
		if (dest == 2 && alt) {
			c->fpsr |= IOC;
			return sign | 0x7fff;
		}
		c->fpsr |= OFC | IXC;
		bool infinity = !mode || (mode == 1 && !negative) || (mode == 2 && negative);
		return sign | (infinity ? to.exponent : to.exponent - 1);
	}
	if (inexact)
		c->fpsr |= IXC;
	return sign | ((uint64_t)(exponent + dst_bias) << dst_frac) | (mantissa & to.fraction);
}

static uint64_t double_to_fp16(c64_guest_context *c, uint64_t dbits) {
	if (guest_round(c) == 0u) {
		unsigned dexp = (unsigned)((dbits >> 52) & 0x7ffu);
		if (dexp >= 1009u && dexp <= 1037u) {
			uint64_t rem = dbits & UINT64_C(0x3ffffffffff);
			uint64_t frac = (dbits >> 42) & 0x3ffu;
			uint64_t half = UINT64_C(1) << 41;
			uint64_t inc = (rem > half || (rem == half && (frac & 1u))) ? 1u : 0u;
			if (rem)
				c->fpsr |= IXC;
			return ((dbits >> 48) & 0x8000u) | ((((uint64_t)(dexp - 1008u) << 10) | frac) + inc);
		}
		if ((dbits & UINT64_C(0x7fffffffffffffff)) == 0)
			return (dbits >> 48) & 0x8000u;
	}
	bool negative = (dbits >> 63) != 0;
	uint64_t sign = negative ? 0x8000u : 0u;
	uint64_t exp = (dbits >> 52) & 0x7ffu;
	uint64_t fraction = dbits & UINT64_C(0xfffffffffffff);
	if (exp == 0x7ffu) {
		if (!fraction)
			return sign | 0x7c00u;
		return 0x7e00u;
	}
	if (!exp && !fraction)
		return sign;
	int exponent = exp ? (int)exp - 1023 : -1022;
	uint64_t hidden = UINT64_C(1) << 52;
	if (exp)
		fraction |= hidden;
	while (fraction < hidden) {
		fraction <<= 1;
		--exponent;
	}
	bool tiny = exponent < -14;
	if (tiny && (c->fpcr & FZ16)) {
		c->fpsr |= UFC;
		return sign;
	}
	int discard = 42 + (tiny ? -14 - exponent : 0);
	bool inexact = false;
	unsigned mode = guest_round(c);
	uint64_t mantissa = round_significand(fraction, discard, mode, negative, &inexact);
	if (tiny) {
		if (inexact)
			c->fpsr |= UFC | IXC;
		return sign | mantissa;
	}
	if (mantissa == 0x800u) {
		mantissa >>= 1;
		++exponent;
	}
	if (exponent > 15) {
		c->fpsr |= OFC | IXC;
		bool infinity = !mode || (mode == 1 && !negative) || (mode == 2 && negative);
		return sign | (infinity ? 0x7c00u : 0x7bffu);
	}
	if (inexact)
		c->fpsr |= IXC;
	return sign | ((uint64_t)(exponent + 15) << 10) | (mantissa & 0x3ffu);
}

static uint64_t from_int(c64_guest_context *c, const c64_helper *h, uint64_t value, unsigned width,
						bool unsign) {
	uint64_t mask = c64_low_mask(width);
	value &= mask;
	bool negative = !unsign && (value & (UINT64_C(1) << (width - 1)));
	uint64_t magnitude = negative ? -value & mask : value;
	if (!magnitude)
		return 0;
	unsigned top = 63u - (unsigned)__builtin_clzll(magnitude);
	unsigned bits = fraction_bits(h->size);
	if (h->size == 2) {
		uint64_t sign = negative ? 0x8000u : 0u;
		int exponent = (int)top - (int)h->shift;
		bool tiny = exponent < -14;
		if (tiny && (c->fpcr & FZ16)) {
			c->fpsr |= UFC;
			return sign;
		}
		int discard = (int)top - 10 + (tiny ? -14 - exponent : 0);
		bool inexact = false;
		unsigned mode = guest_round(c);
		uint64_t mantissa = round_significand(magnitude, discard, mode, negative, &inexact);
		if (tiny) {
			if (inexact)
				c->fpsr |= UFC | IXC;
			return sign | mantissa;
		}
		if (mantissa == 0x800u) {
			mantissa >>= 1;
			++exponent;
		}
		if (exponent > 15) {
			c->fpsr |= OFC | IXC;
			bool infinity = !mode || (mode == 1 && !negative) || (mode == 2 && negative);
			return sign | (infinity ? 0x7c00u : 0x7bffu);
		}
		if (inexact)
			c->fpsr |= IXC;
		return sign | ((uint64_t)(exponent + 15) << 10) | (mantissa & 0x3ffu);
	}
	/* A 32/64-bit integer scaled by 2^-shift (0..64) is always normal
		in binary32 and binary64. Only significand rounding can raise IXC. */
	bool inexact = false;
	uint64_t mantissa = round_significand(magnitude, (int)top - (int)bits,
											guest_round(c), negative, &inexact);
	if (inexact)
		c->fpsr |= IXC;
	unsigned bias = h->size == 4 ? 127u : 1023u;
	format f = layout(h->size);
	/* Adding the hidden bit also carries a rounded power of two into the exponent. */
	uint64_t exponent = top + bias - h->shift - 1u;
	return (negative ? f.sign : 0) | ((exponent << bits) + mantissa);
}

static double round_value(double x, unsigned mode) {
	if (mode == 4)
		return round(x);
	set_round(mode);
	return nearbyint(x);
}

static uint64_t to_int(c64_guest_context *c, const c64_helper *h, uint64_t bits, unsigned width,
						unsigned mode, bool unsign) {
	format f = layout(h->size);
	bits = operand(c, bits, f);
	if (nan_bits(bits, f)) {
		c->fpsr |= IOC;
		return 0;
	}
	c64_fp_env saved;
	enter_fp(c, &saved);
	double raw = number(bits, h->size);
	double value = h->shift ? ldexp(raw, h->shift) : raw;
	double rounded = round_value(value, mode);
	double limit = width == 16 ? (unsign ? 65536.0 : 32768.0)
								: width == 32 ? (unsign ? 4294967296.0 : 2147483648.0)
											: (unsign ? 18446744073709551616.0 : 9223372036854775808.0);
	uint64_t mask = c64_low_mask(width), result;
	if (rounded >= limit) {
		c->fpsr |= IOC;
		result = unsign ? mask : mask >> 1;
	} else if (rounded < (unsign ? 0.0 : -limit)) {
		c->fpsr |= IOC;
		result = unsign ? 0 : (mask >> 1) + 1;
	} else {
		if (rounded != value)
			c->fpsr |= IXC;
		result = rounded < 0 ? -(uint64_t)(-rounded) : (uint64_t)rounded;
	}
	leave_fp(&saved);
	return result & mask;
}

uint64_t c64_fp_lane_convert(c64_guest_context *c, const c64_helper *h, uint64_t a,
							bool to_integer, bool unsign) {
	unsigned mode = h->id == C64_H_VFCVTA
						? 4u
						: (h->id == C64_H_VFCVTZS || h->id == C64_H_VFCVTZU)
								? (((h->word >> 11) & 2u) | ((h->word >> 23) & 1u))
								: 3u;
	return to_integer ? to_int(c, h, a, h->size * 8u, mode, unsign)
						: from_int(c, h, a, h->size * 8u, unsign);
}

uint64_t c64_fp_int_convert(c64_guest_context *c, unsigned fp_size, unsigned int_size,
							bool to_integer, bool unsign, uint64_t a) {
	return c64_fp_int_convert_mode(c, fp_size, int_size, 3u, to_integer, unsign, a);
}

uint64_t c64_fp_int_convert_mode(c64_guest_context *c, unsigned fp_size, unsigned int_size,
								unsigned mode, bool to_integer, bool unsign, uint64_t a) {
	c64_helper tmp = {.size = (uint8_t)fp_size, .shift = 0};
	return to_integer ? to_int(c, &tmp, a, int_size * 8u, mode, unsign)
						: from_int(c, &tmp, a, int_size * 8u, unsign);
}

uint64_t c64_fp_round(c64_guest_context *c, c64_helper_id id, unsigned size, uint64_t bits) {
	format f = layout(size);
	bits = operand(c, bits, f);
	bool bounded = id >= C64_H_FRINT32Z && id <= C64_H_FRINT64X;
	unsigned bound = (id == C64_H_FRINT32Z || id == C64_H_FRINT32X) ? 32u : 64u;
	if (!bounded && nan_bits(bits, f))
		return quiet_nan(c, bits, f);
	unsigned mode = guest_round(c);
	if (id >= C64_H_FRINTN && id <= C64_H_FRINTA)
		mode = (unsigned)id - C64_H_FRINTN;
	if (id == C64_H_FRINT32Z || id == C64_H_FRINT64Z)
		mode = 3;
	c64_fp_env saved;
	enter_fp(c, &saved);
	double value = number(bits, size), rounded = round_value(value, mode);
	double limit = bound == 32 ? 2147483648.0 : 9223372036854775808.0;
	if (bounded && !(rounded >= -limit && rounded < limit)) {
		c->fpsr |= IOC;
		rounded = -limit;
	} else if ((bounded || id == C64_H_FRINTX) && value != rounded)
		c->fpsr |= IXC;
	uint64_t result = size == 2 ? double_to_fp16(c, pack64(rounded))
								: size == 4 ? pack32((float)rounded)
											: pack64(rounded);
	leave_fp(&saved);
	return result;
}

uint64_t c64_fp_recip(c64_guest_context *c, unsigned size, uint64_t bits, bool rsqrt) {
	format f = layout(size);
	bits = operand(c, bits, f);
	if (nan_bits(bits, f))
		return quiet_nan(c, bits, f);
	uint64_t sign = bits & f.sign;
	uint64_t mag = bits & ~f.sign;
	if (!mag) {
		c->fpsr |= DZC;
		return sign | f.exponent;
	}
	if (rsqrt && sign) {
		c->fpsr |= IOC;
		return f.exponent | f.quiet;
	}
	if (mag == f.exponent)
		return sign;
	double v = fabs(number(bits, size));
	int exp = 0;
	double m = frexp(v, &exp) * 2.0; /* [1.0, 2.0) */
	int e = exp - 1;
	double est_val;
	if (!rsqrt) {
		unsigned scaled = 256u + (unsigned)((m - 1.0) * 256.0);
		if (scaled > 511u)
			scaled = 511u;
		unsigned a = scaled * 2u + 1u;
		unsigned b = (1u << 19) / a;
		unsigned est = (b + 1u) >> 1;
		est_val = ldexp((double)est / 256.0, -e - 1);
	} else {
		bool odd = (e & 1) != 0;
		unsigned k = (unsigned)((m - 1.0) * 128.0);
		if (k > 127u)
			k = 127u;
		unsigned a = odd ? (514u + 4u * k) : (257u + 2u * k);
		uint64_t q = (UINT64_C(1) << 28) / a;
		unsigned b = (unsigned)sqrt((double)q);
		while ((uint64_t)(b + 1u) * (b + 1u) * a < (UINT64_C(1) << 28))
			++b;
		while ((uint64_t)b * b * a >= (UINT64_C(1) << 28))
			--b;
		unsigned est = (b + 1u) >> 1;
		int out_e = -((e >= 0 ? e : e - 1) / 2) - 1;
		est_val = ldexp((double)est / 256.0, out_e);
	}
	c64_fp_env saved;
	enter_fp(c, &saved);
	uint64_t res = size == 2 ? double_to_fp16(c, pack64(est_val))
							: size == 4 ? pack32((float)est_val)
										: pack64(est_val);
	leave_fp(&saved);
	return sign | (res & ~f.sign);
}

uint64_t c64_fp_recip_step(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b, bool rsqrt) {
	format f = layout(size);
	a = operand(c, a, f);
	b = operand(c, b, f);
	if (nan_bits(a, f))
		return quiet_nan(c, a, f);
	if (nan_bits(b, f))
		return quiet_nan(c, b, f);
	uint64_t ma = a & ~f.sign, mb = b & ~f.sign;
	if ((!ma && mb == f.exponent) || (!mb && ma == f.exponent)) {
		if (size == 2)
			return rsqrt ? 0x3e00u : 0x4000u;
		double k = rsqrt ? 1.5 : 2.0;
		return size == 4 ? pack32((float)k) : pack64(k);
	}
	if (size == 2) {
		c64_fp_env saved;
		enter_fp(c, &saved);
		set_round(3);
		volatile double da = number(a, 2), db = number(b, 2);
		double r = rsqrt ? fma(-da, db, 3.0) * 0.5 : fma(-da, db, 2.0);
		uint64_t d = pack64(r);
#if defined(__riscv)
		__asm__ volatile("" : "+r"(d) : : "memory");
#endif
		uint32_t raised = exceptions();
		leave_fp(&saved);
		c->fpsr |= raised & (IOC | DZC);
		if (nan_bits(d, layout(8)))
			return 0x7e00u;
		if ((raised & IXC) && (d & UINT64_C(0x7ff0000000000000)) != UINT64_C(0x7ff0000000000000))
			d |= 1u;
		return double_to_fp16(c, d);
	}
	c64_fp_env saved;
	enter_fp(c, &saved);
	uint64_t res;
	if (size == 4) {
		volatile float fa = (float)number(a, 4), fb = (float)number(b, 4);
		float r = rsqrt ? fmaf(-fa, fb, 3.0f) * 0.5f : fmaf(-fa, fb, 2.0f);
		res = pack32(r);
	} else {
		volatile double da = number(a, 8), db = number(b, 8);
		double r = rsqrt ? fma(-da, db, 3.0) * 0.5 : fma(-da, db, 2.0);
		res = pack64(r);
	}
#if defined(__riscv)
	__asm__ volatile("" : "+r"(res) : : "memory");
#endif
	uint32_t raised = exceptions();
	leave_fp(&saved);
	if (nan_bits(res, f))
		res = f.exponent | f.quiet;
	return finish(c, res, f, raised);
}

uint64_t c64_fp_mulx(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b) {
	format f = layout(size);
	a = operand(c, a, f);
	b = operand(c, b, f);
	if (snan(a, f))
		return quiet_nan(c, a, f);
	if (snan(b, f))
		return quiet_nan(c, b, f);
	if (nan_bits(a, f))
		return quiet_nan(c, a, f);
	if (nan_bits(b, f))
		return quiet_nan(c, b, f);
	uint64_t ma = a & ~f.sign, mb = b & ~f.sign;
	if ((!ma && mb == f.exponent) || (!mb && ma == f.exponent)) {
		uint64_t two = size == 2 ? UINT64_C(0x4000)
								: size == 4 ? UINT64_C(0x40000000) : UINT64_C(0x4000000000000000);
		return ((a ^ b) & f.sign) | two;
	}
	return c64_fp_arithmetic(c, C64_H_FMUL, size, a, b, 0);
}

uint64_t c64_fp_recipx(c64_guest_context *c, unsigned size, uint64_t bits) {
	format f = layout(size);
	bits = operand(c, bits, f);
	if (nan_bits(bits, f))
		return quiet_nan(c, bits, f);
	uint64_t sign = bits & f.sign;
	unsigned frac_bits = fraction_bits(size);
	uint64_t exp_mask = f.exponent >> frac_bits;
	uint64_t exp = (bits & f.exponent) >> frac_bits;
	if (exp == exp_mask)
		return sign;
	uint64_t out_exp = exp == 0 ? (exp_mask - 1u) : (~exp & exp_mask);
	return sign | (out_exp << frac_bits);
}

uint64_t c64_fp_fcvtxn(c64_guest_context *c, uint64_t bits) {
	format from = layout(8), to = layout(4);
	bits = operand(c, bits, from);
	bool negative = (bits & from.sign) != 0;
	uint64_t sign = negative ? to.sign : 0, fraction = bits & from.fraction;
	uint64_t exp = (bits & from.exponent) >> 52;
	if (exp == 0x7ffu) {
		if (!fraction)
			return sign | to.exponent;
		if (snan(bits, from))
			c->fpsr |= IOC;
		if (c->fpcr & DN)
			return to.exponent | to.quiet;
		return sign | to.exponent | to.quiet | (fraction >> 29);
	}
	if (!exp && !fraction)
		return sign;
	int exponent = exp ? (int)exp - 1023 : -1022;
	uint64_t hidden = UINT64_C(1) << 52;
	if (exp)
		fraction |= hidden;
	while (fraction < hidden) {
		fraction <<= 1;
		--exponent;
	}
	bool tiny = exponent < -126;
	if (tiny && (c->fpcr & FZ)) {
		c->fpsr |= UFC;
		return sign;
	}
	unsigned discard = (unsigned)(29 + (tiny ? -126 - exponent : 0));
	uint64_t whole = discard < 64u ? (fraction >> discard) : 0;
	uint64_t rem = discard < 64u ? (fraction & c64_low_mask(discard)) : fraction;
	bool inexact = rem != 0;
	if (inexact)
		whole |= 1u;
	if (tiny) {
		if (inexact)
			c->fpsr |= UFC | IXC;
		return sign | whole;
	}
	if (exponent > 127) {
		c->fpsr |= OFC | IXC;
		return sign | UINT64_C(0x7f7fffff);
	}
	if (inexact)
		c->fpsr |= IXC;
	return sign | ((uint64_t)(exponent + 127) << 23) | (whole & to.fraction);
}

uint32_t c64_fp_compare(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b, bool signaling) {
	format f = layout(size);
	a = operand(c, a, f);
	b = operand(c, b, f);
	if (nan_bits(a, f) || nan_bits(b, f)) {
		if (snan(a, f) || snan(b, f) || signaling)
			c->fpsr |= IOC;
		return 0x30000000;
	}
	/* Ordered integer keys also work when the caller flushes host subnormals. */
	if ((a & ~f.sign) == 0 && (b & ~f.sign) == 0)
		return 0x60000000;
	uint64_t x = ordered_key(a, f), y = ordered_key(b, f);
	return x == y ? 0x60000000 : x < y ? 0x80000000 : 0x20000000;
}

static uint32_t bf16_to_f32_fz(uint16_t x) {
	if ((x & 0x7f80u) == 0)
		return (uint32_t)(x & 0x8000u) << 16;
	return (uint32_t)x << 16;
}

static uint32_t f32_bf_canonical(uint32_t u) {
	if ((u & 0x7f800000u) == 0x7f800000u && (u & 0x007fffffu) != 0)
		return 0x7fc00000u;
	if ((u & 0x7f800000u) == 0)
		return u & 0x80000000u;
	return u;
}

uint16_t c64_bf16_convert(c64_guest_context *c, uint32_t f32) {
	if ((f32 & 0x7f800000u) == 0x7f800000u) {
		if (f32 & 0x007fffffu) {
			if (!(f32 & 0x00400000u))
				c->fpsr |= IOC;
			return (c->fpcr & DN) ? 0x7fc0u : (uint16_t)((f32 >> 16) | 0x0040u);
		}
		return (uint16_t)(f32 >> 16);
	}
	if ((f32 & 0x7f800000u) == 0) {
		if (!(f32 & 0x007fffffu))
			return (uint16_t)((f32 >> 16) & 0x8000u);
		if (c->fpcr & FZ) {
			c->fpsr |= IDC;
			return (uint16_t)((f32 >> 16) & 0x8000u);
		}
		uint32_t bias = 0x7fffu + ((f32 >> 16) & 1u);
		uint32_t rounded = (f32 + bias) >> 16;
		if (f32 & 0xffffu) {
			c->fpsr |= IXC;
			if ((rounded & 0x7f80u) == 0)
				c->fpsr |= UFC;
		}
		return (uint16_t)rounded;
	}
	uint32_t bias = 0x7fffu + ((f32 >> 16) & 1u);
	uint32_t rounded = (f32 + bias) >> 16;
	if (f32 & 0xffffu)
		c->fpsr |= IXC;
	if ((rounded & 0x7f80u) == 0x7f80u)
		c->fpsr |= OFC | IXC;
	return (uint16_t)rounded;
}

uint32_t c64_bf16_mla(uint32_t acc, uint16_t a, uint16_t b) {
	c64_guest_context def = {.fpcr = 0};
	c64_fp_env saved;
	enter_fp(&def, &saved);
	float fa = unpack32(bf16_to_f32_fz(a));
	float fb = unpack32(bf16_to_f32_fz(b));
	float fc = unpack32(f32_bf_canonical(acc));
	float r = fmaf(fa, fb, fc);
	leave_fp(&saved);
	return f32_bf_canonical((uint32_t)pack32(r));
}

static uint32_t bf_add_rto(uint32_t ua, uint32_t ub) {
	ua = f32_bf_canonical(ua);
	ub = f32_bf_canonical(ub);
	bool a_nan = (ua & 0x7f800000u) == 0x7f800000u && (ua & 0x007fffffu) != 0;
	bool b_nan = (ub & 0x7f800000u) == 0x7f800000u && (ub & 0x007fffffu) != 0;
	if (a_nan || b_nan)
		return 0x7fc00000u;
	bool a_inf = (ua & 0x7fffffffu) == 0x7f800000u;
	bool b_inf = (ub & 0x7fffffffu) == 0x7f800000u;
	if (a_inf || b_inf) {
		if (a_inf && b_inf && ((ua ^ ub) & 0x80000000u))
			return 0x7fc00000u;
		return a_inf ? ua : ub;
	}
	bool a_zero = (ua & 0x7fffffffu) == 0;
	bool b_zero = (ub & 0x7fffffffu) == 0;
	if (a_zero && b_zero)
		return ua & ub & 0x80000000u;
	if (a_zero)
		return ub;
	if (b_zero)
		return ua;
	uint32_t sa = ua >> 31, sb = ub >> 31;
	int ea = (int)((ua >> 23) & 0xffu), eb = (int)((ub >> 23) & 0xffu);
	uint64_t ma = (uint64_t)((ua & 0x7fffffu) | 0x800000u) << 3;
	uint64_t mb = (uint64_t)((ub & 0x7fffffu) | 0x800000u) << 3;
	if (eb > ea || (eb == ea && mb > ma)) {
		uint32_t ts = sa; sa = sb; sb = ts;
		int te = ea; ea = eb; eb = te;
		uint64_t tm = ma; ma = mb; mb = tm;
	}
	int diff = ea - eb;
	if (diff >= 28)
		mb = 1u;
	else if (diff > 0) {
		uint64_t lost = mb & c64_low_mask((unsigned)diff);
		mb = (mb >> (unsigned)diff) | (lost ? 1u : 0u);
	}
	uint64_t m;
	if (sa == sb) {
		m = ma + mb;
		if (m >= (UINT64_C(1) << 27)) {
			uint64_t st = m & 1u;
			m = (m >> 1) | st;
			++ea;
		}
	} else {
		m = ma - mb;
		if (m == 0u)
			return 0u;
		while (m < (UINT64_C(1) << 26)) {
			m <<= 1;
			--ea;
		}
	}
	if (ea <= 0)
		return sa << 31;
	if (ea >= 255)
		return (sa << 31) | 0x7f800000u;
	uint32_t sig = (uint32_t)(m >> 3);
	if ((m & 7u) != 0u)
		sig |= 1u;
	return (sa << 31) | ((uint32_t)ea << 23) | (sig & 0x7fffffu);
}

uint32_t c64_bf16_dot(uint32_t acc, const uint16_t *a, const uint16_t *b, unsigned count) {
	c64_guest_context def = {.fpcr = 0};
	c64_fp_env saved;
	enter_fp(&def, &saved);
	uint32_t p[4] = {0};
	for (unsigned k = 0; k < count; ++k) {
		float fa = unpack32(bf16_to_f32_fz(a[k]));
		float fb = unpack32(bf16_to_f32_fz(b[k]));
		p[k] = f32_bf_canonical((uint32_t)pack32(fa * fb));
	}
	leave_fp(&saved);
	uint32_t psum = bf_add_rto(p[0], p[1]);
	if (count == 4u)
		psum = bf_add_rto(psum, bf_add_rto(p[2], p[3]));
	return bf_add_rto(acc, psum);
}

c64_exit_kind c64_fp(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	if (h->id == C64_H_VLDR_LITERAL) {
		uint8_t data[16] = {0};
		c64_status st = c64_vm_read(e->vm, c->pc.value + h->offset, data, h->size, fault);
		if (st != C64_OK)
			return c64_memory_exit(st);
		uint64_t lo = h->size == 4 ? c64_load_le32(data) : c64_load_le64(data);
		uint64_t hi = h->size == 16 ? c64_load_le64(data + 8) : 0;
		c->v[h->rd] = (c64_vector128){.lo = lo, .hi = hi};
		return C64_EXIT_BLOCK;
	}
	if (h->id == C64_H_FJCVTZS) {
		uint64_t bits = operand(c, c->v[h->rn].lo, layout(8));
		uint64_t sign = bits >> 63;
		unsigned exp_raw = (unsigned)((bits >> 52) & 0x7ffu);
		uint64_t frac = bits & ((UINT64_C(1) << 52) - 1u);
		uint32_t wd = 0;
		bool z_flag = false;
		if (exp_raw == 0x7ffu) {
			c->fpsr |= IOC;
		} else if (exp_raw == 0 && frac == 0) {
			z_flag = (sign == 0);
		} else {
			int exp;
			uint64_t m;
			if (exp_raw == 0) {
				exp = -1022;
				m = frac;
			} else {
				exp = (int)exp_raw - 1023;
				m = (UINT64_C(1) << 52) | frac;
			}
			if (exp < 0) {
				c->fpsr |= IXC;
			} else if (exp >= 84) {
				c->fpsr |= IOC;
			} else if (exp <= 52) {
				unsigned shift = (unsigned)(52 - exp);
				uint64_t mag = m >> shift;
				bool lost = shift > 0 && (m & ((UINT64_C(1) << shift) - 1u)) != 0;
				int64_t sv = sign ? -(int64_t)mag : (int64_t)mag;
				wd = (uint32_t)sv;
				if (sv < INT32_MIN || sv > INT32_MAX)
					c->fpsr |= IOC;
				else if (lost)
					c->fpsr |= IXC;
				else
					z_flag = true;
			} else {
				unsigned lshift = (unsigned)(exp - 52);
				uint32_t mag32 = (uint32_t)(m << lshift);
				wd = sign ? (uint32_t)(0u - mag32) : mag32;
				c->fpsr |= IOC;
			}
		}
		c64_set_gpr(c, h->rd, wd);
		c->nzcv = z_flag ? 0x40000000u : 0u;
		return C64_EXIT_BLOCK;
	}
	uint64_t a = c->v[h->rn].lo, b = c->v[h->rm].lo, result;
	format f = layout(h->size);
	a &= f.sign | f.exponent | f.fraction;
	switch (h->id) {
	case C64_H_S_TO_W:
	case C64_H_D_TO_X:
	case C64_H_H_TO_GPR: c64_set_gpr(c, h->rd, a); return C64_EXIT_BLOCK;
	case C64_H_HIGH_TO_X: c64_set_gpr(c, h->rd, c->v[h->rn].hi); return C64_EXIT_BLOCK;
	case C64_H_X_TO_HIGH: c->v[h->rd].hi = c64_gpr(c, h->rn); return C64_EXIT_BLOCK;
	case C64_H_W_TO_S: result = (uint32_t)c64_gpr(c, h->rn); break;
	case C64_H_X_TO_D: result = c64_gpr(c, h->rn); break;
	case C64_H_GPR_TO_H: result = (uint16_t)c64_gpr(c, h->rn); break;
	case C64_H_FMOV: result = a; break;
	case C64_H_FABS: result = a & ~f.sign; break;
	case C64_H_FABD: result = c64_fp_arithmetic(c, C64_H_FSUB, h->size, a, b, 0) & ~f.sign; break;
	case C64_H_FNEG: result = a ^ f.sign; break;
	case C64_H_FIMM: {
		unsigned imm = (h->word >> 13) & 255;
		unsigned exp = (imm & 64) ? (h->size == 2 ? 12u : h->size == 4 ? 124u : 1020u)
								: (h->size == 2 ? 16u : h->size == 4 ? 128u : 1024u);
		unsigned fraction = fraction_bits(h->size);
		result = ((imm & 128) ? f.sign : 0) | ((uint64_t)(exp + ((imm >> 4) & 3)) << fraction) |
				((uint64_t)(imm & 15) << (fraction - 4));
		break;
	}
	case C64_H_FCSEL:
		result = c64_condition_holds((c64_condition)((h->word >> 12) & 15), c->nzcv)
					? a
					: b & (f.sign | f.exponent | f.fraction);
		break;
	case C64_H_FCCMP:
		if (!c64_condition_holds((c64_condition)((h->word >> 12) & 15), c->nzcv)) {
			c->nzcv = (h->word & 15) << 28;
			return C64_EXIT_BLOCK;
		}
		[[fallthrough]];
	case C64_H_FCMP:
	case C64_H_FCMP_ZERO:
		c->nzcv = c64_fp_compare(c, h->size, a, h->id == C64_H_FCMP_ZERO ? 0 : b, (h->word & 16u) != 0);
		return C64_EXIT_BLOCK;
	case C64_H_SCVTF:
	case C64_H_UCVTF:
	case C64_H_FIX_SCVTF:
	case C64_H_FIX_UCVTF:
		result =
			from_int(c, h, c64_gpr(c, h->rn), h->word >> 31 ? 64u : 32u, (h->word & (1u << 16)) != 0);
		break;
	case C64_H_FCVT_TO_S:
	case C64_H_FCVT_S_H: result = c64_fp_precision(c, h->size, 4, a); break;
	case C64_H_FCVT_TO_D:
	case C64_H_FCVT_D_H: result = c64_fp_precision(c, h->size, 8, a); break;
	case C64_H_FCVT_H_S:
	case C64_H_FCVT_H_D: result = c64_fp_precision(c, h->size, 2, a); break;
	case C64_H_BFCVT: result = c64_bf16_convert(c, (uint32_t)a); break;
	case C64_H_FRECPX: result = c64_fp_recipx(c, h->size, a); break;
	case C64_H_LANE_SCVTF:
	case C64_H_LANE_UCVTF:
	case C64_H_LANE_FIXED_SCVTF:
	case C64_H_LANE_FIXED_UCVTF:
		result = from_int(c, h, a, h->size * 8u, (h->word & (1u << 29)) != 0);
		break;
	default:
		if ((h->id >= C64_H_FCVTNS && h->id <= C64_H_FCVTAU) || h->id == C64_H_FIX_FCVTZS ||
			h->id == C64_H_FIX_FCVTZU) {
			unsigned mode = (h->word & (1u << 18)) ? 4u : (h->word >> 19) & 3;
			c64_set_gpr(c, h->rd,
						to_int(c, h, a, h->word >> 31 ? 64u : 32u, mode, (h->word & (1u << 16)) != 0));
			return C64_EXIT_BLOCK;
		}
		if ((h->id >= C64_H_LANE_FCVTNS && h->id <= C64_H_LANE_FCVTAU) ||
			h->id == C64_H_LANE_FIXED_FCVTZS || h->id == C64_H_LANE_FIXED_FCVTZU) {
			unsigned mode = h->shift ? 3u : ((unsigned)h->id - C64_H_LANE_FCVTNS) / 2;
			result = to_int(c, h, a, h->size * 8u, mode, (h->word & (1u << 29)) != 0);
			break;
		}
		if (h->id >= C64_H_FRINTN && h->id <= C64_H_FRINT64X)
			result = c64_fp_round(c, h->id, h->size, a);
		else
			result = c64_fp_arithmetic(c, h->id, h->size, a, b, c->v[h->ra].lo);
		break;
	}
	c->v[h->rd] = (c64_vector128){.lo = result};
	return C64_EXIT_BLOCK;
}
