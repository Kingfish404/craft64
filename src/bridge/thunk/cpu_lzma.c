#include "bridge/thunk/thunk_cpu_internal.h"
#include "bridge/thunk/cpu_stream.h"
#include <pthread.h>
#include <string.h>

/* LP64 lzma_stream. Preserve guest reserved fields, and keep the host
	allocator, internal state and reserved pointers entirely in the shadow. */
typedef struct {
	uint64_t next_in, avail_in, total_in;
	uint64_t next_out, avail_out, total_out;
	uint64_t allocator, internal, reserved_ptr[4];
	uint64_t seek_pos, reserved_int[3];
	uint32_t reserved_enum[2];
} lz_guest;

typedef struct {
	const uint8_t *next_in;
	size_t avail_in;
	uint64_t total_in;
	uint8_t *next_out;
	size_t avail_out;
	uint64_t total_out;
	const void *allocator;
	void *internal, *reserved_ptr[4];
	uint64_t seek_pos, reserved_int[3];
	uint32_t reserved_enum[2];
} lz_host;

static_assert(sizeof(lz_guest) == 136 && sizeof(lz_host) == 136);
static_assert(offsetof(lz_guest, avail_in) == 8 && offsetof(lz_host, avail_in) == 8);
static_assert(offsetof(lz_guest, total_in) == 16 && offsetof(lz_host, total_in) == 16);
static_assert(offsetof(lz_guest, next_out) == 24 && offsetof(lz_host, next_out) == 24);
static_assert(offsetof(lz_guest, avail_out) == 32 && offsetof(lz_host, avail_out) == 32);
static_assert(offsetof(lz_guest, total_out) == 40 && offsetof(lz_host, total_out) == 40);
static_assert(offsetof(lz_guest, allocator) == 48 && offsetof(lz_host, allocator) == 48);
static_assert(offsetof(lz_guest, internal) == 56 && offsetof(lz_host, internal) == 56);
static_assert(offsetof(lz_guest, seek_pos) == 96 && offsetof(lz_host, seek_pos) == 96);
static_assert(offsetof(lz_guest, reserved_enum) == 128 && offsetof(lz_host, reserved_enum) == 128);

/* lzma_options_lzma, used by the legacy .lzma encoder. */
typedef struct {
	uint32_t dict_size;
	union {
		uint64_t preset_va;
		const uint8_t *preset_dict;
	};
	uint32_t preset_dict_size, lc, lp, pb, mode, nice_len, mf, depth;
	uint32_t ext_flags, ext_size_low, ext_size_high;
	uint32_t reserved_int[5], reserved_enum[4];
	void *reserved_ptr[2];
} lz_options;

static_assert(sizeof(lz_options) == 112 && offsetof(lz_options, preset_dict) == 8);
static_assert(offsetof(lz_options, depth) == 44 && offsetof(lz_options, reserved_ptr) == 96);

enum { LZ_SHADOW_CAP = 256, LZMA_RUN = 0, LZMA_OK = 0 };
enum lz_op {
	LZ_EASY_ENCODER, LZ_ALONE_ENCODER, LZ_DECODER, LZ_ALONE_DECODER,
	LZ_CODE, LZ_END, LZ_PROGRESS, LZ_MEM_QUERY, LZ_MEMLIMIT_SET, LZ_GET_CHECK
};

typedef struct {
	uint64_t vm_id, addr;
	lz_host host;
} lz_shadow;

static pthread_mutex_t lz_lock = PTHREAD_MUTEX_INITIALIZER;
static lz_shadow lz_table[LZ_SHADOW_CAP];
static void (*lz_end)(lz_host *);

static lz_shadow *lz_find(uint64_t vm_id, uint64_t addr, bool init) {
	lz_shadow *empty = nullptr;
	for (unsigned i = 0; i < LZ_SHADOW_CAP; ++i) {
		lz_shadow *s = &lz_table[i];
		if (s->vm_id == vm_id && s->addr == addr)
			return s;
		if (init && !s->addr && !empty)
			empty = s;
	}
	return empty;
}

static void lz_release(lz_shadow *s) {
	lz_end(&s->host);
	*s = (lz_shadow){0};
}

static bool lz_init(c64_native_frame *f, void *sym, lz_shadow *s, enum lz_op op, uint64_t *rc) {
	if (!lz_end) {
		void *end = c64_thunk_host_symbol("liblzma.so", "lzma_end");
		if (!end)
			return false;
		memcpy(&lz_end, &end, sizeof(lz_end));
	}
	/* liblzma supports reinitializing the same stream, even across codecs. */
	const uint64_t *x = f->ctx->x;
	if (op == LZ_EASY_ENCODER) {
		unsigned (*fn)(lz_host *, uint32_t, unsigned);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, (uint32_t)x[1], (unsigned)x[2]);
	} else if (op == LZ_ALONE_ENCODER) {
		lz_options options;
		if (!x[1] || c64_vm_read(f->vm, x[1], &options, sizeof(options), nullptr) != C64_OK)
			return false;
		c64_stream_io dict;
		size_t size = options.preset_va ? options.preset_dict_size : 0;
		if (!c64_stream_open(f, &dict, options.preset_va, size, 0, 0, C64_STREAM_WHOLE))
			return false;
		options.preset_dict = dict.in.data;
		options.reserved_ptr[0] = options.reserved_ptr[1] = nullptr;
		unsigned (*fn)(lz_host *, const lz_options *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, &options);
		c64_stream_close(&dict);
	} else if (op == LZ_ALONE_DECODER) {
		unsigned (*fn)(lz_host *, uint64_t);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, x[1]);
	} else {
		unsigned (*fn)(lz_host *, uint64_t, uint32_t);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(&s->host, x[1], (uint32_t)x[2]);
	}
	s->vm_id = f->vm->id;
	s->addr = x[0];
	return true;
}

static bool lz_code(c64_native_frame *f, void *sym, lz_host *h, lz_guest *g, uint64_t *rc) {
	c64_stream_io io;
	if (!c64_stream_open(f, &io, g->next_in, g->avail_in, g->next_out, g->avail_out,
						C64_STREAM_CHUNKED))
		return false;
	unsigned (*fn)(lz_host *, unsigned);
	memcpy(&fn, &sym, sizeof(fn));
	unsigned action = (unsigned)f->ctx->x[1];
	bool ok;
	do {
		h->next_in = io.in.data;
		h->avail_in = io.in.size;
		h->next_out = io.out.data;
		h->avail_out = io.out.size;
		/* Once flushing starts, liblzma requires the same action and all
			remaining input to be supplied on every subsequent call. */
		*rc = fn(h, io.in.size < io.in.left ? LZMA_RUN : action);
		ok = c64_stream_advance(f, &io, io.in.size - h->avail_in, io.out.size - h->avail_out);
	} while (ok && *rc == LZMA_OK && io.more);
	g->next_in = io.in.addr;
	g->avail_in = io.in.left;
	g->next_out = io.out.addr;
	g->avail_out = io.out.left;
	h->next_in = h->next_out = nullptr;
	c64_stream_close(&io);
	return ok;
}

static bool lz_query(c64_native_frame *f, void *sym, lz_host *h, enum lz_op op, uint64_t *rc) {
	const uint64_t *x = f->ctx->x;
	if (op == LZ_PROGRESS) {
		uint64_t in, out;
		if (!c64_stream_writable(f, x[1], sizeof(in)) || !c64_stream_writable(f, x[2], sizeof(out)))
			return false;
		void (*fn)(lz_host *, uint64_t *, uint64_t *);
		memcpy(&fn, &sym, sizeof(fn));
		fn(h, &in, &out);
		return c64_stream_store(f, x[1], &in, sizeof(in)) && c64_stream_store(f, x[2], &out, sizeof(out));
	}
	if (op == LZ_MEM_QUERY) {
		uint64_t (*fn)(const lz_host *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(h);
	} else if (op == LZ_MEMLIMIT_SET) {
		unsigned (*fn)(lz_host *, uint64_t);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(h, x[1]);
	} else {
		unsigned (*fn)(const lz_host *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(h);
	}
	return true;
}

static uint64_t lz_call(c64_native_frame *f, void *sym, enum lz_op op) {
	uint64_t addr = f->ctx->x[0], rc = 0;
	bool init = op <= LZ_ALONE_DECODER;
	bool ok = false;
	lz_guest g;
	pthread_mutex_lock(&lz_lock);
	if (!addr || c64_vm_read(f->vm, addr, &g, sizeof(g), nullptr) != C64_OK ||
		g.allocator || g.internal)
		goto done;
	lz_shadow *s = lz_find(f->vm->id, addr, init);
	if (!s)
		goto done;
	if (op == LZ_END) {
		lz_release(s);
		ok = true;
		goto done;
	}
	/* These counters may be changed by the application between calls. */
	s->host.total_in = g.total_in;
	s->host.total_out = g.total_out;
	if (!init && op != LZ_CODE) {
		ok = lz_query(f, sym, &s->host, op, &rc);
		goto done;
	}
	if (!c64_stream_writable(f, addr, sizeof(g)))
		goto done;
	if (init) {
		if (!lz_init(f, sym, s, op, &rc))
			goto done;
	} else if (!lz_code(f, sym, &s->host, &g, &rc))
		goto done;
	g.total_in = s->host.total_in;
	g.total_out = s->host.total_out;
	g.seek_pos = s->host.seek_pos;
	g.internal = 0;
	ok = c64_stream_store(f, addr, &g, sizeof(g));
	if (init && (!ok || rc != LZMA_OK))
		lz_release(s);
done:
	pthread_mutex_unlock(&lz_lock);
	if (ok)
		f->ctx->x[0] = rc;
	return ok;
}

uint64_t c64_thunk_lzma_easy_encoder(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_EASY_ENCODER);
}

uint64_t c64_thunk_lzma_alone_encoder(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_ALONE_ENCODER);
}

uint64_t c64_thunk_lzma_decoder(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_DECODER);
}

uint64_t c64_thunk_lzma_alone_decoder(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_ALONE_DECODER);
}

uint64_t c64_thunk_lzma_code(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_CODE);
}

uint64_t c64_thunk_lzma_end(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_END);
}

uint64_t c64_thunk_lzma_progress(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_PROGRESS);
}

uint64_t c64_thunk_lzma_mem_query(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_MEM_QUERY);
}

uint64_t c64_thunk_lzma_memlimit_set(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_MEMLIMIT_SET);
}

uint64_t c64_thunk_lzma_get_check(c64_native_frame *f, void *host_sym) {
	return lz_call(f, host_sym, LZ_GET_CHECK);
}

void c64_lzma_stream_cleanup(c64_vm *vm) {
	if (!vm)
		return;
	pthread_mutex_lock(&lz_lock);
	for (unsigned i = 0; i < LZ_SHADOW_CAP; ++i)
		if (lz_table[i].addr && lz_table[i].vm_id == vm->id)
			lz_release(&lz_table[i]);
	pthread_mutex_unlock(&lz_lock);
}
