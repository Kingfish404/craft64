#define _GNU_SOURCE
#include "test.h"
#ifdef __linux__
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#if C64_ENABLE_GRAPHICS
#include "bridge/graphics/graphics.h"
#include "bridge/graphics/vaapi.h"
#include <elf.h>
#endif

enum { ARG = 0x2000, NESTED = 0x2fe0, DATA = 0x3400, BAD = 0x9000, VIDEO_FD = 73 };
#define PUT(addr, v) C64_REQUIRE(c64_vm_write(p->vm, addr, &(v), sizeof(v), nullptr) == C64_OK)
#define GET(addr, v) C64_REQUIRE(c64_vm_read(p->vm, addr, &(v), sizeof(v), nullptr) == C64_OK)

static int64_t request(c64_process *p, unsigned long op, uint64_t addr) {
	bool handled = false;
	int64_t rc = c64_desktop_syscall(p, 29, (uint64_t[6]){VIDEO_FD, op, addr}, &handled);
	C64_CHECK(handled);
	return rc;
}

static void check_memfd_error(c64_process *p, unsigned long op) {
	/* A memfd cannot handle V4L2. Older QEMU user-mode runners return
		ENOSYS for an untranslated ioctl before it reaches the kernel.
		Check the exact error observed on the same descriptor and opcode. */
	alignas(8) unsigned char data[512] = {0};
	C64_REQUIRE(_IOC_SIZE(op) <= sizeof(data));
	int rc = ioctl(p->fd_table->slots[VIDEO_FD].file->host, op, data);
	int err = errno;
	C64_REQUIRE(rc == -1 && (err == ENOTTY || err == ENOSYS));
	C64_CHECK(request(p, op, ARG) == -(int64_t)err);
}

static void ioctl_errors(c64_process *p) {
	c64_test_begin("V4L2 LP64 requests and nested guest pointer validation");
	const unsigned long ops[] = {
		VIDIOC_QUERYCAP, VIDIOC_ENUM_FMT, VIDIOC_G_FMT, VIDIOC_S_FMT, VIDIOC_TRY_FMT,
		VIDIOC_REQBUFS, VIDIOC_CREATE_BUFS, VIDIOC_STREAMON, VIDIOC_STREAMOFF,
		VIDIOC_G_PARM, VIDIOC_S_PARM, VIDIOC_G_SELECTION, VIDIOC_S_SELECTION,
		VIDIOC_G_CROP, VIDIOC_S_CROP, VIDIOC_CROPCAP, VIDIOC_ENUM_FRAMESIZES,
		VIDIOC_ENUM_FRAMEINTERVALS, VIDIOC_QUERYCTRL, VIDIOC_QUERY_EXT_CTRL,
		VIDIOC_G_CTRL, VIDIOC_S_CTRL, VIDIOC_SUBSCRIBE_EVENT, VIDIOC_UNSUBSCRIBE_EVENT,
		VIDIOC_DQEVENT, VIDIOC_DECODER_CMD, VIDIOC_TRY_DECODER_CMD, VIDIOC_ENCODER_CMD,
		VIDIOC_TRY_ENCODER_CMD, VIDIOC_G_DV_TIMINGS, VIDIOC_S_DV_TIMINGS,
		VIDIOC_QUERY_DV_TIMINGS, VIDIOC_QUERYBUF, VIDIOC_QBUF, VIDIOC_DQBUF,
		VIDIOC_PREPARE_BUF, VIDIOC_EXPBUF, VIDIOC_G_EXT_CTRLS, VIDIOC_S_EXT_CTRLS,
		VIDIOC_TRY_EXT_CTRLS
	};
	for (size_t i = 0; i < C64_COUNT(ops); ++i) {
		C64_CHECK(c64_desktop_is_v4l2_ioctl(ops[i]));
		C64_CHECK(request(p, ops[i], BAD) == -EFAULT);
	}
	C64_CHECK(!c64_desktop_is_v4l2_ioctl(_IOR('V', 0, int)));
	C64_CHECK(!c64_desktop_is_v4l2_ioctl(FIONREAD));
	check_memfd_error(p, VIDIOC_QUERYCAP);
	check_memfd_error(p, VIDIOC_STREAMON);
	check_memfd_error(p, VIDIOC_EXPBUF);
	struct v4l2_buffer buf = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
							.memory = V4L2_MEMORY_MMAP, .length = VIDEO_MAX_PLANES + 1};
	PUT(ARG, buf);
	C64_CHECK(request(p, VIDIOC_QBUF, ARG) == -EINVAL);
	buf.length = 2;
	buf.m.planes = (void *)BAD;
	PUT(ARG, buf);
	C64_CHECK(request(p, VIDIOC_DQBUF, ARG) == -EFAULT);
	buf.m.planes = (void *)NESTED;
	PUT(ARG, buf);
	check_memfd_error(p, VIDIOC_QUERYBUF);
	buf.memory = V4L2_MEMORY_USERPTR;
	PUT(ARG, buf);
	C64_CHECK(request(p, VIDIOC_PREPARE_BUF, ARG) == -EINVAL);
	buf.memory = V4L2_MEMORY_DMABUF;
	struct v4l2_plane planes[2] = {{.m.fd = VIDEO_FD}, {.m.fd = -1}};
	PUT(NESTED, planes);
	PUT(ARG, buf);
	C64_CHECK(request(p, VIDIOC_QBUF, ARG) == -EBADF);
	C64_CHECK(p->fd_table->slots[VIDEO_FD].file->refs == 1);

	struct v4l2_ext_controls list = {.count = 65, .controls = (void *)BAD};
	PUT(ARG, list);
	C64_CHECK(request(p, VIDIOC_G_EXT_CTRLS, ARG) == -EINVAL);
	list.count = 1;
	PUT(ARG, list);
	C64_CHECK(request(p, VIDIOC_G_EXT_CTRLS, ARG) == -EFAULT);
	list.controls = (void *)NESTED;
	PUT(ARG, list);
	struct v4l2_ext_control ctrl = {.size = (1u << 20) + 1, .ptr = (void *)BAD};
	PUT(NESTED, ctrl);
	C64_CHECK(request(p, VIDIOC_TRY_EXT_CTRLS, ARG) == -EINVAL);
	ctrl.size = 4;
	PUT(NESTED, ctrl);
	C64_CHECK(request(p, VIDIOC_S_EXT_CTRLS, ARG) == -EFAULT);
	ctrl.ptr = (void *)DATA;
	PUT(NESTED, ctrl);
	check_memfd_error(p, VIDIOC_S_EXT_CTRLS);
}

static int failed_export;

static int mock_ioctl(int fd, unsigned long op, ...) {
	va_list ap;
	va_start(ap, op);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	if (op == VIDIOC_QBUF || op == VIDIOC_DQBUF) {
		struct v4l2_buffer *b = arg;
		if (!V4L2_TYPE_IS_MULTIPLANAR(b->type)) {
			C64_CHECK(b->m.fd == fd);
			b->bytesused = 42;
			return 0;
		}
		if (op == VIDIOC_QBUF) {
			C64_CHECK(b->request_fd == fd);
			C64_CHECK(b->m.planes[0].m.fd == fd && b->m.planes[1].m.fd == fd);
		} else {
			b->m.planes[0].m.fd = fd;
			b->m.planes[1].m.fd = fd;
		}
		b->m.planes[1].bytesused = 1234;
		b->index = 4;
	} else if (op == VIDIOC_G_EXT_CTRLS) {
		struct v4l2_ext_controls *list = arg;
		C64_CHECK(list->request_fd == fd && list->count == 2);
		C64_CHECK(list->controls[0].value == 30);
		list->controls[0].value = 60;
		C64_CHECK(list->controls[1].p_u8[0] == 17);
		list->controls[1].p_u8[1] = 42;
	} else if (op == VIDIOC_EXPBUF) {
		struct v4l2_exportbuffer *eb = arg;
		C64_CHECK(eb->flags & O_CLOEXEC);
		eb->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		C64_CHECK(eb->fd >= 0);
		if (eb->index == 1) {
			failed_export = eb->fd;
			c64_vm *vm = c64_current_thread->process->vm;
			C64_CHECK(c64_vm_protect(vm, (c64_guest_range){{ARG}, {4096}}, C64_PERM_READ) == C64_OK);
		}
	} else if (op == VIDIOC_QUERYCAP) {
		struct v4l2_capability *cap = arg;
		C64_CHECK(!cap->capabilities);
		cap->capabilities = V4L2_CAP_VIDEO_M2M;
	} else
		C64_CHECK(false);
	return 0;
}

static void ioctl_roundtrip(c64_process *p, int host) {
	c64_test_begin("V4L2 plane, request, control and exported fd round trips");
	struct v4l2_capability cap = {.capabilities = 1};
	PUT(ARG, cap);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_QUERYCAP, ARG, mock_ioctl) == 0);
	GET(ARG, cap);
	C64_CHECK(cap.capabilities == V4L2_CAP_VIDEO_M2M);
	struct v4l2_plane planes[2] = {{.m.fd = VIDEO_FD}, {.m.fd = VIDEO_FD}};
	struct v4l2_buffer buf = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .length = 2,
							.memory = V4L2_MEMORY_DMABUF, .m.planes = (void *)NESTED,
							.flags = V4L2_BUF_FLAG_REQUEST_FD, .request_fd = VIDEO_FD};
	PUT(NESTED, planes);
	PUT(ARG, buf);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_QBUF, ARG, mock_ioctl) == 0);
	GET(ARG, buf);
	GET(NESTED, planes);
	C64_CHECK(buf.index == 4 && buf.request_fd == VIDEO_FD && (uintptr_t)buf.m.planes == NESTED);
	C64_CHECK(planes[0].m.fd == VIDEO_FD && planes[1].m.fd == VIDEO_FD && planes[1].bytesused == 1234);
	planes[0].m.fd = -1;
	PUT(NESTED, planes);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_DQBUF, ARG, mock_ioctl) == 0);
	GET(NESTED, planes);
	C64_CHECK(planes[0].m.fd == VIDEO_FD);
	buf = (struct v4l2_buffer){.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
							.memory = V4L2_MEMORY_DMABUF, .m.fd = VIDEO_FD};
	PUT(ARG, buf);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_QBUF, ARG, mock_ioctl) == 0);
	GET(ARG, buf);
	C64_CHECK(buf.m.fd == VIDEO_FD && buf.bytesused == 42);
	struct v4l2_ext_control ctrls[2] = {{.value = 30}, {.size = 2, .ptr = (void *)DATA}};
	struct v4l2_ext_controls list = {.count = 2, .controls = (void *)NESTED,
									.which = V4L2_CTRL_WHICH_REQUEST_VAL, .request_fd = VIDEO_FD};
	unsigned char payload[] = {17, 0};
	PUT(ARG, list);
	PUT(NESTED, ctrls);
	PUT(DATA, payload);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_G_EXT_CTRLS, ARG, mock_ioctl) == 0);
	GET(ARG, list);
	GET(NESTED, ctrls);
	GET(DATA, payload);
	C64_CHECK((uintptr_t)list.controls == NESTED && list.request_fd == VIDEO_FD);
	C64_CHECK(ctrls[0].value == 60 && (uintptr_t)ctrls[1].ptr == DATA && payload[1] == 42);
	struct v4l2_exportbuffer eb = {0};
	PUT(ARG, eb);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_EXPBUF, ARG, mock_ioctl) == 0);
	GET(ARG, eb);
	C64_REQUIRE(eb.fd >= 0 && eb.fd < C64_FD_LIMIT && p->fd_table->slots[eb.fd].file);
	C64_CHECK(!p->fd_table->slots[eb.fd].cloexec && eb.flags == 0);
	C64_CHECK(fcntl(p->fd_table->slots[eb.fd].file->host, F_GETFD) == FD_CLOEXEC);
	C64_CHECK(c64_fd_close(p, (unsigned)eb.fd) == 0);
	eb.index = 1;
	PUT(ARG, eb);
	C64_CHECK(c64_linux_v4l2_ioctl(host, VIDIOC_EXPBUF, ARG, mock_ioctl) == -EFAULT);
	C64_CHECK(fcntl(failed_export, F_GETFD) < 0 && errno == EBADF && !p->fd_table->slots[eb.fd].file);
	C64_CHECK(c64_vm_protect(p->vm, (c64_guest_range){{ARG}, {4096}}, 3) == C64_OK);
	C64_CHECK(p->fd_table->slots[VIDEO_FD].file->refs == 1 && !c64_current_thread->active_call);
}

static void device_mapping(c64_process *p) {
	c64_test_begin("Large MAP_SHARED character device ignores st_size");
	int guest = c64_desktop_install(p, open("/dev/zero", O_RDWR | O_CLOEXEC), true, 0);
	C64_REQUIRE(guest >= 0);
	uint64_t size = UINT64_C(1) << 26;
	int64_t addr = c64_mmap(p, (uint64_t[6]){0, size, 3, MAP_SHARED, (unsigned)guest, 0});
	C64_REQUIRE(addr > 0 && !p->sparse_count);
	uint64_t last = (uint64_t)addr + size - 1;
	uint8_t value = 0x51;
	PUT(last, value);
	value = 0;
	GET(last, value);
	C64_CHECK(value == 0x51);
	C64_CHECK(c64_vm_unmap(p->vm, (c64_guest_range){{(uint64_t)addr}, {size}}) == C64_OK);
	C64_CHECK(c64_fd_close(p, (unsigned)guest) == 0);
	c64_test_begin("MAP_SHARED buffer offset selects the requested host page");
	int fd = p->fd_table->slots[VIDEO_FD].file->host;
	C64_REQUIRE(ftruncate(fd, 8192) == 0);
	addr = c64_mmap(p, (uint64_t[6]){0, 4096, 3, MAP_SHARED, VIDEO_FD, 4096});
	C64_REQUIRE(addr > 0);
	PUT((uint64_t)addr, value);
	value = 0;
	C64_CHECK(pread(fd, &value, 1, 4096) == 1 && value == 0x51);
	C64_CHECK(c64_vm_unmap(p->vm, (c64_guest_range){{(uint64_t)addr}, {4096}}) == C64_OK);
}

#if C64_ENABLE_GRAPHICS
static uint16_t register_symbol(c64_vm *vm, const char *lib, const char *name) {
	static uint64_t pc = 0x10000;
	pc += 4;
	Elf64_Sym sym = {.st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC), .st_shndx = 1, .st_value = pc};
	bool ok = c64_host_thunk_register_elf(vm, lib, 0, pc, 4, (const uint8_t *)&sym, sizeof(sym),
										sizeof(sym), name, strlen(name) + 1);
	uint16_t kind = c64_vm_lookup_libc_thunk(vm, pc, nullptr);
	C64_CHECK(ok && kind >= C64_THUNK_HOST_BASE && !(kind & C64_THUNK_HOST_LEAF));
	return kind;
}

static void real_v4l2(c64_process *p, c64_native_frame *f, int host) {
	c64_test_begin("Host libv4l2 guest file, byte I/O, ioctl and shared mapping");
	const char *lib = "libv4l2.so.0";
	uint16_t dup_kind = register_symbol(p->vm, lib, "v4l2_dup");
	uint16_t close_kind = register_symbol(p->vm, lib, "v4l2_close");
	uint16_t read_kind = register_symbol(p->vm, lib, "v4l2_read");
	uint16_t write_kind = register_symbol(p->vm, lib, "v4l2_write");
	uint16_t ioctl_kind = register_symbol(p->vm, lib, "v4l2_ioctl");
	uint16_t map_kind = register_symbol(p->vm, lib, "v4l2_mmap");
	uint16_t unmap_kind = register_symbol(p->vm, lib, "v4l2_munmap");
	uint16_t open_kind = register_symbol(p->vm, lib, "v4l2_open");
	uint16_t fd_open_kind = register_symbol(p->vm, lib, "v4l2_fd_open");
	(void)register_symbol(p->vm, lib, "v4l2_get_control");
	(void)register_symbol(p->vm, lib, "v4l2_set_control");
	const char path[] = "/dev/null/no-video";
	PUT(DATA, path);
	*f->ctx = (c64_guest_context){.x = {DATA, O_RDWR}};
	C64_CHECK(c64_host_thunk_dispatch(f, open_kind) && f->ctx->x[0] == UINT64_MAX);
	*f->ctx = (c64_guest_context){.x = {UINT64_MAX, 0}};
	C64_CHECK(c64_host_thunk_dispatch(f, fd_open_kind) && f->ctx->x[0] == UINT64_MAX);
	f->ctx->x[0] = VIDEO_FD;
	C64_REQUIRE(c64_host_thunk_dispatch(f, dup_kind));
	uint64_t fd = f->ctx->x[0];
	C64_REQUIRE(fd < C64_FD_LIMIT && fd != VIDEO_FD && p->fd_table->slots[fd].file);
	C64_CHECK(!p->fd_table->slots[fd].cloexec);
	*f->ctx = (c64_guest_context){.x = {fd, VIDIOC_QUERYCAP, ARG}};
	C64_CHECK(c64_host_thunk_dispatch(f, ioctl_kind) && f->ctx->x[0] == UINT64_MAX);
	uint32_t word = 0xaabbccdd;
	PUT(DATA, word);
	*f->ctx = (c64_guest_context){.x = {fd, DATA, sizeof(word)}};
	C64_CHECK(c64_host_thunk_dispatch(f, write_kind) && f->ctx->x[0] == sizeof(word));
	C64_CHECK(lseek(host, 0, SEEK_SET) == 0);
	*f->ctx = (c64_guest_context){.x = {fd, ARG, sizeof(word)}};
	C64_CHECK(c64_host_thunk_dispatch(f, read_kind) && f->ctx->x[0] == sizeof(word));
	GET(ARG, word);
	C64_CHECK(word == 0xaabbccdd);
	*f->ctx = (c64_guest_context){.x = {0, 4096, 3, MAP_SHARED, fd, 0}};
	C64_REQUIRE(c64_host_thunk_dispatch(f, map_kind));
	uint64_t addr = f->ctx->x[0];
	C64_REQUIRE(addr != UINT64_MAX && addr >= C64_APERTURE);
	f->ctx->x[0] = fd;
	C64_CHECK(c64_host_thunk_dispatch(f, close_kind) && !f->ctx->x[0]);
	C64_CHECK(!p->fd_table->slots[fd].file && fcntl(host, F_GETFD) >= 0);
	word = 123;
	PUT(addr, word);
	word = 0;
	C64_CHECK(pread(host, &word, sizeof(word), 0) == sizeof(word) && word == 123);
	*f->ctx = (c64_guest_context){.x = {addr, 4096}};
	C64_CHECK(c64_host_thunk_dispatch(f, unmap_kind) && !f->ctx->x[0]);
	C64_CHECK(c64_vm_probe(p->vm, addr, 1, C64_ACCESS_READ, 1, nullptr) != C64_OK);
	*f->ctx = (c64_guest_context){.x = {addr, 4096}};
	C64_CHECK(c64_host_thunk_dispatch(f, unmap_kind) && f->ctx->x[0] == UINT64_MAX);
}

static unsigned char mock_data[64];
static int display_fd, unmaps, terminations;

static void *mock_display(int fd) {
	display_fd = fd;
	return mock_data;
}

static int mock_terminate(void *display) {
	C64_CHECK(display == mock_data && fcntl(display_fd, F_GETFD) >= 0);
	++terminations;
	return 0;
}

static int mock_create(void *display, uint32_t context, unsigned type, unsigned size, unsigned n,
						void *data, uint32_t *id) {
	C64_CHECK(display == mock_data && context == 23 && type == 5 && size * n == sizeof(mock_data));
	C64_CHECK(!data);
	*id = 17;
	return 0;
}

static int mock_map(void *display, uint32_t id, void **out) {
	C64_CHECK(display == mock_data && id == 17);
	*out = mock_data;
	return 0;
}

static int mock_unmap(void *display, uint32_t id) {
	C64_CHECK(display == mock_data && id == 17);
	++unmaps;
	return 0;
}

static int mock_destroy(void *display, uint32_t id) {
	C64_CHECK(display == mock_data && id == 17 && unmaps == 1);
	return 0;
}

static int mock_export(void *display, uint32_t id, uint32_t memory, uint32_t flags, void *out) {
	C64_CHECK(display == mock_data && id == 7 && flags == 1);
	if (memory == 0x20000000) {
		uintptr_t *handle;
		memcpy(&handle, (char *)out + 56, sizeof(handle));
		*handle = (uintptr_t)fcntl(display_fd, F_DUPFD_CLOEXEC, 80);
		return 0;
	}
	C64_CHECK(memory == 0x40000000);
	uint32_t count = 2;
	memcpy((char *)out + 12, &count, sizeof(count));
	for (unsigned i = 0; i < count; ++i) {
		int fd = fcntl(display_fd, F_DUPFD_CLOEXEC, 80);
		C64_CHECK(fd >= 80);
		memcpy((char *)out + 16 + i * 16, &fd, sizeof(fd));
	}
	return 0;
}

static int partial_fd = -1;
static int install_one(int fd) {
	if (partial_fd < 0) {
		partial_fd = fd;
		return 21;
	}
	close(fd);
	errno = EMFILE;
	return -1;
}

static int rollback_fd(int guest) {
	C64_CHECK(guest == 21);
	int rc = close(partial_fd);
	partial_fd = -1;
	return rc;
}

static uint64_t fake_call(c64_native_frame *f, const char *name, void *symbol) {
	size_t n = 0;
	const c64_host_lib_desc *libs = c64_vaapi_lib_descs(&n);
	for (size_t i = 0; i < n; ++i)
		for (size_t j = 0; j < libs[i].sym_count; ++j) {
			const c64_host_sym_desc *s = &libs[i].syms[j];
			if (!strcmp(s->name, name)) {
				C64_CHECK(s->custom && s->custom(f, symbol));
				return f->ctx->x[0];
			}
		}
	C64_CHECK(false);
	return UINT64_MAX;
}

#define FAKE(name, function, ...) do { \
		typeof(&function) fp = &function; \
		void *ptr; \
		memcpy(&ptr, &fp, sizeof(ptr)); \
		*f->ctx = (c64_guest_context){.x = {__VA_ARGS__}}; \
		rc = fake_call(f, name, ptr); \
	} while (0)

static void mock_va(c64_process *p, c64_native_frame *f) {
	c64_test_begin("VA display isolation, unaligned buffers, PRIME objects and VM cleanup");
	uint64_t rc;
	FAKE("vaGetDisplayDRM", mock_display, VIDEO_FD);
	uint64_t token = rc;
	C64_REQUIRE(token && token != (uintptr_t)mock_data && display_fd != p->fd_table->slots[VIDEO_FD].file->host);
	c64_va_helpers saved = c64_va_api;
	c64_va_api.unmap = mock_unmap;
	c64_va_api.terminate = mock_terminate;
	c64_vm *other = nullptr;
	if (c64_vm_create(48, &other) == C64_OK) {
		f->vm = other;
		FAKE("vaTerminate", mock_terminate, token);
		C64_CHECK(rc == VA_BAD_DISPLAY && !terminations);
		f->vm = p->vm;
		c64_vm_destroy(other);
	}
	FAKE("vaExportSurfaceHandle", mock_export, token, 7, 0x40000000, 1, ARG);
	C64_CHECK(!rc);
	for (unsigned i = 0; i < 2; ++i) {
		int guest = -1;
		C64_CHECK(c64_vm_read(p->vm, ARG + 16 + i * 16, &guest, sizeof(guest), nullptr) == C64_OK);
		c64_file *file = c64_fd_get(p, (unsigned)guest);
		C64_CHECK(file && file->host >= 80 && guest != file->host);
		C64_CHECK(c64_thunk_close_guest_fd(guest) == 0);
	}
	static const c64_thunk_os_hooks partial = {.install_host_fd = install_one, .close_guest_fd = rollback_fd};
	c64_host_thunk_set_os_hooks(&partial);
	FAKE("vaExportSurfaceHandle", mock_export, token, 7, 0x40000000, 1, ARG);
	C64_CHECK(rc == VA_NO_MEMORY && partial_fd < 0);
	c64_linux_register_thunk_hooks();
	uint64_t handle = DATA;
	C64_CHECK(c64_vm_write(p->vm, ARG + 56, &handle, sizeof(handle), nullptr) == C64_OK);
	FAKE("vaExportSurfaceHandle", mock_export, token, 7, 0x20000000, 1, ARG);
	C64_CHECK(!rc);
	C64_CHECK(c64_vm_read(p->vm, ARG + 56, &handle, sizeof(handle), nullptr) == C64_OK && handle == DATA);
	C64_CHECK(c64_vm_read(p->vm, DATA, &handle, sizeof(handle), nullptr) == C64_OK);
	C64_CHECK(c64_fd_get(p, handle) && c64_thunk_close_guest_fd((int)handle) == 0);
	for (unsigned i = 0; i < 3; ++i) {
		FAKE("vaCreateBuffer", mock_create, token, 23, 5, 8, 8, 0, ARG);
		C64_CHECK(!rc);
		FAKE("vaMapBuffer", mock_map, token, 17, ARG);
		C64_CHECK(!rc);
		uint64_t address = 0;
		C64_CHECK(c64_vm_read(p->vm, ARG, &address, sizeof(address), nullptr) == C64_OK);
		unsigned char byte = (unsigned char)(42 + i);
		C64_CHECK(c64_vm_write(p->vm, address + 63, &byte, 1, nullptr) == C64_OK);
		if (!i) {
			FAKE("vaDestroyBuffer", mock_destroy, token, 17);
			C64_CHECK(!rc);
		} else if (i == 1) {
			FAKE("vaUnmapBuffer", mock_unmap, token, 17);
			C64_CHECK(!rc);
			FAKE("vaTerminate", mock_terminate, token);
			C64_CHECK(!rc && fcntl(display_fd, F_GETFD) < 0);
			FAKE("vaGetDisplayDRM", mock_display, VIDEO_FD);
			token = rc;
		} else
			c64_host_thunk_vm_cleanup(p->vm);
		C64_CHECK(mock_data[63] == byte);
		C64_CHECK(c64_vm_probe(p->vm, address, 1, C64_ACCESS_READ, 1, nullptr) != C64_OK);
	}
	C64_CHECK(unmaps == 3 && terminations == 2 && fcntl(display_fd, F_GETFD) < 0);
	c64_va_api = saved;
}
#undef FAKE

static void graphics_tests(c64_process *p, int host) {
	c64_test_begin("Non-leaf video providers and independent video opt-in");
	c64_graphics_register_thunks();
	const char *keys[] = {"CRAFT64_HOST_THUNKS", "CRAFT64_GRAPHICS_THUNKS", "CRAFT64_VIDEO_THUNKS"};
	char *saved[C64_COUNT(keys)];
	for (size_t i = 0; i < C64_COUNT(keys); ++i)
		saved[i] = getenv(keys[i]) ? strdup(getenv(keys[i])) : nullptr;
	setenv(keys[0], "1", 1);
	setenv(keys[1], "0", 1);
	unsetenv(keys[2]);
	C64_CHECK(!c64_host_thunk_matches_soname("libva.so.2"));
	setenv(keys[2], "1", 1);
	C64_CHECK(c64_host_thunk_matches_soname("libva.so.2"));
	C64_CHECK(c64_host_thunk_matches_soname("libva-drm.so.2"));
	C64_CHECK(c64_host_thunk_matches_soname("libva-x11.so.2"));
	C64_CHECK(c64_host_thunk_matches_soname("libv4l2.so.0"));
	C64_CHECK(!c64_host_thunk_matches_soname("libEGL.so.1"));
	setenv(keys[1], "1", 1);
	setenv(keys[2], "0", 1);
	C64_CHECK(!c64_host_thunk_matches_soname("libv4l2.so"));
	unsetenv(keys[2]);
	C64_CHECK(c64_host_thunk_matches_soname("libva.so"));
	p->vm->wall_clock = true;
	size_t n = 0;
	const c64_host_lib_desc *libs = c64_vaapi_lib_descs(&n);
	for (size_t i = 0; i < n; ++i) {
		const char *soname = libs[i].host_names[0];
		void *handle = c64_dlopen(soname);
		for (size_t j = 0; j < libs[i].sym_count; ++j) {
			const c64_host_sym_desc *symbol = &libs[i].syms[j];
			C64_CHECK(symbol->custom && !symbol->sig);
			if (handle && c64_dlsym(handle, symbol->name))
				(void)register_symbol(p->vm, soname, symbol->name);
		}
		c64_dlclose(handle);
	}
	c64_guest_context ctx = {0};
	c64_native_frame frame = {.vm = p->vm, .ctx = &ctx, .bias = p->vm->direct.bias};
	void *lib = c64_dlopen("libva.so.2");
	if (lib) {
		c64_test_begin("Host libva error mirror and null VADisplay");
		uint16_t error = register_symbol(p->vm, "libva.so.2", "vaErrorStr");
		uint16_t valid = register_symbol(p->vm, "libva.so.2", "vaDisplayIsValid");
		C64_CHECK(c64_host_thunk_dispatch(&frame, error));
		char str[7];
		C64_CHECK(c64_vm_read(p->vm, ctx.x[0], str, sizeof(str), nullptr) == C64_OK &&
					!memcmp(str, "success", sizeof(str)));
		ctx.x[0] = 0;
		C64_CHECK(c64_host_thunk_dispatch(&frame, valid) && !ctx.x[0]);
		mock_va(p, &frame);
		c64_dlclose(lib);
	}
	lib = c64_dlopen("libv4l2.so.0");
	if (lib) {
		real_v4l2(p, &frame, host);
		c64_dlclose(lib);
	}
	for (size_t i = 0; i < C64_COUNT(keys); ++i) {
		if (saved[i])
			setenv(keys[i], saved[i], 1);
		else
			unsetenv(keys[i]);
		free(saved[i]);
	}
}
#endif

void c64_test_video(void) {
	c64_test_begin("Video guest fd and memory setup");
	c64_process p = {.desktop = true, .mmap_cursor = 0x80000000};
	p.fd_table = calloc(1, sizeof(*p.fd_table));
	C64_REQUIRE(p.fd_table != nullptr);
	p.fd_table->users = 1;
	C64_REQUIRE(c64_vm_create(48, &p.vm) == C64_OK);
	C64_REQUIRE(c64_vm_map(p.vm, (c64_guest_range){{ARG}, {8192}}, 3) == C64_OK);
	C64_REQUIRE(!pthread_mutex_init(&p.fd_lock, nullptr));
	int host = memfd_create("video", MFD_CLOEXEC);
	C64_REQUIRE(host >= 0 && ftruncate(host, 4096) == 0);
	C64_REQUIRE(c64_desktop_install(&p, host, true, VIDEO_FD) == VIDEO_FD);
	c64_thread thread = {.process = &p};
	c64_thread *previous = c64_current_thread;
	c64_current_thread = &thread;
	c64_linux_register_thunk_hooks();
	ioctl_errors(&p);
	ioctl_roundtrip(&p, host);
	device_mapping(&p);
#if C64_ENABLE_GRAPHICS
	graphics_tests(&p, host);
#endif
	c64_current_thread = previous;
	c64_fds_destroy(&p);
	free(p.fd_table);
	c64_sparse_destroy(&p);
	c64_vma_destroy_all(&p);
	pthread_mutex_destroy(&p.fd_lock);
	c64_vm_destroy(p.vm);
}
#else
void c64_test_video(void) {}
#endif
