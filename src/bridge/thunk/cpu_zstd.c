#include "bridge/thunk/thunk_cpu_internal.h"
#include "bridge/thunk/cpu_stream.h"
#include <pthread.h>
#include <string.h>

typedef struct {
	uint64_t addr, size, pos;
} zstd_buffer;

typedef struct {
	const void *src;
	size_t size, pos;
} zstd_input;

typedef struct {
	void *dst;
	size_t size, pos;
} zstd_output;

static_assert(sizeof(zstd_buffer) == 24 && offsetof(zstd_buffer, pos) == 16);
static_assert(sizeof(zstd_input) == 24 && offsetof(zstd_input, pos) == 16);
static_assert(sizeof(zstd_output) == 24 && offsetof(zstd_output, pos) == 16);

enum { ZSTD_SHADOW_CAP = 256 };
enum { ZSTD_CONTINUE, ZSTD_FLUSH, ZSTD_END };
enum zstd_op {
	ZSTD_FREE, ZSTD_SIZEOF, ZSTD_INIT_C, ZSTD_INIT_D, ZSTD_RESET, ZSTD_PLEDGE,
	ZSTD_SET, ZSTD_GET, ZSTD_DICT, ZSTD_ONESHOT, ZSTD_COMPRESS2, ZSTD_STREAM, ZSTD_STREAM2,
	ZSTD_DRAIN
};

typedef struct {
	uint64_t vm_id, token;
	void *ctx;
	size_t (*destroy)(void *);
	bool compress;
} zstd_shadow;

static pthread_mutex_t zstd_lock = PTHREAD_MUTEX_INITIALIZER;
static zstd_shadow zstd_table[ZSTD_SHADOW_CAP];
static uint64_t zstd_generation;
static unsigned (*zstd_is_error)(size_t);

static uint64_t zstd_create(c64_native_frame *f, void *sym, bool compress) {
	pthread_mutex_lock(&zstd_lock);
	unsigned i = 0;
	while (i < ZSTD_SHADOW_CAP && zstd_table[i].ctx)
		++i;
	if (i == ZSTD_SHADOW_CAP)
		goto fallback;
	if (!zstd_is_error) {
		void *check = c64_thunk_host_symbol("libzstd.so", "ZSTD_isError");
		if (!check)
			goto fallback;
		memcpy(&zstd_is_error, &check, sizeof(zstd_is_error));
	}
	void *destroy = c64_thunk_host_symbol("libzstd.so", compress ? "ZSTD_freeCCtx" : "ZSTD_freeDCtx");
	if (!destroy)
		goto fallback;
	void *(*fn)(void);
	memcpy(&fn, &sym, sizeof(fn));
	void *ctx = fn();
	uint64_t token = 0;
	if (ctx) {
		/* Tagged outside the guest VA space. The low byte indexes the table,
			and a fresh generation invalidates all previous users of the slot. */
		token = UINT64_C(0x5a57000000000000) | ((++zstd_generation & UINT64_C(0xffffffffff)) << 8) | i;
		zstd_shadow *s = &zstd_table[i];
		*s = (zstd_shadow){.vm_id = f->vm->id, .token = token, .ctx = ctx, .compress = compress};
		memcpy(&s->destroy, &destroy, sizeof(s->destroy));
	}
	pthread_mutex_unlock(&zstd_lock);
	f->ctx->x[0] = token;
	return 1;
fallback:
	pthread_mutex_unlock(&zstd_lock);
	return 0;
}

static bool zstd_read_buffer(c64_native_frame *f, uint64_t addr, zstd_buffer *b) {
	return addr && c64_vm_read(f->vm, addr, b, sizeof(*b), nullptr) == C64_OK &&
		b->pos <= b->size && b->size <= UINT64_MAX - b->addr &&
		c64_stream_writable(f, addr + offsetof(zstd_buffer, pos), sizeof(b->pos));
}

static bool zstd_stream(c64_native_frame *f, void *sym, zstd_shadow *s, enum zstd_op op, size_t *rc) {
	const uint64_t *x = f->ctx->x;
	zstd_buffer in = {0}, out;
	if (!zstd_read_buffer(f, x[1], &out) ||
		(op != ZSTD_DRAIN && !zstd_read_buffer(f, x[2], &in)))
		return false;
	c64_stream_io io;
	if (!c64_stream_open(f, &io, in.addr + in.pos, in.size - in.pos,
						out.addr + out.pos, out.size - out.pos, C64_STREAM_CHUNKED))
		return false;
	unsigned action = (unsigned)x[3];
	bool ok;
	do {
		zstd_input hi = {io.in.data, io.in.size, 0};
		zstd_output ho = {io.out.data, io.out.size, 0};
		if (op == ZSTD_DRAIN) {
			size_t (*fn)(void *, zstd_output *);
			memcpy(&fn, &sym, sizeof(fn));
			*rc = fn(s->ctx, &ho);
		} else if (op == ZSTD_STREAM2) {
			size_t (*fn)(void *, zstd_output *, zstd_input *, unsigned);
			memcpy(&fn, &sym, sizeof(fn));
			bool defer = io.in.size < io.in.left && (action == ZSTD_FLUSH || action == ZSTD_END);
			*rc = fn(s->ctx, &ho, &hi, defer ? ZSTD_CONTINUE : action);
			/* Zero means the requested flush/end is complete. A continue
				on a partial chunk cannot satisfy that promise. */
			if (defer && !*rc)
				*rc = 1;
		} else {
			size_t (*fn)(void *, zstd_output *, zstd_input *);
			memcpy(&fn, &sym, sizeof(fn));
			*rc = fn(s->ctx, &ho, &hi);
		}
		ok = c64_stream_advance(f, &io, hi.pos, ho.pos);
		if (!ok || zstd_is_error(*rc))
			break;
		/* Never cross a frame boundary on decode or finish a frame twice. */
		if (s->compress && (op == ZSTD_STREAM || (op == ZSTD_STREAM2 && action == ZSTD_CONTINUE))) {
			if (!io.in.left)
				break;
		} else if (!*rc)
			break;
	} while (io.more);
	in.pos = in.size - io.in.left;
	out.pos = out.size - io.out.left;
	c64_stream_close(&io);
	return ok && (op == ZSTD_DRAIN ||
		c64_stream_store(f, x[2] + offsetof(zstd_buffer, pos), &in.pos, sizeof(in.pos))) &&
		c64_stream_store(f, x[1] + offsetof(zstd_buffer, pos), &out.pos, sizeof(out.pos));
}

static bool zstd_oneshot(c64_native_frame *f, void *sym, zstd_shadow *s, bool has_level, size_t *rc) {
	const uint64_t *x = f->ctx->x;
	c64_stream_io io;
	if (!c64_stream_open(f, &io, x[3], x[4], x[1], x[2], C64_STREAM_WHOLE))
		return false;
	if (has_level) {
		size_t (*fn)(void *, void *, size_t, const void *, size_t, int);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, io.out.data, io.out.size, io.in.data, io.in.size, (int)x[5]);
	} else {
		size_t (*fn)(void *, void *, size_t, const void *, size_t);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, io.out.data, io.out.size, io.in.data, io.in.size);
	}
	/* Direct output can have been touched even if the destination was too small. */
	bool ok = true;
	if (!zstd_is_error(*rc))
		ok = c64_stream_advance(f, &io, io.in.size, *rc);
	else if (io.out.data && !io.out.bounce)
		c64_reservation_clear(f->reservation);
	c64_stream_close(&io);
	return ok;
}

static bool zstd_invoke(c64_native_frame *f, void *sym, zstd_shadow *s, enum zstd_op op, size_t *rc) {
	const uint64_t *x = f->ctx->x;
	switch (op) {
	case ZSTD_FREE:
	case ZSTD_INIT_D: {
		size_t (*fn)(void *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx);
		if (op == ZSTD_FREE)
			*s = (zstd_shadow){0};
		break;
	}
	case ZSTD_SIZEOF: {
		size_t (*fn)(const void *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx);
		break;
	}
	case ZSTD_INIT_C: {
		size_t (*fn)(void *, int);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, (int)x[1]);
		break;
	}
	case ZSTD_RESET: {
		size_t (*fn)(void *, unsigned);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, (unsigned)x[1]);
		break;
	}
	case ZSTD_PLEDGE: {
		size_t (*fn)(void *, unsigned long long);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, x[1]);
		break;
	}
	case ZSTD_SET: {
		size_t (*fn)(void *, unsigned, int);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, (unsigned)x[1], (int)x[2]);
		break;
	}
	case ZSTD_GET: {
		int value = 0;
		if (!c64_stream_writable(f, x[2], sizeof(value)))
			return false;
		size_t (*fn)(void *, unsigned, int *);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, (unsigned)x[1], &value);
		return zstd_is_error(*rc) || c64_stream_store(f, x[2], &value, sizeof(value));
	}
	case ZSTD_DICT: {
		c64_stream_io dict;
		if (!c64_stream_open(f, &dict, x[1], x[1] ? x[2] : 0, 0, 0, C64_STREAM_WHOLE))
			return false;
		size_t (*fn)(void *, const void *, size_t);
		memcpy(&fn, &sym, sizeof(fn));
		*rc = fn(s->ctx, dict.in.data, dict.in.size);
		c64_stream_close(&dict);
		break;
	}
	case ZSTD_ONESHOT:
		return zstd_oneshot(f, sym, s, s->compress, rc);
	case ZSTD_COMPRESS2:
		return zstd_oneshot(f, sym, s, false, rc);
	case ZSTD_STREAM:
	case ZSTD_STREAM2:
	case ZSTD_DRAIN:
		return zstd_stream(f, sym, s, op, rc);
	}
	return true;
}

static uint64_t zstd_call(c64_native_frame *f, void *sym, bool compress, enum zstd_op op) {
	uint64_t token = f->ctx->x[0];
	size_t rc = 0;
	pthread_mutex_lock(&zstd_lock);
	zstd_shadow *s = &zstd_table[token & (ZSTD_SHADOW_CAP - 1)];
	bool ok = s->ctx && s->token == token && s->vm_id == f->vm->id && s->compress == compress &&
		zstd_invoke(f, sym, s, op, &rc);
	pthread_mutex_unlock(&zstd_lock);
	if (ok)
		f->ctx->x[0] = rc;
	return ok;
}

uint64_t c64_thunk_zstd_create_c(c64_native_frame *f, void *host_sym) {
	return zstd_create(f, host_sym, true);
}

uint64_t c64_thunk_zstd_create_d(c64_native_frame *f, void *host_sym) {
	return zstd_create(f, host_sym, false);
}

uint64_t c64_thunk_zstd_free_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_FREE);
}

uint64_t c64_thunk_zstd_free_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_FREE);
}

uint64_t c64_thunk_zstd_init_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_INIT_C);
}

uint64_t c64_thunk_zstd_init_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_INIT_D);
}

uint64_t c64_thunk_zstd_pledge(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_PLEDGE);
}

uint64_t c64_thunk_zstd_reset_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_RESET);
}

uint64_t c64_thunk_zstd_reset_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_RESET);
}

uint64_t c64_thunk_zstd_set_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_SET);
}

uint64_t c64_thunk_zstd_get_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_GET);
}

uint64_t c64_thunk_zstd_set_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_SET);
}

uint64_t c64_thunk_zstd_get_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_GET);
}

uint64_t c64_thunk_zstd_dict_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_DICT);
}

uint64_t c64_thunk_zstd_dict_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_DICT);
}

uint64_t c64_thunk_zstd_compress(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_ONESHOT);
}

uint64_t c64_thunk_zstd_compress2(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_COMPRESS2);
}

uint64_t c64_thunk_zstd_decompress(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_ONESHOT);
}

uint64_t c64_thunk_zstd_stream_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_STREAM);
}

uint64_t c64_thunk_zstd_stream2(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_STREAM2);
}

uint64_t c64_thunk_zstd_drain(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_DRAIN);
}

uint64_t c64_thunk_zstd_stream_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_STREAM);
}

uint64_t c64_thunk_zstd_sizeof_c(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, true, ZSTD_SIZEOF);
}

uint64_t c64_thunk_zstd_sizeof_d(c64_native_frame *f, void *host_sym) {
	return zstd_call(f, host_sym, false, ZSTD_SIZEOF);
}

void c64_zstd_stream_cleanup(c64_vm *vm) {
	if (!vm)
		return;
	pthread_mutex_lock(&zstd_lock);
	for (unsigned i = 0; i < ZSTD_SHADOW_CAP; ++i) {
		zstd_shadow *s = &zstd_table[i];
		if (s->ctx && s->vm_id == vm->id) {
			s->destroy(s->ctx);
			*s = (zstd_shadow){0};
		}
	}
	pthread_mutex_unlock(&zstd_lock);
}
