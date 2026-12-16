#include "bridge/thunk/thunk_media.h"
#include <errno.h>
#include <stdlib.h>

/* LP64 public ABI. Address slots hold host pointers only in private shadows.
	SONAME 6 has one T.35 record and no count, shifting the private tail. */
typedef struct {
	int threads, delay, grain, operating_point, layers;
	unsigned frame_limit;
	uint64_t alloc_cookie, alloc, release, log_cookie, log;
	int strict, invisible, filters, frame_type;
	uint8_t reserved[16];
} dav_settings;

typedef struct {
	int64_t timestamp, duration, offset;
	size_t size;
	uint64_t user_data, user_ref;
} dav_props;

typedef struct {
	uint64_t data;
	size_t size;
	uint64_t ref;
	dav_props props;
} dav_data;

typedef struct {
	uint8_t country, extension;
	size_t size;
	uint64_t payload;
} dav_t35;

typedef struct {
	uint64_t seq, frame, planes[3];
	ptrdiff_t stride[2];
	int w, h, layout, bpc;
	dav_props props;
	uint64_t light, display, t35;
	union {
		struct {
			size_t count;
			uint64_t reserved[4], refs[5], reserved_refs[4], ref, allocator_data;
		} v7;
		struct {
			uint64_t reserved[4], refs[5], reserved_refs[4], ref, allocator_data;
		} v6;
	};
} dav_picture;

static_assert(sizeof(dav_settings) == 96 && offsetof(dav_settings, alloc) == 32 &&
			offsetof(dav_settings, release) == 40 && offsetof(dav_settings, log) == 56);
static_assert(sizeof(dav_props) == 48 && sizeof(dav_data) == 72 && offsetof(dav_data, props) == 24);
static_assert(sizeof(dav_t35) == 24 && offsetof(dav_t35, payload) == 16);
static_assert(sizeof(dav_picture) == 272 && offsetof(dav_picture, planes) == 16 &&
			offsetof(dav_picture, stride) == 40 && offsetof(dav_picture, w) == 56 &&
			offsetof(dav_picture, props) == 72 && offsetof(dav_picture, light) == 120 &&
			offsetof(dav_picture, t35) == 136 && offsetof(dav_picture, v7.count) == 144 &&
			offsetof(dav_picture, v7.refs) == 184 && offsetof(dav_picture, v7.ref) == 256 &&
			offsetof(dav_picture, v7.allocator_data) == 264 && offsetof(dav_picture, v6.ref) == 248);

typedef struct {
	media_object obj;
	const c64_host_lib_desc *lib;
	void (*close)(void **);
	void (*unref)(dav_picture *);
} dav_context;

typedef struct {
	media_object obj;
	const c64_host_lib_desc *lib;
	media_buffer buffer;
	uint64_t guest;
	dav_data data;
	void (*unref)(dav_data *);
} dav_packet;

typedef struct {
	media_object obj;
	media_buffer buffer;
	dav_picture picture;
	void (*unref)(dav_picture *);
} dav_output;

static const c64_host_lib_desc *library(void *sym, const char *name) {
	return c64_media_symbol(&c64_dav1d_lib, name) == sym ? &c64_dav1d_lib : &c64_dav1d6_lib;
}

static void destroy_context(media_object *obj) {
	dav_context *s = (dav_context *)obj;
	if (obj->host)
		s->close(&obj->host);
}

static void destroy_packet(media_object *obj) {
	dav_packet *p = (dav_packet *)obj;
	c64_media_unmap(obj->vm, &p->buffer);
	if (p->data.ref)
		p->unref(&p->data);
}

static void destroy_output(media_object *obj) {
	dav_output *p = (dav_output *)obj;
	c64_media_unmap(obj->vm, &p->buffer);
	if (p->unref)
		p->unref(&p->picture);
}

void c64_dav1d_cleanup(c64_vm *vm) {
	c64_media_clear(vm, MEDIA_PICTURE);
	c64_media_clear(vm, MEDIA_DATA);
	c64_media_clear(vm, MEDIA_DAV);
}

static uint64_t dav_defaults(c64_native_frame *f, void *sym) {
	dav_settings settings = {0};
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], sizeof(settings), true);
	if (!dst)
		return 0;
	MEDIA_FN(fn, sym, void, dav_settings *);
	fn(&settings);
	/* Zero denotes the native defaults. Never return host function pointers. */
	settings.alloc_cookie = settings.alloc = settings.release = 0;
	settings.log_cookie = settings.log = 0;
	memcpy(dst, &settings, sizeof(settings));
	return media_result(f, 0);
}

static uint64_t dav_open(c64_native_frame *f, void *sym) {
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], 8, true);
	dav_settings settings;
	if (!dst || !media_read(f, f->ctx->x[1], &settings, sizeof(settings)) ||
		settings.alloc || settings.release || settings.log || settings.alloc_cookie || settings.log_cookie)
		return 0;
	const c64_host_lib_desc *lib = library(sym, "dav1d_open");
	void *defaults = c64_media_symbol(lib, "dav1d_default_settings");
	void *close = c64_media_symbol(lib, "dav1d_close");
	void *unref = c64_media_symbol(lib, "dav1d_picture_unref");
	if (!defaults || !close || !unref)
		return 0;
	dav_settings native = {0};
	MEDIA_FN(init, defaults, void, dav_settings *);
	init(&native);
	settings.alloc = native.alloc;
	settings.release = native.release;
	settings.log = native.log;
	dav_context *s = c64_media_create(f->vm, MEDIA_DAV, sizeof(*s), 0, destroy_context);
	if (!s)
		return 0;
	s->lib = lib;
	memcpy(&s->close, &close, sizeof(close));
	memcpy(&s->unref, &unref, sizeof(unref));
	MEDIA_FN(fn, sym, int, void **, const dav_settings *);
	int rc = fn(&s->obj.host, &settings);
	if (rc < 0) {
		c64_media_delete(s);
		return media_result(f, rc);
	}
	memcpy(dst, &s->obj.key, 8);
	return media_done(f, s, rc);
}

static uint64_t dav_close(c64_native_frame *f, void *sym) {
	(void)sym;
	uint64_t key;
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], 8, true);
	if (!dst || !media_read(f, f->ctx->x[0], &key, 8))
		return 0;
	if (key) {
		dav_context *s = c64_media_take(f->vm, MEDIA_DAV, key);
		if (!s)
			return 0;
		c64_media_delete(s);
		memset(dst, 0, 8);
	}
	return media_result(f, 0);
}

static uint64_t dav_flush(c64_native_frame *f, void *sym) {
	media_object *s = c64_media_take(f->vm, MEDIA_DAV, f->ctx->x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, void, void *);
	fn(s->host);
	return media_done(f, s, 0);
}

static uint64_t dav_flags(c64_native_frame *f, void *sym) {
	void *dst = c64_thunk_g2h(f, f->ctx->x[1], 4, true);
	if (!dst)
		return 0;
	media_object *s = c64_media_take(f->vm, MEDIA_DAV, f->ctx->x[0]);
	if (!s)
		return 0;
	unsigned flags = 0;
	MEDIA_FN(fn, sym, int, void *, unsigned *);
	int rc = fn(s->host, &flags);
	if (!rc)
		memcpy(dst, &flags, 4);
	return media_done(f, s, rc);
}

static uint64_t dav_error_props(c64_native_frame *f, void *sym) {
	dav_props props = {0};
	void *dst = c64_thunk_g2h(f, f->ctx->x[1], sizeof(props), true);
	if (!dst)
		return 0;
	media_object *s = c64_media_take(f->vm, MEDIA_DAV, f->ctx->x[0]);
	if (!s)
		return 0;
	MEDIA_FN(fn, sym, int, void *, dav_props *);
	int rc = fn(s->host, &props);
	if (!rc) {
		props.user_data = props.user_ref = 0;
		memcpy(dst, &props, sizeof(props));
	}
	return media_done(f, s, rc);
}

/* dav1d can retain bitstream data on worker threads. It also places the
	reference object immediately after the data in a native allocation. Give
	the guest dedicated pages and snapshot them at ownership transfer. */
static void free_wrapped(const uint8_t *data, void *cookie) {
	(void)data;
	free(cookie);
}

static uint64_t dav_data_new(c64_native_frame *f, void *sym, bool wrap) {
	const uint64_t *x = f->ctx->x;
	size_t len = x[wrap ? 2 : 1];
	if ((wrap && x[3]) || len > SIZE_MAX - 64 || len > f->vm->limit || !len ||
		!c64_thunk_g2h(f, x[0], sizeof(dav_data), true))
		return 0;
	const void *src = wrap ? c64_thunk_g2h(f, x[1], len, false) : nullptr;
	if (wrap && !src)
		return 0;
	const c64_host_lib_desc *lib = library(sym, wrap ? "dav1d_data_wrap" : "dav1d_data_create");
	void *unref = c64_media_symbol(lib, "dav1d_data_unref");
	if (!unref)
		return 0;
	dav_packet *p = c64_media_create(f->vm, MEDIA_DATA, sizeof(*p), 0, destroy_packet);
	if (!p)
		return 0;
	p->lib = lib;
	memcpy(&p->unref, &unref, sizeof(unref));
	int rc = 0;
	if (wrap) {
		uint8_t *copy = malloc(len);
		if (copy) {
			memcpy(copy, src, len);
			MEDIA_FN(fn, sym, int, dav_data *, const uint8_t *, size_t, typeof(&free_wrapped), void *);
			rc = fn(&p->data, copy, len, free_wrapped, copy);
			if (rc < 0)
				free(copy);
		} else {
			rc = -ENOMEM;
		}
		p->guest = x[1];
	} else {
		MEDIA_FN(fn, sym, uint8_t *, dav_data *, size_t);
		if (!fn(&p->data, len) || !c64_media_map(f->vm, &p->buffer, len, true))
			rc = -ENOMEM;
		p->guest = p->buffer.va;
	}
	void *dst = c64_thunk_g2h(f, x[0], sizeof(dav_data), true);
	if (rc < 0 || !dst) {
		c64_media_delete(p);
		return media_result(f, wrap ? (rc < 0 ? rc : -EFAULT) : 0);
	}
	dav_data guest = p->data;
	guest.data = p->guest;
	guest.ref = p->obj.key;
	guest.props.user_data = guest.props.user_ref = 0;
	memcpy(dst, &guest, sizeof(guest));
	return media_done(f, p, wrap ? 0 : (int64_t)p->guest);
}

static uint64_t dav_create(c64_native_frame *f, void *sym) {
	return dav_data_new(f, sym, false);
}

static uint64_t dav_wrap(c64_native_frame *f, void *sym) {
	return dav_data_new(f, sym, true);
}

static const dav_props empty_props = {.timestamp = INT64_MIN, .offset = -1};

static uint64_t dav_unref_data(c64_native_frame *f, void *sym) {
	(void)sym;
	dav_data guest;
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], sizeof(guest), true);
	if (!dst || !media_read(f, f->ctx->x[0], &guest, sizeof(guest)) ||
		guest.props.user_ref || guest.props.user_data)
		return 0;
	dav_packet *p = c64_media_take(f->vm, MEDIA_DATA, guest.ref);
	if (!p && (guest.ref || guest.data))
		return 0;
	guest = (dav_data){.props = empty_props};
	memcpy(dst, &guest, sizeof(guest));
	if (p)
		c64_media_delete(p);
	return media_result(f, 0);
}

static uint64_t dav_send(c64_native_frame *f, void *sym) {
	dav_data guest;
	void *dst = c64_thunk_g2h(f, f->ctx->x[1], sizeof(guest), true);
	if (!dst || !media_read(f, f->ctx->x[1], &guest, sizeof(guest)) ||
		guest.props.user_data || guest.props.user_ref)
		return 0;
	dav_context *s = c64_media_take(f->vm, MEDIA_DAV, f->ctx->x[0]);
	if (!s)
		return 0;
	dav_packet *p = c64_media_take(f->vm, MEDIA_DATA, guest.ref);
	if (!p || p->lib != s->lib || guest.data != p->guest || guest.size > p->data.size ||
		!media_read(f, guest.data, (void *)(uintptr_t)p->data.data, guest.size)) {
		c64_media_put(p);
		return media_miss(s);
	}
	dav_data input = p->data;
	input.size = guest.size;
	input.props = guest.props;
	MEDIA_FN(fn, sym, int, void *, dav_data *);
	int rc = fn(s->obj.host, &input);
	if (rc == 0) {
		p->data = (dav_data){0};
		guest = (dav_data){.props = empty_props};
		memcpy(dst, &guest, sizeof(guest));
		c64_media_delete(p);
	} else {
		c64_media_put(p);
	}
	return media_done(f, s, rc);
}

/* Plan the entire guest picture first, then populate one page-isolated
	mapping. Only active pixels are copied, never allocator padding. */
static bool picture_space(size_t *size, size_t bytes, uint64_t *offset) {
	*offset = *size;
	if (bytes > SIZE_MAX - *size - 63)
		return false;
	*size += (bytes + 63) & ~(size_t)63;
	return true;
}

static bool map_picture(dav_output *out, bool old, dav_picture *guest) {
	const dav_picture *p = &out->picture;
	if (p->w <= 0 || p->h <= 0 || p->layout < 0 || p->layout > 3 ||
		(p->bpc != 8 && p->bpc != 10 && p->bpc != 12))
		return false;
	guest->w = p->w;
	guest->h = p->h;
	guest->layout = p->layout;
	guest->bpc = p->bpc;
	guest->props = p->props;
	guest->props.user_data = guest->props.user_ref = 0;
	memcpy(guest->stride, p->stride, sizeof(p->stride));
	size_t size = 0, rows[3], widths[3];
	unsigned n = p->layout ? 3u : 1u;
	for (unsigned i = 0; i < n; ++i) {
		bool half_w = i && p->layout != 3;
		bool half_h = i && p->layout == 1;
		rows[i] = ((size_t)p->h + half_h) >> half_h;
		widths[i] = (((size_t)p->w + half_w) >> half_w) * (p->bpc == 8 ? 1u : 2u);
		ptrdiff_t step = p->stride[i != 0];
		if (!p->planes[i] || step <= 0 || (size_t)step < widths[i] ||
			rows[i] > SIZE_MAX / (size_t)step ||
			!picture_space(&size, rows[i] * (size_t)step, &guest->planes[i]))
			return false;
	}
	/* Public LP64 header sizes from the corresponding dav1d ABI. */
	const size_t bytes[] = {old ? 1484u : 808u, old ? 1680u : 1152u, old ? 8u : 4u, 24};
	const uint64_t sources[] = {p->seq, p->frame, p->light, p->display};
	uint64_t *fields[] = {&guest->seq, &guest->frame, &guest->light, &guest->display};
	for (unsigned i = 0; i < 4; ++i)
		if (sources[i] && !picture_space(&size, bytes[i], fields[i]))
			return false;
	const dav_t35 *records = (const dav_t35 *)(uintptr_t)p->t35;
	size_t count = records ? (old ? 1 : p->v7.count) : 0;
	if (count > SIZE_MAX / sizeof(*records) ||
		!picture_space(&size, count * sizeof(*records), &guest->t35))
		return false;
	size_t payload = size;
	for (size_t i = 0; i < count; ++i) {
		uint64_t off;
		if ((records[i].size && !records[i].payload) || !picture_space(&size, records[i].size, &off))
			return false;
	}
	media_buffer *b = &out->buffer;
	if (!c64_media_map(out->obj.vm, b, size, true))
		return false;
	for (unsigned i = 0; i < n; ++i) {
		size_t step = (size_t)p->stride[i != 0];
		const uint8_t *src = (const uint8_t *)(uintptr_t)p->planes[i];
		uint8_t *dst = b->base + guest->planes[i];
		for (size_t y = 0; y < rows[i]; ++y)
			memcpy(dst + step * y, src + step * y, widths[i]);
		guest->planes[i] += b->va;
	}
	for (unsigned i = 0; i < 4; ++i) {
		if (sources[i]) {
			memcpy(b->base + *fields[i], (const void *)(uintptr_t)sources[i], bytes[i]);
			*fields[i] += b->va;
		}
	}
	dav_t35 *dest = (dav_t35 *)(void *)(b->base + guest->t35);
	guest->t35 = count ? b->va + guest->t35 : 0;
	for (size_t i = 0; i < count; ++i) {
		dest[i].country = records[i].country;
		dest[i].extension = records[i].extension;
		dest[i].size = records[i].size;
		if (records[i].size) {
			memcpy(b->base + payload, (const void *)(uintptr_t)records[i].payload, records[i].size);
			dest[i].payload = b->va + payload;
			payload += (records[i].size + 63) & ~(size_t)63;
		}
	}
	if (old)
		guest->v6.ref = out->obj.key;
	else {
		guest->v7.count = count;
		guest->v7.ref = out->obj.key;
	}
	return true;
}

static uint64_t dav_get(c64_native_frame *f, void *sym) {
	dav_context *s = c64_media_take(f->vm, MEDIA_DAV, f->ctx->x[0]);
	if (!s)
		return 0;
	bool old = s->lib == &c64_dav1d6_lib;
	size_t size = old ? 264 : 272;
	uint64_t addr = f->ctx->x[1];
	if (!c64_thunk_g2h(f, addr, size, true))
		return media_miss(s);
	dav_output *out = c64_media_create(f->vm, MEDIA_PICTURE, sizeof(*out), 0, destroy_output);
	if (!out)
		return media_done(f, s, -ENOMEM);
	MEDIA_FN(fn, sym, int, void *, dav_picture *);
	int rc = fn(s->obj.host, &out->picture);
	if (!rc) {
		out->unref = s->unref;
		dav_picture guest = {0};
		if (map_picture(out, old, &guest)) {
			void *dst = c64_thunk_g2h(f, addr, size, true);
			if (dst) {
				memcpy(dst, &guest, size);
				c64_media_put(out);
				return media_done(f, s, 0);
			}
			rc = -EFAULT;
		} else {
			rc = -ENOMEM;
		}
	}
	c64_media_delete(out);
	return media_done(f, s, rc);
}

static uint64_t dav_unref_picture(c64_native_frame *f, void *sym) {
	bool old = library(sym, "dav1d_picture_unref") == &c64_dav1d6_lib;
	size_t size = old ? 264 : 272;
	dav_picture guest = {0};
	void *dst = c64_thunk_g2h(f, f->ctx->x[0], size, true);
	if (!dst || !media_read(f, f->ctx->x[0], &guest, size))
		return 0;
	uint64_t key = old ? guest.v6.ref : guest.v7.ref;
	dav_output *out = c64_media_take(f->vm, MEDIA_PICTURE, key);
	if (!out && (key || guest.planes[0]))
		return 0;
	guest = (dav_picture){.props = empty_props};
	memcpy(dst, &guest, size);
	if (out)
		c64_media_delete(out);
	return media_result(f, 0);
}

static const char *const dav_names[] = {"libdav1d.so.7", "libdav1d.so", nullptr};
static const char *const dav6_names[] = {"libdav1d.so.6", nullptr};
static const c64_host_sym_desc dav_syms[] = {
	MEDIA_SIG("dav1d_version", "s:"), MEDIA_SYM("dav1d_default_settings", dav_defaults),
	MEDIA_SYM("dav1d_open", dav_open), MEDIA_SYM("dav1d_close", dav_close),
	MEDIA_SYM("dav1d_flush", dav_flush), MEDIA_SYM("dav1d_send_data", dav_send),
	MEDIA_SYM("dav1d_get_picture", dav_get), MEDIA_SYM("dav1d_data_create", dav_create),
	MEDIA_SYM("dav1d_data_wrap", dav_wrap), MEDIA_SYM("dav1d_data_unref", dav_unref_data),
	MEDIA_SYM("dav1d_picture_unref", dav_unref_picture), MEDIA_SYM("dav1d_get_event_flags", dav_flags),
	MEDIA_SYM("dav1d_get_decode_error_data_props", dav_error_props)
};
const c64_host_lib_desc c64_dav1d_lib = MEDIA_LIB("libdav1d.so", dav_names, dav_syms);
const c64_host_lib_desc c64_dav1d6_lib = MEDIA_LIB("libdav1d.so.6", dav6_names, dav_syms);
