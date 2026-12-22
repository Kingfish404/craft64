#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/if_tun.h>
#include <linux/random.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <termios.h>
#include <unistd.h>

struct c64_drm_create_dumb {
	uint32_t height, width, bpp, flags, handle, pitch;
	uint64_t size;
};

struct c64_drm_map_dumb {
	uint32_t handle, pad;
	uint64_t offset;
};

struct c64_drm_get_cap {
	uint64_t capability, value;
};

struct c64_drm_prime {
	uint32_t handle, flags;
	int32_t fd;
};

struct c64_drm_gem_close {
	uint32_t handle, pad;
};

struct c64_drm_version {
	int32_t major, minor, patchlevel;
	struct {
		uint64_t length, address;
	} strings[3];
};

static_assert(sizeof(struct c64_drm_create_dumb) == 32);
static_assert(sizeof(struct c64_drm_map_dumb) == 16);
static_assert(sizeof(struct c64_drm_get_cap) == 16);
static_assert(sizeof(struct c64_drm_prime) == 12);
static_assert(sizeof(struct c64_drm_gem_close) == 8);
static_assert(sizeof(struct c64_drm_version) == 64);

#define C64_DRM_CREATE_DUMB _IOWR('d', 0xb2, struct c64_drm_create_dumb)
#define C64_DRM_MAP_DUMB _IOWR('d', 0xb3, struct c64_drm_map_dumb)
#define C64_DRM_DESTROY_DUMB _IOWR('d', 0xb4, uint32_t)
#define C64_DRM_GET_CAP _IOWR('d', 0x0c, struct c64_drm_get_cap)
#define C64_DRM_VERSION _IOWR('d', 0x00, struct c64_drm_version)
#define C64_DRM_GEM_CLOSE _IOW('d', 0x09, struct c64_drm_gem_close)
#define C64_DRM_PRIME_HANDLE_TO_FD _IOWR('d', 0x2d, struct c64_drm_prime)
#define C64_DRM_PRIME_FD_TO_HANDLE _IOWR('d', 0x2e, struct c64_drm_prime)

static int64_t install_fd_copyout(c64_process *p, int host_fd, bool cloexec, uint64_t guest_addr,
									void *buf, size_t len, int32_t *fd_field) {
	c64_file *file = c64_desktop_make_file(host_fd);
	if (!file) {
		close(host_fd);
		return -ENOMEM;
	}
	pthread_mutex_lock(&p->fd_lock);
	int slot = c64_fd_reserve(p, 0);
	pthread_mutex_unlock(&p->fd_lock);
	if (slot < 0) {
		free(file);
		close(host_fd);
		return slot;
	}
	*fd_field = slot;
	if (c64_copyout(p, guest_addr, buf, len)) {
		pthread_mutex_lock(&p->fd_lock);
		c64_fd_cancel(p, (unsigned)slot);
		pthread_mutex_unlock(&p->fd_lock);
		free(file);
		close(host_fd);
		return -EFAULT;
	}
	pthread_mutex_lock(&p->fd_lock);
	c64_fd_commit(p, (unsigned)slot, file, cloexec);
	pthread_mutex_unlock(&p->fd_lock);
	return 0;
}

static int64_t drm_version_ioctl(c64_process *p, int fd, uint64_t addr) {
	struct c64_drm_version guest, host = {0};
	char strings[3][256];
	if (!c64_desktop_read(p, addr, &guest, sizeof(guest)))
		return -EFAULT;
	for (size_t index = 0; index < 3; ++index) {
		if (!guest.strings[index].address || !guest.strings[index].length)
			continue;
		host.strings[index].address = (uintptr_t)strings[index];
		host.strings[index].length = guest.strings[index].length < sizeof(strings[index])
			? guest.strings[index].length : sizeof(strings[index]);
	}
	if (ioctl(fd, C64_DRM_VERSION, &host) < 0)
		return -errno;
	for (size_t index = 0; index < 3; ++index) {
		uint64_t length = host.strings[index].length < guest.strings[index].length
			? host.strings[index].length : guest.strings[index].length;
		if (guest.strings[index].address && length) {
			if (length > sizeof(strings[index]))
				return -EOVERFLOW;
			if (c64_copyout(p, guest.strings[index].address, strings[index], (size_t)length))
				return -EFAULT;
		}
		guest.strings[index].length = host.strings[index].length;
	}
	guest.major = host.major;
	guest.minor = host.minor;
	guest.patchlevel = host.patchlevel;
	return c64_copyout(p, addr, &guest, sizeof(guest)) ? -EFAULT : 0;
}

static bool drm_trace_enabled(void) {
	static int cached = -1;
	int value = __atomic_load_n(&cached, __ATOMIC_RELAXED);
	if (value < 0) {
		const char *env = getenv("CRAFT64_GFX_TRACE");
		value = env && (!strcmp(env, "1") || !strcmp(env, "2") ||
						!strcmp(env, "true") || !strcmp(env, "all"))
			? 1 : 0;
		__atomic_store_n(&cached, value, __ATOMIC_RELAXED);
	}
	return value != 0;
}

static int64_t drm_prime_ioctl(c64_desktop_call *c, int fd, unsigned long request, uint64_t addr) {
	struct c64_drm_prime data;
	if (!c64_desktop_read(c->p, addr, &data, sizeof(data)))
		return -EFAULT;
	if (request == C64_DRM_PRIME_FD_TO_HANDLE) {
		int32_t guest_fd = data.fd;
		int host_fd = c64_desktop_fd(c, (uint64_t)(uint32_t)guest_fd);
		if (host_fd < 0)
			return -EBADF;
		data.fd = host_fd;
		if (ioctl(fd, request, &data) < 0)
			return -errno;
		data.fd = guest_fd;
		return c64_copyout(c->p, addr, &data, sizeof(data));
	}
	uint32_t guest_flags = data.flags;
	data.flags |= O_CLOEXEC;
	bool trace = drm_trace_enabled();
	if (ioctl(fd, request, &data) < 0) {
		int error = errno;
		if (trace)
			fprintf(stderr, "[c64-drm] PRIME export handle=%u flags=%#x errno=%d\n",
					data.handle, guest_flags, error);
		return -error;
	}
	int host_fd = data.fd;
	data.flags = guest_flags;
	int64_t result = install_fd_copyout(c->p, host_fd, (guest_flags & O_CLOEXEC) != 0, addr, &data,
										sizeof(data), &data.fd);
	if (trace)
		fprintf(stderr, "[c64-drm] PRIME export handle=%u flags=%#x guest=%d copyout=%ld\n",
				data.handle, guest_flags, data.fd, (long)result);
	return result;
}

static int64_t drm_buffer_ioctl(c64_desktop_call *c, int fd, unsigned long request, uint64_t addr) {
	c64_process *p = c->p;
	struct stat dev;
	if (fstat(fd, &dev) < 0)
		return -errno;
	if (!S_ISCHR(dev.st_mode) || major(dev.st_rdev) != 226)
		return -ENOTTY;
	if (request == C64_DRM_VERSION)
		return drm_version_ioctl(p, fd, addr);
	if (request == C64_DRM_PRIME_HANDLE_TO_FD || request == C64_DRM_PRIME_FD_TO_HANDLE)
		return drm_prime_ioctl(c, fd, request, addr);
	union {
		struct c64_drm_create_dumb create;
		struct c64_drm_map_dumb map;
		struct c64_drm_get_cap cap;
		struct c64_drm_gem_close close_gem;
		uint32_t destroy;
	} data = {0};
	size_t size = _IOC_SIZE(request);
	if (!c64_desktop_read(p, addr, &data, size))
		return -EFAULT;
	int result = ioctl(fd, request, &data);
	if (result < 0)
		return -errno;
	if (!(_IOC_DIR(request) & _IOC_READ))
		return result;
	if (!c64_copyout(p, addr, &data, size))
		return result;
	if (request == C64_DRM_CREATE_DUMB)
		(void)ioctl(fd, C64_DRM_DESTROY_DUMB, &data.create.handle);
	return -EFAULT;
}

static int64_t evdev_ioctl(c64_process *p, int fd, unsigned long op, uint64_t arg) {
	/* Scalar-value evdev ioctls despite _IOW encoding (Linux drivers/input/evdev.c). */
	if (op == 0x40044590UL /* EVIOCGRAB */ || op == 0x40044591UL /* EVIOCREVOKE */ ||
		op == 0x40044581UL /* EVIOCRMFF */)
		return c64_host_result(ioctl(fd, op, (unsigned long)arg));
	/* EVIOCGMASK / EVIOCSMASK carry a nested userspace pointer. */
	if (op == 0x80104592UL /* EVIOCGMASK */ || op == 0x40104593UL /* EVIOCSMASK */) {
		struct {
			uint32_t type;
			uint32_t codes_size;
			uint64_t codes_ptr;
		} mask = {0};
		static_assert(sizeof(mask) == 16);
		if (!c64_desktop_read(p, arg, &mask, sizeof(mask)))
			return -EFAULT;
		if (mask.codes_size > 4096u)
			return -EINVAL;
		uint8_t buf[4096] = {0};
		if (op == 0x40104593UL && mask.codes_size &&
			!c64_desktop_read(p, mask.codes_ptr, buf, mask.codes_size))
			return -EFAULT;
		struct {
			uint32_t type;
			uint32_t codes_size;
			uint64_t codes_ptr;
		} hmask = {mask.type, mask.codes_size, mask.codes_size ? (uint64_t)(uintptr_t)buf : 0};
		if (ioctl(fd, op, &hmask) < 0)
			return -errno;
		if (op == 0x80104592UL && mask.codes_size &&
			c64_copyout(p, mask.codes_ptr, buf, mask.codes_size))
			return -EFAULT;
		return 0;
	}
	/* EVIOCSFF writes back effect.id despite its _IOW encoding. */
	if (op == 0x40304580UL /* EVIOCSFF */) {
		alignas(8) uint8_t ff[48] = {0};
		if (!c64_desktop_read(p, arg, ff, sizeof(ff)))
			return -EFAULT;
		if (ioctl(fd, op, ff) < 0)
			return -errno;
		return c64_copyout(p, arg, ff, sizeof(ff));
	}
	size_t sz = _IOC_SIZE(op);
	unsigned dir = _IOC_DIR(op);
	if (dir == _IOC_NONE)
		return c64_host_result(ioctl(fd, op, (unsigned long)arg));
	if (sz > 1024u)
		return -ENOTTY;
	alignas(8) uint8_t ebuf[1024] = {0};
	if ((dir & _IOC_WRITE) && sz && !c64_desktop_read(p, arg, ebuf, sz))
		return -EFAULT;
	int rc = ioctl(fd, op, ebuf);
	if (rc < 0)
		return -errno;
	if ((dir & _IOC_READ) && sz && c64_copyout(p, arg, ebuf, sz))
		return -EFAULT;
	return rc;
}

static int64_t sync_file_ioctl(c64_desktop_call *c, int fd, unsigned long op, uint64_t arg) {
	c64_process *p = c->p;
	if (op == 0xc0303e03UL) { /* SYNC_IOC_MERGE */
		struct {
			char name[32];
			int32_t fd2;
			int32_t fence;
			uint32_t flags;
			uint32_t pad;
		} req = {0};
		static_assert(sizeof(req) == 48);
		if (!c64_desktop_read(p, arg, &req, sizeof(req)))
			return -EFAULT;
		int32_t orig_fd2 = req.fd2;
		int hfd2 = c64_desktop_fd(c, (uint64_t)(uint32_t)orig_fd2);
		if (hfd2 < 0)
			return -EBADF;
		req.fd2 = hfd2;
		if (ioctl(fd, op, &req) < 0)
			return -errno;
		int new_fence = req.fence;
		req.fd2 = orig_fd2;
		return install_fd_copyout(p, new_fence, true, arg, &req, sizeof(req), &req.fence);
	}
	if (op == 0xc0383e04UL) { /* SYNC_IOC_FILE_INFO */
		struct {
			char name[32];
			int32_t status;
			uint32_t flags;
			uint32_t num_fences;
			uint32_t pad;
			uint64_t sync_fence_info;
		} info = {0};
		static_assert(sizeof(info) == 56);
		if (!c64_desktop_read(p, arg, &info, sizeof(info)))
			return -EFAULT;
		uint64_t guest_arr = info.sync_fence_info;
		uint32_t want = info.num_fences;
		if (want > 1024u)
			return -EINVAL;
		void *arr = nullptr;
		if (want && guest_arr) {
			arr = calloc(want, 56u);
			if (!arr)
				return -ENOMEM;
			info.sync_fence_info = (uint64_t)(uintptr_t)arr;
		} else {
			info.sync_fence_info = 0;
		}
		int rc = ioctl(fd, op, &info);
		int err = errno;
		info.sync_fence_info = guest_arr;
		if (rc < 0) {
			free(arr);
			return -err;
		}
		int64_t out = 0;
		if (arr && info.num_fences) {
			uint32_t copy_n = info.num_fences < want ? info.num_fences : want;
			if (c64_copyout(p, guest_arr, arr, (size_t)copy_n * 56u))
				out = -EFAULT;
		}
		free(arr);
		if (out < 0)
			return out;
		return c64_copyout(p, arg, &info, sizeof(info));
	}
	return -ENOTTY;
}

static int64_t hidraw_ioctl(c64_process *p, int fd, unsigned long op, uint64_t arg) {
	unsigned nr = _IOC_NR(op);
	unsigned dir = _IOC_DIR(op);
	size_t sz = _IOC_SIZE(op);
	if (nr < 1u || nr > 0x0cu || sz > 4100u)
		return -ENOTTY;
	uint8_t *buf = sz ? calloc(1, sz) : nullptr;
	if (sz && !buf)
		return -ENOMEM;
	if ((dir & _IOC_WRITE) && sz && !c64_desktop_read(p, arg, buf, sz)) {
		free(buf);
		return -EFAULT;
	}
	int rc = ioctl(fd, op, buf);
	int err = errno;
	if (rc < 0) {
		free(buf);
		return -err;
	}
	int64_t ret = rc;
	if ((dir & _IOC_READ) && sz && c64_copyout(p, arg, buf, sz))
		ret = -EFAULT;
	free(buf);
	return ret;
}

static int64_t fiemap_ioctl(c64_process *p, int fd, unsigned long op, uint64_t arg) {
	struct {
		uint64_t fm_start, fm_length;
		uint32_t fm_flags, fm_mapped_extents, fm_extent_count, fm_reserved;
	} hdr = {0};
	static_assert(sizeof(hdr) == 32);
	if (!c64_desktop_read(p, arg, &hdr, sizeof(hdr)))
		return -EFAULT;
	if (hdr.fm_extent_count > 4096u)
		return -EINVAL;
	size_t total = sizeof(hdr) + (size_t)hdr.fm_extent_count * 56u;
	uint8_t *buf = calloc(1, total);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, &hdr, sizeof(hdr));
	if (ioctl(fd, op, buf) < 0) {
		int err = errno;
		free(buf);
		return -err;
	}
	memcpy(&hdr, buf, sizeof(hdr));
	uint32_t copy_n = hdr.fm_mapped_extents < hdr.fm_extent_count ? hdr.fm_mapped_extents
																	: hdr.fm_extent_count;
	int64_t out = c64_copyout(p, arg, buf, sizeof(hdr) + (size_t)copy_n * 56u);
	free(buf);
	return out;
}

int64_t c64_desktop_ioctl(c64_desktop_call *c, int fd, const uint64_t a[6]) {
	c64_process *p = c->p;
	/* Linux sys_ioctl takes unsigned int cmd; musl sign-extends bit-31 _IOR/_IOWR opcodes. */
	unsigned long op = (uint32_t)a[1];
	if (c64_desktop_is_v4l2_ioctl(op))
		return c64_desktop_v4l2_ioctl(c, fd, op, a[2]);
	if (op == C64_DRM_VERSION || op == C64_DRM_CREATE_DUMB || op == C64_DRM_MAP_DUMB ||
		op == C64_DRM_DESTROY_DUMB || op == C64_DRM_GET_CAP || op == C64_DRM_GEM_CLOSE ||
		op == C64_DRM_PRIME_HANDLE_TO_FD || op == C64_DRM_PRIME_FD_TO_HANDLE)
		return drm_buffer_ioctl(c, fd, op, a[2]);
	if (op == SIOCGIFCONF) {
		struct ifconf ifc;
		static_assert(sizeof(ifc) == 16);
		if (!c64_desktop_read(p, a[2], &ifc, sizeof(ifc)))
			return -EFAULT;
		uint64_t guest_buf = (uint64_t)(uintptr_t)ifc.ifc_buf;
		if (guest_buf == 0) {
			struct ifconf host_ifc = {.ifc_len = 0, .ifc_buf = nullptr};
			if (ioctl(fd, op, &host_ifc) < 0)
				return -errno;
			ifc.ifc_len = host_ifc.ifc_len;
			return c64_copyout(p, a[2], &ifc, sizeof(ifc));
		}
		if (ifc.ifc_len < 0)
			return -EINVAL;
		size_t cap = (size_t)ifc.ifc_len;
		if (cap > (1u << 20))
			cap = 1u << 20;
		char dummy = 0;
		char *buf = cap ? malloc(cap) : &dummy;
		if (cap && !buf)
			return -ENOMEM;
		struct ifconf host_ifc = {.ifc_len = (int)cap, .ifc_buf = buf};
		int rc = ioctl(fd, op, &host_ifc);
		int err = errno;
		if (rc < 0) {
			if (cap)
				free(buf);
			return -err;
		}
		int64_t out = 0;
		size_t copy_n = host_ifc.ifc_len > 0 ? (size_t)host_ifc.ifc_len : 0;
		if (copy_n > cap)
			copy_n = cap;
		if (copy_n > 0)
			out = c64_copyout(p, guest_buf, buf, copy_n);
		if (cap)
			free(buf);
		if (out < 0)
			return out;
		ifc.ifc_len = (int)copy_n;
		return c64_copyout(p, a[2], &ifc, sizeof(ifc));
	}
	if (op == SIOCGIFNAME || op == SIOCGIFINDEX || op == SIOCGIFFLAGS || op == SIOCGIFMTU ||
		op == SIOCGIFADDR || op == SIOCGIFDSTADDR || op == SIOCGIFBRDADDR ||
		op == SIOCGIFNETMASK || op == SIOCGIFHWADDR || op == SIOCGIFMETRIC ||
		op == SIOCGIFTXQLEN || op == SIOCSIFNAME
#ifdef SIOCGIFPFLAGS
		|| op == SIOCGIFPFLAGS
#endif
		|| op == TUNSETIFF) {
		struct ifreq req;
		static_assert(sizeof(req) == 40);
		if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
			return -EFAULT;
		if (ioctl(fd, op, &req) < 0)
			return -errno;
		return c64_copyout(p, a[2], &req, sizeof(req));
	}
	if (op == TUNGETIFF) {
		struct ifreq req = {0};
		static_assert(sizeof(req) == 40);
		if (ioctl(fd, op, &req) < 0)
			return -errno;
		return c64_copyout(p, a[2], &req, sizeof(req));
	}
	if (op == SIOCSIFFLAGS || op == SIOCSIFMTU || op == SIOCSIFADDR || op == SIOCSIFDSTADDR ||
		op == SIOCSIFBRDADDR || op == SIOCSIFNETMASK || op == SIOCSIFHWADDR ||
		op == SIOCSIFMETRIC || op == SIOCSIFTXQLEN
#ifdef SIOCDIFADDR
		|| op == SIOCDIFADDR
#endif
#ifdef SIOCSIFPFLAGS
		|| op == SIOCSIFPFLAGS
#endif
#ifdef TUNSETQUEUE
		|| op == TUNSETQUEUE
#endif
		) {
		/* On AF_INET6 sockets, SIOCSIFADDR/SIOCDIFADDR/SIOCSIFDSTADDR take 24-byte
			struct in6_ifreq rather than 40-byte struct ifreq. */
		size_t req_sz = sizeof(struct ifreq);
		static_assert(sizeof(struct ifreq) == 40);
		if (op == SIOCSIFADDR || op == SIOCSIFDSTADDR
#ifdef SIOCDIFADDR
			|| op == SIOCDIFADDR
#endif
		) {
			int domain = 0;
			socklen_t dlen = sizeof(domain);
			if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &dlen) == 0 && domain == AF_INET6)
				req_sz = 24u;
		}
		alignas(8) unsigned char req[sizeof(struct ifreq)] = {0};
		if (!c64_desktop_read(p, a[2], req, req_sz))
			return -EFAULT;
		return c64_host_result(ioctl(fd, op, req));
	}
	if (op == TUNSETNOCSUM || op == TUNSETDEBUG || op == TUNSETPERSIST || op == TUNSETOWNER ||
		op == TUNSETLINK || op == TUNSETGROUP || op == TUNSETOFFLOAD)
		return c64_host_result(ioctl(fd, op, (unsigned long)a[2]));
#ifdef TUNGETDEVNETNS
	if (op == TUNGETDEVNETNS) {
		int nfd = ioctl(fd, op);
		if (nfd < 0)
			return -errno;
		return c64_desktop_install(p, nfd, true, 0);
	}
#endif
	if (op == FIOCLEX || op == FIONCLEX) {
		uint32_t gfd = (uint32_t)a[0];
		pthread_mutex_lock(&p->fd_lock);
		c64_fd_slot *slot = gfd < C64_FD_LIMIT ? &c64_fd_slots(p)[gfd] : nullptr;
		int64_t ret = -EBADF;
		if (slot && slot->file) {
			slot->cloexec = op == FIOCLEX;
			ret = 0;
		}
		pthread_mutex_unlock(&p->fd_lock);
		return ret;
	}
#ifdef TIOCGPTPEER
	if (op == TIOCGPTPEER) {
		int flags = c64_open_flags((unsigned)a[2]);
		int peer = ioctl(fd, TIOCGPTPEER, flags | O_CLOEXEC);
		if (peer < 0)
			return -errno;
		return c64_desktop_install(p, peer, (a[2] & C64_O_CLOEXEC) != 0, 0);
	}
#endif
#ifdef FICLONE
	if (op == FICLONE) {
		int src = c64_desktop_fd(c, a[2]);
		if (src < 0)
			return -EBADF;
		return c64_host_result(ioctl(fd, FICLONE, src));
	}
#endif
#ifdef FICLONERANGE
	if (op == FICLONERANGE) {
		struct file_clone_range r = {0};
		if (!c64_desktop_read(p, a[2], &r, sizeof(r)))
			return -EFAULT;
		int src = c64_desktop_fd(c, (uint64_t)r.src_fd);
		if (src < 0)
			return -EBADF;
		r.src_fd = src;
		return c64_host_result(ioctl(fd, FICLONERANGE, &r));
	}
#endif
	if (op == 0xc020660bUL) /* FS_IOC_FIEMAP */
		return fiemap_ioctl(p, fd, op, a[2]);
	if (op == 0xc0086202UL) { /* DMA_BUF_IOCTL_EXPORT_SYNC_FILE */
		struct {
			uint32_t flags;
			int32_t fd;
		} req = {0};
		if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
			return -EFAULT;
		if (ioctl(fd, op, &req) < 0)
			return -errno;
		return install_fd_copyout(p, req.fd, true, a[2], &req, sizeof(req), &req.fd);
	}
	if (op == 0x40086203UL) { /* DMA_BUF_IOCTL_IMPORT_SYNC_FILE */
		struct {
			uint32_t flags;
			int32_t fd;
		} req = {0};
		if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
			return -EFAULT;
		int hfd = c64_desktop_fd(c, (uint64_t)(unsigned)req.fd);
		if (hfd < 0)
			return -EBADF;
		req.fd = hfd;
		return c64_host_result(ioctl(fd, op, &req));
	}
	if (_IOC_TYPE(op) == '>')
		return sync_file_ioctl(c, fd, op, a[2]);
	if (_IOC_TYPE(op) == 'E') {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 13u)
			return evdev_ioctl(p, fd, op, a[2]);
	}
	if (_IOC_TYPE(op) == 'H') {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode))
			return hidraw_ioctl(p, fd, op, a[2]);
	}
	if (op == TIOCSCTTY || op == TIOCNOTTY || op == TCFLSH || op == TCSBRK ||
		op == TCSBRKP || op == TCXONC || op == TIOCEXCL || op == TIOCNXCL)
		return c64_host_result(ioctl(fd, op, (unsigned long)a[2]));
	/* Generic ioctl transfer table for flat ABI-identical structs (AArch64 == RV64). */
	static const unsigned long C64_TCGETS2 = 0x802c542aUL;
	static const unsigned long C64_TCSETS2 = 0x402c542bUL;
	static const unsigned long C64_TCSETSW2 = 0x402c542cUL;
	static const unsigned long C64_TCSETSF2 = 0x402c542dUL;
	static const unsigned long C64_DMA_BUF_SYNC = 0x40086200UL;
	static const unsigned long C64_SIOCGSTAMP = 0x8906UL;
	static const unsigned long C64_TIOCGPTLCK = 0x80045439UL;
	bool write_in = op == FIONBIO || op == TCSETS || op == TCSETSW || op == TCSETSF ||
					op == C64_TCSETS2 || op == C64_TCSETSW2 || op == C64_TCSETSF2 ||
					op == TIOCSPGRP || op == TIOCSWINSZ || op == TIOCSPTLCK ||
					op == TIOCPKT || op == TIOCSETD || op == TIOCMSET || op == TIOCMBIC ||
					op == TIOCMBIS || op == TIOCSSOFTCAR || op == TIOCSTI ||
					op == C64_DMA_BUF_SYNC || op == TUNSETSNDBUF || op == TUNSETVNETHDRSZ
#ifdef TUNSETIFINDEX
					|| op == TUNSETIFINDEX
#endif
#ifdef TUNSETVNETLE
					|| op == TUNSETVNETLE
#endif
#ifdef TUNSETVNETBE
					|| op == TUNSETVNETBE
#endif
#ifdef TUNSETCARRIER
					|| op == TUNSETCARRIER
#endif
#ifdef FS_IOC_SETFLAGS
					|| op == FS_IOC_SETFLAGS
#endif
		;
	size_t n = (op == C64_TCGETS2 || op == C64_TCSETS2 || op == C64_TCSETSW2 ||
				op == C64_TCSETSF2) ? 44u
			: (op == TCGETS || op == TCSETS || op == TCSETSW || op == TCSETSF) ? 36u
			: (op == C64_SIOCGSTAMP) ? 16u
			: (op == TIOCGWINSZ || op == TIOCSWINSZ || op == C64_DMA_BUF_SYNC ||
				op == BLKGETSIZE64 || op == BLKGETSIZE) ? 8u
			: (op == TIOCSTI) ? 1u
			: 4u;
	if (op != FIONREAD && op != FIONBIO && op != TIOCGWINSZ && op != TIOCSWINSZ &&
		op != TCGETS && op != TCSETS && op != TCSETSW && op != TCSETSF &&
		op != C64_TCGETS2 && op != C64_TCSETS2 && op != C64_TCSETSW2 && op != C64_TCSETSF2 &&
		op != TIOCGPGRP && op != TIOCSPGRP && op != TIOCGPTN && op != TIOCSPTLCK &&
		op != C64_TIOCGPTLCK && op != TIOCGSID && op != TIOCOUTQ && op != TIOCPKT &&
		op != TIOCGETD && op != TIOCSETD && op != TIOCMGET && op != TIOCMSET &&
		op != TIOCMBIC && op != TIOCMBIS && op != TIOCGSOFTCAR && op != TIOCSSOFTCAR &&
		op != TIOCSTI && op != BLKGETSIZE64 && op != BLKGETSIZE && op != BLKSSZGET &&
		op != BLKBSZGET && op != BLKPBSZGET && op != BLKIOMIN && op != BLKIOOPT &&
		op != FIGETBSZ && op != RNDGETENTCNT && op != C64_SIOCGSTAMP && op != C64_DMA_BUF_SYNC &&
		op != TUNGETFEATURES && op != TUNGETSNDBUF && op != TUNSETSNDBUF &&
		op != TUNGETVNETHDRSZ && op != TUNSETVNETHDRSZ
#ifdef TUNSETIFINDEX
		&& op != TUNSETIFINDEX
#endif
#ifdef TUNSETVNETLE
		&& op != TUNSETVNETLE
#endif
#ifdef TUNGETVNETLE
		&& op != TUNGETVNETLE
#endif
#ifdef TUNSETVNETBE
		&& op != TUNSETVNETBE
#endif
#ifdef TUNGETVNETBE
		&& op != TUNGETVNETBE
#endif
#ifdef TUNSETCARRIER
		&& op != TUNSETCARRIER
#endif
#ifdef TIOCGPKT
		&& op != TIOCGPKT
#endif
#ifdef FS_IOC_GETFLAGS
		&& op != FS_IOC_GETFLAGS
#endif
#ifdef FS_IOC_SETFLAGS
		&& op != FS_IOC_SETFLAGS
#endif
		)
		return -ENOTTY;
	alignas(8) char buf[48];
	if (write_in && !c64_desktop_read(p, a[2], buf, n))
		return -EFAULT;
	if (ioctl(fd, op, buf) < 0)
		return -errno;
	return write_in ? 0 : c64_copyout(p, a[2], buf, n);
}
#endif
