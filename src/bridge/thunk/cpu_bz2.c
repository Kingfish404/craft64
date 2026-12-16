#include "bridge/thunk/thunk_cpu_internal.h"
#include "bridge/thunk/cpu_stream.h"
#include <pthread.h>
#include <string.h>

/* bz_stream on LP64. Only the host copy gets libbz2's allocator callbacks. */
typedef struct {
	uint64_t next_in;
	uint32_t avail_in, total_in_lo32, total_in_hi32;
	uint64_t next_out;
	uint32_t avail_out, total_out_lo32, total_out_hi32;
	uint64_t state, bzalloc, bzfree, opaque;
} bz_guest;

typedef struct {
	char *next_in;
	unsigned avail_in, total_in_lo32, total_in_hi32;
	char *next_out;
	unsigned avail_out, total_out_lo32, total_out_hi32;
	void *state;
	void *(*bzalloc)(void *, int, int);
	void (*bzfree)(void *, void *);
	void *opaque;
} bz_host;

static_assert(sizeof(bz_guest) == 80 && sizeof(bz_host) == 80);
static_assert(offsetof(bz_guest, avail_in) == 8 && offsetof(bz_host, avail_in) == 8);
static_assert(offsetof(bz_guest, total_in_lo32) == 12 && offsetof(bz_host, total_in_lo32) == 12);
static_assert(offsetof(bz_guest, total_in_hi32) == 16 && offsetof(bz_host, total_in_hi32) == 16);
static_assert(offsetof(bz_guest, next_out) == 24 && offsetof(bz_host, next_out) == 24);
static_assert(offsetof(bz_guest, avail_out) == 32 && offsetof(bz_host, avail_out) == 32);
static_assert(offsetof(bz_guest, total_out_lo32) == 36 && offsetof(bz_host, total_out_lo32) == 36);
static_assert(offsetof(bz_guest, total_out_hi32) == 40 && offsetof(bz_host, total_out_hi32) == 40);
static_assert(offsetof(bz_guest, state) == 48 && offsetof(bz_host, state) == 48);
static_assert(offsetof(bz_guest, bzalloc) == 56 && offsetof(bz_host, bzalloc) == 56);
static_assert(offsetof(bz_guest, bzfree) == 64 && offsetof(bz_host, bzfree) == 64);
static_assert(offsetof(bz_guest, opaque) == 72 && offsetof(bz_host, opaque) == 72);

enum { BZ_RUN, BZ_FLUSH, BZ_FINISH };
enum { BZ_OK, BZ_RUN_OK, BZ_FLUSH_OK, BZ_FINISH_OK };
enum { BZ_SHADOW_CAP = 256 };

typedef struct {
	uint64_t vm_id, addr;
	bool compress;
	int (*end)(bz_host *);
	bz_host host;
} bz_shadow;

/* libbz2 keeps a back-pointer to the host stream, so slots must never move. */
static pthread_mutex_t bz_lock = PTHREAD_MUTEX_INITIALIZER;
static bz_shadow bz_table[BZ_SHADOW_CAP];

static bz_shadow *bz_find(uint64_t vm_id, uint64_t addr, bool init) {
	bz_shadow *empty = nullptr;
	for (unsigned i = 0; i < BZ_SHADOW_CAP; ++i) {
		bz_shadow *s = &bz_table[i];
		if (s->vm_id == vm_id && s->addr == addr)
			return s;
		if (init && !s->addr && !empty)
			empty = s;
	}
	return empty;
}

static void bz_release(bz_shadow *s) {
	if (s->end)
		s->end(&s->host);
	*s = (bz_shadow){0};
}

static bool bz_init(c64_native_frame *f, void *sym, bz_shadow *s, bool compress, int *rc) {
	void *end = c64_thunk_host_symbol("libbz2.so",
									compress ? "BZ2_bzCompressEnd" : "BZ2_bzDecompressEnd");
	if (!end)
		return false;
	bz_release(s);
	const uint64_t *x = f->ctx->x;
	if (compress) {
		int (*fn)(bz_host *, int, int, int);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, (int)x[1], (int)x[2], (int)x[3]);
	} else {
		int (*fn)(bz_host *, int, int);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, (int)x[1], (int)x[2]);
	}
	if (*rc == BZ_OK) {
		s->vm_id = f->vm->id;
		s->addr = x[0];
		s->compress = compress;
		memcpy(&s->end, &end, sizeof(s->end));
	}
	return true;
}

static bool bz_step(c64_native_frame *f, void *sym, bz_shadow *s, bz_guest *g, int *rc) {
	c64_stream_io io;
	if (!c64_stream_open(f, &io, g->next_in, g->avail_in, g->next_out, g->avail_out,
						C64_STREAM_CHUNKED))
		return false;
	bz_host *h = &s->host;
	h->total_in_lo32 = g->total_in_lo32;
	h->total_in_hi32 = g->total_in_hi32;
	h->total_out_lo32 = g->total_out_lo32;
	h->total_out_hi32 = g->total_out_hi32;
	int action = (int)f->ctx->x[1];
	bool ok;
	do {
		h->next_in = (char *)io.in.data;
		h->avail_in = (unsigned)io.in.size;
		h->next_out = (char *)io.out.data;
		h->avail_out = (unsigned)io.out.size;
		if (s->compress) {
			int (*fn)(bz_host *, int);
			memcpy(&fn, &sym, sizeof(fn));
			/* libbz2 fixes avail_in at the first flush/finish call. */
			bool defer = io.in.size < io.in.left && (action == BZ_FLUSH || action == BZ_FINISH);
			*rc = fn(h, defer ? BZ_RUN : action);
			if (defer && *rc == BZ_RUN_OK)
				*rc = action == BZ_FINISH ? BZ_FINISH_OK : BZ_FLUSH_OK;
		} else {
			int (*fn)(bz_host *);
			memcpy(&fn, &sym, sizeof(fn));
			*rc = fn(h);
		}
		ok = c64_stream_advance(f, &io, io.in.size - h->avail_in, io.out.size - h->avail_out);
	} while (ok && io.more && (*rc == BZ_OK || *rc == BZ_FLUSH_OK || *rc == BZ_FINISH_OK ||
								(*rc == BZ_RUN_OK && io.in.left)));
	g->next_in = io.in.addr;
	g->avail_in = (uint32_t)io.in.left;
	g->next_out = io.out.addr;
	g->avail_out = (uint32_t)io.out.left;
	h->next_in = h->next_out = nullptr;
	c64_stream_close(&io);
	return ok;
}

enum bz_op { BZ_INIT, BZ_STEP, BZ_END };

static uint64_t bz_call(c64_native_frame *f, void *sym, bool compress, enum bz_op op) {
	uint64_t addr = f->ctx->x[0];
	bz_guest g;
	int rc = 0;
	bool ok = false;
	pthread_mutex_lock(&bz_lock);
	if (!addr || c64_vm_read(f->vm, addr, &g, sizeof(g), nullptr) != C64_OK ||
		g.bzalloc || g.bzfree || !c64_stream_writable(f, addr, sizeof(g)))
		goto done;
	bz_shadow *s = bz_find(f->vm->id, addr, op == BZ_INIT);
	if (!s || (op != BZ_INIT && (s->compress != compress || g.state)))
		goto done;
	if (op == BZ_INIT) {
		ok = bz_init(f, sym, s, compress, &rc);
		if (!ok || rc != BZ_OK)
			goto done;
	} else if (op == BZ_STEP) {
		if (!bz_step(f, sym, s, &g, &rc))
			goto done;
	} else {
		int (*fn)(bz_host *);
		memcpy(&fn, &sym, sizeof(fn));
		rc = fn(&s->host);
	}
	g.total_in_lo32 = s->host.total_in_lo32;
	g.total_in_hi32 = s->host.total_in_hi32;
	g.total_out_lo32 = s->host.total_out_lo32;
	g.total_out_hi32 = s->host.total_out_hi32;
	g.state = 0;
	ok = c64_stream_store(f, addr, &g, sizeof(g));
	if (op == BZ_END && rc == BZ_OK)
		*s = (bz_shadow){0};
	else if (!ok && op == BZ_INIT)
		bz_release(s);
done:
	pthread_mutex_unlock(&bz_lock);
	if (ok)
		f->ctx->x[0] = (uint64_t)(int64_t)rc;
	return ok;
}

uint64_t c64_thunk_bz2_compress_init(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, true, BZ_INIT);
}

uint64_t c64_thunk_bz2_compress(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, true, BZ_STEP);
}

uint64_t c64_thunk_bz2_compress_end(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, true, BZ_END);
}

uint64_t c64_thunk_bz2_decompress_init(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, false, BZ_INIT);
}

uint64_t c64_thunk_bz2_decompress(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, false, BZ_STEP);
}

uint64_t c64_thunk_bz2_decompress_end(c64_native_frame *f, void *host_sym) {
	return bz_call(f, host_sym, false, BZ_END);
}

void c64_bz2_stream_cleanup(c64_vm *vm) {
	if (!vm)
		return;
	pthread_mutex_lock(&bz_lock);
	for (unsigned i = 0; i < BZ_SHADOW_CAP; ++i)
		if (bz_table[i].vm_id == vm->id)
			bz_release(&bz_table[i]);
	pthread_mutex_unlock(&bz_lock);
}
