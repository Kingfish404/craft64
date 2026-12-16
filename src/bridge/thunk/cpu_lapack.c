#include "bridge/thunk/thunk_blas_internal.h"
#include <stdlib.h>

/* LAPACK uses column-major storage even when called from a C guest. Arrays
	ignored by a workspace query get local storage. Only WORK(1), IWORK(1)
	(for SYEVD) and INFO are outputs in that mode. */
static int *info_arg(blas_args *args) {
	return blas_buffer(args, blas_next(args), 1, sizeof(int), true);
}

static void *workspace(blas_args *args, uint64_t addr, int length, bool query, int64_t minimum) {
	if (!query && (length < 1 || length < minimum))
		return nullptr;
	return blas_buffer(args, addr, query ? 1 : (size_t)length, args->width, true);
}

static void *matrix(blas_args *args, uint64_t addr, int rows, int cols, int ld, bool write) {
	return blas_matrix(args, addr, rows, cols, ld, false, args->width, write);
}

/* GETRS and GETRI use IPIV as indirect row/column indices. Never let an
	unchecked or subsequently modified guest index reach the host routine. */
static int *copy_pivots(blas_args *args, uint64_t addr, int n) {
	size_t count = (size_t)n;
	const void *src = blas_buffer(args, addr, count, sizeof(int), false);
	if (!src)
		return nullptr;
	int *p = malloc(count * sizeof(int));
	if (!p)
		return nullptr;
	memcpy(p, src, count * sizeof(int));
	for (int i = 0; i < n; ++i) {
		if (p[i] < 1 || p[i] > n) {
			free(p);
			return nullptr;
		}
	}
	return p;
}

static bool lu(blas_args *args, lapack_op op) {
	char trans = op == LA_GETRS ? blas_char(args, "NTC") : 'N';
	int m = blas_int(args);
	int n = op == LA_GETRF ? blas_int(args) : m;
	bool solve = op == LA_GESV || op == LA_GETRS;
	int nrhs = solve ? blas_int(args) : 1;
	uint64_t ga = blas_next(args);
	int lda = blas_int(args);
	uint64_t gp = blas_next(args);
	uint64_t gb = solve ? blas_next(args) : 0;
	int ldb = solve ? blas_int(args) : 0;
	uint64_t gw = op == LA_GETRI ? blas_next(args) : 0;
	int lwork = op == LA_GETRI ? blas_int(args) : 0;
	int *info = info_arg(args);
	bool query = lwork == -1;
	if (!info || n < 1 || m < 1 || nrhs < 1 || lda < m)
		return false;
	double unused = 0;
	int dummy = 0;
	void *a = query ? &unused : matrix(args, ga, m, n, lda, op != LA_GETRS);
	void *b = solve ? matrix(args, gb, n, nrhs, ldb, true) : nullptr;
	void *work = op == LA_GETRI ? workspace(args, gw, lwork, query, n) : nullptr;
	if (!a || (solve && !b) || (op == LA_GETRI && !work))
		return false;
	bool copy = !query && (op == LA_GETRS || op == LA_GETRI);
	int *piv = &dummy;
	if (copy)
		piv = copy_pivots(args, gp, n);
	else if (!query)
		piv = blas_buffer(args, gp, (size_t)(m < n ? m : n), sizeof(int), true);
	if (!piv)
		return false;
	switch (op) {
	case LA_GETRF:
		BLAS_CALL((int *, int *, real *, int *, int *, int *), (&m, &n, a, &lda, piv, info));
		break;
	case LA_GETRS:
		BLAS_CALL((char *, int *, int *, const real *, int *, const int *, real *, int *, int *, size_t),
				(&trans, &n, &nrhs, a, &lda, piv, b, &ldb, info, 1));
		break;
	case LA_GESV:
		BLAS_CALL((int *, int *, real *, int *, int *, real *, int *, int *),
				(&n, &nrhs, a, &lda, piv, b, &ldb, info));
		break;
	case LA_GETRI:
		BLAS_CALL((int *, real *, int *, const int *, real *, int *, int *),
				(&n, a, &lda, piv, work, &lwork, info));
		break;
	default: break;
	}
	if (copy)
		free(piv);
	return true;
}

static bool cholesky(blas_args *args, bool solve) {
	char uplo = blas_char(args, "UL");
	int n = blas_int(args);
	int nrhs = solve ? blas_int(args) : 1;
	uint64_t ga = blas_next(args);
	int lda = blas_int(args);
	void *a = matrix(args, ga, n, n, lda, !solve);
	if (!a)
		return false;
	if (solve) {
		uint64_t gb = blas_next(args);
		int ldb = blas_int(args);
		void *b = matrix(args, gb, n, nrhs, ldb, true);
		int *info = info_arg(args);
		if (!b || !info)
			return false;
		BLAS_CALL((char *, int *, int *, const real *, int *, real *, int *, int *, size_t),
				(&uplo, &n, &nrhs, a, &lda, b, &ldb, info, 1));
	} else {
		int *info = info_arg(args);
		if (!info)
			return false;
		BLAS_CALL((char *, int *, real *, int *, int *, size_t), (&uplo, &n, a, &lda, info, 1));
	}
	return true;
}

static bool qr(blas_args *args, bool solve) {
	char trans = solve ? blas_char(args, "NT") : 'N';
	int m = blas_int(args), n = blas_int(args);
	int nrhs = solve ? blas_int(args) : 1;
	uint64_t ga = blas_next(args);
	int lda = blas_int(args);
	uint64_t gb = blas_next(args);
	int ldb = solve ? blas_int(args) : 0;
	uint64_t gw = blas_next(args);
	int lwork = blas_int(args);
	int *info = info_arg(args);
	int small = m < n ? m : n, large = m > n ? m : n;
	if (!info || small < 1 || nrhs < 1 || lda < m || (solve && ldb < large))
		return false;
	bool query = lwork == -1;
	int64_t minimum = solve ? (int64_t)small + (small > nrhs ? small : nrhs) : n;
	void *work = workspace(args, gw, lwork, query, minimum);
	double unused = 0;
	void *a = query ? &unused : matrix(args, ga, m, n, lda, true);
	void *b = &unused;
	if (!query) {
		b = solve ? matrix(args, gb, large, nrhs, ldb, true)
				: blas_buffer(args, gb, (size_t)small, args->width, true);
	}
	if (!work || !a || !b)
		return false;
	if (solve) {
		BLAS_CALL((char *, int *, int *, int *, real *, int *, real *, int *, real *, int *, int *, size_t),
				(&trans, &m, &n, &nrhs, a, &lda, b, &ldb, work, &lwork, info, 1));
	} else {
		BLAS_CALL((int *, int *, real *, int *, real *, real *, int *, int *),
				(&m, &n, a, &lda, b, work, &lwork, info));
	}
	return true;
}

static bool eigen(blas_args *args, bool divide) {
	char job = blas_char(args, "NV"), uplo = blas_char(args, "UL");
	int n = blas_int(args);
	uint64_t ga = blas_next(args);
	int lda = blas_int(args);
	uint64_t ge = blas_next(args), gw = blas_next(args);
	int lwork = blas_int(args);
	uint64_t gi = divide ? blas_next(args) : 0;
	int liwork = divide ? blas_int(args) : 0;
	int *info = info_arg(args);
	if (!info || n < 1 || lda < n)
		return false;
	bool query = lwork == -1 || liwork == -1;
	int64_t dim = n;
	int64_t minimum = 3 * dim - 1, imin = 1;
	if (divide) {
		minimum = n == 1 ? 1 : 2 * dim + 1;
		if (job == 'V' && n > 1) {
			if (dim * dim > INT_MAX / 2)
				return false;
			minimum = 1 + 6 * dim + 2 * dim * dim;
			imin = 3 + 5 * dim;
		}
	}
	double unused = 0;
	void *work = workspace(args, gw, lwork, query, minimum);
	void *a = query ? &unused : matrix(args, ga, n, n, lda, true);
	void *w = query ? &unused : blas_buffer(args, ge, (size_t)n, args->width, true);
	if (!work || !a || !w)
		return false;
	if (divide) {
		if (!query && liwork < imin)
			return false;
		int *iwork = blas_buffer(args, gi, query ? 1 : (size_t)liwork, sizeof(int), true);
		if (!iwork)
			return false;
		BLAS_CALL((char *, char *, int *, real *, int *, real *, real *, int *, int *, int *, int *, size_t, size_t),
				(&job, &uplo, &n, a, &lda, w, work, &lwork, iwork, &liwork, info, 1, 1));
	} else {
		BLAS_CALL((char *, char *, int *, real *, int *, real *, real *, int *, int *, size_t, size_t),
				(&job, &uplo, &n, a, &lda, w, work, &lwork, info, 1, 1));
	}
	return true;
}

static int64_t svd_minimum(bool divide, char job, int64_t k, int64_t large) {
	if (!divide)
		return 3 * k + (2 * k > large ? 2 * k : large);
	if (job == 'N')
		return 3 * k + (7 * k > large ? 7 * k : large);
	if (k * k > INT_MAX / 4)
		return INT64_MAX;
	if (job == 'O') {
		int64_t tmp = 5 * k * k + 4 * k;
		return 3 * k + (tmp > large ? tmp : large);
	}
	if (job == 'S')
		return 4 * k * k + 7 * k;
	return 4 * k * k + 6 * k + large;
}

static bool svd(blas_args *args, bool divide) {
	char job = blas_char(args, "ASON");
	char jobvt = divide ? job : blas_char(args, "ASON");
	int m = blas_int(args), n = blas_int(args);
	uint64_t ga = blas_next(args);
	int lda = blas_int(args);
	uint64_t gs = blas_next(args), gu = blas_next(args);
	int ldu = blas_int(args);
	uint64_t gv = blas_next(args);
	int ldvt = blas_int(args);
	uint64_t gw = blas_next(args);
	int lwork = blas_int(args);
	uint64_t gi = divide ? blas_next(args) : 0;
	int *info = info_arg(args);
	int k = m < n ? m : n;
	if (!info || k < 1 || lda < m || (!divide && job == 'O' && jobvt == 'O'))
		return false;
	/* GESDD overwrite mode keeps the smaller square set of singular vectors
		and overwrites A with the other set. GESVD has independent job flags. */
	int ucols = job == 'A' ? m : job == 'S' ? k : 0;
	int vrows = jobvt == 'A' ? n : jobvt == 'S' ? k : 0;
	if (divide && job == 'O') {
		if (m >= n)
			vrows = n;
		else
			ucols = m;
	}
	if (ldu < (ucols ? m : 1) || ldvt < (vrows ? vrows : 1))
		return false;
	bool query = lwork == -1;
	int64_t minimum = svd_minimum(divide, job, k, m > n ? m : n);
	void *work = workspace(args, gw, lwork, query, minimum);
	double unused = 0;
	void *a = query ? &unused : matrix(args, ga, m, n, lda, true);
	void *s = query ? &unused : blas_buffer(args, gs, (size_t)k, args->width, true);
	void *u = query || !ucols ? &unused : matrix(args, gu, m, ucols, ldu, true);
	void *vt = query || !vrows ? &unused : matrix(args, gv, vrows, n, ldvt, true);
	if (!work || !a || !s || !u || !vt)
		return false;
	if (divide) {
		int dummy;
		int *iwork = query ? &dummy : blas_buffer(args, gi, 8 * (size_t)k, sizeof(int), true);
		if (!iwork)
			return false;
		BLAS_CALL((char *, int *, int *, real *, int *, real *, real *, int *, real *, int *, real *,
					int *, int *, int *, size_t),
				(&job, &m, &n, a, &lda, s, u, &ldu, vt, &ldvt, work, &lwork, iwork, info, 1));
	} else {
		BLAS_CALL((char *, char *, int *, int *, real *, int *, real *, real *, int *, real *, int *,
					real *, int *, int *, size_t, size_t),
				(&job, &jobvt, &m, &n, a, &lda, s, u, &ldu, vt, &ldvt, work, &lwork, info, 1, 1));
	}
	return true;
}

uint64_t c64_thunk_lapack(blas_args *args, lapack_op op) {
	switch (op) {
	case LA_GETRF:
	case LA_GETRS:
	case LA_GESV:
	case LA_GETRI:
		return lu(args, op);
	case LA_POTRF:
	case LA_POTRS:
		return cholesky(args, op == LA_POTRS);
	case LA_GEQRF:
	case LA_GELS:
		return qr(args, op == LA_GELS);
	case LA_SYEV:
	case LA_SYEVD:
		return eigen(args, op == LA_SYEVD);
	case LA_GESVD:
	case LA_GESDD:
		return svd(args, op == LA_GESDD);
	}
	return 0;
}
