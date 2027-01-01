#ifndef C64_VM_LAYOUT_H
#define C64_VM_LAYOUT_H

#include "core/abi/exec_state.h"
#include "core/abi/va.h"
#include <stddef.h>
#include <stdint.h>

struct c64_page_slab;

typedef struct c64_page {
	uint64_t number, generation;
	unsigned permissions;
	bool direct_borrowed; /* shared_host aliases d->bias + guest_va; owned by Direct-VA aperture. */
	bool smc_tainted;     /* private_file page became writable after exec (blocks static_code). */
	bool cow_dirty;       /* private_file page was ever mapped/protected writable. */
	bool slab_owned;      /* Allocated inside a refcounted c64_page_slab (slab in alias_next union). */
	uint8_t *shared_host; /* Out-of-line mapping, borrowed host buffer or lazy heap payload. */
	uint64_t device, inode;
	uint64_t file_page;
	union {
		struct c64_page *alias_next;
		struct c64_page_slab *slab;
	};
	unsigned refs;
	bool shared_writable;
	bool external_host; /* Externally owned host pointer (e.g. GPU buffer); never munmap on free. */
	bool heap_data;     /* Lazy heap-allocated 4 KiB payload in shared_host; free() on release. */
	bool anon_mmap;     /* Contiguous host MAP_PRIVATE|MAP_ANONYMOUS backing in shared_host. */
	bool private_file;  /* Demand-paged host MAP_PRIVATE file page (single-authority COW). */
	bool direct_only;   /* No trailing data[]. Backed by a Direct-VA alias or lazy storage. */
	bool zero_clean;    /* Anonymous page known to be zero (skip Direct-VA copy). */
	bool translated;    /* At least one JIT block was frozen from this page since last code write. */
	bool static_code;   /* Immutable read-only ELF or private-file executable page (cross-process shareable). */
	bool wipe_on_fork;  /* MADV_WIPEONFORK: zero anonymous page in fork() child. */
	bool dont_fork;     /* MADV_DONTFORK: unmap page in fork() child. */
	bool may_bus;       /* Backing may raise host SIGBUS (e.g. truncated/past-EOF file). */
	union {
		uint64_t shm_base;   /* Guest attachment address for System V shared memory (!private_file). */
		uint64_t file_stamp; /* File metadata fingerprint for RO private_file reuse (private_file). */
	};
	uint64_t anon_id;   /* Linux private mapping identity, used only at syscall boundaries. */
	alignas(8) uint8_t data[];
} c64_page;
enum { C64_PAGE_FULL_SIZE = sizeof(c64_page) + C64_PAGE_SIZE };
static_assert(offsetof(c64_page, number) == 0 && offsetof(c64_page, generation) == 8 &&
				offsetof(c64_page, permissions) == 16 && offsetof(c64_page, data) == 96);

typedef struct {
	alignas(8) c64_page *page;
	alignas(8) uint64_t epoch;
} c64_tlb_entry;
static_assert(sizeof(c64_tlb_entry) == 16 && offsetof(c64_tlb_entry, epoch) == 8);

typedef struct {
	void *mapping;
	size_t length;
	uintptr_t bias;
	uint8_t *alias;
	uint64_t *generations;
	uint8_t *permissions;
	unsigned flags;
	int fd;
} c64_direct_va;

enum {
	C64_PERM_MAY_BUS = 0x08u,
	C64_PERM_MAY_BUS_READ = 0x10u,
	C64_PERM_MAY_BUS_WRITE = 0x20u,
	C64_PERM_MAY_BUS_EXEC = 0x40u,
};

/* Machine-code-visible prefix of struct c64_vm. Verified against struct c64_vm by
	static_assert in vm/vm.h so compile/backend/rv64 never includes vm/vm.h. */
typedef struct c64_vm_hot {
	c64_page **pages;
	alignas(8) size_t count;
	alignas(8) uint64_t limit, mapping_epoch, mutation;
	c64_reservation *monitor;
	c64_tlb_entry tlb[64];
	c64_direct_va direct;
	uint64_t code_epoch;
} c64_vm_hot;
static_assert(offsetof(c64_vm_hot, mapping_epoch) == 24 && offsetof(c64_vm_hot, mutation) == 32 &&
				offsetof(c64_vm_hot, monitor) == 40 && offsetof(c64_vm_hot, tlb) == 48 &&
				offsetof(c64_vm_hot, direct.permissions) == 1112 &&
				offsetof(c64_vm_hot, code_epoch) == 1128);

typedef enum {
	C64_LIBC_NONE = 0,
	/* Fast-path libc memory & string thunks (return in x0 via thunk_ret). */
	C64_LIBC_MEMCPY,
	C64_LIBC_MEMPCPY,
	C64_LIBC_MEMMOVE,
	C64_LIBC_BCOPY,
	C64_LIBC_MEMSET,
	C64_LIBC_MEMCMP,
	C64_LIBC_BCMP,
	C64_LIBC_STRLEN,
	C64_LIBC_STRNLEN,
	C64_LIBC_STRCMP,
	C64_LIBC_STRNCMP,
	C64_LIBC_STRCHR,
	C64_LIBC_STRCHRNUL,
	C64_LIBC_STRRCHR,
	C64_LIBC_MEMCHR,
	C64_LIBC_MEMRCHR,
	C64_LIBC_RAWMEMCHR,
	C64_LIBC_STRCPY,
	C64_LIBC_STPCPY,
	C64_LIBC_STRNCPY,
	C64_LIBC_STPNCPY,
	C64_LIBC_STRCAT,
	C64_LIBC_STRNCAT,
	C64_LIBC_STRLCPY,
	C64_LIBC_STRLCAT,
	C64_LIBC_STRSTR,
	C64_LIBC_MEMMEM,
	C64_LIBC_STRSPN,
	C64_LIBC_STRCSPN,
	C64_LIBC_STRPBRK,
	C64_LIBC_MEMCPY_CHK,
	C64_LIBC_MEMPCPY_CHK,
	C64_LIBC_MEMMOVE_CHK,
	C64_LIBC_MEMSET_CHK,
	C64_LIBC_STRCPY_CHK,
	C64_LIBC_STPCPY_CHK,
	C64_LIBC_STRNCPY_CHK,
	C64_LIBC_STPNCPY_CHK,
	C64_LIBC_STRCAT_CHK,
	C64_LIBC_STRNCAT_CHK,
	C64_LIBC_STRLCPY_CHK,
	C64_LIBC_STRLCAT_CHK,
	C64_LIBC_BZERO,
	C64_LIBC_EXPLICIT_BZERO_CHK,
	C64_LIBC_WMEMCPY,
	C64_LIBC_WMEMPCPY,
	C64_LIBC_WMEMMOVE,
	C64_LIBC_WMEMSET,
	C64_LIBC_WMEMCMP,
	C64_LIBC_WMEMCHR,
	C64_LIBC_WMEMCPY_CHK,
	C64_LIBC_WMEMPCPY_CHK,
	C64_LIBC_WMEMMOVE_CHK,
	C64_LIBC_WMEMSET_CHK,
	C64_LIBC_WCSLEN,
	C64_LIBC_STRCASECMP,
	C64_LIBC_STRNCASECMP,
	C64_LIBC_SINCOS,
	C64_LIBC_SINCOSF,
	C64_LIBC_LGAMMA_R,
	C64_LIBC_LGAMMAF_R,
	/* Fast-path vDSO / wall-clock thunks (return in x0 via thunk_ret). */
	C64_LIBC_CLOCK_GETTIME,
	C64_LIBC_GETTIMEOFDAY,
	C64_LIBC_CLOCK_GETRES,
	/* Fast-path guest-aperture allocator thunks. */
	C64_LIBC_MALLOC,
	C64_LIBC_FREE,
	C64_LIBC_CALLOC,
	C64_LIBC_REALLOC,
	C64_LIBC_REALLOCARRAY,
	C64_LIBC_MALLOC_USABLE_SIZE,
	C64_LIBC_OP_NEW,
	C64_LIBC_OP_NEW_NOTHROW,
	/* Fast-path libm thunks (read/write ctx->v[0..2], leave x0 intact). */
	C64_LIBM_FIRST,
	C64_LIBM_SIN = C64_LIBM_FIRST,
	C64_LIBM_COS,
	C64_LIBM_TAN,
	C64_LIBM_ASIN,
	C64_LIBM_ACOS,
	C64_LIBM_ATAN,
	C64_LIBM_SINH,
	C64_LIBM_COSH,
	C64_LIBM_TANH,
	C64_LIBM_ASINH,
	C64_LIBM_ACOSH,
	C64_LIBM_ATANH,
	C64_LIBM_EXP,
	C64_LIBM_EXP2,
	C64_LIBM_EXP10,
	C64_LIBM_EXPM1,
	C64_LIBM_LOG,
	C64_LIBM_LOG2,
	C64_LIBM_LOG10,
	C64_LIBM_LOG1P,
	C64_LIBM_SQRT,
	C64_LIBM_CBRT,
	C64_LIBM_ERF,
	C64_LIBM_ERFC,
	C64_LIBM_TGAMMA,
	C64_LIBM_J0,
	C64_LIBM_J1,
	C64_LIBM_Y0,
	C64_LIBM_Y1,
	C64_LIBM_JN,
	C64_LIBM_YN,
	C64_LIBM_FLOOR,
	C64_LIBM_CEIL,
	C64_LIBM_TRUNC,
	C64_LIBM_ROUND,
	C64_LIBM_RINT,
	C64_LIBM_NEARBYINT,
	C64_LIBM_ATAN2,
	C64_LIBM_POW,
	C64_LIBM_HYPOT,
	C64_LIBM_FMOD,
	C64_LIBM_REMAINDER,
	C64_LIBM_COPYSIGN,
	C64_LIBM_FMA,
	C64_LIBM_LDEXP,
	C64_LIBM_SCALBN,
	C64_LIBM_SINF,
	C64_LIBM_COSF,
	C64_LIBM_TANF,
	C64_LIBM_ASINF,
	C64_LIBM_ACOSF,
	C64_LIBM_ATANF,
	C64_LIBM_SINHF,
	C64_LIBM_COSHF,
	C64_LIBM_TANHF,
	C64_LIBM_ASINHF,
	C64_LIBM_ACOSHF,
	C64_LIBM_ATANHF,
	C64_LIBM_EXPF,
	C64_LIBM_EXP2F,
	C64_LIBM_EXP10F,
	C64_LIBM_EXPM1F,
	C64_LIBM_LOGF,
	C64_LIBM_LOG2F,
	C64_LIBM_LOG10F,
	C64_LIBM_LOG1PF,
	C64_LIBM_SQRTF,
	C64_LIBM_CBRTF,
	C64_LIBM_ERFF,
	C64_LIBM_ERFCF,
	C64_LIBM_TGAMMAF,
	C64_LIBM_J0F,
	C64_LIBM_J1F,
	C64_LIBM_Y0F,
	C64_LIBM_Y1F,
	C64_LIBM_JNF,
	C64_LIBM_YNF,
	C64_LIBM_FLOORF,
	C64_LIBM_CEILF,
	C64_LIBM_TRUNCF,
	C64_LIBM_ROUNDF,
	C64_LIBM_RINTF,
	C64_LIBM_NEARBYINTF,
	C64_LIBM_ATAN2F,
	C64_LIBM_POWF,
	C64_LIBM_HYPOTF,
	C64_LIBM_FMODF,
	C64_LIBM_REMAINDERF,
	C64_LIBM_COPYSIGNF,
	C64_LIBM_FMAF,
	C64_LIBM_LDEXPF,
	C64_LIBM_SCALBNF,
	C64_LIBM_LAST = C64_LIBM_SCALBNF,
	/* Vector calls use the C dispatcher, outside the scalar trampoline range. */
#define C64_MV_UNARY(id, fn) C64_LIBMVEC_##id, C64_LIBMVEC_##id##F, C64_LIBMVEC_##id##F2,
#define C64_MV_BINARY(id, fn) C64_MV_UNARY(id, fn)
#include "core/vm/libmvec.def"
#undef C64_MV_UNARY
#undef C64_MV_BINARY
	C64_LIBMVEC_FIRST = C64_LIBMVEC_SIN,
	C64_LIBMVEC_LAST = C64_LIBMVEC_HYPOTF2,
	/* General host-library thunks (full AAPCS64 context sync + reverse callbacks). */
	C64_THUNK_HOST_BASE = 512,
	/* Flag bit on kind >= C64_THUNK_HOST_BASE for leaf host thunks (no guest
		callbacks or VM remaps): only spills x0..x6,sp and reloads x0 on hit. */
	C64_THUNK_HOST_LEAF = 0x8000u
} c64_libc_kind;
static_assert(C64_LIBMVEC_LAST < C64_THUNK_HOST_BASE);

enum {
	C64_LIBM_TABLE_SINCOS = (C64_LIBM_LAST - C64_LIBM_FIRST) + 1,
	C64_LIBM_TABLE_SINCOSF = C64_LIBM_TABLE_SINCOS + 1,
};

#endif
