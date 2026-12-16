#include "bridge/thunk/thunk_media.h"
#include <stdlib.h>

/* Placement state is owned by the guest at a stable address. Keep the
	host-specific encoder/decoder allocation separate, even for exact VA. */
typedef struct {
	media_object obj;
	int channels;
	void (*release)(void *);
} opus_state;

static void destroy_opus(media_object *obj) {
	opus_state *s = (opus_state *)obj;
	if (obj->host)
		s->release(obj->host);
}

void c64_opus_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_OPUS_ENC);
	c64_media_clear(vm, MEDIA_OPUS_DEC);
}

static uint64_t opus_create(c64_native_frame *f, void *sym, bool encoder) {
	const uint64_t *x = f->ctx->x;
	int channels = (int)x[1], err = 0;
	uint64_t err_va = x[encoder ? 3 : 2];
	void *out = err_va ? c64_thunk_g2h(f, err_va, sizeof(err), true) : nullptr;
	if (err_va && !out)
		return 0;
	void *release = c64_media_symbol(&c64_opus_lib,
									encoder ? "opus_encoder_destroy" : "opus_decoder_destroy");
	if (!release)
		return 0;
	opus_state *s = c64_media_create(f->vm, encoder ? MEDIA_OPUS_ENC : MEDIA_OPUS_DEC,
									sizeof(*s), 0, destroy_opus);
	if (!s)
		return 0;
	memcpy(&s->release, &release, sizeof(release));
	if (encoder) {
		MEDIA_FN(fn, sym, void *, int, int, int, int *);
		s->obj.host = fn((int)x[0], channels, (int)x[2], &err);
	} else {
		MEDIA_FN(fn, sym, void *, int, int, int *);
		s->obj.host = fn((int)x[0], channels, &err);
	}
	if (out)
		memcpy(out, &err, sizeof(err));
	if (!s->obj.host) {
		c64_media_delete(s);
		return media_result(f, 0);
	}
	s->channels = channels;
	return media_done(f, s, (int64_t)s->obj.key);
}

static uint64_t opus_place(c64_native_frame *f, void *sym, bool encoder) {
	const uint64_t *x = f->ctx->x;
	media_kind kind = encoder ? MEDIA_OPUS_ENC : MEDIA_OPUS_DEC;
	int channels = (int)x[2];
	void *size_sym = c64_media_symbol(&c64_opus_lib,
									encoder ? "opus_encoder_get_size" : "opus_decoder_get_size");
	if (!size_sym || !x[0])
		return 0;
	MEDIA_FN(get_size, size_sym, int, int);
	int size = get_size(channels);
	if (size <= 0)
		return media_result(f, -1);
	opus_state *s = c64_media_take(f->vm, kind, x[0]);
	if (!s && c64_vm_probe(f->vm, x[0], (size_t)size, C64_ACCESS_WRITE, 1, nullptr) != C64_OK)
		return 0;
	void *state = calloc(1, (size_t)size);
	if (!state)
		return media_done(f, s, -7);
	int rc;
	if (encoder) {
		MEDIA_FN(fn, sym, int, void *, int, int, int);
		rc = fn(state, (int)x[1], channels, (int)x[3]);
	} else {
		MEDIA_FN(fn, sym, int, void *, int, int);
		rc = fn(state, (int)x[1], channels);
	}
	if (rc) {
		free(state);
		return media_done(f, s, rc);
	}
	if (s)
		destroy_opus(&s->obj);
	else
		s = c64_media_create(f->vm, kind, sizeof(*s), x[0], destroy_opus);
	if (!s) {
		free(state);
		return 0;
	}
	s->obj.host = state;
	s->channels = channels;
	s->release = free;
	return media_done(f, s, 0);
}

static uint64_t opus_release(c64_native_frame *f, void *sym, bool encoder) {
	(void)sym;
	if (!f->ctx->x[0])
		return 1;
	opus_state *s = c64_media_take(f->vm, encoder ? MEDIA_OPUS_ENC : MEDIA_OPUS_DEC, f->ctx->x[0]);
	if (!s)
		return 0;
	c64_media_delete(s);
	return 1;
}

static uint64_t opus_control(c64_native_frame *f, void *sym, bool encoder) {
	const uint64_t *x = f->ctx->x;
	int req = (int)x[1], rc;
	opus_state *s = c64_media_take(f->vm, encoder ? MEDIA_OPUS_ENC : MEDIA_OPUS_DEC, x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, int, void *, int, ...);
	switch (req) {
	case 4028: /* OPUS_RESET_STATE */
		rc = fn(s->obj.host, req);
		break;
	case 4000: case 4002: case 4004: case 4006: case 4008: case 4010:
	case 4012: case 4014: case 4016: case 4020: case 4022: case 4024:
	case 4034: case 4036: case 4040: case 4042: case 4046: case 4050:
	case 4054: case 4056: case 4058:
		rc = fn(s->obj.host, req, (int)x[2]);
		break;
	case 4001: case 4003: case 4005: case 4007: case 4009: case 4011:
	case 4013: case 4015: case 4017: case 4021: case 4023: case 4025:
	case 4027: case 4029: case 4031: case 4033: case 4037: case 4039:
	case 4041: case 4043: case 4045: case 4047: case 4049: case 4051:
	case 4055: case 4057: case 4059: {
		void *p = c64_thunk_g2h(f, x[2], 4, true);
		if (!p)
			return media_miss(s);
		int32_t value = 0;
		uint32_t range = 0;
		rc = req == 4031 ? fn(s->obj.host, req, &range) : fn(s->obj.host, req, &value);
		if (!rc)
			memcpy(p, req == 4031 ? (void *)&range : (void *)&value, 4);
		break;
	}
	default:
		return media_miss(s);
	}
	return media_done(f, s, rc);
}

static uint64_t opus_encode_pcm(c64_native_frame *f, void *sym, bool fp) {
	const uint64_t *x = f->ctx->x;
	opus_state *s = c64_media_take(f->vm, MEDIA_OPUS_ENC, x[0]);
	if (!s)
		return 0;
	int n = (int)x[2], cap = (int)x[4];
	if (n <= 0 || cap <= 0)
		return media_miss(s);
	size_t bytes = (size_t)n * (unsigned)s->channels * (fp ? sizeof(float) : sizeof(int16_t));
	const void *pcm = c64_thunk_g2h(f, x[1], bytes, false);
	uint8_t *packet = c64_thunk_g2h(f, x[3], (size_t)cap, true);
	if (!pcm || !packet)
		return media_miss(s);
	int rc;
	if (fp) {
		MEDIA_FN(fn, sym, int, void *, const float *, int, uint8_t *, int);
		rc = fn(s->obj.host, pcm, n, packet, cap);
	} else {
		MEDIA_FN(fn, sym, int, void *, const int16_t *, int, uint8_t *, int);
		rc = fn(s->obj.host, pcm, n, packet, cap);
	}
	return media_done(f, s, rc);
}

static uint64_t opus_decode_pcm(c64_native_frame *f, void *sym, bool fp) {
	const uint64_t *x = f->ctx->x;
	opus_state *s = c64_media_take(f->vm, MEDIA_OPUS_DEC, x[0]);
	if (!s)
		return 0;
	int len = (int)x[2], n = (int)x[4], fec = (int)x[5];
	if (n <= 0 || len < 0)
		return media_miss(s);
	size_t bytes = (size_t)n * (unsigned)s->channels * (fp ? sizeof(float) : sizeof(int16_t));
	const uint8_t *packet = len ? c64_thunk_g2h(f, x[1], (size_t)len, false) : nullptr;
	void *pcm = c64_thunk_g2h(f, x[3], bytes, true);
	if (!pcm || (len && !packet))
		return media_miss(s);
	int rc;
	if (fp) {
		MEDIA_FN(fn, sym, int, void *, const uint8_t *, int, float *, int, int);
		rc = fn(s->obj.host, packet, len, pcm, n, fec);
	} else {
		MEDIA_FN(fn, sym, int, void *, const uint8_t *, int, int16_t *, int, int);
		rc = fn(s->obj.host, packet, len, pcm, n, fec);
	}
	return media_done(f, s, rc);
}

static uint64_t opus_samples(c64_native_frame *f, void *sym) {
	int len = (int)f->ctx->x[2];
	const uint8_t *pkt = len > 0 ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)len, false) : nullptr;
	if (!pkt)
		return 0;
	media_object *s = c64_media_take(f->vm, MEDIA_OPUS_DEC, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, const uint8_t *, int);
	return s ? media_done(f, s, fn(s->host, pkt, len)) : 0;
}

static uint64_t opus_toc(c64_native_frame *f, void *sym) {
	const uint8_t *p = c64_thunk_g2h(f, f->ctx->x[0], 1, false);
	MEDIA_FN(fn, sym, int, const uint8_t *);
	return p ? media_result(f, fn(p)) : 0;
}

static uint64_t opus_frame_samples(c64_native_frame *f, void *sym) {
	const uint8_t *p = c64_thunk_g2h(f, f->ctx->x[0], 1, false);
	MEDIA_FN(fn, sym, int, const uint8_t *, int);
	return p ? media_result(f, fn(p, (int)f->ctx->x[1])) : 0;
}

static uint64_t opus_packet(c64_native_frame *f, void *sym, bool samples) {
	int len = (int)f->ctx->x[1];
	const uint8_t *p = len > 0 ? c64_thunk_g2h(f, f->ctx->x[0], (size_t)len, false) : nullptr;
	if (!p)
		return 0;
	if (samples) {
		MEDIA_FN(fn, sym, int, const uint8_t *, int, int);
		return media_result(f, fn(p, len, (int)f->ctx->x[2]));
	}
	MEDIA_FN(fn, sym, int, const uint8_t *, int);
	return media_result(f, fn(p, len));
}

static uint64_t opus_clip(c64_native_frame *f, void *sym) {
	int n = (int)f->ctx->x[1], ch = (int)f->ctx->x[2];
	if (ch <= 0 || n <= 0 || n > INT32_MAX / ch)
		return 0;
	size_t size = (size_t)ch * sizeof(float);
	float *pcm = c64_thunk_g2h(f, f->ctx->x[0], size * (size_t)n, true);
	float *mem = c64_thunk_g2h(f, f->ctx->x[3], size, true);
	if (!pcm || !mem)
		return 0;
	MEDIA_FN(fn, sym, void, float *, int, int, float *);
	fn(pcm, n, ch, mem);
	return media_result(f, 0);
}

#define OPUS_PAIR(a, b, impl) \
	static uint64_t a(c64_native_frame *f, void *sym) { return impl(f, sym, true); } \
	static uint64_t b(c64_native_frame *f, void *sym) { return impl(f, sym, false); }
OPUS_PAIR(enc_create, dec_create, opus_create)
OPUS_PAIR(enc_init, dec_init, opus_place)
OPUS_PAIR(enc_destroy, dec_destroy, opus_release)
OPUS_PAIR(enc_ctl, dec_ctl, opus_control)
OPUS_PAIR(enc_float, enc_short, opus_encode_pcm)
OPUS_PAIR(dec_float, dec_short, opus_decode_pcm)
OPUS_PAIR(pkt_samples, pkt_frames, opus_packet)
#undef OPUS_PAIR

static const char *const opus_names[] = {"libopus.so.0", "libopus.so", nullptr};
static const c64_host_sym_desc opus_syms[] = {
	MEDIA_SIG("opus_get_version_string", "s:"), MEDIA_SIG("opus_strerror", "s:i"),
	MEDIA_SIG("opus_encoder_get_size", "i:i"), MEDIA_SIG("opus_decoder_get_size", "i:i"),
	MEDIA_SYM("opus_encoder_create", enc_create), MEDIA_SYM("opus_decoder_create", dec_create),
	MEDIA_SYM("opus_encoder_init", enc_init), MEDIA_SYM("opus_decoder_init", dec_init),
	MEDIA_SYM("opus_encoder_destroy", enc_destroy), MEDIA_SYM("opus_decoder_destroy", dec_destroy),
	MEDIA_SYM("opus_encoder_ctl", enc_ctl), MEDIA_SYM("opus_decoder_ctl", dec_ctl),
	MEDIA_SYM("opus_encode", enc_short), MEDIA_SYM("opus_encode_float", enc_float),
	MEDIA_SYM("opus_decode", dec_short), MEDIA_SYM("opus_decode_float", dec_float),
	MEDIA_SYM("opus_decoder_get_nb_samples", opus_samples),
	MEDIA_SYM("opus_packet_get_bandwidth", opus_toc),
	MEDIA_SYM("opus_packet_get_samples_per_frame", opus_frame_samples),
	MEDIA_SYM("opus_packet_get_nb_channels", opus_toc),
	MEDIA_SYM("opus_packet_get_nb_frames", pkt_frames),
	MEDIA_SYM("opus_packet_get_nb_samples", pkt_samples),
	MEDIA_SYM("opus_pcm_soft_clip", opus_clip)
};
const c64_host_lib_desc c64_opus_lib = MEDIA_LIB("libopus.so", opus_names, opus_syms);

/* libmp3lame */
typedef struct {
	media_object obj;
	int (*close)(void *);
	int (*channels)(const void *);
} lame_state;

static void destroy_lame(media_object *obj) {
	lame_state *s = (lame_state *)obj;
	if (obj->host)
		s->close(obj->host);
}

void c64_lame_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_LAME);
}

static uint64_t lame_new(c64_native_frame *f, void *sym) {
	void *close_sym = c64_media_symbol(&c64_lame_lib, "lame_close");
	void *channels = c64_media_symbol(&c64_lame_lib, "lame_get_num_channels");
	if (!close_sym || !channels)
		return 0;
	lame_state *s = c64_media_create(f->vm, MEDIA_LAME, sizeof(*s), 0, destroy_lame);
	if (!s)
		return 0;
	memcpy(&s->close, &close_sym, sizeof(close_sym));
	memcpy(&s->channels, &channels, sizeof(channels));
	MEDIA_FN(fn, sym, void *, void);
	s->obj.host = fn();
	if (!s->obj.host) {
		c64_media_delete(s);
		return media_result(f, 0);
	}
	return media_done(f, s, (int64_t)s->obj.key);
}

static uint64_t lame_release(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	if (!obj)
		return 0;
	MEDIA_FN(fn, sym, int, void *);
	int rc = fn(obj->host);
	obj->host = nullptr;
	c64_media_delete(obj);
	return media_result(f, rc);
}

static uint64_t lame_int(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *);
	return obj ? media_done(f, obj, fn(obj->host)) : 0;
}

static uint64_t lame_set_int(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, int);
	return obj ? media_done(f, obj, fn(obj->host, (int)f->ctx->x[1])) : 0;
}

static uint64_t lame_get_count(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, unsigned long, const void *);
	return obj ? media_done(f, obj, (int64_t)fn(obj->host)) : 0;
}

static uint64_t lame_set_count(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, unsigned long);
	return obj ? media_done(f, obj, fn(obj->host, f->ctx->x[1])) : 0;
}

static uint64_t lame_set_float(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	float value;
	memcpy(&value, &f->ctx->v[0], sizeof(value));
	MEDIA_FN(fn, sym, int, void *, float);
	return obj ? media_done(f, obj, fn(obj->host, value)) : 0;
}

static uint64_t lame_get_float(c64_native_frame *f, void *sym) {
	media_object *obj = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	if (!obj)
		return 0;
	MEDIA_FN(fn, sym, float, const void *);
	float value = fn(obj->host);
	memset(&f->ctx->v[0], 0, sizeof(f->ctx->v[0]));
	memcpy(&f->ctx->v[0], &value, sizeof(value));
	c64_media_put(obj);
	return 1;
}

typedef struct {
	void *pcm[2];
	uint8_t *out;
	int n, cap;
} lame_buffers;

static lame_state *lame_prepare(c64_native_frame *f, lame_buffers *b, size_t width, bool packed) {
	const uint64_t *x = f->ctx->x;
	unsigned i = packed ? 2u : 3u;
	b->n = (int)x[i];
	b->cap = (int)x[i + 2];
	/* A zero capacity disables LAME's output bounds check. */
	if (b->n < 0 || b->cap <= 0)
		return nullptr;
	lame_state *s = c64_media_take(f->vm, MEDIA_LAME, x[0]);
	if (!s)
		return nullptr;
	int channels = s->channels(s->obj.host);
	size_t bytes = width * (size_t)b->n;
	b->pcm[0] = c64_thunk_g2h(f, x[1], packed ? bytes * 2 : bytes, false);
	b->pcm[1] = packed || channels == 1 ? nullptr : c64_thunk_g2h(f, x[2], bytes, false);
	b->out = c64_thunk_g2h(f, x[i + 1], (size_t)b->cap, true);
	if (!b->out || !b->pcm[0] || (!packed && channels == 2 && !b->pcm[1]) ||
		(channels != 1 && channels != 2)) {
		c64_media_put(s);
		return nullptr;
	}
	return s;
}

#define LAME_PLANAR(name, type) \
	static uint64_t name(c64_native_frame *f, void *sym) { \
		lame_buffers b; \
		lame_state *s = lame_prepare(f, &b, sizeof(type), false); \
		if (!s) \
			return 0; \
		MEDIA_FN(fn, sym, int, void *, const type *, const type *, int, uint8_t *, int); \
		return media_done(f, s, fn(s->obj.host, b.pcm[0], b.pcm[1], b.n, b.out, b.cap)); \
	}
#define LAME_PACKED(name, type) \
	static uint64_t name(c64_native_frame *f, void *sym) { \
		lame_buffers b; \
		lame_state *s = lame_prepare(f, &b, sizeof(type), true); \
		if (!s) \
			return 0; \
		MEDIA_FN(fn, sym, int, void *, type *, int, uint8_t *, int); \
		return media_done(f, s, fn(s->obj.host, b.pcm[0], b.n, b.out, b.cap)); \
	}
LAME_PLANAR(lame_s16, short)
LAME_PLANAR(lame_s32, int)
LAME_PLANAR(lame_long, long)
LAME_PLANAR(lame_f32, float)
LAME_PLANAR(lame_f64, double)
LAME_PACKED(lame_stereo, short)
LAME_PACKED(lame_stereo_f32, const float)
LAME_PACKED(lame_stereo_f64, const double)
#undef LAME_PACKED
#undef LAME_PLANAR

static uint64_t lame_flush(c64_native_frame *f, void *sym) {
	int cap = (int)f->ctx->x[2];
	uint8_t *out = cap > 0 ? c64_thunk_g2h(f, f->ctx->x[1], (size_t)cap, true) : nullptr;
	if (!out)
		return 0;
	media_object *s = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, uint8_t *, int);
	return s ? media_done(f, s, fn(s->host, out, cap)) : 0;
}

static uint64_t lame_tag(c64_native_frame *f, void *sym) {
	size_t cap = f->ctx->x[2];
	uint8_t *out = cap ? c64_thunk_g2h(f, f->ctx->x[1], cap, true) : nullptr;
	if (cap && !out)
		return 0;
	media_object *s = c64_media_take(f->vm, MEDIA_LAME, f->ctx->x[0]);
	MEDIA_FN(fn, sym, size_t, const void *, uint8_t *, size_t);
	return s ? media_done(f, s, (int64_t)fn(s->host, out, cap)) : 0;
}

#define LAME_INT(key) MEDIA_SYM("lame_set_" #key, lame_set_int), MEDIA_SYM("lame_get_" #key, lame_int)
#define LAME_FP(key) MEDIA_SYM("lame_set_" #key, lame_set_float), MEDIA_SYM("lame_get_" #key, lame_get_float)
static const char *const lame_names[] = {"libmp3lame.so.0", "libmp3lame.so", nullptr};
static const c64_host_sym_desc lame_syms[] = {
	MEDIA_SIG("get_lame_version", "s:"), MEDIA_SIG("get_lame_short_version", "s:"),
	MEDIA_SIG("get_lame_very_short_version", "s:"), MEDIA_SIG("get_psy_version", "s:"),
	MEDIA_SIG("get_lame_url", "s:"), MEDIA_SYM("lame_init", lame_new),
	MEDIA_SYM("lame_close", lame_release), MEDIA_SYM("lame_init_params", lame_int),
	MEDIA_SYM("lame_set_num_samples", lame_set_count), MEDIA_SYM("lame_get_num_samples", lame_get_count),
	LAME_INT(in_samplerate), LAME_INT(num_channels), LAME_FP(scale), LAME_FP(scale_left),
	LAME_FP(scale_right), LAME_INT(out_samplerate), LAME_INT(quality), LAME_INT(mode), LAME_INT(brate),
	LAME_FP(compression_ratio), LAME_INT(VBR), LAME_INT(VBR_q), LAME_FP(VBR_quality),
	LAME_INT(VBR_mean_bitrate_kbps), LAME_INT(VBR_min_bitrate_kbps), LAME_INT(VBR_max_bitrate_kbps),
	LAME_INT(bWriteVbrTag), LAME_INT(error_protection), LAME_INT(copyright), LAME_INT(original),
	LAME_INT(emphasis), LAME_INT(lowpassfreq), LAME_INT(highpassfreq),
	MEDIA_SYM("lame_get_framesize", lame_int), MEDIA_SYM("lame_get_encoder_delay", lame_int),
	MEDIA_SYM("lame_get_encoder_padding", lame_int),
	MEDIA_SYM("lame_encode_buffer", lame_s16), MEDIA_SYM("lame_encode_buffer_interleaved", lame_stereo),
	MEDIA_SYM("lame_encode_buffer_float", lame_f32), MEDIA_SYM("lame_encode_buffer_ieee_float", lame_f32),
	MEDIA_SYM("lame_encode_buffer_interleaved_ieee_float", lame_stereo_f32),
	MEDIA_SYM("lame_encode_buffer_ieee_double", lame_f64),
	MEDIA_SYM("lame_encode_buffer_interleaved_ieee_double", lame_stereo_f64),
	MEDIA_SYM("lame_encode_buffer_int", lame_s32), MEDIA_SYM("lame_encode_buffer_long", lame_long),
	MEDIA_SYM("lame_encode_buffer_long2", lame_long), MEDIA_SYM("lame_encode_flush", lame_flush),
	MEDIA_SYM("lame_encode_flush_nogap", lame_flush), MEDIA_SYM("lame_get_lametag_frame", lame_tag)
};
#undef LAME_INT
#undef LAME_FP
const c64_host_lib_desc c64_lame_lib = MEDIA_LIB("libmp3lame.so", lame_names, lame_syms);
