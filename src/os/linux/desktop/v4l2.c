#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* The kernel and libv4l2 paths use the same LP64 UAPI and guest fd table. */
typedef int (*video_ioctl)(int, unsigned long, ...);
static_assert(sizeof(struct v4l2_capability) == 104 && sizeof(struct v4l2_format) == 208);
static_assert(sizeof(struct v4l2_create_buffers) == 256 && sizeof(struct v4l2_event) == 136);
static_assert(sizeof(struct v4l2_buffer) == 88 && sizeof(struct v4l2_plane) == 64);
static_assert(sizeof(struct v4l2_ext_controls) == 32 && sizeof(struct v4l2_ext_control) == 20);
static_assert(sizeof(struct v4l2_exportbuffer) == 64 && VIDEO_MAX_PLANES == 8);

bool c64_desktop_is_v4l2_ioctl(unsigned long op) {
	switch (op) {
	case VIDIOC_QUERYCAP:
	case VIDIOC_ENUM_FMT:
	case VIDIOC_G_FMT:
	case VIDIOC_S_FMT:
	case VIDIOC_TRY_FMT:
	case VIDIOC_REQBUFS:
	case VIDIOC_CREATE_BUFS:
	case VIDIOC_STREAMON:
	case VIDIOC_STREAMOFF:
	case VIDIOC_G_PARM:
	case VIDIOC_S_PARM:
	case VIDIOC_G_SELECTION:
	case VIDIOC_S_SELECTION:
	case VIDIOC_G_CROP:
	case VIDIOC_S_CROP:
	case VIDIOC_CROPCAP:
	case VIDIOC_ENUM_FRAMESIZES:
	case VIDIOC_ENUM_FRAMEINTERVALS:
	case VIDIOC_QUERYCTRL:
	case VIDIOC_QUERY_EXT_CTRL:
	case VIDIOC_G_CTRL:
	case VIDIOC_S_CTRL:
	case VIDIOC_SUBSCRIBE_EVENT:
	case VIDIOC_UNSUBSCRIBE_EVENT:
	case VIDIOC_DQEVENT:
	case VIDIOC_DECODER_CMD:
	case VIDIOC_TRY_DECODER_CMD:
	case VIDIOC_ENCODER_CMD:
	case VIDIOC_TRY_ENCODER_CMD:
	case VIDIOC_G_DV_TIMINGS:
	case VIDIOC_S_DV_TIMINGS:
	case VIDIOC_QUERY_DV_TIMINGS:
	case VIDIOC_QUERYBUF:
	case VIDIOC_QBUF:
	case VIDIOC_DQBUF:
	case VIDIOC_PREPARE_BUF:
	case VIDIOC_EXPBUF:
	case VIDIOC_G_EXT_CTRLS:
	case VIDIOC_S_EXT_CTRLS:
	case VIDIOC_TRY_EXT_CTRLS:
		return true;
	default:
		return false;
	}
}

static bool writable(c64_process *p, uint64_t addr, size_t size) {
	if (!addr)
		return false;
	c64_status st = c64_vm_probe(p->vm, addr, size, C64_ACCESS_WRITE, 1, nullptr);
	if (st == C64_ERR_NOT_FOUND && p->sparse_count &&
		c64_sparse_materialize_range(p, addr, size, C64_ACCESS_WRITE))
		st = c64_vm_probe(p->vm, addr, size, C64_ACCESS_WRITE, 1, nullptr);
	return st == C64_OK;
}

/* QUERYBUF and DQBUF return the fd used at QBUF time. Their input fd
	fields may be unset, and a dequeued buffer can be any queued index. */
static int guest_fd_for_host(c64_process *p, int fd) {
	if (fd < 0)
		return -1;
	pthread_mutex_lock(&p->fd_lock);
	c64_fd_slot *slots = c64_fd_slots(p);
	int guest = -1;
	for (int i = 0; i < C64_FD_LIMIT; ++i) {
		if (slots[i].file && slots[i].file->host == fd) {
			guest = i;
			break;
		}
	}
	pthread_mutex_unlock(&p->fd_lock);
	return guest;
}

static int64_t buffer_ioctl(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg,
							video_ioctl invoke) {
	struct v4l2_buffer b;
	if (!c64_desktop_read(c->p, arg, &b, sizeof(b)))
		return -EFAULT;
	bool multi = V4L2_TYPE_IS_MULTIPLANAR(b.type);
	bool submit = op == VIDIOC_QBUF || op == VIDIOC_PREPARE_BUF;
	struct v4l2_plane planes[VIDEO_MAX_PLANES] = {0};
	uint64_t plane_va = (uintptr_t)b.m.planes;
	unsigned count = multi ? b.length : 1;
	if (multi) {
		if (!count || count > VIDEO_MAX_PLANES)
			return -EINVAL;
		size_t bytes = count * sizeof(*planes);
		if (!writable(c->p, plane_va, bytes) || !c64_desktop_read(c->p, plane_va, planes, bytes))
			return -EFAULT;
		b.m.planes = planes;
	}
	/* A queued USERPTR outlives the syscall. No VM pin survives guest
		unmap/remap for that lifetime, even for contiguous Direct-VA pages. */
	if (b.memory == V4L2_MEMORY_USERPTR)
		return -EINVAL;
	int guest_fds[VIDEO_MAX_PLANES] = {0};
	if (submit && b.memory == V4L2_MEMORY_DMABUF) {
		for (unsigned i = 0; i < count; ++i) {
			int *slot = multi ? &planes[i].m.fd : &b.m.fd;
			guest_fds[i] = *slot;
			*slot = c64_desktop_fd(c, (unsigned)*slot);
			if (*slot < 0)
				return -EBADF;
		}
	}
	int request = b.request_fd;
	bool has_request = submit && (b.flags & V4L2_BUF_FLAG_REQUEST_FD);
	if (has_request) {
		b.request_fd = c64_desktop_fd(c, (unsigned)request);
		if (b.request_fd < 0)
			return -EBADF;
	}
	int rc = invoke(fd, op, &b);
	if (rc < 0)
		return -errno;
	if (multi && b.length > count)
		return -EOVERFLOW;
	if (b.flags & V4L2_BUF_FLAG_REQUEST_FD)
		b.request_fd = has_request ? request : guest_fd_for_host(c->p, b.request_fd);
	else
		b.request_fd = 0;
	if (b.memory == V4L2_MEMORY_DMABUF) {
		for (unsigned i = 0; i < (multi ? b.length : 1); ++i) {
			int *slot = multi ? &planes[i].m.fd : &b.m.fd;
			*slot = submit ? guest_fds[i] : guest_fd_for_host(c->p, *slot);
		}
	}
	if (multi) {
		b.m.planes = (struct v4l2_plane *)(uintptr_t)plane_va;
		if (b.length && c64_copyout(c->p, plane_va, planes, b.length * sizeof(*planes)))
			return -EFAULT;
	}
	return c64_copyout(c->p, arg, &b, sizeof(b)) ? -EFAULT : rc;
}

static int64_t export_buffer(c64_process *p, int fd, uint64_t arg, video_ioctl invoke) {
	struct v4l2_exportbuffer eb;
	if (!c64_desktop_read(p, arg, &eb, sizeof(eb)))
		return -EFAULT;
	unsigned flags = eb.flags;
	eb.flags |= O_CLOEXEC;
	eb.fd = -1;
	int rc = invoke(fd, VIDIOC_EXPBUF, &eb);
	if (rc < 0)
		return -errno;
	if (eb.fd < 0)
		return -EIO;
	/* Installation consumes the host fd on both success and failure. Retain
		the file while copying out so rollback cannot close a reused slot. */
	pthread_mutex_lock(&p->fd_lock);
	int guest = c64_desktop_install_locked(p, eb.fd, (flags & O_CLOEXEC) != 0, 0);
	c64_file *file = guest < 0 ? nullptr : c64_fd_get(p, (unsigned)guest);
	if (file)
		__atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&p->fd_lock);
	if (guest < 0)
		return guest;
	eb.fd = guest;
	eb.flags = flags;
	if (c64_copyout(p, arg, &eb, sizeof(eb))) {
		pthread_mutex_lock(&p->fd_lock);
		if (c64_fd_get(p, (unsigned)guest) == file)
			(void)c64_fd_close(p, (unsigned)guest);
		pthread_mutex_unlock(&p->fd_lock);
		rc = -EFAULT;
	}
	c64_file_release(p, file);
	return rc;
}

static int64_t ext_controls(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg,
							video_ioctl invoke) {
	enum { MAX_CONTROLS = 64, MAX_PAYLOAD = 1 << 20 };
	struct v4l2_ext_controls header;
	struct v4l2_ext_control items[MAX_CONTROLS];
	struct {
		void *data;
		uint64_t addr;
		unsigned size;
	} payload[MAX_CONTROLS] = {0};
	if (!c64_desktop_read(c->p, arg, &header, sizeof(header)))
		return -EFAULT;
	unsigned count = header.count;
	if (count > MAX_CONTROLS)
		return -EINVAL;
	uint64_t guest = (uintptr_t)header.controls;
	size_t bytes = count * sizeof(*items);
	if (count && (!writable(c->p, guest, bytes) || !c64_desktop_read(c->p, guest, items, bytes)))
		return -EFAULT;
	int request = header.request_fd;
	if (header.which == V4L2_CTRL_WHICH_REQUEST_VAL) {
		header.request_fd = c64_desktop_fd(c, (unsigned)request);
		if (header.request_fd < 0)
			return -EBADF;
	}
	int rc = 0;
	for (unsigned i = 0; i < count; ++i) {
		unsigned n = items[i].size;
		if (!n)
			continue;
		if (n > MAX_PAYLOAD) {
			rc = -EINVAL;
			goto done;
		}
		uint64_t addr = (uintptr_t)items[i].ptr;
		if (!writable(c->p, addr, n)) {
			rc = -EFAULT;
			goto done;
		}
		payload[i].addr = addr;
		payload[i].size = n;
		payload[i].data = malloc(n);
		if (!payload[i].data) {
			rc = -ENOMEM;
			goto done;
		}
		if (!c64_desktop_read(c->p, addr, payload[i].data, n)) {
			rc = -EFAULT;
			goto done;
		}
		items[i].ptr = payload[i].data;
	}
	header.controls = count ? items : nullptr;
	rc = invoke(fd, op, &header);
	if (rc < 0)
		rc = -errno;
	/* error_idx and required payload sizes are meaningful on failure too. */
	header.controls = (struct v4l2_ext_control *)(uintptr_t)guest;
	header.request_fd = request;
	for (unsigned i = 0; i < count; ++i) {
		if (!payload[i].data)
			continue;
		items[i].ptr = (void *)(uintptr_t)payload[i].addr;
		unsigned n = items[i].size;
		if (n > payload[i].size)
			n = payload[i].size;
		if (rc >= 0 && n && c64_copyout(c->p, payload[i].addr, payload[i].data, n))
			rc = -EFAULT;
	}
	if ((count && c64_copyout(c->p, guest, items, bytes)) ||
		c64_copyout(c->p, arg, &header, sizeof(header)))
		rc = -EFAULT;
done:
	for (unsigned i = 0; i < count; ++i)
		free(payload[i].data);
	return rc;
}

static int64_t dispatch(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg,
						video_ioctl invoke) {
	if (!c64_desktop_is_v4l2_ioctl(op))
		return -ENOTTY;
	size_t size = _IOC_SIZE(op);
	if (!arg || ((_IOC_DIR(op) & _IOC_READ) && !writable(c->p, arg, size)))
		return -EFAULT;
	switch (op) {
	case VIDIOC_QUERYBUF:
	case VIDIOC_QBUF:
	case VIDIOC_DQBUF:
	case VIDIOC_PREPARE_BUF:
		return buffer_ioctl(c, fd, op, arg, invoke);
	case VIDIOC_EXPBUF:
		return export_buffer(c->p, fd, arg, invoke);
	case VIDIOC_G_EXT_CTRLS:
	case VIDIOC_S_EXT_CTRLS:
	case VIDIOC_TRY_EXT_CTRLS:
		return ext_controls(c, fd, op, arg, invoke);
	default:
		break;
	}
	union {
		struct v4l2_format fmt;
		struct v4l2_create_buffers create;
		alignas(8) unsigned char bytes[512];
	} data = {0};
	if (size > sizeof(data))
		return -EINVAL;
	if ((_IOC_DIR(op) & _IOC_WRITE) && !c64_desktop_read(c->p, arg, &data, size))
		return -EFAULT;
	/* The overlay variant of the format union contains clip and bitmap
		pointers. It is outside the capture and output queue ABI. */
	if (op == VIDIOC_G_FMT || op == VIDIOC_S_FMT || op == VIDIOC_TRY_FMT || op == VIDIOC_CREATE_BUFS) {
		unsigned type = op == VIDIOC_CREATE_BUFS ? data.create.format.type : data.fmt.type;
		if (type == V4L2_BUF_TYPE_VIDEO_OVERLAY || type == V4L2_BUF_TYPE_VIDEO_OUTPUT_OVERLAY)
			return -EINVAL;
	}
	int rc = invoke(fd, op, &data);
	if (rc < 0)
		return -errno;
	if ((_IOC_DIR(op) & _IOC_READ) && c64_copyout(c->p, arg, &data, size))
		return -EFAULT;
	return rc;
}

int64_t c64_desktop_v4l2_ioctl(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg) {
	return dispatch(c, fd, op, arg, ioctl);
}

static void finish_video_call(c64_desktop_call *call) {
	if (call->count)
		__atomic_store_n(&c64_current_thread->active_call, nullptr, __ATOMIC_RELEASE);
	while (call->count)
		c64_file_release(call->p, call->files[--call->count]);
	if (call->scratch_fd >= 0)
		close(call->scratch_fd);
}

int c64_linux_v4l2_open(uint64_t path, unsigned flags, int (*invoke)(const char *, int, ...)) {
	c64_thread *thread = c64_current_thread;
	int mode = c64_open_flags(flags);
	if (!thread || !thread->process || !thread->process->desktop || !invoke ||
		(mode & (O_CREAT | O_TRUNC)) || (mode & O_TMPFILE) == O_TMPFILE) {
		errno = EINVAL;
		return -1;
	}
	c64_desktop_call call = {.p = thread->process, .scratch_fd = -1};
	char name[C64_PATH_LIMIT];
	int rc = c64_desktop_path(&call, C64_AT_FDCWD, path, !(mode & O_NOFOLLOW), name);
	int fd = rc ? -1 : invoke(name, mode | O_CLOEXEC);
	int saved = rc ? -rc : errno;
	finish_video_call(&call);
	errno = saved;
	return fd;
}

int64_t c64_linux_v4l2_ioctl(int fd, unsigned long op, uint64_t arg, video_ioctl invoke) {
	c64_thread *thread = c64_current_thread;
	if (!thread || !thread->process || !thread->process->desktop || !invoke)
		return -EBADF;
	c64_desktop_call call = {.p = thread->process, .scratch_fd = -1};
	int64_t rc = dispatch(&call, fd, op, arg, invoke);
	finish_video_call(&call);
	return rc;
}
#endif
