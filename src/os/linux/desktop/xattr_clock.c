#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#ifdef __linux__
#include "core/base/endian.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

typedef struct {
	uint64_t value;
	uint32_t size;
	uint32_t flags;
} c64_xattr_args;
static_assert(sizeof(c64_xattr_args) == 16);

static int read_xattr_args(c64_process *p, uint64_t addr, uint64_t usize, c64_xattr_args *out) {
	if (usize < sizeof(*out) || usize > C64_PAGE_SIZE)
		return -EINVAL;
	if (!c64_desktop_read(p, addr, out, sizeof(*out)))
		return -EFAULT;
	if (usize > sizeof(*out)) {
		uint8_t extra[64];
		size_t rem = (size_t)(usize - sizeof(*out)), off = sizeof(*out);
		while (rem) {
			size_t chunk = rem < sizeof(extra) ? rem : sizeof(extra);
			if (!c64_desktop_read(p, addr + off, extra, chunk))
				return -EFAULT;
			for (size_t i = 0; i < chunk; ++i)
				if (extra[i])
					return -E2BIG;
			off += chunk;
			rem -= chunk;
		}
	}
	return 0;
}

int64_t c64_desktop_xattrat(c64_desktop_call *c, uint64_t nr, const uint64_t a[6]) {
	c64_process *p = c->p;
	uint32_t at_flags = (uint32_t)a[2];
	if (at_flags & ~(uint32_t)(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT))
		return -EINVAL;
	bool nofollow = (at_flags & (uint32_t)AT_SYMLINK_NOFOLLOW) != 0;
	char raw_path[C64_PATH_LIMIT];
	bool empty = false;
	if (!a[1]) {
		if (!(at_flags & (uint32_t)AT_EMPTY_PATH))
			return -EFAULT;
		raw_path[0] = '\0';
		empty = true;
	} else {
		int err = c64_guest_path(p->vm, a[1], raw_path);
		if (err)
			return -err;
		empty = raw_path[0] == '\0' && (at_flags & (uint32_t)AT_EMPTY_PATH) != 0;
	}
	char path[C64_PATH_LIMIT];
	int dir = AT_FDCWD;
	int target_fd = -1;
	if (empty) {
		if ((int)a[0] == AT_FDCWD)
			return -EINVAL;
		target_fd = c64_desktop_fd(c, a[0]);
		if (target_fd < 0)
			return -EBADF;
		dir = target_fd;
		path[0] = '\0';
	} else {
		int err = c64_desktop_path(c, a[0], a[1], !nofollow, path);
		if (err)
			return err;
		dir = c64_desktop_dir(c, a[0], path);
	}
	if (nr == 465) { /* listxattrat(dfd, pathname, at_flags, list, size) */
		size_t sz = a[4] > 65536u ? 65536u : (size_t)a[4];
		char sbuf[512];
		char *buf = sz ? (sz <= sizeof(sbuf) ? sbuf : malloc(sz)) : nullptr;
		if (sz && !buf)
			return -ENOMEM;
		ssize_t rc = -1;
		bool native_done = false;
#ifdef SYS_listxattrat
		rc = (ssize_t)syscall(SYS_listxattrat, dir, path, at_flags, buf, sz);
		if (rc >= 0 || errno != ENOSYS)
			native_done = true;
#endif
		if (!native_done) {
			if (empty) {
				rc = flistxattr(target_fd, buf, sz);
				if (rc < 0 && errno == EBADF) {
					char fdpath[64];
					snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", target_fd);
					rc = listxattr(fdpath, buf, sz);
				}
			} else if (dir == AT_FDCWD || path[0] == '/') {
				rc = nofollow ? llistxattr(path, buf, sz) : listxattr(path, buf, sz);
			} else {
				int tfd = openat(dir, path, O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
				if (tfd >= 0) {
					char fdpath[64];
					snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", tfd);
					rc = listxattr(fdpath, buf, sz);
					int serr = errno;
					close(tfd);
					errno = serr;
				}
			}
		}
		int64_t ret = c64_host_result(rc);
		if (rc > 0 && sz && c64_copyout(p, a[3], buf, (size_t)rc))
			ret = -EFAULT;
		if (buf && buf != sbuf)
			free(buf);
		return ret;
	}
	char name[C64_PATH_LIMIT];
	int nerr = c64_guest_path(p->vm, a[3], name);
	if (nerr)
		return -nerr;
	if (nr == 466) { /* removexattrat(dfd, pathname, at_flags, name) */
#ifdef SYS_removexattrat
		long nrc = syscall(SYS_removexattrat, dir, path, at_flags, name);
		if (nrc >= 0 || errno != ENOSYS)
			return c64_host_result(nrc);
#endif
		if (empty) {
			int rc = fremovexattr(target_fd, name);
			if (rc < 0 && errno == EBADF) {
				char fdpath[64];
				snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", target_fd);
				rc = removexattr(fdpath, name);
			}
			return c64_host_result(rc);
		}
		if (dir == AT_FDCWD || path[0] == '/')
			return c64_host_result(nofollow ? lremovexattr(path, name) : removexattr(path, name));
		int tfd = openat(dir, path, O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
		if (tfd < 0)
			return -errno;
		char fdpath[64];
		snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", tfd);
		int rc = removexattr(fdpath, name);
		int serr = errno;
		close(tfd);
		return rc < 0 ? -serr : 0;
	}
	c64_xattr_args xargs = {0};
	int aerr = read_xattr_args(p, a[4], a[5], &xargs);
	if (aerr)
		return aerr;
	if (nr == 463) { /* setxattrat(dfd, pathname, at_flags, name, uargs, usize) */
		if (xargs.size > 65536u)
			return -E2BIG;
		size_t sz = xargs.size;
		uint8_t sbuf[512];
		void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
		if (sz && !buf)
			return -ENOMEM;
		if (sz && !c64_desktop_read(p, xargs.value, buf, sz)) {
			if (buf != (void *)sbuf)
				free(buf);
			return -EFAULT;
		}
		int rc = -1;
		bool native_done = false;
#ifdef SYS_setxattrat
		c64_xattr_args hargs = {
			.value = (uint64_t)(uintptr_t)buf,
			.size = xargs.size,
			.flags = xargs.flags,
		};
		rc = (int)syscall(SYS_setxattrat, dir, path, at_flags, name, &hargs, sizeof(hargs));
		if (rc >= 0 || errno != ENOSYS)
			native_done = true;
#endif
		if (!native_done) {
			if (empty) {
				rc = fsetxattr(target_fd, name, buf, sz, (int)xargs.flags);
				if (rc < 0 && errno == EBADF) {
					char fdpath[64];
					snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", target_fd);
					rc = setxattr(fdpath, name, buf, sz, (int)xargs.flags);
				}
			} else if (dir == AT_FDCWD || path[0] == '/') {
				rc = nofollow ? lsetxattr(path, name, buf, sz, (int)xargs.flags)
							: setxattr(path, name, buf, sz, (int)xargs.flags);
			} else {
				int tfd = openat(dir, path, O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
				if (tfd >= 0) {
					char fdpath[64];
					snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", tfd);
					rc = setxattr(fdpath, name, buf, sz, (int)xargs.flags);
					int serr = errno;
					close(tfd);
					errno = serr;
				}
			}
		}
		int64_t ret = c64_host_result(rc);
		if (buf && buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	/* 464: getxattrat(dfd, pathname, at_flags, name, uargs, usize) */
	if (xargs.flags != 0)
		return -EINVAL;
	size_t sz = xargs.size > 65536u ? 65536u : xargs.size;
	uint8_t sbuf[512];
	void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
	if (sz && !buf)
		return -ENOMEM;
	ssize_t rc = -1;
	bool native_done = false;
#ifdef SYS_getxattrat
	c64_xattr_args hargs = {
		.value = (uint64_t)(uintptr_t)buf,
		.size = (uint32_t)sz,
		.flags = 0,
	};
	rc = (ssize_t)syscall(SYS_getxattrat, dir, path, at_flags, name, &hargs, sizeof(hargs));
	if (rc >= 0 || errno != ENOSYS)
		native_done = true;
#endif
	if (!native_done) {
		if (empty) {
			rc = fgetxattr(target_fd, name, buf, sz);
			if (rc < 0 && errno == EBADF) {
				char fdpath[64];
				snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", target_fd);
				rc = getxattr(fdpath, name, buf, sz);
			}
		} else if (dir == AT_FDCWD || path[0] == '/') {
			rc = nofollow ? lgetxattr(path, name, buf, sz) : getxattr(path, name, buf, sz);
		} else {
			int tfd = openat(dir, path, O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
			if (tfd >= 0) {
				char fdpath[64];
				snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", tfd);
				rc = getxattr(fdpath, name, buf, sz);
				int serr = errno;
				close(tfd);
				errno = serr;
			}
		}
	}
	int64_t ret = c64_host_result(rc);
	if (rc > 0 && sz && c64_copyout(p, xargs.value, buf, (size_t)rc))
		ret = -EFAULT;
	if (buf && buf != (void *)sbuf)
		free(buf);
	return ret;
}

bool c64_translate_clockid(c64_desktop_call *c, clockid_t guest_clk, clockid_t *host_clk) {
	int32_t id = (int32_t)guest_clk;
	if (id < 0 && ((uint32_t)id & 7u) == 3u) { /* CLOCKFD */
		uint32_t gfd = (~(uint32_t)id) >> 3;
		int hfd = c64_desktop_fd(c, gfd);
		if (hfd < 0)
			return false;
		*host_clk = (clockid_t)(int32_t)((~(uint32_t)hfd << 3) | 3u);
		return true;
	}
	*host_clk = guest_clk;
	return true;
}

typedef struct {
	int slot;
	int host_fd;
	c64_file *file;
	size_t buf_off;
	bool cloexec;
} c64_fan_fd;

static void fanotify_abort(c64_process *p, c64_fan_fd *pending, size_t count, const uint8_t *buf,
							size_t len, size_t resume_pos) {
	if (count) {
		pthread_mutex_lock(&p->fd_lock);
		for (size_t i = 0; i < count; ++i)
			c64_fd_cancel(p, (unsigned)pending[i].slot);
		pthread_mutex_unlock(&p->fd_lock);
		for (size_t i = 0; i < count; ++i) {
			free(pending[i].file);
			close(pending[i].host_fd);
		}
	}
	/* Close any remaining host FDs in untouched trailing event records. */
	size_t pos = resume_pos;
	while (pos + 24u <= len) {
		uint32_t elen = c64_load_le32(buf + pos);
		uint16_t mlen = c64_load_le16(buf + pos + 6);
		if (elen < 24u || elen > len - pos)
			break;
		int32_t efd = (int32_t)c64_load_le32(buf + pos + 16);
		if (efd >= 0)
			close(efd);
		size_t ipos = pos + mlen;
		while (mlen >= 24u && ipos + 4u <= pos + elen) {
			uint8_t itype = buf[ipos];
			uint16_t ilen = c64_load_le16(buf + ipos + 2);
			if (ilen < 4u || ilen > pos + elen - ipos)
				break;
			if (itype == 4u && ilen >= 8u) {
				int32_t pfd = (int32_t)c64_load_le32(buf + ipos + 4);
				if (pfd >= 0)
					close(pfd);
			}
			ipos += ilen;
		}
		pos += elen;
	}
}

int64_t c64_desktop_fanotify_io(c64_desktop_call *c, int fd, uint64_t nr, const uint64_t a[6]) {
	c64_process *p = c->p;
	if (nr == 67 || nr == 68)
		return -ESPIPE;
	bool input = nr == 64 || nr == 66;
	bool vector = nr == 65 || nr == 66;
	c64_ipc_payload io = {0};
	int64_t ret = c64_desktop_gather(p, &io, a[1], a[2], vector, input, true);
	if (ret)
		return ret;
	if (input) {
		uint8_t *buf = (uint8_t *)io.data;
		for (size_t off = 0; off + 8u <= io.size; off += 8u) {
			int32_t gfd = (int32_t)c64_load_le32(buf + off);
			if (gfd >= 0) {
				int hfd = c64_desktop_fd(c, (uint32_t)gfd);
				if (hfd < 0) {
					free(io.data);
					return -EBADF;
				}
				c64_store_le32(buf + off, (uint32_t)hfd);
			}
		}
		C64_RETRY_INTR(ret, p, write(fd, io.data, io.size));
		free(io.data);
		return ret;
	}
	bool ev_cloexec = c->count > 0 && (c->files[c->count - 1]->flags & C64_O_CLOEXEC) != 0;
	C64_RETRY_INTR(ret, p, read(fd, io.data, io.size));
	if (ret <= 0) {
		free(io.data);
		return ret;
	}
	uint8_t *buf = (uint8_t *)io.data;
	size_t nread = (size_t)ret;
	c64_fan_fd pending[256];
	size_t pcount = 0;
	int64_t err = 0;
	size_t pos = 0;
	while (pos + 24u <= nread) {
		uint32_t elen = c64_load_le32(buf + pos);
		uint16_t mlen = c64_load_le16(buf + pos + 6);
		if (elen < 24u || elen > nread - pos)
			break;
		int32_t efd = (int32_t)c64_load_le32(buf + pos + 16);
		if (efd >= 0) {
			if (pcount >= sizeof(pending) / sizeof(pending[0])) {
				err = -EMFILE;
				break;
			}
			c64_file *f = c64_desktop_make_file(efd);
			if (!f) {
				err = -ENOMEM;
				break;
			}
			pthread_mutex_lock(&p->fd_lock);
			int slot = c64_fd_reserve(p, 0);
			pthread_mutex_unlock(&p->fd_lock);
			if (slot < 0) {
				free(f);
				err = slot;
				break;
			}
			pending[pcount++] = (c64_fan_fd){slot, efd, f, pos + 16u, ev_cloexec};
			c64_store_le32(buf + pos + 16, UINT32_MAX);
		}
		size_t ipos = pos + mlen;
		while (mlen >= 24u && ipos + 4u <= pos + elen) {
			uint8_t itype = buf[ipos];
			uint16_t ilen = c64_load_le16(buf + ipos + 2);
			if (ilen < 4u || ilen > pos + elen - ipos)
				break;
			if (itype == 4u && ilen >= 8u) { /* FAN_EVENT_INFO_TYPE_PIDFD */
				int32_t pfd = (int32_t)c64_load_le32(buf + ipos + 4);
				if (pfd >= 0) {
					if (pcount >= sizeof(pending) / sizeof(pending[0])) {
						err = -EMFILE;
						break;
					}
					c64_file *f = c64_desktop_make_file(pfd);
					if (!f) {
						err = -ENOMEM;
						break;
					}
					pthread_mutex_lock(&p->fd_lock);
					int slot = c64_fd_reserve(p, 0);
					pthread_mutex_unlock(&p->fd_lock);
					if (slot < 0) {
						free(f);
						err = slot;
						break;
					}
					pending[pcount++] = (c64_fan_fd){slot, pfd, f, ipos + 4u, true};
					c64_store_le32(buf + ipos + 4, UINT32_MAX);
				}
			}
			ipos += ilen;
		}
		if (err)
			break;
		pos += elen;
	}
	if (err) {
		fanotify_abort(p, pending, pcount, buf, nread, pos);
		free(io.data);
		return err;
	}
	for (size_t i = 0; i < pcount; ++i)
		c64_store_le32(buf + pending[i].buf_off, (uint32_t)pending[i].slot);
	if (c64_desktop_scatter(p, &io, nread)) {
		fanotify_abort(p, pending, pcount, buf, nread, nread);
		free(io.data);
		return -EFAULT;
	}
	if (pcount) {
		pthread_mutex_lock(&p->fd_lock);
		for (size_t i = 0; i < pcount; ++i)
			c64_fd_commit(p, (unsigned)pending[i].slot, pending[i].file, pending[i].cloexec);
		pthread_mutex_unlock(&p->fd_lock);
	}
	free(io.data);
	return ret;
}
#endif
