#include "bridge/thunk/thunk_cpu_internal.h"
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum {
	FFT_DESTROY_INPUT = 1u,
	FFT_UNALIGNED = 1u << 1,
	FFT_PRESERVE_INPUT = 1u << 4,
	FFT_ESTIMATE = 1u << 6,
	FFT_WISDOM_ONLY = 1u << 21,
	FFT_MAX_RANK = 32,
	FFT_MANY = -1,
	FFT_GENERIC = 0
};

typedef enum { DFT, R2C, C2R, R2R, ANY } fft_kind;

typedef struct {
	uint64_t addr;
	size_t before, bytes;
	uintptr_t original;
} fft_buffer;

typedef struct {
	int stride, dist;
	int embed[FFT_MAX_RANK];
	bool embedded;
} fft_layout;

typedef struct {
	int rank, n[FFT_MAX_RANK], kinds[FFT_MAX_RANK];
	int sign, count;
	unsigned flags;
	fft_layout in, out;
} fft_shape;

typedef struct fft_plan {
	struct fft_plan *next;
	uint64_t vm_id, handle;
	void *native;
	fft_buffer in, out;
	fft_kind kind;
	bool single, write_input, unaligned;
} fft_plan;

/* Planning and destruction affect process-global FFTW state. Hold a shared
	lock for the entire execution so destruction waits for outstanding calls. */
static pthread_rwlock_t plan_lock = PTHREAD_RWLOCK_INITIALIZER;
static fft_plan *plans;
static uint64_t next_handle = UINT64_C(0xff64000000000001);

static const char *const double_names[] = {"libfftw3.so.3", "libfftw3.so", nullptr};
static const char *const float_names[] = {"libfftw3f.so.3", "libfftw3f.so", nullptr};

typedef struct {
	void (*destroy)(void *);
	void *execute[4];
} fft_api;
static fft_api apis[2];

static bool load_api(bool single) {
	fft_api *api = &apis[single];
	if (api->destroy)
		return true;
	void *h = c64_host_thunk_cpu_handle(single ? float_names[0] : double_names[0]);
	if (!h)
		return false;
	void *destroy = c64_dlsym(h, single ? "fftwf_destroy_plan" : "fftw_destroy_plan");
	if (!destroy)
		return false;
	memcpy(&api->destroy, &destroy, sizeof(destroy));
#define LOAD_EXEC(name) c64_dlsym(h, single ? "fftwf_execute_" name : "fftw_execute_" name)
	api->execute[DFT] = LOAD_EXEC("dft");
	api->execute[R2C] = LOAD_EXEC("dft_r2c");
	api->execute[C2R] = LOAD_EXEC("dft_c2r");
	api->execute[R2R] = LOAD_EXEC("r2r");
#undef LOAD_EXEC
	return true;
}

static bool int_array(c64_native_frame *f, uint64_t addr, int *dst, int rank) {
	size_t bytes = (size_t)rank * sizeof(int);
	const void *src = c64_thunk_g2h(f, addr, bytes, false);
	if (!src)
		return false;
	memcpy(dst, src, bytes);
	return true;
}

/* Compute the highest element index, including physical padding between rows.
	Signed strides and batch distances may place the first element inside the span. */
static bool buffer_size(fft_buffer *buf, const fft_layout *layout, const fft_shape *shape,
						size_t width, bool half, bool padded) {
	size_t last = 0;
	for (int i = 0; i < shape->rank; ++i) {
		int n = shape->n[i];
		if (n < 1)
			return false;
		if (i == shape->rank - 1) {
			if (half)
				n = n / 2 + 1;
			if (padded) {
				if (n / 2 + 1 > INT_MAX / 2)
					return false;
				n = 2 * (n / 2 + 1);
			}
		}
		int physical = layout->embedded ? layout->embed[i] : n;
		if (physical < n || __builtin_mul_overflow(last, (size_t)physical, &last) ||
			__builtin_add_overflow(last, (size_t)(n - 1), &last))
			return false;
	}
	int64_t stride = layout->stride, dist = layout->dist;
	size_t steps, batches = (size_t)(shape->count - 1) * (size_t)(dist < 0 ? -dist : dist);
	if (!stride || __builtin_mul_overflow(last, (size_t)(stride < 0 ? -stride : stride), &steps))
		return false;
	size_t count;
	if (__builtin_add_overflow(steps, batches, &count) || count >= PTRDIFF_MAX / width)
		return false;
	buf->before = ((stride < 0 ? steps : 0) + (dist < 0 ? batches : 0)) * width;
	buf->bytes = (count + 1) * width;
	return true;
}

static void *translate(c64_native_frame *f, const fft_buffer *buf, uint64_t addr, bool write) {
	if (addr <= buf->before)
		return nullptr;
	uint64_t start = addr - buf->before;
	uint8_t *p = c64_thunk_g2h(f, start, buf->bytes, write);
	if (!p || (write && !c64_thunk_g2h(f, start, buf->bytes, false)))
		return nullptr;
	return p + buf->before;
}

static bool read_shape(c64_native_frame *f, fft_plan *plan, fft_shape *s, int form) {
	fft_kind kind = plan->kind;
	uint64_t raw[13];
	unsigned argc = form == FFT_MANY ? 12u : (form == FFT_GENERIC ? 2u : (unsigned)form) + 3u;
	if (kind == DFT)
		++argc;
	else if (kind == R2R)
		argc += form == FFT_GENERIC ? 1u : (unsigned)form;
	memcpy(raw, f->ctx->x, 8 * sizeof(uint64_t));
	if (argc > 8) {
		size_t bytes = (argc - 8u) * sizeof(uint64_t);
		const void *stack = c64_thunk_g2h(f, f->ctx->sp, bytes, false);
		if (!stack)
			return false;
		memcpy(raw + 8, stack, bytes);
	}
	s->rank = form > 0 ? form : (int32_t)raw[0];
	if (s->rank < 1 || s->rank > FFT_MAX_RANK)
		return false;
	unsigned i = 0;
	if (form > 0) {
		for (; i < (unsigned)form; ++i)
			s->n[i] = (int32_t)raw[i];
	} else {
		if (!int_array(f, raw[1], s->n, s->rank))
			return false;
		i = 2;
	}
	s->count = form == FFT_MANY ? (int32_t)raw[i++] : 1;
	if (s->count < 1)
		return false;
	for (unsigned j = 0; j < 2; ++j) {
		fft_layout *layout = j ? &s->out : &s->in;
		fft_buffer *buf = j ? &plan->out : &plan->in;
		buf->addr = raw[i++];
		layout->stride = 1;
		if (form == FFT_MANY) {
			uint64_t embed = raw[i++];
			layout->embedded = embed != 0;
			if (embed && !int_array(f, embed, layout->embed, s->rank))
				return false;
			layout->stride = (int32_t)raw[i++];
			layout->dist = (int32_t)raw[i++];
		}
	}
	if (kind == DFT) {
		s->sign = (int32_t)raw[i++];
		if (s->sign != 1 && s->sign != -1)
			return false;
	} else if (kind == R2R) {
		if (form == FFT_GENERIC) {
			if (!int_array(f, raw[i++], s->kinds, s->rank))
				return false;
		} else {
			for (int j = 0; j < s->rank; ++j)
				s->kinds[j] = (int32_t)raw[i++];
		}
		for (int j = 0; j < s->rank; ++j) {
			if (s->kinds[j] < 0 || s->kinds[j] > 10 || (s->kinds[j] == 3 && s->n[j] == 1))
				return false;
			if (s->kinds[j] == 1) /* HC2R */
				plan->write_input = true;
		}
	}
	s->flags = (unsigned)raw[i];
	bool inplace = plan->in.addr == plan->out.addr;
	plan->write_input = inplace || (s->flags & FFT_DESTROY_INPUT) ||
						((kind == C2R || plan->write_input) && !(s->flags & FFT_PRESERVE_INPUT));
	size_t width = plan->single ? sizeof(float) : sizeof(double);
	size_t iw = kind == DFT || kind == C2R ? 2 * width : width;
	size_t ow = kind == DFT || kind == R2C ? 2 * width : width;
	return buffer_size(&plan->in, &s->in, s, iw, kind == C2R, inplace && kind == R2C) &&
			buffer_size(&plan->out, &s->out, s, ow, kind == R2C, inplace && kind == C2R);
}

/* FFTW's opaque plan is passed as one pointer. Its interleaved complex arrays
	are pairs of the corresponding real type. No guest pointers cross this ABI. */
#define PLAN_TYPED(type, params, values) do { \
	typedef type real; \
	void *(*fn) params; \
	memcpy(&fn, &sym, sizeof(fn)); \
	return fn values; \
} while (0)
#define PLAN(params, values) do { \
	if (plan->single) \
		PLAN_TYPED(float, params, values); \
	else \
		PLAN_TYPED(double, params, values); \
} while (0)

static void *invoke_planner(void *sym, const fft_plan *plan, const fft_shape *s,
							int form, void *in, void *out) {
	const int *n = s->n, *k = s->kinds;
	unsigned flags = s->flags;
	int rank = s->rank, sign = s->sign;
	const int *ie = s->in.embedded ? s->in.embed : nullptr;
	const int *oe = s->out.embedded ? s->out.embed : nullptr;
	if (plan->kind == DFT) {
		switch (form) {
		case FFT_MANY:
			PLAN((int, const int *, int, real (*)[2], const int *, int, int, real (*)[2],
					const int *, int, int, int, unsigned),
				(rank, n, s->count, in, ie, s->in.stride, s->in.dist, out, oe, s->out.stride,
					s->out.dist, sign, flags));
		case FFT_GENERIC:
			PLAN((int, const int *, real (*)[2], real (*)[2], int, unsigned), (rank, n, in, out, sign, flags));
		case 1:
			PLAN((int, real (*)[2], real (*)[2], int, unsigned), (n[0], in, out, sign, flags));
		case 2:
			PLAN((int, int, real (*)[2], real (*)[2], int, unsigned), (n[0], n[1], in, out, sign, flags));
		case 3:
			PLAN((int, int, int, real (*)[2], real (*)[2], int, unsigned),
				(n[0], n[1], n[2], in, out, sign, flags));
		}
	} else if (plan->kind == R2R) {
		switch (form) {
		case FFT_GENERIC:
			PLAN((int, const int *, real *, real *, const int *, unsigned), (rank, n, in, out, k, flags));
		case 1:
			PLAN((int, real *, real *, int, unsigned), (n[0], in, out, k[0], flags));
		case 2:
			PLAN((int, int, real *, real *, int, int, unsigned), (n[0], n[1], in, out, k[0], k[1], flags));
		case 3:
			PLAN((int, int, int, real *, real *, int, int, int, unsigned),
				(n[0], n[1], n[2], in, out, k[0], k[1], k[2], flags));
		}
	} else if (plan->kind == R2C) {
		switch (form) {
		case FFT_MANY:
			PLAN((int, const int *, int, real *, const int *, int, int, real (*)[2],
					const int *, int, int, unsigned),
				(rank, n, s->count, in, ie, s->in.stride, s->in.dist, out, oe, s->out.stride, s->out.dist, flags));
		case FFT_GENERIC:
			PLAN((int, const int *, real *, real (*)[2], unsigned), (rank, n, in, out, flags));
		case 1:
			PLAN((int, real *, real (*)[2], unsigned), (n[0], in, out, flags));
		case 2:
			PLAN((int, int, real *, real (*)[2], unsigned), (n[0], n[1], in, out, flags));
		case 3:
			PLAN((int, int, int, real *, real (*)[2], unsigned), (n[0], n[1], n[2], in, out, flags));
		}
	} else {
		switch (form) {
		case FFT_MANY:
			PLAN((int, const int *, int, real (*)[2], const int *, int, int, real *,
					const int *, int, int, unsigned),
				(rank, n, s->count, in, ie, s->in.stride, s->in.dist, out, oe, s->out.stride, s->out.dist, flags));
		case FFT_GENERIC:
			PLAN((int, const int *, real (*)[2], real *, unsigned), (rank, n, in, out, flags));
		case 1:
			PLAN((int, real (*)[2], real *, unsigned), (n[0], in, out, flags));
		case 2:
			PLAN((int, int, real (*)[2], real *, unsigned), (n[0], n[1], in, out, flags));
		case 3:
			PLAN((int, int, int, real (*)[2], real *, unsigned), (n[0], n[1], n[2], in, out, flags));
		}
	}
	return nullptr;
}

static uint64_t make_plan(c64_native_frame *f, void *sym, bool single, fft_kind kind, int form) {
	fft_shape shape = {0};
	fft_plan meta = {.vm_id = f->vm->id, .single = single, .kind = kind};
	if (!read_shape(f, &meta, &shape, form))
		return 0;
	/* PRESERVE_INPUT controls execution. A measuring planner may still write
		the input even when asked to preserve it during execution. */
	bool measure = !(shape.flags & (FFT_ESTIMATE | FFT_WISDOM_ONLY));
	bool preserve = measure && (shape.flags & FFT_PRESERVE_INPUT) && !meta.write_input;
	void *out = translate(f, &meta.out, meta.out.addr, true);
	void *in = translate(f, &meta.in, meta.in.addr, measure && !preserve);
	if (!in || !out)
		return 0;
	meta.in.original = (uintptr_t)in;
	meta.out.original = (uintptr_t)out;
	if ((meta.in.original | meta.out.original) & 31u)
		shape.flags |= FFT_UNALIGNED;
	meta.unaligned = (shape.flags & FFT_UNALIGNED) != 0;
	fft_plan *plan = malloc(sizeof(*plan));
	if (!plan)
		return 0;
	/* Measure on scratch space with the same alignment when the caller asks
		to preserve input. Use new-array execution with the real input later. */
	uint8_t *scratch = nullptr;
	if (preserve) {
		scratch = calloc(1, meta.in.bytes + 63u);
		if (!scratch) {
			free(plan);
			return 0;
		}
		uint8_t *base = scratch + meta.in.before;
		in = base + ((meta.in.original - (uintptr_t)base) & 63u);
		meta.in.original = 0;
	}
	pthread_rwlock_wrlock(&plan_lock);
	if (!next_handle || !load_api(single) || (preserve && !apis[single].execute[kind])) {
		pthread_rwlock_unlock(&plan_lock);
		free(scratch);
		free(plan);
		return 0;
	}
	meta.native = invoke_planner(sym, &meta, &shape, form, in, out);
	free(scratch);
	if (meta.native) {
		meta.handle = next_handle++;
		meta.next = plans;
		*plan = meta;
		plans = plan;
	} else {
		free(plan);
	}
	pthread_rwlock_unlock(&plan_lock);
	if (measure)
		c64_reservation_clear(f->reservation);
	f->ctx->x[0] = meta.handle;
	return 1;
}

static fft_plan **find_plan(c64_native_frame *f, bool single) {
	fft_plan **link = &plans;
	while (*link) {
		const fft_plan *p = *link;
		if (p->vm_id == f->vm->id && p->single == single && p->handle == f->ctx->x[0])
			break;
		link = &(*link)->next;
	}
	return link;
}

static void execute_arrays(const fft_plan *plan, void *sym, void *in, void *out) {
#define RUN_TYPED(type, input, output) do { \
	typedef type real; \
	void (*fn)(void *, input, output); \
	memcpy(&fn, &sym, sizeof(fn)); \
	fn(plan->native, in, out); \
} while (0)
#define RUN(input, output) do { \
	if (plan->single) \
		RUN_TYPED(float, input, output); \
	else \
		RUN_TYPED(double, input, output); \
} while (0)
	switch (plan->kind) {
	case DFT: RUN(real (*)[2], real (*)[2]); break;
	case R2C: RUN(real *, real (*)[2]); break;
	case C2R: RUN(real (*)[2], real *); break;
	case R2R: RUN(real *, real *); break;
	case ANY: break;
	}
#undef RUN
#undef RUN_TYPED
}

static bool execute(c64_native_frame *f, const fft_plan *plan, void *sym, fft_kind kind) {
	if (kind != ANY && kind != plan->kind)
		return false;
	uint64_t gi = kind == ANY ? plan->in.addr : f->ctx->x[1];
	uint64_t go = kind == ANY ? plan->out.addr : f->ctx->x[2];
	if ((gi == go) != (plan->in.addr == plan->out.addr))
		return false;
	void *out = translate(f, &plan->out, go, true);
	void *in = translate(f, &plan->in, gi, plan->write_input);
	if (!in || !out || (!plan->unaligned && (((uintptr_t)in | (uintptr_t)out) & 31u)))
		return false;
	/* Remapping a guest array can change its backing. Never let fftw_execute
		use the old addresses after retranslation. */
	if (kind == ANY && ((uintptr_t)in != plan->in.original || (uintptr_t)out != plan->out.original)) {
		kind = plan->kind;
		sym = apis[plan->single].execute[kind];
		if (!sym)
			return false;
	}
	if (kind == ANY) {
		void (*fn)(void *);
		memcpy(&fn, &sym, sizeof(fn));
		fn(plan->native);
	} else {
		execute_arrays(plan, sym, in, out);
	}
	c64_reservation_clear(f->reservation);
	return true;
}

static bool flops(c64_native_frame *f, const fft_plan *plan, void *sym) {
	double values[3];
	void *dst[3];
	for (unsigned i = 0; i < 3; ++i) {
		dst[i] = c64_thunk_g2h(f, f->ctx->x[i + 1], sizeof(double), true);
		if (!dst[i])
			return false;
	}
	void (*fn)(void *, double *, double *, double *);
	memcpy(&fn, &sym, sizeof(fn));
	fn(plan->native, &values[0], &values[1], &values[2]);
	for (unsigned i = 0; i < 3; ++i)
		memcpy(dst[i], &values[i], sizeof(double));
	c64_reservation_clear(f->reservation);
	return true;
}

static void remove_plan(fft_plan **link) {
	fft_plan *p = *link;
	*link = p->next;
	apis[p->single].destroy(p->native);
	free(p);
}

static void cleanup(uint64_t vm_id, bool single, void *sym) {
	bool others = false;
	fft_plan **link = &plans;
	while (*link) {
		fft_plan *p = *link;
		if (p->single == single && p->vm_id == vm_id) {
			remove_plan(link);
		} else {
			if (p->single == single)
				others = true;
			link = &p->next;
		}
	}
	/* FFTW cleanup invalidates every plan of this precision in the process. */
	if (sym && !others) {
		void (*fn)(void);
		memcpy(&fn, &sym, sizeof(fn));
		fn();
	}
}

void c64_fftw_plan_cleanup(c64_vm *vm) {
	pthread_rwlock_wrlock(&plan_lock);
	cleanup(vm->id, false, nullptr);
	cleanup(vm->id, true, nullptr);
	pthread_rwlock_unlock(&plan_lock);
}

typedef enum { CREATE, EXECUTE, DESTROY, CLEANUP, FLOPS, COST } fft_op;

static uint64_t dispatch(c64_native_frame *f, void *sym, bool single, fft_op op, fft_kind kind, int form) {
	if (op == CREATE)
		return make_plan(f, sym, single, kind, form);
	if (op == EXECUTE)
		pthread_rwlock_rdlock(&plan_lock);
	else
		pthread_rwlock_wrlock(&plan_lock);
	bool ok = false;
	if (op == CLEANUP) {
		cleanup(f->vm->id, single, sym);
		ok = true;
	} else {
		fft_plan **link = find_plan(f, single);
		const fft_plan *p = *link;
		if (p) {
			switch (op) {
			case DESTROY:
				remove_plan(link);
				ok = true;
				break;
			case EXECUTE:
				ok = execute(f, p, sym, kind);
				break;
			case FLOPS:
				ok = flops(f, p, sym);
				break;
			case COST: {
				double (*fn)(void *);
				memcpy(&fn, &sym, sizeof(fn));
				double cost = fn(p->native);
				f->ctx->v[0] = (c64_vector128){0};
				memcpy(&f->ctx->v[0], &cost, sizeof(cost));
				ok = true;
				break;
			}
			default: break;
			}
		}
	}
	pthread_rwlock_unlock(&plan_lock);
	return ok;
}

#define BASIC(X, suffix, kind) \
	X(plan_##suffix##_1d, CREATE, kind, 1) \
	X(plan_##suffix##_2d, CREATE, kind, 2) \
	X(plan_##suffix##_3d, CREATE, kind, 3) \
	X(plan_##suffix, CREATE, kind, FFT_GENERIC) \
	X(execute_##suffix, EXECUTE, kind, 0)
#define FFT_OPS(X) \
	BASIC(X, dft, DFT) \
	BASIC(X, dft_r2c, R2C) \
	BASIC(X, dft_c2r, C2R) \
	BASIC(X, r2r, R2R) \
	X(plan_many_dft, CREATE, DFT, FFT_MANY) \
	X(plan_many_dft_r2c, CREATE, R2C, FFT_MANY) \
	X(plan_many_dft_c2r, CREATE, C2R, FFT_MANY) \
	X(execute, EXECUTE, ANY, 0) \
	X(destroy_plan, DESTROY, ANY, 0) \
	X(cleanup, CLEANUP, ANY, 0) \
	X(flops, FLOPS, ANY, 0) \
	X(cost, COST, ANY, 0)

#define WRAP(name, op, kind, form) \
	static uint64_t wrap_fftw_##name(c64_native_frame *f, void *sym) { \
		return dispatch(f, sym, false, op, kind, form); \
	} \
	static uint64_t wrap_fftwf_##name(c64_native_frame *f, void *sym) { \
		return dispatch(f, sym, true, op, kind, form); \
	}
FFT_OPS(WRAP)

#define DOUBLE_SYM(name, op, kind, form) {"fftw_" #name, nullptr, wrap_fftw_##name, 0},
#define FLOAT_SYM(name, op, kind, form) {"fftwf_" #name, nullptr, wrap_fftwf_##name, 0},
static const c64_host_sym_desc double_syms[] = {FFT_OPS(DOUBLE_SYM)};
static const c64_host_sym_desc float_syms[] = {FFT_OPS(FLOAT_SYM)};

const c64_host_lib_desc c64_fftw_libs[] = {
	{"libfftw3.so", double_names, double_syms, sizeof(double_syms) / sizeof(*double_syms)},
	{"libfftw3f.so", float_names, float_syms, sizeof(float_syms) / sizeof(*float_syms)},
};
