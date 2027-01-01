#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "bridge/graphics/graphics.h"
#include "bridge/graphics/internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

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

static int fence_host_fd = -1;
static unsigned fence_installs;
static bool fence_reject;

static int export_fence(void *dpy, void *sync) {
	C64_CHECK(dpy == &display && sync == &surface);
	return fence_host_fd;
}

static int install_fence(int host_fd) {
	++fence_installs;
	C64_CHECK(host_fd == fence_host_fd && fcntl(host_fd, F_GETFD) >= 0);
	if (fence_reject) {
		C64_CHECK(close(host_fd) == 0);
		errno = EMFILE;
		return -1;
	}
	return host_fd + 1;
}

static void test_fence_export(void) {
	c64_test_begin("EGL native fence export uses guest FD registration");
	const c64_host_sym_desc *symbol = c64_graphics_find_egl_sym("eglDupNativeFenceFDANDROID");
	C64_REQUIRE(symbol && symbol->custom);
	static const c64_thunk_os_hooks hooks = {.install_host_fd = install_fence};
	int (*export_fn)(void *, void *) = export_fence;
	void *host_symbol;
	memcpy(&host_symbol, &export_fn, sizeof(host_symbol));
	c64_guest_context context = {.x = {(uintptr_t)&display, (uintptr_t)&surface}};
	c64_native_frame frame = {.ctx = &context};
	fence_host_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	C64_REQUIRE(fence_host_fd >= 0);
	c64_host_thunk_set_os_hooks(&hooks);
	C64_CHECK(symbol->custom(&frame, host_symbol) && context.x[0] == (uint64_t)fence_host_fd + 1);
	C64_CHECK(fence_installs == 1 && fcntl(fence_host_fd, F_GETFD) >= 0);
	fence_reject = true;
	context.x[0] = (uintptr_t)&display;
	C64_CHECK(symbol->custom(&frame, host_symbol) && (uint32_t)context.x[0] == UINT32_MAX);
	C64_CHECK(fence_installs == 2 && fcntl(fence_host_fd, F_GETFD) == -1 && errno == EBADF);
	fence_host_fd = -1;
	context.x[0] = (uintptr_t)&display;
	C64_CHECK(symbol->custom(&frame, host_symbol) && (uint32_t)context.x[0] == UINT32_MAX);
	C64_CHECK(fence_installs == 2);
	c64_host_thunk_set_os_hooks(nullptr);
}

static int mock_dup_calls;
static int mock_close_calls;
static int mock_closed_guest_fd = -1;
static int mock_seen_host_fds[4];
static size_t mock_seen_host_fd_count;
static bool mock_sync_fail;

static int mock_dup_guest_fd(int guest_fd) {
	++mock_dup_calls;
	if (guest_fd < 10 || guest_fd >= 20) {
		errno = EBADF;
		return -1;
	}
	return open("/dev/null", O_RDONLY | O_CLOEXEC);
}

static int mock_close_guest_fd(int guest_fd) {
	++mock_close_calls;
	mock_closed_guest_fd = guest_fd;
	return 0;
}

static void *mock_create_image_ptr(void *dpy, void *ctx, uint32_t target, void *buf,
								const intptr_t *attribs) {
	C64_CHECK(dpy == &display && !ctx && target == 0x3270u && !buf && attribs);
	mock_seen_host_fd_count = 0;
	for (size_t i = 0; attribs[i] != C64_EGL_NONE; i += 2) {
		if (attribs[i] == 0x3272 || attribs[i] == 0x3275 || attribs[i] == 0x3278 ||
			attribs[i] == 0x3440) {
			int fd = (int)attribs[i + 1];
			C64_CHECK(fd >= 0 && fcntl(fd, F_GETFD) >= 0);
			if (mock_seen_host_fd_count < 4)
				mock_seen_host_fds[mock_seen_host_fd_count++] = fd;
		}
	}
	return &surface;
}

static void *mock_create_image_khr(void *dpy, void *ctx, uint32_t target, void *buf,
								const int32_t *attribs) {
	C64_CHECK(dpy == &display && !ctx && target == 0x3270u && !buf && attribs);
	mock_seen_host_fd_count = 0;
	for (size_t i = 0; attribs[i] != C64_EGL_NONE; i += 2) {
		if (attribs[i] == 0x3272 || attribs[i] == 0x3275) {
			int fd = attribs[i + 1];
			C64_CHECK(fd >= 0 && fcntl(fd, F_GETFD) >= 0);
			if (mock_seen_host_fd_count < 4)
				mock_seen_host_fds[mock_seen_host_fd_count++] = fd;
		}
	}
	return &surface;
}

static int mock_sync_seen_fd;

static void *mock_create_sync_ptr(void *dpy, uint32_t type, const intptr_t *attribs) {
	C64_CHECK(dpy == &display && type == 0x3144u && attribs);
	mock_sync_seen_fd = -99;
	for (size_t i = 0; attribs[i] != C64_EGL_NONE; i += 2)
		if (attribs[i] == 0x3145)
			mock_sync_seen_fd = (int)attribs[i + 1];
	return mock_sync_fail ? nullptr : &surface;
}

static void *mock_create_sync_khr(void *dpy, uint32_t type, const int32_t *attribs) {
	C64_CHECK(dpy == &display && type == 0x3144u && attribs);
	mock_sync_seen_fd = -99;
	for (size_t i = 0; attribs[i] != C64_EGL_NONE; i += 2)
		if (attribs[i] == 0x3145)
			mock_sync_seen_fd = attribs[i + 1];
	return mock_sync_fail ? nullptr : &surface;
}

static void test_dmabuf_and_fence_import(void) {
	c64_test_begin("EGL DMA-BUF image and native fence sync FD translation");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	static const c64_thunk_os_hooks hooks = {
		.dup_guest_fd = mock_dup_guest_fd,
		.close_guest_fd = mock_close_guest_fd,
	};
	c64_host_thunk_set_os_hooks(&hooks);

	const c64_host_sym_desc *img = c64_graphics_find_egl_sym("eglCreateImage");
	const c64_host_sym_desc *img_khr = c64_graphics_find_egl_sym("eglCreateImageKHR");
	const c64_host_sym_desc *sync_fn = c64_graphics_find_egl_sym("eglCreateSync");
	const c64_host_sym_desc *sync_khr = c64_graphics_find_egl_sym("eglCreateSyncKHR");
	C64_REQUIRE(img && img->custom && img_khr && img_khr->custom);
	C64_REQUIRE(sync_fn && sync_fn->custom && sync_khr && sync_khr->custom);

	intptr_t ptr_attrs[] = {0x3272, 11, 0x3275, 12, 0x3278, 13, 0x3440, 14, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4096, ptr_attrs, sizeof(ptr_attrs), nullptr) == C64_OK);
	c64_guest_context ctx = {.x = {(uintptr_t)&display, 0, 0x3270, 0, 4096}};
	c64_native_frame frame = {.ctx = &ctx, .vm = vm};
	void *(*img_cb)(void *, void *, uint32_t, void *, const intptr_t *) = mock_create_image_ptr;
	void *hsym = nullptr;
	memcpy(&hsym, &img_cb, sizeof(hsym));
	mock_dup_calls = 0;
	C64_CHECK(img->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&surface);
	C64_CHECK(mock_dup_calls == 4 && mock_seen_host_fd_count == 4);
	for (size_t i = 0; i < mock_seen_host_fd_count; ++i)
		C64_CHECK(fcntl(mock_seen_host_fds[i], F_GETFD) == -1 && errno == EBADF);

	int32_t int_attrs[] = {0x3272, 15, 0x3275, 16, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4096, int_attrs, sizeof(int_attrs), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&display, 0, 0x3270, 0, 4096}};
	void *(*img_khr_cb)(void *, void *, uint32_t, void *, const int32_t *) = mock_create_image_khr;
	memcpy(&hsym, &img_khr_cb, sizeof(hsym));
	mock_dup_calls = 0;
	C64_CHECK(img_khr->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&surface);
	C64_CHECK(mock_dup_calls == 2 && mock_seen_host_fd_count == 2);
	for (size_t i = 0; i < mock_seen_host_fd_count; ++i)
		C64_CHECK(fcntl(mock_seen_host_fds[i], F_GETFD) == -1 && errno == EBADF);

	/* Native fence import: success transfers ownership (keeps host FD open, closes guest FD). */
	void *(*sync_cb)(void *, uint32_t, const intptr_t *) = mock_create_sync_ptr;
	memcpy(&hsym, &sync_cb, sizeof(hsym));
	intptr_t fence_ok[] = {0x3145, 17, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4096, fence_ok, sizeof(fence_ok), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&display, 0x3144, 4096}};
	mock_sync_fail = false;
	mock_close_calls = 0;
	mock_closed_guest_fd = -1;
	C64_CHECK(sync_fn->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&surface);
	C64_CHECK(mock_sync_seen_fd >= 0 && fcntl(mock_sync_seen_fd, F_GETFD) >= 0);
	C64_CHECK(mock_close_calls == 1 && mock_closed_guest_fd == 17);
	C64_CHECK(close(mock_sync_seen_fd) == 0);

	/* Failure closes duped host FD and preserves guest FD. */
	mock_sync_fail = true;
	ctx = (c64_guest_context){.x = {(uintptr_t)&display, 0x3144, 4096}};
	C64_CHECK(sync_fn->custom(&frame, hsym) && ctx.x[0] == 0);
	C64_CHECK(mock_sync_seen_fd >= 0 && fcntl(mock_sync_seen_fd, F_GETFD) == -1 && errno == EBADF);
	C64_CHECK(mock_close_calls == 1);

	/* Invalid guest FD passes -2 rather than -1 (EGL_NO_NATIVE_FENCE_FD_ANDROID). */
	int32_t fence_bad[] = {0x3145, 99, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4096, fence_bad, sizeof(fence_bad), nullptr) == C64_OK);
	void *(*sync_khr_cb)(void *, uint32_t, const int32_t *) = mock_create_sync_khr;
	memcpy(&hsym, &sync_khr_cb, sizeof(hsym));
	ctx = (c64_guest_context){.x = {(uintptr_t)&display, 0x3144, 4096}};
	C64_CHECK(sync_khr->custom(&frame, hsym) && ctx.x[0] == 0 && mock_sync_seen_fd == -2);

	/* Explicit -1 (EGL_NO_NATIVE_FENCE_FD_ANDROID) passes through untouched. */
	int32_t fence_none[] = {0x3145, -1, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4096, fence_none, sizeof(fence_none), nullptr) == C64_OK);
	mock_sync_fail = false;
	mock_dup_calls = 0;
	ctx = (c64_guest_context){.x = {(uintptr_t)&display, 0x3144, 4096}};
	C64_CHECK(sync_khr->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&surface);
	C64_CHECK(mock_dup_calls == 0 && mock_sync_seen_fd == -1 && mock_close_calls == 1);

	c64_host_thunk_set_os_hooks(nullptr);
	c64_vm_destroy(vm);
}


static const c64_host_sym_desc *find_gbm_sym(const char *name) {
	size_t count = 0;
	const c64_host_sym_desc *syms = c64_graphics_gbm_syms(&count);
	for (size_t i = 0; i < count; ++i)
		if (strcmp(syms[i].name, name) == 0)
			return &syms[i];
	return nullptr;
}

static int mock_gbm_dev_token;
static int mock_gbm_bo_token;
static int mock_gbm_dev_fd = -1;
static unsigned mock_gbm_destroys;
static bool mock_gbm_seen_null_mods;
static uint64_t mock_gbm_seen_mod0;

static void *mock_gbm_create_device(int fd) {
	C64_CHECK(fd >= 0 && fcntl(fd, F_GETFD) >= 0);
	mock_gbm_dev_fd = fd;
	return &mock_gbm_dev_token;
}

static void mock_gbm_destroy_device(void *dev) {
	C64_CHECK(dev == &mock_gbm_dev_token);
	++mock_gbm_destroys;
}

static void *mock_gbm_create_mods2(void *dev, uint32_t w, uint32_t h, uint32_t fmt,
								const uint64_t *mods, unsigned count, uint32_t flags) {
	C64_CHECK(dev == &mock_gbm_dev_token && w == 64 && h == 32 && fmt == 0x34325241u && flags == 4u);
	if (count == 0) {
		mock_gbm_seen_null_mods = mods == nullptr;
	} else {
		C64_CHECK(count == 1 && mods != nullptr);
		mock_gbm_seen_mod0 = mods[0];
	}
	return &mock_gbm_bo_token;
}

static void *mock_gbm_import(void *dev, uint32_t type, void *buf, uint32_t flags) {
	C64_CHECK(dev == &mock_gbm_dev_token && flags == 4u);
	mock_seen_host_fd_count = 0;
	if (type == 0x5503u) {
		const struct { int32_t fd; uint32_t w, h, stride, fmt; } *d = buf;
		C64_CHECK(d->fd >= 0 && fcntl(d->fd, F_GETFD) >= 0 && d->w == 64 && d->h == 32);
		mock_seen_host_fds[mock_seen_host_fd_count++] = d->fd;
		return &mock_gbm_bo_token;
	}
	if (type == 0x5504u) {
		const struct {
			uint32_t w, h, fmt, num_fds;
			int32_t fds[4], strides[4], offsets[4];
			uint64_t modifier;
		} *d = buf;
		C64_CHECK(d->num_fds == 2 && d->modifier == UINT64_C(0x1234));
		for (uint32_t i = 0; i < d->num_fds; ++i) {
			C64_CHECK(d->fds[i] >= 0 && fcntl(d->fds[i], F_GETFD) >= 0);
			mock_seen_host_fds[mock_seen_host_fd_count++] = d->fds[i];
		}
		return &mock_gbm_bo_token;
	}
	return nullptr;
}

static char *mock_gbm_format_name(uint32_t fmt, void *desc) {
	char *out = desc;
	out[0] = (char)(fmt & 0xffu);
	out[1] = (char)((fmt >> 8) & 0xffu);
	out[2] = (char)((fmt >> 16) & 0xffu);
	out[3] = (char)((fmt >> 24) & 0xffu);
	out[4] = '\0';
	return out;
}

static void test_gbm_thunks(void) {
	c64_test_begin("GBM device lifecycle, modifier allocation, DMA-BUF import and format naming");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	static const c64_thunk_os_hooks hooks = {
		.dup_guest_fd = mock_dup_guest_fd,
		.install_host_fd = install_fence,
	};
	c64_host_thunk_set_os_hooks(&hooks);

	const c64_host_sym_desc *s_create = find_gbm_sym("gbm_create_device");
	const c64_host_sym_desc *s_get_fd = find_gbm_sym("gbm_device_get_fd");
	const c64_host_sym_desc *s_destroy = find_gbm_sym("gbm_device_destroy");
	const c64_host_sym_desc *s_mods2 = find_gbm_sym("gbm_bo_create_with_modifiers2");
	const c64_host_sym_desc *s_import = find_gbm_sym("gbm_bo_import");
	const c64_host_sym_desc *s_fname = find_gbm_sym("gbm_format_get_name");
	C64_REQUIRE(s_create && s_get_fd && s_destroy && s_mods2 && s_import && s_fname);

	void *hsym = nullptr;
	c64_guest_context ctx = {.x = {12}};
	c64_native_frame frame = {.ctx = &ctx, .vm = vm};
	void *(*create_cb)(int) = mock_gbm_create_device;
	memcpy(&hsym, &create_cb, sizeof(hsym));
	C64_CHECK(s_create->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&mock_gbm_dev_token);
	C64_CHECK(mock_gbm_dev_fd >= 0 && fcntl(mock_gbm_dev_fd, F_GETFD) >= 0);

	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token}};
	C64_CHECK(s_get_fd->custom(&frame, nullptr) && ctx.x[0] == 12);

	/* Both count == 0 (implicit modifier) and count > 0 must succeed. */
	void *(*mods2_cb)(void *, uint32_t, uint32_t, uint32_t, const uint64_t *, unsigned, uint32_t) =
		mock_gbm_create_mods2;
	memcpy(&hsym, &mods2_cb, sizeof(hsym));
	mock_gbm_seen_null_mods = false;
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token, 64, 32, 0x34325241u, 0, 0, 4}};
	C64_CHECK(s_mods2->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&mock_gbm_bo_token);
	C64_CHECK(mock_gbm_seen_null_mods);

	uint64_t mod_val = UINT64_C(0xdeadbeef);
	C64_REQUIRE(c64_vm_write(vm, 4096, &mod_val, sizeof(mod_val), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token, 64, 32, 0x34325241u, 4096, 1, 4}};
	C64_CHECK(s_mods2->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&mock_gbm_bo_token);
	C64_CHECK(mock_gbm_seen_mod0 == mod_val);

	/* GBM_BO_IMPORT_FD (0x5503) and GBM_BO_IMPORT_FD_MODIFIER (0x5504). */
	void *(*imp_cb)(void *, uint32_t, void *, uint32_t) = mock_gbm_import;
	memcpy(&hsym, &imp_cb, sizeof(hsym));
	struct { int32_t fd; uint32_t w, h, stride, fmt; } fd_imp = {13, 64, 32, 256, 0x34325241u};
	C64_REQUIRE(c64_vm_write(vm, 4096, &fd_imp, sizeof(fd_imp), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token, 0x5503, 4096, 4}};
	C64_CHECK(s_import->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&mock_gbm_bo_token);
	C64_CHECK(mock_seen_host_fd_count == 1 && fcntl(mock_seen_host_fds[0], F_GETFD) == -1 && errno == EBADF);

	struct {
		uint32_t w, h, fmt, num_fds;
		int32_t fds[4], strides[4], offsets[4];
		uint64_t modifier;
	} mod_imp = {.w = 64, .h = 32, .fmt = 0x34325241u, .num_fds = 2, .fds = {14, 15}, .modifier = 0x1234};
	C64_REQUIRE(c64_vm_write(vm, 4096, &mod_imp, sizeof(mod_imp), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token, 0x5504, 4096, 4}};
	C64_CHECK(s_import->custom(&frame, hsym) && ctx.x[0] == (uintptr_t)&mock_gbm_bo_token);
	C64_CHECK(mock_seen_host_fd_count == 2);
	for (size_t i = 0; i < mock_seen_host_fd_count; ++i)
		C64_CHECK(fcntl(mock_seen_host_fds[i], F_GETFD) == -1 && errno == EBADF);

	/* gbm_format_get_name writes 5-byte FourCC into guest desc and returns guest desc pointer. */
	char *(*fname_cb)(uint32_t, void *) = mock_gbm_format_name;
	memcpy(&hsym, &fname_cb, sizeof(hsym));
	ctx = (c64_guest_context){.x = {0x34325241u, 4200}};
	C64_CHECK(s_fname->custom(&frame, hsym) && ctx.x[0] == 4200);
	char name_out[5] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4200, name_out, sizeof(name_out), nullptr) == C64_OK);
	C64_CHECK(strcmp(name_out, "AR24") == 0);

	/* gbm_device_destroy releases host FD and removes device entry. */
	void (*destroy_cb)(void *) = mock_gbm_destroy_device;
	memcpy(&hsym, &destroy_cb, sizeof(hsym));
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token}};
	C64_CHECK(s_destroy->custom(&frame, hsym) && mock_gbm_destroys == 1);
	C64_CHECK(fcntl(mock_gbm_dev_fd, F_GETFD) == -1 && errno == EBADF);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_gbm_dev_token}};
	C64_CHECK(s_get_fd->custom(&frame, nullptr) && (int32_t)ctx.x[0] == -1);

	c64_host_thunk_set_os_hooks(nullptr);
	c64_vm_destroy(vm);
}


static int mock_plat_dpy_calls;
static int mock_surfaceless_dpy_token;
static int mock_choose_cfg_calls;
static bool mock_choose_cfg_saw_pbuffer;
static int mock_shader_bin_calls;
static uint32_t mock_shader_bin_ids[2];
static uint8_t mock_shader_bin_bytes[4];
static int mock_egl_ctx_token;

static void *mock_egl_get_platform_display(uint32_t platform, void *native_dpy, const void *attrs) {
	(void)attrs;
	++mock_plat_dpy_calls;
	C64_CHECK(platform == C64_EGL_PLATFORM_SURFACELESS_MESA && native_dpy == nullptr);
	return &mock_surfaceless_dpy_token;
}

static const char *mock_egl_query_string(void *dpy, int32_t name) {
	C64_CHECK(dpy == nullptr && name == C64_EGL_EXTENSIONS);
	return "EGL_EXT_platform_base EGL_KHR_platform_wayland EGL_KHR_platform_x11 "
		"EGL_EXT_platform_wayland EGL_MESA_platform_surfaceless";
}

static uint32_t mock_egl_choose_config(void *dpy, const int32_t *attribs, void **out, int32_t sz,
									int32_t *num) {
	++mock_choose_cfg_calls;
	C64_CHECK(dpy == &mock_surfaceless_dpy_token && attribs != nullptr && sz >= 1);
	mock_choose_cfg_saw_pbuffer = false;
	for (size_t i = 0; i + 1 < 128 && attribs[i] != C64_EGL_NONE; i += 2)
		if (attribs[i] == C64_EGL_SURFACE_TYPE && attribs[i + 1] == C64_EGL_PBUFFER_BIT)
			mock_choose_cfg_saw_pbuffer = true;
	if (out && sz > 0)
		out[0] = &cfg[0];
	if (num)
		*num = 1;
	return 1;
}

static void mock_gl_shader_binary(int32_t count, const uint32_t *shaders, uint32_t fmt,
								const void *bin, int32_t len) {
	++mock_shader_bin_calls;
	C64_CHECK(count == 2 && fmt == 0x9551u && len == 4 && shaders && bin);
	memcpy(mock_shader_bin_ids, shaders, sizeof(mock_shader_bin_ids));
	memcpy(mock_shader_bin_bytes, bin, sizeof(mock_shader_bin_bytes));
}

static uint32_t mock_egl_make_current_ok(void *dpy, void *draw, void *read, void *ctx) {
	(void)dpy;
	(void)draw;
	(void)read;
	(void)ctx;
	return 1;
}

static void test_wayland_surfaceless_and_gl_domain(void) {
	c64_test_begin("Wayland EGL rejection, surfaceless config default, glShaderBinary & GL domain");
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{C64_THUNK_ARENA_BASE}, {C64_THUNK_ARENA_SIZE}}, 3) ==
				C64_OK);
	c64_gfx_host_api saved = c64_gfx_api;
	c64_gfx_api = (c64_gfx_host_api){.probed = true};

	const c64_host_sym_desc *s_plat = c64_graphics_find_egl_sym("eglGetPlatformDisplay");
	const c64_host_sym_desc *s_qstr = c64_graphics_find_egl_sym("eglQueryString");
	const c64_host_sym_desc *s_ccfg = c64_graphics_find_egl_sym("eglChooseConfig");
	C64_REQUIRE(s_plat && s_plat->custom && s_qstr && s_qstr->custom && s_ccfg && s_ccfg->custom);

	void *hsym = nullptr;
	void *(*plat_fn)(uint32_t, void *, const void *) = mock_egl_get_platform_display;
	memcpy(&hsym, &plat_fn, sizeof(hsym));
	c64_guest_context ctx = {0};
	c64_native_frame f = {.ctx = &ctx, .vm = vm};

	/* Raw guest wl_display* or unknown non-null display pointer must never reach host EGL. */
	mock_plat_dpy_calls = 0;
	ctx = (c64_guest_context){.x = {C64_EGL_PLATFORM_WAYLAND_KHR, 0x40070000u, 0}};
	C64_CHECK(s_plat->custom(&f, hsym) && ctx.x[0] == 0 && mock_plat_dpy_calls == 0);
	ctx = (c64_guest_context){.x = {0x3199u, 0x40070000u, 0}};
	C64_CHECK(s_plat->custom(&f, hsym) && ctx.x[0] == 0 && mock_plat_dpy_calls == 0);

	/* Surfaceless display is accepted and recorded as surfaceless. */
	ctx = (c64_guest_context){.x = {C64_EGL_PLATFORM_SURFACELESS_MESA, 0, 0}};
	C64_CHECK(s_plat->custom(&f, hsym) &&
			ctx.x[0] == (uintptr_t)&mock_surfaceless_dpy_token && mock_plat_dpy_calls == 1);

	/* Client extension query strips Wayland platform tokens while preserving X11/surfaceless. */
	const char *(*qstr_fn)(void *, int32_t) = mock_egl_query_string;
	memcpy(&hsym, &qstr_fn, sizeof(hsym));
	ctx = (c64_guest_context){.x = {0, C64_EGL_EXTENSIONS}};
	C64_CHECK(s_qstr->custom(&f, hsym) && ctx.x[0] != 0);
	char ext_out[512] = {0};
	C64_REQUIRE(c64_vm_read(vm, ctx.x[0], ext_out, sizeof(ext_out) - 1u, nullptr) == C64_OK);
	C64_CHECK(strstr(ext_out, "EGL_KHR_platform_wayland") == nullptr);
	C64_CHECK(strstr(ext_out, "EGL_EXT_platform_wayland") == nullptr);
	C64_CHECK(strstr(ext_out, "EGL_KHR_platform_x11") != nullptr);
	C64_CHECK(strstr(ext_out, "EGL_MESA_platform_surfaceless") != nullptr);

	/* Surfaceless eglChooseConfig adds EGL_SURFACE_TYPE=EGL_PBUFFER_BIT when omitted. */
	uint32_t (*ccfg_fn)(void *, const int32_t *, void **, int32_t, int32_t *) =
		mock_egl_choose_config;
	memcpy(&hsym, &ccfg_fn, sizeof(hsym));
	mock_choose_cfg_calls = 0;
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_surfaceless_dpy_token, 0, 4096, 1, 4128}};
	C64_CHECK(s_ccfg->custom(&f, hsym) && ctx.x[0] == 1 && mock_choose_cfg_calls == 1 &&
			mock_choose_cfg_saw_pbuffer);
	int32_t attrs[] = {C64_EGL_ALPHA_SIZE, 8, C64_EGL_NONE};
	C64_REQUIRE(c64_vm_write(vm, 4200, attrs, sizeof(attrs), nullptr) == C64_OK);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_surfaceless_dpy_token, 4200, 4096, 1, 4128}};
	C64_CHECK(s_ccfg->custom(&f, hsym) && ctx.x[0] == 1 && mock_choose_cfg_calls == 2 &&
			mock_choose_cfg_saw_pbuffer);

	/* glShaderBinary marshaller and ANGLE-suffixed GL lookup. */
	const c64_host_sym_desc *s_sbn = c64_graphics_find_gl_sym("glShaderBinary");
	const c64_host_sym_desc *s_blit = c64_graphics_find_gl_sym("glBlitFramebufferANGLE");
	C64_REQUIRE(s_sbn && s_sbn->custom && s_blit && strcmp(s_blit->name, "glBlitFramebuffer") == 0);
	uint32_t ids[2] = {7u, 11u};
	uint8_t bin[4] = {0xde, 0xad, 0xbe, 0xef};
	C64_REQUIRE(c64_vm_write(vm, 4300, ids, sizeof(ids), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(vm, 4320, bin, sizeof(bin), nullptr) == C64_OK);
	void (*sbn_fn)(int32_t, const uint32_t *, uint32_t, const void *, int32_t) =
		mock_gl_shader_binary;
	memcpy(&hsym, &sbn_fn, sizeof(hsym));
	mock_shader_bin_calls = 0;
	ctx = (c64_guest_context){.x = {2, 4300, 0x9551u, 4320, 4}};
	C64_CHECK(s_sbn->custom(&f, hsym) && mock_shader_bin_calls == 1);
	C64_CHECK(mock_shader_bin_ids[0] == 7u && mock_shader_bin_ids[1] == 11u &&
			memcmp(mock_shader_bin_bytes, bin, sizeof(bin)) == 0);
	ctx = (c64_guest_context){.x = {(uint64_t)(int64_t)-1, 4300, 0x9551u, 4320, 4}};
	C64_CHECK(!s_sbn->custom(&f, hsym));

	/* GLVND TLS domain transitions between host EGL and guest GLX observer hooks. */
	size_t glx_n = 0;
	const c64_host_sym_desc *glx = c64_graphics_glx_obs_syms(&glx_n);
	C64_REQUIRE(glx && glx_n == 2 && glx[0].custom && glx[1].custom);
	uint32_t (*mc_fn)(void *, void *, void *, void *) = mock_egl_make_current_ok;
	memcpy(&hsym, &mc_fn, sizeof(hsym));
	c64_thunk_set_tls_gl_domain(C64_GL_DOMAIN_NONE);
	ctx = (c64_guest_context){
		.x = {(uintptr_t)&mock_surfaceless_dpy_token, 0, 0, (uintptr_t)&mock_egl_ctx_token}};
	C64_CHECK(c64_thunk_egl_make_current(&f, hsym) && ctx.x[0] == 1 &&
			c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_HOST_EGL);
	ctx = (c64_guest_context){.x = {0x1000, 0x2000, 0x3000, 0x4000}};
	C64_CHECK(glx[1].custom(&f, nullptr) == 0 &&
			c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_GUEST_GLX);
	ctx = (c64_guest_context){.x = {0x1000, 0x2000, 0}};
	C64_CHECK(glx[0].custom(&f, nullptr) == 0 &&
			c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_NONE);
	ctx = (c64_guest_context){
		.x = {(uintptr_t)&mock_surfaceless_dpy_token, 0, 0, (uintptr_t)&mock_egl_ctx_token}};
	C64_CHECK(c64_thunk_egl_make_current(&f, hsym) &&
			c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_HOST_EGL);
	ctx = (c64_guest_context){.x = {(uintptr_t)&mock_surfaceless_dpy_token, 0, 0, 0}};
	C64_CHECK(c64_thunk_egl_make_current(&f, hsym) &&
			c64_thunk_get_tls_gl_domain() == C64_GL_DOMAIN_NONE);

	c64_gfx_api = saved;
	c64_vm_destroy(vm);
}



static uint32_t mock_clear_tex_id;
static int32_t mock_clear_tex_level;
static uint32_t mock_clear_tex_fmt, mock_clear_tex_type;
static uint32_t mock_clear_tex_pixel[4];

static void mock_gl_clear_tex_image(uint32_t tex, int32_t level, uint32_t fmt, uint32_t type,
									const void *data) {
	mock_clear_tex_id = tex;
	mock_clear_tex_level = level;
	mock_clear_tex_fmt = fmt;
	mock_clear_tex_type = type;
	memset(mock_clear_tex_pixel, 0, sizeof(mock_clear_tex_pixel));
	if (data)
		memcpy(mock_clear_tex_pixel, data, sizeof(mock_clear_tex_pixel));
}

static void mock_gl_clear_tex_sub_image(uint32_t tex, int32_t level, int32_t x, int32_t y,
										int32_t z, int32_t w, int32_t h, int32_t d, uint32_t fmt,
										uint32_t type, const void *data) {
	C64_CHECK(x == 1 && y == 2 && z == 0 && w == 8 && h == 8 && d == 1);
	mock_gl_clear_tex_image(tex, level, fmt, type, data);
}

static uint32_t mock_gl_get_debug_log(uint32_t count, int32_t buf_sz, uint32_t *src, uint32_t *typ,
									uint32_t *ids, uint32_t *sev, int32_t *len, char *log) {
	C64_CHECK(count == 2u && buf_sz == 32);
	if (src)
		src[0] = 0x8246u;
	if (typ)
		typ[0] = 0x824cu;
	if (ids)
		ids[0] = 7u;
	if (sev)
		sev[0] = 0x9146u;
	if (len)
		len[0] = 3;
	if (log)
		memcpy(log, "ok\0", 3);
	return 1u;
}

static void test_skia_gles_ext_thunks(void) {
	c64_test_begin("Skia GLES extension thunks (glMapBufferOES, glClearTex*EXT, glGetDebugMessageLogKHR)");
	C64_CHECK(c64_graphics_find_gl_sym("glMapBuffer") != nullptr);
	C64_CHECK(c64_graphics_find_gl_sym("glMapBufferOES") != nullptr);
	const c64_host_sym_desc *clear_img = c64_graphics_find_gl_sym("glClearTexImageEXT");
	const c64_host_sym_desc *clear_sub = c64_graphics_find_gl_sym("glClearTexSubImageEXT");
	const c64_host_sym_desc *dbg_log = c64_graphics_find_gl_sym("glGetDebugMessageLogKHR");
	C64_REQUIRE(clear_img && clear_img->custom && clear_sub && clear_sub->custom && dbg_log &&
				dbg_log->custom);

	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {8192}}, 3) == C64_OK);
	uint32_t rgba[4] = {0x3f800000u, 0u, 0x3f000000u, 0x3f800000u};
	C64_REQUIRE(c64_vm_write(vm, 4096, rgba, sizeof(rgba), nullptr) == C64_OK);

	c64_guest_context ctx = {0};
	c64_native_frame f = {.ctx = &ctx, .vm = vm};
	ctx.x[0] = 42;
	ctx.x[1] = 1;
	ctx.x[2] = C64_GL_RGBA;
	ctx.x[3] = C64_GL_FLOAT;
	ctx.x[4] = 4096;
	void *sym = nullptr;
	void (*fn_img)(uint32_t, int32_t, uint32_t, uint32_t, const void *) = mock_gl_clear_tex_image;
	memcpy(&sym, &fn_img, sizeof(sym));
	C64_CHECK(clear_img->custom(&f, sym) == 1);
	C64_CHECK(mock_clear_tex_id == 42u && mock_clear_tex_level == 1 &&
				mock_clear_tex_fmt == C64_GL_RGBA && mock_clear_tex_type == C64_GL_FLOAT &&
				mock_clear_tex_pixel[0] == 0x3f800000u && mock_clear_tex_pixel[2] == 0x3f000000u);

	uint64_t stack_args[3] = {C64_GL_RGBA, C64_GL_FLOAT, 4096};
	C64_REQUIRE(c64_vm_write(vm, 8192, stack_args, sizeof(stack_args), nullptr) == C64_OK);
	ctx.sp = 8192;
	ctx.x[0] = 99;
	ctx.x[1] = 0;
	ctx.x[2] = 1;
	ctx.x[3] = 2;
	ctx.x[4] = 0;
	ctx.x[5] = 8;
	ctx.x[6] = 8;
	ctx.x[7] = 1;
	void (*fn_sub)(uint32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
				uint32_t, uint32_t, const void *) = mock_gl_clear_tex_sub_image;
	memcpy(&sym, &fn_sub, sizeof(sym));
	C64_CHECK(clear_sub->custom(&f, sym) == 1);
	C64_CHECK(mock_clear_tex_id == 99u && mock_clear_tex_pixel[3] == 0x3f800000u);

	ctx.x[0] = 2;
	ctx.x[1] = 32;
	ctx.x[2] = 4200;
	ctx.x[3] = 4216;
	ctx.x[4] = 4232;
	ctx.x[5] = 4248;
	ctx.x[6] = 4264;
	ctx.x[7] = 4280;
	uint32_t (*fn_dbg)(uint32_t, int32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *, int32_t *,
					char *) = mock_gl_get_debug_log;
	memcpy(&sym, &fn_dbg, sizeof(sym));
	C64_CHECK(dbg_log->custom(&f, sym) == 1 && ctx.x[0] == 1u);
	uint32_t got_id = 0;
	char got_msg[4] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4232, &got_id, sizeof(got_id), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(vm, 4280, got_msg, 3, nullptr) == C64_OK);
	C64_CHECK(got_id == 7u && strcmp(got_msg, "ok") == 0);
	c64_vm_destroy(vm);
}

static uint64_t mock_bool_args[5];
static float mock_bool_f0;

static void mock_gl_depth_mask(uint64_t flag) {
	mock_bool_args[0] = flag;
}

static void mock_gl_color_mask(uint64_t r, uint64_t g, uint64_t b, uint64_t a) {
	mock_bool_args[0] = r;
	mock_bool_args[1] = g;
	mock_bool_args[2] = b;
	mock_bool_args[3] = a;
}

static void mock_gl_sample_coverage(uint64_t invert, float value) {
	mock_bool_f0 = value;
	mock_bool_args[0] = invert;
}

static void mock_gl_vattrib_fmt(uint64_t idx, uint64_t size, uint64_t type, uint64_t norm,
								uint64_t off) {
	mock_bool_args[0] = idx;
	mock_bool_args[1] = size;
	mock_bool_args[2] = type;
	mock_bool_args[3] = norm;
	mock_bool_args[4] = off;
}

static void *mock_egl_get_proc_null(const char *name) {
	(void)name;
	return nullptr;
}

static void *mock_egl_get_proc_nonnull(const char *name) {
	(void)name;
	return (void *)(uintptr_t)0x1234;
}

static void *mock_vk_get_proc_nonnull(void *handle, const char *name) {
	(void)handle;
	(void)name;
	return (void *)(uintptr_t)0x5678;
}

static void mock_gl_get_u8_one(uint32_t pname, uint8_t *out) {
	(void)pname;
	out[0] = 1u;
}

static void mock_gl_get_2u_u8_mask(uint32_t pname, uint32_t idx, uint8_t *out) {
	(void)pname;
	(void)idx;
	out[0] = 1;
	out[1] = 0;
	out[2] = 1;
	out[3] = 0;
}

static void mock_gl_get_2u_i32_mask(uint32_t pname, uint32_t idx, int32_t *out) {
	(void)pname;
	(void)idx;
	out[0] = 11;
	out[1] = 22;
	out[2] = 33;
	out[3] = 44;
}

static void mock_gl_get_2u_i64_mask(uint32_t pname, uint32_t idx, int64_t *out) {
	(void)pname;
	(void)idx;
	out[0] = 101;
	out[1] = 202;
	out[2] = 303;
	out[3] = 404;
}

static void mock_gl_get_prog_wg(uint32_t prog, uint32_t pname, int32_t *out) {
	(void)prog;
	(void)pname;
	out[0] = 8;
	out[1] = 16;
	out[2] = 4;
}

static uint32_t mock_dmc_id0;
static uint8_t mock_dmc_enabled;

static void mock_gl_debug_msg_ctrl(uint32_t src, uint32_t type, uint32_t sev, int32_t count,
									const uint32_t *ids, uint8_t enabled) {
	(void)src;
	(void)type;
	(void)sev;
	mock_dmc_id0 = (count > 0 && ids) ? ids[0] : 0u;
	mock_dmc_enabled = enabled;
}

static void test_gl_bool_and_proc_fallback(void) {
	c64_test_begin("GLboolean 8-bit zero-ext, multi-elem GL queries, and GPA edge cases");
	const c64_host_sym_desc *dm = c64_graphics_find_gl_sym("glDepthMask");
	const c64_host_sym_desc *cm = c64_graphics_find_gl_sym("glColorMask");
	const c64_host_sym_desc *cmi = c64_graphics_find_gl_sym("glColorMaski");
	const c64_host_sym_desc *sc = c64_graphics_find_gl_sym("glSampleCoverage");
	const c64_host_sym_desc *vaf = c64_graphics_find_gl_sym("glVertexAttribFormat");
	const c64_host_sym_desc *tsm = c64_graphics_find_gl_sym("glTexStorage2DMultisample");
	const c64_host_sym_desc *bit = c64_graphics_find_gl_sym("glBindImageTexture");
	const c64_host_sym_desc *dmc = c64_graphics_find_gl_sym("glDebugMessageControl");
	const c64_host_sym_desc *sb = c64_graphics_find_gl_sym("glShaderBinary");
	const c64_host_sym_desc *gfdl = c64_graphics_find_gl_sym("glGetFragDataLocation");
	const c64_host_sym_desc *tfv = c64_graphics_find_gl_sym("glTransformFeedbackVaryings");
	C64_REQUIRE(dm && cm && cmi && sc && vaf && tsm && bit && dmc && sb && gfdl && tfv);
	C64_CHECK(dm->sig && strcmp(dm->sig, "v:b") == 0);
	C64_CHECK(cm->sig && strcmp(cm->sig, "v:bbbb") == 0);
	C64_CHECK(cmi->sig && strcmp(cmi->sig, "v:ubbbb") == 0);
	C64_CHECK(sc->sig && strcmp(sc->sig, "v:fb") == 0);
	C64_CHECK(vaf->sig && strcmp(vaf->sig, "v:uiubu") == 0);
	C64_CHECK(tsm->sig && strcmp(tsm->sig, "v:uiuiib") == 0);
	C64_CHECK(bit->sig && strcmp(bit->sig, "v:uuibiuu") == 0);
	C64_CHECK(dmc->custom == c64_thunk_gl_debug_message_control);

	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	c64_guest_context ctx = {0};
	c64_native_frame f = {.ctx = &ctx, .vm = vm};

	void *sym = nullptr;
	void (*dm_fn)(uint64_t) = mock_gl_depth_mask;
	memcpy(&sym, &dm_fn, sizeof(sym));
	uint64_t pc = c64_thunk_alloc_dynamic_stub(vm, sym, dm);
	uint16_t kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_REQUIRE(pc && kind);
	ctx.x[0] = UINT64_C(0xffffffff00000100);
	mock_bool_args[0] = 99;
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1 && mock_bool_args[0] == 0);
	ctx.x[0] = UINT64_C(0x101);
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1 && mock_bool_args[0] == 1);

	void (*cm_fn)(uint64_t, uint64_t, uint64_t, uint64_t) = mock_gl_color_mask;
	memcpy(&sym, &cm_fn, sizeof(sym));
	pc = c64_thunk_alloc_dynamic_stub(vm, sym, cm);
	kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_REQUIRE(pc && kind);
	ctx.x[0] = 0x100u;
	ctx.x[1] = 0x201u;
	ctx.x[2] = 0xff00u;
	ctx.x[3] = 0xdead0001u;
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1);
	C64_CHECK(mock_bool_args[0] == 0 && mock_bool_args[1] == 1 && mock_bool_args[2] == 0 &&
				mock_bool_args[3] == 1);

	void (*sc_fn)(uint64_t, float) = mock_gl_sample_coverage;
	memcpy(&sym, &sc_fn, sizeof(sym));
	pc = c64_thunk_alloc_dynamic_stub(vm, sym, sc);
	kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_REQUIRE(pc && kind);
	float half = 0.5f;
	memset(&ctx.v[0], 0, sizeof(ctx.v[0]));
	memcpy(&ctx.v[0], &half, sizeof(half));
	ctx.x[0] = 0x100u;
	mock_bool_args[0] = 99;
	mock_bool_f0 = 0.0f;
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1 && mock_bool_f0 == 0.5f &&
				mock_bool_args[0] == 0);
	ctx.x[0] = 0x101u;
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1 && mock_bool_args[0] == 1);

	void (*vaf_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = mock_gl_vattrib_fmt;
	memcpy(&sym, &vaf_fn, sizeof(sym));
	pc = c64_thunk_alloc_dynamic_stub(vm, sym, vaf);
	kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_REQUIRE(pc && kind);
	ctx.x[0] = 2u;
	ctx.x[1] = 4u;
	ctx.x[2] = 0x1406u; /* GL_FLOAT must not be masked to 8 bits */
	ctx.x[3] = 0x100u;  /* GL_FALSE with dirty high bits must mask to 0 */
	ctx.x[4] = 16u;
	C64_CHECK(c64_host_thunk_dispatch(&f, kind) == 1);
	C64_CHECK(mock_bool_args[0] == 2u && mock_bool_args[1] == 4u &&
				mock_bool_args[2] == 0x1406u && mock_bool_args[3] == 0u &&
				mock_bool_args[4] == 16u);

	/* When host eglGetProcAddress returns NULL (EGL 1.4 drivers), unknown symbols stay 0,
		while known core GLES symbols fall back to host libGLESv2 dlsym when available. */
	void *(*null_gpa)(const char *) = mock_egl_get_proc_null;
	memcpy(&sym, &null_gpa, sizeof(sym));
	const char *unk = "glNonExistentCoreFuncXYZ";
	C64_REQUIRE(c64_vm_write(vm, 4096, unk, strlen(unk) + 1u, nullptr) == C64_OK);
	ctx.x[0] = 4096;
	C64_CHECK(c64_thunk_egl_get_proc_addr(&f, sym) == 1 && ctx.x[0] == 0);

	const char *sb_name = "glShaderBinary";
	C64_REQUIRE(c64_vm_write(vm, 4096, sb_name, strlen(sb_name) + 1u, nullptr) == C64_OK);
	pthread_mutex_lock(&c64_gfx_lock);
	c64_gfx_api_init_locked();
	bool host_has_sb = c64_gfx_gles_dlsym(sb_name) != nullptr;
	pthread_mutex_unlock(&c64_gfx_lock);
	ctx.x[0] = 4096;
	C64_CHECK(c64_thunk_egl_get_proc_addr(&f, sym) == 1);
	if (host_has_sb)
		C64_CHECK(ctx.x[0] != 0);

	/* Observer entries like glXMakeCurrent must not be returned as dynamic stubs via eglGPA. */
	void *(*nn_gpa)(const char *) = mock_egl_get_proc_nonnull;
	memcpy(&sym, &nn_gpa, sizeof(sym));
	const char *glx_mc = "glXMakeCurrent";
	C64_REQUIRE(c64_vm_write(vm, 4096, glx_mc, strlen(glx_mc) + 1u, nullptr) == C64_OK);
	ctx.x[0] = 4096;
	C64_CHECK(c64_thunk_egl_get_proc_addr(&f, sym) == 1 && ctx.x[0] == 0);

	/* Vulkan exact-VA entries must return 0 from vkGetInstanceProcAddr when Direct-VA is biased. */
	const c64_host_sym_desc *vk_gpa = c64_graphics_find_vk_sym("vkGetInstanceProcAddr");
	C64_REQUIRE(vk_gpa && vk_gpa->custom);
	void *(*vk_nn)(void *, const char *) = mock_vk_get_proc_nonnull;
	memcpy(&sym, &vk_nn, sizeof(sym));
	const char *vk_ci = "vkCreateInstance";
	C64_REQUIRE(c64_vm_write(vm, 4096, vk_ci, strlen(vk_ci) + 1u, nullptr) == C64_OK);
	c64_native_frame biased_f = {.ctx = &ctx, .vm = vm, .bias = 0x10000u};
	ctx.x[0] = 0;
	ctx.x[1] = 4096;
	C64_CHECK(vk_gpa->custom(&biased_f, sym) == 1 && ctx.x[0] == 0);

	/* glGetBooleanv must succeed on a 1-byte destination at the very end of a mapped page. */
	void (*gu8_fn)(uint32_t, uint8_t *) = mock_gl_get_u8_one;
	memcpy(&sym, &gu8_fn, sizeof(sym));
	uint8_t zero_b = 0;
	C64_REQUIRE(c64_vm_write(vm, 4096 + 4095, &zero_b, 1, nullptr) == C64_OK);
	ctx.x[0] = 0x0B71u; /* GL_DEPTH_TEST */
	ctx.x[1] = 4096 + 4095;
	C64_CHECK(c64_thunk_gl_get_u8_16(&f, sym) == 1);
	uint8_t out_b = 0;
	C64_REQUIRE(c64_vm_read(vm, 4096 + 4095, &out_b, 1, nullptr) == C64_OK && out_b == 1u);

	/* Indexed GL_COLOR_WRITEMASK (4 components) and GL_COMPUTE_WORK_GROUP_SIZE (3 components). */
	void (*g2u8)(uint32_t, uint32_t, uint8_t *) = mock_gl_get_2u_u8_mask;
	memcpy(&sym, &g2u8, sizeof(sym));
	ctx.x[0] = 0x0C23u;
	ctx.x[1] = 0;
	ctx.x[2] = 4096;
	C64_CHECK(c64_thunk_gl_get_2u_u8(&f, sym) == 1);
	uint8_t cmask_u8[4] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4096, cmask_u8, sizeof(cmask_u8), nullptr) == C64_OK);
	C64_CHECK(cmask_u8[0] == 1 && cmask_u8[1] == 0 && cmask_u8[2] == 1 && cmask_u8[3] == 0);

	void (*g2i32)(uint32_t, uint32_t, int32_t *) = mock_gl_get_2u_i32_mask;
	memcpy(&sym, &g2i32, sizeof(sym));
	ctx.x[0] = 0x0C23u;
	ctx.x[1] = 0;
	ctx.x[2] = 4096;
	C64_CHECK(c64_thunk_gl_get_2u_i32(&f, sym) == 1);
	int32_t cmask_i32[4] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4096, cmask_i32, sizeof(cmask_i32), nullptr) == C64_OK);
	C64_CHECK(cmask_i32[0] == 11 && cmask_i32[1] == 22 && cmask_i32[2] == 33 && cmask_i32[3] == 44);

	void (*g2i64)(uint32_t, uint32_t, int64_t *) = mock_gl_get_2u_i64_mask;
	memcpy(&sym, &g2i64, sizeof(sym));
	ctx.x[0] = 0x0C23u;
	ctx.x[1] = 0;
	ctx.x[2] = 4096;
	C64_CHECK(c64_thunk_gl_get_2u_i64(&f, sym) == 1);
	int64_t cmask_i64[4] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4096, cmask_i64, sizeof(cmask_i64), nullptr) == C64_OK);
	C64_CHECK(cmask_i64[0] == 101 && cmask_i64[1] == 202 && cmask_i64[2] == 303 &&
				cmask_i64[3] == 404);

	void (*gwg)(uint32_t, uint32_t, int32_t *) = mock_gl_get_prog_wg;
	memcpy(&sym, &gwg, sizeof(sym));
	ctx.x[0] = 7;
	ctx.x[1] = 0x8267u; /* GL_COMPUTE_WORK_GROUP_SIZE */
	ctx.x[2] = 4096;
	C64_CHECK(c64_thunk_gl_get_obj_iv(&f, sym) == 1);
	int32_t wg[3] = {0};
	C64_REQUIRE(c64_vm_read(vm, 4096, wg, sizeof(wg), nullptr) == C64_OK);
	C64_CHECK(wg[0] == 8 && wg[1] == 16 && wg[2] == 4);

	/* glDebugMessageControl handles high-VA ids array and masks enabled to uint8_t. */
	uint64_t hi_va = UINT64_C(1) << 43;
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{hi_va}, {4096}}, 3) == C64_OK);
	uint32_t id_val = 0x1337u;
	C64_REQUIRE(c64_vm_write(vm, hi_va, &id_val, sizeof(id_val), nullptr) == C64_OK);
	void (*dmc_fn)(uint32_t, uint32_t, uint32_t, int32_t, const uint32_t *, uint8_t) =
		mock_gl_debug_msg_ctrl;
	memcpy(&sym, &dmc_fn, sizeof(sym));
	ctx.x[0] = 0x1100u;
	ctx.x[1] = 0x1100u;
	ctx.x[2] = 0x1100u;
	ctx.x[3] = 1;
	ctx.x[4] = hi_va;
	ctx.x[5] = 0x100u; /* GL_FALSE with dirty high bit */
	mock_dmc_id0 = 0;
	mock_dmc_enabled = 99;
	C64_CHECK(c64_thunk_gl_debug_message_control(&f, sym) == 1 && mock_dmc_id0 == 0x1337u &&
				mock_dmc_enabled == 0u);

	c64_host_thunk_vm_cleanup(vm);
	c64_vm_destroy(vm);
}

static void restore_env_var(const char *name, const char *saved) {
	if (saved)
		C64_CHECK(setenv(name, saved, 1) == 0);
	else
		C64_CHECK(unsetenv(name) == 0);
}

static void test_graphics_thunk_controls(void) {
	c64_test_begin("CRAFT64_EGL_THUNKS and CRAFT64_VULKAN_THUNKS decouple EGL/GL from Vulkan");
	c64_graphics_register_thunks();
	const char *vars[5] = {"CRAFT64_GRAPHICS_THUNKS", "CRAFT64_EGL_THUNKS", "CRAFT64_VULKAN_THUNKS",
							"GALLIUM_DRIVER", "LIBGL_ALWAYS_SOFTWARE"};
	char saved_buf[5][128];
	const char *saved[5] = {0};
	for (unsigned i = 0; i < 5; ++i) {
		const char *v = getenv(vars[i]);
		if (v) {
			snprintf(saved_buf[i], sizeof(saved_buf[i]), "%s", v);
			saved[i] = saved_buf[i];
		}
		C64_REQUIRE(unsetenv(vars[i]) == 0);
	}
	/* Default auto mode: EGL/GL enabled, Vulkan remains opt-in. */
	C64_CHECK(c64_host_thunk_matches_soname("libEGL.so.1"));
	C64_CHECK(c64_host_thunk_matches_soname("libGL.so.1"));
	C64_CHECK(!c64_host_thunk_matches_soname("libvulkan.so.1"));

	/* Global disable turns off EGL/GL; explicit CRAFT64_VULKAN_THUNKS=1 still enables Vulkan. */
	C64_REQUIRE(setenv("CRAFT64_GRAPHICS_THUNKS", "0", 1) == 0);
	C64_CHECK(!c64_host_thunk_matches_soname("libEGL.so.1"));
	C64_CHECK(!c64_host_thunk_matches_soname("libvulkan.so.1"));
	C64_REQUIRE(setenv("CRAFT64_VULKAN_THUNKS", "1", 1) == 0);
	C64_CHECK(!c64_host_thunk_matches_soname("libEGL.so.1"));
	C64_CHECK(c64_host_thunk_matches_soname("libvulkan.so.1"));

	/* Explicit CRAFT64_EGL_THUNKS=0 + CRAFT64_VULKAN_THUNKS=1 decouples EGL/GL from Vulkan. */
	C64_REQUIRE(unsetenv("CRAFT64_GRAPHICS_THUNKS") == 0);
	C64_REQUIRE(setenv("CRAFT64_EGL_THUNKS", "0", 1) == 0);
	C64_CHECK(!c64_host_thunk_matches_soname("libEGL.so.1"));
	C64_CHECK(!c64_host_thunk_matches_soname("libGLESv2.so.2"));
	C64_CHECK(c64_host_thunk_matches_soname("libvulkan.so.1"));

	/* Auto GALLIUM_DRIVER=zink leaves GL/EGL to guest Mesa Zink while Vulkan stays opt-in. */
	C64_REQUIRE(unsetenv("CRAFT64_EGL_THUNKS") == 0);
	C64_REQUIRE(unsetenv("CRAFT64_VULKAN_THUNKS") == 0);
	C64_REQUIRE(setenv("GALLIUM_DRIVER", "zink", 1) == 0);
	C64_CHECK(!c64_host_thunk_matches_soname("libEGL.so.1"));
	C64_CHECK(!c64_host_thunk_matches_soname("libGL.so.1"));
	C64_CHECK(!c64_host_thunk_matches_soname("libvulkan.so.1"));
	C64_REQUIRE(setenv("CRAFT64_VULKAN_THUNKS", "1", 1) == 0);
	C64_CHECK(c64_host_thunk_matches_soname("libvulkan.so.1"));

	for (unsigned i = 0; i < 5; ++i)
		restore_env_var(vars[i], saved[i]);
}

void c64_test_graphics(void) {
	test_fence_export();
	test_dmabuf_and_fence_import();
	test_gbm_thunks();
	test_wayland_surfaceless_and_gl_domain();
	test_skia_gles_ext_thunks();
	test_gl_bool_and_proc_fallback();
	test_graphics_thunk_controls();
	c64_test_begin("ARGB config matching, bridge damage, exposure, flip, alpha and resize polling");
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{C64_THUNK_ARENA_BASE}, {C64_THUNK_ARENA_SIZE}}, 3) ==
				C64_OK);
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

