#define _GNU_SOURCE
#include "loader/host_thunk.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* --- Host GL/EGL Constants (Zero External Header Dependencies) --- */

enum {
    C64_EGL_NONE = 0x3038,
    C64_EGL_WIDTH = 0x3057,
    C64_EGL_HEIGHT = 0x3056,
    C64_EGL_BAD_MATCH = 0x3009,
    C64_EGL_PLATFORM_X11_EXT = 0x31D5,
    C64_EGL_PLATFORM_SURFACELESS_MESA = 0x31DD,

    C64_GL_RGBA = 0x1908,
    C64_GL_RGB = 0x1907,
    C64_GL_BGRA = 0x80E1,
    C64_GL_RED = 0x1903,
    C64_GL_RED_INTEGER = 0x8D94,
    C64_GL_RG = 0x8227,
    C64_GL_RG_INTEGER = 0x8228,
    C64_GL_RGB_INTEGER = 0x8D98,
    C64_GL_RGBA_INTEGER = 0x8D99,
    C64_GL_ALPHA = 0x1906,
    C64_GL_LUMINANCE = 0x1909,
    C64_GL_LUMINANCE_ALPHA = 0x190A,
    C64_GL_DEPTH_COMPONENT = 0x1902,
    C64_GL_DEPTH_STENCIL = 0x84F9,

    C64_GL_BYTE = 0x1400,
    C64_GL_UNSIGNED_BYTE = 0x1401,
    C64_GL_SHORT = 0x1402,
    C64_GL_UNSIGNED_SHORT = 0x1403,
    C64_GL_INT = 0x1404,
    C64_GL_UNSIGNED_INT = 0x1405,
    C64_GL_FLOAT = 0x1406,
    C64_GL_HALF_FLOAT = 0x140B,
    C64_GL_HALF_FLOAT_OES = 0x8D61,
    C64_GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033,
    C64_GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034,
    C64_GL_UNSIGNED_SHORT_5_6_5 = 0x8363,
    C64_GL_UNSIGNED_INT_2_10_10_10_REV = 0x8368,
    C64_GL_UNSIGNED_INT_24_8 = 0x84FA,
    C64_GL_UNSIGNED_INT_10F_11F_11F_REV = 0x8C3B,
    C64_GL_UNSIGNED_INT_5_9_9_9_REV = 0x8C3E,
    C64_GL_FLOAT_32_UNSIGNED_INT_24_8_REV = 0x8DAD,

    C64_GL_UNPACK_ROW_LENGTH = 0x0CF2,
    C64_GL_UNPACK_SKIP_ROWS = 0x0CF3,
    C64_GL_UNPACK_SKIP_PIXELS = 0x0CF4,
    C64_GL_UNPACK_ALIGNMENT = 0x0CF5,
    C64_GL_UNPACK_SKIP_IMAGES = 0x806D,
    C64_GL_UNPACK_IMAGE_HEIGHT = 0x806E,
    C64_GL_PACK_ROW_LENGTH = 0x0D02,
    C64_GL_PACK_SKIP_ROWS = 0x0D03,
    C64_GL_PACK_SKIP_PIXELS = 0x0D04,
    C64_GL_PACK_ALIGNMENT = 0x0D05,

    C64_GL_ARRAY_BUFFER = 0x8892,
    C64_GL_ELEMENT_ARRAY_BUFFER = 0x8893,
    C64_GL_ARRAY_BUFFER_BINDING = 0x8894,
    C64_GL_ELEMENT_ARRAY_BUFFER_BINDING = 0x8895,
    C64_GL_PIXEL_PACK_BUFFER = 0x88EB,
    C64_GL_PIXEL_UNPACK_BUFFER = 0x88EC,
    C64_GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED,
    C64_GL_PIXEL_UNPACK_BUFFER_BINDING = 0x88EF,
    C64_GL_UNIFORM_BUFFER = 0x8A11,
    C64_GL_UNIFORM_BUFFER_BINDING = 0x8A28,
    C64_GL_TRANSFORM_FEEDBACK_BUFFER = 0x8C8E,
    C64_GL_TRANSFORM_FEEDBACK_BUFFER_BINDING = 0x8C8F,
    C64_GL_COPY_READ_BUFFER = 0x8F36,
    C64_GL_COPY_WRITE_BUFFER = 0x8F37,
    C64_GL_SHADER_STORAGE_BUFFER = 0x90D2,
    C64_GL_SHADER_STORAGE_BUFFER_BINDING = 0x90D3,
    C64_GL_ATOMIC_COUNTER_BUFFER = 0x92C0,
    C64_GL_ATOMIC_COUNTER_BUFFER_BINDING = 0x92C1,
    C64_GL_DISPATCH_INDIRECT_BUFFER = 0x90EE,
    C64_GL_DISPATCH_INDIRECT_BUFFER_BINDING = 0x90EF,
    C64_GL_DRAW_INDIRECT_BUFFER = 0x8F3F,
    C64_GL_DRAW_INDIRECT_BUFFER_BINDING = 0x8F43,
    C64_GL_TEXTURE_BUFFER = 0x8C2A,
    C64_GL_TEXTURE_BUFFER_BINDING = 0x8C2A,

    C64_GL_MAP_READ_BIT = 0x0001,
    C64_GL_MAP_WRITE_BIT = 0x0002,
    C64_GL_BUFFER_MAP_POINTER = 0x88BD,

    C64_GFX_BOUNCE_MAX = 64u * 1024u * 1024u,
    C64_EGL_DPY_MAX = 32,
    C64_EGL_SURF_MAX = 64,
    C64_GL_MAP_MAX = 64,
};

/* --- Bounce-Buffer Utilities (Zero-Copy Direct-VA + High-VA Fallback) --- */

static const void *gfx_read_buf(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned) {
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

static void *gfx_write_begin(c64_native_frame *f, uint64_t gaddr, size_t len, void **owned) {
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

static void gfx_write_commit(c64_native_frame *f, uint64_t gaddr, size_t len, void *owned) {
    if (!owned)
        return;
    if (gaddr && len)
        (void)c64_vm_write(f->vm, gaddr, owned, len, nullptr);
    free(owned);
}

static bool gfx_read_cstr(c64_native_frame *f, uint64_t gaddr, char *buf, size_t cap,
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

static pthread_mutex_t gfx_lock = PTHREAD_MUTEX_INITIALIZER;
static gfx_host_api gfx_api;

static void gfx_api_init_locked(void) {
    if (gfx_api.probed)
        return;
    gfx_api.probed = true;
    gfx_api.x11_handle = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (gfx_api.x11_handle) {
        void *s;
        s = dlsym(gfx_api.x11_handle, "XOpenDisplay");
        memcpy(&gfx_api.x_open_display, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XCloseDisplay");
        memcpy(&gfx_api.x_close_display, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XDefaultScreen");
        memcpy(&gfx_api.x_default_screen, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XDefaultVisual");
        memcpy(&gfx_api.x_default_visual, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XDefaultDepth");
        memcpy(&gfx_api.x_default_depth, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XGetGeometry");
        memcpy(&gfx_api.x_get_geometry, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XCreateGC");
        memcpy(&gfx_api.x_create_gc, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XFreeGC");
        memcpy(&gfx_api.x_free_gc, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XCreateImage");
        memcpy(&gfx_api.x_create_image, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XPutImage");
        memcpy(&gfx_api.x_put_image, &s, sizeof(s));
        s = dlsym(gfx_api.x11_handle, "XFlush");
        memcpy(&gfx_api.x_flush, &s, sizeof(s));
    }
    gfx_api.egl_handle = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!gfx_api.egl_handle)
        gfx_api.egl_handle = dlopen("libEGL_pvr.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (gfx_api.egl_handle) {
        void *s;
        s = dlsym(gfx_api.egl_handle, "eglGetError");
        memcpy(&gfx_api.egl_get_error, &s, sizeof(s));
        s = dlsym(gfx_api.egl_handle, "eglCreatePbufferSurface");
        memcpy(&gfx_api.egl_create_pbuffer, &s, sizeof(s));
        s = dlsym(gfx_api.egl_handle, "eglDestroySurface");
        memcpy(&gfx_api.egl_destroy_surface, &s, sizeof(s));
        s = dlsym(gfx_api.egl_handle, "eglMakeCurrent");
        memcpy(&gfx_api.egl_make_current, &s, sizeof(s));
        s = dlsym(gfx_api.egl_handle, "eglSwapBuffers");
        memcpy(&gfx_api.egl_swap_buffers, &s, sizeof(s));
    }
    gfx_api.gles_handle = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!gfx_api.gles_handle)
        gfx_api.gles_handle = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    if (gfx_api.gles_handle) {
        void *s;
        s = dlsym(gfx_api.gles_handle, "glGetIntegerv");
        memcpy(&gfx_api.gl_get_integerv, &s, sizeof(s));
        s = dlsym(gfx_api.gles_handle, "glBindBuffer");
        memcpy(&gfx_api.gl_bind_buffer, &s, sizeof(s));
        s = dlsym(gfx_api.gles_handle, "glPixelStorei");
        memcpy(&gfx_api.gl_pixel_storei, &s, sizeof(s));
        s = dlsym(gfx_api.gles_handle, "glFinish");
        memcpy(&gfx_api.gl_finish, &s, sizeof(s));
        s = dlsym(gfx_api.gles_handle, "glReadPixels");
        memcpy(&gfx_api.gl_read_pixels, &s, sizeof(s));
    }
}

static int32_t host_gl_get_int(uint32_t pname, int32_t fallback) {
    pthread_mutex_lock(&gfx_lock);
    gfx_api_init_locked();
    void (*fn)(uint32_t, int32_t *) = gfx_api.gl_get_integerv;
    pthread_mutex_unlock(&gfx_lock);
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
    gfx_api_init_locked();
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
    gfx_api_init_locked();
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
    pthread_mutex_lock(&gfx_lock);
    gfx_api_init_locked();
    if (guest_dpy != 0) {
        host_x11 = get_or_open_host_x11_locked(guest_dpy);
        arg = host_x11;
    } else if (getenv("DISPLAY")) {
        host_x11 = get_or_open_host_x11_locked(0);
    }
    pthread_mutex_unlock(&gfx_lock);

    void *edpy = fn(arg);
    if (!edpy && arg)
        edpy = fn(nullptr);
    pthread_mutex_lock(&gfx_lock);
    record_egl_dpy_locked(guest_dpy, host_x11, edpy);
    pthread_mutex_unlock(&gfx_lock);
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
        pthread_mutex_lock(&gfx_lock);
        host_x11 = get_or_open_host_x11_locked(guest_dpy);
        pthread_mutex_unlock(&gfx_lock);
        native_arg = host_x11;
    } else if (platform == C64_EGL_PLATFORM_SURFACELESS_MESA) {
        native_arg = nullptr;
    }

    void *(*fn)(uint32_t, void *, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    void *edpy = fn(platform, native_arg, attrs);
    pthread_mutex_lock(&gfx_lock);
    record_egl_dpy_locked(guest_dpy, host_x11, edpy);
    pthread_mutex_unlock(&gfx_lock);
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

    pthread_mutex_lock(&gfx_lock);
    gfx_api_init_locked();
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
    pthread_mutex_unlock(&gfx_lock);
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
    pthread_mutex_lock(&gfx_lock);
    egl_surf_entry *sd = find_surf_locked(draw);
    egl_surf_entry *sr = find_surf_locked(read);
    if (sd && sd->pbuffer_bridge && sd->pbuffer)
        real_draw = sd->pbuffer;
    if (sr && sr->pbuffer_bridge && sr->pbuffer)
        real_read = sr->pbuffer;
    pthread_mutex_unlock(&gfx_lock);

    uint32_t (*fn)(void *, void *, void *, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    uint32_t ok = fn(edpy, real_draw, real_read, ctx);
    if (!ok && draw) {
        /* On virtual X11 servers (e.g. TigerVNC without DRI2/DRI3 backings for
           PowerVR), eglMakeCurrent fails with EGL_BAD_MATCH on an X11 window
           surface while hardware Pbuffers render cleanly on the GPU. Promote
           transparently to a GPU Pbuffer and blit on eglSwapBuffers. */
        pthread_mutex_lock(&gfx_lock);
        gfx_api_init_locked();
        int32_t err = gfx_api.egl_get_error ? gfx_api.egl_get_error() : C64_EGL_BAD_MATCH;
        sd = find_surf_locked(draw);
        if (err == C64_EGL_BAD_MATCH && sd && !sd->pbuffer_bridge &&
            promote_surf_to_pbuffer_locked(sd)) {
            real_draw = sd->pbuffer;
            real_read = (read == draw) ? sd->pbuffer : real_read;
            pthread_mutex_unlock(&gfx_lock);
            ok = fn(edpy, real_draw, real_read, ctx);
        } else {
            pthread_mutex_unlock(&gfx_lock);
        }
    }
    f->ctx->x[0] = ok;
    return 1;
}

static uint64_t egl_swap_common(c64_native_frame *f, void *host_sym, bool with_damage) {
    void *edpy = (void *)(uintptr_t)f->ctx->x[0];
    void *surf = (void *)(uintptr_t)f->ctx->x[1];

    pthread_mutex_lock(&gfx_lock);
    gfx_api_init_locked();
    egl_surf_entry *s = find_surf_locked(surf);
    if (!s || !s->pbuffer_bridge) {
        pthread_mutex_unlock(&gfx_lock);
        if (with_damage) {
            uint64_t rects_g = f->ctx->x[2];
            int32_t nrects = (int32_t)f->ctx->x[3];
            void *owned = nullptr;
            const int32_t *rects =
                (rects_g && nrects > 0)
                    ? gfx_read_buf(f, rects_g, (size_t)nrects * 4u * sizeof(int32_t), &owned)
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
            void *cs = dlsym(gfx_api.egl_handle, "eglGetCurrentContext");
            memcpy(&get_ctx, &cs, sizeof(cs));
            void *cur_ctx = get_ctx ? get_ctx() : nullptr;
            if (cur_ctx)
                gfx_api.egl_make_current(edpy, s->pbuffer, s->pbuffer, cur_ctx);
        }
    }
    pthread_mutex_unlock(&gfx_lock);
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
    pthread_mutex_lock(&gfx_lock);
    egl_surf_entry *s = find_surf_locked(surf);
    if (s) {
        if (s->pbuffer && s->pbuffer != s->guest_surf)
            extra_pb = s->pbuffer;
        if (s->gc && s->host_x11 && gfx_api.x_free_gc)
            gfx_api.x_free_gc(s->host_x11, s->gc);
        surf_free_buffers(s);
        *s = (egl_surf_entry){0};
    }
    pthread_mutex_unlock(&gfx_lock);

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
        pthread_mutex_lock(&gfx_lock);
        for (unsigned i = 0; i < C64_EGL_SURF_MAX; ++i) {
            if (egl_surfs[i].in_use && egl_surfs[i].pbuffer_bridge &&
                egl_surfs[i].pbuffer == surf) {
                surf = egl_surfs[i].guest_surf;
                break;
            }
        }
        pthread_mutex_unlock(&gfx_lock);
    }
    f->ctx->x[0] = (uint64_t)(uintptr_t)surf;
    return 1;
}

static uint64_t thunk_egl_query_surface(c64_native_frame *f, void *host_sym) {
    void *edpy = (void *)(uintptr_t)f->ctx->x[0];
    void *surf = (void *)(uintptr_t)f->ctx->x[1];
    int32_t attr = (int32_t)f->ctx->x[2];
    uint64_t val_g = f->ctx->x[3];

    pthread_mutex_lock(&gfx_lock);
    egl_surf_entry *s = find_surf_locked(surf);
    if (s && s->pbuffer_bridge && s->pbuffer)
        surf = s->pbuffer;
    pthread_mutex_unlock(&gfx_lock);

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
            ? gfx_write_begin(f, cfgs_g, (size_t)cfg_sz * sizeof(void *), &owned)
            : nullptr;
    if (cfgs_g && cfg_sz > 0 && !cfgs)
        return 0;
    int32_t num = 0;
    uint32_t (*fn)(void *, const int32_t *, void **, int32_t, int32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    uint32_t ok = fn(edpy, attribs, cfgs, cfg_sz, num_g ? &num : nullptr);
    if (owned)
        gfx_write_commit(f, cfgs_g,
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
            ? gfx_write_begin(f, cfgs_g, (size_t)cfg_sz * sizeof(void *), &owned)
            : nullptr;
    if (cfgs_g && cfg_sz > 0 && !cfgs)
        return 0;
    int32_t num = 0;
    uint32_t (*fn)(void *, void **, int32_t, int32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    uint32_t ok = fn(edpy, cfgs, cfg_sz, num_g ? &num : nullptr);
    if (owned)
        gfx_write_commit(f, cfgs_g,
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

/* --- GLES Pixel Size Calculator & High-VA Bounce Marshallers --- */

static size_t gl_bytes_per_pixel(uint32_t format, uint32_t type) {
    switch (type) {
    case C64_GL_UNSIGNED_SHORT_5_6_5:
    case C64_GL_UNSIGNED_SHORT_4_4_4_4:
    case C64_GL_UNSIGNED_SHORT_5_5_5_1:
        return 2;
    case C64_GL_UNSIGNED_INT_2_10_10_10_REV:
    case C64_GL_UNSIGNED_INT_24_8:
    case C64_GL_UNSIGNED_INT_10F_11F_11F_REV:
    case C64_GL_UNSIGNED_INT_5_9_9_9_REV:
        return 4;
    case C64_GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
        return 8;
    default:
        break;
    }
    size_t comps = 4;
    switch (format) {
    case C64_GL_RED:
    case C64_GL_RED_INTEGER:
    case C64_GL_ALPHA:
    case C64_GL_LUMINANCE:
    case C64_GL_DEPTH_COMPONENT:
        comps = 1;
        break;
    case C64_GL_RG:
    case C64_GL_RG_INTEGER:
    case C64_GL_LUMINANCE_ALPHA:
    case C64_GL_DEPTH_STENCIL:
        comps = 2;
        break;
    case C64_GL_RGB:
    case C64_GL_RGB_INTEGER:
        comps = 3;
        break;
    case C64_GL_RGBA:
    case C64_GL_RGBA_INTEGER:
    case C64_GL_BGRA:
    default:
        comps = 4;
        break;
    }
    size_t bpc = 1;
    switch (type) {
    case C64_GL_BYTE:
    case C64_GL_UNSIGNED_BYTE:
        bpc = 1;
        break;
    case C64_GL_SHORT:
    case C64_GL_UNSIGNED_SHORT:
    case C64_GL_HALF_FLOAT:
    case C64_GL_HALF_FLOAT_OES:
        bpc = 2;
        break;
    case C64_GL_INT:
    case C64_GL_UNSIGNED_INT:
    case C64_GL_FLOAT:
    default:
        bpc = 4;
        break;
    }
    return comps * bpc;
}

static size_t gl_image_byte_size(int32_t w, int32_t h, int32_t d, uint32_t format, uint32_t type,
                                 bool pack) {
    if (w <= 0 || h <= 0 || d <= 0)
        return 0;
    size_t bpp = gl_bytes_per_pixel(format, type);
    int32_t align = host_gl_get_int(pack ? C64_GL_PACK_ALIGNMENT : C64_GL_UNPACK_ALIGNMENT, 4);
    if (align != 1 && align != 2 && align != 4 && align != 8)
        align = 4;
    int32_t row_len = host_gl_get_int(pack ? C64_GL_PACK_ROW_LENGTH : C64_GL_UNPACK_ROW_LENGTH, 0);
    int32_t skip_px = host_gl_get_int(pack ? C64_GL_PACK_SKIP_PIXELS : C64_GL_UNPACK_SKIP_PIXELS, 0);
    int32_t skip_rows = host_gl_get_int(pack ? C64_GL_PACK_SKIP_ROWS : C64_GL_UNPACK_SKIP_ROWS, 0);
    int32_t img_h = pack ? 0 : host_gl_get_int(C64_GL_UNPACK_IMAGE_HEIGHT, 0);
    int32_t skip_imgs = pack ? 0 : host_gl_get_int(C64_GL_UNPACK_SKIP_IMAGES, 0);

    size_t eff_w = row_len > 0 ? (size_t)row_len : (size_t)w;
    size_t eff_h = img_h > 0 ? (size_t)img_h : (size_t)h;
    size_t row_bytes = eff_w * bpp;
    size_t a = (size_t)align;
    size_t stride = (row_bytes + a - 1u) & ~(a - 1u);
    size_t total_rows = (size_t)skip_rows + (size_t)h;
    size_t total = 0;
    if (d > 1 || skip_imgs > 0) {
        size_t img_bytes = stride * eff_h;
        total = img_bytes * ((size_t)skip_imgs + (size_t)(d - 1)) + stride * total_rows;
    } else {
        total = stride * total_rows;
    }
    if (skip_px > 0)
        total += (size_t)skip_px * bpp;
    return total;
}

static uint64_t thunk_gl_buffer_data(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    intptr_t size = (intptr_t)f->ctx->x[1];
    uint64_t data_g = f->ctx->x[2];
    uint32_t usage = (uint32_t)f->ctx->x[3];
    void *owned = nullptr;
    const void *data = (data_g && size > 0) ? gfx_read_buf(f, data_g, (size_t)size, &owned) : nullptr;
    if (data_g && size > 0 && !data)
        return 0;
    void (*fn)(uint32_t, intptr_t, const void *, uint32_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, size, data, usage);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_buffer_sub_data(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    intptr_t offset = (intptr_t)f->ctx->x[1];
    intptr_t size = (intptr_t)f->ctx->x[2];
    uint64_t data_g = f->ctx->x[3];
    void *owned = nullptr;
    const void *data = (data_g && size > 0) ? gfx_read_buf(f, data_g, (size_t)size, &owned) : nullptr;
    if (data_g && size > 0 && !data)
        return 0;
    void (*fn)(uint32_t, intptr_t, intptr_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, offset, size, data);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_tex_image_2d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t internal = (int32_t)f->ctx->x[2];
    int32_t w = (int32_t)f->ctx->x[3];
    int32_t h = (int32_t)f->ctx->x[4];
    int32_t border = (int32_t)f->ctx->x[5];
    uint32_t format = (uint32_t)f->ctx->x[6];
    uint32_t type = (uint32_t)f->ctx->x[7];
    uint64_t px_g = c64_thunk_read_arg(f, 8);
    void *owned = nullptr;
    const void *px = nullptr;
    if (px_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
            px = (const void *)(uintptr_t)px_g;
        } else {
            size_t bytes = gl_image_byte_size(w, h, 1, format, type, false);
            px = bytes ? gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
            if (bytes && !px)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
               const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, internal, w, h, border, format, type, px);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_tex_sub_image_2d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t xoff = (int32_t)f->ctx->x[2];
    int32_t yoff = (int32_t)f->ctx->x[3];
    int32_t w = (int32_t)f->ctx->x[4];
    int32_t h = (int32_t)f->ctx->x[5];
    uint32_t format = (uint32_t)f->ctx->x[6];
    uint32_t type = (uint32_t)f->ctx->x[7];
    uint64_t px_g = c64_thunk_read_arg(f, 8);
    void *owned = nullptr;
    const void *px = nullptr;
    if (px_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
            px = (const void *)(uintptr_t)px_g;
        } else {
            size_t bytes = gl_image_byte_size(w, h, 1, format, type, false);
            px = bytes ? gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
            if (bytes && !px)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
               const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, xoff, yoff, w, h, format, type, px);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_tex_image_3d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t internal = (int32_t)f->ctx->x[2];
    int32_t w = (int32_t)f->ctx->x[3];
    int32_t h = (int32_t)f->ctx->x[4];
    int32_t d = (int32_t)f->ctx->x[5];
    int32_t border = (int32_t)f->ctx->x[6];
    uint32_t format = (uint32_t)f->ctx->x[7];
    uint32_t type = (uint32_t)c64_thunk_read_arg(f, 8);
    uint64_t px_g = c64_thunk_read_arg(f, 9);
    void *owned = nullptr;
    const void *px = nullptr;
    if (px_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
            px = (const void *)(uintptr_t)px_g;
        } else {
            size_t bytes = gl_image_byte_size(w, h, d, format, type, false);
            px = bytes ? gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
            if (bytes && !px)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t,
               const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, internal, w, h, d, border, format, type, px);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_tex_sub_image_3d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t xoff = (int32_t)f->ctx->x[2];
    int32_t yoff = (int32_t)f->ctx->x[3];
    int32_t zoff = (int32_t)f->ctx->x[4];
    int32_t w = (int32_t)f->ctx->x[5];
    int32_t h = (int32_t)f->ctx->x[6];
    int32_t d = (int32_t)f->ctx->x[7];
    uint32_t format = (uint32_t)c64_thunk_read_arg(f, 8);
    uint32_t type = (uint32_t)c64_thunk_read_arg(f, 9);
    uint64_t px_g = c64_thunk_read_arg(f, 10);
    void *owned = nullptr;
    const void *px = nullptr;
    if (px_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || px_g < 0x10000u) {
            px = (const void *)(uintptr_t)px_g;
        } else {
            size_t bytes = gl_image_byte_size(w, h, d, format, type, false);
            px = bytes ? gfx_read_buf(f, px_g, bytes, &owned) : nullptr;
            if (bytes && !px)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t,
               uint32_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, xoff, yoff, zoff, w, h, d, format, type, px);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_compressed_tex_2d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    uint32_t internal = (uint32_t)f->ctx->x[2];
    int32_t w = (int32_t)f->ctx->x[3];
    int32_t h = (int32_t)f->ctx->x[4];
    int32_t border = (int32_t)f->ctx->x[5];
    int32_t img_sz = (int32_t)f->ctx->x[6];
    uint64_t data_g = f->ctx->x[7];
    void *owned = nullptr;
    const void *data = nullptr;
    if (data_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
            data = (const void *)(uintptr_t)data_g;
        else if (img_sz > 0) {
            data = gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
            if (!data)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, internal, w, h, border, img_sz, data);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_compressed_tex_sub_2d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t xoff = (int32_t)f->ctx->x[2];
    int32_t yoff = (int32_t)f->ctx->x[3];
    int32_t w = (int32_t)f->ctx->x[4];
    int32_t h = (int32_t)f->ctx->x[5];
    uint32_t format = (uint32_t)f->ctx->x[6];
    int32_t img_sz = (int32_t)f->ctx->x[7];
    uint64_t data_g = c64_thunk_read_arg(f, 8);
    void *owned = nullptr;
    const void *data = nullptr;
    if (data_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
            data = (const void *)(uintptr_t)data_g;
        else if (img_sz > 0) {
            data = gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
            if (!data)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, int32_t,
               const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, xoff, yoff, w, h, format, img_sz, data);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_compressed_tex_3d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    uint32_t internal = (uint32_t)f->ctx->x[2];
    int32_t w = (int32_t)f->ctx->x[3];
    int32_t h = (int32_t)f->ctx->x[4];
    int32_t d = (int32_t)f->ctx->x[5];
    int32_t border = (int32_t)f->ctx->x[6];
    int32_t img_sz = (int32_t)f->ctx->x[7];
    uint64_t data_g = c64_thunk_read_arg(f, 8);
    void *owned = nullptr;
    const void *data = nullptr;
    if (data_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
            data = (const void *)(uintptr_t)data_g;
        else if (img_sz > 0) {
            data = gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
            if (!data)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
               const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, internal, w, h, d, border, img_sz, data);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_compressed_tex_sub_3d(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    int32_t level = (int32_t)f->ctx->x[1];
    int32_t xoff = (int32_t)f->ctx->x[2];
    int32_t yoff = (int32_t)f->ctx->x[3];
    int32_t zoff = (int32_t)f->ctx->x[4];
    int32_t w = (int32_t)f->ctx->x[5];
    int32_t h = (int32_t)f->ctx->x[6];
    int32_t d = (int32_t)f->ctx->x[7];
    uint32_t format = (uint32_t)c64_thunk_read_arg(f, 8);
    int32_t img_sz = (int32_t)c64_thunk_read_arg(f, 9);
    uint64_t data_g = c64_thunk_read_arg(f, 10);
    void *owned = nullptr;
    const void *data = nullptr;
    if (data_g) {
        if (host_gl_get_int(C64_GL_PIXEL_UNPACK_BUFFER_BINDING, 0) != 0 || data_g < 0x10000u)
            data = (const void *)(uintptr_t)data_g;
        else if (img_sz > 0) {
            data = gfx_read_buf(f, data_g, (size_t)img_sz, &owned);
            if (!data)
                return 0;
        }
    }
    void (*fn)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t,
               int32_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(target, level, xoff, yoff, zoff, w, h, d, format, img_sz, data);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_read_pixels(c64_native_frame *f, void *host_sym) {
    int32_t x = (int32_t)f->ctx->x[0];
    int32_t y = (int32_t)f->ctx->x[1];
    int32_t w = (int32_t)f->ctx->x[2];
    int32_t h = (int32_t)f->ctx->x[3];
    uint32_t format = (uint32_t)f->ctx->x[4];
    uint32_t type = (uint32_t)f->ctx->x[5];
    uint64_t dst_g = f->ctx->x[6];
    void *owned = nullptr;
    void *dst = nullptr;
    size_t bytes = 0;
    if (dst_g) {
        if (host_gl_get_int(C64_GL_PIXEL_PACK_BUFFER_BINDING, 0) != 0 || dst_g < 0x10000u) {
            dst = (void *)(uintptr_t)dst_g;
        } else {
            bytes = gl_image_byte_size(w, h, 1, format, type, true);
            dst = bytes ? gfx_write_begin(f, dst_g, bytes, &owned) : nullptr;
            if (bytes && !dst)
                return 0;
        }
    }
    void (*fn)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(x, y, w, h, format, type, dst);
    gfx_write_commit(f, dst_g, bytes, owned);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    return 1;
}

static uint64_t thunk_gl_readn_pixels(c64_native_frame *f, void *host_sym) {
    int32_t x = (int32_t)f->ctx->x[0];
    int32_t y = (int32_t)f->ctx->x[1];
    int32_t w = (int32_t)f->ctx->x[2];
    int32_t h = (int32_t)f->ctx->x[3];
    uint32_t format = (uint32_t)f->ctx->x[4];
    uint32_t type = (uint32_t)f->ctx->x[5];
    int32_t buf_sz = (int32_t)f->ctx->x[6];
    uint64_t dst_g = f->ctx->x[7];
    void *owned = nullptr;
    void *dst = nullptr;
    size_t bytes = buf_sz > 0 ? (size_t)buf_sz : 0u;
    if (dst_g) {
        if (host_gl_get_int(C64_GL_PIXEL_PACK_BUFFER_BINDING, 0) != 0 || dst_g < 0x10000u) {
            dst = (void *)(uintptr_t)dst_g;
            bytes = 0;
        } else if (bytes) {
            dst = gfx_write_begin(f, dst_g, bytes, &owned);
            if (!dst)
                return 0;
        }
    }
    void (*fn)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, int32_t, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(x, y, w, h, format, type, buf_sz, dst);
    gfx_write_commit(f, dst_g, bytes, owned);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    return 1;
}

/* --- glMapBufferRange / glUnmapBuffer / glGetBufferPointerv Host VM Bridge --- */

typedef struct {
    bool in_use;
    c64_vm *vm;
    uint32_t buffer_id;
    uint32_t target;
    uint64_t guest_va;
    size_t mapped_size;
} gl_mapped_buf;

static gl_mapped_buf gl_mapped_bufs[C64_GL_MAP_MAX];

static uint32_t gl_target_to_binding(uint32_t target) {
    switch (target) {
    case C64_GL_ARRAY_BUFFER:
        return C64_GL_ARRAY_BUFFER_BINDING;
    case C64_GL_ELEMENT_ARRAY_BUFFER:
        return C64_GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case C64_GL_PIXEL_PACK_BUFFER:
        return C64_GL_PIXEL_PACK_BUFFER_BINDING;
    case C64_GL_PIXEL_UNPACK_BUFFER:
        return C64_GL_PIXEL_UNPACK_BUFFER_BINDING;
    case C64_GL_UNIFORM_BUFFER:
        return C64_GL_UNIFORM_BUFFER_BINDING;
    case C64_GL_TRANSFORM_FEEDBACK_BUFFER:
        return C64_GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
    case C64_GL_SHADER_STORAGE_BUFFER:
        return C64_GL_SHADER_STORAGE_BUFFER_BINDING;
    case C64_GL_ATOMIC_COUNTER_BUFFER:
        return C64_GL_ATOMIC_COUNTER_BUFFER_BINDING;
    case C64_GL_DISPATCH_INDIRECT_BUFFER:
        return C64_GL_DISPATCH_INDIRECT_BUFFER_BINDING;
    case C64_GL_DRAW_INDIRECT_BUFFER:
        return C64_GL_DRAW_INDIRECT_BUFFER_BINDING;
    case C64_GL_TEXTURE_BUFFER:
        return C64_GL_TEXTURE_BUFFER_BINDING;
    case C64_GL_COPY_READ_BUFFER:
        return C64_GL_COPY_READ_BUFFER;
    case C64_GL_COPY_WRITE_BUFFER:
        return C64_GL_COPY_WRITE_BUFFER;
    default:
        return 0;
    }
}

static uint64_t thunk_gl_map_buffer_range(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    intptr_t offset = (intptr_t)f->ctx->x[1];
    intptr_t length = (intptr_t)f->ctx->x[2];
    uint32_t access = (uint32_t)f->ctx->x[3];
    if (length <= 0) {
        f->ctx->x[0] = 0;
        return 1;
    }
    void *(*fn)(uint32_t, intptr_t, intptr_t, uint32_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    void *hptr = fn(target, offset, length, access);
    if (!hptr) {
        f->ctx->x[0] = 0;
        return 1;
    }
    unsigned perm = C64_PERM_READ | ((access & C64_GL_MAP_WRITE_BIT) ? C64_PERM_WRITE : 0u);
    uint64_t gva = 0;
    size_t mapped_sz = 0;
    if (c64_thunk_vm_map_host(f->vm, hptr, (size_t)length, perm, &gva, &mapped_sz) != C64_OK) {
        /* Unmap on host if we could not expose to guest VM. */
        pthread_mutex_lock(&gfx_lock);
        gfx_api_init_locked();
        void *u = gfx_api.gles_handle ? dlsym(gfx_api.gles_handle, "glUnmapBuffer") : nullptr;
        pthread_mutex_unlock(&gfx_lock);
        if (u) {
            uint8_t (*ufn)(uint32_t);
            memcpy(&ufn, &u, sizeof(ufn));
            (void)ufn(target);
        }
        f->ctx->x[0] = 0;
        return 1;
    }
    uint32_t binding_enum = gl_target_to_binding(target);
    uint32_t buf_id = binding_enum ? (uint32_t)host_gl_get_int(binding_enum, 0) : 0u;
    pthread_mutex_lock(&gfx_lock);
    for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
        if (!gl_mapped_bufs[i].in_use) {
            gl_mapped_bufs[i] = (gl_mapped_buf){
                .in_use = true,
                .vm = f->vm,
                .buffer_id = buf_id,
                .target = target,
                .guest_va = gva,
                .mapped_size = mapped_sz,
            };
            break;
        }
    }
    pthread_mutex_unlock(&gfx_lock);
    f->ctx->x[0] = gva;
    return 1;
}

static uint64_t thunk_gl_unmap_buffer(c64_native_frame *f, void *host_sym) {
    uint32_t target = (uint32_t)f->ctx->x[0];
    uint32_t binding_enum = gl_target_to_binding(target);
    uint32_t buf_id = binding_enum ? (uint32_t)host_gl_get_int(binding_enum, 0) : 0u;

    uint64_t gva = 0;
    size_t mapped_sz = 0;
    pthread_mutex_lock(&gfx_lock);
    for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
        if (!gl_mapped_bufs[i].in_use || gl_mapped_bufs[i].vm != f->vm)
            continue;
        if ((buf_id && gl_mapped_bufs[i].buffer_id == buf_id) ||
            (!buf_id && gl_mapped_bufs[i].target == target)) {
            gva = gl_mapped_bufs[i].guest_va;
            mapped_sz = gl_mapped_bufs[i].mapped_size;
            gl_mapped_bufs[i].in_use = false;
            break;
        }
    }
    pthread_mutex_unlock(&gfx_lock);

    if (gva && mapped_sz)
        (void)c64_thunk_vm_unmap_host(f->vm, gva, mapped_sz);
    uint8_t (*fn)(uint32_t);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = fn(target);
    return 1;
}

static uint64_t thunk_gl_get_buffer_pointerv(c64_native_frame *f, void *host_sym) {
    (void)host_sym;
    uint32_t target = (uint32_t)f->ctx->x[0];
    uint32_t pname = (uint32_t)f->ctx->x[1];
    uint64_t out_g = f->ctx->x[2];
    if (pname != C64_GL_BUFFER_MAP_POINTER || !out_g)
        return 0;
    uint32_t binding_enum = gl_target_to_binding(target);
    uint32_t buf_id = binding_enum ? (uint32_t)host_gl_get_int(binding_enum, 0) : 0u;
    uint64_t gva = 0;
    pthread_mutex_lock(&gfx_lock);
    for (unsigned i = 0; i < C64_GL_MAP_MAX; ++i) {
        if (gl_mapped_bufs[i].in_use && gl_mapped_bufs[i].vm == f->vm &&
            ((buf_id && gl_mapped_bufs[i].buffer_id == buf_id) ||
             (!buf_id && gl_mapped_bufs[i].target == target))) {
            gva = gl_mapped_bufs[i].guest_va;
            break;
        }
    }
    pthread_mutex_unlock(&gfx_lock);
    (void)c64_vm_write(f->vm, out_g, &gva, sizeof(gva), nullptr);
    return 1;
}

/* --- Common High-VA-Safe GLES Array/String/InfoLog Marshallers --- */

static uint64_t thunk_gl_gen_objs(c64_native_frame *f, void *host_sym) {
    int32_t n = (int32_t)f->ctx->x[0];
    uint64_t dst_g = f->ctx->x[1];
    if (n <= 0 || !dst_g)
        return 1;
    if (n > 65536)
        return 0;
    size_t bytes = (size_t)n * sizeof(uint32_t);
    void *owned = nullptr;
    uint32_t *dst = gfx_write_begin(f, dst_g, bytes, &owned);
    if (!dst)
        return 0;
    void (*fn)(int32_t, uint32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(n, dst);
    gfx_write_commit(f, dst_g, bytes, owned);
    return 1;
}

static uint64_t thunk_gl_del_objs(c64_native_frame *f, void *host_sym) {
    int32_t n = (int32_t)f->ctx->x[0];
    uint64_t src_g = f->ctx->x[1];
    if (n <= 0 || !src_g)
        return 1;
    if (n > 65536)
        return 0;
    size_t bytes = (size_t)n * sizeof(uint32_t);
    void *owned = nullptr;
    const uint32_t *src = gfx_read_buf(f, src_g, bytes, &owned);
    if (!src)
        return 0;
    void (*fn)(int32_t, const uint32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(n, src);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_u_i_u32p(c64_native_frame *f, void *host_sym) {
    uint32_t a0 = (uint32_t)f->ctx->x[0];
    int32_t n = (int32_t)f->ctx->x[1];
    uint64_t src_g = f->ctx->x[2];
    if (n <= 0 || !src_g) {
        void (*fn)(uint32_t, int32_t, const uint32_t *);
        memcpy(&fn, &host_sym, sizeof(fn));
        fn(a0, n, nullptr);
        return 1;
    }
    if (n > 65536)
        return 0;
    void *owned = nullptr;
    const uint32_t *src = gfx_read_buf(f, src_g, (size_t)n * sizeof(uint32_t), &owned);
    if (!src)
        return 0;
    void (*fn)(uint32_t, int32_t, const uint32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(a0, n, src);
    free(owned);
    return 1;
}

static uint64_t thunk_gl_get_i32_16(c64_native_frame *f, void *host_sym) {
    uint32_t pname = (uint32_t)f->ctx->x[0];
    uint64_t dst_g = f->ctx->x[1];
    if (!dst_g)
        return 1;
    void *direct = c64_thunk_g2h(f, dst_g, 64, true);
    void (*fn)(uint32_t, int32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    if (direct) {
        fn(pname, direct);
        return 1;
    }
    /* High-VA fallback: preserve untouched trailing words by pre-reading. */
    int32_t tmp[16] = {0};
    size_t readable = 64;
    while (readable > 4 && c64_vm_read(f->vm, dst_g, tmp, readable, nullptr) != C64_OK)
        readable /= 2;
    if (readable == 4 && c64_vm_read(f->vm, dst_g, tmp, 4, nullptr) != C64_OK)
        return 0;
    fn(pname, tmp);
    (void)c64_vm_write(f->vm, dst_g, tmp, readable, nullptr);
    return 1;
}

static uint64_t thunk_gl_get_obj_iv(c64_native_frame *f, void *host_sym) {
    uint32_t a0 = (uint32_t)f->ctx->x[0];
    uint32_t a1 = (uint32_t)f->ctx->x[1];
    uint64_t dst_g = f->ctx->x[2];
    if (!dst_g)
        return 1;
    int32_t tmp[4] = {0};
    void (*fn)(uint32_t, uint32_t, int32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(a0, a1, tmp);
    (void)c64_vm_write(f->vm, dst_g, tmp, sizeof(int32_t), nullptr);
    return 1;
}

static uint64_t thunk_gl_info_log(c64_native_frame *f, void *host_sym) {
    uint32_t obj = (uint32_t)f->ctx->x[0];
    int32_t max_len = (int32_t)f->ctx->x[1];
    uint64_t len_g = f->ctx->x[2];
    uint64_t log_g = f->ctx->x[3];
    if (max_len < 0 || max_len > 1024 * 1024)
        return 0;
    void *owned = nullptr;
    char *buf = (log_g && max_len > 0) ? gfx_write_begin(f, log_g, (size_t)max_len, &owned) : nullptr;
    if (log_g && max_len > 0 && !buf)
        return 0;
    int32_t out_len = 0;
    void (*fn)(uint32_t, int32_t, int32_t *, char *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(obj, max_len, len_g ? &out_len : nullptr, buf);
    if (owned)
        gfx_write_commit(f, log_g, (size_t)max_len, owned);
    if (len_g)
        (void)c64_vm_write(f->vm, len_g, &out_len, sizeof(out_len), nullptr);
    return 1;
}

static uint64_t thunk_gl_get_loc(c64_native_frame *f, void *host_sym) {
    uint32_t prog = (uint32_t)f->ctx->x[0];
    char nbuf[512];
    const char *name = nullptr;
    if (!gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name))
        return 0;
    int32_t (*fn)(uint32_t, const char *);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = (uint64_t)(int64_t)fn(prog, name);
    return 1;
}

static uint64_t thunk_gl_get_u32_by_name(c64_native_frame *f, void *host_sym) {
    uint32_t prog = (uint32_t)f->ctx->x[0];
    char nbuf[512];
    const char *name = nullptr;
    if (!gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name))
        return 0;
    uint32_t (*fn)(uint32_t, const char *);
    memcpy(&fn, &host_sym, sizeof(fn));
    f->ctx->x[0] = fn(prog, name);
    return 1;
}

static uint64_t thunk_gl_bind_attrib_loc(c64_native_frame *f, void *host_sym) {
    uint32_t prog = (uint32_t)f->ctx->x[0];
    uint32_t idx = (uint32_t)f->ctx->x[1];
    char nbuf[512];
    const char *name = nullptr;
    if (!gfx_read_cstr(f, f->ctx->x[2], nbuf, sizeof(nbuf), &name))
        return 0;
    void (*fn)(uint32_t, uint32_t, const char *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(prog, idx, name);
    return 1;
}

static uint64_t gl_uniform_vec_common(c64_native_frame *f, void *host_sym, size_t elem_count) {
    int32_t loc = (int32_t)f->ctx->x[0];
    int32_t count = (int32_t)f->ctx->x[1];
    uint64_t val_g = f->ctx->x[2];
    if (count <= 0 || !val_g)
        return 1;
    if (count > 65536)
        return 0;
    size_t bytes = (size_t)count * elem_count * 4u;
    void *owned = nullptr;
    const void *val = gfx_read_buf(f, val_g, bytes, &owned);
    if (!val)
        return 0;
    void (*fn)(int32_t, int32_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(loc, count, val);
    free(owned);
    return 1;
}
static uint64_t thunk_gl_uvec1(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 1); }
static uint64_t thunk_gl_uvec2(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 2); }
static uint64_t thunk_gl_uvec3(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 3); }
static uint64_t thunk_gl_uvec4(c64_native_frame *f, void *s) { return gl_uniform_vec_common(f, s, 4); }

static uint64_t gl_uniform_mat_common(c64_native_frame *f, void *host_sym, size_t elems) {
    int32_t loc = (int32_t)f->ctx->x[0];
    int32_t count = (int32_t)f->ctx->x[1];
    uint8_t transpose = (uint8_t)f->ctx->x[2];
    uint64_t val_g = f->ctx->x[3];
    if (count <= 0 || !val_g)
        return 1;
    if (count > 65536)
        return 0;
    size_t bytes = (size_t)count * elems * sizeof(float);
    void *owned = nullptr;
    const float *val = gfx_read_buf(f, val_g, bytes, &owned);
    if (!val)
        return 0;
    void (*fn)(int32_t, int32_t, uint8_t, const float *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(loc, count, transpose, val);
    free(owned);
    return 1;
}
static uint64_t thunk_gl_umat4(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 4); }
static uint64_t thunk_gl_umat6(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 6); }
static uint64_t thunk_gl_umat8(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 8); }
static uint64_t thunk_gl_umat9(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 9); }
static uint64_t thunk_gl_umat12(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 12); }
static uint64_t thunk_gl_umat16(c64_native_frame *f, void *s) { return gl_uniform_mat_common(f, s, 16); }

static uint64_t thunk_gl_clear_buffer_v(c64_native_frame *f, void *host_sym) {
    uint32_t buf = (uint32_t)f->ctx->x[0];
    int32_t drawbuf = (int32_t)f->ctx->x[1];
    uint64_t val_g = f->ctx->x[2];
    uint32_t tmp[4] = {0};
    if (!val_g || c64_vm_read(f->vm, val_g, tmp, sizeof(tmp), nullptr) != C64_OK) {
        if (!val_g || c64_vm_read(f->vm, val_g, tmp, sizeof(uint32_t), nullptr) != C64_OK)
            return 0;
    }
    void (*fn)(uint32_t, int32_t, const void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(buf, drawbuf, tmp);
    return 1;
}

static uint64_t thunk_gl_shader_source(c64_native_frame *f, void *host_sym) {
    uint32_t shader = (uint32_t)f->ctx->x[0];
    int32_t count = (int32_t)f->ctx->x[1];
    uint64_t strings_g = f->ctx->x[2];
    uint64_t lengths_g = f->ctx->x[3];
    if (count < 0 || count > 1024)
        return 0;
    void *gptrs_owned = nullptr;
    void *lens_owned = nullptr;
    const uint64_t *gptrs =
        count ? gfx_read_buf(f, strings_g, (size_t)count * sizeof(uint64_t), &gptrs_owned) : nullptr;
    if (count && !gptrs)
        return 0;
    const int32_t *lens =
        (count && lengths_g)
            ? gfx_read_buf(f, lengths_g, (size_t)count * sizeof(int32_t), &lens_owned)
            : nullptr;
    if (count && lengths_g && !lens) {
        free(gptrs_owned);
        return 0;
    }
    const char *hptrs[1024] = {0};
    void *str_owned[1024] = {0};
    for (int32_t i = 0; i < count; ++i) {
        if (!gptrs[i]) {
            hptrs[i] = nullptr;
            continue;
        }
        if (lens && lens[i] >= 0) {
            size_t slen = (size_t)lens[i];
            hptrs[i] = slen ? gfx_read_buf(f, gptrs[i], slen, &str_owned[i]) : "";
            if (slen && !hptrs[i])
                goto fail;
        } else {
            const char *direct = c64_thunk_g2h(f, gptrs[i], 0, false);
            if (direct) {
                hptrs[i] = direct;
            } else {
                size_t cap = 4096, len = 0;
                char *buf = malloc(cap);
                if (!buf)
                    goto fail;
                for (;;) {
                    if (len + 1 >= cap) {
                        if (cap >= 4u * 1024u * 1024u) {
                            free(buf);
                            goto fail;
                        }
                        cap *= 2u;
                        char *nb = realloc(buf, cap);
                        if (!nb) {
                            free(buf);
                            goto fail;
                        }
                        buf = nb;
                    }
                    uint8_t b = 0;
                    if (c64_vm_read(f->vm, gptrs[i] + len, &b, 1, nullptr) != C64_OK) {
                        free(buf);
                        goto fail;
                    }
                    buf[len++] = (char)b;
                    if (!b)
                        break;
                }
                str_owned[i] = buf;
                hptrs[i] = buf;
            }
        }
    }
    void (*fn)(uint32_t, int32_t, const char *const *, const int32_t *);
    memcpy(&fn, &host_sym, sizeof(fn));
    fn(shader, count, hptrs, lens);
    for (int32_t i = 0; i < count; ++i)
        free(str_owned[i]);
    free(gptrs_owned);
    free(lens_owned);
    return 1;
fail:
    for (int32_t i = 0; i < count; ++i)
        free(str_owned[i]);
    free(gptrs_owned);
    free(lens_owned);
    return 0;
}

static const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name);
static const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name);
static const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name);

static uint64_t thunk_egl_get_proc_addr(c64_native_frame *f, void *host_sym) {
    char nbuf[256];
    const char *name = nullptr;
    if (!gfx_read_cstr(f, f->ctx->x[0], nbuf, sizeof(nbuf), &name) || !name)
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

static uint64_t thunk_vk_get_proc_addr(c64_native_frame *f, void *host_sym) {
    uint64_t handle = f->ctx->x[0];
    char nbuf[256];
    const char *name = nullptr;
    if (!gfx_read_cstr(f, f->ctx->x[1], nbuf, sizeof(nbuf), &name) || !name)
        return 0;
    void *(*fn)(void *, const char *);
    memcpy(&fn, &host_sym, sizeof(fn));
    void *resolved = fn((void *)(uintptr_t)handle, name);
    if (!resolved) {
        f->ctx->x[0] = 0;
        return 1;
    }
    const c64_host_sym_desc *desc = c64_graphics_find_vk_sym(name);
    if (!desc) {
        f->ctx->x[0] = 0;
        return 1;
    }
    f->ctx->x[0] = c64_thunk_alloc_dynamic_stub(f->vm, resolved, desc);
    return 1;
}

/* --- Vulkan Custom Marshallers (Reverse Callbacks & High-VA Enumeration) --- */

typedef struct {
    void *pUserData;
    void *pfnAllocation;
    void *pfnReallocation;
    void *pfnFree;
    void *pfnInternalAllocation;
    void *pfnInternalFree;
} host_vk_alloc_cbs;

static bool wrap_vk_alloc_cbs(c64_native_frame *f, uint64_t gaddr, host_vk_alloc_cbs *out) {
    if (!gaddr)
        return true;
    const uint64_t *raw = c64_thunk_g2h(f, gaddr, sizeof(host_vk_alloc_cbs), false);
    if (!raw)
        return false;
    out->pUserData = (void *)(uintptr_t)raw[0];
    out->pfnAllocation = raw[1] ? c64_thunk_callback_alloc(f->vm, raw[1]) : nullptr;
    out->pfnReallocation = raw[2] ? c64_thunk_callback_alloc(f->vm, raw[2]) : nullptr;
    out->pfnFree = raw[3] ? c64_thunk_callback_alloc(f->vm, raw[3]) : nullptr;
    out->pfnInternalAllocation = raw[4] ? c64_thunk_callback_alloc(f->vm, raw[4]) : nullptr;
    out->pfnInternalFree = raw[5] ? c64_thunk_callback_alloc(f->vm, raw[5]) : nullptr;
    if ((raw[1] && !out->pfnAllocation) || (raw[2] && !out->pfnReallocation) ||
        (raw[3] && !out->pfnFree))
        return false;
    return true;
}

static uint64_t vk_enum_bounce(c64_native_frame *f, void *host_sym, bool has_handle,
                               bool has_layer, bool returns_int, size_t elem_size) {
    unsigned arg = 0;
    uint64_t handle = has_handle ? f->ctx->x[arg++] : 0;
    uint64_t layer_g = has_layer ? f->ctx->x[arg++] : 0;
    uint64_t count_g = f->ctx->x[arg++];
    uint64_t arr_g = f->ctx->x[arg];
    const char *layer = nullptr;
    char layer_buf[256];
    if (layer_g && !gfx_read_cstr(f, layer_g, layer_buf, sizeof(layer_buf), &layer))
        return 0;
    uint32_t count = 0;
    if (count_g && c64_vm_read(f->vm, count_g, &count, sizeof(count), nullptr) != C64_OK)
        return 0;
    void *direct_arr = nullptr;
    void *bounce = nullptr;
    size_t bytes = 0;
    if (arr_g && count) {
        if (count > 65536u || elem_size > SIZE_MAX / count)
            return 0;
        bytes = (size_t)count * elem_size;
        direct_arr = c64_thunk_g2h(f, arr_g, bytes, true);
        if (!direct_arr) {
            bounce = malloc(bytes);
            if (!bounce)
                return 0;
        }
    }
    void *out_arr = direct_arr ? direct_arr : bounce;
    int32_t rc = 0;
    if (!has_handle && has_layer) {
        int32_t (*fn)(const char *, uint32_t *, void *);
        memcpy(&fn, &host_sym, sizeof(fn));
        rc = fn(layer, count_g ? &count : nullptr, out_arr);
    } else if (!has_handle && !has_layer) {
        int32_t (*fn)(uint32_t *, void *);
        memcpy(&fn, &host_sym, sizeof(fn));
        rc = fn(count_g ? &count : nullptr, out_arr);
    } else if (has_handle && has_layer) {
        int32_t (*fn)(void *, const char *, uint32_t *, void *);
        memcpy(&fn, &host_sym, sizeof(fn));
        rc = fn((void *)(uintptr_t)handle, layer, count_g ? &count : nullptr, out_arr);
    } else if (returns_int) {
        int32_t (*fn)(void *, uint32_t *, void *);
        memcpy(&fn, &host_sym, sizeof(fn));
        rc = fn((void *)(uintptr_t)handle, count_g ? &count : nullptr, out_arr);
    } else {
        void (*fn)(void *, uint32_t *, void *);
        memcpy(&fn, &host_sym, sizeof(fn));
        fn((void *)(uintptr_t)handle, count_g ? &count : nullptr, out_arr);
    }
    if (bounce) {
        if ((!returns_int || rc >= 0) && count) {
            size_t write_bytes = (size_t)count * elem_size;
            if (write_bytes > bytes)
                write_bytes = bytes;
            (void)c64_vm_write(f->vm, arr_g, bounce, write_bytes, nullptr);
        }
        free(bounce);
    }
    if (count_g)
        (void)c64_vm_write(f->vm, count_g, &count, sizeof(count), nullptr);
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    if (returns_int)
        f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_vk_enum_inst_ext(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, false, true, true, 260);
}
static uint64_t thunk_vk_enum_inst_layer(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, false, false, true, 520);
}
static uint64_t thunk_vk_enum_dev_ext(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, true, true, true, 260);
}
static uint64_t thunk_vk_enum_dev_layer(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, true, false, true, 520);
}
static uint64_t thunk_vk_enum_phys_devs(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, true, false, true, 8);
}
static uint64_t thunk_vk_get_queue_props(c64_native_frame *f, void *s) {
    return vk_enum_bounce(f, s, true, false, false, 24);
}

typedef struct {
    uint32_t sType;
    uint32_t pad0;
    uint64_t pNext;
    uint32_t flags;
    uint32_t pad1;
    uint64_t pApplicationInfo;
    uint32_t enabledLayerCount;
    uint32_t pad2;
    uint64_t ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    uint32_t pad3;
    uint64_t ppEnabledExtensionNames;
} guest_vk_inst_ci;

static bool marshal_cstr_array(c64_native_frame *f, uint64_t arr_g, uint32_t count,
                               const char **out_ptrs, char *str_pool, size_t pool_sz) {
    if (!count)
        return true;
    if (!arr_g || count > 256)
        return false;
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t sp = 0;
        if (c64_vm_read(f->vm, arr_g + (uint64_t)i * 8u, &sp, sizeof(sp), nullptr) != C64_OK)
            return false;
        if (!sp) {
            out_ptrs[i] = nullptr;
            continue;
        }
        const char *direct = c64_thunk_g2h(f, sp, 0, false);
        if (direct && sp < C64_APERTURE) {
            out_ptrs[i] = direct;
            continue;
        }
        out_ptrs[i] = str_pool + pos;
        while (pos < pool_sz) {
            uint8_t b = 0;
            if (c64_vm_read(f->vm, sp++, &b, 1, nullptr) != C64_OK)
                return false;
            str_pool[pos++] = (char)b;
            if (!b)
                break;
        }
        if (pos == pool_sz && str_pool[pos - 1] != '\0')
            return false;
    }
    return true;
}

static uint64_t thunk_vk_create_instance(c64_native_frame *f, void *host_sym) {
    if (f->bias != 0)
        return 0;
    guest_vk_inst_ci ci;
    if (!f->ctx->x[0] || !f->ctx->x[2] ||
        c64_vm_read(f->vm, f->ctx->x[0], &ci, sizeof(ci), nullptr) != C64_OK)
        return 0;
    if (ci.pNext >= C64_APERTURE || ci.pApplicationInfo >= C64_APERTURE)
        return 0;
    const char *layers[256], *exts[256];
    char pool[8192];
    if (!marshal_cstr_array(f, ci.ppEnabledLayerNames, ci.enabledLayerCount, layers, pool,
                            sizeof(pool) / 2) ||
        !marshal_cstr_array(f, ci.ppEnabledExtensionNames, ci.enabledExtensionCount, exts,
                            pool + sizeof(pool) / 2, sizeof(pool) / 2))
        return 0;
    ci.ppEnabledLayerNames = ci.enabledLayerCount ? (uintptr_t)layers : 0;
    ci.ppEnabledExtensionNames = ci.enabledExtensionCount ? (uintptr_t)exts : 0;
    host_vk_alloc_cbs cbs;
    if (!wrap_vk_alloc_cbs(f, f->ctx->x[1], &cbs))
        return 0;
    void *inst = nullptr;
    int32_t (*fn)(const void *, const void *, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int32_t rc = fn(&ci, f->ctx->x[1] ? &cbs : nullptr, &inst);
    if (c64_vm_write(f->vm, f->ctx->x[2], &inst, sizeof(inst), nullptr) != C64_OK)
        return 0;
    if (f->reservation)
        c64_reservation_clear((c64_reservation *)f->reservation);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

static uint64_t thunk_vk_create_device(c64_native_frame *f, void *host_sym) {
    if (f->bias != 0)
        return 0;
    void *phys = (void *)(uintptr_t)f->ctx->x[0];
    const void *ci = c64_thunk_g2h(f, f->ctx->x[1], 0, false);
    void *out = c64_thunk_g2h(f, f->ctx->x[3], sizeof(void *), true);
    if (!ci || !out)
        return 0;
    host_vk_alloc_cbs cbs;
    if (!wrap_vk_alloc_cbs(f, f->ctx->x[2], &cbs))
        return 0;
    int32_t (*fn)(void *, const void *, const void *, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int32_t rc = fn(phys, ci, f->ctx->x[2] ? &cbs : nullptr, out);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
    return 1;
}

typedef struct {
    uint32_t sType;
    uint32_t pad0;
    const void *pNext;
    uint32_t flags;
    uint32_t messageSeverity;
    uint32_t messageType;
    uint32_t pad1;
    void *pfnUserCallback;
    void *pUserData;
} host_vk_debug_ci;

static uint64_t thunk_vk_create_debug_messenger(c64_native_frame *f, void *host_sym) {
    if (f->bias != 0)
        return 0;
    void *inst = (void *)(uintptr_t)f->ctx->x[0];
    const host_vk_debug_ci *gci = c64_thunk_g2h(f, f->ctx->x[1], sizeof(*gci), false);
    void *out = c64_thunk_g2h(f, f->ctx->x[3], sizeof(uint64_t), true);
    if (!gci || !out)
        return 0;
    host_vk_debug_ci hci = *gci;
    uint64_t gcb = (uint64_t)(uintptr_t)gci->pfnUserCallback;
    hci.pfnUserCallback = gcb ? c64_thunk_callback_alloc(f->vm, gcb) : nullptr;
    if (gcb && !hci.pfnUserCallback)
        return 0;
    host_vk_alloc_cbs cbs;
    if (!wrap_vk_alloc_cbs(f, f->ctx->x[2], &cbs))
        return 0;
    int32_t (*fn)(void *, const void *, const void *, void *);
    memcpy(&fn, &host_sym, sizeof(fn));
    int32_t rc = fn(inst, &hci, f->ctx->x[2] ? &cbs : nullptr, out);
    f->ctx->x[0] = (uint64_t)(int64_t)rc;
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
    {"eglGetProcAddress", nullptr, thunk_egl_get_proc_addr, false},
};

/* --- libGLESv2.so / libGLESv2.so.2 / libGL.so.1 Descriptor Table (GLES 2.0–3.2) --- */

static const char *const libgles2_names[] = {"libGLESv2.so.2", "libGLESv2.so", nullptr};
static const char *const libgl_names[] = {"libGL.so.1", "libGL.so", nullptr};
static const c64_host_sym_desc gl_syms[] = {
    /* Queries & State */
    {"glGetError", "u:", nullptr, false},
    {"glGetGraphicsResetStatus", "u:", nullptr, false},
    {"glGetString", "s:u", nullptr, false},
    {"glGetStringi", "s:uu", nullptr, false},
    {"glGetIntegerv", nullptr, thunk_gl_get_i32_16, false},
    {"glGetInteger64v", "v:uw", nullptr, false},
    {"glGetIntegeri_v", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetInteger64i_v", "v:uuw", nullptr, false},
    {"glGetFloatv", nullptr, thunk_gl_get_i32_16, false},
    {"glGetBooleanv", nullptr, thunk_gl_get_i32_16, false},
    {"glGetBooleani_v", "v:uuw", nullptr, false},
    {"glEnable", "v:u", nullptr, false},
    {"glDisable", "v:u", nullptr, false},
    {"glIsEnabled", "u:u", nullptr, false},
    {"glEnablei", "v:uu", nullptr, false},
    {"glDisablei", "v:uu", nullptr, false},
    {"glIsEnabledi", "u:uu", nullptr, false},
    {"glViewport", "v:iiii", nullptr, false},
    {"glScissor", "v:iiii", nullptr, false},
    {"glClear", "v:u", nullptr, false},
    {"glClearColor", "v:ffff", nullptr, false},
    {"glClearDepthf", "v:f", nullptr, false},
    {"glClearDepth", "v:d", nullptr, false},
    {"glClearStencil", "v:i", nullptr, false},
    {"glClearBufferiv", nullptr, thunk_gl_clear_buffer_v, false},
    {"glClearBufferuiv", nullptr, thunk_gl_clear_buffer_v, false},
    {"glClearBufferfv", nullptr, thunk_gl_clear_buffer_v, false},
    {"glClearBufferfi", "v:uifi", nullptr, false},
    {"glColorMask", "v:uuuu", nullptr, false},
    {"glColorMaski", "v:uuuuu", nullptr, false},
    {"glDepthMask", "v:u", nullptr, false},
    {"glDepthFunc", "v:u", nullptr, false},
    {"glDepthRangef", "v:ff", nullptr, false},
    {"glDepthRange", "v:dd", nullptr, false},
    {"glStencilFunc", "v:uiu", nullptr, false},
    {"glStencilFuncSeparate", "v:uuiu", nullptr, false},
    {"glStencilOp", "v:uuu", nullptr, false},
    {"glStencilOpSeparate", "v:uuuu", nullptr, false},
    {"glStencilMask", "v:u", nullptr, false},
    {"glStencilMaskSeparate", "v:uu", nullptr, false},
    {"glBlendFunc", "v:uu", nullptr, false},
    {"glBlendFuncSeparate", "v:uuuu", nullptr, false},
    {"glBlendFunci", "v:uuu", nullptr, false},
    {"glBlendFuncSeparatei", "v:uuuuu", nullptr, false},
    {"glBlendEquation", "v:u", nullptr, false},
    {"glBlendEquationSeparate", "v:uu", nullptr, false},
    {"glBlendEquationi", "v:uu", nullptr, false},
    {"glBlendEquationSeparatei", "v:uuu", nullptr, false},
    {"glBlendColor", "v:ffff", nullptr, false},
    {"glBlendBarrier", "v:", nullptr, false},
    {"glCullFace", "v:u", nullptr, false},
    {"glFrontFace", "v:u", nullptr, false},
    {"glLineWidth", "v:f", nullptr, false},
    {"glPolygonOffset", "v:ff", nullptr, false},
    {"glSampleCoverage", "v:fu", nullptr, false},
    {"glSampleMaski", "v:uu", nullptr, false},
    {"glMinSampleShading", "v:f", nullptr, false},
    {"glPrimitiveBoundingBox", "v:ffffffff", nullptr, false},
    {"glPixelStorei", "v:ui", nullptr, false},
    {"glHint", "v:uu", nullptr, false},
    {"glFlush", "v:", nullptr, false},
    {"glFinish", "v:", nullptr, false},
    {"glReadPixels", nullptr, thunk_gl_read_pixels, false},
    {"glReadnPixels", nullptr, thunk_gl_readn_pixels, false},
    {"glReadBuffer", "v:u", nullptr, false},
    /* Buffers & Vertex Arrays (GLES 2.0–3.2) */
    {"glGenBuffers", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteBuffers", nullptr, thunk_gl_del_objs, false},
    {"glIsBuffer", "u:u", nullptr, false},
    {"glBindBuffer", "v:uu", nullptr, false},
    {"glBindBufferBase", "v:uuu", nullptr, false},
    {"glBindBufferRange", "v:uuull", nullptr, false},
    {"glBufferData", nullptr, thunk_gl_buffer_data, false},
    {"glBufferSubData", nullptr, thunk_gl_buffer_sub_data, false},
    {"glCopyBufferSubData", "v:uulll", nullptr, false},
    {"glMapBufferRange", nullptr, thunk_gl_map_buffer_range, false},
    {"glUnmapBuffer", nullptr, thunk_gl_unmap_buffer, false},
    {"glFlushMappedBufferRange", "v:ull", nullptr, false},
    {"glGetBufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetBufferParameteri64v", "v:uuw", nullptr, false},
    {"glGetBufferPointerv", nullptr, thunk_gl_get_buffer_pointerv, false},
    {"glGenVertexArrays", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteVertexArrays", nullptr, thunk_gl_del_objs, false},
    {"glIsVertexArray", "u:u", nullptr, false},
    {"glBindVertexArray", "v:u", nullptr, false},
    {"glEnableVertexAttribArray", "v:u", nullptr, false},
    {"glDisableVertexAttribArray", "v:u", nullptr, false},
    {"glVertexAttribPointer", "v:uiuuio", nullptr, false},
    {"glVertexAttribIPointer", "v:uiuio", nullptr, false},
    {"glVertexAttribDivisor", "v:uu", nullptr, false},
    {"glVertexAttrib1f", "v:uf", nullptr, false},
    {"glVertexAttrib2f", "v:uff", nullptr, false},
    {"glVertexAttrib3f", "v:ufff", nullptr, false},
    {"glVertexAttrib4f", "v:uffff", nullptr, false},
    {"glVertexAttrib1fv", "v:up", nullptr, false},
    {"glVertexAttrib2fv", "v:up", nullptr, false},
    {"glVertexAttrib3fv", "v:up", nullptr, false},
    {"glVertexAttrib4fv", "v:up", nullptr, false},
    {"glVertexAttribI4i", "v:uiiii", nullptr, false},
    {"glVertexAttribI4ui", "v:uuuuu", nullptr, false},
    {"glVertexAttribI4iv", "v:up", nullptr, false},
    {"glVertexAttribI4uiv", "v:up", nullptr, false},
    {"glGetVertexAttribfv", "v:uuw", nullptr, false},
    {"glGetVertexAttribiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetVertexAttribIiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetVertexAttribIuiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glBindVertexBuffer", "v:uuli", nullptr, false},
    {"glVertexAttribFormat", "v:uiuuu", nullptr, false},
    {"glVertexAttribIFormat", "v:uiuu", nullptr, false},
    {"glVertexAttribBinding", "v:uu", nullptr, false},
    {"glVertexBindingDivisor", "v:uu", nullptr, false},
    /* Textures & Samplers (GLES 2.0–3.2) */
    {"glGenTextures", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteTextures", nullptr, thunk_gl_del_objs, false},
    {"glIsTexture", "u:u", nullptr, false},
    {"glBindTexture", "v:uu", nullptr, false},
    {"glActiveTexture", "v:u", nullptr, false},
    {"glTexImage2D", nullptr, thunk_gl_tex_image_2d, false},
    {"glTexSubImage2D", nullptr, thunk_gl_tex_sub_image_2d, false},
    {"glTexStorage2D", "v:uiuii", nullptr, false},
    {"glTexStorage2DMultisample", "v:uiuiiu", nullptr, false},
    {"glTexStorage3D", "v:uiuiii", nullptr, false},
    {"glTexImage3D", nullptr, thunk_gl_tex_image_3d, false},
    {"glTexSubImage3D", nullptr, thunk_gl_tex_sub_image_3d, false},
    {"glCompressedTexImage2D", nullptr, thunk_gl_compressed_tex_2d, false},
    {"glCompressedTexSubImage2D", nullptr, thunk_gl_compressed_tex_sub_2d, false},
    {"glCompressedTexImage3D", nullptr, thunk_gl_compressed_tex_3d, false},
    {"glCompressedTexSubImage3D", nullptr, thunk_gl_compressed_tex_sub_3d, false},
    {"glCopyTexImage2D", "v:uiuiiiii", nullptr, false},
    {"glCopyTexSubImage2D", "v:uiiiiiii", nullptr, false},
    {"glCopyTexSubImage3D", "v:uiiiiiiii", nullptr, false},
    {"glCopyImageSubData", "v:uuiiiiuuiiiiiii", nullptr, false},
    {"glTexBuffer", "v:uuu", nullptr, false},
    {"glTexBufferRange", "v:uuull", nullptr, false},
    {"glTexParameteri", "v:uui", nullptr, false},
    {"glTexParameterf", "v:uuf", nullptr, false},
    {"glTexParameteriv", "v:uup", nullptr, false},
    {"glTexParameterfv", "v:uup", nullptr, false},
    {"glTexParameterIiv", "v:uup", nullptr, false},
    {"glTexParameterIuiv", "v:uup", nullptr, false},
    {"glGetTexParameteriv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetTexParameterfv", "v:uuw", nullptr, false},
    {"glGetTexLevelParameteriv", "v:uiuw", nullptr, false},
    {"glGetTexLevelParameterfv", "v:uiuw", nullptr, false},
    {"glGenerateMipmap", "v:u", nullptr, false},
    {"glGenSamplers", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteSamplers", nullptr, thunk_gl_del_objs, false},
    {"glIsSampler", "u:u", nullptr, false},
    {"glBindSampler", "v:uu", nullptr, false},
    {"glSamplerParameteri", "v:uui", nullptr, false},
    {"glSamplerParameterf", "v:uuf", nullptr, false},
    {"glSamplerParameteriv", "v:uup", nullptr, false},
    {"glSamplerParameterfv", "v:uup", nullptr, false},
    {"glGetSamplerParameteriv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetSamplerParameterfv", "v:uuw", nullptr, false},
    {"glEGLImageTargetTexture2DOES", "v:ul", nullptr, false},
    {"glEGLImageTargetRenderbufferStorageOES", "v:ul", nullptr, false},
    /* Framebuffers & Renderbuffers (GLES 2.0–3.2) */
    {"glGenFramebuffers", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteFramebuffers", nullptr, thunk_gl_del_objs, false},
    {"glIsFramebuffer", "u:u", nullptr, false},
    {"glBindFramebuffer", "v:uu", nullptr, false},
    {"glFramebufferTexture2D", "v:uuuui", nullptr, false},
    {"glFramebufferTextureLayer", "v:uuuii", nullptr, false},
    {"glFramebufferTexture", "v:uuui", nullptr, false},
    {"glFramebufferRenderbuffer", "v:uuuu", nullptr, false},
    {"glFramebufferParameteri", "v:uui", nullptr, false},
    {"glGetFramebufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetFramebufferAttachmentParameteriv", "v:uuuw", nullptr, false},
    {"glCheckFramebufferStatus", "u:u", nullptr, false},
    {"glBlitFramebuffer", "v:iiiiiiiiuu", nullptr, false},
    {"glDrawBuffers", nullptr, thunk_gl_del_objs, false},
    {"glInvalidateFramebuffer", nullptr, thunk_gl_u_i_u32p, false},
    {"glInvalidateSubFramebuffer", "v:uipiiii", nullptr, false},
    {"glGenRenderbuffers", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteRenderbuffers", nullptr, thunk_gl_del_objs, false},
    {"glIsRenderbuffer", "u:u", nullptr, false},
    {"glBindRenderbuffer", "v:uu", nullptr, false},
    {"glRenderbufferStorage", "v:uuii", nullptr, false},
    {"glRenderbufferStorageMultisample", "v:uiuii", nullptr, false},
    {"glGetRenderbufferParameteriv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetInternalformativ", "v:uuuiw", nullptr, false},
    {"glGetMultisamplefv", "v:uuw", nullptr, false},
    /* Shaders, Programs, Pipelines & Compute (GLES 2.0–3.2) */
    {"glCreateShader", "u:u", nullptr, false},
    {"glDeleteShader", "v:u", nullptr, false},
    {"glIsShader", "u:u", nullptr, false},
    {"glShaderSource", nullptr, thunk_gl_shader_source, false},
    {"glCompileShader", "v:u", nullptr, false},
    {"glReleaseShaderCompiler", "v:", nullptr, false},
    {"glGetShaderiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetShaderInfoLog", nullptr, thunk_gl_info_log, false},
    {"glGetShaderSource", nullptr, thunk_gl_info_log, false},
    {"glGetShaderPrecisionFormat", "v:uuww", nullptr, false},
    {"glCreateProgram", "u:", nullptr, false},
    {"glDeleteProgram", "v:u", nullptr, false},
    {"glIsProgram", "u:u", nullptr, false},
    {"glAttachShader", "v:uu", nullptr, false},
    {"glDetachShader", "v:uu", nullptr, false},
    {"glLinkProgram", "v:u", nullptr, false},
    {"glValidateProgram", "v:u", nullptr, false},
    {"glUseProgram", "v:u", nullptr, false},
    {"glGetProgramiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetProgramInfoLog", nullptr, thunk_gl_info_log, false},
    {"glGetAttachedShaders", "v:uiww", nullptr, false},
    {"glGetActiveAttrib", "v:uuiwwww", nullptr, false},
    {"glGetActiveUniform", "v:uuiwwww", nullptr, false},
    {"glGetUniformLocation", nullptr, thunk_gl_get_loc, false},
    {"glGetAttribLocation", nullptr, thunk_gl_get_loc, false},
    {"glBindAttribLocation", nullptr, thunk_gl_bind_attrib_loc, false},
    {"glGetUniformBlockIndex", nullptr, thunk_gl_get_u32_by_name, false},
    {"glUniformBlockBinding", "v:uuu", nullptr, false},
    {"glGetUniformIndices", "v:uipw", nullptr, false},
    {"glGetActiveUniformsiv", "v:uipuw", nullptr, false},
    {"glGetActiveUniformBlockiv", "v:uuuw", nullptr, false},
    {"glGetActiveUniformBlockName", "v:uuiww", nullptr, false},
    {"glGetUniformfv", "v:uiw", nullptr, false},
    {"glGetUniformiv", "v:uiw", nullptr, false},
    {"glGetUniformuiv", "v:uiw", nullptr, false},
    {"glGetProgramBinary", "v:uiwww", nullptr, false},
    {"glProgramBinary", "v:uupi", nullptr, false},
    {"glProgramParameteri", "v:uui", nullptr, false},
    {"glUseProgramStages", "v:uuu", nullptr, false},
    {"glActiveShaderProgram", "v:uu", nullptr, false},
    {"glBindProgramPipeline", "v:u", nullptr, false},
    {"glDeleteProgramPipelines", nullptr, thunk_gl_del_objs, false},
    {"glGenProgramPipelines", nullptr, thunk_gl_gen_objs, false},
    {"glIsProgramPipeline", "u:u", nullptr, false},
    {"glGetProgramPipelineiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glValidateProgramPipeline", "v:u", nullptr, false},
    {"glGetProgramPipelineInfoLog", nullptr, thunk_gl_info_log, false},
    {"glDispatchCompute", "v:uuu", nullptr, false},
    {"glDispatchComputeIndirect", "v:l", nullptr, false},
    {"glMemoryBarrier", "v:u", nullptr, false},
    {"glMemoryBarrierByRegion", "v:u", nullptr, false},
    {"glBindImageTexture", "v:uuiuiuu", nullptr, false},
    {"glGetProgramInterfaceiv", "v:uuuw", nullptr, false},
    {"glGetProgramResourceIndex", "u:uup", nullptr, false},
    {"glGetProgramResourceName", "v:uuuiww", nullptr, false},
    {"glGetProgramResourceiv", "v:uuuipiw", nullptr, false},
    {"glGetProgramResourceLocation", "i:uup", nullptr, false},
    /* Uniforms (Scalar, Vector, Unsigned, Non-Square Matrices) */
    {"glUniform1i", "v:ii", nullptr, false},
    {"glUniform2i", "v:iii", nullptr, false},
    {"glUniform3i", "v:iiii", nullptr, false},
    {"glUniform4i", "v:iiiii", nullptr, false},
    {"glUniform1ui", "v:iu", nullptr, false},
    {"glUniform2ui", "v:iuu", nullptr, false},
    {"glUniform3ui", "v:iuuu", nullptr, false},
    {"glUniform4ui", "v:iuuuu", nullptr, false},
    {"glUniform1f", "v:if", nullptr, false},
    {"glUniform2f", "v:iff", nullptr, false},
    {"glUniform3f", "v:ifff", nullptr, false},
    {"glUniform4f", "v:iffff", nullptr, false},
    {"glUniform1iv", nullptr, thunk_gl_uvec1, false},
    {"glUniform2iv", nullptr, thunk_gl_uvec2, false},
    {"glUniform3iv", nullptr, thunk_gl_uvec3, false},
    {"glUniform4iv", nullptr, thunk_gl_uvec4, false},
    {"glUniform1uiv", nullptr, thunk_gl_uvec1, false},
    {"glUniform2uiv", nullptr, thunk_gl_uvec2, false},
    {"glUniform3uiv", nullptr, thunk_gl_uvec3, false},
    {"glUniform4uiv", nullptr, thunk_gl_uvec4, false},
    {"glUniform1fv", nullptr, thunk_gl_uvec1, false},
    {"glUniform2fv", nullptr, thunk_gl_uvec2, false},
    {"glUniform3fv", nullptr, thunk_gl_uvec3, false},
    {"glUniform4fv", nullptr, thunk_gl_uvec4, false},
    {"glUniformMatrix2fv", nullptr, thunk_gl_umat4, false},
    {"glUniformMatrix3fv", nullptr, thunk_gl_umat9, false},
    {"glUniformMatrix4fv", nullptr, thunk_gl_umat16, false},
    {"glUniformMatrix2x3fv", nullptr, thunk_gl_umat6, false},
    {"glUniformMatrix3x2fv", nullptr, thunk_gl_umat6, false},
    {"glUniformMatrix2x4fv", nullptr, thunk_gl_umat8, false},
    {"glUniformMatrix4x2fv", nullptr, thunk_gl_umat8, false},
    {"glUniformMatrix3x4fv", nullptr, thunk_gl_umat12, false},
    {"glUniformMatrix4x3fv", nullptr, thunk_gl_umat12, false},
    /* Drawing, Queries, Transform Feedback, Sync & Debug */
    {"glDrawArrays", "v:uii", nullptr, false},
    {"glDrawArraysInstanced", "v:uiii", nullptr, false},
    {"glDrawArraysIndirect", "v:uo", nullptr, false},
    {"glDrawElements", "v:uiuo", nullptr, false},
    {"glDrawElementsInstanced", "v:uiuoi", nullptr, false},
    {"glDrawRangeElements", "v:uuuiuo", nullptr, false},
    {"glDrawElementsIndirect", "v:uuo", nullptr, false},
    {"glDrawElementsBaseVertex", "v:uiuoi", nullptr, false},
    {"glDrawRangeElementsBaseVertex", "v:uuuiuoi", nullptr, false},
    {"glDrawElementsInstancedBaseVertex", "v:uiuoii", nullptr, false},
    {"glGenQueries", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteQueries", nullptr, thunk_gl_del_objs, false},
    {"glIsQuery", "u:u", nullptr, false},
    {"glBeginQuery", "v:uu", nullptr, false},
    {"glEndQuery", "v:u", nullptr, false},
    {"glGetQueryiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGetQueryObjectuiv", nullptr, thunk_gl_get_obj_iv, false},
    {"glGenTransformFeedbacks", nullptr, thunk_gl_gen_objs, false},
    {"glDeleteTransformFeedbacks", nullptr, thunk_gl_del_objs, false},
    {"glBindTransformFeedback", "v:uu", nullptr, false},
    {"glIsTransformFeedback", "u:u", nullptr, false},
    {"glBeginTransformFeedback", "v:u", nullptr, false},
    {"glEndTransformFeedback", "v:", nullptr, false},
    {"glPauseTransformFeedback", "v:", nullptr, false},
    {"glResumeTransformFeedback", "v:", nullptr, false},
    {"glGetTransformFeedbackVarying", "v:uuiwwww", nullptr, false},
    {"glFenceSync", "l:uu", nullptr, false},
    {"glIsSync", "u:l", nullptr, false},
    {"glDeleteSync", "v:l", nullptr, false},
    {"glClientWaitSync", "u:lul", nullptr, false},
    {"glWaitSync", "v:lul", nullptr, false},
    {"glGetSynciv", "v:luiww", nullptr, false},
    {"glDebugMessageCallback", "v:cp", nullptr, false},
    {"glDebugMessageCallbackKHR", "v:cp", nullptr, false},
    {"glDebugMessageControl", "v:uuuipu", nullptr, false},
    {"glDebugMessageInsert", "v:uuuuip", nullptr, false},
    {"glPushDebugGroup", "v:uuip", nullptr, false},
    {"glPopDebugGroup", "v:", nullptr, false},
    {"glObjectLabel", "v:uuip", nullptr, false},
    {"glGetObjectLabel", "v:uuiww", nullptr, false},
    {"glXGetProcAddress", nullptr, thunk_egl_get_proc_addr, false},
    {"glXGetProcAddressARB", nullptr, thunk_egl_get_proc_addr, false},
};

/* --- libvulkan.so.1 Descriptor Table --- */

static const char *const libvulkan_names[] = {"libvulkan.so.1", "libvulkan.so", nullptr};
static const c64_host_sym_desc vk_syms[] = {
    {"vkGetInstanceProcAddr", nullptr, thunk_vk_get_proc_addr, false},
    {"vkGetDeviceProcAddr", nullptr, thunk_vk_get_proc_addr, false},
    {"vkCreateInstance", nullptr, thunk_vk_create_instance, true},
    {"vkCreateDevice", nullptr, thunk_vk_create_device, true},
    {"vkCreateDebugUtilsMessengerEXT", nullptr, thunk_vk_create_debug_messenger, true},
    {"vkDestroyDebugUtilsMessengerEXT", "v:llp", nullptr, true},
    {"vkEnumerateInstanceVersion", "i:w", nullptr, false},
    {"vkEnumerateInstanceExtensionProperties", nullptr, thunk_vk_enum_inst_ext, false},
    {"vkEnumerateInstanceLayerProperties", nullptr, thunk_vk_enum_inst_layer, false},
    {"vkDestroyInstance", "v:lp", nullptr, true},
    {"vkEnumeratePhysicalDevices", nullptr, thunk_vk_enum_phys_devs, false},
    {"vkGetPhysicalDeviceProperties", "v:lw", nullptr, false},
    {"vkGetPhysicalDeviceProperties2", "v:lw", nullptr, true},
    {"vkGetPhysicalDeviceFeatures", "v:lw", nullptr, false},
    {"vkGetPhysicalDeviceFeatures2", "v:lw", nullptr, true},
    {"vkGetPhysicalDeviceQueueFamilyProperties", nullptr, thunk_vk_get_queue_props, false},
    {"vkGetPhysicalDeviceQueueFamilyProperties2", "v:lww", nullptr, true},
    {"vkGetPhysicalDeviceMemoryProperties", "v:lw", nullptr, false},
    {"vkGetPhysicalDeviceMemoryProperties2", "v:lw", nullptr, true},
    {"vkGetPhysicalDeviceFormatProperties", "v:luw", nullptr, false},
    {"vkGetPhysicalDeviceImageFormatProperties", "i:luuuuuw", nullptr, false},
    {"vkEnumerateDeviceExtensionProperties", nullptr, thunk_vk_enum_dev_ext, false},
    {"vkEnumerateDeviceLayerProperties", nullptr, thunk_vk_enum_dev_layer, false},
    {"vkDestroyDevice", "v:lp", nullptr, true},
    {"vkGetDeviceQueue", "v:luuw", nullptr, false},
    {"vkQueueSubmit", "i:lupl", nullptr, true},
    {"vkQueueWaitIdle", "i:l", nullptr, false},
    {"vkDeviceWaitIdle", "i:l", nullptr, false},
    {"vkCreateFence", "i:lppw", nullptr, true},
    {"vkDestroyFence", "v:llp", nullptr, true},
    {"vkResetFences", "i:lup", nullptr, false},
    {"vkGetFenceStatus", "i:ll", nullptr, false},
    {"vkWaitForFences", "i:lupul", nullptr, false},
    {"vkCreateSemaphore", "i:lppw", nullptr, true},
    {"vkDestroySemaphore", "v:llp", nullptr, true},
    {"vkCreateEvent", "i:lppw", nullptr, true},
    {"vkDestroyEvent", "v:llp", nullptr, true},
    {"vkAllocateMemory", "i:lppw", nullptr, true},
    {"vkFreeMemory", "v:llp", nullptr, true},
    {"vkMapMemory", "i:lllluw", nullptr, true},
    {"vkUnmapMemory", "v:ll", nullptr, false},
    {"vkFlushMappedMemoryRanges", "i:lup", nullptr, true},
    {"vkInvalidateMappedMemoryRanges", "i:lup", nullptr, true},
    {"vkCreateBuffer", "i:lppw", nullptr, true},
    {"vkDestroyBuffer", "v:llp", nullptr, true},
    {"vkGetBufferMemoryRequirements", "v:llw", nullptr, false},
    {"vkBindBufferMemory", "i:llll", nullptr, false},
    {"vkCreateBufferView", "i:lppw", nullptr, true},
    {"vkDestroyBufferView", "v:llp", nullptr, true},
    {"vkCreateImage", "i:lppw", nullptr, true},
    {"vkDestroyImage", "v:llp", nullptr, true},
    {"vkGetImageMemoryRequirements", "v:llw", nullptr, false},
    {"vkBindImageMemory", "i:llll", nullptr, false},
    {"vkCreateImageView", "i:lppw", nullptr, true},
    {"vkDestroyImageView", "v:llp", nullptr, true},
    {"vkCreateSampler", "i:lppw", nullptr, true},
    {"vkDestroySampler", "v:llp", nullptr, true},
    {"vkCreateShaderModule", "i:lppw", nullptr, true},
    {"vkDestroyShaderModule", "v:llp", nullptr, true},
    {"vkCreatePipelineCache", "i:lppw", nullptr, true},
    {"vkDestroyPipelineCache", "v:llp", nullptr, true},
    {"vkGetPipelineCacheData", "i:llww", nullptr, false},
    {"vkCreatePipelineLayout", "i:lppw", nullptr, true},
    {"vkDestroyPipelineLayout", "v:llp", nullptr, true},
    {"vkCreateGraphicsPipelines", "i:lluppw", nullptr, true},
    {"vkCreateComputePipelines", "i:lluppw", nullptr, true},
    {"vkDestroyPipeline", "v:llp", nullptr, true},
    {"vkCreateRenderPass", "i:lppw", nullptr, true},
    {"vkDestroyRenderPass", "v:llp", nullptr, true},
    {"vkCreateFramebuffer", "i:lppw", nullptr, true},
    {"vkDestroyFramebuffer", "v:llp", nullptr, true},
    {"vkCreateDescriptorSetLayout", "i:lppw", nullptr, true},
    {"vkDestroyDescriptorSetLayout", "v:llp", nullptr, true},
    {"vkCreateDescriptorPool", "i:lppw", nullptr, true},
    {"vkDestroyDescriptorPool", "v:llp", nullptr, true},
    {"vkResetDescriptorPool", "i:llu", nullptr, false},
    {"vkAllocateDescriptorSets", "i:lpw", nullptr, true},
    {"vkFreeDescriptorSets", "i:llup", nullptr, false},
    {"vkUpdateDescriptorSets", "v:lupup", nullptr, true},
    {"vkCreateCommandPool", "i:lppw", nullptr, true},
    {"vkDestroyCommandPool", "v:llp", nullptr, true},
    {"vkResetCommandPool", "i:llu", nullptr, false},
    {"vkAllocateCommandBuffers", "i:lpw", nullptr, true},
    {"vkFreeCommandBuffers", "i:llup", nullptr, false},
    {"vkBeginCommandBuffer", "i:lp", nullptr, true},
    {"vkEndCommandBuffer", "i:l", nullptr, false},
    {"vkResetCommandBuffer", "i:lu", nullptr, false},
    {"vkCmdBindPipeline", "v:lul", nullptr, false},
    {"vkCmdSetViewport", "v:luup", nullptr, false},
    {"vkCmdSetScissor", "v:luup", nullptr, false},
    {"vkCmdSetLineWidth", "v:lf", nullptr, false},
    {"vkCmdSetBlendConstants", "v:lp", nullptr, false},
    {"vkCmdBindDescriptorSets", "v:luuluupup", nullptr, false},
    {"vkCmdBindIndexBuffer", "v:lllu", nullptr, false},
    {"vkCmdBindVertexBuffers", "v:luupp", nullptr, false},
    {"vkCmdDraw", "v:luuuu", nullptr, false},
    {"vkCmdDrawIndexed", "v:luuuiu", nullptr, false},
    {"vkCmdDispatch", "v:luuu", nullptr, false},
    {"vkCmdCopyBuffer", "v:lllup", nullptr, false},
    {"vkCmdCopyImage", "v:llulup", nullptr, false},
    {"vkCmdBlitImage", "v:llulupu", nullptr, false},
    {"vkCmdCopyBufferToImage", "v:llluup", nullptr, false},
    {"vkCmdCopyImageToBuffer", "v:llulup", nullptr, false},
    {"vkCmdClearColorImage", "v:llupup", nullptr, false},
    {"vkCmdClearDepthStencilImage", "v:llupup", nullptr, false},
    {"vkCmdPipelineBarrier", "v:luuuupupup", nullptr, true},
    {"vkCmdBeginRenderPass", "v:lpu", nullptr, true},
    {"vkCmdNextSubpass", "v:lu", nullptr, false},
    {"vkCmdEndRenderPass", "v:l", nullptr, false},
    {"vkCmdPushConstants", "v:lluuup", nullptr, false},
    {"vkCmdExecuteCommands", "v:lup", nullptr, false},
    {"vkDestroySurfaceKHR", "v:llp", nullptr, true},
    {"vkGetPhysicalDeviceSurfaceSupportKHR", "i:lulw", nullptr, false},
    {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", "i:llw", nullptr, false},
    {"vkGetPhysicalDeviceSurfaceFormatsKHR", "i:llww", nullptr, false},
    {"vkGetPhysicalDeviceSurfacePresentModesKHR", "i:llww", nullptr, false},
    {"vkCreateSwapchainKHR", "i:lppw", nullptr, true},
    {"vkDestroySwapchainKHR", "v:llp", nullptr, true},
    {"vkGetSwapchainImagesKHR", "i:llww", nullptr, false},
    {"vkAcquireNextImageKHR", "i:lllllw", nullptr, false},
    {"vkQueuePresentKHR", "i:lp", nullptr, true},
    {"vkCreateXcbSurfaceKHR", "i:lppw", nullptr, true},
    {"vkCreateXlibSurfaceKHR", "i:lppw", nullptr, true},
    {"vkCreateWaylandSurfaceKHR", "i:lppw", nullptr, true},
};

static const c64_host_lib_desc graphics_libs[] = {
    {"libEGL.so", libegl_names, egl_syms, sizeof(egl_syms) / sizeof(*egl_syms)},
    {"libGLESv2.so", libgles2_names, gl_syms, sizeof(gl_syms) / sizeof(*gl_syms)},
    {"libGL.so.1", libgl_names, gl_syms, sizeof(gl_syms) / sizeof(*gl_syms)},
    {"libvulkan.so.1", libvulkan_names, vk_syms, sizeof(vk_syms) / sizeof(*vk_syms)},
};

const c64_host_lib_desc *c64_graphics_lib_descs(size_t *count) {
    if (count)
        *count = sizeof(graphics_libs) / sizeof(*graphics_libs);
    return graphics_libs;
}

static const c64_host_sym_desc *find_in(const c64_host_sym_desc *syms, size_t n, const char *name) {
    for (size_t i = 0; i < n; ++i)
        if (!strcmp(syms[i].name, name))
            return &syms[i];
    return nullptr;
}

static const c64_host_sym_desc *c64_graphics_find_gl_sym(const char *name) {
    return find_in(gl_syms, sizeof(gl_syms) / sizeof(*gl_syms), name);
}

static const c64_host_sym_desc *c64_graphics_find_egl_sym(const char *name) {
    return find_in(egl_syms, sizeof(egl_syms) / sizeof(*egl_syms), name);
}

static const c64_host_sym_desc *c64_graphics_find_vk_sym(const char *name) {
    return find_in(vk_syms, sizeof(vk_syms) / sizeof(*vk_syms), name);
}
