#include "bridge/thunk/thunk_flac.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef uint64_t (*guest_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
							uint64_t, uint64_t, uint64_t, uint64_t);
enum { READ, SEEK, TELL, LENGTH, END, WRITE, METADATA, ERROR_CB, PROGRESS, CB_COUNT };

typedef struct {
	media_object obj;
	media_buffer bounce;
	guest_fn callbacks[CB_COUNT];
	uint64_t client;
	void (*release)(void *);
	unsigned (*channels)(const void *);
	bool legacy, closing, initialized;
} flac_stream;

/* Getters may be called from the stream's own write/metadata callback.
	Keep the object busy against recursive processing, deletion or reinit. */
static thread_local flac_stream *callback_stream;

static int invoke(flac_stream *s, unsigned cb, uint64_t a, uint64_t b, uint64_t c,
				uint64_t d, uint64_t e) {
	flac_stream *prev = callback_stream;
	callback_stream = s;
	uint64_t result = s->callbacks[cb](s->obj.key, a, b, c, d, e, 0, 0);
	callback_stream = prev;
	return (int)result;
}

static bool bounce(flac_stream *s, size_t bytes) {
	return !s->closing && (s->bounce.size >= bytes ||
			c64_media_map(s->obj.vm, &s->bounce, bytes, true));
}

static int flac_read(const void *host, uint8_t *buf, size_t *bytes, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	size_t cap = *bytes;
	if (!cap || cap > SIZE_MAX - 8 || !bounce(s, cap + 8))
		return 2;
	memcpy(s->bounce.base, &cap, 8);
	int rc = invoke(s, READ, s->bounce.va + 8, s->bounce.va, s->client, 0, 0);
	size_t n;
	memcpy(&n, s->bounce.base, 8);
	if (n > cap || (!rc && !n)) {
		*bytes = 0;
		return 2;
	}
	*bytes = rc ? 0 : n;
	if (!rc)
		memcpy(buf, s->bounce.base + 8, n);
	return rc;
}

static int flac_seek(const void *host, uint64_t pos, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	return s->closing ? 1 : invoke(s, SEEK, pos, s->client, 0, 0, 0);
}

static int position(flac_stream *s, unsigned cb, uint64_t *value) {
	if (!bounce(s, 8))
		return 1;
	memset(s->bounce.base, 0, 8);
	int rc = invoke(s, cb, s->bounce.va, s->client, 0, 0, 0);
	if (!rc)
		memcpy(value, s->bounce.base, 8);
	return rc;
}

static int flac_tell(const void *host, uint64_t *pos, void *opaque) {
	(void)host;
	return position(opaque, TELL, pos);
}

static int flac_length(const void *host, uint64_t *len, void *opaque) {
	(void)host;
	return position(opaque, LENGTH, len);
}

static int flac_eof(const void *host, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	return s->closing || invoke(s, END, s->client, 0, 0, 0, 0);
}

static int write_packet(const void *host, const uint8_t *data, size_t len, unsigned samples,
						unsigned frame, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	if (!bounce(s, len))
		return 1;
	memcpy(s->bounce.base, data, len);
	return invoke(s, WRITE, s->bounce.va, len, samples, frame, s->client);
}

static int write_frame(const void *host, const flac_header *frame, const int32_t *const *pcm,
						void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	uint64_t planes;
	if (s->closing || !c64_flac_copy_frame(s->obj.vm, &s->bounce, s->legacy, frame, pcm, &planes))
		return 1;
	return invoke(s, WRITE, s->bounce.va, planes, s->client, 0, 0);
}

static void flac_metadata(const void *host, const void *meta, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	if (!s->closing && c64_flac_copy_metadata(s->obj.vm, &s->bounce, meta))
		invoke(s, METADATA, s->bounce.va, s->client, 0, 0, 0);
}

static void flac_error(const void *host, int status, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	if (!s->closing)
		invoke(s, ERROR_CB, (unsigned)status, s->client, 0, 0, 0);
}

static void flac_progress(const void *host, uint64_t bytes, uint64_t samples, unsigned frames,
						unsigned estimate, void *opaque) {
	(void)host;
	flac_stream *s = opaque;
	if (!s->closing)
		invoke(s, PROGRESS, bytes, samples, frames, estimate, s->client);
}

static void destroy_stream(media_object *obj) {
	flac_stream *s = (flac_stream *)obj;
	/* Deletion can finish an active encoder. Suppress late callbacks on
		VM destruction, after the engine and callback slots are detached. */
	s->closing = true;
	if (obj->host)
		s->release(obj->host);
	c64_media_unmap(obj->vm, &s->bounce);
}

void c64_flac_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_FLAC_ENC);
	c64_media_clear(vm, MEDIA_FLAC_DEC);
}

#define ENC(name) "FLAC__stream_encoder_" #name
#define DEC(name) "FLAC__stream_decoder_" #name

static uint64_t new_stream(c64_native_frame *f, void *sym, bool enc) {
	const c64_host_lib_desc *lib = &c64_flac_lib;
	if (sym != c64_media_symbol(lib, enc ? ENC(new) : DEC(new)))
		lib = &c64_flac8_lib;
	void *del = c64_media_symbol(lib, enc ? ENC(delete) : DEC(delete));
	void *channels = c64_media_symbol(lib, enc ? ENC(get_channels) : DEC(get_channels));
	if (!del || !channels)
		return 0;
	flac_stream *s = c64_media_create(f->vm, enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC,
									sizeof(*s), 0, destroy_stream);
	if (!s)
		return 0;
	memcpy(&s->release, &del, sizeof(del));
	memcpy(&s->channels, &channels, sizeof(channels));
	s->legacy = lib == &c64_flac8_lib;
	MEDIA_FN(fn, sym, void *, void);
	s->obj.host = fn();
	if (!s->obj.host) {
		c64_media_delete(s);
		return media_result(f, 0);
	}
	return media_done(f, s, (int64_t)s->obj.key);
}

static uint64_t delete_stream(c64_native_frame *f, void *sym, bool enc) {
	(void)sym;
	flac_stream *s = c64_media_take(f->vm, enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC, f->ctx->x[0]);
	if (!s)
		return 0;
	s->release(s->obj.host);
	s->obj.host = nullptr;
	c64_media_delete(s);
	return media_result(f, 0);
}

static bool read_filename(c64_native_frame *f, char *path, size_t max) {
	uint64_t va = f->ctx->x[1];
	for (size_t pos = 0; pos < max;) {
		size_t n = C64_PAGE_SIZE - (va & (C64_PAGE_SIZE - 1));
		if (n > max - pos)
			n = max - pos;
		if (!media_read(f, va, path + pos, n))
			return false;
		if (memchr(path + pos, 0, n))
			return true;
		pos += n;
		va += n;
	}
	return false;
}

static int init_encoder(flac_stream *s, void *sym, const char *file, FILE *stream) {
	guest_fn *cb = s->callbacks;
	if (stream) {
		MEDIA_FN(fn, sym, int, void *, FILE *, typeof(&flac_progress), void *);
		return fn(s->obj.host, stream, cb[PROGRESS] ? flac_progress : nullptr, s);
	}
	if (file) {
		MEDIA_FN(fn, sym, int, void *, const char *, typeof(&flac_progress), void *);
		return fn(s->obj.host, file, cb[PROGRESS] ? flac_progress : nullptr, s);
	}
	MEDIA_FN(fn, sym, int, void *, typeof(&write_packet), typeof(&flac_seek), typeof(&flac_tell),
			typeof(&flac_metadata), void *);
	return fn(s->obj.host, cb[WRITE] ? write_packet : nullptr, cb[SEEK] ? flac_seek : nullptr,
			cb[TELL] ? flac_tell : nullptr, cb[METADATA] ? flac_metadata : nullptr, s);
}

static int init_decoder(flac_stream *s, void *sym, const char *file, FILE *stream) {
	guest_fn *cb = s->callbacks;
	typeof(&write_frame) write_cb = cb[WRITE] ? write_frame : nullptr;
	typeof(&flac_metadata) meta_cb = cb[METADATA] ? flac_metadata : nullptr;
	typeof(&flac_error) error_cb = cb[ERROR_CB] ? flac_error : nullptr;
	if (stream) {
		MEDIA_FN(fn, sym, int, void *, FILE *, typeof(write_cb), typeof(meta_cb),
				typeof(error_cb), void *);
		return fn(s->obj.host, stream, write_cb, meta_cb, error_cb, s);
	}
	if (file) {
		MEDIA_FN(fn, sym, int, void *, const char *, typeof(write_cb), typeof(meta_cb),
				typeof(error_cb), void *);
		return fn(s->obj.host, file, write_cb, meta_cb, error_cb, s);
	}
	MEDIA_FN(fn, sym, int, void *, typeof(&flac_read), typeof(&flac_seek), typeof(&flac_tell),
			typeof(&flac_length), typeof(&flac_eof), typeof(write_cb), typeof(meta_cb),
			typeof(error_cb), void *);
	return fn(s->obj.host, cb[READ] ? flac_read : nullptr, cb[SEEK] ? flac_seek : nullptr,
			cb[TELL] ? flac_tell : nullptr, cb[LENGTH] ? flac_length : nullptr,
			cb[END] ? flac_eof : nullptr, write_cb, meta_cb, error_cb, s);
}

static uint64_t flac_init(c64_native_frame *f, void *sym, bool enc, bool file) {
	static const unsigned encoder[] = {WRITE, SEEK, TELL, METADATA};
	static const unsigned decoder[] = {READ, SEEK, TELL, LENGTH, END, WRITE, METADATA, ERROR_CB};
	static const unsigned progress[] = {PROGRESS};
	const unsigned *slots = enc ? (file ? progress : encoder) : decoder + (file ? 5 : 0);
	unsigned n = enc ? (file ? 1u : 4u) : (file ? 3u : 8u);
	unsigned first = file ? 2u : 1u;
	flac_stream *s = c64_media_take(f->vm, enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC, f->ctx->x[0]);
	if (!s)
		return 0;
	char path[4096];
	if (!s->initialized) {
		memset(s->callbacks, 0, sizeof(s->callbacks));
		for (unsigned i = 0; i < n; ++i) {
			uint64_t pc = c64_thunk_read_arg(f, first + i);
			if (!pc)
				continue;
			void *p = c64_thunk_callback_alloc(f->vm, pc);
			if (!p)
				return media_miss(s);
			memcpy(&s->callbacks[slots[i]], &p, sizeof(p));
		}
		s->client = c64_thunk_read_arg(f, first + n);
	}
	FILE *stream = nullptr;
	if (file) {
		if (s->initialized)
			return media_done(f, s, enc ? 13 : 5);
		const c64_host_lib_desc *lib = s->legacy ? &c64_flac8_lib : &c64_flac_lib;
		void *init = c64_media_symbol(lib, enc ? ENC(init_FILE) : DEC(init_FILE));
		if (!init)
			return media_miss(s);
		int fd;
		if (c64_media_open_file(f->ctx->x[1], enc, &fd)) {
			if (fd < 0)
				return media_done(f, s, enc ? 1 : 4);
			stream = fdopen(fd, enc ? "w+b" : "rb");
			if (!stream) {
				close(fd);
				return media_done(f, s, enc ? 1 : 4);
			}
			sym = init;
		} else if (!read_filename(f, path, sizeof(path))) {
			return media_miss(s);
		}
	}
	int rc = enc ? init_encoder(s, sym, file ? path : nullptr, stream) :
				init_decoder(s, sym, file ? path : nullptr, stream);
	if (!rc)
		s->initialized = true;
	return media_done(f, s, rc);
}

static uint64_t flac_process(c64_native_frame *f, void *sym, bool interleaved) {
	const uint64_t *x = f->ctx->x;
	flac_stream *s = c64_media_take(f->vm, MEDIA_FLAC_ENC, x[0]);
	if (!s)
		return 0;
	unsigned channels = s->channels(s->obj.host), count = (unsigned)x[2];
	if (!channels || channels > 8 || count > UINT32_MAX / channels)
		return media_miss(s);
	size_t bytes = (size_t)count * sizeof(int32_t);
	/* A write callback can unmap or replace the source while libFLAC is
		still consuming it. Keep the submitted PCM stable across re-entry. */
	int32_t *copy = malloc(bytes * channels);
	if (!copy)
		return media_done(f, s, 0);
	int rc;
	if (interleaved) {
		if (!media_read(f, x[1], copy, bytes * channels))
			goto invalid;
		MEDIA_FN(fn, sym, int, void *, const int32_t *, unsigned);
		rc = fn(s->obj.host, copy, count);
	} else {
		uint64_t addr[8];
		const int32_t *pcm[8] = {0};
		if (!media_read(f, x[1], addr, channels * sizeof(*addr)))
			goto invalid;
		for (unsigned i = 0; i < channels; ++i) {
			int32_t *plane = copy + (size_t)i * count;
			if (!media_read(f, addr[i], plane, bytes))
				goto invalid;
			pcm[i] = plane;
		}
		MEDIA_FN(fn, sym, int, void *, const int32_t *const *, unsigned);
		rc = fn(s->obj.host, pcm, count);
	}
	free(copy);
	return media_done(f, s, rc);
invalid:
	free(copy);
	return media_miss(s);
}

static uint64_t stream_get(c64_native_frame *f, void *sym, bool enc, bool wide) {
	media_kind kind = enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC;
	uint64_t key = f->ctx->x[0];
	flac_stream *s = callback_stream;
	bool nested = s && s->obj.vm == f->vm && s->obj.kind == kind && s->obj.key == key;
	if (!nested)
		s = c64_media_take(f->vm, kind, key);
	if (!s)
		return 0;
	uint64_t value;
	if (wide) {
		MEDIA_FN(fn, sym, uint64_t, const void *);
		value = fn(s->obj.host);
	} else {
		MEDIA_FN(fn, sym, unsigned, const void *);
		value = fn(s->obj.host);
	}
	return media_done(f, nested ? nullptr : s, (int64_t)value);
}

static uint64_t stream_set(c64_native_frame *f, void *sym, bool enc) {
	media_object *obj = c64_media_take(f->vm, enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, unsigned);
	return obj ? media_done(f, obj, fn(obj->host, (unsigned)f->ctx->x[1])) : 0;
}

static uint64_t flac_estimate(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_FLAC_ENC, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, uint64_t);
	return obj ? media_done(f, obj, fn(obj->host, f->ctx->x[1])) : 0;
}

static uint64_t flac_application(c64_native_frame *f, void *sym) {
	uint8_t id[4];
	if (!media_read(f, f->ctx->x[1], id, sizeof(id)))
		return 0;
	media_object *obj = c64_media_take(f->vm, MEDIA_FLAC_DEC, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, const uint8_t *);
	return obj ? media_done(f, obj, fn(obj->host, id)) : 0;
}

static uint64_t stream_run(c64_native_frame *f, void *sym, bool enc, bool finish) {
	flac_stream *s = c64_media_take(f->vm, enc ? MEDIA_FLAC_ENC : MEDIA_FLAC_DEC, f->ctx->x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, int, void *);
	int rc = fn(s->obj.host);
	if (finish)
		s->initialized = false;
	return media_done(f, s, rc);
}

#define FLAC_CALL(name, impl, ...) \
	static uint64_t name(c64_native_frame *f, void *sym) { return impl(f, sym, __VA_ARGS__); }
FLAC_CALL(enc_new, new_stream, true)
FLAC_CALL(dec_new, new_stream, false)
FLAC_CALL(enc_delete, delete_stream, true)
FLAC_CALL(dec_delete, delete_stream, false)
FLAC_CALL(enc_set, stream_set, true)
FLAC_CALL(dec_set, stream_set, false)
FLAC_CALL(enc_get, stream_get, true, false)
FLAC_CALL(dec_get, stream_get, false, false)
FLAC_CALL(enc_total, stream_get, true, true)
FLAC_CALL(dec_total, stream_get, false, true)
FLAC_CALL(enc_file, flac_init, true, true)
FLAC_CALL(dec_file, flac_init, false, true)
FLAC_CALL(enc_init, flac_init, true, false)
FLAC_CALL(dec_init, flac_init, false, false)
FLAC_CALL(enc_finish, stream_run, true, true)
FLAC_CALL(dec_finish, stream_run, false, true)
FLAC_CALL(dec_run, stream_run, false, false)
FLAC_CALL(enc_pcm, flac_process, false)
FLAC_CALL(enc_interleaved, flac_process, true)
#undef FLAC_CALL

#define BOTH(name, impl) MEDIA_SYM(ENC(name), enc_##impl), MEDIA_SYM(DEC(name), dec_##impl)
static const c64_host_sym_desc flac_syms[] = {
	BOTH(new, new), BOTH(delete, delete), BOTH(init_stream, init), BOTH(init_file, file),
	BOTH(finish, finish), BOTH(get_state, get), BOTH(get_channels, get), BOTH(get_sample_rate, get),
	BOTH(get_bits_per_sample, get), BOTH(get_blocksize, get),
	MEDIA_SYM(ENC(set_channels), enc_set), MEDIA_SYM(ENC(set_bits_per_sample), enc_set),
	MEDIA_SYM(ENC(set_sample_rate), enc_set), MEDIA_SYM(ENC(set_compression_level), enc_set),
	MEDIA_SYM(ENC(set_blocksize), enc_set), MEDIA_SYM(ENC(set_verify), enc_set),
	MEDIA_SYM(ENC(set_total_samples_estimate), flac_estimate),
	MEDIA_SYM(ENC(get_total_samples_estimate), enc_total), MEDIA_SYM(ENC(get_verify), enc_get),
	MEDIA_SYM(ENC(process), enc_pcm), MEDIA_SYM(ENC(process_interleaved), enc_interleaved),
	MEDIA_SYM(DEC(set_md5_checking), dec_set), MEDIA_SYM(DEC(get_md5_checking), dec_get),
	MEDIA_SYM(DEC(set_metadata_respond), dec_set), MEDIA_SYM(DEC(set_metadata_ignore), dec_set),
	MEDIA_SYM(DEC(set_metadata_respond_all), dec_run), MEDIA_SYM(DEC(set_metadata_ignore_all), dec_run),
	MEDIA_SYM(DEC(set_metadata_respond_application), flac_application),
	MEDIA_SYM(DEC(set_metadata_ignore_application), flac_application),
	MEDIA_SYM(DEC(process_single), dec_run), MEDIA_SYM(DEC(process_until_end_of_metadata), dec_run),
	MEDIA_SYM(DEC(process_until_end_of_stream), dec_run), MEDIA_SYM(DEC(flush), dec_run),
	MEDIA_SYM(DEC(reset), dec_run), MEDIA_SYM(DEC(get_total_samples), dec_total)
};
#undef BOTH
#undef ENC
#undef DEC

/* Do not mix the pre-1.4 subframe ABI with modern streams. */
static const char *const flac_names[] = {"libFLAC.so.12", "libFLAC.so.14", "libFLAC.so", nullptr};
static const char *const flac8_names[] = {"libFLAC.so.8", nullptr};
const c64_host_lib_desc c64_flac_lib = MEDIA_LIB("libFLAC.so", flac_names, flac_syms);
const c64_host_lib_desc c64_flac8_lib = MEDIA_LIB("libFLAC.so.8", flac8_names, flac_syms);
