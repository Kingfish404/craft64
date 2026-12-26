#define _GNU_SOURCE
#include "test.h"
#include "bridge/thunk/host_thunk.h"
#include "bridge/thunk/thunk_libc_internal.h"
#include "core/base/endian.h"
#include "runtime/state/session.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
	BASE = 0x20000, END = BASE + C64_PAGE_SIZE, STACK = BASE + 0xf00,
	A = BASE + 0x100, B = BASE + 0x200, C = BASE + 0x300,
	N = BASE + 0x20, ONE = BASE + 0x28, TRANS = BASE + 0x30,
	ALPHA = BASE + 0x40, BETA = BASE + 0x50,
	PIVOT = BASE + 0x60, INFO = BASE + 0x70, WORK = BASE + 0x80, LWORK = BASE + 0x90
};

static c64_vm *data_vm(void) {
	c64_vm *vm = nullptr;
	if (c64_vm_create(48, &vm) != C64_OK)
		return nullptr;
	vm->wall_clock = true;
	if (c64_vm_map(vm, (c64_guest_range){{BASE}, {C64_PAGE_SIZE}}, 3) != C64_OK) {
		c64_vm_destroy(vm);
		return nullptr;
	}
	return vm;
}

static const c64_host_lib_desc *library(const char *name) {
	size_t count;
	const c64_host_lib_desc *libs = c64_cpu_lib_descs(&count);
	for (size_t i = 0; i < count; ++i)
		if (!strcmp(libs[i].soname_prefix, name))
			return &libs[i];
	return nullptr;
}

static void *open_library(const char *name) {
	const c64_host_lib_desc *lib = library(name);
	if (!lib)
		return nullptr;
	for (size_t i = 0; lib->host_names[i]; ++i) {
		void *h = c64_dlopen(lib->host_names[i]);
		if (h)
			return h;
	}
	return nullptr;
}

/* Feed one ELF64 STT_FUNC through the same registration and lookup used by
	the loader. Keep the kind so subsequent registrations can reuse the PC. */
static uint16_t bind_symbol(c64_vm *vm, const char *lib, const char *name) {
	uint8_t sym[24] = {[4] = 2, [6] = 1};
	c64_store_le64(sym + 8, 0x40000);
	if (!c64_host_thunk_register_elf(vm, lib, 0, 0x40000, 4096, sym, sizeof(sym), sizeof(sym),
									name, strlen(name) + 1))
		return 0;
	return c64_vm_lookup_libc_thunk(vm, 0x40000, nullptr);
}

static uint64_t sample_host(void) {
	return 1;
}

static void test_full_flag(c64_vm *vm) {
	c64_test_begin("full-context descriptors opt out of the leaf path");
	static const c64_host_sym_desc leaf = {"leaf", "l:", nullptr, 0};
	static const c64_host_sym_desc full = {"full", "l:", nullptr, C64_HOST_FULL};
	uint64_t (*fn)(void) = sample_host;
	void *sym;
	memcpy(&sym, &fn, sizeof(sym));
	uint64_t pc = c64_thunk_alloc_dynamic_stub(vm, sym, &leaf);
	C64_CHECK(pc && (c64_vm_lookup_libc_thunk(vm, pc, nullptr) & C64_THUNK_HOST_LEAF));
	pc = c64_thunk_alloc_dynamic_stub(vm, sym, &full);
	uint16_t kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_CHECK(pc && kind >= C64_THUNK_HOST_BASE && !(kind & C64_THUNK_HOST_LEAF));
}

static void descriptors(void) {
	c64_test_begin("LP64 scientific SONAMEs and precision-specific symbol sets");
	const char *const names[] = {"libopenblas.so.0", "libopenblas_pthread.so.0",
								"libopenblas-r0.3.26.so", "libopenblasp-r0.3.26.so",
								"libopenblaso-r0.3.26.so", "libblas.so.3",
								"libcblas.so.3", "liblapack.so.3", "libfftw3.so.3",
								"libfftw3f.so.3", "libwebpdecoder.so.3"};
	for (unsigned i = 0; i < C64_COUNT(names); ++i)
		C64_CHECK(c64_host_thunk_matches_soname(names[i]));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas64_.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas64.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblasp64-r0.3.26.so"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas_haswell64_.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas_ilp64.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libblas64.so.3"));
	C64_CHECK(!c64_host_thunk_matches_soname("libfftw3l.so.3"));
	const char *const libs[] = {"libopenblas.so", "libblas.so", "libcblas.so", "liblapack.so",
								"libfftw3.so", "libfftw3f.so"};
	const size_t counts[] = {95, 66, 66, 24, 28, 28};
	for (unsigned i = 0; i < C64_COUNT(libs); ++i) {
		const c64_host_lib_desc *lib = library(libs[i]);
		C64_REQUIRE(lib && lib->sym_count == counts[i]);
		for (size_t j = 0; j < lib->sym_count; ++j) {
			const char *name = lib->syms[j].name;
			C64_CHECK(lib->syms[j].custom && !strstr(name, "malloc") && !strstr(name, "_free"));
			size_t k = 0;
			while (k < j && strcmp(name, lib->syms[k].name))
				++k;
			C64_CHECK(k == j);
		}
	}
}

static uint64_t invoke(c64_native_frame *f, uint16_t kind, const uint64_t *values, size_t n) {
	memcpy(f->ctx->x, values, (n > 8 ? 8 : n) * sizeof(*values));
	f->ctx->sp = STACK;
	if (n > 8 && c64_vm_write(f->vm, STACK, values + 8, (n - 8) * sizeof(*values), nullptr) != C64_OK)
		return 0;
	return c64_host_thunk_dispatch(f, kind);
}

#define CALL(f, kind, ...) invoke(f, kind, (const uint64_t[]){__VA_ARGS__}, \
								sizeof((const uint64_t[]){__VA_ARGS__}) / sizeof(uint64_t))

static void put_real(c64_native_frame *f, uint64_t addr, bool single, const double *data, unsigned n) {
	float buf[8];
	C64_REQUIRE(n <= C64_COUNT(buf));
	for (unsigned i = 0; i < n; ++i)
		buf[i] = (float)data[i];
	C64_REQUIRE(c64_vm_write(f->vm, addr, single ? (const void *)buf : data,
							n * (single ? sizeof(float) : sizeof(double)), nullptr) == C64_OK);
}

static bool reals(c64_native_frame *f, uint64_t addr, bool single, const double *expected, unsigned n) {
	float s[8];
	double d[8];
	if (n > C64_COUNT(s) || c64_vm_read(f->vm, addr, single ? (void *)s : d,
									n * (single ? sizeof(float) : sizeof(double)), nullptr) != C64_OK)
		return false;
	for (unsigned i = 0; i < n; ++i)
		if ((single ? (double)s[i] : d[i]) != expected[i])
			return false;
	return true;
}

static void test_blas(c64_native_frame *f, void *h, bool single) {
	c64_test_begin(single ? "SGEMM and SGEMV including stack arguments" : "DGEMM and DGEMV including stack arguments");
	const char *gemm = single ? "sgemm_" : "dgemm_";
	const char *gemv = single ? "sgemv_" : "dgemv_";
	const char *cblas = single ? "cblas_sgemm" : "cblas_dgemm";
	uint16_t mm = bind_symbol(f->vm, "libblas.so.3", gemm);
	uint16_t mv = bind_symbol(f->vm, "libblas.so.3", gemv);
	C64_REQUIRE((mm & C64_THUNK_HOST_LEAF) && (mv & C64_THUNK_HOST_LEAF));
	put_real(f, A, single, (double[]){1, 3, 2, 4}, 4);
	put_real(f, B, single, (double[]){5, 7, 6, 8}, 4);
	put_real(f, C, single, (double[]){1, 1, 1, 1}, 4);
	put_real(f, ALPHA, single, (double[]){2}, 1);
	put_real(f, BETA, single, (double[]){1}, 1);
	c64_reservation *r = f->reservation;
	r->size = 8;
	C64_REQUIRE(CALL(f, mm, TRANS, TRANS, N, N, N, ALPHA, A, N, B, N, BETA, C, N));
	C64_CHECK(!r->size && reals(f, C, single, (double[]){39, 87, 45, 101}, 4));
	C64_CHECK(!CALL(f, mm, TRANS, TRANS, N, N, N, ALPHA, A, ONE, B, N, BETA, C, N));
	C64_CHECK(!CALL(f, mm, TRANS, TRANS, N, N, N, ALPHA, A, N, B, N, BETA, END - 8, N));
	put_real(f, C, single, (double[]){1, 1}, 2);
	C64_REQUIRE(CALL(f, mv, TRANS, N, N, ALPHA, A, N, B, ONE, BETA, C, ONE));
	C64_CHECK(reals(f, C, single, (double[]){39, 87}, 2));
	if (!c64_dlsym(h, cblas))
		return;
	uint16_t cm = bind_symbol(f->vm, "libblas.so.3", cblas);
	C64_REQUIRE(cm);
	put_real(f, C, single, (double[]){1, 1, 1, 1}, 4);
	size_t width = single ? sizeof(float) : sizeof(double);
	C64_REQUIRE(c64_vm_read(f->vm, ALPHA, &f->ctx->v[0], width, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(f->vm, BETA, &f->ctx->v[1], width, nullptr) == C64_OK);
	C64_REQUIRE(CALL(f, cm, 101, 111, 111, 2, 2, 2, A, 2, B, 2, C, 2));
	C64_CHECK(reals(f, C, single, (double[]){47, 63, 69, 93}, 4));
	C64_CHECK(!CALL(f, cm, 101, 111, 111, INT_MAX, INT_MAX, INT_MAX, A, INT_MAX, B, INT_MAX, C, INT_MAX));
	C64_CHECK(!CALL(f, cm, 105, 111, 111, 2, 2, 2, A, 2, B, 2, C, 2));
}

static void test_vector_blas(c64_native_frame *f, void *h) {
	c64_test_begin("Level 1 threshold, negative stride, FP and index results");
	float input[256] = {[0] = 2, [255] = 3};
	C64_REQUIRE(c64_vm_write(f->vm, A, input, sizeof(input), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(f->vm, A + 1024, input, sizeof(input), nullptr) == C64_OK);
	if (c64_dlsym(h, "cblas_sdot")) {
		uint16_t dot = bind_symbol(f->vm, "libblas.so", "cblas_sdot");
		C64_REQUIRE(dot);
		C64_CHECK(!CALL(f, dot, 255, A, 1, A + 1024, 1));
		C64_CHECK(!CALL(f, dot, 256, A, INT_MAX, A + 1024, 1));
		C64_REQUIRE(CALL(f, dot, 256, A, UINT32_MAX, A + 1024, 1));
		float result;
		memcpy(&result, &f->ctx->v[0], sizeof(result));
		C64_CHECK(result == 12);
	}
	if (c64_dlsym(h, "cblas_isamax")) {
		uint16_t amax = bind_symbol(f->vm, "libblas.so", "cblas_isamax");
		C64_REQUIRE(amax && CALL(f, amax, 256, A, 1));
		C64_CHECK(f->ctx->x[0] == 255);
	}
	if (c64_dlsym(h, "cblas_zgemm")) {
		uint16_t mm = bind_symbol(f->vm, "libblas.so", "cblas_zgemm");
		put_real(f, A, false, (double[]){1, 2}, 2);
		put_real(f, B, false, (double[]){2, -1}, 2);
		put_real(f, ALPHA, false, (double[]){1, 0}, 2);
		put_real(f, BETA, false, (double[]){0, 0}, 2);
		C64_REQUIRE(mm && CALL(f, mm, 102, 111, 111, 1, 1, 1, ALPHA, A, 1, B, 1, BETA, C, 1));
		C64_CHECK(reals(f, C, false, (double[]){4, 3}, 2));
	}
}

static void test_lapack(c64_native_frame *f) {
	c64_test_begin("LAPACK factorization, solve, pivot validation and workspace queries");
	const char *lib = "liblapack.so.3";
	uint16_t gesv = bind_symbol(f->vm, lib, "dgesv_"), getrf = bind_symbol(f->vm, lib, "dgetrf_");
	uint16_t getrs = bind_symbol(f->vm, lib, "dgetrs_"), syev = bind_symbol(f->vm, lib, "dsyev_");
	uint16_t geqrf = bind_symbol(f->vm, lib, "dgeqrf_");
	C64_REQUIRE(gesv && getrf && getrs && syev && geqrf);
	const double mat[] = {2, 1, 2, 3}, rhs[] = {6, 7};
	int info = 42, pivots[2];
	C64_REQUIRE(c64_vm_write(f->vm, INFO, &info, sizeof(info), nullptr) == C64_OK);
	put_real(f, A, false, mat, 4);
	put_real(f, B, false, rhs, 2);
	C64_REQUIRE(CALL(f, gesv, N, ONE, A, N, PIVOT, B, N, INFO));
	C64_REQUIRE(c64_vm_read(f->vm, INFO, &info, sizeof(info), nullptr) == C64_OK);
	C64_CHECK(!info && reals(f, B, false, (double[]){1, 2}, 2));
	put_real(f, A, false, mat, 4);
	C64_REQUIRE(CALL(f, getrf, N, N, A, N, PIVOT, INFO));
	C64_REQUIRE(c64_vm_read(f->vm, PIVOT, pivots, sizeof(pivots), nullptr) == C64_OK);
	C64_CHECK(pivots[0] == 1 && pivots[1] == 2);
	C64_CHECK(reals(f, A, false, (double[]){2, 0.5, 2, 2}, 4));
	put_real(f, B, false, rhs, 2);
	C64_REQUIRE(CALL(f, getrs, TRANS, N, ONE, A, N, PIVOT, B, N, INFO));
	C64_CHECK(reals(f, B, false, (double[]){1, 2}, 2));
	pivots[1] = INT_MAX;
	C64_REQUIRE(c64_vm_write(f->vm, PIVOT, pivots, sizeof(pivots), nullptr) == C64_OK);
	C64_CHECK(!CALL(f, getrs, TRANS, N, ONE, A, N, PIVOT, B, N, INFO));
	int lwork = -1;
	C64_REQUIRE(c64_vm_write(f->vm, LWORK, &lwork, sizeof(lwork), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(f->vm, TRANS, "NU", 2, nullptr) == C64_OK);
	double result = 0;
	C64_REQUIRE(CALL(f, syev, TRANS, TRANS + 1, N, 0, N, 0, END - 8, LWORK, INFO));
	C64_REQUIRE(c64_vm_read(f->vm, END - 8, &result, sizeof(result), nullptr) == C64_OK);
	C64_CHECK(result >= 5 && isfinite(result));
	C64_REQUIRE(CALL(f, geqrf, N, N, 0, N, 0, WORK, LWORK, INFO));
	C64_REQUIRE(c64_vm_read(f->vm, WORK, &result, sizeof(result), nullptr) == C64_OK);
	C64_CHECK(result >= 2 && isfinite(result));
	lwork = 32;
	C64_REQUIRE(c64_vm_write(f->vm, LWORK, &lwork, sizeof(lwork), nullptr) == C64_OK);
	C64_CHECK(!CALL(f, geqrf, N, N, A, N, B, END - 8, LWORK, INFO));
	put_real(f, A, false, (double[]){1, 0, 0, 4}, 4);
	C64_REQUIRE(CALL(f, syev, TRANS, TRANS + 1, N, A, N, B, C, LWORK, INFO));
	C64_CHECK(reals(f, B, false, (double[]){1, 4}, 2));
	uint16_t svd = bind_symbol(f->vm, lib, "dgesvd_"), dd = bind_symbol(f->vm, lib, "dgesdd_");
	C64_REQUIRE(svd && dd);
	C64_REQUIRE(CALL(f, svd, TRANS, TRANS, N, N, A, N, B, 0, ONE, 0, ONE, C, LWORK, INFO));
	C64_CHECK(reals(f, B, false, (double[]){4, 1}, 2));
	put_real(f, A, false, (double[]){4, 0, 0, 1}, 4);
	C64_REQUIRE(CALL(f, dd, TRANS, N, N, A, N, B, 0, ONE, 0, ONE, C, LWORK, BASE + 0x500, INFO));
	C64_CHECK(reals(f, B, false, (double[]){4, 1}, 2));
}

typedef struct {
	c64_vm *vm;
	uint16_t kind;
	uint64_t handle, out;
	bool ok;
} fft_thread;

static void *execute_shared(void *opaque) {
	fft_thread *job = opaque;
	c64_guest_context ctx = {0};
	c64_native_frame f = {.vm = job->vm, .ctx = &ctx, .bias = job->vm->direct.bias};
	for (unsigned i = 0; i < 32; ++i)
		if (!CALL(&f, job->kind, job->handle, A, job->out))
			return nullptr;
	job->ok = true;
	return nullptr;
}

static void shared_fft(c64_native_frame *f, uint16_t kind, uint64_t plan, bool single) {
	fft_thread jobs[4];
	pthread_t threads[C64_COUNT(jobs)];
	unsigned count = 0;
	for (; count < C64_COUNT(jobs); ++count) {
		jobs[count] = (fft_thread){.vm = f->vm, .kind = kind, .handle = plan, .out = C + count * 128};
		if (pthread_create(&threads[count], nullptr, execute_shared, &jobs[count]))
			break;
	}
	C64_CHECK(count == C64_COUNT(jobs));
	for (unsigned i = 0; i < count; ++i) {
		C64_CHECK(!pthread_join(threads[i], nullptr));
		C64_CHECK(jobs[i].ok && reals(f, jobs[i].out, single, (double[]){1, 0, 0, -1, -1, 0, 0, 1}, 8));
	}
}

static void test_fft(c64_native_frame *f, bool single) {
	c64_test_begin(single ? "FFTW single precision plan ownership and execution" : "FFTW double precision execution");
	const char *lib = single ? "libfftw3f.so" : "libfftw3.so";
	const char *prefix = single ? "fftwf_" : "fftw_";
	enum { PLAN, RUN, DFT, DESTROY, R2C, RUN_R2C, MANY, CLEANUP, COST, FLOPS, C2R, RUN_C2R, R2R, RUN_R2R };
	const char *const suffixes[] = {"plan_dft_1d", "execute", "execute_dft", "destroy_plan", "plan_dft_r2c_1d",
								"execute_dft_r2c", "plan_many_dft", "cleanup", "cost", "flops",
								"plan_dft_c2r", "execute_dft_c2r", "plan_r2r_3d", "execute_r2r"};
	uint16_t kinds[C64_COUNT(suffixes)];
	for (unsigned i = 0; i < C64_COUNT(kinds); ++i) {
		char name[64];
		snprintf(name, sizeof(name), "%s%s", prefix, suffixes[i]);
		kinds[i] = bind_symbol(f->vm, lib, name);
		C64_REQUIRE(kinds[i]);
	}
	c64_reservation *r = f->reservation;
	put_real(f, A, single, (double[]){0, 0, 1, 0, 0, 0, 0, 0}, 8);
	C64_CHECK(!CALL(f, kinds[PLAN], 4, A, END - 8, UINT32_MAX, 64));
	C64_REQUIRE(CALL(f, kinds[PLAN], 4, A, B, UINT32_MAX, 64));
	uint64_t plan = f->ctx->x[0];
	C64_REQUIRE(plan && plan >= f->vm->limit);
	C64_CHECK(!CALL(f, kinds[RUN], 0x1234));
	C64_CHECK(!CALL(f, kinds[DESTROY], 0x1234));
	C64_CHECK(!CALL(f, kinds[RUN_R2C], plan, A, B));
	C64_CHECK(!CALL(f, kinds[DFT], plan, A, A));
	C64_CHECK(!CALL(f, kinds[DFT], plan, A, END - 8));
	r->size = 8;
	C64_REQUIRE(CALL(f, kinds[RUN], plan));
	C64_CHECK(!r->size && reals(f, B, single, (double[]){1, 0, 0, -1, -1, 0, 0, 1}, 8));
	shared_fft(f, kinds[DFT], plan, single);
	put_real(f, B, single, (double[]){2, 0, 0, 0, 0, 0, 0, 0}, 8);
	C64_REQUIRE(CALL(f, kinds[DFT], plan, B, C));
	C64_CHECK(reals(f, C, single, (double[]){2, 0, 2, 0, 2, 0, 2, 0}, 8));
	C64_REQUIRE(CALL(f, kinds[COST], plan));
	double cost;
	memcpy(&cost, &f->ctx->v[0], sizeof(cost));
	C64_CHECK(isfinite(cost) && cost >= 0);
	C64_REQUIRE(CALL(f, kinds[FLOPS], plan, WORK, WORK + 8, WORK + 16));
	C64_CHECK(!CALL(f, kinds[FLOPS], plan, WORK, WORK + 8, END));
	c64_vm *other = data_vm();
	C64_REQUIRE(other);
	c64_guest_context ctx = {0};
	c64_native_frame alt = {.vm = other, .ctx = &ctx, .bias = other->direct.bias};
	C64_CHECK(!CALL(&alt, kinds[RUN], plan));
	C64_CHECK(!CALL(&alt, kinds[DESTROY], plan));
	C64_REQUIRE(bind_symbol(other, lib, single ? "fftwf_execute" : "fftw_execute"));
	C64_REQUIRE(CALL(&alt, kinds[PLAN], 4, A, B, UINT32_MAX, 64));
	uint64_t second = ctx.x[0];
	C64_REQUIRE(second && second != plan);
	C64_REQUIRE(CALL(f, kinds[DESTROY], plan));
	C64_CHECK(!CALL(f, kinds[RUN], plan) && !CALL(f, kinds[DESTROY], plan));
	put_real(f, A, single, (double[]){1, 2, 3, 4}, 4);
	C64_REQUIRE(CALL(f, kinds[R2C], 4, A, B, 64));
	plan = f->ctx->x[0];
	C64_REQUIRE(plan && CALL(f, kinds[RUN_R2C], plan, A, B));
	C64_CHECK(reals(f, B, single, (double[]){10, 0, -2, 2, -2, 0}, 6));
	int four = 4;
	C64_REQUIRE(c64_vm_write(f->vm, WORK, &four, sizeof(four), nullptr) == C64_OK);
	C64_REQUIRE(CALL(f, kinds[C2R], 1, WORK, B, C, 64));
	uint64_t inverse = f->ctx->x[0];
	C64_REQUIRE(inverse && CALL(f, kinds[RUN_C2R], inverse, B, C));
	C64_CHECK(reals(f, C, single, (double[]){4, 8, 12, 16}, 4));
	put_real(f, A, single, (double[]){1, 0, 0, 0}, 4);
	C64_REQUIRE(CALL(f, kinds[R2R], 1, 1, 4, A, B, 2, 2, 2, 64));
	uint64_t hartley = f->ctx->x[0];
	C64_REQUIRE(hartley && CALL(f, kinds[RUN_R2R], hartley, A, B));
	C64_CHECK(reals(f, B, single, (double[]){1, 1, 1, 1}, 4));
	C64_REQUIRE(CALL(f, kinds[CLEANUP], 0));
	C64_CHECK(!CALL(f, kinds[RUN], plan));
	C64_CHECK(!CALL(f, kinds[RUN], inverse) && !CALL(f, kinds[RUN], hartley));
	C64_CHECK(CALL(&alt, kinds[RUN], second));
	c64_vm_destroy(other); /* Deliberately destroy a VM with a live host plan. */
	put_real(f, A, single, (double[]){1, 0, 2, 0, 3, 0, 4, 0}, 8);
	C64_CHECK(!CALL(f, kinds[MANY], 1, N, 2, A, 0, 1, INT_MAX, B, 0, 1, 2, UINT32_MAX, 64));
	C64_REQUIRE(CALL(f, kinds[MANY], 1, N, 2, A, 0, 1, 2, B, 0, 1, 2, UINT32_MAX, 64));
	plan = f->ctx->x[0];
	C64_REQUIRE(plan && CALL(f, kinds[RUN], plan));
	C64_CHECK(reals(f, B, single, (double[]){3, 0, -1, 0, 7, 0, -1, 0}, 8));
	c64_guest_range page = {{BASE}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_protect(f->vm, page, C64_PERM_READ) == C64_OK);
	C64_CHECK(!CALL(f, kinds[RUN], plan));
	C64_REQUIRE(c64_vm_protect(f->vm, page, 3) == C64_OK);
	C64_REQUIRE(CALL(f, kinds[DESTROY], plan));
	c64_guest_range input = {{END}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map(f->vm, input, 3) == C64_OK);
	put_real(f, END, single, (double[]){1, 2, 3, 4}, 4);
	C64_REQUIRE(c64_vm_protect(f->vm, input, C64_PERM_READ) == C64_OK);
	C64_CHECK(!CALL(f, kinds[R2C], 4, END, B, 0));
	C64_REQUIRE(CALL(f, kinds[R2C], 4, END, B, 16));
	plan = f->ctx->x[0];
	C64_REQUIRE(plan && CALL(f, kinds[RUN], plan));
	C64_CHECK(reals(f, B, single, (double[]){10, 0, -2, 2, -2, 0}, 6));
	C64_REQUIRE(c64_vm_unmap(f->vm, input) == C64_OK);
	C64_CHECK(!CALL(f, kinds[RUN], plan));
	C64_REQUIRE(CALL(f, kinds[DESTROY], plan));
}

static double fp_result(c64_native_frame *f, bool single) {
	double d;
	float s;
	memcpy(&d, &f->ctx->v[0], sizeof(d));
	memcpy(&s, &f->ctx->v[0], sizeof(s));
	return single ? (double)s : d;
}

static void test_scalar(c64_native_frame *f, bool single) {
	c64_test_begin(single ? "single precision scalar libm" : "double precision scalar libm");
	const int order = -3;
	const double a = 1.25;
	const float b = 1.25f;
	const struct {
		c64_libc_kind d, s;
		double expected;
		float expected_f;
	} cases[] = {
		{C64_LIBM_EXP10, C64_LIBM_EXP10F, exp10(a), exp10f(b)},
		{C64_LIBM_J0, C64_LIBM_J0F, j0(a), j0f(b)},
		{C64_LIBM_J1, C64_LIBM_J1F, j1(a), j1f(b)},
		{C64_LIBM_Y0, C64_LIBM_Y0F, y0(a), y0f(b)},
		{C64_LIBM_Y1, C64_LIBM_Y1F, y1(a), y1f(b)},
		{C64_LIBM_JN, C64_LIBM_JNF, jn(order, a), jnf(order, b)},
		{C64_LIBM_YN, C64_LIBM_YNF, yn(order, a), ynf(order, b)},
	};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		c64_libc_kind kind = single ? cases[i].s : cases[i].d;
		double expected = single ? (double)cases[i].expected_f : cases[i].expected;
		C64_CHECK(c64_native_libm_table()[kind - C64_LIBM_FIRST] != nullptr);
		memcpy(&f->ctx->v[0], single ? (const void *)&b : &a, single ? sizeof(b) : sizeof(a));
		C64_REQUIRE(c64_native_libc_thunk(f, (uint32_t)order, 0, 0, kind));
		C64_CHECK(fabs(fp_result(f, single) - expected) < (single ? 1e-5 : 1e-13));
	}
	c64_libc_kind gamma_kind = single ? C64_LIBC_LGAMMAF_R : C64_LIBC_LGAMMA_R;
	put_real(f, A, single, (double[]){-0.5}, 1);
	size_t width = single ? sizeof(float) : sizeof(double);
	C64_REQUIRE(c64_vm_read(f->vm, A, &f->ctx->v[0], width, nullptr) == C64_OK);
	C64_CHECK(!c64_native_libc_thunk(f, END - 1, 0, 0, gamma_kind));
	C64_REQUIRE(c64_native_libc_thunk(f, INFO, 0, 0, gamma_kind));
	int sign;
	C64_REQUIRE(c64_vm_read(f->vm, INFO, &sign, sizeof(sign), nullptr) == C64_OK);
	C64_CHECK(sign == -1 && f->thunk_ret == INFO);
	C64_CHECK(fabs(fp_result(f, single) - log(2 * sqrt(M_PI))) < (single ? 1e-6 : 1e-14));
	f->ctx->v[0] = (c64_vector128){0};
	C64_REQUIRE(c64_native_libc_thunk(f, B, C, 0, single ? C64_LIBC_SINCOSF : C64_LIBC_SINCOS));
	C64_CHECK(f->thunk_ret == B && reals(f, B, single, (double[]){0}, 1) && reals(f, C, single, (double[]){1}, 1));
}

static void test_math_vectors(c64_native_frame *f) {
	c64_test_begin("NEON libmvec unary, binary and all-lane fallback");
	double a[] = {0.5, -0.25}, d[2];
	memcpy(&f->ctx->v[0], a, sizeof(a));
	C64_REQUIRE(c64_native_libc_thunk(f, 42, 0, 0, C64_LIBMVEC_SIN));
	memcpy(d, &f->ctx->v[0], sizeof(d));
	C64_CHECK(f->thunk_ret == 42 && fabs(d[0] - sin(a[0])) < 1e-14 && fabs(d[1] - sin(a[1])) < 1e-14);
	memcpy(&f->ctx->v[0], (double[]){2, 3}, sizeof(d));
	memcpy(&f->ctx->v[1], (double[]){3, 2}, sizeof(d));
	C64_REQUIRE(c64_native_libc_thunk(f, 24, 0, 0, C64_LIBMVEC_POW));
	memcpy(d, &f->ctx->v[0], sizeof(d));
	C64_CHECK(f->thunk_ret == 24 && d[0] == 8 && d[1] == 9);
	float x[] = {0, 1, -1, 2}, y[] = {1, 0, 2, -1}, s[4];
	memcpy(&f->ctx->v[0], x, sizeof(x));
	C64_REQUIRE(c64_native_libc_thunk(f, 0, 0, 0, C64_LIBMVEC_EXPF));
	memcpy(s, &f->ctx->v[0], sizeof(s));
	for (unsigned i = 0; i < 4; ++i)
		C64_CHECK(fabsf(s[i] - expf(x[i])) < 1e-6f);
	memcpy(&f->ctx->v[0], x, sizeof(x));
	memcpy(&f->ctx->v[1], y, sizeof(y));
	C64_REQUIRE(c64_native_libc_thunk(f, 0, 0, 0, C64_LIBMVEC_ATAN2F));
	memcpy(s, &f->ctx->v[0], sizeof(s));
	for (unsigned i = 0; i < 4; ++i)
		C64_CHECK(fabsf(s[i] - atan2f(x[i], y[i])) < 1e-6f);
	y[3] = NAN;
	memcpy(&f->ctx->v[0], x, sizeof(x));
	memcpy(&f->ctx->v[1], y, sizeof(y));
	C64_CHECK(!c64_native_libc_thunk(f, 0, 0, 0, C64_LIBMVEC_ATAN2F));
	C64_CHECK(!memcmp(&f->ctx->v[0], x, sizeof(x)));
	x[3] = 1024.0f;
	memcpy(&f->ctx->v[0], x, sizeof(x));
	C64_CHECK(!c64_native_libc_thunk(f, 0, 0, 0, C64_LIBMVEC_EXPF));
	C64_CHECK(!memcmp(&f->ctx->v[0], x, sizeof(x)));
	/* 64-bit 2-lane float NEON (_ZGVnN2v_*f / _ZGVnN2vv_*f) must zero the upper 64 bits. */
	float f2_in[4] = {0.5f, -0.25f, 99.0f, 88.0f}, f2_y[4] = {1.0f, 2.0f, NAN, NAN};
	memcpy(&f->ctx->v[0], f2_in, sizeof(f2_in));
	C64_REQUIRE(c64_native_libc_thunk(f, 17, 0, 0, C64_LIBMVEC_SINF2));
	uint64_t hi = 0;
	memcpy(s, &f->ctx->v[0], sizeof(s));
	memcpy(&hi, (const uint8_t *)&f->ctx->v[0] + 8, sizeof(hi));
	C64_CHECK(f->thunk_ret == 17 && hi == 0 && fabsf(s[0] - sinf(0.5f)) < 1e-6f &&
			fabsf(s[1] - sinf(-0.25f)) < 1e-6f);
	memcpy(&f->ctx->v[0], f2_in, sizeof(f2_in));
	memcpy(&f->ctx->v[1], f2_y, sizeof(f2_y));
	C64_REQUIRE(c64_native_libc_thunk(f, 0, 0, 0, C64_LIBMVEC_ATAN2F2));
	memcpy(s, &f->ctx->v[0], sizeof(s));
	memcpy(&hi, (const uint8_t *)&f->ctx->v[0] + 8, sizeof(hi));
	C64_CHECK(hi == 0 && fabsf(s[0] - atan2f(0.5f, 1.0f)) < 1e-6f &&
			fabsf(s[1] - atan2f(-0.25f, 2.0f)) < 1e-6f);
}

static void test_libc_aliases_and_fortify(void) {
	c64_test_begin("libc mempcpy/stpncpy/strlcpy/strlcat/bcopy/wmem/fortify thunks");
	c64_vm *vm = data_vm();
	C64_REQUIRE(vm);
	c64_direct_open(vm, C64_VA_AUTO);
	C64_REQUIRE(vm->direct.permissions);
	c64_guest_context ctx = {0};
	c64_reservation r = {.address = &ctx.exclusive_address};
	c64_native_frame frame = {.vm = vm, .ctx = &ctx, .bias = vm->direct.bias, .reservation = &r};
	c64_native_frame *f = &frame;
	char buf[64] = {0};
	const char msg[] = "craft64-thunk-audit";
	C64_REQUIRE(c64_vm_write(vm, A, msg, sizeof(msg), nullptr) == C64_OK);

	/* mempcpy & __mempcpy_chk */
	f->ctx->x[3] = 32;
	C64_REQUIRE(c64_native_libc_thunk(f, B, A, sizeof(msg), C64_LIBC_MEMPCPY_CHK));
	C64_CHECK(f->thunk_ret == B + sizeof(msg));
	C64_REQUIRE(c64_vm_read(vm, B, buf, sizeof(msg), nullptr) == C64_OK);
	C64_CHECK(!memcmp(buf, msg, sizeof(msg)));
	f->ctx->x[3] = 4;
	C64_CHECK(!c64_native_libc_thunk(f, B, A, sizeof(msg), C64_LIBC_MEMPCPY_CHK));

	/* bcopy overlapping */
	C64_REQUIRE(c64_native_libc_thunk(f, B, B + 4, sizeof(msg), C64_LIBC_BCOPY));
	C64_CHECK(f->thunk_ret == B);
	C64_REQUIRE(c64_vm_read(vm, B + 4, buf, sizeof(msg), nullptr) == C64_OK);
	C64_CHECK(!memcmp(buf, msg, sizeof(msg)));

	/* __explicit_bzero_chk */
	C64_CHECK(!c64_native_libc_thunk(f, B, 16, 8, C64_LIBC_EXPLICIT_BZERO_CHK));
	C64_REQUIRE(c64_native_libc_thunk(f, B, 16, 16, C64_LIBC_EXPLICIT_BZERO_CHK));
	C64_REQUIRE(c64_vm_read(vm, B, buf, 16, nullptr) == C64_OK);
	for (unsigned i = 0; i < 16; ++i)
		C64_CHECK(buf[i] == 0);

	/* stpncpy & __stpncpy_chk */
	f->ctx->x[3] = 32;
	C64_REQUIRE(c64_native_libc_thunk(f, C, A, 24, C64_LIBC_STPNCPY_CHK));
	C64_CHECK(f->thunk_ret == C + strlen(msg));
	C64_REQUIRE(c64_vm_read(vm, C, buf, 24, nullptr) == C64_OK);
	C64_CHECK(!strcmp(buf, msg) && buf[23] == 0);
	f->ctx->x[3] = 8;
	C64_CHECK(!c64_native_libc_thunk(f, C, A, 24, C64_LIBC_STPNCPY_CHK));

	/* strlcpy / __strlcpy_chk / strlcat / __strlcat_chk */
	f->ctx->x[3] = 8;
	C64_REQUIRE(c64_native_libc_thunk(f, C, A, 8, C64_LIBC_STRLCPY_CHK));
	C64_CHECK(f->thunk_ret == strlen(msg));
	C64_REQUIRE(c64_vm_read(vm, C, buf, 8, nullptr) == C64_OK);
	C64_CHECK(!strcmp(buf, "craft64"));
	f->ctx->x[3] = 4;
	C64_CHECK(!c64_native_libc_thunk(f, C, A, 8, C64_LIBC_STRLCPY_CHK));
	f->ctx->x[3] = 16;
	C64_REQUIRE(c64_native_libc_thunk(f, C, A, 12, C64_LIBC_STRLCAT_CHK));
	C64_CHECK(f->thunk_ret == 7 + strlen(msg));
	C64_REQUIRE(c64_vm_read(vm, C, buf, 12, nullptr) == C64_OK);
	C64_CHECK(!strcmp(buf, "craft64craf"));

	/* wmempcpy / __wmemcpy_chk / __wmemset_chk / wmemchr */
	const uint32_t wsrc[4] = {10, 20, 30, 40};
	uint32_t wdst[4] = {0};
	C64_REQUIRE(c64_vm_write(vm, A, wsrc, sizeof(wsrc), nullptr) == C64_OK);
	f->ctx->x[3] = 4;
	C64_REQUIRE(c64_native_libc_thunk(f, B, A, 4, C64_LIBC_WMEMPCPY_CHK));
	C64_CHECK(f->thunk_ret == B + 16);
	C64_REQUIRE(c64_vm_read(vm, B, wdst, sizeof(wdst), nullptr) == C64_OK);
	C64_CHECK(!memcmp(wdst, wsrc, sizeof(wsrc)));
	C64_REQUIRE(c64_native_libc_thunk(f, B, 30, 4, C64_LIBC_WMEMCHR));
	C64_CHECK(f->thunk_ret == B + 8);
	f->ctx->x[3] = 2;
	C64_CHECK(!c64_native_libc_thunk(f, B, 0x55, 4, C64_LIBC_WMEMSET_CHK));
	f->ctx->x[3] = 4;
	C64_REQUIRE(c64_native_libc_thunk(f, B, 0x55, 4, C64_LIBC_WMEMSET_CHK));
	C64_REQUIRE(c64_vm_read(vm, B, wdst, sizeof(wdst), nullptr) == C64_OK);
	C64_CHECK(wdst[0] == 0x55 && wdst[3] == 0x55);

	/* M1: wmemcmp must use AArch64 unsigned uint32_t ordering (0x80000000u > 1u). */
	const uint32_t wu_hi[2] = {0x80000000u, 0u}, wu_lo[2] = {1u, 0u};
	C64_REQUIRE(c64_vm_write(vm, A, wu_hi, sizeof(wu_hi), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, B, wu_lo, sizeof(wu_lo), nullptr) == C64_OK);
	C64_REQUIRE(c64_native_libc_thunk(f, A, B, 1, C64_LIBC_WMEMCMP));
	C64_CHECK((int64_t)f->thunk_ret > 0);
	C64_REQUIRE(c64_native_libc_thunk(f, B, A, 1, C64_LIBC_WMEMCMP));
	C64_CHECK((int64_t)f->thunk_ret < 0);

	/* M2: strcasecmp/strncasecmp must defer ASCII 'I' vs 'i' mismatch to guest locale. */
	C64_REQUIRE(c64_vm_write(vm, A, "I", 2, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, B, "i", 2, nullptr) == C64_OK);
	C64_CHECK(!c64_native_libc_thunk(f, A, B, 0, C64_LIBC_STRCASECMP));
	C64_CHECK(!c64_native_libc_thunk(f, A, B, 1, C64_LIBC_STRNCASECMP));
	C64_REQUIRE(c64_vm_write(vm, A, "Abc", 4, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, B, "aBC", 4, nullptr) == C64_OK);
	C64_REQUIRE(c64_native_libc_thunk(f, A, B, 0, C64_LIBC_STRCASECMP));
	C64_CHECK(f->thunk_ret == 0);
	c64_vm_destroy(vm);
}

static int check_u32_pure_fn(uint32_t u) {
	return u == UINT32_C(0x80000000) ? 1 : -1;
}

static int check_u32_mixed_fn(uint32_t u, const void *p) {
	return (u == UINT32_C(0x80000000) && p != nullptr) ? 1 : -1;
}

static void test_audit_regressions(void) {
	c64_test_begin("audit regressions: FPCR/strict-FP, RV64 u32 ABI, multi-VM stubs, ELF cache/clone/stripped, BLAS SONAME");

	/* H1: math thunks must defer when FPCR != 0 or vm->strict_fp_budget != 0. */
	c64_vm *vm = data_vm();
	C64_REQUIRE(vm);
	c64_direct_open(vm, C64_VA_AUTO);
	c64_guest_context ctx = {0};
	c64_reservation r = {.address = &ctx.exclusive_address};
	c64_native_frame f = {.vm = vm, .ctx = &ctx, .bias = vm->direct.bias, .reservation = &r};
	double d_in = 1.25;
	memcpy(&ctx.v[0], &d_in, sizeof(d_in));
	ctx.fpcr = UINT32_C(1) << 22; /* RMode = RP */
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBM_RINT));
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBM_SQRT));
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBMVEC_SIN));
	C64_CHECK(!c64_native_libc_thunk(&f, A, B, 0, C64_LIBC_SINCOS));
	C64_CHECK(!c64_native_libc_thunk(&f, A, 0, 0, C64_LIBC_LGAMMA_R));
	ctx.fpcr = UINT32_C(1) << 24; /* FZ */
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBM_FMA));
	ctx.fpcr = 0;
	vm->strict_fp_budget = 64u;
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBM_SIN));
	C64_CHECK(!c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBMVEC_SIN));
	C64_CHECK(!c64_native_libc_thunk(&f, A, B, 0, C64_LIBC_SINCOS));
	vm->strict_fp_budget = 0;
	C64_CHECK(c64_native_libc_thunk(&f, 0, 0, 0, C64_LIBM_RINT));

	/* H1 on engine (JIT on RV64 / interpreter on host): FPCR != 0 and strict_fp_budget != 0
		must bypass the host libm thunk and execute guest instructions instead. */
	{
		/* Guest function returns 2.0 (fmov d0, #2.0 -> 0x1e601000; ret -> 0xd65f03c0). */
		const uint32_t prog[] = {0xd63f0120, 0xd4000001, [16] = 0x1e601000, [17] = 0xd65f03c0};
		c64_engine *e = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(e);
		e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = c64_native_available() ? C64_ENGINE_JIT : C64_ENGINE_INTERP;
		cfg.va_mode = C64_VA_BIASED;
		C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
		e->vm->wall_clock = true;
		c64_vm_register_thunk_pc(e->vm, 0x40040, C64_LIBM_RINT, false);
		double x = 1.25, out = 0.0;
		/* Default FPCR=0, strict_fp_budget=0 -> host thunk rint(1.25) == 1.0 */
		e->context.pc.value = 0x40000;
		e->context.x[9] = 0x40040;
		e->context.fpcr = 0;
		memcpy(&e->context.v[0], &x, sizeof(x));
		C64_REQUIRE(c64_engine_run(e, (c64_budget){0}).kind == C64_EXIT_SYSCALL);
		memcpy(&out, &e->context.v[0], sizeof(out));
		C64_CHECK(out == 1.0);
		/* Non-zero FPCR -> must execute guest code returning 2.0 */
		e->context.pc.value = 0x40000;
		e->context.x[9] = 0x40040;
		e->context.fpcr = UINT32_C(1) << 22;
		memcpy(&e->context.v[0], &x, sizeof(x));
		C64_REQUIRE(c64_engine_run(e, (c64_budget){0}).kind == C64_EXIT_SYSCALL);
		memcpy(&out, &e->context.v[0], sizeof(out));
		C64_CHECK(out == 2.0);
		/* strict_fp_budget != 0 -> must execute guest code returning 2.0 even with FPCR=0 */
		e->context.pc.value = 0x40000;
		e->context.x[9] = 0x40040;
		e->context.fpcr = 0;
		e->vm->strict_fp_budget = 64u;
		memcpy(&e->context.v[0], &x, sizeof(x));
		C64_REQUIRE(c64_engine_run(e, (c64_budget){0}).kind == C64_EXIT_SYSCALL);
		memcpy(&out, &e->context.v[0], sizeof(out));
		C64_CHECK(out == 2.0);
		c64_engine_destroy(e);
	}

	/* H2: RV64 LP64D psABI sign-extension for SIG_ARG_U (0x80000000u). */
	{
		static const c64_host_sym_desc d_pure = {"test_u32_pure", "i:u", nullptr, 0};
		static const c64_host_sym_desc d_mixed = {"test_u32_mixed", "i:up", nullptr, 0};
		C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}}, 5) == C64_OK);
		C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{C64_THUNK_ARENA_BASE}, {C64_THUNK_ARENA_SIZE}}, 3) == C64_OK);
		void *fn1 = nullptr, *fn2 = nullptr;
		int (*fp1)(uint32_t) = check_u32_pure_fn;
		int (*fp2)(uint32_t, const void *) = check_u32_mixed_fn;
		memcpy(&fn1, &fp1, sizeof(fn1));
		memcpy(&fn2, &fp2, sizeof(fn2));
		uint64_t pc1 = c64_thunk_alloc_dynamic_stub(vm, fn1, &d_pure);
		uint64_t pc2 = c64_thunk_alloc_dynamic_stub(vm, fn2, &d_mixed);
		C64_REQUIRE(pc1 && pc2 && pc1 != pc2);
		uint16_t id1 = c64_vm_lookup_libc_thunk(vm, pc1, nullptr);
		uint16_t id2 = c64_vm_lookup_libc_thunk(vm, pc2, nullptr);
		C64_REQUIRE(id1 >= C64_THUNK_HOST_BASE && id2 >= C64_THUNK_HOST_BASE);
		ctx.x[0] = UINT64_C(0x1234000080000000);
		C64_REQUIRE(c64_host_thunk_dispatch(&f, id1));
		C64_CHECK((int64_t)ctx.x[0] == 1);
		ctx.x[0] = UINT64_C(0x1234000080000000);
		ctx.x[1] = A;
		C64_REQUIRE(c64_host_thunk_dispatch(&f, id2));
		C64_CHECK((int64_t)ctx.x[0] == 1);

		/* H4: two simultaneous VMs must keep independent dynamic stubs and mirrored strings. */
		c64_vm *vm2 = data_vm();
		C64_REQUIRE(vm2);
		C64_REQUIRE(c64_vm_map(vm2, (c64_guest_range){{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}}, 5) == C64_OK);
		C64_REQUIRE(c64_vm_map(vm2, (c64_guest_range){{C64_THUNK_ARENA_BASE}, {C64_THUNK_ARENA_SIZE}}, 3) == C64_OK);
		static const char str_a1[] = "vm-a-first", str_a2[] = "vm-a-second", str_b1[] = "vm-b-first";
		uint64_t sa1 = c64_thunk_mirror_cstr(vm, str_a1);
		uint64_t sb1 = c64_thunk_mirror_cstr(vm2, str_b1);
		uint64_t sa2 = c64_thunk_mirror_cstr(vm, str_a2);
		uint64_t pc1_vm2 = c64_thunk_alloc_dynamic_stub(vm2, fn1, &d_pure);
		uint64_t pc1_again = c64_thunk_alloc_dynamic_stub(vm, fn1, &d_pure);
		uint64_t pc2_vm2 = c64_thunk_alloc_dynamic_stub(vm2, fn2, &d_mixed);
		C64_CHECK(pc1_again == pc1 && pc1_vm2 && pc2_vm2 && pc1_vm2 != pc2_vm2);
		C64_CHECK(sa1 && sb1 && sa2 && sa1 != sa2);
		char rbuf[32] = {0};
		C64_REQUIRE(c64_vm_read(vm, sa1, rbuf, sizeof(str_a1), nullptr) == C64_OK);
		C64_CHECK(!strcmp(rbuf, str_a1));
		C64_REQUIRE(c64_vm_read(vm, sa2, rbuf, sizeof(str_a2), nullptr) == C64_OK);
		C64_CHECK(!strcmp(rbuf, str_a2));
		C64_REQUIRE(c64_vm_read(vm2, sb1, rbuf, sizeof(str_b1), nullptr) == C64_OK);
		C64_CHECK(!strcmp(rbuf, str_b1));
		c64_vm_destroy(vm2);
	}

	/* M4 (partial then full ELF cache) + M7 (c64_vm_clone preserves thunks). */
	{
		uint8_t elf[8192] = {0};
		c64_test_elf_header(elf, 3, 0, 2);
		c64_test_phdr(elf + 64, 1, 5, 0, 0, sizeof(elf), sizeof(elf), 4096);
		c64_test_phdr(elf + 120, 2, 4, 320, 320, 32, 32, 8);
		c64_store_le64(elf + 40, 192);
		c64_store_le16(elf + 58, 64);
		c64_store_le16(elf + 60, 2);
		c64_store_le32(elf + 192 + 4, 11);
		c64_store_le64(elf + 192 + 24, 352);
		c64_store_le64(elf + 192 + 32, 24);
		c64_store_le32(elf + 192 + 40, 1);
		c64_store_le64(elf + 192 + 56, 24);
		c64_store_le32(elf + 256 + 4, 3);
		c64_store_le64(elf + 256 + 24, 384);
		c64_store_le64(elf + 256 + 32, 128);
		c64_store_le64(elf + 320, 14);
		c64_store_le32(elf + 352, 32);
		elf[356] = 2;
		elf[358] = 1;
		c64_store_le64(elf + 360, 0x1100); /* second page */
		memcpy(elf + 384, "libm.so.6", 10);
		memcpy(elf + 416, "__exp_finite", 13);
		char path[] = "/tmp/craft64-elf-XXXXXX";
		int fd = mkstemp(path);
		C64_REQUIRE(fd >= 0 && write(fd, elf, sizeof(elf)) == sizeof(elf));
		/* First register only the first 4 KiB (does not cover 0x1100). */
		c64_vm_register_libc_elf(vm, fd, 0x60000, 0, 4096);
		C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x61100, nullptr) == 0);
		/* Then register the full 8 KiB: cache must NOT have poisoned 0x1100. */
		c64_vm_register_libc_elf(vm, fd, 0x60000, 0, sizeof(elf));
		C64_CHECK(unlink(path) == 0);
		close(fd);
		C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x61100, nullptr) == C64_LIBM_EXP);
		/* M7: cloning VM must preserve registered thunks. */
		c64_vm *cloned = nullptr;
		C64_REQUIRE(c64_vm_clone(vm, &cloned) == C64_OK);
		C64_CHECK(c64_vm_lookup_libc_thunk(cloned, 0x61100, nullptr) == C64_LIBM_EXP);
		c64_vm_destroy(cloned);
		c64_vm_unregister_libc_range(vm, 0x60000, sizeof(elf));
	}

	/* Section-header-stripped ELF (shoff == 0, shnum == 0) via PT_DYNAMIC + DT_HASH. */
	{
		uint8_t elf[512] = {0};
		c64_test_elf_header(elf, 3, 0, 2);
		c64_test_phdr(elf + 64, 1, 5, 0, 0, sizeof(elf), sizeof(elf), 4096);
		c64_test_phdr(elf + 120, 2, 4, 192, 192, 128, 128, 8);
		/* PT_DYNAMIC entries at 192: DT_STRTAB(5)=384, DT_SYMTAB(6)=320, DT_STRSZ(10)=128,
			DT_SYMENT(11)=24, DT_HASH(4)=368, DT_SONAME(14)=0, DT_NULL(0) */
		c64_store_le64(elf + 192 + 0, 5);   c64_store_le64(elf + 192 + 8, 384);
		c64_store_le64(elf + 192 + 16, 6);  c64_store_le64(elf + 192 + 24, 320);
		c64_store_le64(elf + 192 + 32, 10); c64_store_le64(elf + 192 + 40, 128);
		c64_store_le64(elf + 192 + 48, 11); c64_store_le64(elf + 192 + 56, 24);
		c64_store_le64(elf + 192 + 64, 4);  c64_store_le64(elf + 192 + 72, 368);
		c64_store_le64(elf + 192 + 80, 14); c64_store_le64(elf + 192 + 88, 0);
		/* 2 dynsym entries at 320 (index 0 = null, index 1 = __sqrt_finite at 0x100) */
		c64_store_le32(elf + 344, 32);
		elf[348] = 2;
		elf[350] = 1;
		c64_store_le64(elf + 352, 0x100);
		/* DT_HASH at 368: nbucket=1, nchain=2 */
		c64_store_le32(elf + 368, 1);
		c64_store_le32(elf + 372, 2);
		memcpy(elf + 384, "libm.so.6", 10);
		memcpy(elf + 416, "__sqrt_finite", 14);
		c64_vm_register_libc_memory(vm, elf, sizeof(elf), 0x70000);
		C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x70100, nullptr) == C64_LIBM_SQRT);
		c64_vm_unregister_libc_range(vm, 0x70000, 4096);
		FILE *fp = tmpfile();
		C64_REQUIRE(fp && fwrite(elf, 1, sizeof(elf), fp) == sizeof(elf) && !fflush(fp));
		c64_vm_register_libc_elf(vm, fileno(fp), 0x70000, 0, sizeof(elf));
		C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x70100, nullptr) == C64_LIBM_SQRT);
		c64_vm_unregister_libc_range(vm, 0x70000, 4096);
		/* An unlinked file may present a different ELF with identical metadata. */
		struct stat st;
		C64_REQUIRE(fstat(fileno(fp), &st) == 0);
		C64_REQUIRE(pwrite(fileno(fp), "__exp_finite", 13, 416) == 13);
		const struct timespec times[] = {st.st_atim, st.st_mtim};
		C64_REQUIRE(futimens(fileno(fp), times) == 0);
		c64_vm_register_libc_elf(vm, fileno(fp), 0x70000, 0, sizeof(elf));
		C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x70100, nullptr) == C64_LIBM_EXP);
		c64_vm_unregister_libc_range(vm, 0x70000, 4096);
		fclose(fp);
	}

	/* OpenBLAS LP64 arm64/aarch64 SONAMEs must match while ILP64 SONAMEs stay rejected. */
	C64_CHECK(c64_host_thunk_matches_soname("libopenblas_arm64.so.0"));
	C64_CHECK(c64_host_thunk_matches_soname("libopenblas_aarch64-r0.3.26.so"));
	C64_CHECK(c64_host_thunk_matches_soname("libopenblasp-r0.3.26.so"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas64.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas64_.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas_aarch64_64_.so"));
	C64_CHECK(!c64_host_thunk_matches_soname("libopenblas_ilp64.so.0"));
	c64_vm_destroy(vm);
}

static void math_elf(c64_vm *vm, const char *soname, const char *name, uint16_t expected) {
	uint8_t elf[512] = {0};
	c64_test_elf_header(elf, 3, 0, 2);
	c64_test_phdr(elf + 64, 1, 5, 0, 0, sizeof(elf), sizeof(elf), 4096);
	c64_test_phdr(elf + 120, 2, 4, 320, 320, 32, 32, 8);
	c64_store_le64(elf + 40, 192);
	c64_store_le16(elf + 58, 64);
	c64_store_le16(elf + 60, 2);
	c64_store_le32(elf + 192 + 4, 11);
	c64_store_le64(elf + 192 + 24, 352);
	c64_store_le64(elf + 192 + 32, 24);
	c64_store_le32(elf + 192 + 40, 1);
	c64_store_le64(elf + 192 + 56, 24);
	c64_store_le32(elf + 256 + 4, 3);
	c64_store_le64(elf + 256 + 24, 384);
	c64_store_le64(elf + 256 + 32, 128);
	c64_store_le64(elf + 320, 14);
	c64_store_le32(elf + 352, 32);
	elf[356] = 2;
	elf[358] = 1;
	c64_store_le64(elf + 360, 0x100);
	memcpy(elf + 384, soname, strlen(soname) + 1);
	memcpy(elf + 416, name, strlen(name) + 1);
	c64_vm_register_libc_memory(vm, elf, sizeof(elf), 0x50000);
	C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x50100, nullptr) == expected);
	c64_vm_unregister_libc_range(vm, 0x50000, 4096);
	FILE *fp = tmpfile();
	C64_REQUIRE(fp && fwrite(elf, 1, sizeof(elf), fp) == sizeof(elf) && !fflush(fp));
	c64_vm_register_libc_elf(vm, fileno(fp), 0x50000, 0, sizeof(elf));
	C64_CHECK(c64_vm_lookup_libc_thunk(vm, 0x50100, nullptr) == expected);
	c64_vm_unregister_libc_range(vm, 0x50000, 4096);
	fclose(fp);
}

static void engine_math(void) {
	c64_test_begin("engine dispatch preserves x0 for integer-order, vector and sign-output math calls");
	const uint32_t prog[] = {0xd63f0120, 0xd4000001, [16] = 0xd65f03c0, [18] = 0xd65f03c0,
							[20] = 0xd65f03c0, [22] = 0xd65f03c0};
	c64_engine *e = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(e);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = c64_native_available() ? C64_ENGINE_JIT : C64_ENGINE_INTERP;
	cfg.va_mode = C64_VA_BIASED;
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{BASE}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	e->vm->wall_clock = true;
	const uint16_t kinds[] = {C64_LIBM_JN, C64_LIBM_YNF, C64_LIBMVEC_POW, C64_LIBC_LGAMMA_R};
	for (unsigned i = 0; i < C64_COUNT(kinds); ++i)
		c64_vm_register_thunk_pc(e->vm, 0x40040 + i * 8, kinds[i], false);
	for (unsigned i = 0; i < C64_COUNT(kinds); ++i) {
		uint64_t x0 = i == 3 ? INFO : UINT64_C(0x12345678fffffffd);
		e->context.pc.value = 0x40000;
		e->context.x[9] = 0x40040 + i * 8;
		e->context.x[0] = x0;
		double lanes[2] = {i == 3 ? -0.5 : 2, 3};
		memcpy(&e->context.v[0], lanes, sizeof(lanes));
		memcpy(&e->context.v[1], (double[]){3, 2}, sizeof(lanes));
		if (i == 1)
			memcpy(&e->context.v[0], &(float){2}, sizeof(float));
		C64_REQUIRE(c64_engine_run(e, (c64_budget){0}).kind == C64_EXIT_SYSCALL);
		C64_CHECK(e->context.x[0] == x0);
		memcpy(lanes, &e->context.v[0], sizeof(lanes));
		if (i == 0) {
			C64_CHECK(fabs(lanes[0] - jn(-3, 2)) < 1e-14);
		} else if (i == 1) {
			float y;
			memcpy(&y, &e->context.v[0], sizeof(y));
			C64_CHECK(fabsf(y - ynf(-3, 2)) < 1e-6f);
		} else if (i == 2) {
			C64_CHECK(lanes[0] == 8 && lanes[1] == 9);
		} else {
			int sign;
			C64_REQUIRE(c64_vm_read(e->vm, INFO, &sign, sizeof(sign), nullptr) == C64_OK);
			C64_CHECK(sign == -1 && fabs(lanes[0] - log(2 * sqrt(M_PI))) < 1e-14);
		}
	}
	c64_engine_destroy(e);
}

static void test_libm_errno_fallback(void) {
	c64_test_begin("host libm thunks preserve host errno and fall back on ERANGE");
	c64_guest_context ctx = {0};
	double big_neg = -1000.0;
	memcpy(&ctx.v[0], &big_neg, sizeof(big_neg));
	errno = EAGAIN;
	C64_CHECK(c64_thunk_dispatch_libm(&ctx, 0, C64_LIBM_EXP) == 0);
	C64_CHECK(errno == EAGAIN);

	double one = 1.0;
	memcpy(&ctx.v[0], &one, sizeof(one));
	errno = EAGAIN;
	C64_CHECK(c64_thunk_dispatch_libm(&ctx, 0, C64_LIBM_EXP) == 1);
	C64_CHECK(errno == EAGAIN);
	double out = 0.0;
	memcpy(&out, &ctx.v[0], sizeof(out));
	C64_CHECK(fabs(out - exp(1.0)) < 1e-12);

	const c64_libm_fn *tbl = c64_native_libm_table();
	typedef double (*d1_fn)(double);
	typedef double (*d2_fn)(double, double);
	typedef double (*di_fn)(double, int);
	typedef float (*f1_fn)(float);
	d1_fn exp_fn = (d1_fn)tbl[C64_LIBM_EXP - C64_LIBM_FIRST];
	d2_fn pow_fn = (d2_fn)tbl[C64_LIBM_POW - C64_LIBM_FIRST];
	di_fn ldexp_fn = (di_fn)tbl[C64_LIBM_LDEXP - C64_LIBM_FIRST];
	f1_fn expf_fn = (f1_fn)tbl[C64_LIBM_EXPF - C64_LIBM_FIRST];

	errno = EAGAIN;
	C64_CHECK(isnan(exp_fn(-1000.0)));
	C64_CHECK(errno == EAGAIN);
	C64_CHECK(fabs(exp_fn(1.0) - exp(1.0)) < 1e-12);
	C64_CHECK(errno == EAGAIN);
	C64_CHECK(isnan(pow_fn(1e-200, 2.0)));
	C64_CHECK(errno == EAGAIN);
	C64_CHECK(isnan(ldexp_fn(1.0, -2000)));
	C64_CHECK(errno == EAGAIN);
	C64_CHECK(isnan(expf_fn(-200.0f)));
	C64_CHECK(errno == EAGAIN);

	d1_fn sqrt_fn = (d1_fn)tbl[C64_LIBM_SQRT - C64_LIBM_FIRST];
	f1_fn sqrtf_fn = (f1_fn)tbl[C64_LIBM_SQRTF - C64_LIBM_FIRST];
	errno = EAGAIN;
	C64_CHECK(isnan(sqrt_fn(-1.0)) && errno == EAGAIN);
	C64_CHECK(fabs(sqrt_fn(9.0) - 3.0) < 1e-14 && errno == EAGAIN);
	C64_CHECK(isnan(sqrtf_fn(-1.0f)) && errno == EAGAIN);
	C64_CHECK(fabsf(sqrtf_fn(9.0f) - 3.0f) < 1e-6f && errno == EAGAIN);
}

static void test_guest_malloc_and_gfortran_ieee(void) {
	c64_test_begin("libgfortran IEEE procedure entry/exit leaf thunks save and restore FP state");
	const c64_host_lib_desc *gf = library("libgfortran.so");
	C64_REQUIRE(gf != nullptr);
	const c64_host_sym_desc *ent = nullptr, *ext = nullptr;
	for (size_t i = 0; i < gf->sym_count; ++i) {
		if (!strcmp(gf->syms[i].name, "_gfortran_ieee_procedure_entry"))
			ent = &gf->syms[i];
		if (!strcmp(gf->syms[i].name, "_gfortran_ieee_procedure_exit"))
			ext = &gf->syms[i];
	}
	C64_REQUIRE(ent && ext && ent->custom && ext->custom);
	c64_vm *vm = data_vm();
	C64_REQUIRE(vm != nullptr);
	c64_guest_context ctx = {.fpcr = 0x01c00000u, .fpsr = 0x15u};
	c64_reservation res = {.address = &ctx.exclusive_address};
	c64_native_frame f = {.vm = vm, .ctx = &ctx, .bias = vm->direct.bias, .reservation = &res};
	ctx.x[0] = A;
	C64_REQUIRE(ent->custom(&f, nullptr) == 1);
	C64_CHECK(ctx.fpcr == 0x01c00000u && ctx.fpsr == 0);
	ctx.fpcr = 0x00400000u;
	ctx.fpsr = 0x04u;
	ctx.x[0] = A;
	C64_REQUIRE(ext->custom(&f, nullptr) == 1);
	C64_CHECK(ctx.fpcr == 0x01c00000u && ctx.fpsr == (0x15u | 0x04u) && ctx.fp_mode_epoch == 1);
	ctx.fpcr = 0x0100u;
	C64_CHECK(ent->custom(&f, nullptr) == 0);
	ctx.fpcr = 0;

	c64_test_begin("guest_malloc slab allocator handles small, medium, large and fallback bias");
	c64_native_frame biased = f;
	biased.bias = 4096;
	C64_CHECK(c64_thunk_dispatch_gmalloc(&biased, vm, 64, 0, 0, C64_LIBC_MALLOC) == 0);
	if (vm->direct.mapping && vm->direct.bias == 0 && (vm->direct.flags & C64_WIDE_APERTURE)) {
		f.bias = 0;
		const uint64_t sizes[] = {16, 48, 128, 256, 1024, 65536};
		uint64_t ptrs[C64_COUNT(sizes)] = {0};
		for (size_t i = 0; i < C64_COUNT(sizes); ++i) {
			C64_REQUIRE(c64_thunk_dispatch_gmalloc(&f, vm, sizes[i], 0, 0, C64_LIBC_MALLOC) == 1);
			ptrs[i] = f.thunk_ret;
			C64_REQUIRE(ptrs[i] != 0 && (ptrs[i] & 15u) == 0);
			uint8_t pat = (uint8_t)(0x31u + i);
			memset((void *)(uintptr_t)ptrs[i], pat, (size_t)sizes[i]);
			C64_REQUIRE(c64_thunk_dispatch_gmalloc(&f, vm, ptrs[i], 0, 0,
													C64_LIBC_MALLOC_USABLE_SIZE) == 1);
			C64_CHECK(f.thunk_ret >= sizes[i]);
		}
		C64_REQUIRE(c64_thunk_dispatch_gmalloc(&f, vm, ptrs[1], 320, 0, C64_LIBC_REALLOC) == 1);
		ptrs[1] = f.thunk_ret;
		C64_REQUIRE(ptrs[1] != 0);
		for (size_t k = 0; k < 48; ++k)
			C64_CHECK(((const uint8_t *)(uintptr_t)ptrs[1])[k] == 0x32u);
		for (size_t i = 0; i < C64_COUNT(sizes); ++i)
			C64_CHECK(c64_thunk_dispatch_gmalloc(&f, vm, ptrs[i], 0, 0, C64_LIBC_FREE) == 1);
		C64_REQUIRE(c64_thunk_dispatch_gmalloc(&f, vm, 16, 8, 0, C64_LIBC_CALLOC) == 1);
		uint64_t zp = f.thunk_ret;
		C64_REQUIRE(zp != 0);
		for (size_t k = 0; k < 128; ++k)
			C64_CHECK(((const uint8_t *)(uintptr_t)zp)[k] == 0);
		C64_CHECK(c64_thunk_dispatch_gmalloc(&f, vm, zp, 0, 0, C64_LIBC_FREE) == 1);
		C64_CHECK(c64_thunk_dispatch_gmalloc(&f, vm, 0, 0, 0, C64_LIBC_FREE) == 1);
	}
	c64_vm_destroy(vm);
}

void c64_test_thunk_sci(void) {
	test_guest_malloc_and_gfortran_ieee();
	descriptors();
	c64_vm *vm = data_vm();
	C64_REQUIRE(vm);
	test_full_flag(vm);
	c64_guest_context ctx = {0};
	c64_reservation r = {.address = &ctx.exclusive_address};
	c64_native_frame f = {.vm = vm, .ctx = &ctx, .bias = vm->direct.bias, .reservation = &r};
	int n = 2, one = 1;
	C64_REQUIRE(c64_vm_write(vm, N, &n, sizeof(n), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, ONE, &one, sizeof(one), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, TRANS, "n", 1, nullptr) == C64_OK);
	void *h = open_library("libblas.so");
	if (h) {
		test_blas(&f, h, true);
		test_blas(&f, h, false);
		test_vector_blas(&f, h);
		c64_dlclose(h);
	}
	h = open_library("liblapack.so");
	if (h) {
		test_lapack(&f);
		c64_dlclose(h);
	}
	for (unsigned i = 0; i < 2; ++i) {
		h = open_library(i ? "libfftw3f.so" : "libfftw3.so");
		if (h) {
			test_fft(&f, i != 0);
			c64_dlclose(h);
		}
		test_scalar(&f, i != 0);
	}
	test_math_vectors(&f);
	test_libc_aliases_and_fortify();
	c64_test_begin("registration from memory and disk including aliases, __*_finite and librt");
	math_elf(vm, "libm.so.6", "pow10", C64_LIBM_EXP10);
	math_elf(vm, "libm.so.6", "pow10f", C64_LIBM_EXP10F);
	math_elf(vm, "libm.so.6", "__exp_finite", C64_LIBM_EXP);
	math_elf(vm, "libm.so.6", "__sqrt_finite", C64_LIBM_SQRT);
	math_elf(vm, "libm.so.6", "__sqrtf_finite", C64_LIBM_SQRTF);
	math_elf(vm, "libm.so.6", "drem", C64_LIBM_REMAINDER);
	math_elf(vm, "libm.so.6", "dremf", C64_LIBM_REMAINDERF);
	math_elf(vm, "libm.so.6", "lgamma", 0);
	math_elf(vm, "libm.so.6", "lgammaf", 0);
	math_elf(vm, "libm.so.6", "lgamma_r", C64_LIBC_LGAMMA_R);
	math_elf(vm, "libm.so.6", "__lgamma_r_finite", C64_LIBC_LGAMMA_R);
	math_elf(vm, "libmvec.so.1", "_ZGVnN2v_sin", C64_LIBMVEC_SIN);
	math_elf(vm, "libmvec.so.1", "_ZGVnN2v_sinf", C64_LIBMVEC_SINF2);
	math_elf(vm, "libmvec-2.31.so", "_ZGVnN2vv_atan2f", C64_LIBMVEC_ATAN2F2);
	math_elf(vm, "libmvec.so.1", "_ZGVnN2vv_pow", C64_LIBMVEC_POW);
	math_elf(vm, "libmvec.so.1", "_ZGVnN4v_expf", C64_LIBMVEC_EXPF);
	math_elf(vm, "libmvec.so.1", "_ZGVnN4vv_atan2f", C64_LIBMVEC_ATAN2F);
	math_elf(vm, "libmvec.so.1", "_ZGVnN2v_asinh", C64_LIBMVEC_ASINH);
	math_elf(vm, "libmvec.so.1", "_ZGVnN4v_acoshf", C64_LIBMVEC_ACOSHF);
	math_elf(vm, "libmvec.so.1", "_ZGVnN2v_atanhf", C64_LIBMVEC_ATANHF2);
	math_elf(vm, "libc.so.6", "__memcmpeq", C64_LIBC_BCMP);
	math_elf(vm, "libc.so.6", "mempcpy", C64_LIBC_MEMPCPY);
	math_elf(vm, "libc.so.6", "__mempcpy_chk", C64_LIBC_MEMPCPY_CHK);
	math_elf(vm, "libc.so.6", "__explicit_bzero_chk", C64_LIBC_EXPLICIT_BZERO_CHK);
	math_elf(vm, "libc.so.6", "__wmemcpy_chk", C64_LIBC_WMEMCPY_CHK);
	math_elf(vm, "libc.so.6", "strlcpy", C64_LIBC_STRLCPY);
	math_elf(vm, "librt.so.1", "clock_gettime", C64_LIBC_CLOCK_GETTIME);
	c64_vm_destroy(vm);
	test_libm_errno_fallback();
	test_audit_regressions();
	engine_math();
}
