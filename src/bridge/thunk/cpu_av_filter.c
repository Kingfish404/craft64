#include "bridge/thunk/thunk_media.h"
#include <limits.h>
#include <pthread.h>

/* Use the matching libavutil dependency of the loaded swscale. This covers
	chroma subsampling, high bit depths, and packed formats without a private
	copy of FFmpeg's version-dependent AVPixelFormat enumeration. */
typedef struct {
	int width, height, format;
} image_spec;

typedef struct {
	media_object obj;
	image_spec src, dst;
	media_buffer tables;
} scaler;

static void (*free_sws)(void *);
static const char *(*pixel_name)(int);
static int (*line_sizes)(int *, int, int);
static int (*plane_sizes)(size_t *, int, int, const ptrdiff_t *);
static int (*plane_ptrs)(uint8_t **, int, int, uint8_t *, const int *);
static pthread_once_t sws_once = PTHREAD_ONCE_INIT;

static void load_sws(void) {
	void *p = c64_media_symbol(&c64_sws_lib, "sws_freeContext");
	memcpy(&free_sws, &p, sizeof(p));
	p = c64_media_symbol(&c64_sws_lib, "av_get_pix_fmt_name");
	memcpy(&pixel_name, &p, sizeof(p));
	p = c64_media_symbol(&c64_sws_lib, "av_image_fill_linesizes");
	memcpy(&line_sizes, &p, sizeof(p));
	p = c64_media_symbol(&c64_sws_lib, "av_image_fill_plane_sizes");
	memcpy(&plane_sizes, &p, sizeof(p));
	p = c64_media_symbol(&c64_sws_lib, "av_image_fill_pointers");
	memcpy(&plane_ptrs, &p, sizeof(p));
}

static void destroy_scaler(media_object *obj) {
	scaler *s = (scaler *)obj;
	if (obj->host)
		free_sws(obj->host);
	c64_media_unmap(obj->vm, &s->tables);
}

void c64_sws_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_SWS);
	c64_media_clear(vm, MEDIA_COEFF);
}

static uint64_t sws_context(c64_native_frame *f, void *sym, bool cached) {
	const uint64_t *a = f->ctx->x + (cached ? 1 : 0);
	image_spec src = {(int)a[0], (int)a[1], (int)a[2]};
	image_spec dst = {(int)a[3], (int)a[4], (int)a[5]};
	int flags = (int)a[6];
	unsigned i = cached ? 8u : 7u;
	double params[2];
	uint64_t param = c64_thunk_read_arg(f, i + 2);
	if (c64_thunk_read_arg(f, i) || c64_thunk_read_arg(f, i + 1) ||
		(param && !media_read(f, param, params, sizeof(params))))
		return 0;
	pthread_once(&sws_once, load_sws);
	if (!free_sws || !line_sizes || (!plane_sizes && !plane_ptrs))
		return 0;
	uint64_t key = cached ? f->ctx->x[0] : 0;
	scaler *s = key ? c64_media_take(f->vm, MEDIA_SWS, key) :
		c64_media_create(f->vm, MEDIA_SWS, sizeof(*s), 0, destroy_scaler);
	if (!s)
		return 0;
	if (cached) {
		MEDIA_FN(fn, sym, void *, void *, int, int, int, int, int, int, int, void *, void *, const double *);
		s->obj.host = fn(s->obj.host, src.width, src.height, src.format, dst.width, dst.height,
						dst.format, flags, nullptr, nullptr, param ? params : nullptr);
	} else {
		MEDIA_FN(fn, sym, void *, int, int, int, int, int, int, int, void *, void *, const double *);
		s->obj.host = fn(src.width, src.height, src.format, dst.width, dst.height,
						dst.format, flags, nullptr, nullptr, param ? params : nullptr);
	}
	if (!s->obj.host) {
		c64_media_delete(s);
		return media_result(f, 0);
	}
	s->src = src;
	s->dst = dst;
	return media_done(f, s, (int64_t)s->obj.key);
}

static uint64_t sws_get(c64_native_frame *f, void *sym) {
	return sws_context(f, sym, false);
}

static uint64_t sws_cached(c64_native_frame *f, void *sym) {
	return sws_context(f, sym, true);
}

static uint64_t sws_release(c64_native_frame *f, void *sym) {
	(void)sym;
	if (!f->ctx->x[0])
		return 1;
	scaler *s = c64_media_take(f->vm, MEDIA_SWS, f->ctx->x[0]);
	if (!s)
		return 0;
	c64_media_delete(s);
	return 1;
}

static bool image_planes(c64_native_frame *f, image_spec spec, int h, unsigned arg, bool write,
						uint8_t *planes[4], int strides[4]) {
	uint64_t guest[4];
	int widths[4];
	size_t rows[4] = {0};
	if (!media_read(f, f->ctx->x[arg], guest, sizeof(guest)) ||
		!media_read(f, f->ctx->x[arg + 1], strides, 4 * sizeof(int)) ||
		line_sizes(widths, spec.format, spec.width) < 0)
		return false;
	/* Unit strides yield the number of rows, except for the fixed palette. */
	if (plane_sizes) {
		const ptrdiff_t unit[] = {1, 1, 1, 1};
		if (plane_sizes(rows, spec.format, h, unit) < 0)
			return false;
	} else {
		const int unit[] = {1, 1, 1, 1};
		uint8_t *offsets[4] = {0};
		int end = plane_ptrs(offsets, spec.format, h, nullptr, unit);
		if (end < 0)
			return false;
		size_t next = (size_t)end;
		for (int i = 3; i >= 0; --i)
			if (!i || offsets[i]) {
				rows[i] = next - (uintptr_t)offsets[i];
				next = (uintptr_t)offsets[i];
			}
	}
	for (unsigned i = 0; i < 4; ++i) {
		if (!rows[i]) {
			if (guest[i] && !c64_thunk_g2h(f, guest[i], 1, write))
				return false;
			continue;
		}
		if (!widths[i] && rows[i] == 1024) {
			/* Older libavutil reports a synthetic GRAY8 palette. A real
				paletted image still needs all 256 entries in guest memory. */
			if (i == 1 && !guest[i] && pixel_name) {
				const char *name = pixel_name(spec.format);
				if (name && !strcmp(name, "gray"))
					continue;
			}
			widths[i] = 1024;
			rows[i] = 1;
		}
		int64_t st = strides[i];
		size_t step = (size_t)(st < 0 ? -st : st);
		if (!guest[i] || widths[i] <= 0 || st == INT_MIN ||
			(rows[i] > 1 && step < (size_t)widths[i]))
			return false;
		size_t delta = step * (rows[i] - 1);
		size_t offset = st < 0 ? delta : 0;
		if (guest[i] < offset)
			return false;
		uint8_t *start = c64_thunk_g2h(f, guest[i] - offset, delta + (size_t)widths[i], write);
		if (!start)
			return false;
		planes[i] = start + offset;
	}
	return true;
}

static uint64_t sws_run(c64_native_frame *f, void *sym) {
	scaler *s = c64_media_take(f->vm, MEDIA_SWS, f->ctx->x[0]);
	if (!s)
		return 0;
	int y = (int)f->ctx->x[3], h = (int)f->ctx->x[4];
	uint8_t *in[4] = {0}, *out[4] = {0};
	int is[4], os[4];
	if (y < 0 || h <= 0 || h > s->src.height || y > s->src.height - h ||
		!image_planes(f, s->src, h, 1, false, in, is) ||
		!image_planes(f, s->dst, s->dst.height, 5, true, out, os))
		return media_miss(s);
	MEDIA_FN(fn, sym, int, void *, const uint8_t *const *, const int *, int, int,
			uint8_t *const *, const int *);
	return media_done(f, s, fn(s->obj.host, (const uint8_t *const *)in, is, y, h, out, os));
}

static uint64_t sws_coefficients(c64_native_frame *f, void *sym) {
	MEDIA_FN(fn, sym, const int *, int);
	const int *table = fn((int)f->ctx->x[0]);
	if (!table)
		return media_result(f, 0);
	uint64_t key = (uintptr_t)table;
	scaler *s = c64_media_take(f->vm, MEDIA_COEFF, key);
	if (!s) {
		s = c64_media_create(f->vm, MEDIA_COEFF, sizeof(*s), key, destroy_scaler);
		if (!s)
			return 0;
		if (!c64_media_map(f->vm, &s->tables, 4 * sizeof(int), false)) {
			c64_media_delete(s);
			return 0;
		}
		memcpy(s->tables.base, table, 4 * sizeof(int));
	}
	return media_done(f, s, (int64_t)s->tables.va);
}

static uint64_t sws_set_colors(c64_native_frame *f, void *sym) {
	const uint64_t *x = f->ctx->x;
	int inv[4], table[4];
	if (!media_read(f, x[1], inv, sizeof(inv)) || !media_read(f, x[3], table, sizeof(table)))
		return 0;
	scaler *s = c64_media_take(f->vm, MEDIA_SWS, x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, int, void *, const int *, int, const int *, int, int, int, int);
	return media_done(f, s, fn(s->obj.host, inv, (int)x[2], table, (int)x[4], (int)x[5],
								(int)x[6], (int)x[7]));
}

static uint64_t sws_get_colors(c64_native_frame *f, void *sym) {
	scaler *s = c64_media_take(f->vm, MEDIA_SWS, f->ctx->x[0]);
	if (!s)
		return 0;
	if (!s->tables.base && !c64_media_map(f->vm, &s->tables, 32, true))
		return media_miss(s);
	/* Resolve output pointers after the execution gate upgrade. */
	void *args[7];
	for (unsigned i = 0; i < 7; ++i) {
		args[i] = c64_thunk_g2h(f, f->ctx->x[i + 1], i == 0 || i == 2 ? 8 : 4, true);
		if (!args[i])
			return media_miss(s);
	}
	int *inv = nullptr, *table = nullptr, values[5] = {0};
	MEDIA_FN(fn, sym, int, void *, int **, int *, int **, int *, int *, int *, int *);
	int rc = fn(s->obj.host, &inv, values, &table, values + 1, values + 2, values + 3, values + 4);
	if (rc >= 0 && inv && table) {
		memcpy(s->tables.base, inv, 16);
		memcpy(s->tables.base + 16, table, 16);
		uint64_t va = s->tables.va;
		memcpy(args[0], &va, 8);
		va += 16;
		memcpy(args[2], &va, 8);
		memcpy(args[1], values, 4);
		for (unsigned i = 1; i < 5; ++i)
			memcpy(args[i + 2], values + i, 4);
	}
	return media_done(f, s, rc);
}

static const char *const sws_names[] = {
	"libswscale.so.8", "libswscale.so.7", "libswscale.so.6", "libswscale.so.5", "libswscale.so", nullptr
};
static const c64_host_sym_desc sws_syms[] = {
	MEDIA_SIG("swscale_version", "u:"), MEDIA_SIG("swscale_configuration", "s:"),
	MEDIA_SIG("swscale_license", "s:"), MEDIA_SIG("sws_isSupportedInput", "i:i"),
	MEDIA_SIG("sws_isSupportedOutput", "i:i"), MEDIA_SIG("sws_isSupportedEndiannessConversion", "i:i"),
	MEDIA_SYM("sws_getContext", sws_get), MEDIA_SYM("sws_getCachedContext", sws_cached),
	MEDIA_SYM("sws_freeContext", sws_release), MEDIA_SYM("sws_scale", sws_run),
	MEDIA_SYM("sws_getCoefficients", sws_coefficients),
	MEDIA_SYM("sws_setColorspaceDetails", sws_set_colors),
	MEDIA_SYM("sws_getColorspaceDetails", sws_get_colors)
};
const c64_host_lib_desc c64_sws_lib = MEDIA_LIB("libswscale.so", sws_names, sws_syms);

/* libswresample */
enum { MAX_CHANNELS = 64 };
typedef struct {
	int order, channels;
	uint64_t mask, opaque;
} channel_layout;
static_assert(sizeof(channel_layout) == 24);

typedef struct {
	int format, channels;
} sample_spec;

typedef struct {
	media_object obj;
	sample_spec in, out;
	/* swr_set_channel_mapping retains its pointer through initialization. */
	int mapping[MAX_CHANNELS];
	void (*release)(void **);
} resampler;

static void destroy_resampler(media_object *obj) {
	resampler *s = (resampler *)obj;
	if (obj->host)
		s->release(&obj->host);
}

void c64_swr_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_SWR);
}

static resampler *swr_new(c64_vm *vm) {
	void *release = c64_media_symbol(&c64_swr_lib, "swr_free");
	if (!release)
		return nullptr;
	resampler *s = c64_media_create(vm, MEDIA_SWR, sizeof(*s), 0, destroy_resampler);
	if (s)
		memcpy(&s->release, &release, sizeof(release));
	return s;
}

static uint64_t swr_allocate(c64_native_frame *f, void *sym) {
	resampler *s = swr_new(f->vm);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, void *, void);
	s->obj.host = fn();
	if (!s->obj.host) {
		c64_media_delete(s);
		return media_result(f, 0);
	}
	return media_done(f, s, (int64_t)s->obj.key);
}

static bool swr_layout(c64_native_frame *f, uint64_t arg, bool modern, channel_layout *layout) {
	if (modern) {
		if (!media_read(f, arg, layout, sizeof(*layout)) || layout->order == 2 || layout->opaque ||
			layout->order < 0 || layout->order > 3)
			return false;
		if (layout->order == 1 && __builtin_popcountll(layout->mask) != layout->channels)
			return false;
	} else {
		layout->mask = arg;
		layout->channels = __builtin_popcountll(arg);
	}
	return layout->channels > 0 && layout->channels <= MAX_CHANNELS;
}

static uint64_t swr_options(c64_native_frame *f, void *sym, bool modern) {
	const uint64_t *x = f->ctx->x;
	channel_layout in = {0}, out = {0};
	uint64_t key = x[0];
	void *dst = nullptr;
	if (modern) {
		dst = c64_thunk_g2h(f, x[0], sizeof(key), true);
		if (!dst || !media_read(f, x[0], &key, sizeof(key)))
			return 0;
	}
	if (c64_thunk_read_arg(f, 8) || !swr_layout(f, x[1], modern, &out) ||
		!swr_layout(f, x[4], modern, &in) || (unsigned)x[2] > 11 || (unsigned)x[5] > 11)
		return 0;
	resampler *s = key ? c64_media_take(f->vm, MEDIA_SWR, key) : swr_new(f->vm);
	if (!s)
		return 0;
	int rc = 0;
	if (modern) {
		MEDIA_FN(fn, sym, int, void **, const channel_layout *, int, int, const channel_layout *,
				int, int, int, void *);
		rc = fn(&s->obj.host, &out, (int)x[2], (int)x[3], &in, (int)x[5], (int)x[6], (int)x[7], nullptr);
	} else {
		MEDIA_FN(fn, sym, void *, void *, int64_t, int, int, int64_t, int, int, int, void *);
		s->obj.host = fn(s->obj.host, (int64_t)out.mask, (int)x[2], (int)x[3], (int64_t)in.mask,
						(int)x[5], (int)x[6], (int)x[7], nullptr);
	}
	key = s->obj.host ? s->obj.key : 0;
	if (dst)
		memcpy(dst, &key, sizeof(key));
	if (key) {
		s->out = (sample_spec){(int)x[2], out.channels};
		s->in = (sample_spec){(int)x[5], in.channels};
		c64_media_put(s);
	} else {
		c64_media_delete(s);
	}
	return media_result(f, modern ? rc : (int64_t)key);
}

static uint64_t swr_opts(c64_native_frame *f, void *sym) {
	return swr_options(f, sym, false);
}

static uint64_t swr_opts2(c64_native_frame *f, void *sym) {
	return swr_options(f, sym, true);
}

static uint64_t swr_release(c64_native_frame *f, void *sym) {
	(void)sym;
	uint64_t key;
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], sizeof(key), true);
	if (!dst || !media_read(f, f->ctx->x[0], &key, sizeof(key)))
		return 0;
	if (key) {
		resampler *s = c64_media_take(f->vm, MEDIA_SWR, key);
		if (!s)
			return 0;
		c64_media_delete(s);
		memset(dst, 0, sizeof(key));
	}
	return media_result(f, 0);
}

static bool sample_planes(c64_native_frame *f, sample_spec spec, uint64_t addr, int n,
							bool write, uint8_t **planes) {
	static const unsigned bytes[] = {1, 2, 4, 4, 8, 1, 2, 4, 4, 8, 8, 8};
	bool planar = spec.format >= 5 && spec.format != 10;
	int count = planar ? spec.channels : 1;
	size_t size = (size_t)n * bytes[spec.format] * (planar ? 1u : (unsigned)spec.channels);
	uint64_t guest[MAX_CHANNELS];
	if (!media_read(f, addr, guest, sizeof(*guest) * (size_t)count))
		return false;
	for (int i = 0; i < count; ++i) {
		planes[i] = c64_thunk_g2h(f, guest[i], size, write);
		if (!planes[i])
			return false;
	}
	return true;
}

static uint64_t swr_run(c64_native_frame *f, void *sym) {
	const uint64_t *x = f->ctx->x;
	resampler *s = c64_media_take(f->vm, MEDIA_SWR, x[0]);
	if (!s)
		return 0;
	uint8_t *out[MAX_CHANNELS] = {0}, *in[MAX_CHANNELS] = {0};
	int out_n = (int)x[2], in_n = x[3] ? (int)x[4] : 0;
	if (!s->in.channels || out_n < 0 || in_n < 0 ||
		(out_n && !sample_planes(f, s->out, x[1], out_n, true, out)) ||
		(in_n && !sample_planes(f, s->in, x[3], in_n, false, in)))
		return media_miss(s);
	MEDIA_FN(fn, sym, int, void *, uint8_t **, int, const uint8_t **, int);
	return media_done(f, s, fn(s->obj.host, out_n ? out : nullptr, out_n,
								in_n ? (const uint8_t **)in : nullptr, in_n));
}

static uint64_t swr_mapping(c64_native_frame *f, void *sym) {
	resampler *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	if (!s)
		return 0;
	int map[MAX_CHANNELS], previous[MAX_CHANNELS];
	size_t n = (size_t)s->in.channels * sizeof(int);
	if (!n || !media_read(f, f->ctx->x[1], map, n))
		return media_miss(s);
	for (int i = 0; i < s->in.channels; ++i)
		if (map[i] < -1 || map[i] >= s->in.channels)
			return media_miss(s);
	MEDIA_FN(fn, sym, int, void *, const int *);
	memcpy(previous, s->mapping, n);
	memcpy(s->mapping, map, n);
	int rc = fn(s->obj.host, s->mapping);
	if (rc < 0)
		memcpy(s->mapping, previous, n);
	return media_done(f, s, rc);
}

static uint64_t swr_matrix(c64_native_frame *f, void *sym) {
	resampler *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	if (!s)
		return 0;
	int stride = (int)f->ctx->x[2];
	if (!s->in.channels || stride < s->in.channels || stride > INT_MAX / s->out.channels)
		return media_miss(s);
	size_t n = (size_t)((s->out.channels - 1) * stride + s->in.channels);
	const double *matrix = c64_thunk_g2h(f, f->ctx->x[1], n * sizeof(*matrix), false);
	if (!matrix)
		return media_miss(s);
	MEDIA_FN(fn, sym, int, void *, const double *, int);
	return media_done(f, s, fn(s->obj.host, matrix, stride));
}

static uint64_t swr_i0(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *);
	return s ? media_done(f, s, fn(s->host)) : 0;
}

static uint64_t swr_i1(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, int);
	return s ? media_done(f, s, fn(s->host, (int)f->ctx->x[1])) : 0;
}

static uint64_t swr_long(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int64_t, void *, int64_t);
	return s ? media_done(f, s, fn(s->host, (int64_t)f->ctx->x[1])) : 0;
}

static uint64_t swr_compensate(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	MEDIA_FN(fn, sym, int, void *, int, int);
	return s ? media_done(f, s, fn(s->host, (int)f->ctx->x[1], (int)f->ctx->x[2])) : 0;
}

static uint64_t swr_stop(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_SWR, f->ctx->x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, void, void *);
	fn(s->host);
	return media_done(f, s, 0);
}

static const char *const swr_names[] = {
	"libswresample.so.5", "libswresample.so.4", "libswresample.so.3", "libswresample.so", nullptr
};
static const c64_host_sym_desc swr_syms[] = {
	MEDIA_SIG("swresample_version", "u:"), MEDIA_SIG("swresample_configuration", "s:"),
	MEDIA_SIG("swresample_license", "s:"), MEDIA_SYM("swr_alloc", swr_allocate),
	MEDIA_SYM("swr_alloc_set_opts", swr_opts), MEDIA_SYM("swr_alloc_set_opts2", swr_opts2),
	MEDIA_SYM("swr_init", swr_i0), MEDIA_SYM("swr_is_initialized", swr_i0),
	MEDIA_SYM("swr_close", swr_stop), MEDIA_SYM("swr_free", swr_release),
	MEDIA_SYM("swr_convert", swr_run), MEDIA_SYM("swr_get_delay", swr_long),
	MEDIA_SYM("swr_get_out_samples", swr_i1), MEDIA_SYM("swr_next_pts", swr_long),
	MEDIA_SYM("swr_set_compensation", swr_compensate), MEDIA_SYM("swr_set_channel_mapping", swr_mapping),
	MEDIA_SYM("swr_set_matrix", swr_matrix), MEDIA_SYM("swr_drop_output", swr_i1),
	MEDIA_SYM("swr_inject_silence", swr_i1)
};
const c64_host_lib_desc c64_swr_lib = MEDIA_LIB("libswresample.so", swr_names, swr_syms);
