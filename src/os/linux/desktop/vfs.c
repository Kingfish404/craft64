#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include "core/base/endian.h"
#ifdef __linux__
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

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
		int sflags = (int)a[2];
		if (c->scratch_fd >= 0)
			sflags &= ~AT_SYMLINK_NOFOLLOW;
		if (statx(dir, path, sflags, (unsigned)a[3], &record) < 0)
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
		int fd = openat(dir, empty ? "." : path,
						O_PATH | O_CLOEXEC | ((follow || c->scratch_fd >= 0) ? 0 : O_NOFOLLOW));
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
	case 56: {
		int oflags = c64_open_flags((unsigned)a[2]) | O_CLOEXEC;
		if (c->scratch_fd >= 0) {
			if (oflags & O_DIRECTORY)
				return -ENOTDIR;
			oflags &= ~O_NOFOLLOW;
		}
		int64_t gfd = c64_desktop_install(p, openat(dir, path, oflags, (mode_t)a[3]),
										(a[2] & C64_O_CLOEXEC) != 0, 0);
		if (gfd >= 0 && c->proc_maps_kind) {
			pthread_mutex_lock(&p->fd_lock);
			c64_file *mf = c64_fd_get(p, (uint64_t)gfd);
			if (mf) {
				mf->proc_maps_kind = c->proc_maps_kind;
				mf->proc_maps_pid = c->proc_maps_pid;
				mf->proc_maps_epoch = c->proc_maps_epoch;
			}
			pthread_mutex_unlock(&p->fd_lock);
		}
		return gfd;
	}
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
	case 463: /* setxattrat */
	case 464: /* getxattrat */
	case 465: /* listxattrat */
	case 466: /* removexattrat */
		return c64_desktop_xattrat(c, nr, a);
	case 262: { /* fanotify_init(flags, event_f_flags) */
#ifdef SYS_fanotify_init
		unsigned flags = (unsigned)a[0];
		unsigned ev_flags = (unsigned)c64_open_flags((unsigned)a[1]);
		int host_fd =
			(int)syscall(SYS_fanotify_init, flags | 1u /* FAN_CLOEXEC */, ev_flags | O_CLOEXEC);
		if (host_fd < 0)
			return -errno;
		c64_file *f = c64_desktop_make_file(host_fd);
		if (!f) {
			close(host_fd);
			return -ENOMEM;
		}
		f->fanotify_fd = true;
		f->flags = (unsigned)a[1];
		pthread_mutex_lock(&p->fd_lock);
		int slot = c64_fd_reserve(p, 0);
		if (slot >= 0)
			c64_fd_commit(p, (unsigned)slot, f, (flags & 1u) != 0);
		pthread_mutex_unlock(&p->fd_lock);
		if (slot < 0) {
			free(f);
			close(host_fd);
			return slot;
		}
		return slot;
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
		/* Synthetic virtual procfs files are staged via memfd in c->scratch_fd and
			passed as /proc/self/fd/N; strip RESOLVE_NO_MAGICLINKS/NO_SYMLINKS/IN_ROOT
			so regular virtual files open normally. */
		if (c->scratch_fd >= 0) {
			if (host_how.flags & O_DIRECTORY)
				return -ENOTDIR;
			host_how.flags &= ~(uint64_t)O_NOFOLLOW;
			host_how.resolve &= ~(uint64_t)(RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS |
											RESOLVE_IN_ROOT | RESOLVE_BENEATH | RESOLVE_NO_XDEV);
		}
		int open_fd = (int)syscall(SYS_openat2, dir, path, &host_how, sizeof(host_how));
		if (open_fd < 0 && errno == ENOSYS && !host_how.resolve)
			open_fd = openat(dir, path, (int)host_how.flags, (mode_t)host_how.mode);
		int64_t gfd = c64_desktop_install(p, open_fd, (how.flags & C64_O_CLOEXEC) != 0, 0);
		if (gfd >= 0 && c->proc_maps_kind) {
			pthread_mutex_lock(&p->fd_lock);
			c64_file *mf = c64_fd_get(p, (uint64_t)gfd);
			if (mf) {
				mf->proc_maps_kind = c->proc_maps_kind;
				mf->proc_maps_pid = c->proc_maps_pid;
				mf->proc_maps_epoch = c->proc_maps_epoch;
			}
			pthread_mutex_unlock(&p->fd_lock);
		}
		return gfd;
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
		fd = c64_desktop_fd(c, a[0]);
		break;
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
		int64_t sync_err = 0;
		for (uint64_t k = 0; k < pages; ++k) {
			uint64_t pg = first_pg + k;
			c64_page *page = c64_translate_page(p->vm, pg);
			if (page) {
				if ((a[2] & MS_SYNC) && c64_page_shared(page) && page->shared_host &&
					msync(page->shared_host, C64_PAGE_SIZE, MS_SYNC) < 0) {
					sync_err = -errno;
					break;
				}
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
		return sync_err ? sync_err : ok ? 0 : -ENOMEM;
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
	case 288: /* pkey_mprotect */
	case 462: { /* mseal */
		if (nr == 288 && (int)a[3] != -1)
			return -EINVAL;
		bool is_protect = nr == 226 || nr == 288;
		bool threaded = __atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE);
		if (is_protect && !threaded && !(__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE) & 1u) &&
			!(a[0] % C64_PAGE_SIZE) && a[0] < p->vm->limit &&
			a[1] <= UINT64_MAX - (C64_PAGE_SIZE - 1) &&
			!(a[2] & ~(UINT64_C(7) | UINT64_C(0x18))) && !(a[2] & 4u)) {
			uint64_t psize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
			if (!psize)
				return 0;
			if (!c64_vma_range_sealed(p, a[0], a[0] + psize) &&
				c64_vm_protect_fast(p->vm, (c64_guest_range){{a[0]}, {psize}},
									(unsigned)(a[2] & 7u)) == C64_OK) {
				(void)c64_vma_set_perm(p, a[0], a[0] + psize, (uint8_t)(a[2] & 7u));
				return 0;
			}
		}
		if (nr == 233 && !(a[0] % C64_PAGE_SIZE) && a[1] <= UINT64_MAX - (C64_PAGE_SIZE - 1)) {
			uint64_t msize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
			bool advisory = a[2] <= 3 || a[2] == 8 || (a[2] >= 12 && a[2] <= 17) ||
							(a[2] >= 20 && a[2] <= 23) || a[2] == 25;
			c64_thread *t = c64_current_thread;
			bool entered = threaded && t && t->process == p && !c64_vm_gate_held;
			if (entered)
				c64_gate_enter_shared(p, t);
			bool mut_safe = (a[2] == 4 || a[2] == 24) && a[0] <= UINT64_MAX - msize &&
							!c64_vma_range_sealed(p, a[0], a[0] + msize) &&
							!c64_vma_range_has_file_or_shared(p, a[0], a[0] + msize);
			bool fast_ok =
				(advisory || mut_safe) &&
				c64_vm_madvise_fast(p->vm, (c64_guest_range){{a[0]}, {msize}}, advisory) == C64_OK;
			if (entered)
				c64_gate_leave_shared(t);
			if (fast_ok)
				return 0;
		}
		bool need_fd = nr == 222 && !(a[3] & 0x20u); /* File-backed mmap only. */
		c64_file *mmap_file = nullptr;
		if (need_fd) {
			pthread_mutex_lock(&p->fd_lock);
			mmap_file = c64_fd_get(p, a[4]);
			if (mmap_file)
				__atomic_add_fetch(&mmap_file->refs, 1, __ATOMIC_RELAXED);
			pthread_mutex_unlock(&p->fd_lock);
		}
		c64_gate_exclusive(p);
		int64_t ret;
		if (nr == 214)
			ret = c64_brk(p, a[0]);
		else if (nr == 216)
			ret = c64_mremap(p, a);
		else if (nr == 222)
			ret = c64_mmap_pinned(p, a, mmap_file);
		else if (nr == 233)
			ret = c64_madvise(p, a);
		else if (nr == 462)
			ret = c64_mseal(p, a);
		else
			ret = c64_page_call(p, a, is_protect);
		c64_gate_release(p);
		if (mmap_file)
			c64_file_release(p, mmap_file);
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
	case 29:
		return c64_desktop_ioctl(c, fd, a);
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
	default: {
		if (c->count > 0 && c->files[c->count - 1]->proc_maps_kind && (int)a[2] == SEEK_SET &&
			(off_t)a[1] == 0)
			c64_proc_maps_refresh(p, c->files[c->count - 1]);
		return c64_host_result(lseek(fd, (off_t)a[1], (int)a[2]));
	}
	}
}
#endif
