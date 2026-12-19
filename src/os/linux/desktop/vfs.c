#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "core/base/endian.h"
#ifdef __linux__
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <linux/random.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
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
	c64_process *p = c->p;
	pthread_mutex_lock(&p->fd_lock);
	int guest_fd = c64_desktop_install_locked(p, data.fd, (guest_flags & O_CLOEXEC) != 0, 0);
	c64_file *exported = guest_fd < 0 ? nullptr : c64_fd_get(p, (unsigned)guest_fd);
	if (exported)
		__atomic_add_fetch(&exported->refs, 1, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&p->fd_lock);
	if (guest_fd < 0)
		return guest_fd;
	data.fd = guest_fd;
	data.flags = guest_flags;
	int64_t result = c64_copyout(p, addr, &data, sizeof(data));
	if (trace)
		fprintf(stderr, "[c64-drm] PRIME export handle=%u flags=%#x guest=%d copyout=%ld\n",
			data.handle, guest_flags, guest_fd, (long)result);
	if (result < 0) {
		pthread_mutex_lock(&p->fd_lock);
		if (c64_fd_get(p, (unsigned)guest_fd) == exported)
			(void)c64_fd_close(p, (unsigned)guest_fd);
		pthread_mutex_unlock(&p->fd_lock);
	}
	c64_file_release(p, exported);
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

static int64_t path_call(c64_desktop_call *c, uint64_t nr, const uint64_t a[6]) {
	c64_process *p = c->p;
	char path[C64_PATH_LIMIT], other[C64_PATH_LIMIT];
	bool at = nr != 43 && nr != 45 && nr != 49;
	bool follow = !(nr == 34 || nr == 35 || nr == 36 || nr == 38 || nr == 78 || nr == 276 ||
					(nr == 37 && !(a[4] & AT_SYMLINK_FOLLOW)) ||
					((nr == 79 || nr == 88 || nr == 439) && (a[3] & AT_SYMLINK_NOFOLLOW)) ||
					(nr == 54 && (a[4] & AT_SYMLINK_NOFOLLOW)) ||
					(nr == 291 && (a[2] & AT_SYMLINK_NOFOLLOW)) || (nr == 56 && (a[2] & C64_O_NOFOLLOW)));
	if (nr == 88 && !a[1]) {
		struct timespec times[2];
		if (a[2] && !c64_desktop_read(p, a[2], times, sizeof(times)))
			return -EFAULT;
		return c64_host_result(
			syscall(SYS_utimensat, c64_desktop_fd(c, a[0]), nullptr, a[2] ? times : nullptr, a[3]));
	}
	int err =
		nr == 36 ? -c64_guest_path(p->vm, a[0], path) : c64_desktop_path(c, at ? a[0] : C64_AT_FDCWD, a[at ? 1 : 0], follow, path);
	if (err)
		return err;
	int dir = at && nr != 36 ? c64_desktop_dir(c, a[0], path) : AT_FDCWD;
	if (nr == 36 || nr == 37 || nr == 38 || nr == 276) {
		err = c64_desktop_path(c, a[nr == 36 ? 1 : 2], a[nr == 36 ? 2 : 3], false, other);
		if (err)
			return err;
		int dst = c64_desktop_dir(c, a[nr == 36 ? 1 : 2], other);
		if (nr == 36)
			return c64_host_result(symlinkat(path, dst, other));
		if (nr == 37)
			return c64_host_result(linkat(dir, path, dst, other, (int)a[4]));
		return c64_host_result(syscall(SYS_renameat2, dir, path, dst, other, nr == 38 ? 0 : a[4]));
	}
	switch (nr) {
	case 33:
		return c64_host_result(mknodat(dir, path, (mode_t)a[2], (dev_t)a[3]));
	case 34:
		return c64_host_result(mkdirat(dir, path, (mode_t)a[2]));
	case 35:
		return c64_host_result(unlinkat(dir, path, (int)a[2]));
	case 291: {
		struct statx record;
		static_assert(sizeof(record) == 256);
		if (statx(dir, path, (int)a[2], (unsigned)a[3], &record) < 0)
			return -errno;
		if (S_ISDIR(record.stx_mode) && record.stx_nlink > 3) {
			struct stat task;
			if (stat("/proc/self/task", &task) == 0 && record.stx_ino == task.st_ino &&
				makedev(record.stx_dev_major, record.stx_dev_minor) == task.st_dev) {
				pthread_mutex_lock(&p->thread_lock);
				unsigned lt = __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED);
				uint32_t threads = lt ? (uint32_t)lt : 1u;
				pthread_mutex_unlock(&p->thread_lock);
				record.stx_nlink = 2u + threads;
			}
		}
		return c64_copyout(p, a[4], &record, sizeof(record));
	}
	case 43:
	case 79: {
		if (nr == 79 && (a[3] & ~(uint64_t)(AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW)))
			return -EINVAL;
		bool empty = nr == 79 && !*path && (a[3] & AT_EMPTY_PATH);
		if (empty && dir != AT_FDCWD)
			return dir < 0 ? -EBADF : c64_fd_metadata(p, dir, false, a[2], false);
		int fd = openat(dir, empty ? "." : path, O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
		if (fd < 0)
			return -errno;
		int64_t ret =
			nr == 43 ? c64_fd_filesystem(p, fd, a[1]) : c64_fd_metadata(p, fd, false, a[2], false);
		close(fd);
		return ret;
	}
	case 45:
		return c64_host_result(truncate(path, (off_t)a[1]));
	case 48:
		return c64_host_result(faccessat(dir, path, (int)a[2], 0));
	case 439:
#ifdef SYS_faccessat2
		return c64_host_result(syscall(SYS_faccessat2, dir, path, (int)a[2], (int)a[3]));
#else
		return c64_host_result(faccessat(dir, path, (int)a[2], (int)a[3]));
#endif
	case 49:
		return c64_host_result(chdir(path));
	case 53:
		return c64_host_result(fchmodat(dir, path, (mode_t)a[2], 0));
	case 54:
		return c64_host_result(fchownat(dir, path, (uid_t)a[2], (gid_t)a[3], (int)a[4]));
	case 56:
		return c64_desktop_install(
			p, openat(dir, path, c64_open_flags((unsigned)a[2]) | O_CLOEXEC, (mode_t)a[3]),
			(a[2] & C64_O_CLOEXEC) != 0, 0);
	case 78: {
		if ((int64_t)a[3] <= 0)
			return -EINVAL;
		size_t size = a[3] < sizeof(other) ? (size_t)a[3] : sizeof(other);
		ssize_t n;
		pid_t proc_pid = 0;
		bool proc_self = false;
		char exe[C64_PATH_LIMIT];
		if (c64_desktop_parse_proc_leaf(c, a[0], path, "exe", &proc_pid, &proc_self)) {
			if (proc_self && p->exe_path) {
				n = (ssize_t)strnlen(p->exe_path, size);
				memcpy(other, p->exe_path, (size_t)n);
			} else if (!proc_self && c64_desktop_extract_guest_cmdline(p, proc_pid, nullptr, nullptr, exe)) {
				n = (ssize_t)strnlen(exe, size);
				memcpy(other, exe, (size_t)n);
			} else {
				n = readlinkat(dir, path, other, size);
			}
		} else {
			n = readlinkat(dir, path, other, size);
		}
		return n < 0 ? -errno : c64_copyout(p, a[2], other, (size_t)n) ? -EFAULT : n;
	}
	case 88: {
		struct timespec times[2];
		if (a[2] && !c64_desktop_read(p, a[2], times, sizeof(times)))
			return -EFAULT;
		return c64_host_result(utimensat(dir, path, a[2] ? times : nullptr, (int)a[3]));
	}
	default:
		return -ENOSYS;
	}
}


static int64_t control(c64_desktop_call *c, int fd, const uint64_t a[6]) {
	int cmd = (int)a[1];
	switch (cmd) {
	case F_DUPFD:
	case F_DUPFD_CLOEXEC:
	case F_GETFD:
	case F_SETFD: {
		pthread_mutex_lock(&c->p->fd_lock);
		int64_t ret = c64_fcntl(c->p, a);
		pthread_mutex_unlock(&c->p->fd_lock);
		return ret;
	}
	case F_GETFL: {
		int flags = fcntl(fd, cmd);
		return flags < 0 ? -errno : (int64_t)c64_guest_flags(flags);
	}
	case F_SETFL:
		return c64_host_result(fcntl(fd, cmd, c64_open_flags((unsigned)a[2])));
	case F_GETLK:
	case F_SETLK:
	case F_SETLKW:
	case F_OFD_GETLK:
	case F_OFD_SETLK:
	case F_OFD_SETLKW: {
		struct flock lock;
		static_assert(sizeof(lock) == 32);
		if (!c64_desktop_read(c->p, a[2], &lock, sizeof(lock)))
			return -EFAULT;
		int64_t rc;
		if (cmd == F_SETLKW || cmd == F_OFD_SETLKW)
			C64_RETRY_INTR(rc, c->p, fcntl(fd, cmd, &lock));
		else
			rc = c64_host_result(fcntl(fd, cmd, &lock));
		if (rc < 0)
			return rc;
		return cmd == F_GETLK || cmd == F_OFD_GETLK ? c64_copyout(c->p, a[2], &lock, sizeof(lock)) : 0;
	}
	case F_SETOWN_EX:
	case F_GETOWN_EX:
	case F_GET_RW_HINT:
	case F_SET_RW_HINT:
	case F_GET_FILE_RW_HINT:
	case F_SET_FILE_RW_HINT: {
		uint64_t data = 0;
		bool set = cmd == F_SETOWN_EX || cmd == F_SET_RW_HINT || cmd == F_SET_FILE_RW_HINT;
		if (set && !c64_desktop_read(c->p, a[2], &data, sizeof(data)))
			return -EFAULT;
		if (fcntl(fd, cmd, &data) < 0)
			return -errno;
		return set ? 0 : c64_copyout(c->p, a[2], &data, sizeof(data));
	}
	case F_GETOWN:
	case F_SETOWN:
	case F_GETSIG:
	case F_SETSIG:
	case F_SETLEASE:
	case F_GETLEASE:
	case F_NOTIFY:
	case F_SETPIPE_SZ:
	case F_GETPIPE_SZ:
	case F_ADD_SEALS:
	case F_GET_SEALS:
		return c64_host_result(syscall(SYS_fcntl, fd, cmd, a[2]));
	default:
		return -EINVAL;
	}
}


int64_t c64_desktop_vfs(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	int fd;
	switch (nr) {
	case 223:
		return -posix_fadvise(c64_desktop_fd(c, a[0]), (off_t)a[1], (off_t)a[2], (int)a[3]);
	case 26:
		if (a[0] & ~(uint64_t)(IN_CLOEXEC | IN_NONBLOCK))
			return -EINVAL;
		return c64_desktop_install(p, inotify_init1((int)a[0] | IN_CLOEXEC), (a[0] & IN_CLOEXEC) != 0, 0);
	case 27: {
		char path[C64_PATH_LIMIT];
		int error = c64_desktop_path(c, C64_AT_FDCWD, a[1], !(a[2] & IN_DONT_FOLLOW), path);
		if (error)
			return error;
		return c64_host_result(inotify_add_watch(c64_desktop_fd(c, a[0]), path, (uint32_t)a[2]));
	}
	case 28:
		return c64_host_result(inotify_rm_watch(c64_desktop_fd(c, a[0]), (int)a[1]));
	case 17: {
		char path[C64_PATH_LIMIT];
		if (!getcwd(path, sizeof(path)))
			return -errno;
		size_t n = strlen(path) + 1;
		return n > a[1] ? -ERANGE : c64_copyout(p, a[0], path, n) ? -EFAULT : (int64_t)n;
	}
	case 5:
	case 6:
	case 7:
	case 8:
	case 9:
	case 10:
	case 11:
	case 12:
	case 13:
	case 14:
	case 15:
	case 16: { /* xattr family: [l|f]{set,get,list,remove}xattr */
		bool by_fd = nr == 7 || nr == 10 || nr == 13 || nr == 16;
		bool follow = nr == 5 || nr == 8 || nr == 11 || nr == 14;
		char path[C64_PATH_LIMIT];
		int xfd = -1;
		if (by_fd) {
			xfd = c64_desktop_fd(c, a[0]);
			if (xfd < 0)
				return -EBADF;
		} else {
			int err = c64_desktop_path(c, C64_AT_FDCWD, a[0], follow, path);
			if (err)
				return err;
		}
		if (nr >= 11 && nr <= 13) { /* listxattr */
			size_t sz = a[2] > 65536 ? 65536 : (size_t)a[2];
			char sbuf[512];
			char *buf = sz ? (sz <= sizeof(sbuf) ? sbuf : malloc(sz)) : nullptr;
			if (sz && !buf)
				return -ENOMEM;
			ssize_t rc = nr == 11 ? listxattr(path, buf, sz)
						: nr == 12 ? llistxattr(path, buf, sz)
									: flistxattr(xfd, buf, sz);
			int64_t ret = c64_host_result(rc);
			if (rc > 0 && sz && c64_copyout(p, a[1], buf, (size_t)rc))
				ret = -EFAULT;
			if (buf && buf != sbuf)
				free(buf);
			return ret;
		}
		char name[C64_PATH_LIMIT];
		int nerr = c64_guest_path(p->vm, a[1], name);
		if (nerr)
			return -nerr;
		if (nr >= 14) /* removexattr */
			return c64_host_result(nr == 14 ? removexattr(path, name)
									: nr == 15 ? lremovexattr(path, name)
												: fremovexattr(xfd, name));
		if (nr <= 7) { /* setxattr */
			if (a[3] > 65536)
				return -E2BIG;
			size_t sz = (size_t)a[3];
			uint8_t sbuf[512];
			void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
			if (sz && !buf)
				return -ENOMEM;
			int64_t ret = sz && !c64_desktop_read(p, a[2], buf, sz)
								? -EFAULT
								: c64_host_result(nr == 5 ? setxattr(path, name, buf, sz, (int)a[4])
												: nr == 6 ? lsetxattr(path, name, buf, sz, (int)a[4])
															: fsetxattr(xfd, name, buf, sz, (int)a[4]));
			if (buf && buf != (void *)sbuf)
				free(buf);
			return ret;
		}
		/* getxattr */
		size_t sz = a[3] > 65536 ? 65536 : (size_t)a[3];
		uint8_t sbuf[512];
		void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
		if (sz && !buf)
			return -ENOMEM;
		ssize_t rc = nr == 8 ? getxattr(path, name, buf, sz)
					: nr == 9 ? lgetxattr(path, name, buf, sz)
							: fgetxattr(xfd, name, buf, sz);
		int64_t ret = c64_host_result(rc);
		if (rc > 0 && sz && c64_copyout(p, a[2], buf, (size_t)rc))
			ret = -EFAULT;
		if (buf && buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	case 452: /* fchmodat2 */ {
#ifdef SYS_fchmodat2
		char path[C64_PATH_LIMIT];
		int err = c64_desktop_path(c, a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), path);
		if (err)
			return err;
		int dir = c64_desktop_dir(c, a[0], path);
		return c64_host_result(syscall(SYS_fchmodat2, dir, path, (mode_t)a[2], (int)a[3]));
#else
		return -ENOSYS;
#endif
	}
	case 262: { /* fanotify_init(flags, event_f_flags) */
#ifdef SYS_fanotify_init
		unsigned flags = (unsigned)a[0];
		unsigned ev_flags = (unsigned)c64_open_flags((unsigned)a[1]);
		int host_fd =
			(int)syscall(SYS_fanotify_init, flags | 1u /* FAN_CLOEXEC */, ev_flags | O_CLOEXEC);
		return c64_desktop_install(p, host_fd, (flags & 1u) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 263: { /* fanotify_mark(fanotify_fd, flags, mask, dirfd, pathname) */
#ifdef SYS_fanotify_mark
		int ffd = c64_desktop_fd(c, a[0]);
		if (ffd < 0)
			return -EBADF;
		char path[C64_PATH_LIMIT];
		const char *parg = nullptr;
		int dir = AT_FDCWD;
		if (a[4]) {
			int err = c64_desktop_path(c, a[3], a[4], !(a[1] & 0x04u), path);
			if (err)
				return err;
			dir = c64_desktop_dir(c, a[3], path);
			parg = path;
		} else {
			dir = c64_desktop_dir(c, a[3], nullptr);
		}
		return c64_host_result(syscall(SYS_fanotify_mark, ffd, (unsigned)a[1], a[2], dir, parg));
#else
		return -ENOSYS;
#endif
	}
	case 264: { /* name_to_handle_at(dfd, name, handle, mnt_id, flag) */
#ifdef SYS_name_to_handle_at
		char path[C64_PATH_LIMIT];
		int err = c64_desktop_path(c, a[0], a[1], (a[4] & (unsigned)AT_SYMLINK_FOLLOW) != 0, path);
		if (err)
			return err;
		int dir = c64_desktop_dir(c, a[0], path);
		struct {
			uint32_t handle_bytes;
			int32_t handle_type;
			uint8_t f_handle[128];
		} fh = {0};
		if (!c64_desktop_read(p, a[2], &fh.handle_bytes, sizeof(fh.handle_bytes)))
			return -EFAULT;
		uint32_t cap = fh.handle_bytes;
		if (cap > sizeof(fh.f_handle))
			fh.handle_bytes = sizeof(fh.f_handle);
		int mnt_id = 0;
		long rc = syscall(SYS_name_to_handle_at, dir, path, &fh, &mnt_id, (int)a[4]);
		if (rc < 0) {
			int serr = errno;
			if (serr == EOVERFLOW)
				(void)c64_copyout(p, a[2], &fh.handle_bytes, sizeof(fh.handle_bytes));
			return -serr;
		}
		size_t out_sz = 8u + (fh.handle_bytes <= sizeof(fh.f_handle) ? fh.handle_bytes : 0u);
		if (out_sz > 8u + cap)
			out_sz = 8u + cap;
		if (c64_copyout(p, a[2], &fh, out_sz) ||
			(a[3] && c64_copyout(p, a[3], &mnt_id, sizeof(mnt_id))))
			return -EFAULT;
		return 0;
#else
		return -ENOSYS;
#endif
	}
	case 265: { /* open_by_handle_at(mountdirfd, handle, flags) */
#ifdef SYS_open_by_handle_at
		int mfd = c64_desktop_fd(c, a[0]);
		if (mfd < 0)
			return -EBADF;
		struct {
			uint32_t handle_bytes;
			int32_t handle_type;
			uint8_t f_handle[128];
		} fh = {0};
		if (!c64_desktop_read(p, a[1], &fh, 8))
			return -EFAULT;
		if (fh.handle_bytes > sizeof(fh.f_handle))
			return -EINVAL;
		if (fh.handle_bytes && !c64_desktop_read(p, a[1] + 8, fh.f_handle, fh.handle_bytes))
			return -EFAULT;
		int flags = c64_open_flags((unsigned)a[2]);
		int host_fd = (int)syscall(SYS_open_by_handle_at, mfd, &fh, flags | O_CLOEXEC);
		return c64_desktop_install(p, host_fd, (flags & O_CLOEXEC) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 451: { /* cachestat(fd, cstat_range, cstat, flags) */
#ifdef SYS_cachestat
		int hfd = c64_desktop_fd(c, a[0]);
		if (hfd < 0)
			return -EBADF;
		uint64_t range[2] = {0}, cstat[5] = {0};
		if (!c64_desktop_read(p, a[1], range, sizeof(range)))
			return -EFAULT;
		if (syscall(SYS_cachestat, hfd, range, cstat, (unsigned)a[3]) < 0)
			return -errno;
		return c64_copyout(p, a[2], cstat, sizeof(cstat));
#else
		return -ENOSYS;
#endif
	}
	case 437: { /* openat2 */
#ifdef SYS_openat2
		if (a[3] < sizeof(struct open_how) || a[3] > C64_PAGE_SIZE)
			return -EINVAL;
		struct open_how how = {0};
		if (!c64_desktop_read(p, a[2], &how, sizeof(how)))
			return -EFAULT;
		if (a[3] > sizeof(how)) {
			uint8_t extra[64];
			size_t rem = (size_t)(a[3] - sizeof(how)), off = sizeof(how);
			while (rem) {
				size_t chunk = rem < sizeof(extra) ? rem : sizeof(extra);
				if (!c64_desktop_read(p, a[2] + off, extra, chunk))
					return -EFAULT;
				for (size_t i = 0; i < chunk; ++i)
					if (extra[i])
						return -E2BIG;
				off += chunk;
				rem -= chunk;
			}
		}
		if (how.flags > UINT32_MAX)
			return -EINVAL;
		char path[C64_PATH_LIMIT];
		int dir;
		if ((int)a[0] != AT_FDCWD && (how.resolve & (RESOLVE_IN_ROOT | RESOLVE_BENEATH))) {
			int err = c64_guest_path(p->vm, a[1], path);
			if (err)
				return -err;
			dir = c64_desktop_fd(c, a[0]);
			if (dir < 0)
				return -EBADF;
		} else {
			bool follow = !(how.flags & C64_O_NOFOLLOW) && !(how.resolve & RESOLVE_NO_SYMLINKS);
			int err = c64_desktop_path(c, a[0], a[1], follow, path);
			if (err)
				return err;
			dir = c64_desktop_dir(c, a[0], path);
		}
		struct open_how host_how = {
			.flags = (uint64_t)(unsigned)c64_open_flags((unsigned)how.flags) | O_CLOEXEC,
			.mode = how.mode,
			.resolve = how.resolve,
		};
		int open_fd = (int)syscall(SYS_openat2, dir, path, &host_how, sizeof(host_how));
		return c64_desktop_install(p, open_fd, (how.flags & C64_O_CLOEXEC) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 33:
	case 34:
	case 35:
	case 36:
	case 37:
	case 38:
	case 43:
	case 45:
	case 48:
	case 49:
	case 53:
	case 54:
	case 56:
	case 78:
	case 79:
	case 88:
	case 276:
	case 291:
	case 439:
		return path_call(c, nr, a);
	case 25:
	case 29:
	case 32:
	case 46:
	case 47:
	case 50:
	case 52:
	case 55:
	case 61:
	case 62:
	case 82:
	case 83:
	case 84:
	case 44:
	case 80: {
		fd = c64_desktop_fd(c, a[0]);
		if (fd < 0) {
			pthread_mutex_lock(&p->fd_lock);
			c64_file *f = c64_fd_get(p, a[0]);
			bool is_pipe = f && f->pipe != nullptr;
			bool exists = f != nullptr;
			pthread_mutex_unlock(&p->fd_lock);
			if (!exists)
				return -EBADF;
			if (nr == 80)
				return c64_fd_metadata(p, -1, is_pipe, a[1], false);
			uint8_t b[120] = {0};
			c64_store_le64(b, is_pipe ? 0x50495045u : 0x63663634u);
			c64_store_le64(b + 8, C64_PAGE_SIZE);
			c64_store_le64(b + 64, 255);
			c64_store_le64(b + 72, C64_PAGE_SIZE);
			return c64_copyout(p, a[1], b, sizeof(b));
		}
		break;
	}
	case 213:
	case 267:
	case 268:
		fd = c64_desktop_fd(c, a[0]);
		break;
	case 227: { /* msync */
		if ((a[0] & (C64_PAGE_SIZE - 1)) || (a[2] & ~(uint64_t)(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
			((a[2] & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC)))
			return -EINVAL;
		if (!a[1])
			return 0;
		if (a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
			return -ENOMEM;
		uint64_t len = (a[1] + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
		if (a[0] >= p->vm->limit || len > p->vm->limit - a[0])
			return -ENOMEM;
		c64_thread *t = c64_current_thread;
		bool entered = t && t->process == p && !c64_vm_gate_held;
		if (entered)
			c64_gate_enter_shared(p, t);
		c64_vm_rdlock(p->vm);
		uint64_t pages = len / C64_PAGE_SIZE;
		uint64_t first_pg = a[0] / C64_PAGE_SIZE;
		bool ok = true;
		for (uint64_t k = 0; k < pages; ++k) {
			uint64_t pg = first_pg + k;
			c64_page *page = c64_translate_page(p->vm, pg);
			if (page) {
				if ((a[2] & MS_SYNC) && c64_page_shared(page) && page->shared_host)
					(void)msync(page->shared_host, C64_PAGE_SIZE, MS_SYNC);
			} else {
				uint64_t va = pg * C64_PAGE_SIZE;
				size_t si = c64_sparse_next(p, va);
				if (si >= p->sparse_count || p->sparse[si].start > va) {
					ok = false;
					break;
				}
			}
		}
		c64_vm_rdunlock(p->vm);
		if (entered)
			c64_gate_leave_shared(t);
		return ok ? 0 : -ENOMEM;
	}
	case 228: /* mlock */
	case 229: /* munlock */
	case 284: /* mlock2 */ {
		if (nr == 284 && (a[2] & ~UINT64_C(1))) /* MLOCK_ONFAULT */
			return -EINVAL;
		if (!a[1])
			return 0;
		uint64_t start = a[0] & ~UINT64_C(4095);
		uint64_t off = a[0] - start;
		if (a[1] > UINT64_MAX - off - (C64_PAGE_SIZE - 1))
			return -ENOMEM;
		uint64_t len = (a[1] + off + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
		if (start >= p->vm->limit || len > p->vm->limit - start)
			return -ENOMEM;
		c64_thread *t = c64_current_thread;
		bool entered = t && t->process == p && !c64_vm_gate_held;
		if (entered)
			c64_gate_enter_shared(p, t);
		c64_vm_rdlock(p->vm);
		uint64_t pages = len / C64_PAGE_SIZE;
		uint64_t first_pg = start / C64_PAGE_SIZE;
		bool ok = true;
		for (uint64_t k = 0; k < pages; ++k) {
			uint64_t pg = first_pg + k;
			if (!c64_translate_page(p->vm, pg)) {
				uint64_t va = pg * C64_PAGE_SIZE;
				size_t si = c64_sparse_next(p, va);
				if (si >= p->sparse_count || p->sparse[si].start > va) {
					ok = false;
					break;
				}
			}
		}
		c64_vm_rdunlock(p->vm);
		if (entered)
			c64_gate_leave_shared(t);
		return ok ? 0 : -ENOMEM;
	}
	case 230: /* mlockall */
		if (!a[0] || (a[0] & ~UINT64_C(7))) /* MCL_CURRENT|MCL_FUTURE|MCL_ONFAULT */
			return -EINVAL;
		return 0;
	case 231: /* munlockall */
		return 0;
	case 232: /* mincore */ {
		if ((a[0] & (C64_PAGE_SIZE - 1)) || a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
			return -EINVAL;
		uint64_t pages = (a[1] + C64_PAGE_SIZE - 1) / C64_PAGE_SIZE;
		if (!pages)
			return 0;
		if (pages > 1048576 || a[0] >= p->vm->limit || pages * C64_PAGE_SIZE > p->vm->limit - a[0])
			return -ENOMEM;
		uint8_t *vec = calloc((size_t)pages, 1);
		if (!vec)
			return -ENOMEM;
		c64_thread *t = c64_current_thread;
		bool entered = t && t->process == p && !c64_vm_gate_held;
		if (entered)
			c64_gate_enter_shared(p, t);
		c64_vm_rdlock(p->vm);
		uint64_t first_pg = a[0] / C64_PAGE_SIZE;
		bool ok = true;
		for (uint64_t k = 0; k < pages; ++k) {
			uint64_t pg = first_pg + k;
			if (c64_translate_page(p->vm, pg)) {
				vec[k] = 1;
			} else {
				uint64_t va = pg * C64_PAGE_SIZE;
				size_t si = c64_sparse_next(p, va);
				if (si < p->sparse_count && p->sparse[si].start <= va)
					vec[k] = 0;
				else {
					ok = false;
					break;
				}
			}
		}
		c64_vm_rdunlock(p->vm);
		if (entered)
			c64_gate_leave_shared(t);
		int64_t ret = ok ? (c64_copyout(p, a[2], vec, (size_t)pages) ? -EFAULT : 0) : -ENOMEM;
		free(vec);
		return ret;
	}
	case 214:
	case 215:
	case 216:
	case 222:
	case 226:
	case 233:
	case 288: { /* pkey_mprotect */
		if (nr == 288 && (int)a[3] != -1)
			return -EINVAL;
		bool is_protect = nr == 226 || nr == 288;
		if (is_protect && !(p->mdwe_flags & 1u) && !(a[0] % C64_PAGE_SIZE) &&
			a[0] < p->vm->limit && a[1] <= UINT64_MAX - (C64_PAGE_SIZE - 1) &&
			!(a[2] & ~(UINT64_C(7) | UINT64_C(0x18))) && !(a[2] & 4u)) {
			uint64_t psize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
			if (!psize ||
				c64_vm_protect_fast(p->vm, (c64_guest_range){{a[0]}, {psize}},
									(unsigned)(a[2] & 7u)) == C64_OK)
				return 0;
		}
		if (nr == 233 && !(a[0] % C64_PAGE_SIZE) && a[1] <= UINT64_MAX - (C64_PAGE_SIZE - 1)) {
			uint64_t msize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
			bool advisory = a[2] <= 3 || a[2] == 8 || (a[2] >= 12 && a[2] <= 17) ||
							(a[2] >= 20 && a[2] <= 23) || a[2] == 25;
			if ((advisory || a[2] == 4 || a[2] == 24) &&
				c64_vm_madvise_fast(p->vm, (c64_guest_range){{a[0]}, {msize}}, advisory) == C64_OK)
				return 0;
		}
		bool need_fd = nr == 222 && !(a[3] & 0x20u); /* File-backed mmap only. */
		c64_gate_exclusive(p);
		if (need_fd)
			pthread_mutex_lock(&p->fd_lock);
		int64_t ret;
		if (nr == 214)
			ret = c64_brk(p, a[0]);
		else if (nr == 216)
			ret = c64_mremap(p, a);
		else if (nr == 222)
			ret = c64_mmap(p, a);
		else if (nr == 233)
			ret = c64_madvise(p, a);
		else
			ret = c64_page_call(p, a, is_protect);
		if (need_fd)
			pthread_mutex_unlock(&p->fd_lock);
		c64_gate_release(p);
		return ret;
	}
	default:
		*handled = false;
		return 0;
	}
	if (fd < 0) {
		if (nr == 25 && ((int)a[1] == F_DUPFD || (int)a[1] == F_DUPFD_CLOEXEC ||
						(int)a[1] == F_GETFD || (int)a[1] == F_SETFD))
			return control(c, fd, a);
		if (nr == 29) {
			pthread_mutex_lock(&p->fd_lock);
			bool exists = c64_fd_get(p, a[0]) != nullptr;
			pthread_mutex_unlock(&p->fd_lock);
			return exists ? -ENOTTY : -EBADF;
		}
		return -EBADF;
	}
	switch (nr) {
	case 25:
		return control(c, fd, a);
	case 29: {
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
			op == SIOCGIFTXQLEN) {
			struct ifreq req;
			static_assert(sizeof(req) == 40);
			if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
				return -EFAULT;
			if (ioctl(fd, op, &req) < 0)
				return -errno;
			return c64_copyout(p, a[2], &req, sizeof(req));
		}
		if (op == FIOCLEX || op == FIONCLEX) {
			pthread_mutex_lock(&p->fd_lock);
			c64_fd_slot *slot = a[0] < C64_FD_LIMIT ? &c64_fd_slots(p)[a[0]] : nullptr;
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
			int guest_fd = c64_desktop_install(p, peer, (a[2] & C64_O_CLOEXEC) != 0, 0);
			return guest_fd;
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
		if (op == 0xc0086202UL) { /* DMA_BUF_IOCTL_EXPORT_SYNC_FILE */
			struct {
				uint32_t flags;
				int32_t fd;
			} req = {0};
			if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
				return -EFAULT;
			if (ioctl(fd, op, &req) < 0)
				return -errno;
			int guest_fd = c64_desktop_install(p, req.fd, true, 0);
			if (guest_fd < 0)
				return guest_fd;
			req.fd = guest_fd;
			if (c64_copyout(p, a[2], &req, sizeof(req))) {
				pthread_mutex_lock(&p->fd_lock);
				(void)c64_fd_close(p, (unsigned)guest_fd);
				pthread_mutex_unlock(&p->fd_lock);
				return -EFAULT;
			}
			return 0;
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
		if (_IOC_TYPE(op) == 'E') { /* EVDEV input devices (char major 13) */
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 13u) {
				size_t sz = _IOC_SIZE(op);
				unsigned dir = _IOC_DIR(op);
				if (dir == _IOC_NONE)
					return c64_host_result(ioctl(fd, op, (unsigned long)a[2]));
				if (sz <= 1024u) {
					alignas(8) uint8_t ebuf[1024] = {0};
					if ((dir & _IOC_WRITE) && sz && !c64_desktop_read(p, a[2], ebuf, sz))
						return -EFAULT;
					int rc = ioctl(fd, op, ebuf);
					if (rc < 0)
						return -errno;
					if ((dir & _IOC_READ) && sz && c64_copyout(p, a[2], ebuf, sz))
						return -EFAULT;
					return rc;
				}
			}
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
		bool write_in = op == FIONBIO || op == TCSETS || op == TCSETSW || op == TCSETSF ||
						op == C64_TCSETS2 || op == C64_TCSETSW2 || op == C64_TCSETSF2 ||
						op == TIOCSPGRP || op == TIOCSWINSZ || op == TIOCSPTLCK ||
						op == TIOCPKT || op == TIOCSETD || op == TIOCMSET || op == TIOCMBIC ||
						op == TIOCMBIS || op == TIOCSSOFTCAR || op == TIOCSTI ||
						op == C64_DMA_BUF_SYNC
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
			op != TIOCGSID && op != TIOCOUTQ && op != TIOCPKT && op != TIOCGETD &&
			op != TIOCSETD && op != TIOCMGET && op != TIOCMSET && op != TIOCMBIC &&
			op != TIOCMBIS && op != TIOCGSOFTCAR && op != TIOCSSOFTCAR && op != TIOCSTI &&
			op != BLKGETSIZE64 && op != BLKGETSIZE && op != BLKSSZGET && op != BLKBSZGET &&
			op != BLKPBSZGET && op != BLKIOMIN && op != BLKIOOPT && op != FIGETBSZ &&
			op != RNDGETENTCNT && op != C64_SIOCGSTAMP && op != C64_DMA_BUF_SYNC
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
	case 32: {
		int64_t rc;
		C64_RETRY_INTR(rc, p, flock(fd, (int)a[1]));
		return rc;
	}
	case 44:
		return c64_fd_filesystem(p, fd, a[1]);
	case 46:
		return c64_host_result(ftruncate(fd, (off_t)a[1]));
	case 47:
		return c64_host_result(fallocate(fd, (int)a[1], (off_t)a[2], (off_t)a[3]));
	case 50:
		return c64_host_result(fchdir(fd));
	case 52:
		return c64_host_result(fchmod(fd, (mode_t)a[1]));
	case 55:
		return c64_host_result(fchown(fd, (uid_t)a[1], (gid_t)a[2]));
	case 61: {
		if (c->files[c->count - 1]->proc_fd_dir)
			return c64_desktop_proc_fd_entries(p, fd, a[1], a[2]);
		size_t n = a[2] > C64_IO_LIMIT ? C64_IO_LIMIT : (size_t)a[2];
		alignas(8) uint8_t sbuf[4096];
		void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
		if (!buf)
			return -ENOMEM;
		long rc = syscall(SYS_getdents64, fd, buf, n);
		int64_t ret = c64_host_result(rc);
		if (rc > 0 && c64_copyout(p, a[1], buf, (size_t)rc))
			ret = -EFAULT;
		if (buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	case 80:
		return c64_fd_metadata(p, fd, false, a[1], false);
	case 82:
		return c64_host_result(fsync(fd));
	case 83:
		return c64_host_result(fdatasync(fd));
	case 84:
		return c64_host_result(sync_file_range(fd, (off_t)a[1], (off_t)a[2], (unsigned)a[3]));
	case 213:
		return c64_host_result(readahead(fd, (off_t)a[1], (size_t)a[2]));
	case 267:
		return c64_host_result(syncfs(fd));
	case 268:
		return c64_host_result(setns(fd, (int)a[1]));
	default:
		return c64_host_result(lseek(fd, (off_t)a[1], (int)a[2]));
	}
}
#endif
