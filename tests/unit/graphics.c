#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "bridge/graphics/internal.h"
#include <errno.h>
#include <fcntl.h>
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

void c64_test_graphics(void) {
	test_fence_export();
	test_dmabuf_and_fence_import();
	test_gbm_thunks();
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
