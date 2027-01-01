#define _GNU_SOURCE
#include "bridge/graphics/graphics.h"
#include "bridge/graphics/internal.h"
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
		s = c64_dlsym(c64_gfx_api.x11_handle, "XSetErrorHandler");
		memcpy(&c64_gfx_api.x_set_error_handler, &s, sizeof(s));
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
	if (!c64_gfx_api.egl_handle)
		c64_gfx_api.egl_handle = c64_dlopen("libEGL.so");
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

static const char *const libegl_names[] = {"libEGL.so.1", "libEGL_pvr.so.0", "libEGL.so", nullptr};
static const char *const libgles2_names[] = {"libGLESv2.so.2", "libGLESv2.so", nullptr};
static const char *const libvulkan_names[] = {"libvulkan.so.1", "libvulkan.so", nullptr};
static const char *const libgbm_names[] = {"libgbm.so.1", "libgbm.so", nullptr};

void *c64_gfx_egl_dlsym(const char *name) {
	return c64_gfx_api.egl_handle ? c64_dlsym(c64_gfx_api.egl_handle, name) : nullptr;
}

void *c64_gfx_gles_dlsym(const char *name) {
	return c64_gfx_api.gles_handle ? c64_dlsym(c64_gfx_api.gles_handle, name) : nullptr;
}

static const c64_host_lib_desc *c64_egl_gl_lib_descs(size_t *count) {
	static c64_host_lib_desc egl_gl_libs[6];
	static bool initialized = false;
	if (!initialized) {
		size_t egl_n = 0, gl_n = 0, glx_n = 0, gbm_n = 0;
		const c64_host_sym_desc *egl = c64_graphics_egl_syms(&egl_n);
		const c64_host_sym_desc *gl = c64_graphics_gl_syms(&gl_n);
		const c64_host_sym_desc *glx = c64_graphics_glx_obs_syms(&glx_n);
		const c64_host_sym_desc *gbm = c64_graphics_gbm_syms(&gbm_n);
		egl_gl_libs[0] = (c64_host_lib_desc){"libEGL.so", libegl_names, egl, egl_n};
		egl_gl_libs[1] = (c64_host_lib_desc){"libGLESv2.so", libgles2_names, gl, gl_n};
		egl_gl_libs[2] = (c64_host_lib_desc){"libGLESv3.so", libgles2_names, gl, gl_n};
		egl_gl_libs[3] = (c64_host_lib_desc){"libGL.so", libgles2_names, gl, gl_n};
		egl_gl_libs[4] = (c64_host_lib_desc){"libGLX.so", nullptr, glx, glx_n};
		egl_gl_libs[5] = (c64_host_lib_desc){"libgbm.so", libgbm_names, gbm, gbm_n};
		initialized = true;
	}
	if (count)
		*count = sizeof(egl_gl_libs) / sizeof(*egl_gl_libs);
	return egl_gl_libs;
}

static const c64_host_lib_desc *c64_vulkan_lib_descs(size_t *count) {
	static c64_host_lib_desc vk_libs[1];
	static bool initialized = false;
	if (!initialized) {
		size_t vk_n = 0;
		const c64_host_sym_desc *vk = c64_graphics_vk_syms(&vk_n);
		vk_libs[0] = (c64_host_lib_desc){"libvulkan.so", libvulkan_names, vk, vk_n};
		initialized = true;
	}
	if (count)
		*count = sizeof(vk_libs) / sizeof(*vk_libs);
	return vk_libs;
}

static bool egl_thunks_enabled(void) {
	bool explicit_val = false;
	if (c64_thunk_env_bool("CRAFT64_EGL_THUNKS", &explicit_val))
		return explicit_val;
	if (c64_thunk_env_bool("CRAFT64_GRAPHICS_THUNKS", &explicit_val))
		return explicit_val;
	/* Auto mode: leave GL/EGL/GBM to guest Mesa when Zink is selected so
		guest Mesa Zink can translate desktop OpenGL onto host Vulkan thunks. */
	const char *gal = getenv("GALLIUM_DRIVER");
	if (gal && !strcmp(gal, "zink"))
		return false;
	return c64_graphics_thunks_enabled();
}

static bool vulkan_thunks_enabled(void) {
	bool explicit_val = false;
	if (c64_thunk_env_bool("CRAFT64_VULKAN_THUNKS", &explicit_val))
		return explicit_val;
	return false;
}

void c64_graphics_register_thunks(void) {
	c64_host_thunk_register_custom_provider(c64_egl_gl_lib_descs, egl_thunks_enabled, nullptr);
	c64_host_thunk_register_custom_provider(c64_vulkan_lib_descs, vulkan_thunks_enabled, nullptr);
	c64_host_thunk_register_custom_provider(c64_vaapi_lib_descs, c64_video_thunks_enabled, c64_vaapi_vm_cleanup);
	c64_host_thunk_register_custom_provider(c64_v4l2_lib_descs, c64_video_thunks_enabled, c64_v4l2_vm_cleanup);
}
