#include "bridge/thunk/thunk_cpu_internal.h"
#include "bridge/thunk/thunk_blas_internal.h"

enum {
	ROW_MAJOR = 101, COL_MAJOR = 102,
	NO_TRANS = 111, UPPER = 121, NON_UNIT = 131, LEFT = 141,
	MIN_VECTOR = 256
};

typedef struct {
	int code;
	char letter;
} blas_option;

static int layout(blas_args *args) {
	int order = args->fortran ? COL_MAJOR : blas_int(args);
	if (order != ROW_MAJOR && order != COL_MAJOR)
		args->invalid = true;
	return order;
}

static blas_option option(blas_args *args, int first, const char *letters) {
	if (args->fortran) {
		char c = blas_char(args, letters);
		if (args->invalid)
			return (blas_option){0};
		return (blas_option){first + (int)(strchr(letters, c) - letters), c};
	}
	int code = blas_int(args);
	if (code < first || (size_t)(code - first) >= strlen(letters)) {
		args->invalid = true;
		return (blas_option){0};
	}
	return (blas_option){code, letters[code - first]};
}

typedef union {
	float s;
	double d;
} scalar;

#define VALUE(x) _Generic((real)0, float: (x).s, double: (x).d)

static scalar coefficient(blas_args *args, unsigned reg) {
	const void *p = &args->frame->ctx->v[reg];
	if (args->fortran) {
		uint64_t addr = blas_next(args);
		p = c64_thunk_g2h(args->frame, addr, args->width, false);
	}
	scalar value = {0};
	if (p)
		memcpy(&value, p, args->width);
	else
		args->invalid = true;
	return value;
}

static void *matrix(blas_args *args, int order, int rows, int cols, int *ld, size_t width, bool write) {
	uint64_t addr = blas_next(args);
	*ld = blas_int(args);
	return blas_matrix(args, addr, rows, cols, *ld, order == ROW_MAJOR, width, write);
}

static void *vector(blas_args *args, int n, int *inc, bool write) {
	uint64_t addr = blas_next(args);
	*inc = blas_int(args);
	if (!*inc || *inc == INT_MIN || n <= 0)
		return nullptr;
	size_t step = (size_t)(*inc < 0 ? -*inc : *inc);
	size_t count = (size_t)(n - 1) * step + 1;
	/* Reference BLAS computes the starting index for negative strides in INTEGER. */
	if (count > INT_MAX)
		return nullptr;
	return blas_buffer(args, addr, count, args->width, write);
}

static bool gemm(blas_args *args, bool complex) {
	int order = layout(args);
	blas_option ta = option(args, NO_TRANS, "NTC");
	blas_option tb = option(args, NO_TRANS, "NTC");
	int m = blas_int(args), n = blas_int(args), k = blas_int(args);
	int lda, ldb, ldc;
	size_t width = args->width * (complex ? 2u : 1u);
	scalar alpha = {0}, beta = {0};
	const void *ca = nullptr, *cb = nullptr;
	if (complex)
		ca = blas_buffer(args, blas_next(args), 1, width, false);
	else
		alpha = coefficient(args, 0);
	bool at = ta.code != NO_TRANS, bt = tb.code != NO_TRANS;
	void *a = matrix(args, order, at ? k : m, at ? m : k, &lda, width, false);
	void *b = matrix(args, order, bt ? n : k, bt ? k : n, &ldb, width, false);
	if (complex)
		cb = blas_buffer(args, blas_next(args), 1, width, false);
	else
		beta = coefficient(args, 1);
	void *c = matrix(args, order, m, n, &ldc, width, true);
	if (!a || !b || !c || (complex && (!ca || !cb)))
		return false;
	if (complex && args->fortran) {
		BLAS_CALL((char *, char *, int *, int *, int *, const real (*)[2], const real (*)[2],
					int *, const real (*)[2], int *, const real (*)[2], real (*)[2], int *, size_t, size_t),
				(&ta.letter, &tb.letter, &m, &n, &k, ca, a, &lda, b, &ldb, cb, c, &ldc, 1, 1));
	} else if (complex) {
		void (*fn)(int, int, int, int, int, int, const void *, const void *, int, const void *, int,
					const void *, void *, int);
		memcpy(&fn, &args->symbol, sizeof(fn));
		fn(order, ta.code, tb.code, m, n, k, ca, a, lda, b, ldb, cb, c, ldc);
	} else if (args->fortran) {
		BLAS_CALL((char *, char *, int *, int *, int *, real *, const real *, int *, const real *,
					int *, real *, real *, int *, size_t, size_t),
				(&ta.letter, &tb.letter, &m, &n, &k, &VALUE(alpha), a, &lda, b, &ldb, &VALUE(beta),
					c, &ldc, 1, 1));
	} else {
		BLAS_CALL((int, int, int, int, int, int, real, const real *, int, const real *, int, real, real *, int),
				(order, ta.code, tb.code, m, n, k, VALUE(alpha), a, lda, b, ldb, VALUE(beta), c, ldc));
	}
	return true;
}

static bool symm(blas_args *args) {
	int order = layout(args);
	blas_option side = option(args, LEFT, "LR");
	blas_option uplo = option(args, UPPER, "UL");
	int m = blas_int(args), n = blas_int(args);
	int lda, ldb, ldc, dim = side.code == LEFT ? m : n;
	scalar alpha = coefficient(args, 0);
	void *a = matrix(args, order, dim, dim, &lda, args->width, false);
	void *b = matrix(args, order, m, n, &ldb, args->width, false);
	scalar beta = coefficient(args, 1);
	void *c = matrix(args, order, m, n, &ldc, args->width, true);
	if (!a || !b || !c)
		return false;
	if (args->fortran) {
		BLAS_CALL((char *, char *, int *, int *, real *, const real *, int *, const real *, int *,
					real *, real *, int *, size_t, size_t),
				(&side.letter, &uplo.letter, &m, &n, &VALUE(alpha), a, &lda, b, &ldb, &VALUE(beta), c, &ldc, 1, 1));
	} else {
		BLAS_CALL((int, int, int, int, int, real, const real *, int, const real *, int, real, real *, int),
				(order, side.code, uplo.code, m, n, VALUE(alpha), a, lda, b, ldb, VALUE(beta), c, ldc));
	}
	return true;
}

static bool syrk(blas_args *args) {
	int order = layout(args);
	blas_option uplo = option(args, UPPER, "UL");
	blas_option trans = option(args, NO_TRANS, "NTC");
	int n = blas_int(args), k = blas_int(args);
	int lda, ldc;
	bool t = trans.code != NO_TRANS;
	scalar alpha = coefficient(args, 0);
	void *a = matrix(args, order, t ? k : n, t ? n : k, &lda, args->width, false);
	scalar beta = coefficient(args, 1);
	void *c = matrix(args, order, n, n, &ldc, args->width, true);
	if (!a || !c)
		return false;
	if (args->fortran) {
		BLAS_CALL((char *, char *, int *, int *, real *, const real *, int *, real *, real *, int *, size_t, size_t),
				(&uplo.letter, &trans.letter, &n, &k, &VALUE(alpha), a, &lda, &VALUE(beta), c, &ldc, 1, 1));
	} else {
		BLAS_CALL((int, int, int, int, int, real, const real *, int, real, real *, int),
				(order, uplo.code, trans.code, n, k, VALUE(alpha), a, lda, VALUE(beta), c, ldc));
	}
	return true;
}

static bool triangular(blas_args *args) {
	int order = layout(args);
	blas_option side = option(args, LEFT, "LR");
	blas_option uplo = option(args, UPPER, "UL");
	blas_option trans = option(args, NO_TRANS, "NTC");
	blas_option diag = option(args, NON_UNIT, "NU");
	int m = blas_int(args), n = blas_int(args);
	int lda, ldb, dim = side.code == LEFT ? m : n;
	scalar alpha = coefficient(args, 0);
	void *a = matrix(args, order, dim, dim, &lda, args->width, false);
	void *b = matrix(args, order, m, n, &ldb, args->width, true);
	if (!a || !b)
		return false;
	if (args->fortran) {
		BLAS_CALL((char *, char *, char *, char *, int *, int *, real *, const real *, int *,
					real *, int *, size_t, size_t, size_t, size_t),
				(&side.letter, &uplo.letter, &trans.letter, &diag.letter, &m, &n, &VALUE(alpha), a, &lda,
					b, &ldb, 1, 1, 1, 1));
	} else {
		BLAS_CALL((int, int, int, int, int, int, int, real, const real *, int, real *, int),
				(order, side.code, uplo.code, trans.code, diag.code, m, n, VALUE(alpha), a, lda, b, ldb));
	}
	return true;
}

static bool gemv(blas_args *args, bool symmetric) {
	int order = layout(args);
	blas_option op = symmetric ? option(args, UPPER, "UL") : option(args, NO_TRANS, "NTC");
	int m = blas_int(args), n = symmetric ? m : blas_int(args);
	int lda, ix, iy;
	bool t = !symmetric && op.code != NO_TRANS;
	scalar alpha = coefficient(args, 0);
	void *a = matrix(args, order, m, n, &lda, args->width, false);
	void *x = vector(args, t ? m : n, &ix, false);
	scalar beta = coefficient(args, 1);
	void *y = vector(args, t ? n : m, &iy, true);
	if (!a || !x || !y)
		return false;
	if (symmetric && args->fortran) {
		BLAS_CALL((char *, int *, real *, const real *, int *, const real *, int *, real *, real *, int *, size_t),
				(&op.letter, &n, &VALUE(alpha), a, &lda, x, &ix, &VALUE(beta), y, &iy, 1));
	} else if (symmetric) {
		BLAS_CALL((int, int, int, real, const real *, int, const real *, int, real, real *, int),
				(order, op.code, n, VALUE(alpha), a, lda, x, ix, VALUE(beta), y, iy));
	} else if (args->fortran) {
		BLAS_CALL((char *, int *, int *, real *, const real *, int *, const real *, int *, real *, real *, int *, size_t),
				(&op.letter, &m, &n, &VALUE(alpha), a, &lda, x, &ix, &VALUE(beta), y, &iy, 1));
	} else {
		BLAS_CALL((int, int, int, int, real, const real *, int, const real *, int, real, real *, int),
				(order, op.code, m, n, VALUE(alpha), a, lda, x, ix, VALUE(beta), y, iy));
	}
	return true;
}

static bool ger(blas_args *args) {
	int order = layout(args);
	int m = blas_int(args), n = blas_int(args);
	int lda, ix, iy;
	scalar alpha = coefficient(args, 0);
	void *x = vector(args, m, &ix, false);
	void *y = vector(args, n, &iy, false);
	void *a = matrix(args, order, m, n, &lda, args->width, true);
	if (!x || !y || !a)
		return false;
	if (args->fortran) {
		BLAS_CALL((int *, int *, real *, const real *, int *, const real *, int *, real *, int *),
				(&m, &n, &VALUE(alpha), x, &ix, y, &iy, a, &lda));
	} else {
		BLAS_CALL((int, int, int, real, const real *, int, const real *, int, real *, int),
				(order, m, n, VALUE(alpha), x, ix, y, iy, a, lda));
	}
	return true;
}

static bool trsv(blas_args *args) {
	int order = layout(args);
	blas_option uplo = option(args, UPPER, "UL");
	blas_option trans = option(args, NO_TRANS, "NTC");
	blas_option diag = option(args, NON_UNIT, "NU");
	int n = blas_int(args), lda, ix;
	void *a = matrix(args, order, n, n, &lda, args->width, false);
	void *x = vector(args, n, &ix, true);
	if (!a || !x)
		return false;
	if (args->fortran) {
		BLAS_CALL((char *, char *, char *, int *, const real *, int *, real *, int *, size_t, size_t, size_t),
				(&uplo.letter, &trans.letter, &diag.letter, &n, a, &lda, x, &ix, 1, 1, 1));
	} else {
		BLAS_CALL((int, int, int, int, int, const real *, int, real *, int),
				(order, uplo.code, trans.code, diag.code, n, a, lda, x, ix));
	}
	return true;
}

typedef enum { DOT, AXPY, SCAL, NORM, COPY, IAMAX } vector_op;

#define BLAS_RESULT_TYPED(type, params, values) do { \
	typedef type real; \
	real (*fn) params; \
	memcpy(&fn, &args->symbol, sizeof(fn)); \
	real result = fn values; \
	ctx->v[0] = (c64_vector128){0}; \
	memcpy(&ctx->v[0], &result, sizeof(result)); \
} while (0)
#define BLAS_RESULT(params, values) do { \
	if (args->width == sizeof(float)) \
		BLAS_RESULT_TYPED(float, params, values); \
	else \
		BLAS_RESULT_TYPED(double, params, values); \
} while (0)

static bool level_one(blas_args *args, vector_op op) {
	c64_guest_context *ctx = args->frame->ctx;
	int n = blas_int(args);
	if (n < MIN_VECTOR)
		return false;
	scalar alpha = {0};
	if (op == AXPY || op == SCAL)
		alpha = coefficient(args, 0);
	int ix, iy = 0;
	void *x = vector(args, n, &ix, op == SCAL);
	if (!x)
		return false;
	void *y = nullptr;
	if (op == DOT || op == AXPY || op == COPY) {
		y = vector(args, n, &iy, op != DOT);
		if (!y)
			return false;
	}
	switch (op) {
	case DOT:
		if (args->fortran)
			BLAS_RESULT((int *, const real *, int *, const real *, int *), (&n, x, &ix, y, &iy));
		else
			BLAS_RESULT((int, const real *, int, const real *, int), (n, x, ix, y, iy));
		break;
	case NORM:
		if (args->fortran)
			BLAS_RESULT((int *, const real *, int *), (&n, x, &ix));
		else
			BLAS_RESULT((int, const real *, int), (n, x, ix));
		break;
	case IAMAX:
		if (args->width == sizeof(float)) {
			size_t (*fn)(int, const float *, int);
			memcpy(&fn, &args->symbol, sizeof(fn));
			ctx->x[0] = fn(n, x, ix);
		} else {
			size_t (*fn)(int, const double *, int);
			memcpy(&fn, &args->symbol, sizeof(fn));
			ctx->x[0] = fn(n, x, ix);
		}
		break;
	case AXPY:
		if (args->fortran)
			BLAS_CALL((int *, real *, const real *, int *, real *, int *), (&n, &VALUE(alpha), x, &ix, y, &iy));
		else
			BLAS_CALL((int, real, const real *, int, real *, int), (n, VALUE(alpha), x, ix, y, iy));
		break;
	case SCAL:
		if (args->fortran)
			BLAS_CALL((int *, real *, real *, int *), (&n, &VALUE(alpha), x, &ix));
		else
			BLAS_CALL((int, real, real *, int), (n, VALUE(alpha), x, ix));
		break;
	case COPY:
		if (args->fortran)
			BLAS_CALL((int *, const real *, int *, real *, int *), (&n, x, &ix, y, &iy));
		else
			BLAS_CALL((int, const real *, int, real *, int), (n, x, ix, y, iy));
		break;
	}
	return true;
}

bool c64_openblas_lp64(void *handle) {
	void *sym = c64_dlsym(handle, "openblas_get_config");
	if (!sym)
		return true;
	const char *(*config)(void);
	memcpy(&config, &sym, sizeof(config));
	const char *s = config();
	return s && !strstr(s, "USE64BITINT");
}

static uint64_t openblas_int(c64_native_frame *f, void *sym) {
	int (*fn)(void);
	memcpy(&fn, &sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(int64_t)fn();
	return 1;
}

static uint64_t openblas_set_threads(c64_native_frame *f, void *sym) {
	void (*fn)(int);
	memcpy(&fn, &sym, sizeof(fn));
	fn((int32_t)f->ctx->x[0]);
	return 1;
}

static uint64_t openblas_string(c64_native_frame *f, void *sym) {
	const char *(*fn)(void);
	memcpy(&fn, &sym, sizeof(fn));
	uint64_t addr = c64_thunk_mirror_cstr(f->vm, fn());
	if (!addr)
		return 0;
	c64_reservation_clear(f->reservation);
	f->ctx->x[0] = addr;
	return 1;
}

/* Each descriptor binds the guest calling convention and precision. */
#define BLAS_OPS(X) \
	X(gemm, gemm(&args, false), true) \
	X(symm, symm(&args), true) \
	X(syrk, syrk(&args), true) \
	X(trsm, triangular(&args), true) \
	X(trmm, triangular(&args), true) \
	X(gemv, gemv(&args, false), true) \
	X(symv, gemv(&args, true), true) \
	X(ger, ger(&args), true) \
	X(trsv, trsv(&args), true) \
	X(dot, level_one(&args, DOT), false) \
	X(axpy, level_one(&args, AXPY), true) \
	X(scal, level_one(&args, SCAL), true) \
	X(nrm2, level_one(&args, NORM), false) \
	X(asum, level_one(&args, NORM), false) \
	X(copy, level_one(&args, COPY), true)
#define LAPACK_OPS(X) \
	X(getrf, LA_GETRF) X(getrs, LA_GETRS) X(gesv, LA_GESV) X(getri, LA_GETRI) \
	X(potrf, LA_POTRF) X(potrs, LA_POTRS) X(geqrf, LA_GEQRF) X(gels, LA_GELS) \
	X(syev, LA_SYEV) X(syevd, LA_SYEVD) X(gesvd, LA_GESVD) X(gesdd, LA_GESDD)
#define WRAP(name, type, ft, invoke, writes) \
	static uint64_t wrap_##name(c64_native_frame *f, void *sym) { \
		blas_args args = {.frame = f, .symbol = sym, .width = sizeof(type), .fortran = ft}; \
		if (!(invoke)) \
			return 0; \
		if (writes) \
			c64_reservation_clear(f->reservation); \
		return 1; \
	}
#define PAIR(prefix, type, name, invoke, writes) \
	WRAP(cblas_##prefix##name, type, false, invoke, writes) \
	WRAP(prefix##name##_, type, true, invoke, writes)
#define BLAS_WRAP(name, invoke, writes) \
	PAIR(s, float, name, invoke, writes) \
	PAIR(d, double, name, invoke, writes)
#define LAPACK_WRAP(name, op) \
	WRAP(s##name##_, float, true, c64_thunk_lapack(&args, op), true) \
	WRAP(d##name##_, double, true, c64_thunk_lapack(&args, op), true)
BLAS_OPS(BLAS_WRAP)
PAIR(c, float, gemm, gemm(&args, true), true)
PAIR(z, double, gemm, gemm(&args, true), true)
WRAP(cblas_isamax, float, false, level_one(&args, IAMAX), false)
WRAP(cblas_idamax, double, false, level_one(&args, IAMAX), false)
LAPACK_OPS(LAPACK_WRAP)

#define SYM(name) {#name, nullptr, wrap_##name, 0}
#define BLAS_DESC(name, invoke, writes) \
	SYM(cblas_s##name), SYM(cblas_d##name), SYM(s##name##_), SYM(d##name##_),
#define LAPACK_DESC(name, op) SYM(s##name##_), SYM(d##name##_),
static const c64_host_sym_desc symbols[] = {
	BLAS_OPS(BLAS_DESC)
	SYM(cblas_cgemm), SYM(cblas_zgemm), SYM(cgemm_), SYM(zgemm_),
	SYM(cblas_isamax), SYM(cblas_idamax),
	LAPACK_OPS(LAPACK_DESC)
	{"openblas_get_num_threads", nullptr, openblas_int, 0},
	{"openblas_set_num_threads", nullptr, openblas_set_threads, 0},
	{"openblas_get_config", nullptr, openblas_string, 0},
	{"openblas_get_corename", nullptr, openblas_string, 0},
	{"openblas_get_parallel", nullptr, openblas_int, 0},
};

static const char *const openblas_names[] = {"libopenblas.so.0", "libopenblas.so", "libblas.so.3", "libblas.so", nullptr};
static const char *const blas_names[] = {"libopenblas.so.0", "libblas.so.3", "libblas.so", nullptr};
static const char *const cblas_names[] = {"libopenblas.so.0", "libcblas.so.3", "libcblas.so", "libblas.so.3", nullptr};
static const char *const lapack_names[] = {"libopenblas.so.0", "liblapack.so.3", "liblapack.so", nullptr};

#define COUNT_BLAS(name, invoke, writes) + 4
#define COUNT_LAPACK(name, op) + 2
enum {
	BLAS_COUNT = 6 BLAS_OPS(COUNT_BLAS),
	LAPACK_COUNT = 0 LAPACK_OPS(COUNT_LAPACK),
	OPENBLAS_COUNT = sizeof(symbols) / sizeof(*symbols)
};
static_assert(OPENBLAS_COUNT == BLAS_COUNT + LAPACK_COUNT + 5);
const c64_host_lib_desc c64_blas_libs[] = {
	{"libopenblas.so", openblas_names, symbols, OPENBLAS_COUNT},
	{"libopenblas_", openblas_names, symbols, OPENBLAS_COUNT},
	{"libopenblas-", openblas_names, symbols, OPENBLAS_COUNT},
	{"libopenblasp-", openblas_names, symbols, OPENBLAS_COUNT},
	{"libopenblaso-", openblas_names, symbols, OPENBLAS_COUNT},
	{"libblas.so", blas_names, symbols, BLAS_COUNT},
	{"libcblas.so", cblas_names, symbols, BLAS_COUNT},
	{"liblapack.so", lapack_names, symbols + BLAS_COUNT, LAPACK_COUNT},
};
