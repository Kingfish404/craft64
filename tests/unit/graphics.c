#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "bridge/graphics/internal.h"

static int cfg[3], display, surface, gc, visual;
static unsigned queries, reads, submissions;
static unsigned syncs, shared_puts;
static char *shared_base;
static int event_type;
static c64_host_ximage image;

static uint32_t configs(void *dpy, void **out, int32_t cap, int32_t *n) {
	C64_CHECK(dpy == &display && cap >= 3);
	for (unsigned i = 0; i < 3; ++i)
		out[i] = &cfg[i];
	*n = 3;
	return 1;
}

static uint32_t attribute(void *dpy, void *config, int32_t key, int32_t *value) {
	C64_CHECK(dpy == &display);
	*value = 0;
	if (key == C64_EGL_NATIVE_VISUAL_ID)
		*value = config == &cfg[0] ? 64 : 72;
	else if (key == C64_EGL_ALPHA_SIZE)
		*value = config == &cfg[1] ? 0 : 8;
	else if (key == C64_EGL_SURFACE_TYPE)
		*value = C64_EGL_WINDOW_BIT;
	return 1;
}

static void *open_display(const char *name) {
	(void)name;
	return &display;
}

static int noop(void *dpy) {
	return dpy == &display;
}

static int sync_display(void *dpy, int discard) {
	++syncs;
	return noop(dpy) && !discard;
}

static int select_input(void *dpy, unsigned long xid, long mask) {
	return noop(dpy) && xid && mask;
}

static int pending(void *dpy) {
	return noop(dpy) && event_type;
}

static int next_event(void *dpy, void *event) {
	memcpy(event, &event_type, sizeof(event_type));
	event_type = 0;
	return noop(dpy);
}

static int geometry(void *dpy, unsigned long xid, unsigned long *root, int *x, int *y,
					unsigned *width, unsigned *height, unsigned *border, unsigned *depth) {
	(void)root;
	(void)x;
	(void)y;
	(void)border;
	++queries;
	*width = 8;
	*height = 6;
	*depth = 32;
	return noop(dpy) && xid;
}

static int attributes(void *dpy, unsigned long xid, c64_host_xwin_attrs *wa) {
	wa->depth = 32;
	wa->visual = &visual;
	return noop(dpy) && xid;
}

static unsigned long visual_id(void *v) {
	C64_CHECK(v == &visual);
	return 73;
}

static void *create_buffer(void *dpy, void *config, const int32_t *attrs) {
	C64_CHECK(dpy == &display && config == &cfg[0] && attrs[1] == 8 && attrs[3] == 6);
	return &surface;
}

static uint32_t destroy_buffer(void *dpy, void *surf) {
	return noop(dpy) && surf == &surface;
}

static void *create_gc(void *dpy, unsigned long xid, unsigned long mask, void *values) {
	C64_CHECK(noop(dpy) && xid && !mask && !values);
	return &gc;
}

static void read_pixels(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t format,
						uint32_t type, void *out) {
	bool partial = reads++ == 1;
	C64_CHECK(x == (partial ? 1 : 0) && y == (partial ? 1 : 0));
	C64_CHECK(w == (partial ? 5 : 8) && h == (partial ? 3 : 6));
	C64_CHECK(format == C64_GL_RGBA && type == C64_GL_UNSIGNED_BYTE);
	C64_REQUIRE(pthread_mutex_trylock(&c64_gfx_lock) == 0);
	pthread_mutex_unlock(&c64_gfx_lock);
	uint32_t *pixels = out;
	for (int32_t i = 0; i < w * h; ++i)
		pixels[i] = UINT32_C(0x80123400) | (unsigned)(i / w);
}

static c64_host_ximage *create_image(void *dpy, void *v, unsigned depth, int format, int offset,
									char *data, unsigned w, unsigned h, int pad, int stride) {
	C64_CHECK(noop(dpy) && v == &visual && depth == 32 && format == 2 && !offset);
	C64_CHECK(w == 8 && h == 6 && pad == 32 && stride == 32);
	image.data = data;
	return &image;
}

static int put_image(void *dpy, unsigned long xid, void *g, c64_host_ximage *im, int sx, int sy,
					int dx, int dy, unsigned w, unsigned h) {
	bool partial = submissions++ == 1;
	C64_CHECK(noop(dpy) && xid && g == &gc && im == &image && sx == dx && sy == dy);
	C64_CHECK(dx == (partial ? 1 : 0) && dy == (partial ? 2 : 0));
	C64_CHECK(w == (partial ? 5u : 8u) && h == (partial ? 3u : 6u));
	uint32_t top, bottom;
	memcpy(&top, im->data + 32 * dy + 4 * dx, 4);
	memcpy(&bottom, im->data + 32 * ((unsigned)dy + h - 1) + 4 * dx, 4);
	C64_CHECK(top == (0x80003412u | ((h - 1) << 16)) && bottom == 0x80003412u);
	return 1;
}

static c64_host_ximage *create_shared(void *dpy, void *v, unsigned depth, int format, char *data,
									c64_host_xshm_info *info, unsigned w, unsigned h) {
	C64_CHECK(noop(dpy) && v == &visual && depth == 32 && format == 2);
	C64_CHECK(!data && info && w == 8 && h == 6);
	image = (c64_host_ximage){.width = 8, .height = 6, .bits_per_pixel = 32, .bytes_per_line = 32};
	image.f.destroy_image = noop;
	return &image;
}

static int attach_shared(void *dpy, c64_host_xshm_info *info) {
	C64_CHECK(info->shmaddr && info->shmid >= 0);
	shared_base = info->shmaddr;
	return noop(dpy);
}

static int detach_shared(void *dpy, c64_host_xshm_info *info) {
	C64_CHECK(shared_base == info->shmaddr && shared_puts == 4);
	shared_base = nullptr;
	return noop(dpy);
}

static int put_shared(void *dpy, unsigned long xid, void *g, c64_host_ximage *im, int sx, int sy,
					int dx, int dy, unsigned w, unsigned h, int completion) {
	C64_CHECK(completion && im->data == shared_base + (shared_puts % 2) * 32 * 6);
	C64_CHECK(syncs == (shared_puts == 3 ? 2u : 1u));
	++shared_puts;
	return put_image(dpy, xid, g, im, sx, sy, dx, dy, w, h);
}

void c64_test_graphics(void) {
	c64_test_begin("ARGB config matching, bridge damage, exposure, flip, alpha and resize polling");
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	int32_t rects[] = {1, 1, 2, 2, 5, 3, 1, 1};
	C64_REQUIRE(c64_vm_write(vm, 4096, rects, sizeof(rects), nullptr) == C64_OK);
	const char *display_name = getenv("DISPLAY");
	bool empty = display_name && !*display_name;
	if (!display_name || empty)
		C64_REQUIRE(setenv("DISPLAY", "mock", 1) == 0);
	c64_gfx_host_api saved = c64_gfx_api;
	c64_gfx_api = (c64_gfx_host_api){
		.probed = true, .egl_get_configs = configs, .egl_get_config_attrib = attribute,
		.x_open_display = open_display, .x_close_display = noop, .x_select_input = select_input,
		.x_pending = pending, .x_next_event = next_event, .x_sync = sync_display,
		.xshm_event_base = noop, .x_get_window_attributes = attributes, .x_get_geometry = geometry,
		.x_visual_id_from_visual = visual_id, .egl_create_pbuffer = create_buffer,
		.x_create_gc = create_gc, .gl_read_pixels = read_pixels,
		.x_create_image = create_image, .x_put_image = put_image,
	};
	C64_CHECK(c64_gfx_argb_config_locked(&display, &cfg[0], 72) == &cfg[2]);
	C64_CHECK(!c64_gfx_argb_config_locked(&display, &cfg[0], 73));
	c64_guest_context ctx = {0};
	c64_native_frame f = {.ctx = &ctx, .vm = vm};
	ctx.x[0] = (uintptr_t)&display;
	ctx.x[1] = (uintptr_t)&cfg[0];
	ctx.x[2] = 123;
	C64_CHECK(c64_thunk_egl_create_window_surface(&f, nullptr) && ctx.x[0] == (uintptr_t)&surface);
	ctx.x[1] = (uintptr_t)&surface;
	ctx.x[2] = 4096;
	ctx.x[3] = 2;
	for (unsigned i = 0; i < 4; ++i) {
		ctx.x[0] = (uintptr_t)&display;
		if (i == 2)
			event_type = 12;
		if (i == 3) {
			event_type = 22;
			rects[0] = INT32_MAX;
			C64_CHECK(c64_vm_write(vm, 4096, rects, sizeof(rects), nullptr) == C64_OK);
		}
		C64_CHECK(c64_thunk_egl_swap_buffers_damage(&f, nullptr) && ctx.x[0]);
	}
	C64_CHECK(queries == 3 && reads == 4 && submissions == 4);
	c64_gfx_present_stats pstats = {0};
	C64_CHECK(c64_gfx_present_stats_get(&surface, &pstats));
	/* Swaps 0, 2, 3 are full 8x6 (48 px); swap 1 is partial 5x3 (15 px). */
	C64_CHECK(pstats.swaps == 4 && pstats.damage_px == 48u * 3u + 15u &&
				pstats.total_px == 48u * 4u);
	/* Exercise a completion before the third put and a stalled server
		before the fourth. Hosts without SysV SHM keep using XPutImage. */
	c64_gfx_api.xshm_query_ext = noop;
	c64_gfx_api.xshm_create_image = create_shared;
	c64_gfx_api.xshm_attach = attach_shared;
	c64_gfx_api.xshm_detach = detach_shared;
	c64_gfx_api.xshm_put_image = put_shared;
	for (unsigned i = 0; i < 4; ++i) {
		ctx.x[0] = (uintptr_t)&display;
		if (i == 2 && shared_base)
			event_type = 1; /* mock XShmGetEventBase */
		C64_CHECK(c64_thunk_egl_swap_buffers(&f, nullptr) && ctx.x[0]);
	}
	C64_CHECK(queries == 3 && reads == 8 && submissions == 8);
	C64_CHECK(c64_gfx_present_stats_get(&surface, &pstats));
	C64_CHECK(pstats.swaps == 8 && pstats.damage_px == 48u * 7u + 15u &&
				pstats.total_px == 48u * 8u);
	ctx.x[0] = (uintptr_t)&display;
	void *sym;
	uint32_t (*fn)(void *, void *) = destroy_buffer;
	memcpy(&sym, &fn, sizeof(sym));
	C64_CHECK(c64_thunk_egl_destroy_surface(&f, sym) && ctx.x[0]);
	C64_CHECK(!shared_base && (!shared_puts || (shared_puts == 4 && syncs == 3)));
	c64_gfx_api = saved;
	if (empty)
		C64_CHECK(setenv("DISPLAY", "", 1) == 0);
	else if (!display_name)
		C64_CHECK(unsetenv("DISPLAY") == 0);
	c64_vm_destroy(vm);
}
