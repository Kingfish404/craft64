#define _GNU_SOURCE
#include "craft64/thunk.h"
#include "core/abi/rv64_abi.h"
#include "bridge/thunk/host_thunk.h"
#include "bridge/thunk/thunk_libc_internal.h"
#include "core/vm/vm.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

static bool matches(const c64_thunk *entry, const char *soname, const char *symbol, const char *version) {
	return !strcmp(entry->soname, soname) && !strcmp(entry->symbol, symbol) &&
			(entry->version == version || (entry->version && version && !strcmp(entry->version, version)));
}

c64_status c64_thunk_validate(const c64_thunk_table *table) {
	if (!table || (table->count && !table->entries))
		return C64_ERR_ARGUMENT;
	for (size_t i = 0; i < table->count; ++i) {
		const c64_thunk *entry = &table->entries[i];
		if (!entry->soname || !*entry->soname || !entry->symbol || !*entry->symbol || !entry->invoke ||
			(entry->version && !*entry->version))
			return C64_ERR_ARGUMENT;
		for (size_t j = 0; j < i; ++j)
			if (matches(&table->entries[j], entry->soname, entry->symbol, entry->version))
				return C64_ERR_ARGUMENT;
	}
	return C64_OK;
}

c64_status c64_thunk_resolve(const c64_thunk_table *table, const char *soname, const char *symbol,
							const char *version, uint64_t *selector) {
	if (!selector)
		return C64_ERR_ARGUMENT;
	*selector = 0;
	if (!table || (table->count && !table->entries) || !soname || !symbol)
		return C64_ERR_ARGUMENT;
	for (size_t i = 0; i < table->count; ++i)
		if (matches(&table->entries[i], soname, symbol, version)) {
			*selector = i + 1;
			return C64_OK;
		}
	return C64_ERR_NOT_FOUND;
}

c64_status c64_thunk_read(c64_vm *vm, uint64_t address, void *out, size_t size) {
	return vm ? c64_vm_access_read(vm, address, out, size, nullptr) : C64_ERR_ARGUMENT;
}

c64_status c64_thunk_write(c64_vm *vm, uint64_t address, const void *data, size_t size) {
	return vm ? c64_vm_access_write(vm, address, data, size, nullptr) : C64_ERR_ARGUMENT;
}

static uint16_t rd16(const uint8_t *p) {
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static bool pread_full(int fd, void *buf, size_t len, uint64_t off) {
	uint8_t *dst = buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = pread(fd, dst + done, len - done, (off_t)(off + done));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		done += (size_t)n;
	}
	return true;
}

typedef struct {
	const char *name;
	uint16_t kind;
} sym_kind_map;

static const sym_kind_map libc_syms[] = {
	{"memcpy", C64_LIBC_MEMCPY},
	{"mempcpy", C64_LIBC_MEMPCPY},
	{"__mempcpy", C64_LIBC_MEMPCPY},
	{"memmove", C64_LIBC_MEMMOVE},
	{"bcopy", C64_LIBC_BCOPY},
	{"memset", C64_LIBC_MEMSET},
	{"memcmp", C64_LIBC_MEMCMP},
	{"bcmp", C64_LIBC_BCMP},
	{"__memcmpeq", C64_LIBC_BCMP},
	{"strlen", C64_LIBC_STRLEN},
	{"strnlen", C64_LIBC_STRNLEN},
	{"strcmp", C64_LIBC_STRCMP},
	{"strncmp", C64_LIBC_STRNCMP},
	{"strchr", C64_LIBC_STRCHR},
	{"index", C64_LIBC_STRCHR},
	{"strchrnul", C64_LIBC_STRCHRNUL},
	{"strrchr", C64_LIBC_STRRCHR},
	{"rindex", C64_LIBC_STRRCHR},
	{"memchr", C64_LIBC_MEMCHR},
	{"memrchr", C64_LIBC_MEMRCHR},
	{"rawmemchr", C64_LIBC_RAWMEMCHR},
	{"__rawmemchr", C64_LIBC_RAWMEMCHR},
	{"strcpy", C64_LIBC_STRCPY},
	{"stpcpy", C64_LIBC_STPCPY},
	{"__stpcpy", C64_LIBC_STPCPY},
	{"strncpy", C64_LIBC_STRNCPY},
	{"stpncpy", C64_LIBC_STPNCPY},
	{"__stpncpy", C64_LIBC_STPNCPY},
	{"strcat", C64_LIBC_STRCAT},
	{"strncat", C64_LIBC_STRNCAT},
	{"strlcpy", C64_LIBC_STRLCPY},
	{"strlcat", C64_LIBC_STRLCAT},
	{"strstr", C64_LIBC_STRSTR},
	{"memmem", C64_LIBC_MEMMEM},
	{"strspn", C64_LIBC_STRSPN},
	{"strcspn", C64_LIBC_STRCSPN},
	{"strpbrk", C64_LIBC_STRPBRK},
	{"__memcpy_chk", C64_LIBC_MEMCPY_CHK},
	{"__mempcpy_chk", C64_LIBC_MEMPCPY_CHK},
	{"__memmove_chk", C64_LIBC_MEMMOVE_CHK},
	{"__memset_chk", C64_LIBC_MEMSET_CHK},
	{"__strcpy_chk", C64_LIBC_STRCPY_CHK},
	{"__stpcpy_chk", C64_LIBC_STPCPY_CHK},
	{"__strncpy_chk", C64_LIBC_STRNCPY_CHK},
	{"__stpncpy_chk", C64_LIBC_STPNCPY_CHK},
	{"__strcat_chk", C64_LIBC_STRCAT_CHK},
	{"__strncat_chk", C64_LIBC_STRNCAT_CHK},
	{"__strlcpy_chk", C64_LIBC_STRLCPY_CHK},
	{"__strlcat_chk", C64_LIBC_STRLCAT_CHK},
	{"bzero", C64_LIBC_BZERO},
	{"__bzero", C64_LIBC_BZERO},
	{"explicit_bzero", C64_LIBC_BZERO},
	{"__explicit_bzero_chk", C64_LIBC_EXPLICIT_BZERO_CHK},
	{"wmemcpy", C64_LIBC_WMEMCPY},
	{"wmempcpy", C64_LIBC_WMEMPCPY},
	{"wmemmove", C64_LIBC_WMEMMOVE},
	{"wmemset", C64_LIBC_WMEMSET},
	{"wmemcmp", C64_LIBC_WMEMCMP},
	{"wmemchr", C64_LIBC_WMEMCHR},
	{"__wmemcpy_chk", C64_LIBC_WMEMCPY_CHK},
	{"__wmempcpy_chk", C64_LIBC_WMEMPCPY_CHK},
	{"__wmemmove_chk", C64_LIBC_WMEMMOVE_CHK},
	{"__wmemset_chk", C64_LIBC_WMEMSET_CHK},
	{"wcslen", C64_LIBC_WCSLEN},
	{"strcasecmp", C64_LIBC_STRCASECMP},
	{"__strcasecmp", C64_LIBC_STRCASECMP},
	{"strncasecmp", C64_LIBC_STRNCASECMP},
	{"clock_gettime", C64_LIBC_CLOCK_GETTIME},
	{"__clock_gettime", C64_LIBC_CLOCK_GETTIME},
	{"gettimeofday", C64_LIBC_GETTIMEOFDAY},
	{"__gettimeofday", C64_LIBC_GETTIMEOFDAY},
	{"clock_getres", C64_LIBC_CLOCK_GETRES},
	{"__clock_getres", C64_LIBC_CLOCK_GETRES},
	{"malloc", C64_LIBC_MALLOC},
	{"__libc_malloc", C64_LIBC_MALLOC},
	{"free", C64_LIBC_FREE},
	{"__libc_free", C64_LIBC_FREE},
	{"cfree", C64_LIBC_FREE},
	{"calloc", C64_LIBC_CALLOC},
	{"__libc_calloc", C64_LIBC_CALLOC},
	{"realloc", C64_LIBC_REALLOC},
	{"__libc_realloc", C64_LIBC_REALLOC},
	{"reallocarray", C64_LIBC_REALLOCARRAY},
	{"__libc_reallocarray", C64_LIBC_REALLOCARRAY},
	{"malloc_usable_size", C64_LIBC_MALLOC_USABLE_SIZE},
	{"_Znwm", C64_LIBC_OP_NEW},
	{"_Znam", C64_LIBC_OP_NEW},
	{"_ZnwmRKSt9nothrow_t", C64_LIBC_OP_NEW_NOTHROW},
	{"_ZnamRKSt9nothrow_t", C64_LIBC_OP_NEW_NOTHROW},
	{"_ZdlPv", C64_LIBC_FREE},
	{"_ZdlPvm", C64_LIBC_FREE},
	{"_ZdaPv", C64_LIBC_FREE},
	{"_ZdaPvm", C64_LIBC_FREE},
	{"_ZdlPvRKSt9nothrow_t", C64_LIBC_FREE},
	{"_ZdaPvRKSt9nothrow_t", C64_LIBC_FREE},
};

static const sym_kind_map libm_syms[] = {
	{"sin", C64_LIBM_SIN},             {"cos", C64_LIBM_COS},
	{"tan", C64_LIBM_TAN},             {"asin", C64_LIBM_ASIN},
	{"acos", C64_LIBM_ACOS},           {"atan", C64_LIBM_ATAN},
	{"sinh", C64_LIBM_SINH},           {"cosh", C64_LIBM_COSH},
	{"tanh", C64_LIBM_TANH},           {"asinh", C64_LIBM_ASINH},
	{"acosh", C64_LIBM_ACOSH},         {"atanh", C64_LIBM_ATANH},
	{"exp", C64_LIBM_EXP},             {"exp2", C64_LIBM_EXP2},
	{"expm1", C64_LIBM_EXPM1},         {"log", C64_LIBM_LOG},
	{"log2", C64_LIBM_LOG2},           {"log10", C64_LIBM_LOG10},
	{"log1p", C64_LIBM_LOG1P},         {"sqrt", C64_LIBM_SQRT},
	{"cbrt", C64_LIBM_CBRT},           {"erf", C64_LIBM_ERF},             {"erfc", C64_LIBM_ERFC},
	{"tgamma", C64_LIBM_TGAMMA},       {"floor", C64_LIBM_FLOOR},
	{"ceil", C64_LIBM_CEIL},           {"trunc", C64_LIBM_TRUNC},
	{"round", C64_LIBM_ROUND},         {"rint", C64_LIBM_RINT},
	{"nearbyint", C64_LIBM_NEARBYINT}, {"atan2", C64_LIBM_ATAN2},
	{"pow", C64_LIBM_POW},             {"hypot", C64_LIBM_HYPOT},
	{"fmod", C64_LIBM_FMOD},           {"remainder", C64_LIBM_REMAINDER},
	{"copysign", C64_LIBM_COPYSIGN},   {"fma", C64_LIBM_FMA},
	{"ldexp", C64_LIBM_LDEXP},         {"scalbn", C64_LIBM_SCALBN},
	{"sinf", C64_LIBM_SINF},           {"cosf", C64_LIBM_COSF},
	{"tanf", C64_LIBM_TANF},           {"asinf", C64_LIBM_ASINF},
	{"acosf", C64_LIBM_ACOSF},         {"atanf", C64_LIBM_ATANF},
	{"sinhf", C64_LIBM_SINHF},         {"coshf", C64_LIBM_COSHF},
	{"tanhf", C64_LIBM_TANHF},         {"asinhf", C64_LIBM_ASINHF},
	{"acoshf", C64_LIBM_ACOSHF},       {"atanhf", C64_LIBM_ATANHF},
	{"expf", C64_LIBM_EXPF},           {"exp2f", C64_LIBM_EXP2F},
	{"expm1f", C64_LIBM_EXPM1F},       {"logf", C64_LIBM_LOGF},
	{"log2f", C64_LIBM_LOG2F},         {"log10f", C64_LIBM_LOG10F},
	{"log1pf", C64_LIBM_LOG1PF},       {"sqrtf", C64_LIBM_SQRTF},
	{"cbrtf", C64_LIBM_CBRTF},         {"erff", C64_LIBM_ERFF},           {"erfcf", C64_LIBM_ERFCF},
	{"tgammaf", C64_LIBM_TGAMMAF},     {"floorf", C64_LIBM_FLOORF},
	{"ceilf", C64_LIBM_CEILF},         {"truncf", C64_LIBM_TRUNCF},
	{"roundf", C64_LIBM_ROUNDF},       {"rintf", C64_LIBM_RINTF},
	{"nearbyintf", C64_LIBM_NEARBYINTF}, {"atan2f", C64_LIBM_ATAN2F},
	{"powf", C64_LIBM_POWF},           {"hypotf", C64_LIBM_HYPOTF},
	{"fmodf", C64_LIBM_FMODF},         {"remainderf", C64_LIBM_REMAINDERF},
	{"copysignf", C64_LIBM_COPYSIGNF}, {"fmaf", C64_LIBM_FMAF},
	{"ldexpf", C64_LIBM_LDEXPF},       {"scalbnf", C64_LIBM_SCALBNF},
	{"sincos", C64_LIBC_SINCOS},       {"sincosf", C64_LIBC_SINCOSF},
	/* Plain lgamma updates the guest's signgam and must run there. */
	{"lgamma_r", C64_LIBC_LGAMMA_R},   {"lgammaf_r", C64_LIBC_LGAMMAF_R},
	{"exp10", C64_LIBM_EXP10},         {"exp10f", C64_LIBM_EXP10F},
	{"pow10", C64_LIBM_EXP10},         {"pow10f", C64_LIBM_EXP10F},
	{"j0", C64_LIBM_J0},               {"j0f", C64_LIBM_J0F},
	{"j1", C64_LIBM_J1},               {"j1f", C64_LIBM_J1F},
	{"y0", C64_LIBM_Y0},               {"y0f", C64_LIBM_Y0F},
	{"y1", C64_LIBM_Y1},               {"y1f", C64_LIBM_Y1F},
	{"jn", C64_LIBM_JN},               {"jnf", C64_LIBM_JNF},
	{"yn", C64_LIBM_YN},               {"ynf", C64_LIBM_YNF},
	/* Legacy glibc -ffast-math __*_finite entry points (same ABI for finite inputs). */
	{"__exp_finite", C64_LIBM_EXP},             {"__expf_finite", C64_LIBM_EXPF},
	{"__exp2_finite", C64_LIBM_EXP2},           {"__exp2f_finite", C64_LIBM_EXP2F},
	{"__exp10_finite", C64_LIBM_EXP10},         {"__exp10f_finite", C64_LIBM_EXP10F},
	{"__log_finite", C64_LIBM_LOG},             {"__logf_finite", C64_LIBM_LOGF},
	{"__log2_finite", C64_LIBM_LOG2},           {"__log2f_finite", C64_LIBM_LOG2F},
	{"__log10_finite", C64_LIBM_LOG10},         {"__log10f_finite", C64_LIBM_LOG10F},
	{"__pow_finite", C64_LIBM_POW},             {"__powf_finite", C64_LIBM_POWF},
	{"__fmod_finite", C64_LIBM_FMOD},           {"__fmodf_finite", C64_LIBM_FMODF},
	{"__remainder_finite", C64_LIBM_REMAINDER}, {"__remainderf_finite", C64_LIBM_REMAINDERF},
	{"__atan2_finite", C64_LIBM_ATAN2},         {"__atan2f_finite", C64_LIBM_ATAN2F},
	{"__acos_finite", C64_LIBM_ACOS},           {"__acosf_finite", C64_LIBM_ACOSF},
	{"__asin_finite", C64_LIBM_ASIN},           {"__asinf_finite", C64_LIBM_ASINF},
	{"__acosh_finite", C64_LIBM_ACOSH},         {"__acoshf_finite", C64_LIBM_ACOSHF},
	{"__atanh_finite", C64_LIBM_ATANH},         {"__atanhf_finite", C64_LIBM_ATANHF},
	{"__sinh_finite", C64_LIBM_SINH},           {"__sinhf_finite", C64_LIBM_SINHF},
	{"__cosh_finite", C64_LIBM_COSH},           {"__coshf_finite", C64_LIBM_COSHF},
	{"__hypot_finite", C64_LIBM_HYPOT},         {"__hypotf_finite", C64_LIBM_HYPOTF},
	{"__j0_finite", C64_LIBM_J0},               {"__j0f_finite", C64_LIBM_J0F},
	{"__j1_finite", C64_LIBM_J1},               {"__j1f_finite", C64_LIBM_J1F},
	{"__y0_finite", C64_LIBM_Y0},               {"__y0f_finite", C64_LIBM_Y0F},
	{"__y1_finite", C64_LIBM_Y1},               {"__y1f_finite", C64_LIBM_Y1F},
	{"__jn_finite", C64_LIBM_JN},               {"__jnf_finite", C64_LIBM_JNF},
	{"__yn_finite", C64_LIBM_YN},               {"__ynf_finite", C64_LIBM_YNF},
	{"__tgamma_finite", C64_LIBM_TGAMMA},       {"__tgammaf_finite", C64_LIBM_TGAMMAF},
	{"__lgamma_r_finite", C64_LIBC_LGAMMA_R},   {"__lgammaf_r_finite", C64_LIBC_LGAMMAF_R},
	{"__sqrt_finite", C64_LIBM_SQRT},           {"__sqrtf_finite", C64_LIBM_SQRTF},
	{"drem", C64_LIBM_REMAINDER},               {"dremf", C64_LIBM_REMAINDERF},
#define C64_MV_UNARY(id, fn) \
	{"_ZGVnN2v_" #fn, C64_LIBMVEC_##id}, {"_ZGVnN4v_" #fn "f", C64_LIBMVEC_##id##F}, \
	{"_ZGVnN2v_" #fn "f", C64_LIBMVEC_##id##F2},
#define C64_MV_BINARY(id, fn) \
	{"_ZGVnN2vv_" #fn, C64_LIBMVEC_##id}, {"_ZGVnN4vv_" #fn "f", C64_LIBMVEC_##id##F}, \
	{"_ZGVnN2vv_" #fn "f", C64_LIBMVEC_##id##F2},
#include "core/vm/libmvec.def"
#undef C64_MV_UNARY
#undef C64_MV_BINARY
};

static bool libc_soname(const char *name) {
	return !strncmp(name, "libc.so", 7) || !strncmp(name, "libc-", 5) ||
			!strncmp(name, "librt.so", 8) || !strncmp(name, "librt-", 6) ||
			!strncmp(name, "libstdc++.so", 12);
}

static bool math_soname(const char *name) {
	return !strncmp(name, "libm.so", 7) || !strncmp(name, "libm-", 5) ||
			!strncmp(name, "libmvec.so", 10) || !strncmp(name, "libmvec-", 8);
}

enum { SYM_CAP = 1024, ELF_CACHE_CAP = 8 };
static_assert(sizeof(libm_syms) / sizeof(*libm_syms) <= SYM_CAP / 2);
static_assert(sizeof(libc_syms) / sizeof(*libc_syms) <= SYM_CAP / 2);

typedef struct {
	const sym_kind_map *slots[SYM_CAP];
	uint64_t first_char_mask[4];
} sym_hash_table;

static uint32_t sym_name_hash(const char *s) {
	uint32_t h = UINT32_C(2166136261);
	for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
		h ^= *p;
		h *= UINT32_C(16777619);
	}
	return h;
}

static void sym_hash_build(sym_hash_table *ht, const sym_kind_map *tbl, size_t n) {
	for (size_t i = 0; i < n; ++i) {
		unsigned char c = (unsigned char)tbl[i].name[0];
		ht->first_char_mask[c >> 6] |= UINT64_C(1) << (c & 63u);
		uint32_t idx = sym_name_hash(tbl[i].name) & (SYM_CAP - 1u);
		while (ht->slots[idx])
			idx = (idx + 1u) & (SYM_CAP - 1u);
		ht->slots[idx] = &tbl[i];
	}
}

static pthread_once_t sym_hash_once = PTHREAD_ONCE_INIT;
static sym_hash_table libc_sym_ht, libm_sym_ht;

static void init_sym_hashes(void) {
	sym_hash_build(&libc_sym_ht, libc_syms, sizeof(libc_syms) / sizeof(*libc_syms));
	sym_hash_build(&libm_sym_ht, libm_syms, sizeof(libm_syms) / sizeof(*libm_syms));
}

static uint16_t lookup_sym_hash(const sym_hash_table *ht, const char *name) {
	unsigned char c = (unsigned char)name[0];
	if (!(ht->first_char_mask[c >> 6] & (UINT64_C(1) << (c & 63u))))
		return C64_LIBC_NONE;
	uint32_t idx = sym_name_hash(name) & (SYM_CAP - 1u);
	while (ht->slots[idx]) {
		if (!strcmp(ht->slots[idx]->name, name))
			return ht->slots[idx]->kind;
		idx = (idx + 1u) & (SYM_CAP - 1u);
	}
	return C64_LIBC_NONE;
}

static pthread_mutex_t thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static inline void thunk_bloom_add(c64_vm *vm, uint64_t pc, bool is_ifunc) {
	uint64_t h1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
	uint64_t h2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
	unsigned t1 = (unsigned)(h1 & C64_THUNK_BLOOM_MASK);
	unsigned t2 = (unsigned)(h2 & C64_THUNK_BLOOM_MASK);
	__atomic_fetch_or(&vm->thunk_bloom[t1 >> 6], UINT64_C(1) << (t1 & 63u), __ATOMIC_RELEASE);
	__atomic_fetch_or(&vm->thunk_bloom[t2 >> 6], UINT64_C(1) << (t2 & 63u), __ATOMIC_RELEASE);
	if (is_ifunc) {
		unsigned i1 = (unsigned)(h1 & 255u), i2 = (unsigned)(h2 & 255u);
		__atomic_fetch_or(&vm->ifunc_bloom[i1 >> 6], UINT64_C(1) << (i1 & 63u), __ATOMIC_RELEASE);
		__atomic_fetch_or(&vm->ifunc_bloom[i2 >> 6], UINT64_C(1) << (i2 & 63u), __ATOMIC_RELEASE);
	}
}

static void publish_libc_thunk_snap_locked(c64_vm *vm) {
	unsigned count = vm->libc_thunk_count;
	c64_libc_thunk_snap *snap = nullptr;
	if (count && vm->libc_thunks) {
		snap = malloc(sizeof(*snap) + (size_t)count * sizeof(snap->slots[0]));
		if (!snap)
			return;
		snap->retired_next = nullptr;
		snap->count = count;
		memcpy(snap->slots, vm->libc_thunks, (size_t)count * sizeof(snap->slots[0]));
	}
	c64_libc_thunk_snap *old = vm->libc_thunk_snap;
	__atomic_store_n(&vm->libc_thunk_snap, snap, __ATOMIC_RELEASE);
	if (old) {
		if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
			free(old);
		} else {
			old->retired_next = vm->libc_thunk_retired;
			vm->libc_thunk_retired = old;
		}
	}
}

static unsigned slot_lower_bound(const c64_libc_slot *slots, unsigned count, uint64_t pc) {
	unsigned lo = 0, hi = count;
	while (lo < hi) {
		unsigned mid = lo + (hi - lo) / 2;
		if (slots[mid].pc < pc)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static void c64_vm_on_destroy(c64_vm *vm) {
	c64_gmalloc_destroy(vm);
	c64_host_thunk_vm_cleanup(vm);
}

static void c64_vm_clone_libc_thunks(const c64_vm *src, c64_vm *dst) {
	if (!src || !dst)
		return;
	c64_gmalloc_clone(src, dst);
	pthread_mutex_lock(&thunk_lock);
	unsigned count = __atomic_load_n(&src->libc_thunk_count, __ATOMIC_ACQUIRE);
	if (count && src->libc_thunks) {
		c64_libc_slot *copy = malloc((size_t)count * sizeof(*copy));
		if (copy) {
			memcpy(copy, src->libc_thunks, (size_t)count * sizeof(*copy));
			dst->libc_thunks = copy;
			dst->libc_thunk_cap = count;
			dst->pending_ifuncs = __atomic_load_n(&src->pending_ifuncs, __ATOMIC_ACQUIRE);
			memcpy(dst->thunk_bloom, src->thunk_bloom, sizeof(dst->thunk_bloom));
			memcpy(dst->ifunc_bloom, src->ifunc_bloom, sizeof(dst->ifunc_bloom));
			__atomic_store_n(&dst->libc_thunk_count, count, __ATOMIC_RELEASE);
			publish_libc_thunk_snap_locked(dst);
		}
	}
	pthread_mutex_unlock(&thunk_lock);
}

static const c64_thunk_hooks default_thunk_hooks = {
	.lookup_libc = c64_vm_lookup_libc_thunk,
	.resolve_ifunc = c64_vm_resolve_libc_ifunc,
	.native_libc = c64_native_libc_thunk,
	.native_libm_table = c64_native_libm_fast_table,
	.dispatch_host = c64_host_thunk_dispatch,
	.on_vm_destroy = c64_vm_on_destroy,
	.clone_thunks = c64_vm_clone_libc_thunks,
	.gmalloc_grow = c64_gmalloc_grow,
	.gmalloc_prepare = c64_gmalloc_prepare,
	.gmalloc_drain = c64_gmalloc_drain,
};

static void register_slot(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc) {
	unsigned count = vm->libc_thunk_count;
	unsigned pos = slot_lower_bound(vm->libc_thunks, count, pc);
	if (pos < count && vm->libc_thunks[pos].pc == pc) {
		if (!vm->libc_thunks[pos].is_ifunc || !is_ifunc) {
			bool was_ifunc = vm->libc_thunks[pos].is_ifunc;
			vm->libc_thunks[pos].kind = kind;
			vm->libc_thunks[pos].is_ifunc = is_ifunc;
			if (was_ifunc != is_ifunc) {
				if (is_ifunc) {
					thunk_bloom_add(vm, pc, true);
					__atomic_fetch_add(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
				} else
					__atomic_fetch_sub(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
			}
		}
		return;
	}
	if (count == vm->libc_thunk_cap) {
		unsigned next_cap = vm->libc_thunk_cap ? vm->libc_thunk_cap * 2 : 128;
		c64_libc_slot *grown = realloc(vm->libc_thunks, (size_t)next_cap * sizeof(*grown));
		if (!grown)
			return;
		vm->libc_thunks = grown;
		vm->libc_thunk_cap = next_cap;
	}
	if (pos < count)
		memmove(vm->libc_thunks + pos + 1, vm->libc_thunks + pos,
				(size_t)(count - pos) * sizeof(*vm->libc_thunks));
	vm->libc_thunks[pos] = (c64_libc_slot){.pc = pc, .kind = kind, .is_ifunc = is_ifunc};
	thunk_bloom_add(vm, pc, is_ifunc);
	if (is_ifunc)
		__atomic_fetch_add(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->thunk_hooks, &default_thunk_hooks, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->libc_thunk_count, count + 1, __ATOMIC_RELEASE);
}

void c64_vm_register_thunk_pc(c64_vm *vm, uint64_t pc, uint16_t kind, bool is_ifunc) {
	if (!vm || !pc || !kind)
		return;
	pthread_mutex_lock(&thunk_lock);
	register_slot(vm, pc, kind, is_ifunc);
	publish_libc_thunk_snap_locked(vm);
	pthread_mutex_unlock(&thunk_lock);
}

void c64_vm_register_thunk_batch(c64_vm *vm, const c64_libc_slot *slots, size_t count) {
	if (!vm || !slots || !count)
		return;
	pthread_mutex_lock(&thunk_lock);
	for (size_t i = 0; i < count; ++i)
		if (slots[i].pc && slots[i].kind)
			register_slot(vm, slots[i].pc, slots[i].kind, slots[i].is_ifunc);
	publish_libc_thunk_snap_locked(vm);
	pthread_mutex_unlock(&thunk_lock);
}

typedef struct {
	bool valid;
	dev_t dev;
	ino_t ino;
	off_t size;
	struct timespec mtime, ctime;
	uint64_t map_off;
	uint64_t bias_sub; /* load_bias = map_addr - bias_sub */
	unsigned count;
	struct {
		uint64_t st_value;
		uint16_t kind;
		bool is_ifunc;
	} syms[SYM_CAP];
} libc_elf_cache_entry;

static libc_elf_cache_entry libc_elf_cache[ELF_CACHE_CAP];
static unsigned libc_elf_cache_next;

static bool builtin_libc_thunks_enabled(void) {
	const char *env = getenv("CRAFT64_HOST_THUNKS");
	if (env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "false")))
		return false;
	return true;
}

typedef struct {
	int fd;
	const uint8_t *mem;
	size_t size;
} elf_src;

static bool elf_src_read(const elf_src *src, void *buf, size_t n, uint64_t off) {
	if (src->mem) {
		if (off > src->size || n > src->size - off)
			return false;
		memcpy(buf, src->mem + off, n);
		return true;
	}
	return pread_full(src->fd, buf, n, off);
}

static bool elf_vaddr_to_off(const uint8_t *phbuf, unsigned phnum, unsigned phent,
							uint64_t vaddr, uint64_t *off_out) {
	for (unsigned i = 0; i < phnum; ++i) {
		const uint8_t *ph = phbuf + (size_t)i * phent;
		if (rd32(ph) != 1u) /* PT_LOAD */
			continue;
		uint64_t poff = rd64(ph + 8), pvaddr = rd64(ph + 16), pfilesz = rd64(ph + 32);
		if (vaddr >= pvaddr && vaddr - pvaddr < pfilesz) {
			*off_out = poff + (vaddr - pvaddr);
			return true;
		}
	}
	return false;
}

static bool elf_dynsym_from_dynamic(const elf_src *src, const uint8_t *phbuf, unsigned phnum,
									unsigned phent, const uint8_t *dynbuf, uint64_t dyn_sz,
									uint64_t *sym_off_out, uint64_t *sym_sz_out,
									uint64_t *sym_ent_out, uint64_t *str_off_out,
									uint64_t *str_sz_out) {
	uint64_t sym_va = 0, str_va = 0, str_sz = 0, sym_ent = 0, hash_va = 0, gnuhash_va = 0;
	for (uint64_t off = 0; off + 16 <= dyn_sz; off += 16) {
		uint64_t tag = rd64(dynbuf + off), val = rd64(dynbuf + off + 8);
		if (!tag)
			break;
		switch (tag) {
		case 4: hash_va = val; break;            /* DT_HASH */
		case 5: str_va = val; break;             /* DT_STRTAB */
		case 6: sym_va = val; break;             /* DT_SYMTAB */
		case 10: str_sz = val; break;            /* DT_STRSZ */
		case 11: sym_ent = val; break;           /* DT_SYMENT */
		case 0x6ffffef5u: gnuhash_va = val; break; /* DT_GNU_HASH */
		default: break;
		}
	}
	uint64_t sym_off = 0, str_off = 0;
	if (!sym_va || !str_va || !str_sz || sym_ent < 24 || sym_ent > 128 ||
		!elf_vaddr_to_off(phbuf, phnum, phent, sym_va, &sym_off) ||
		!elf_vaddr_to_off(phbuf, phnum, phent, str_va, &str_off))
		return false;
	uint64_t nsyms = 0;
	uint64_t max_syms = (4u * 1024u * 1024u) / sym_ent;
	if (hash_va) {
		uint64_t hoff = 0;
		uint8_t hhdr[8];
		if (elf_vaddr_to_off(phbuf, phnum, phent, hash_va, &hoff) &&
			elf_src_read(src, hhdr, sizeof(hhdr), hoff))
			nsyms = rd32(hhdr + 4);
	}
	if (!nsyms && gnuhash_va) {
		uint64_t ghoff = 0;
		uint8_t gh[16];
		if (elf_vaddr_to_off(phbuf, phnum, phent, gnuhash_va, &ghoff) &&
			elf_src_read(src, gh, sizeof(gh), ghoff)) {
			uint32_t nbuckets = rd32(gh), symndx = rd32(gh + 4), maskwords = rd32(gh + 8);
			if (nbuckets > 0 && nbuckets <= 65536u && maskwords <= 65536u) {
				uint64_t buckets_off = ghoff + 16u + (uint64_t)maskwords * 8u;
				uint8_t *buckets = malloc((size_t)nbuckets * 4u);
				if (buckets && elf_src_read(src, buckets, (size_t)nbuckets * 4u, buckets_off)) {
					uint32_t max_sym = 0;
					for (uint32_t bi = 0; bi < nbuckets; ++bi) {
						uint32_t b = rd32(buckets + (size_t)bi * 4u);
						if (b > max_sym)
							max_sym = b;
					}
					if (max_sym < symndx) {
						nsyms = symndx;
					} else {
						uint64_t chain_off = buckets_off + (uint64_t)nbuckets * 4u +
											(uint64_t)(max_sym - symndx) * 4u;
						while ((uint64_t)max_sym < max_syms) {
							uint8_t cword[4];
							if (!elf_src_read(src, cword, sizeof(cword), chain_off))
								break;
							++max_sym;
							chain_off += 4u;
							if (rd32(cword) & 1u) {
								nsyms = max_sym;
								break;
							}
						}
					}
				}
				free(buckets);
			}
		}
	}
	if (!nsyms || nsyms > max_syms)
		return false;
	*sym_off_out = sym_off;
	*sym_sz_out = nsyms * sym_ent;
	*sym_ent_out = sym_ent;
	*str_off_out = str_off;
	*str_sz_out = str_sz;
	return true;
}

void c64_vm_register_libc_elf(c64_vm *vm, int fd, uint64_t map_addr, uint64_t map_off,
								uint64_t map_size) {
	if (!vm || fd < 0 || !map_size)
		return;
	bool allow_libc = builtin_libc_thunks_enabled();
	struct stat st;
	/* Anonymous files can reuse the same inode within one timestamp tick.
		For linked files also check ctime in case a writer restores mtime. */
	bool have_stat = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink != 0;
	if (allow_libc && have_stat) {
		pthread_mutex_lock(&thunk_lock);
		for (unsigned ci = 0; ci < ELF_CACHE_CAP; ++ci) {
			const libc_elf_cache_entry *ce = &libc_elf_cache[ci];
			if (ce->valid && ce->dev == st.st_dev && ce->ino == st.st_ino &&
				ce->size == st.st_size && ce->mtime.tv_sec == st.st_mtim.tv_sec &&
				ce->mtime.tv_nsec == st.st_mtim.tv_nsec && ce->ctime.tv_sec == st.st_ctim.tv_sec &&
				ce->ctime.tv_nsec == st.st_ctim.tv_nsec && ce->map_off == map_off) {
				uint64_t load_bias = map_addr - ce->bias_sub;
				for (unsigned si = 0; si < ce->count; ++si) {
					uint64_t pc = load_bias + ce->syms[si].st_value;
					if (pc >= map_addr && pc < map_addr + map_size)
						register_slot(vm, pc, ce->syms[si].kind, ce->syms[si].is_ifunc);
				}
				publish_libc_thunk_snap_locked(vm);
				pthread_mutex_unlock(&thunk_lock);
				return;
			}
		}
		pthread_mutex_unlock(&thunk_lock);
	}
	uint8_t eh[64];
	if (!pread_full(fd, eh, sizeof(eh), 0))
		return;
	if (eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[4] != 2 || eh[5] != 1)
		return;
	if (rd16(eh + 16) != 3 || rd16(eh + 18) != 183) /* ET_DYN, EM_AARCH64 */
		return;
	uint64_t phoff = rd64(eh + 32), shoff = rd64(eh + 40);
	unsigned phent = rd16(eh + 54), phnum = rd16(eh + 56);
	unsigned shent = rd16(eh + 58), shnum = rd16(eh + 60);
	if (!phoff || phent < 56 || phnum == 0 || phnum > 64)
		return;
	uint8_t phbuf[64 * 64];
	if ((size_t)phent * phnum > sizeof(phbuf) || !pread_full(fd, phbuf, (size_t)phent * phnum, phoff))
		return;
	bool found_load = false, exact_load = false;
	uint64_t load_bias = 0, dyn_off = 0, dyn_sz = 0;
	for (unsigned i = 0; i < phnum; ++i) {
		const uint8_t *ph = phbuf + (size_t)i * phent;
		uint32_t ptype = rd32(ph), pflags = rd32(ph + 4);
		uint64_t poff = rd64(ph + 8), pvaddr = rd64(ph + 16), pfilesz = rd64(ph + 32);
		uint64_t poff_page = poff & ~(uint64_t)0xfffu;
		if (ptype == 1 && (pflags & 1u) && pfilesz) {
			if (map_off >= poff_page && map_off < poff + pfilesz) {
				load_bias = map_addr + poff - pvaddr - map_off;
				found_load = true;
				exact_load = true;
			} else if (!exact_load && map_off < poff + pfilesz &&
						(map_off >= poff_page || map_size > poff_page - map_off)) {
				load_bias = map_addr + poff - pvaddr - map_off;
				found_load = true;
			}
		} else if (ptype == 2) {
			dyn_off = poff;
			dyn_sz = pfilesz;
		}
	}
	if (!found_load || !dyn_off || !dyn_sz || dyn_sz > 65536)
		return;
	uint8_t *dynbuf = malloc((size_t)dyn_sz);
	if (!dynbuf)
		return;
	if (!pread_full(fd, dynbuf, (size_t)dyn_sz, dyn_off)) {
		free(dynbuf);
		return;
	}
	uint64_t sym_off = 0, sym_sz = 0, sym_ent = 0, str_off = 0, str_sz = 0;
	if (shoff && shent >= 64 && shnum > 0 && shnum <= 4096) {
		size_t sht_bytes = (size_t)shent * shnum;
		uint8_t *shbuf = malloc(sht_bytes);
		if (shbuf && pread_full(fd, shbuf, sht_bytes, shoff)) {
			for (unsigned i = 0; i < shnum; ++i) {
				const uint8_t *sh = shbuf + (size_t)i * shent;
				if (rd32(sh + 4) == 11) { /* SHT_DYNSYM */
					uint32_t link = rd32(sh + 40);
					sym_off = rd64(sh + 24);
					sym_sz = rd64(sh + 32);
					sym_ent = rd64(sh + 56);
					if (link < shnum) {
						const uint8_t *lsh = shbuf + (size_t)link * shent;
						if (rd32(lsh + 4) == 3) { /* SHT_STRTAB */
							str_off = rd64(lsh + 24);
							str_sz = rd64(lsh + 32);
						}
					}
					break;
				}
			}
		}
		free(shbuf);
	}
	if (!sym_off || !sym_sz || !str_off || !str_sz) {
		elf_src src = {.fd = fd};
		(void)elf_dynsym_from_dynamic(&src, phbuf, phnum, phent, dynbuf, dyn_sz,
									&sym_off, &sym_sz, &sym_ent, &str_off, &str_sz);
	}
	if (!sym_off || !sym_sz || sym_ent < 24 || sym_sz > 4u * 1024u * 1024u || !str_off || !str_sz ||
		str_sz > 8u * 1024u * 1024u) {
		free(dynbuf);
		return;
	}
	char soname[128] = {0};
	bool is_libc = false, is_libm = false;
	for (uint64_t off = 0; off + 16 <= dyn_sz; off += 16) {
		uint64_t tag = rd64(dynbuf + off), val = rd64(dynbuf + off + 8);
		if (!tag)
			break;
		if (tag == 14 && val < str_sz) { /* DT_SONAME */
			size_t want = str_sz - val < sizeof(soname) - 1 ? (size_t)(str_sz - val)
															: sizeof(soname) - 1;
			if (pread_full(fd, soname, want, str_off + val)) {
				if (strstr(soname, "malloc") || strstr(soname, "asan") || strstr(soname, "tsan"))
					__atomic_store_n(&vm->custom_malloc, true, __ATOMIC_RELEASE);
				is_libc = libc_soname(soname);
				is_libm = math_soname(soname);
				if (!strncmp(soname, "libc.musl-", 10) || !strncmp(soname, "ld-musl-", 8)) {
					is_libc = true;
					is_libm = true;
				}
			}
			break;
		}
	}
	free(dynbuf);
	if (!allow_libc) {
		is_libc = false;
		is_libm = false;
	}
	if (!is_libc && !is_libm && !c64_host_thunk_matches_soname(soname))
		return;
	uint8_t *symbuf = malloc((size_t)sym_sz);
	char *strbuf = malloc((size_t)str_sz + 1);
	if (!symbuf || !strbuf) {
		free(symbuf);
		free(strbuf);
		return;
	}
	if (pread_full(fd, symbuf, (size_t)sym_sz, sym_off) &&
		pread_full(fd, strbuf, (size_t)str_sz, str_off)) {
		strbuf[str_sz] = '\0';
		if (is_libc || is_libm) {
			pthread_once(&sym_hash_once, init_sym_hashes);
			libc_elf_cache_entry cached = {
				.valid = have_stat,
				.dev = have_stat ? st.st_dev : 0,
				.ino = have_stat ? st.st_ino : 0,
				.size = have_stat ? st.st_size : 0,
				.mtime = have_stat ? st.st_mtim : (struct timespec){0},
				.ctime = have_stat ? st.st_ctim : (struct timespec){0},
				.map_off = map_off,
				.bias_sub = map_addr - load_bias,
			};
			bool cache_ok = have_stat;
			pthread_mutex_lock(&thunk_lock);
			for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
				const uint8_t *s = symbuf + off;
				uint32_t st_name = rd32(s);
				uint8_t st_info = s[4];
				uint16_t st_shndx = rd16(s + 6);
				uint64_t st_value = rd64(s + 8);
				unsigned type = st_info & 15u;
				if (!st_shndx || !st_value || st_name >= str_sz || (type != 2u && type != 10u))
					continue;
				uint16_t kind = is_libc ? lookup_sym_hash(&libc_sym_ht, strbuf + st_name) : 0;
				if (!kind && is_libm)
					kind = lookup_sym_hash(&libm_sym_ht, strbuf + st_name);
				if (!kind)
					continue;
				if (cache_ok) {
					if (cached.count < SYM_CAP) {
						cached.syms[cached.count].st_value = st_value;
						cached.syms[cached.count].kind = kind;
						cached.syms[cached.count].is_ifunc = type == 10u;
						++cached.count;
					} else {
						cache_ok = false;
					}
				}
				uint64_t pc = load_bias + st_value;
				if (pc >= map_addr && pc < map_addr + map_size)
					register_slot(vm, pc, kind, type == 10u);
			}
			if (cache_ok) {
				libc_elf_cache[libc_elf_cache_next & (ELF_CACHE_CAP - 1u)] = cached;
				++libc_elf_cache_next;
			}
			publish_libc_thunk_snap_locked(vm);
			pthread_mutex_unlock(&thunk_lock);
		} else {
			(void)c64_host_thunk_register_elf(vm, soname, load_bias, map_addr, map_size, symbuf,
												sym_sz, sym_ent, strbuf, str_sz);
		}
	}
	free(symbuf);
	free(strbuf);
}

typedef struct {
	bool valid;
	size_t size;
	uint64_t hash;
	uint8_t eh[64];
	unsigned count;
	struct {
		uint64_t st_value;
		uint16_t kind;
		bool is_ifunc;
	} syms[256];
} libc_mem_cache_entry;

static libc_mem_cache_entry libc_mem_cache[4];
static unsigned libc_mem_cache_next;

static uint64_t elf_mem_fingerprint(const uint8_t *elf, size_t size) {
	uint64_t h = (uint64_t)size * UINT64_C(0x9e3779b97f4a7c15);
	size_t offsets[3] = {0, size > 512 ? (size / 2) & ~(size_t)7 : 0, size > 512 ? size - 512 : 0};
	for (unsigned k = 0; k < 3; ++k) {
		size_t off = offsets[k];
		size_t len = size - off < 512 ? size - off : 512;
		for (size_t i = 0; i + 8 <= len; i += 8) {
			uint64_t w;
			memcpy(&w, elf + off + i, sizeof(w));
			h ^= w + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
		}
	}
	return h;
}

void c64_vm_register_libc_memory(c64_vm *vm, const uint8_t *elf, size_t size, uint64_t load_bias) {
	if (!vm || !elf || size < 64 || !builtin_libc_thunks_enabled())
		return;
	if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F' || elf[4] != 2 || elf[5] != 1)
		return;
	if (rd16(elf + 16) != 3 || rd16(elf + 18) != 183) /* ET_DYN, EM_AARCH64 */
		return;
	uint64_t fp = elf_mem_fingerprint(elf, size);
	pthread_mutex_lock(&thunk_lock);
	for (unsigned ci = 0; ci < 4u; ++ci) {
		const libc_mem_cache_entry *ce = &libc_mem_cache[ci];
		if (ce->valid && ce->size == size && ce->hash == fp && memcmp(ce->eh, elf, 64) == 0) {
			for (unsigned si = 0; si < ce->count; ++si)
				register_slot(vm, load_bias + ce->syms[si].st_value, ce->syms[si].kind,
							ce->syms[si].is_ifunc);
			publish_libc_thunk_snap_locked(vm);
			pthread_mutex_unlock(&thunk_lock);
			return;
		}
	}
	pthread_mutex_unlock(&thunk_lock);
	uint64_t phoff = rd64(elf + 32), shoff = rd64(elf + 40);
	unsigned phent = rd16(elf + 54), phnum = rd16(elf + 56);
	unsigned shent = rd16(elf + 58), shnum = rd16(elf + 60);
	if (!phoff || phent < 56 || phnum == 0 || phnum > 64 || phoff > size ||
		(uint64_t)phent * phnum > size - phoff)
		return;
	uint64_t exec_lo[16], exec_hi[16];
	unsigned nexec = 0;
	uint64_t dyn_off = 0, dyn_sz = 0;
	for (unsigned i = 0; i < phnum; ++i) {
		const uint8_t *ph = elf + phoff + (size_t)i * phent;
		uint32_t ptype = rd32(ph), pflags = rd32(ph + 4);
		uint64_t poff = rd64(ph + 8), pvaddr = rd64(ph + 16), pfilesz = rd64(ph + 32);
		if (ptype == 1 && (pflags & 1u) && pfilesz && nexec < 16u) {
			exec_lo[nexec] = pvaddr;
			exec_hi[nexec] = pvaddr + pfilesz;
			++nexec;
		} else if (ptype == 2) {
			dyn_off = poff;
			dyn_sz = pfilesz;
		}
	}
	if (!nexec || !dyn_off || !dyn_sz || dyn_off > size || dyn_sz > size - dyn_off || dyn_sz > 65536)
		return;
	uint64_t sym_off = 0, sym_sz = 0, sym_ent = 0, str_off = 0, str_sz = 0;
	if (shoff && shent >= 64 && shnum > 0 && shnum <= 4096 && shoff <= size &&
		(uint64_t)shent * shnum <= size - shoff) {
		for (unsigned i = 0; i < shnum; ++i) {
			const uint8_t *sh = elf + shoff + (size_t)i * shent;
			if (rd32(sh + 4) == 11) { /* SHT_DYNSYM */
				uint32_t link = rd32(sh + 40);
				sym_off = rd64(sh + 24);
				sym_sz = rd64(sh + 32);
				sym_ent = rd64(sh + 56);
				if (link < shnum) {
					const uint8_t *lsh = elf + shoff + (size_t)link * shent;
					if (rd32(lsh + 4) == 3) { /* SHT_STRTAB */
						str_off = rd64(lsh + 24);
						str_sz = rd64(lsh + 32);
					}
				}
				break;
			}
		}
	}
	if (!sym_off || !sym_sz || !str_off || !str_sz) {
		elf_src src = {.fd = -1, .mem = elf, .size = size};
		(void)elf_dynsym_from_dynamic(&src, elf + phoff, phnum, phent, elf + dyn_off, dyn_sz,
									&sym_off, &sym_sz, &sym_ent, &str_off, &str_sz);
	}
	if (!sym_off || !sym_sz || sym_ent < 24 || sym_off > size || sym_sz > size - sym_off ||
		sym_sz > 4u * 1024u * 1024u || !str_off || !str_sz || str_off > size ||
		str_sz > size - str_off || str_sz > 8u * 1024u * 1024u)
		return;
	char soname[128] = {0};
	bool is_libc = false, is_libm = false;
	const uint8_t *dynbuf = elf + dyn_off;
	const char *strbuf = (const char *)(elf + str_off);
	for (uint64_t off = 0; off + 16 <= dyn_sz; off += 16) {
		uint64_t tag = rd64(dynbuf + off), val = rd64(dynbuf + off + 8);
		if (!tag)
			break;
		if (tag == 14 && val < str_sz) { /* DT_SONAME */
			size_t maxn = (size_t)(str_sz - val);
			if (maxn > sizeof(soname) - 1)
				maxn = sizeof(soname) - 1;
			memcpy(soname, strbuf + val, maxn);
			soname[maxn] = '\0';
			is_libc = libc_soname(soname);
			is_libm = math_soname(soname);
			if (!strncmp(soname, "libc.musl-", 10) || !strncmp(soname, "ld-musl-", 8)) {
				is_libc = true;
				is_libm = true;
			}
			break;
		}
	}
	if (!is_libc && !is_libm) {
		pthread_mutex_lock(&thunk_lock);
		libc_mem_cache_entry *ce = &libc_mem_cache[libc_mem_cache_next & 3u];
		++libc_mem_cache_next;
		ce->valid = true;
		ce->size = size;
		ce->hash = fp;
		memcpy(ce->eh, elf, 64);
		ce->count = 0;
		pthread_mutex_unlock(&thunk_lock);
		return;
	}
	pthread_once(&sym_hash_once, init_sym_hashes);
	const uint8_t *symbuf = elf + sym_off;
	libc_mem_cache_entry cached = {.valid = true, .size = size, .hash = fp};
	memcpy(cached.eh, elf, 64);
	bool cache_ok = true;
	pthread_mutex_lock(&thunk_lock);
	for (uint64_t off = 0; off + sym_ent <= sym_sz; off += sym_ent) {
		const uint8_t *s = symbuf + off;
		uint32_t st_name = rd32(s);
		uint8_t st_info = s[4];
		uint16_t st_shndx = rd16(s + 6);
		uint64_t st_value = rd64(s + 8);
		unsigned type = st_info & 15u;
		if (!st_shndx || !st_value || st_name >= str_sz || (type != 2u && type != 10u))
			continue;
		/* Ensure name is NUL-terminated within str_sz. */
		if (!memchr(strbuf + st_name, '\0', (size_t)(str_sz - st_name)))
			continue;
		uint16_t kind = is_libc ? lookup_sym_hash(&libc_sym_ht, strbuf + st_name) : 0;
		if (!kind && is_libm)
			kind = lookup_sym_hash(&libm_sym_ht, strbuf + st_name);
		if (!kind)
			continue;
		bool in_exec = false;
		for (unsigned k = 0; k < nexec; ++k) {
			if (st_value >= exec_lo[k] && st_value < exec_hi[k]) {
				in_exec = true;
				break;
			}
		}
		if (in_exec) {
			register_slot(vm, load_bias + st_value, kind, type == 10u);
			if (cache_ok) {
				if (cached.count < 256u) {
					cached.syms[cached.count].st_value = st_value;
					cached.syms[cached.count].kind = kind;
					cached.syms[cached.count].is_ifunc = type == 10u;
					++cached.count;
				} else {
					cache_ok = false;
				}
			}
		}
	}
	if (cache_ok) {
		libc_mem_cache[libc_mem_cache_next & 3u] = cached;
		++libc_mem_cache_next;
	}
	publish_libc_thunk_snap_locked(vm);
	pthread_mutex_unlock(&thunk_lock);
}

void c64_vm_unregister_libc_range(c64_vm *vm, uint64_t start, uint64_t size) {
	if (!vm || !size || !__atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE))
		return;
	pthread_mutex_lock(&thunk_lock);
	uint64_t end = start + size;
	unsigned dst = 0, ifuncs = 0;
	for (unsigned i = 0; i < vm->libc_thunk_count; ++i) {
		uint64_t pc = vm->libc_thunks[i].pc;
		if (pc >= start && pc < end)
			continue;
		if (vm->libc_thunks[i].is_ifunc)
			++ifuncs;
		vm->libc_thunks[dst++] = vm->libc_thunks[i];
	}
	__atomic_store_n(&vm->pending_ifuncs, ifuncs, __ATOMIC_RELEASE);
	__atomic_store_n(&vm->libc_thunk_count, dst, __ATOMIC_RELEASE);
	publish_libc_thunk_snap_locked(vm);
	pthread_mutex_unlock(&thunk_lock);
}

uint16_t c64_vm_lookup_libc_thunk(const c64_vm *vm, uint64_t pc, bool *is_ifunc) {
	if (is_ifunc)
		*is_ifunc = false;
	if (!vm || !c64_vm_thunk_bloom_maybe(vm, pc))
		return C64_LIBC_NONE;
	const c64_libc_thunk_snap *snap = __atomic_load_n(&vm->libc_thunk_snap, __ATOMIC_ACQUIRE);
	if (!snap || !snap->count)
		return C64_LIBC_NONE;
	uint16_t result = C64_LIBC_NONE;
	unsigned pos = slot_lower_bound(snap->slots, snap->count, pc);
	if (pos < snap->count && snap->slots[pos].pc == pc) {
		if (is_ifunc)
			*is_ifunc = snap->slots[pos].is_ifunc;
		result = snap->slots[pos].kind;
	}
	if (result >= C64_LIBC_MALLOC && result <= C64_LIBC_OP_NEW_NOTHROW &&
		__atomic_load_n(&vm->custom_malloc, __ATOMIC_ACQUIRE) &&
		!__atomic_load_n(&vm->gmalloc, __ATOMIC_ACQUIRE))
		return C64_LIBC_NONE;
	return result;
}

void c64_vm_resolve_libc_ifunc(c64_vm *vm, uint64_t resolver_pc, uint64_t impl_pc) {
	if (!vm)
		return;
	pthread_mutex_lock(&thunk_lock);
	uint16_t kind = C64_LIBC_NONE;
	unsigned pos = slot_lower_bound(vm->libc_thunks, vm->libc_thunk_count, resolver_pc);
	bool changed = false;
	if (pos < vm->libc_thunk_count && vm->libc_thunks[pos].pc == resolver_pc &&
		vm->libc_thunks[pos].is_ifunc) {
		kind = vm->libc_thunks[pos].kind;
		vm->libc_thunks[pos].is_ifunc = false;
		vm->libc_thunks[pos].kind = C64_LIBC_NONE;
		__atomic_fetch_sub(&vm->pending_ifuncs, 1, __ATOMIC_RELEASE);
		changed = true;
	}
	if (kind && impl_pc && impl_pc != resolver_pc) {
		register_slot(vm, impl_pc, kind, false);
		changed = true;
		c64_page *ip = c64_translate_page(vm, impl_pc / C64_PAGE_SIZE);
		if (ip && __atomic_load_n(&ip->translated, __ATOMIC_ACQUIRE))
			c64_vm_bump_code_epoch(vm, impl_pc / C64_PAGE_SIZE, impl_pc / C64_PAGE_SIZE);
	}
	if (changed)
		publish_libc_thunk_snap_locked(vm);
	pthread_mutex_unlock(&thunk_lock);
}

