#define _GNU_SOURCE
#include "loader/graphics/internal.h"

const void *c64_gfx_read_buf(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned) {
	*owned = nullptr;
	if (!gaddr || !len)
		return nullptr;
	const void *direct = c64_thunk_g2h(f, gaddr, len, false);
	if (direct)
		return direct;
	if (len > C64_GFX_BOUNCE_MAX)
		return nullptr;
	void *tmp = malloc(len);
	if (!tmp)
		return nullptr;
	if (c64_vm_read(f->vm, gaddr, tmp, len, nullptr) != C64_OK) {
		free(tmp);
		return nullptr;
	}
	*owned = tmp;
	return tmp;
}

void *c64_gfx_write_begin(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned) {
	*owned = nullptr;
	if (!gaddr || !len)
		return nullptr;
	void *direct = c64_thunk_g2h(f, gaddr, len, true);
	if (direct)
		return direct;
	if (len > C64_GFX_BOUNCE_MAX)
		return nullptr;
	void *tmp = calloc(1, len);
	*owned = tmp;
	return tmp;
}

void c64_gfx_write_commit(c64_native_frame *f, uint64_t gaddr, size_t len, void *owned) {
	if (!owned)
		return;
	if (gaddr && len)
		(void)c64_vm_write(f->vm, gaddr, owned, len, nullptr);
	free(owned);
}

bool c64_gfx_read_cstr(c64_native_frame *f, uint64_t gaddr, char *buf, size_t cap,
							const char **out) {
	if (!gaddr) {
		*out = nullptr;
		return true;
	}
	const char *direct = c64_thunk_g2h(f, gaddr, 0, false);
	if (direct) {
		*out = direct;
		return true;
	}
	size_t n = 0;
	while (n + 1 < cap) {
		uint8_t b = 0;
		if (c64_vm_read(f->vm, gaddr + n, &b, 1, nullptr) != C64_OK)
			return false;
		buf[n++] = (char)b;
		if (!b) {
			*out = buf;
			return true;
		}
	}
	buf[cap - 1] = '\0';
	*out = buf;
	return true;
}

static bool gfx_read_egl_int_attribs(c64_native_frame *f, uint64_t gaddr, int32_t *buf, size_t max_n,
									const int32_t **out) {
	if (!gaddr) {
		*out = nullptr;
		return true;
	}
	size_t n = 0;
	while (n < max_n) {
		int32_t v = 0;
		if (c64_vm_read(f->vm, gaddr + (uint64_t)n * sizeof(int32_t), &v, sizeof(v), nullptr) !=
			C64_OK)
			return false;
		buf[n++] = v;
		if (v == C64_EGL_NONE) {
			*out = buf;
			return true;
		}
		if (n < max_n) {
			int32_t val = 0;
			if (c64_vm_read(f->vm, gaddr + (uint64_t)n * sizeof(int32_t), &val, sizeof(val),
							nullptr) != C64_OK)
				return false;
			buf[n++] = val;
		}
	}
	buf[max_n - 1] = C64_EGL_NONE;
	*out = buf;
	return true;
}

static bool gfx_read_egl_ptr_attribs(c64_native_frame *f, uint64_t gaddr, intptr_t *buf,
									size_t max_n, const intptr_t **out) {
	if (!gaddr) {
		*out = nullptr;
		return true;
	}
	size_t n = 0;
	while (n < max_n) {
		intptr_t v = 0;
		if (c64_vm_read(f->vm, gaddr + (uint64_t)n * sizeof(intptr_t), &v, sizeof(v), nullptr) !=
			C64_OK)
			return false;
		buf[n++] = v;
		if (v == (intptr_t)C64_EGL_NONE) {
			*out = buf;
			return true;
		}
		if (n < max_n) {
			intptr_t val = 0;
			if (c64_vm_read(f->vm, gaddr + (uint64_t)n * sizeof(intptr_t), &val, sizeof(val),
							nullptr) != C64_OK)
				return false;
			buf[n++] = val;
		}
	}
	buf[max_n - 1] = (intptr_t)C64_EGL_NONE;
	*out = buf;
	return true;
}

/* --- Host X11 + EGL + GLES Helper Handles (Dynamic dlopen, Zero Link Deps) --- */

typedef struct {
	int width, height;
	int xoffset;
	int format;
	char *data;
	int byte_order;
	int bitmap_unit;
	int bitmap_bit_order;
	int bitmap_pad;
	int depth;
	int bytes_per_line;
	int bits_per_pixel;
	unsigned long red_mask, green_mask, blue_mask;
	void *obdata;
	struct {
		void *create_image;
		int (*destroy_image)(void *);
	} f;
} host_ximage;

typedef struct {
	bool probed;
	void *x11_handle;
	void *(*x_open_display)(const char *);
	int (*x_close_display)(void *);
	int (*x_default_screen)(void *);
	void *(*x_default_visual)(void *, int);
	int (*x_default_depth)(void *, int);
	int (*x_get_geometry)(void *, unsigned long, unsigned long *, int *, int *, unsigned int *,
							unsigned int *, unsigned int *, unsigned int *);
	void *(*x_create_gc)(void *, unsigned long, unsigned long, void *);
	int (*x_free_gc)(void *, void *);
	host_ximage *(*x_create_image)(void *, void *, unsigned int, int, int, char *, unsigned int,
									unsigned int, int, int);
	int (*x_put_image)(void *, unsigned long, void *, host_ximage *, int, int, int, int,
						unsigned int, unsigned int);
	int (*x_flush)(void *);

	void *egl_handle;
	int32_t (*egl_get_error)(void);
	void *(*egl_create_pbuffer)(void *, void *, const int32_t *);
	uint32_t (*egl_destroy_surface)(void *, void *);
	uint32_t (*egl_make_current)(void *, void *, void *, void *);
	uint32_t (*egl_swap_buffers)(void *, void *);

	void *gles_handle;
	void (*gl_get_integerv)(uint32_t, int32_t *);
	void (*gl_bind_buffer)(uint32_t, uint32_t);
	void (*gl_pixel_storei)(uint32_t, int32_t);
	void (*gl_finish)(void);
	void (*gl_read_pixels)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *);
} gfx_host_api;

pthread_mutex_t c64_gfx_lock = PTHREAD_MUTEX_INITIALIZER;
static gfx_host_api gfx_api;

void c64_gfx_api_init_locked(void) {
	if (gfx_api.probed)
		return;
	gfx_api.probed = true;
	gfx_api.x11_handle = c64_dlopen("libX11.so.6");
	if (gfx_api.x11_handle) {
		void *s;
		s = c64_dlsym(gfx_api.x11_handle, "XOpenDisplay");
		memcpy(&gfx_api.x_open_display, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XCloseDisplay");
		memcpy(&gfx_api.x_close_display, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XDefaultScreen");
		memcpy(&gfx_api.x_default_screen, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XDefaultVisual");
		memcpy(&gfx_api.x_default_visual, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XDefaultDepth");
		memcpy(&gfx_api.x_default_depth, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XGetGeometry");
		memcpy(&gfx_api.x_get_geometry, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XCreateGC");
		memcpy(&gfx_api.x_create_gc, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XFreeGC");
		memcpy(&gfx_api.x_free_gc, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XCreateImage");
		memcpy(&gfx_api.x_create_image, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XPutImage");
		memcpy(&gfx_api.x_put_image, &s, sizeof(s));
		s = c64_dlsym(gfx_api.x11_handle, "XFlush");
		memcpy(&gfx_api.x_flush, &s, sizeof(s));
	}
	gfx_api.egl_handle = c64_dlopen("libEGL.so.1");
	if (!gfx_api.egl_handle)
		gfx_api.egl_handle = c64_dlopen("libEGL_pvr.so.0");
	if (gfx_api.egl_handle) {
		void *s;
		s = c64_dlsym(gfx_api.egl_handle, "eglGetError");
		memcpy(&gfx_api.egl_get_error, &s, sizeof(s));
		s = c64_dlsym(gfx_api.egl_handle, "eglCreatePbufferSurface");
		memcpy(&gfx_api.egl_create_pbuffer, &s, sizeof(s));
		s = c64_dlsym(gfx_api.egl_handle, "eglDestroySurface");
		memcpy(&gfx_api.egl_destroy_surface, &s, sizeof(s));
		s = c64_dlsym(gfx_api.egl_handle, "eglMakeCurrent");
		memcpy(&gfx_api.egl_make_current, &s, sizeof(s));
		s = c64_dlsym(gfx_api.egl_handle, "eglSwapBuffers");
		memcpy(&gfx_api.egl_swap_buffers, &s, sizeof(s));
	}
	gfx_api.gles_handle = c64_dlopen("libGLESv2.so.2");
	if (!gfx_api.gles_handle)
		gfx_api.gles_handle = c64_dlopen("libGLESv2.so");
	if (gfx_api.gles_handle) {
		void *s;
		s = c64_dlsym(gfx_api.gles_handle, "glGetIntegerv");
		memcpy(&gfx_api.gl_get_integerv, &s, sizeof(s));
		s = c64_dlsym(gfx_api.gles_handle, "glBindBuffer");
		memcpy(&gfx_api.gl_bind_buffer, &s, sizeof(s));
		s = c64_dlsym(gfx_api.gles_handle, "glPixelStorei");
		memcpy(&gfx_api.gl_pixel_storei, &s, sizeof(s));
		s = c64_dlsym(gfx_api.gles_handle, "glFinish");
		memcpy(&gfx_api.gl_finish, &s, sizeof(s));
		s = c64_dlsym(gfx_api.gles_handle, "glReadPixels");
		memcpy(&gfx_api.gl_read_pixels, &s, sizeof(s));
	}
}

int32_t c64_gfx_host_gl_get_int(uint32_t pname, int32_t fallback) {
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	void (*fn)(uint32_t, int32_t *) = gfx_api.gl_get_integerv;
	pthread_mutex_unlock(&c64_gfx_lock);
	if (!fn)
		return fallback;
	int32_t v = fallback;
	fn(pname, &v);
	return v;
}

/* --- X11 Display Bridge & Virtual-X11 PowerVR Pbuffer Surface Bridge --- */

typedef struct {
	uint64_t guest_native;
	void *host_x11;
	void *egl_dpy;
} egl_dpy_entry;

typedef struct {
	bool in_use;
	void *guest_surf; /* Surface handle returned to guest (original win surf or pbuf). */
	void *egl_dpy;
	void *egl_cfg;
	void *host_x11;
	unsigned long xid;
	bool pbuffer_bridge;
	void *pbuffer;
	unsigned int width, height;
	void *gc;
	uint8_t *rgba_buf;
	uint8_t *ximg_buf;
	size_t buf_cap;
} egl_surf_entry;

static egl_dpy_entry egl_dpys[C64_EGL_DPY_MAX];
static unsigned egl_dpy_count;
static egl_surf_entry egl_surfs[C64_EGL_SURF_MAX];

static void *get_or_open_host_x11_locked(uint64_t guest_native) {
	c64_gfx_api_init_locked();
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].guest_native == guest_native && egl_dpys[i].host_x11)
			return egl_dpys[i].host_x11;
	if (!gfx_api.x_open_display)
		return nullptr;
	const char *dname = getenv("DISPLAY");
	if (!dname || !*dname)
		return nullptr;
	return gfx_api.x_open_display(dname);
}

static void record_egl_dpy_locked(uint64_t guest_native, void *host_x11, void *egl_dpy) {
	if (!egl_dpy)
		return;
	for (unsigned i = 0; i < egl_dpy_count; ++i) {
		if (egl_dpys[i].egl_dpy == egl_dpy) {
			if (!egl_dpys[i].host_x11 && host_x11)
				egl_dpys[i].host_x11 = host_x11;
			return;
		}
	}
	if (egl_dpy_count < C64_EGL_DPY_MAX)
		egl_dpys[egl_dpy_count++] = (egl_dpy_entry){guest_native, host_x11, egl_dpy};
}

static void *find_host_x11_for_egl_dpy_locked(void *egl_dpy) {
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].egl_dpy == egl_dpy && egl_dpys[i].host_x11)
			return egl_dpys[i].host_x11;
	return get_or_open_host_x11_locked(0);
}

static egl_surf_entry *find_surf_locked(void *guest_surf) {
	if (!guest_surf)
		return nullptr;
	for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i)
		if (egl_surfs[i].in_use && egl_surfs[i].guest_surf == guest_surf)
			return &egl_surfs[i];
	return nullptr;
}

static void surf_free_buffers(egl_surf_entry *s) {
	free(s->rgba_buf);
	free(s->ximg_buf);
	s->rgba_buf = nullptr;
	s->ximg_buf = nullptr;
	s->buf_cap = 0;
}

static bool surf_ensure_buffers(egl_surf_entry *s, unsigned int w, unsigned int h) {
	if (!w || !h || w > 16384u || h > 16384u)
		return false;
	size_t need = (size_t)w * (size_t)h * 4u;
	if (need <= s->buf_cap && s->rgba_buf && s->ximg_buf)
		return true;
	uint8_t *r = malloc(need);
	uint8_t *x = malloc(need);
	if (!r || !x) {
		free(r);
		free(x);
		return false;
	}
	free(s->rgba_buf);
	free(s->ximg_buf);
	s->rgba_buf = r;
	s->ximg_buf = x;
	s->buf_cap = need;
	return true;
}

static bool query_x11_geom_locked(void *host_x11, unsigned long xid, unsigned int *w,
									unsigned int *h) {
	*w = 256;
	*h = 256;
	if (!host_x11 || !xid || !gfx_api.x_get_geometry)
		return false;
	unsigned long root = 0;
	int gx = 0, gy = 0;
	unsigned int gw = 0, gh = 0, bw = 0, depth = 0;
	if (!gfx_api.x_get_geometry(host_x11, xid, &root, &gx, &gy, &gw, &gh, &bw, &depth))
		return false;
	*w = gw ? gw : 1u;
	*h = gh ? gh : 1u;
	return true;
}

static bool promote_surf_to_pbuffer_locked(egl_surf_entry *s) {
	c64_gfx_api_init_locked();
	if (!s || !gfx_api.egl_create_pbuffer || !s->egl_dpy || !s->egl_cfg)
		return false;
	unsigned int w = 256, h = 256;
	(void)query_x11_geom_locked(s->host_x11, s->xid, &w, &h);
	int32_t pb_attr[] = {C64_EGL_WIDTH, (int32_t)w, C64_EGL_HEIGHT, (int32_t)h, C64_EGL_NONE};
	void *pb = gfx_api.egl_create_pbuffer(s->egl_dpy, s->egl_cfg, pb_attr);
	if (!pb)
		return false;
	if (s->pbuffer && gfx_api.egl_destroy_surface)
		gfx_api.egl_destroy_surface(s->egl_dpy, s->pbuffer);
	s->pbuffer = pb;
	s->width = w;
	s->height = h;
	s->pbuffer_bridge = true;
	return true;
}

static uint64_t thunk_egl_get_display(c64_native_frame *f, void *host_sym) {
	uint64_t guest_dpy = f->ctx->x[0];
	void *(*fn)(void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *host_x11 = nullptr;
	void *arg = nullptr;
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	if (guest_dpy != 0) {
		host_x11 = get_or_open_host_x11_locked(guest_dpy);
		arg = host_x11;
	} else if (getenv("DISPLAY")) {
		host_x11 = get_or_open_host_x11_locked(0);
	}
	pthread_mutex_unlock(&c64_gfx_lock);

	void *edpy = fn(arg);
	if (!edpy && arg)
		edpy = fn(nullptr);
	pthread_mutex_lock(&c64_gfx_lock);
	record_egl_dpy_locked(guest_dpy, host_x11, edpy);
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = (uint64_t)(uintptr_t)edpy;
	return 1;
}

static uint64_t egl_get_platform_display_common(c64_native_frame *f, void *host_sym, bool ptr_attr) {
	uint32_t platform = (uint32_t)f->ctx->x[0];
	uint64_t guest_dpy = f->ctx->x[1];
	uint64_t attr_g = f->ctx->x[2];
	intptr_t pbuf[128];
	int32_t ibuf[128];
	const void *attrs = nullptr;
	if (ptr_attr) {
		const intptr_t *pa = nullptr;
		if (!gfx_read_egl_ptr_attribs(f, attr_g, pbuf, 128, &pa))
			return 0;
		attrs = pa;
	} else {
		const int32_t *ia = nullptr;
		if (!gfx_read_egl_int_attribs(f, attr_g, ibuf, 128, &ia))
			return 0;
		attrs = ia;
	}

	void *host_x11 = nullptr;
	void *native_arg = (void *)(uintptr_t)guest_dpy;
	if (platform == C64_EGL_PLATFORM_X11_EXT) {
		pthread_mutex_lock(&c64_gfx_lock);
		host_x11 = get_or_open_host_x11_locked(guest_dpy);
		pthread_mutex_unlock(&c64_gfx_lock);
		native_arg = host_x11;
	} else if (platform == C64_EGL_PLATFORM_SURFACELESS_MESA) {
		native_arg = nullptr;
	}

	void *(*fn)(uint32_t, void *, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *edpy = fn(platform, native_arg, attrs);
	pthread_mutex_lock(&c64_gfx_lock);
	record_egl_dpy_locked(guest_dpy, host_x11, edpy);
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = (uint64_t)(uintptr_t)edpy;
	return 1;
}

static uint64_t thunk_egl_get_platform_display(c64_native_frame *f, void *host_sym) {
	return egl_get_platform_display_common(f, host_sym, true);
}

static uint64_t thunk_egl_get_platform_display_ext(c64_native_frame *f, void *host_sym) {
	return egl_get_platform_display_common(f, host_sym, false);
}

static uint64_t egl_create_win_surf_common(c64_native_frame *f, void *host_sym, bool is_platform,
											bool ptr_attr) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	uint64_t win_arg = f->ctx->x[2];
	uint64_t attr_g = f->ctx->x[3];

	unsigned long xid = (unsigned long)win_arg;
	if (is_platform && win_arg) {
		/* eglCreatePlatformWindowSurface* passes a pointer to native Window XID. */
		uint64_t tmp = 0;
		if (c64_vm_read(f->vm, win_arg, &tmp, sizeof(tmp), nullptr) == C64_OK)
			xid = (unsigned long)tmp;
	}
	intptr_t pbuf[128];
	int32_t ibuf[128];
	const void *attrs = nullptr;
	if (ptr_attr) {
		const intptr_t *pa = nullptr;
		if (!gfx_read_egl_ptr_attribs(f, attr_g, pbuf, 128, &pa))
			return 0;
		attrs = pa;
	} else {
		const int32_t *ia = nullptr;
		if (!gfx_read_egl_int_attribs(f, attr_g, ibuf, 128, &ia))
			return 0;
		attrs = ia;
	}

	void *surf = nullptr;
	if (is_platform) {
		void *(*fn)(void *, void *, void *, const void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		unsigned long xid_local = xid;
		surf = fn(edpy, cfg, &xid_local, attrs);
	} else {
		void *(*fn)(void *, void *, unsigned long, const void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		surf = fn(edpy, cfg, xid, attrs);
	}

	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	void *host_x11 = find_host_x11_for_egl_dpy_locked(edpy);
	if (!surf && host_x11 && xid && gfx_api.egl_create_pbuffer) {
		/* Immediate Pbuffer fallback if native window surface creation failed. */
		unsigned int w = 256, h = 256;
		(void)query_x11_geom_locked(host_x11, xid, &w, &h);
		int32_t pb_attr[] = {C64_EGL_WIDTH, (int32_t)w, C64_EGL_HEIGHT, (int32_t)h, C64_EGL_NONE};
		surf = gfx_api.egl_create_pbuffer(edpy, cfg, pb_attr);
		if (surf) {
			for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
				if (!egl_surfs[i].in_use) {
					egl_surfs[i] = (egl_surf_entry){
						.in_use = true,
						.guest_surf = surf,
						.egl_dpy = edpy,
						.egl_cfg = cfg,
						.host_x11 = host_x11,
						.xid = xid,
						.pbuffer_bridge = true,
						.pbuffer = surf,
						.width = w,
						.height = h,
					};
					break;
				}
			}
		}
	} else if (surf && xid) {
		for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
			if (!egl_surfs[i].in_use) {
				egl_surfs[i] = (egl_surf_entry){
					.in_use = true,
					.guest_surf = surf,
					.egl_dpy = edpy,
					.egl_cfg = cfg,
					.host_x11 = host_x11,
					.xid = xid,
				};
				break;
			}
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = (uint64_t)(uintptr_t)surf;
	return 1;
}

static uint64_t thunk_egl_create_window_surface(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, false, false);
}
static uint64_t thunk_egl_create_platform_window_surface(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, true, true);
}
static uint64_t thunk_egl_create_platform_window_surface_ext(c64_native_frame *f, void *host_sym) {
	return egl_create_win_surf_common(f, host_sym, true, false);
}

static uint64_t thunk_egl_make_current(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *draw = (void *)(uintptr_t)f->ctx->x[1];
	void *read = (void *)(uintptr_t)f->ctx->x[2];
	void *ctx = (void *)(uintptr_t)f->ctx->x[3];

	void *real_draw = draw;
	void *real_read = read;
	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *sd = find_surf_locked(draw);
	egl_surf_entry *sr = find_surf_locked(read);
	if (sd && sd->pbuffer_bridge && sd->pbuffer)
		real_draw = sd->pbuffer;
	if (sr && sr->pbuffer_bridge && sr->pbuffer)
		real_read = sr->pbuffer;
	pthread_mutex_unlock(&c64_gfx_lock);

	uint32_t (*fn)(void *, void *, void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, real_draw, real_read, ctx);
	if (!ok && draw) {
		/* On virtual X11 servers (e.g. TigerVNC without DRI2/DRI3 backings for
			PowerVR), eglMakeCurrent fails with EGL_BAD_MATCH on an X11 window
			surface while hardware Pbuffers render cleanly on the GPU. Promote
			transparently to a GPU Pbuffer and blit on eglSwapBuffers. */
		pthread_mutex_lock(&c64_gfx_lock);
		c64_gfx_api_init_locked();
		int32_t err = gfx_api.egl_get_error ? gfx_api.egl_get_error() : C64_EGL_BAD_MATCH;
		sd = find_surf_locked(draw);
		if (err == C64_EGL_BAD_MATCH && sd && !sd->pbuffer_bridge &&
			promote_surf_to_pbuffer_locked(sd)) {
			real_draw = sd->pbuffer;
			real_read = (read == draw) ? sd->pbuffer : real_read;
			pthread_mutex_unlock(&c64_gfx_lock);
			ok = fn(edpy, real_draw, real_read, ctx);
		} else {
			pthread_mutex_unlock(&c64_gfx_lock);
		}
	}
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t egl_swap_common(c64_native_frame *f, void *host_sym, bool with_damage) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];

	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	egl_surf_entry *s = find_surf_locked(surf);
	if (!s || !s->pbuffer_bridge) {
		pthread_mutex_unlock(&c64_gfx_lock);
		if (with_damage) {
			uint64_t rects_g = f->ctx->x[2];
			int32_t nrects = (int32_t)f->ctx->x[3];
			void *owned = nullptr;
			const int32_t *rects =
				(rects_g && nrects > 0)
					? c64_gfx_read_buf(f, rects_g, (size_t)nrects * 4u * sizeof(int32_t), &owned)
					: nullptr;
			uint32_t (*fn)(void *, void *, const int32_t *, int32_t);
			memcpy(&fn, &host_sym, sizeof(fn));
			f->ctx->x[0] = fn(edpy, surf, rects, nrects);
			free(owned);
			return 1;
		}
		uint32_t (*fn)(void *, void *);
		memcpy(&fn, &host_sym, sizeof(fn));
		f->ctx->x[0] = fn(edpy, surf);
		return 1;
	}

	unsigned int w = s->width, h = s->height;
	if (gfx_api.gl_finish)
		gfx_api.gl_finish();
	if (gfx_api.gl_read_pixels && gfx_api.x_create_image && gfx_api.x_put_image && s->host_x11 &&
		s->xid && surf_ensure_buffers(s, w, h)) {
		int32_t prev_pbo = 0, prev_align = 4, prev_row = 0, prev_skip_r = 0, prev_skip_p = 0;
		if (gfx_api.gl_get_integerv) {
			gfx_api.gl_get_integerv(C64_GL_PIXEL_PACK_BUFFER_BINDING, &prev_pbo);
			gfx_api.gl_get_integerv(C64_GL_PACK_ALIGNMENT, &prev_align);
			gfx_api.gl_get_integerv(C64_GL_PACK_ROW_LENGTH, &prev_row);
			gfx_api.gl_get_integerv(C64_GL_PACK_SKIP_ROWS, &prev_skip_r);
			gfx_api.gl_get_integerv(C64_GL_PACK_SKIP_PIXELS, &prev_skip_p);
		}
		if (prev_pbo && gfx_api.gl_bind_buffer)
			gfx_api.gl_bind_buffer(C64_GL_PIXEL_PACK_BUFFER, 0);
		if (gfx_api.gl_pixel_storei) {
			if (prev_align != 4)
				gfx_api.gl_pixel_storei(C64_GL_PACK_ALIGNMENT, 4);
			if (prev_row)
				gfx_api.gl_pixel_storei(C64_GL_PACK_ROW_LENGTH, 0);
			if (prev_skip_r)
				gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_ROWS, 0);
			if (prev_skip_p)
				gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_PIXELS, 0);
		}
		gfx_api.gl_read_pixels(0, 0, (int32_t)w, (int32_t)h, C64_GL_RGBA, C64_GL_UNSIGNED_BYTE,
								s->rgba_buf);
		if (gfx_api.gl_pixel_storei) {
			if (prev_align != 4)
				gfx_api.gl_pixel_storei(C64_GL_PACK_ALIGNMENT, prev_align);
			if (prev_row)
				gfx_api.gl_pixel_storei(C64_GL_PACK_ROW_LENGTH, prev_row);
			if (prev_skip_r)
				gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_ROWS, prev_skip_r);
			if (prev_skip_p)
				gfx_api.gl_pixel_storei(C64_GL_PACK_SKIP_PIXELS, prev_skip_p);
		}
		if (prev_pbo && gfx_api.gl_bind_buffer)
			gfx_api.gl_bind_buffer(C64_GL_PIXEL_PACK_BUFFER, (uint32_t)prev_pbo);
		/* Vertical flip (GL bottom-up -> X11 top-down) + RGBA -> BGRA/XRGB. */
		size_t stride = (size_t)w * 4u;
		for (unsigned int row = 0; row < h; ++row) {
			const uint8_t *src = s->rgba_buf + (size_t)(h - 1u - row) * stride;
			uint8_t *dst = s->ximg_buf + (size_t)row * stride;
			for (unsigned int col = 0; col < w; ++col) {
				dst[col * 4u + 0u] = src[col * 4u + 2u]; /* B */
				dst[col * 4u + 1u] = src[col * 4u + 1u]; /* G */
				dst[col * 4u + 2u] = src[col * 4u + 0u]; /* R */
				dst[col * 4u + 3u] = src[col * 4u + 3u]; /* A */
			}
		}
		if (!s->gc && gfx_api.x_create_gc)
			s->gc = gfx_api.x_create_gc(s->host_x11, s->xid, 0, nullptr);
		if (s->gc) {
			int scr = gfx_api.x_default_screen ? gfx_api.x_default_screen(s->host_x11) : 0;
			void *vis = gfx_api.x_default_visual ? gfx_api.x_default_visual(s->host_x11, scr) : nullptr;
			unsigned int depth =
				gfx_api.x_default_depth ? (unsigned int)gfx_api.x_default_depth(s->host_x11, scr)
										: 24u;
			host_ximage *ximg = gfx_api.x_create_image(s->host_x11, vis, depth, 2 /* ZPixmap */, 0,
														(char *)s->ximg_buf, w, h, 32, (int)stride);
			if (ximg) {
				gfx_api.x_put_image(s->host_x11, s->xid, s->gc, ximg, 0, 0, 0, 0, w, h);
				ximg->data = nullptr;
				if (ximg->f.destroy_image)
					ximg->f.destroy_image(ximg);
				if (gfx_api.x_flush)
					gfx_api.x_flush(s->host_x11);
			}
		}
	}
	/* Auto-resize Pbuffer if the guest X11 window changed dimensions. */
	unsigned int nw = w, nh = h;
	if (query_x11_geom_locked(s->host_x11, s->xid, &nw, &nh) && (nw != w || nh != h)) {
		void *old_pb = s->pbuffer;
		if (promote_surf_to_pbuffer_locked(s) && gfx_api.egl_make_current && old_pb) {
			void *(*get_ctx)(void) = nullptr;
			void *cs = c64_dlsym(gfx_api.egl_handle, "eglGetCurrentContext");
			memcpy(&get_ctx, &cs, sizeof(cs));
			void *cur_ctx = get_ctx ? get_ctx() : nullptr;
			if (cur_ctx)
				gfx_api.egl_make_current(edpy, s->pbuffer, s->pbuffer, cur_ctx);
		}
	}
	pthread_mutex_unlock(&c64_gfx_lock);
	f->ctx->x[0] = 1;
	return 1;
}

static uint64_t thunk_egl_swap_buffers(c64_native_frame *f, void *host_sym) {
	return egl_swap_common(f, host_sym, false);
}
static uint64_t thunk_egl_swap_buffers_damage(c64_native_frame *f, void *host_sym) {
	return egl_swap_common(f, host_sym, true);
}

static uint64_t thunk_egl_destroy_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	uint32_t (*fn)(void *, void *);
	memcpy(&fn, &host_sym, sizeof(fn));

	void *extra_pb = nullptr;
	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = find_surf_locked(surf);
	if (s) {
		if (s->pbuffer && s->pbuffer != s->guest_surf)
			extra_pb = s->pbuffer;
		if (s->gc && s->host_x11 && gfx_api.x_free_gc)
			gfx_api.x_free_gc(s->host_x11, s->gc);
		surf_free_buffers(s);
		*s = (egl_surf_entry){0};
	}
	pthread_mutex_unlock(&c64_gfx_lock);

	if (extra_pb)
		fn(edpy, extra_pb);
	f->ctx->x[0] = fn(edpy, surf);
	return 1;
}

static uint64_t thunk_egl_get_current_surface(c64_native_frame *f, void *host_sym) {
	int32_t readdraw = (int32_t)f->ctx->x[0];
	void *(*fn)(int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *surf = fn(readdraw);
	if (surf) {
		pthread_mutex_lock(&c64_gfx_lock);
		for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
			if (egl_surfs[i].in_use && egl_surfs[i].pbuffer_bridge &&
				egl_surfs[i].pbuffer == surf) {
				surf = egl_surfs[i].guest_surf;
				break;
			}
		}
		pthread_mutex_unlock(&c64_gfx_lock);
	}
	f->ctx->x[0] = (uint64_t)(uintptr_t)surf;
	return 1;
}

static uint64_t thunk_egl_query_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *surf = (void *)(uintptr_t)f->ctx->x[1];
	int32_t attr = (int32_t)f->ctx->x[2];
	uint64_t val_g = f->ctx->x[3];

	pthread_mutex_lock(&c64_gfx_lock);
	egl_surf_entry *s = find_surf_locked(surf);
	if (s && s->pbuffer_bridge && s->pbuffer)
		surf = s->pbuffer;
	pthread_mutex_unlock(&c64_gfx_lock);

	int32_t val = 0;
	uint32_t (*fn)(void *, void *, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, surf, attr, &val);
	if (ok && val_g)
		(void)c64_vm_write(f->vm, val_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

/* High-VA-safe EGL setup/query marshallers (attrib lists & output ints). */
static uint64_t thunk_egl_initialize(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	uint64_t maj_g = f->ctx->x[1], min_g = f->ctx->x[2];
	int32_t maj = 0, min = 0;
	uint32_t (*fn)(void *, int32_t *, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, maj_g ? &maj : nullptr, min_g ? &min : nullptr);
	if (ok) {
		if (maj_g)
			(void)c64_vm_write(f->vm, maj_g, &maj, sizeof(maj), nullptr);
		if (min_g)
			(void)c64_vm_write(f->vm, min_g, &min, sizeof(min), nullptr);
	}
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_choose_config(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!gfx_read_egl_int_attribs(f, f->ctx->x[1], abuf, 128, &attribs))
		return 0;
	uint64_t cfgs_g = f->ctx->x[2];
	int32_t cfg_sz = (int32_t)f->ctx->x[3];
	uint64_t num_g = f->ctx->x[4];
	void *owned = nullptr;
	void **cfgs =
		(cfgs_g && cfg_sz > 0)
			? c64_gfx_write_begin(f, cfgs_g, (size_t)cfg_sz * sizeof(void *), &owned)
			: nullptr;
	if (cfgs_g && cfg_sz > 0 && !cfgs)
		return 0;
	int32_t num = 0;
	uint32_t (*fn)(void *, const int32_t *, void **, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, attribs, cfgs, cfg_sz, num_g ? &num : nullptr);
	if (owned)
		c64_gfx_write_commit(f, cfgs_g,
						(ok && num > 0 ? (size_t)num : 0u) * sizeof(void *), owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_get_configs(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	uint64_t cfgs_g = f->ctx->x[1];
	int32_t cfg_sz = (int32_t)f->ctx->x[2];
	uint64_t num_g = f->ctx->x[3];
	void *owned = nullptr;
	void **cfgs =
		(cfgs_g && cfg_sz > 0)
			? c64_gfx_write_begin(f, cfgs_g, (size_t)cfg_sz * sizeof(void *), &owned)
			: nullptr;
	if (cfgs_g && cfg_sz > 0 && !cfgs)
		return 0;
	int32_t num = 0;
	uint32_t (*fn)(void *, void **, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, cfgs, cfg_sz, num_g ? &num : nullptr);
	if (owned)
		c64_gfx_write_commit(f, cfgs_g,
						(ok && num > 0 ? (size_t)num : 0u) * sizeof(void *), owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_get_attrib_i32(c64_native_frame *f, void *host_sym) {
	void *a0 = (void *)(uintptr_t)f->ctx->x[0];
	void *a1 = (void *)(uintptr_t)f->ctx->x[1];
	int32_t attr = (int32_t)f->ctx->x[2];
	uint64_t out_g = f->ctx->x[3];
	int32_t val = 0;
	uint32_t (*fn)(void *, void *, int32_t, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(a0, a1, attr, &val);
	if (ok && out_g)
		(void)c64_vm_write(f->vm, out_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_create_context(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	void *share = (void *)(uintptr_t)f->ctx->x[2];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!gfx_read_egl_int_attribs(f, f->ctx->x[3], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, void *, void *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, cfg, share, attribs);
	return 1;
}

static uint64_t thunk_egl_create_pbuffer_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!gfx_read_egl_int_attribs(f, f->ctx->x[2], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, void *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, cfg, attribs);
	return 1;
}

static uint64_t thunk_egl_create_image(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *ctx = (void *)(uintptr_t)f->ctx->x[1];
	uint32_t target = (uint32_t)f->ctx->x[2];
	void *buf = (void *)(uintptr_t)f->ctx->x[3];
	intptr_t abuf[128];
	const intptr_t *attribs = nullptr;
	if (!gfx_read_egl_ptr_attribs(f, f->ctx->x[4], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, void *, uint32_t, void *, const intptr_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, ctx, target, buf, attribs);
	return 1;
}

static uint64_t thunk_egl_create_image_khr(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *ctx = (void *)(uintptr_t)f->ctx->x[1];
	uint32_t target = (uint32_t)f->ctx->x[2];
	void *buf = (void *)(uintptr_t)f->ctx->x[3];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!gfx_read_egl_int_attribs(f, f->ctx->x[4], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, void *, uint32_t, void *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, ctx, target, buf, attribs);
	return 1;
}


uint64_t c64_thunk_egl_get_proc_addr(c64_native_frame *f, void *host_sym) {
	char nbuf[256];
	const char *name = nullptr;
	if (!c64_gfx_read_cstr(f, f->ctx->x[0], nbuf, sizeof(nbuf), &name) || !name)
		return 0;
	void *(*fn)(const char *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *resolved = fn(name);
	if (!resolved) {
		f->ctx->x[0] = 0;
		return 1;
	}
	const c64_host_sym_desc *desc = c64_graphics_find_gl_sym(name);
	if (!desc)
		desc = c64_graphics_find_egl_sym(name);
	if (!desc) {
		/* Unknown extension: return 0 so caller treats extension as unavailable
			rather than jumping into host RV64 code from AArch64 guest. */
		f->ctx->x[0] = 0;
		return 1;
	}
	f->ctx->x[0] = c64_thunk_alloc_dynamic_stub(f->vm, resolved, desc);
	return 1;
}


/* --- libEGL.so / libEGL.so.1 Descriptor Table --- */

static const char *const libegl_names[] = {"libEGL.so.1", "libEGL_pvr.so.0", "libEGL.so", nullptr};
static const c64_host_sym_desc egl_syms[] = {
	{"eglGetError", "i:", nullptr, false},
	{"eglGetDisplay", nullptr, thunk_egl_get_display, false},
	{"eglGetPlatformDisplay", nullptr, thunk_egl_get_platform_display, false},
	{"eglGetPlatformDisplayEXT", nullptr, thunk_egl_get_platform_display_ext, false},
	{"eglInitialize", nullptr, thunk_egl_initialize, false},
	{"eglTerminate", "u:l", nullptr, false},
	{"eglQueryString", "s:li", nullptr, false},
	{"eglGetConfigs", nullptr, thunk_egl_get_configs, false},
	{"eglChooseConfig", nullptr, thunk_egl_choose_config, false},
	{"eglGetConfigAttrib", nullptr, thunk_egl_get_attrib_i32, false},
	{"eglCreateWindowSurface", nullptr, thunk_egl_create_window_surface, false},
	{"eglCreatePlatformWindowSurface", nullptr, thunk_egl_create_platform_window_surface, false},
	{"eglCreatePlatformWindowSurfaceEXT", nullptr, thunk_egl_create_platform_window_surface_ext, false},
	{"eglCreatePbufferSurface", nullptr, thunk_egl_create_pbuffer_surface, false},
	{"eglCreatePixmapSurface", "l:lllp", nullptr, false},
	{"eglCreatePlatformPixmapSurface", "l:lllp", nullptr, false},
	{"eglCreatePlatformPixmapSurfaceEXT", "l:lllp", nullptr, false},
	{"eglDestroySurface", nullptr, thunk_egl_destroy_surface, false},
	{"eglQuerySurface", nullptr, thunk_egl_query_surface, false},
	{"eglBindAPI", "u:u", nullptr, false},
	{"eglQueryAPI", "u:", nullptr, false},
	{"eglWaitClient", "u:", nullptr, false},
	{"eglReleaseThread", "u:", nullptr, false},
	{"eglSurfaceAttrib", "u:llii", nullptr, false},
	{"eglBindTexImage", "u:lli", nullptr, false},
	{"eglReleaseTexImage", "u:lli", nullptr, false},
	{"eglSwapInterval", "u:li", nullptr, false},
	{"eglCreateContext", nullptr, thunk_egl_create_context, false},
	{"eglDestroyContext", "u:ll", nullptr, false},
	{"eglMakeCurrent", nullptr, thunk_egl_make_current, false},
	{"eglGetCurrentContext", "l:", nullptr, false},
	{"eglGetCurrentSurface", nullptr, thunk_egl_get_current_surface, false},
	{"eglGetCurrentDisplay", "l:", nullptr, false},
	{"eglQueryContext", nullptr, thunk_egl_get_attrib_i32, false},
	{"eglWaitGL", "u:", nullptr, false},
	{"eglWaitNative", "u:i", nullptr, false},
	{"eglSwapBuffers", nullptr, thunk_egl_swap_buffers, false},
	{"eglSwapBuffersWithDamageKHR", nullptr, thunk_egl_swap_buffers_damage, false},
	{"eglSwapBuffersWithDamageEXT", nullptr, thunk_egl_swap_buffers_damage, false},
	{"eglCopyBuffers", "u:lll", nullptr, false},
	{"eglCreateImage", nullptr, thunk_egl_create_image, false},
	{"eglCreateImageKHR", nullptr, thunk_egl_create_image_khr, false},
	{"eglDestroyImage", "u:ll", nullptr, false},
	{"eglDestroyImageKHR", "u:ll", nullptr, false},
	{"eglCreateSync", "l:lup", nullptr, false},
	{"eglCreateSyncKHR", "l:lup", nullptr, false},
	{"eglDestroySync", "u:ll", nullptr, false},
	{"eglDestroySyncKHR", "u:ll", nullptr, false},
	{"eglClientWaitSync", "i:llil", nullptr, false},
	{"eglClientWaitSyncKHR", "i:llil", nullptr, false},
	{"eglWaitSync", "u:lli", nullptr, false},
	{"eglWaitSyncKHR", "i:lli", nullptr, false},
	{"eglGetSyncAttrib", "u:lliw", nullptr, false},
	{"eglGetSyncAttribKHR", "u:lliw", nullptr, false},
	{"eglQueryDevicesEXT", "u:iww", nullptr, false},
	{"eglQueryDeviceStringEXT", "s:li", nullptr, false},
	{"eglQueryDisplayAttribEXT", "u:liw", nullptr, false},
	{"eglSetDamageRegionKHR", "u:llpi", nullptr, false},
	{"eglGetProcAddress", nullptr, c64_thunk_egl_get_proc_addr, false},
};


static const char *const libgles2_names[] = {"libGLESv2.so.2", "libGLESv2.so", nullptr};
static const char *const libgl_names[] = {"libGL.so.1", "libGL.so", nullptr};
static const char *const libvulkan_names[] = {"libvulkan.so.1", "libvulkan.so", nullptr};

const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name) {
	for (size_t i = 0; i < sizeof(egl_syms) / sizeof(*egl_syms); ++i)
		if (!strcmp(egl_syms[i].name, name))
			return &egl_syms[i];
	return nullptr;
}

void *c64_gfx_gles_dlsym(const char *name) {
	return gfx_api.gles_handle ? c64_dlsym(gfx_api.gles_handle, name) : nullptr;
}

const c64_host_lib_desc *c64_graphics_lib_descs(size_t *count) {
	static c64_host_lib_desc graphics_libs[4];
	static bool initialized = false;
	if (!initialized) {
		size_t gl_n = 0, vk_n = 0;
		const c64_host_sym_desc *gl = c64_graphics_gl_syms(&gl_n);
		const c64_host_sym_desc *vk = c64_graphics_vk_syms(&vk_n);
		graphics_libs[0] = (c64_host_lib_desc){
			"libEGL.so", libegl_names, egl_syms, sizeof(egl_syms) / sizeof(*egl_syms)};
		graphics_libs[1] = (c64_host_lib_desc){"libGLESv2.so", libgles2_names, gl, gl_n};
		graphics_libs[2] = (c64_host_lib_desc){"libGL.so.1", libgl_names, gl, gl_n};
		graphics_libs[3] = (c64_host_lib_desc){"libvulkan.so.1", libvulkan_names, vk, vk_n};
		initialized = true;
	}
	if (count)
		*count = sizeof(graphics_libs) / sizeof(*graphics_libs);
	return graphics_libs;
}
