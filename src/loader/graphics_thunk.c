#define _GNU_SOURCE
#include "loader/graphics/internal.h"
#include <stdio.h>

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

bool c64_gfx_read_egl_int_attribs(c64_native_frame *f, uint64_t gaddr, int32_t *buf, size_t max_n,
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

bool c64_gfx_read_egl_ptr_attribs(c64_native_frame *f, uint64_t gaddr, intptr_t *buf, size_t max_n,
								const intptr_t **out) {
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

/* --- Host X11 / MIT-SHM / EGL / GLES Helper Handles (Dynamic dlopen, Zero Link Deps) --- */

pthread_mutex_t c64_gfx_lock = PTHREAD_MUTEX_INITIALIZER;
c64_gfx_host_api c64_gfx_api;
static bool gfx_api_ready;
static int gfx_trace_state; /* 0=unchecked, 1=on, 2=all, -1=off */

static int gfx_trace_level(void) {
	int s = __atomic_load_n(&gfx_trace_state, __ATOMIC_RELAXED);
	if (s == 0) {
		const char *v = getenv("CRAFT64_GFX_TRACE");
		if (v && (!strcmp(v, "2") || !strcmp(v, "all")))
			s = 2;
		else if (v && (!strcmp(v, "1") || !strcmp(v, "true")))
			s = 1;
		else
			s = -1;
		__atomic_store_n(&gfx_trace_state, s, __ATOMIC_RELAXED);
	}
	return s;
}

bool c64_gfx_trace_enabled(void) {
	return gfx_trace_level() > 0;
}

bool c64_gfx_trace_all(void) {
	return gfx_trace_level() >= 2;
}

void c64_gfx_api_init_locked(void) {
	if (c64_gfx_api.probed)
		return;
	c64_gfx_api.probed = true;
	c64_gfx_api.x11_handle = c64_dlopen("libX11.so.6");
	if (c64_gfx_api.x11_handle) {
		void *s;
		s = c64_dlsym(c64_gfx_api.x11_handle, "XOpenDisplay");
		memcpy(&c64_gfx_api.x_open_display, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XCloseDisplay");
		memcpy(&c64_gfx_api.x_close_display, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XDefaultScreen");
		memcpy(&c64_gfx_api.x_default_screen, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XDefaultVisual");
		memcpy(&c64_gfx_api.x_default_visual, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XVisualIDFromVisual");
		memcpy(&c64_gfx_api.x_visual_id_from_visual, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XMatchVisualInfo");
		memcpy(&c64_gfx_api.x_match_visual_info, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XGetVisualInfo");
		memcpy(&c64_gfx_api.x_get_visual_info, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XFree");
		memcpy(&c64_gfx_api.x_free, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XDefaultDepth");
		memcpy(&c64_gfx_api.x_default_depth, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XGetGeometry");
		memcpy(&c64_gfx_api.x_get_geometry, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XGetWindowAttributes");
		memcpy(&c64_gfx_api.x_get_window_attributes, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XCreateGC");
		memcpy(&c64_gfx_api.x_create_gc, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XFreeGC");
		memcpy(&c64_gfx_api.x_free_gc, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XCreateImage");
		memcpy(&c64_gfx_api.x_create_image, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XPutImage");
		memcpy(&c64_gfx_api.x_put_image, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XFlush");
		memcpy(&c64_gfx_api.x_flush, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XSelectInput");
		memcpy(&c64_gfx_api.x_select_input, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XPending");
		memcpy(&c64_gfx_api.x_pending, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XNextEvent");
		memcpy(&c64_gfx_api.x_next_event, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XSync");
		memcpy(&c64_gfx_api.x_sync, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XDefaultRootWindow");
		memcpy(&c64_gfx_api.x_default_root_window, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XCreateSimpleWindow");
		memcpy(&c64_gfx_api.x_create_simple_window, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XStoreName");
		memcpy(&c64_gfx_api.x_store_name, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XMapWindow");
		memcpy(&c64_gfx_api.x_map_window, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.x11_handle, "XDestroyWindow");
		memcpy(&c64_gfx_api.x_destroy_window, &s, sizeof(s));
	}
	c64_gfx_api.xext_handle = c64_dlopen("libXext.so.6");
	if (c64_gfx_api.xext_handle) {
		void *s;
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmGetEventBase");
		memcpy(&c64_gfx_api.xshm_event_base, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmQueryExtension");
		memcpy(&c64_gfx_api.xshm_query_ext, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmCreateImage");
		memcpy(&c64_gfx_api.xshm_create_image, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmAttach");
		memcpy(&c64_gfx_api.xshm_attach, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmDetach");
		memcpy(&c64_gfx_api.xshm_detach, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.xext_handle, "XShmPutImage");
		memcpy(&c64_gfx_api.xshm_put_image, &s, sizeof(s));
	}
	c64_gfx_api.egl_handle = c64_dlopen("libEGL.so.1");
	if (!c64_gfx_api.egl_handle)
		c64_gfx_api.egl_handle = c64_dlopen("libEGL_pvr.so.0");
	if (c64_gfx_api.egl_handle) {
		void *s;
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetError");
		memcpy(&c64_gfx_api.egl_get_error, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetPlatformDisplay");
		memcpy(&c64_gfx_api.egl_get_platform_display, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglInitialize");
		memcpy(&c64_gfx_api.egl_initialize, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetConfigs");
		memcpy(&c64_gfx_api.egl_get_configs, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetConfigAttrib");
		memcpy(&c64_gfx_api.egl_get_config_attrib, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglQueryString");
		memcpy(&c64_gfx_api.egl_query_string, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglCreatePbufferSurface");
		memcpy(&c64_gfx_api.egl_create_pbuffer, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglDestroySurface");
		memcpy(&c64_gfx_api.egl_destroy_surface, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglMakeCurrent");
		memcpy(&c64_gfx_api.egl_make_current, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetCurrentContext");
		memcpy(&c64_gfx_api.egl_get_current_context, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglGetCurrentSurface");
		memcpy(&c64_gfx_api.egl_get_current_surface, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.egl_handle, "eglSwapBuffers");
		memcpy(&c64_gfx_api.egl_swap_buffers, &s, sizeof(s));
	}
	c64_gfx_api.gles_handle = c64_dlopen("libGLESv2.so.2");
	if (!c64_gfx_api.gles_handle)
		c64_gfx_api.gles_handle = c64_dlopen("libGLESv2.so");
	if (c64_gfx_api.gles_handle) {
		void *s;
		s = c64_dlsym(c64_gfx_api.gles_handle, "glGetError");
		memcpy(&c64_gfx_api.gl_get_error, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glGetString");
		memcpy(&c64_gfx_api.gl_get_string, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glGetIntegerv");
		memcpy(&c64_gfx_api.gl_get_integerv, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glBindBuffer");
		memcpy(&c64_gfx_api.gl_bind_buffer, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glBindFramebuffer");
		memcpy(&c64_gfx_api.gl_bind_framebuffer, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glPixelStorei");
		memcpy(&c64_gfx_api.gl_pixel_storei, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glFinish");
		memcpy(&c64_gfx_api.gl_finish, &s, sizeof(s));
		s = c64_dlsym(c64_gfx_api.gles_handle, "glReadPixels");
		memcpy(&c64_gfx_api.gl_read_pixels, &s, sizeof(s));
	}
	__atomic_store_n(&gfx_api_ready, true, __ATOMIC_RELEASE);
}

int32_t c64_gfx_host_gl_get_int(uint32_t pname, int32_t fallback) {
	if (!__atomic_load_n(&gfx_api_ready, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&c64_gfx_lock);
		c64_gfx_api_init_locked();
		pthread_mutex_unlock(&c64_gfx_lock);
	}
	void (*fn)(uint32_t, int32_t *) = c64_gfx_api.gl_get_integerv;
	if (!fn)
		return fallback;
	int32_t v = fallback;
	fn(pname, &v);
	return v;
}

/* --- X11 Display Bridge & Auto-Surfaceless PowerVR Hardware EGL --- */

typedef struct {
	void *cfg;
	int32_t vis_id;
} egl_cfg_vis;

typedef struct {
	uint64_t guest_native;
	void *host_x11;
	void *egl_dpy;
	bool surfaceless;
	bool vis32_probed;
	int32_t vis32[16];
	unsigned vis32_count;
	egl_cfg_vis cfg_vis[64];
	unsigned cfg_vis_count;
	unsigned rgba_nomsaa_idx;
	unsigned rgba_msaa_idx;
	bool x11_kept_default_rgba;
} egl_dpy_entry;

static egl_dpy_entry egl_dpys[C64_EGL_DPY_MAX];
static unsigned egl_dpy_count;

static egl_dpy_entry *find_egl_dpy_locked(void *egl_dpy) {
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].egl_dpy == egl_dpy)
			return &egl_dpys[i];
	return nullptr;
}

static void probe_x11_vis32_locked(egl_dpy_entry *d, void *hx) {
	if (!d || d->vis32_probed || !hx)
		return;
	d->vis32_probed = true;
	int scr = c64_gfx_api.x_default_screen ? c64_gfx_api.x_default_screen(hx) : 0;
	if (c64_gfx_api.x_get_visual_info && c64_gfx_api.x_free) {
		c64_host_xvisual_info tpl = {.screen = scr, .depth = 32, .c_class = 4 /* TrueColor */};
		int n = 0;
		/* VisualScreenMask(0x2) | VisualDepthMask(0x4) | VisualClassMask(0x8) */
		c64_host_xvisual_info *list = c64_gfx_api.x_get_visual_info(hx, 0x2L | 0x4L | 0x8L, &tpl, &n);
		if (list) {
			for (int i = 0; i < n && d->vis32_count < 16; ++i) {
				int32_t vid = (int32_t)list[i].visualid;
				bool dup = false;
				for (unsigned j = 0; j < d->vis32_count; ++j)
					if (d->vis32[j] == vid)
						dup = true;
				if (!dup && vid)
					d->vis32[d->vis32_count++] = vid;
			}
			c64_gfx_api.x_free(list);
		}
	}
	if (!d->vis32_count && c64_gfx_api.x_match_visual_info) {
		c64_host_xvisual_info vi = {0};
		if (c64_gfx_api.x_match_visual_info(hx, scr, 32, 4, &vi) && vi.visualid)
			d->vis32[d->vis32_count++] = (int32_t)vi.visualid;
	}
}

static bool is_vis32_locked(const egl_dpy_entry *d, int32_t vid) {
	if (!d || !vid)
		return false;
	for (unsigned i = 0; i < d->vis32_count; ++i)
		if (d->vis32[i] == vid)
			return true;
	return false;
}

static int32_t assign_rgba_vis32_locked(egl_dpy_entry *d, void *cfg, int32_t samples,
										int32_t host_val) {
	if (!d || !d->vis32_count)
		return host_val;
	for (unsigned i = 0; i < d->cfg_vis_count; ++i)
		if (d->cfg_vis[i].cfg == cfg)
			return d->cfg_vis[i].vis_id;
	int32_t chosen = host_val;
	if (!d->surfaceless && !d->x11_kept_default_rgba && samples == 0 && host_val != 0) {
		/* Keep one native 24-bit RGBA8888 config for 24-bit X11 windows, and spread
			the remaining RGBA8888 configs across 32-bit TrueColor visuals. */
		d->x11_kept_default_rgba = true;
		chosen = host_val;
	} else if (samples == 0) {
		chosen = d->vis32[d->rgba_nomsaa_idx % d->vis32_count];
		++d->rgba_nomsaa_idx;
	} else {
		unsigned base = d->vis32_count > 3u ? 3u : 0u;
		chosen = d->vis32[(base + d->rgba_msaa_idx) % d->vis32_count];
		++d->rgba_msaa_idx;
	}
	if (d->cfg_vis_count < 64)
		d->cfg_vis[d->cfg_vis_count++] = (egl_cfg_vis){cfg, chosen};
	return chosen;
}

static void *get_or_open_host_x11_locked(uint64_t guest_native) {
	static bool default_x11_failed;
	c64_gfx_api_init_locked();
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].guest_native == guest_native && egl_dpys[i].host_x11)
			return egl_dpys[i].host_x11;
	if (guest_native == 0 && default_x11_failed)
		return nullptr;
	if (!c64_gfx_api.x_open_display)
		return nullptr;
	const char *dname = getenv("DISPLAY");
	if (!dname || !*dname)
		return nullptr;
	void *hx = c64_gfx_api.x_open_display(dname);
	if (!hx && guest_native == 0)
		default_x11_failed = true;
	return hx;
}

static void record_egl_dpy_locked(uint64_t guest_native, void *host_x11, void *egl_dpy,
									bool surfaceless) {
	if (!egl_dpy)
		return;
	for (unsigned i = 0; i < egl_dpy_count; ++i) {
		if (egl_dpys[i].egl_dpy == egl_dpy) {
			if (!egl_dpys[i].host_x11 && host_x11)
				egl_dpys[i].host_x11 = host_x11;
			if (surfaceless)
				egl_dpys[i].surfaceless = true;
			return;
		}
	}
	if (egl_dpy_count < C64_EGL_DPY_MAX)
		egl_dpys[egl_dpy_count++] = (egl_dpy_entry){
			.guest_native = guest_native,
			.host_x11 = host_x11,
			.egl_dpy = egl_dpy,
			.surfaceless = surfaceless,
		};
}

bool c64_gfx_is_surfaceless_dpy_locked(void *egl_dpy) {
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].egl_dpy == egl_dpy)
			return egl_dpys[i].surfaceless;
	return false;
}

/* Guest-visible visual IDs can be synthetic. Only use a real ARGB visual
	with a window config compatible with the guest's existing EGL context. */
void *c64_gfx_argb_config_locked(void *dpy, void *cfg, unsigned long visual) {
	uint32_t (*get)(void *, void *, int32_t, int32_t *) = c64_gfx_api.egl_get_config_attrib;
	if (!get || !visual || !cfg)
		return nullptr;
	int32_t id, alpha;
	if (!get(dpy, cfg, C64_EGL_ALPHA_SIZE, &alpha) || alpha != 8 ||
		!get(dpy, cfg, C64_EGL_NATIVE_VISUAL_ID, &id))
		return nullptr;
	if ((unsigned long)id == visual)
		return cfg;
	void *configs[256];
	int32_t count = 0;
	if (!c64_gfx_api.egl_get_configs || !c64_gfx_api.egl_get_configs(dpy, configs, 256, &count))
		return nullptr;
	static const int32_t attrs[] = {
		0x303F, /* COLOR_BUFFER_TYPE */
		0x3024, 0x3023, 0x3022, C64_EGL_ALPHA_SIZE, /* RGBA */
		0x3025, 0x3026, /* DEPTH_SIZE, STENCIL_SIZE */
		0x3032, C64_EGL_SAMPLES, C64_EGL_RENDERABLE_TYPE,
	};
	for (int32_t i = 0; i < count; ++i) {
		int32_t type;
		if (!get(dpy, configs[i], C64_EGL_NATIVE_VISUAL_ID, &id) || (unsigned long)id != visual ||
			!get(dpy, configs[i], C64_EGL_SURFACE_TYPE, &type) || !(type & C64_EGL_WINDOW_BIT))
			continue;
		bool match = true;
		for (size_t j = 0; j < sizeof(attrs) / sizeof(*attrs); ++j) {
			int32_t a, b;
			if (!get(dpy, cfg, attrs[j], &a) || !get(dpy, configs[i], attrs[j], &b) || a != b) {
				match = false;
				break;
			}
		}
		if (match)
			return configs[i];
	}
	return nullptr;
}

void *c64_gfx_find_host_x11_locked(void *egl_dpy) {
	for (unsigned i = 0; i < egl_dpy_count; ++i)
		if (egl_dpys[i].egl_dpy == egl_dpy && egl_dpys[i].host_x11)
			return egl_dpys[i].host_x11;
	return get_or_open_host_x11_locked(0);
}

/* Returns: 1 = force surfaceless, -1 = force X11, 0 = auto-detect hardware ES3. */
static int surfaceless_policy(void) {
	const char *c = getenv("CRAFT64_EGL_SURFACELESS");
	if (c) {
		if (!strcmp(c, "1") || !strcmp(c, "true") || !strcmp(c, "yes"))
			return 1;
		if (!strcmp(c, "0") || !strcmp(c, "false") || !strcmp(c, "no"))
			return -1;
	}
	const char *p = getenv("EGL_PLATFORM");
	if (p && !strcmp(p, "surfaceless"))
		return 1;
	return 0;
}

static bool host_egl_has_es3(void *edpy) {
	if (!edpy || !c64_gfx_api.egl_initialize || !c64_gfx_api.egl_get_configs ||
		!c64_gfx_api.egl_get_config_attrib)
		return false;
	int32_t maj = 0, min = 0;
	if (!c64_gfx_api.egl_initialize(edpy, &maj, &min))
		return false;
	void *cfgs[64];
	int32_t n = 0;
	if (!c64_gfx_api.egl_get_configs(edpy, cfgs, 64, &n) || n <= 0)
		return false;
	for (int32_t i = 0; i < n; ++i) {
		int32_t rend = 0;
		if (c64_gfx_api.egl_get_config_attrib(edpy, cfgs[i], C64_EGL_RENDERABLE_TYPE, &rend) &&
			(rend & C64_EGL_OPENGL_ES3_BIT))
			return true;
	}
	return false;
}

static void *open_surfaceless_egl(void) {
	if (!c64_gfx_api.egl_get_platform_display)
		return nullptr;
	return c64_gfx_api.egl_get_platform_display(C64_EGL_PLATFORM_SURFACELESS_MESA, nullptr,
												nullptr);
}

static void *select_best_x11_or_surfaceless(void *x11_edpy, bool *out_surfaceless) {
	int pol = surfaceless_policy();
	if (pol > 0) {
		void *sdpy = open_surfaceless_egl();
		if (sdpy) {
			*out_surfaceless = true;
			return sdpy;
		}
	}
	if (pol < 0) {
		*out_surfaceless = false;
		return x11_edpy;
	}
	/* Auto mode: keep native X11 EGL only if it initializes with full ES 3.x support;
		otherwise upgrade transparently to host surfaceless EGL (PowerVR GLES 3.2 on K1/K3
		Xwayland where X11 EGL either fails to initialize or exposes Zink ES 2.0 only). */
	if (x11_edpy && host_egl_has_es3(x11_edpy)) {
		*out_surfaceless = false;
		return x11_edpy;
	}
	void *sdpy = open_surfaceless_egl();
	if (sdpy && host_egl_has_es3(sdpy)) {
		*out_surfaceless = true;
		return sdpy;
	}
	*out_surfaceless = (!x11_edpy && sdpy != nullptr);
	return x11_edpy ? x11_edpy : sdpy;
}

static uint64_t thunk_egl_get_display(c64_native_frame *f, void *host_sym) {
	uint64_t guest_dpy = f->ctx->x[0];
	void *(*fn)(void *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *host_x11 = nullptr;
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	if (guest_dpy != 0)
		host_x11 = get_or_open_host_x11_locked(guest_dpy);
	else if (getenv("DISPLAY"))
		host_x11 = get_or_open_host_x11_locked(0);
	pthread_mutex_unlock(&c64_gfx_lock);

	bool surfaceless = false;
	void *edpy = nullptr;
	int pol = surfaceless_policy();
	if (pol > 0) {
		edpy = open_surfaceless_egl();
		if (edpy)
			surfaceless = true;
	}
	if (!edpy) {
		void *x11_edpy = host_x11 ? fn(host_x11) : nullptr;
		edpy = select_best_x11_or_surfaceless(x11_edpy, &surfaceless);
		if (!edpy) {
			edpy = fn(nullptr);
			if (edpy && !host_x11)
				surfaceless = true;
		}
	}
	if (c64_gfx_trace_enabled())
		fprintf(stderr, "[c64-gfx] eglGetDisplay(guest=0x%lx) -> dpy=%p surfaceless=%d x11=%p\n",
				(unsigned long)guest_dpy, edpy, (int)surfaceless, host_x11);
	pthread_mutex_lock(&c64_gfx_lock);
	record_egl_dpy_locked(guest_dpy, host_x11, edpy, surfaceless);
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
		if (!c64_gfx_read_egl_ptr_attribs(f, attr_g, pbuf, 128, &pa))
			return 0;
		attrs = pa;
	} else {
		const int32_t *ia = nullptr;
		if (!c64_gfx_read_egl_int_attribs(f, attr_g, ibuf, 128, &ia))
			return 0;
		attrs = ia;
	}

	void *(*fn)(uint32_t, void *, const void *);
	memcpy(&fn, &host_sym, sizeof(fn));

	void *host_x11 = nullptr;
	void *native_arg = (void *)(uintptr_t)guest_dpy;
	bool surfaceless = false;
	void *edpy = nullptr;
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	pthread_mutex_unlock(&c64_gfx_lock);

	if (platform == C64_EGL_PLATFORM_ANGLE_ANGLE) {
		pthread_mutex_lock(&c64_gfx_lock);
		host_x11 = get_or_open_host_x11_locked(guest_dpy);
		pthread_mutex_unlock(&c64_gfx_lock);
		edpy = fn(C64_EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr);
		if (edpy)
			surfaceless = true;
		else if (host_x11)
			edpy = fn(C64_EGL_PLATFORM_X11_EXT, host_x11, nullptr);
	} else if (platform == C64_EGL_PLATFORM_X11_EXT) {
		pthread_mutex_lock(&c64_gfx_lock);
		host_x11 = get_or_open_host_x11_locked(guest_dpy);
		pthread_mutex_unlock(&c64_gfx_lock);
		int pol = surfaceless_policy();
		if (pol > 0) {
			edpy = fn(C64_EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr);
			if (edpy)
				surfaceless = true;
		}
		if (!edpy) {
			void *x11_edpy = host_x11 ? fn(platform, host_x11, attrs) : nullptr;
			edpy = select_best_x11_or_surfaceless(x11_edpy, &surfaceless);
		}
	} else if (platform == C64_EGL_PLATFORM_SURFACELESS_MESA) {
		surfaceless = true;
		edpy = fn(platform, nullptr, attrs);
	} else {
		edpy = fn(platform, native_arg, attrs);
	}

	if (c64_gfx_trace_enabled())
		fprintf(stderr, "[c64-gfx] eglGetPlatformDisplay(0x%x, guest=0x%lx) -> dpy=%p sl=%d\n",
				platform, (unsigned long)guest_dpy, edpy, (int)surfaceless);
	pthread_mutex_lock(&c64_gfx_lock);
	record_egl_dpy_locked(guest_dpy, host_x11, edpy, surfaceless);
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

static char egl_client_ext_buf[2048];
static bool egl_client_ext_ready;

static void append_ext_list(char *dst, size_t cap, const char *base, const char *const *extras,
							size_t extra_n) {
	size_t pos = 0;
	if (base && *base) {
		size_t slen = strlen(base);
		if (slen >= cap)
			slen = cap - 1u;
		memcpy(dst, base, slen);
		pos = slen;
	}
	dst[pos] = '\0';
	for (size_t i = 0; i < extra_n; ++i) {
		if (!strstr(dst, extras[i])) {
			size_t elen = strlen(extras[i]);
			if (pos + (pos ? 1u : 0u) + elen + 1u < cap) {
				if (pos)
					dst[pos++] = ' ';
				memcpy(dst + pos, extras[i], elen);
				pos += elen;
				dst[pos] = '\0';
			}
		}
	}
}

static uint64_t thunk_egl_query_string(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	int32_t name = (int32_t)f->ctx->x[1];
	const char *(*fn)(void *, int32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	const char *s = fn(edpy, name);
	if (!edpy && name == C64_EGL_EXTENSIONS) {
		pthread_mutex_lock(&c64_gfx_lock);
		if (!egl_client_ext_ready) {
			static const char *const extras[] = {
				"EGL_EXT_platform_base",
				"EGL_EXT_platform_x11",
				"EGL_MESA_platform_surfaceless",
				"EGL_ANGLE_platform_angle",
				"EGL_ANGLE_platform_angle_opengl",
				"EGL_ANGLE_platform_angle_opengles",
				"EGL_ANGLE_platform_angle_device_type_egl_angle",
			};
			append_ext_list(egl_client_ext_buf, sizeof(egl_client_ext_buf), s, extras,
							sizeof(extras) / sizeof(*extras));
			egl_client_ext_ready = true;
		}
		pthread_mutex_unlock(&c64_gfx_lock);
		s = egl_client_ext_buf;
	}
	f->ctx->x[0] = s ? c64_thunk_mirror_cstr(f->vm, s) : 0;
	return 1;
}

static uint64_t thunk_egl_choose_config(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	int32_t abuf[128];
	int32_t filtered[128];
	const int32_t *attribs = nullptr;
	if (!c64_gfx_read_egl_int_attribs(f, f->ctx->x[1], abuf, 128, &attribs))
		return 0;
	pthread_mutex_lock(&c64_gfx_lock);
	bool dpy_surfaceless = c64_gfx_is_surfaceless_dpy_locked(edpy);
	pthread_mutex_unlock(&c64_gfx_lock);
	if (dpy_surfaceless && attribs) {
		size_t out = 0;
		for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2) {
			int32_t k = attribs[i], v = attribs[i + 1];
			if (k == C64_EGL_NATIVE_VISUAL_ID)
				continue;
			if (k == C64_EGL_SURFACE_TYPE && (v & C64_EGL_WINDOW_BIT))
				v = (v & ~C64_EGL_WINDOW_BIT) | C64_EGL_PBUFFER_BIT;
			if (out + 2 < 128) {
				filtered[out++] = k;
				filtered[out++] = v;
			}
		}
		filtered[out] = C64_EGL_NONE;
		attribs = filtered;
	}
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
	/* On EGL/GLES-only hosts (e.g., PowerVR without desktop OpenGL or depth-32
		native X11 visuals), Qt xcb_egl / Electron apps probing EGL_OPENGL_BIT or a
		32-bit EGL_NATIVE_VISUAL_ID get 0 configs; retry with EGL_OPENGL_ES2_BIT and
		without EGL_NATIVE_VISUAL_ID since eglCreateWindowSurface promotes depth-32
		windows to Pbuffer + XShmPutImage. */
	if (ok && num_g && num == 0 && attribs) {
		bool relaxed = false;
		size_t out = 0;
		for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2) {
			int32_t k = attribs[i], v = attribs[i + 1];
			if (k == C64_EGL_NATIVE_VISUAL_ID) {
				relaxed = true;
				continue;
			}
			if (k == C64_EGL_RENDERABLE_TYPE && (v & C64_EGL_OPENGL_BIT)) {
				v = (v & ~C64_EGL_OPENGL_BIT) | C64_EGL_OPENGL_ES2_BIT;
				relaxed = true;
			}
			if (out + 2 < 128) {
				filtered[out++] = k;
				filtered[out++] = v;
			}
		}
		if (relaxed) {
			filtered[out] = C64_EGL_NONE;
			ok = fn(edpy, filtered, cfgs, cfg_sz, &num);
		}
	}
	if (c64_gfx_trace_enabled()) {
		fprintf(stderr, "[c64-gfx] eglChooseConfig(dpy=%p, sl=%d, max=%d) -> ok=%u n=%d", edpy,
				(int)dpy_surfaceless, cfg_sz, ok, num);
		if (num == 0 && attribs) {
			for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2)
				fprintf(stderr, " 0x%x=0x%x", (unsigned)attribs[i], (unsigned)attribs[i + 1]);
		}
		fprintf(stderr, "\n");
	}
	if (owned)
		c64_gfx_write_commit(f, cfgs_g,
						(ok && num > 0 ? (size_t)num : 0u) * sizeof(void *), owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_bind_api(c64_native_frame *f, void *host_sym) {
	uint32_t api = (uint32_t)f->ctx->x[0];
	uint32_t (*fn)(uint32_t);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(api);
	if (!ok && api == C64_EGL_OPENGL_API)
		ok = fn(C64_EGL_OPENGL_ES_API);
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
	if (ok) {
		pthread_mutex_lock(&c64_gfx_lock);
		egl_dpy_entry *d = find_egl_dpy_locked(a0);
		if (d) {
			if (d->surfaceless && attr == C64_EGL_SURFACE_TYPE && (val & C64_EGL_PBUFFER_BIT)) {
				val |= C64_EGL_WINDOW_BIT;
			} else if (attr == C64_EGL_NATIVE_VISUAL_ID) {
				void *hx = c64_gfx_find_host_x11_locked(a0);
				if (hx) {
					int32_t alpha_sz = 0, samples = 0;
					(void)fn(a0, a1, C64_EGL_ALPHA_SIZE, &alpha_sz);
					(void)fn(a0, a1, C64_EGL_SAMPLES, &samples);
					probe_x11_vis32_locked(d, hx);
					if (alpha_sz > 0 && !is_vis32_locked(d, val) && d->vis32_count > 0) {
						val = assign_rgba_vis32_locked(d, a1, samples, val);
					} else if (d->surfaceless && val == 0 && c64_gfx_api.x_default_visual &&
								c64_gfx_api.x_visual_id_from_visual) {
						int scr = c64_gfx_api.x_default_screen ? c64_gfx_api.x_default_screen(hx) : 0;
						void *vis = c64_gfx_api.x_default_visual(hx, scr);
						if (vis)
							val = (int32_t)c64_gfx_api.x_visual_id_from_visual(vis);
					}
				}
			}
		}
		pthread_mutex_unlock(&c64_gfx_lock);
	}
	if (ok && out_g)
		(void)c64_vm_write(f->vm, out_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static bool is_std_egl_ctx_attrib(int32_t k) {
	return k == 0x3098 || k == 0x30FB || k == 0x30FC || k == 0x30FD || k == 0x31B0 ||
		k == 0x31B1 || k == 0x31B2 || k == 0x31B3 || k == 0x31BD || k == 0x31BF || k == 0x3100;
}

static uint64_t thunk_egl_create_context(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	void *share = (void *)(uintptr_t)f->ctx->x[2];
	int32_t abuf[128];
	int32_t filtered[128];
	const int32_t *attribs = nullptr;
	if (!c64_gfx_read_egl_int_attribs(f, f->ctx->x[3], abuf, 128, &attribs))
		return 0;
	if (attribs) {
		size_t out = 0;
		for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2) {
			if (is_std_egl_ctx_attrib(attribs[i]) && out + 2 < 128) {
				filtered[out++] = attribs[i];
				filtered[out++] = attribs[i + 1];
			}
		}
		filtered[out] = C64_EGL_NONE;
		attribs = filtered;
	}
	void *(*fn)(void *, void *, void *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	void *ctx = fn(edpy, cfg, share, attribs);
	if (!ctx && attribs) {
		int32_t minimal[8];
		size_t mout = 0;
		for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2) {
			if ((attribs[i] == 0x3098 || attribs[i] == 0x30FB) && mout + 2 < 8) {
				minimal[mout++] = attribs[i];
				minimal[mout++] = attribs[i + 1];
			}
		}
		minimal[mout] = C64_EGL_NONE;
		ctx = fn(edpy, cfg, share, minimal);
	}
	f->ctx->x[0] = (uint64_t)(uintptr_t)ctx;
	return 1;
}

static uint64_t thunk_egl_create_pbuffer_surface(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *cfg = (void *)(uintptr_t)f->ctx->x[1];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!c64_gfx_read_egl_int_attribs(f, f->ctx->x[2], abuf, 128, &attribs))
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
	if (!c64_gfx_read_egl_ptr_attribs(f, f->ctx->x[4], abuf, 128, &attribs))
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
	if (!c64_gfx_read_egl_int_attribs(f, f->ctx->x[4], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, void *, uint32_t, void *, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, ctx, target, buf, attribs);
	return 1;
}

static uint64_t thunk_egl_create_sync(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	uint32_t type = (uint32_t)f->ctx->x[1];
	intptr_t abuf[128];
	const intptr_t *attribs = nullptr;
	if (!c64_gfx_read_egl_ptr_attribs(f, f->ctx->x[2], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, uint32_t, const intptr_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, type, attribs);
	return 1;
}

static uint64_t thunk_egl_create_sync_khr(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	uint32_t type = (uint32_t)f->ctx->x[1];
	int32_t abuf[128];
	const int32_t *attribs = nullptr;
	if (!c64_gfx_read_egl_int_attribs(f, f->ctx->x[2], abuf, 128, &attribs))
		return 0;
	void *(*fn)(void *, uint32_t, const int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	f->ctx->x[0] = (uint64_t)(uintptr_t)fn(edpy, type, attribs);
	return 1;
}

static uint64_t thunk_egl_get_sync_attrib(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	void *sync = (void *)(uintptr_t)f->ctx->x[1];
	int32_t attr = (int32_t)f->ctx->x[2];
	uint64_t out_g = f->ctx->x[3];
	intptr_t val = 0;
	uint32_t (*fn)(void *, void *, int32_t, intptr_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, sync, attr, out_g ? &val : nullptr);
	if (ok && out_g)
		(void)c64_vm_write(f->vm, out_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_query_devices_ext(c64_native_frame *f, void *host_sym) {
	int32_t max_devs = (int32_t)f->ctx->x[0];
	uint64_t devs_g = f->ctx->x[1];
	uint64_t num_g = f->ctx->x[2];
	if (max_devs < 0 || max_devs > 256)
		return 0;
	void *owned = nullptr;
	void **devs =
		(devs_g && max_devs > 0)
			? c64_gfx_write_begin(f, devs_g, (size_t)max_devs * sizeof(void *), &owned)
			: nullptr;
	if (devs_g && max_devs > 0 && !devs)
		return 0;
	int32_t num = 0;
	uint32_t (*fn)(int32_t, void **, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(max_devs, devs, num_g ? &num : nullptr);
	if (owned)
		c64_gfx_write_commit(f, devs_g, (ok && num > 0 ? (size_t)num : 0u) * sizeof(void *), owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_query_ptr_attrib(c64_native_frame *f, void *host_sym) {
	void *obj = (void *)(uintptr_t)f->ctx->x[0];
	int32_t attr = (int32_t)f->ctx->x[1];
	uint64_t out_g = f->ctx->x[2];
	intptr_t val = 0;
	uint32_t (*fn)(void *, int32_t, intptr_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(obj, attr, out_g ? &val : nullptr);
	if (ok && out_g)
		(void)c64_vm_write(f->vm, out_g, &val, sizeof(val), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_query_dmabuf_formats(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	int32_t max_fmts = (int32_t)f->ctx->x[1];
	uint64_t fmts_g = f->ctx->x[2];
	uint64_t num_g = f->ctx->x[3];
	if (max_fmts < 0 || max_fmts > 4096)
		return 0;
	void *owned = nullptr;
	int32_t *fmts =
		(fmts_g && max_fmts > 0)
			? c64_gfx_write_begin(f, fmts_g, (size_t)max_fmts * sizeof(int32_t), &owned)
			: nullptr;
	if (fmts_g && max_fmts > 0 && !fmts)
		return 0;
	int32_t num = 0;
	uint32_t (*fn)(void *, int32_t, int32_t *, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, max_fmts, fmts, num_g ? &num : nullptr);
	if (owned)
		c64_gfx_write_commit(f, fmts_g, (ok && num > 0 ? (size_t)num : 0u) * sizeof(int32_t), owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
	return 1;
}

static uint64_t thunk_egl_query_dmabuf_modifiers(c64_native_frame *f, void *host_sym) {
	void *edpy = (void *)(uintptr_t)f->ctx->x[0];
	int32_t fmt = (int32_t)f->ctx->x[1];
	int32_t max_mods = (int32_t)f->ctx->x[2];
	uint64_t mods_g = f->ctx->x[3];
	uint64_t ext_g = f->ctx->x[4];
	uint64_t num_g = f->ctx->x[5];
	if (max_mods < 0 || max_mods > 4096)
		return 0;
	void *m_owned = nullptr, *e_owned = nullptr;
	uint64_t *mods =
		(mods_g && max_mods > 0)
			? c64_gfx_write_begin(f, mods_g, (size_t)max_mods * sizeof(uint64_t), &m_owned)
			: nullptr;
	uint32_t *exts =
		(ext_g && max_mods > 0)
			? c64_gfx_write_begin(f, ext_g, (size_t)max_mods * sizeof(uint32_t), &e_owned)
			: nullptr;
	if ((mods_g && max_mods > 0 && !mods) || (ext_g && max_mods > 0 && !exts)) {
		free(m_owned);
		free(e_owned);
		return 0;
	}
	int32_t num = 0;
	uint32_t (*fn)(void *, int32_t, int32_t, uint64_t *, uint32_t *, int32_t *);
	memcpy(&fn, &host_sym, sizeof(fn));
	uint32_t ok = fn(edpy, fmt, max_mods, mods, exts, num_g ? &num : nullptr);
	if (m_owned)
		c64_gfx_write_commit(f, mods_g, (ok && num > 0 ? (size_t)num : 0u) * sizeof(uint64_t),
							m_owned);
	if (e_owned)
		c64_gfx_write_commit(f, ext_g, (ok && num > 0 ? (size_t)num : 0u) * sizeof(uint32_t),
							e_owned);
	if (ok && num_g)
		(void)c64_vm_write(f->vm, num_g, &num, sizeof(num), nullptr);
	f->ctx->x[0] = ok;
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
		if (c64_gfx_trace_enabled())
			fprintf(stderr, "[c64-gfx] UNMAPPED_PROC %s\n", name);
		f->ctx->x[0] = 0;
		return 1;
	}
	f->ctx->x[0] = c64_thunk_alloc_dynamic_stub(f->vm, resolved, desc);
	return 1;
}

/* --- libEGL.so.1 Descriptor Table --- */

static const char *const libegl_names[] = {"libEGL.so.1", "libEGL_pvr.so.0", "libEGL.so", nullptr};
static const c64_host_sym_desc egl_syms[] = {
	{"eglGetError", "i:", nullptr, false},
	{"eglGetDisplay", nullptr, thunk_egl_get_display, false},
	{"eglGetPlatformDisplay", nullptr, thunk_egl_get_platform_display, false},
	{"eglGetPlatformDisplayEXT", nullptr, thunk_egl_get_platform_display_ext, false},
	{"eglInitialize", nullptr, thunk_egl_initialize, false},
	{"eglTerminate", "u:l", nullptr, false},
	{"eglQueryString", nullptr, thunk_egl_query_string, false},
	{"eglGetConfigs", nullptr, thunk_egl_get_configs, false},
	{"eglChooseConfig", nullptr, thunk_egl_choose_config, false},
	{"eglGetConfigAttrib", nullptr, thunk_egl_get_attrib_i32, false},
	{"eglCreateWindowSurface", nullptr, c64_thunk_egl_create_window_surface, false},
	{"eglCreatePlatformWindowSurface", nullptr, c64_thunk_egl_create_platform_window_surface, false},
	{"eglCreatePlatformWindowSurfaceEXT", nullptr, c64_thunk_egl_create_platform_window_surface_ext,
	false},
	{"eglCreatePbufferSurface", nullptr, thunk_egl_create_pbuffer_surface, false},
	{"eglCreatePixmapSurface", "l:lllp", nullptr, false},
	{"eglCreatePlatformPixmapSurface", "l:lllp", nullptr, false},
	{"eglCreatePlatformPixmapSurfaceEXT", "l:lllp", nullptr, false},
	{"eglDestroySurface", nullptr, c64_thunk_egl_destroy_surface, false},
	{"eglQuerySurface", nullptr, c64_thunk_egl_query_surface, false},
	{"eglBindAPI", nullptr, thunk_egl_bind_api, false},
	{"eglQueryAPI", "u:", nullptr, false},
	{"eglWaitClient", "u:", nullptr, false},
	{"eglReleaseThread", "u:", nullptr, false},
	{"eglSurfaceAttrib", "u:llii", nullptr, false},
	{"eglBindTexImage", "u:lli", nullptr, false},
	{"eglReleaseTexImage", "u:lli", nullptr, false},
	{"eglSwapInterval", "u:li", nullptr, false},
	{"eglCreateContext", nullptr, thunk_egl_create_context, false},
	{"eglDestroyContext", "u:ll", nullptr, false},
	{"eglMakeCurrent", nullptr, c64_thunk_egl_make_current, false},
	{"eglGetCurrentContext", "l:", nullptr, false},
	{"eglGetCurrentSurface", nullptr, c64_thunk_egl_get_current_surface, false},
	{"eglGetCurrentDisplay", "l:", nullptr, false},
	{"eglQueryContext", nullptr, thunk_egl_get_attrib_i32, false},
	{"eglWaitGL", "u:", nullptr, false},
	{"eglWaitNative", "u:i", nullptr, false},
	{"eglSwapBuffers", nullptr, c64_thunk_egl_swap_buffers, false},
	{"eglSwapBuffersWithDamageKHR", nullptr, c64_thunk_egl_swap_buffers_damage, false},
	{"eglSwapBuffersWithDamageEXT", nullptr, c64_thunk_egl_swap_buffers_damage, false},
	{"eglCopyBuffers", "u:lll", nullptr, false},
	{"eglCreateImage", nullptr, thunk_egl_create_image, false},
	{"eglCreateImageKHR", nullptr, thunk_egl_create_image_khr, false},
	{"eglDestroyImage", "u:ll", nullptr, false},
	{"eglDestroyImageKHR", "u:ll", nullptr, false},
	{"eglCreateSync", nullptr, thunk_egl_create_sync, false},
	{"eglCreateSyncKHR", nullptr, thunk_egl_create_sync_khr, false},
	{"eglDestroySync", "u:ll", nullptr, false},
	{"eglDestroySyncKHR", "u:ll", nullptr, false},
	{"eglClientWaitSync", "i:llil", nullptr, false},
	{"eglClientWaitSyncKHR", "i:llil", nullptr, false},
	{"eglWaitSync", "u:lli", nullptr, false},
	{"eglWaitSyncKHR", "i:lli", nullptr, false},
	{"eglGetSyncAttrib", nullptr, thunk_egl_get_sync_attrib, false},
	{"eglGetSyncAttribKHR", nullptr, thunk_egl_get_attrib_i32, false},
	{"eglQueryDevicesEXT", nullptr, thunk_egl_query_devices_ext, false},
	{"eglQueryDeviceStringEXT", "s:li", nullptr, false},
	{"eglQueryDeviceAttribEXT", nullptr, thunk_egl_query_ptr_attrib, false},
	{"eglQueryDisplayAttribEXT", nullptr, thunk_egl_query_ptr_attrib, false},
	{"eglGetDisplayDriverName", "s:l", nullptr, false},
	{"eglGetDisplayDriverConfig", "s:l", nullptr, false},
	{"eglQueryDmaBufFormatsEXT", nullptr, thunk_egl_query_dmabuf_formats, false},
	{"eglQueryDmaBufModifiersEXT", nullptr, thunk_egl_query_dmabuf_modifiers, false},
	{"eglDupNativeFenceFDANDROID", "i:ll", nullptr, false},
	{"eglSignalSyncKHR", "u:llu", nullptr, false},
	{"eglQueryDebugKHR", "u:iw", nullptr, false},
	{"eglSetDamageRegionKHR", nullptr, c64_thunk_egl_set_damage_region, false},
	{"eglGetProcAddress", nullptr, c64_thunk_egl_get_proc_addr, false},
};

static const char *const libgles2_names[] = {"libGLESv2.so.2", "libGLESv2.so", nullptr};
static const char *const libvulkan_names[] = {"libvulkan.so.1", "libvulkan.so", nullptr};

const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name) {
	for (size_t i = 0; i < sizeof(egl_syms) / sizeof(*egl_syms); ++i)
		if (!strcmp(egl_syms[i].name, name))
			return &egl_syms[i];
	return nullptr;
}

void *c64_gfx_gles_dlsym(const char *name) {
	return c64_gfx_api.gles_handle ? c64_dlsym(c64_gfx_api.gles_handle, name) : nullptr;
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
		graphics_libs[2] = (c64_host_lib_desc){"libGLESv3.so", libgles2_names, gl, gl_n};
		graphics_libs[3] = (c64_host_lib_desc){"libvulkan.so", libvulkan_names, vk, vk_n};
		initialized = true;
	}
	if (count)
		*count = sizeof(graphics_libs) / sizeof(*graphics_libs);
	return graphics_libs;
}
