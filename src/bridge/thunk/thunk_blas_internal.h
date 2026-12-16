#ifndef C64_THUNK_BLAS_INTERNAL_H
#define C64_THUNK_BLAS_INTERNAL_H

#include "bridge/thunk/host_thunk.h"
#include <limits.h>
#include <string.h>

static_assert(sizeof(int) == 4 && sizeof(size_t) == 8);

/* AAPCS64 gives integer/pointer arguments and scalar FP arguments independent
	register sequences. Copy Fortran control arguments before validating spans,
	so the host always uses the same dimensions, increments and options. */
typedef struct {
	c64_native_frame *frame;
	void *symbol;
	size_t width;
	unsigned next;
	bool fortran, invalid;
} blas_args;

static inline uint64_t blas_next(blas_args *args) {
	unsigned i = args->next++;
	if (i < 8)
		return args->frame->ctx->x[i];
	uint64_t offset = (uint64_t)(i - 8) * 8;
	uint64_t sp = args->frame->ctx->sp;
	if (sp && offset <= UINT64_MAX - sp) {
		const void *slot = c64_thunk_g2h(args->frame, sp + offset, 8, false);
		if (slot) {
			uint64_t value;
			memcpy(&value, slot, sizeof(value));
			return value;
		}
	}
	args->invalid = true;
	return 0;
}

static inline int blas_int(blas_args *args) {
	uint64_t raw = blas_next(args);
	if (!args->fortran)
		return (int32_t)raw;
	const void *p = c64_thunk_g2h(args->frame, raw, sizeof(int), false);
	int value = 0;
	if (p)
		memcpy(&value, p, sizeof(value));
	else
		args->invalid = true;
	return value;
}

static inline char blas_char(blas_args *args, const char *allowed) {
	uint64_t addr = blas_next(args);
	const char *p = c64_thunk_g2h(args->frame, addr, 1, false);
	char value = p ? *p : 0;
	if (value >= 'a' && value <= 'z')
		value = (char)(value - 'a' + 'A');
	if (!value || !strchr(allowed, value))
		args->invalid = true;
	return value;
}

static inline void *blas_buffer(blas_args *args, uint64_t addr, size_t count, size_t width, bool write) {
	size_t bytes;
	if (args->invalid || !count || __builtin_mul_overflow(count, width, &bytes))
		return nullptr;
	void *p = c64_thunk_g2h(args->frame, addr, bytes, write);
	if (!p || (uintptr_t)p % (width < args->width ? width : args->width))
		return nullptr;
	if (write && !c64_thunk_g2h(args->frame, addr, bytes, false))
		return nullptr;
	return p;
}

/* The last column need not have trailing padding. With positive int32_t
	dimensions this element count fits size_t, but its byte size might not. */
static inline void *blas_matrix(blas_args *args, uint64_t addr, int rows, int cols, int ld,
								bool row_major, size_t width, bool write) {
	int inner = row_major ? cols : rows;
	int outer = row_major ? rows : cols;
	if (inner <= 0 || outer <= 0 || ld < inner)
		return nullptr;
	size_t count = (size_t)(outer - 1) * (size_t)ld + (size_t)inner;
	return blas_buffer(args, addr, count, width, write);
}

/* Both branches declare an exact, non-variadic function type. The two
	precisions differ only in the type of real scalars and array elements. */
#define BLAS_CALL_TYPED(type, params, values) do { \
	typedef type real; \
	void (*fn) params; \
	memcpy(&fn, &args->symbol, sizeof(fn)); \
	fn values; \
} while (0)
#define BLAS_CALL(params, values) do { \
	if (args->width == sizeof(float)) \
		BLAS_CALL_TYPED(float, params, values); \
	else \
		BLAS_CALL_TYPED(double, params, values); \
} while (0)

typedef enum {
	LA_GETRF, LA_GETRS, LA_GESV, LA_GETRI, LA_POTRF, LA_POTRS,
	LA_GEQRF, LA_GELS, LA_SYEV, LA_SYEVD, LA_GESVD, LA_GESDD
} lapack_op;

uint64_t c64_thunk_lapack(blas_args *args, lapack_op op);

#endif
