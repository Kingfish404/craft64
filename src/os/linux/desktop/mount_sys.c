#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#ifdef __linux__
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

int64_t c64_desktop_mount_sys(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	switch (nr) {
	case 39: {
		char target[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], target);
		if (err)
			return -err;
		err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, target);
		return err ? err : c64_host_result(umount2(target, (int)a[1]));
	}
	case 40: {
		char src[C64_PATH_LIMIT], dst[C64_PATH_LIMIT], fstype[C64_PATH_LIMIT], data[C64_PATH_LIMIT];
		const char *sp = nullptr, *fp = nullptr, *dp = nullptr;
		if (a[0]) {
			int err = c64_guest_path(p->vm, a[0], src);
			if (err)
				return -err;
			err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, src);
			if (err)
				return err;
			sp = src;
		}
		int err = c64_guest_path(p->vm, a[1], dst);
		if (err)
			return -err;
		err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, dst);
		if (err)
			return err;
		if (a[2]) {
			err = c64_guest_path(p->vm, a[2], fstype);
			if (err)
				return -err;
			fp = fstype;
		}
		if (a[4]) {
			err = c64_guest_path(p->vm, a[4], data);
			if (err)
				return -err;
			dp = data;
		}
		return c64_host_result(mount(sp, dst, fp, (unsigned long)a[3], dp));
	}
	case 41: {
		char new_root[C64_PATH_LIMIT], put_old[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], new_root);
		if (err)
			return -err;
		err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, new_root);
		if (err)
			return err;
		err = c64_guest_path(p->vm, a[1], put_old);
		if (err)
			return -err;
		err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, put_old);
		return err ? err : c64_host_result(syscall(SYS_pivot_root, new_root, put_old));
	}
	case 51: {
		char dir[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], dir);
		if (err)
			return -err;
		err = c64_desktop_proc_fd_path(c, C64_AT_FDCWD, dir);
		return err ? err : c64_host_result(chroot(dir));
	}
	case 428: { /* open_tree(dfd, filename, flags) */
#ifdef SYS_open_tree
		char path[C64_PATH_LIMIT];
		int err = c64_desktop_path(c, a[0], a[1], (a[2] & (unsigned)AT_SYMLINK_NOFOLLOW) == 0, path);
		if (err)
			return err;
		int dir = c64_desktop_dir(c, a[0], path);
		unsigned flags = (unsigned)a[2];
		int host_fd = (int)syscall(SYS_open_tree, dir, path, flags | (unsigned)O_CLOEXEC);
		return c64_desktop_install(p, host_fd, (flags & (unsigned)O_CLOEXEC) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 429: { /* move_mount(from_dfd, from_pathname, to_dfd, to_pathname, flags) */
#ifdef SYS_move_mount
		char fpath[C64_PATH_LIMIT], tpath[C64_PATH_LIMIT];
		unsigned flags = (unsigned)a[4];
		int err = c64_desktop_path(c, a[0], a[1], (flags & 0x01u) != 0, fpath);
		if (err)
			return err;
		err = c64_desktop_path(c, a[2], a[3], (flags & 0x10u) != 0, tpath);
		if (err)
			return err;
		int fdir = c64_desktop_dir(c, a[0], fpath);
		int tdir = c64_desktop_dir(c, a[2], tpath);
		return c64_host_result(syscall(SYS_move_mount, fdir, fpath, tdir, tpath, flags));
#else
		return -ENOSYS;
#endif
	}
	case 430: { /* fsopen(fs_name, flags) */
#ifdef SYS_fsopen
		char fs_name[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], fs_name);
		if (err)
			return -err;
		unsigned flags = (unsigned)a[1];
		int host_fd = (int)syscall(SYS_fsopen, fs_name, flags | 1u /* FSOPEN_CLOEXEC */);
		return c64_desktop_install(p, host_fd, (flags & 1u) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 431: { /* fsconfig(fd, cmd, key, value, aux) */
#ifdef SYS_fsconfig
		int ffd = c64_desktop_fd(c, a[0]);
		if (ffd < 0)
			return -EBADF;
		unsigned cmd = (unsigned)a[1];
		char key[C64_PATH_LIMIT];
		if (a[2]) {
			int err = c64_guest_path(p->vm, a[2], key);
			if (err)
				return -err;
		}
		const char *karg = a[2] ? key : nullptr;
		switch (cmd) {
		case 0: /* FSCONFIG_SET_FLAG */
		case 6: /* FSCONFIG_CMD_CREATE */
		case 7: /* FSCONFIG_CMD_RECONFIGURE */
		case 8: /* FSCONFIG_CMD_CREATE_EXCL */
			return c64_host_result(syscall(SYS_fsconfig, ffd, cmd, karg, nullptr, (int)a[4]));
		case 1: { /* FSCONFIG_SET_STRING */
			char val[C64_PATH_LIMIT];
			int err = c64_guest_path(p->vm, a[3], val);
			if (err)
				return -err;
			return c64_host_result(syscall(SYS_fsconfig, ffd, cmd, karg, val, (int)a[4]));
		}
		case 2: { /* FSCONFIG_SET_BINARY */
			int aux = (int)a[4];
			if (aux < 0 || aux > 1024 * 1024)
				return -EINVAL;
			void *val = aux ? malloc((size_t)aux) : nullptr;
			if (aux && !val)
				return -ENOMEM;
			if (aux && !c64_desktop_read(p, a[3], val, (size_t)aux)) {
				free(val);
				return -EFAULT;
			}
			int64_t rc = c64_host_result(syscall(SYS_fsconfig, ffd, cmd, karg, val, aux));
			free(val);
			return rc;
		}
		case 3: /* FSCONFIG_SET_PATH */
		case 4: { /* FSCONFIG_SET_PATH_EMPTY */
			char val[C64_PATH_LIMIT];
			int err = c64_desktop_path(c, a[4], a[3], true, val);
			if (err)
				return err;
			int dir = c64_desktop_dir(c, a[4], val);
			return c64_host_result(syscall(SYS_fsconfig, ffd, cmd, karg, val, dir));
		}
		case 5: { /* FSCONFIG_SET_FD */
			int vfd = c64_desktop_fd(c, a[4]);
			if (vfd < 0)
				return -EBADF;
			return c64_host_result(syscall(SYS_fsconfig, ffd, cmd, karg, nullptr, vfd));
		}
		default:
			return -EINVAL;
		}
#else
		return -ENOSYS;
#endif
	}
	case 432: { /* fsmount(fs_fd, flags, attr_flags) */
#ifdef SYS_fsmount
		int ffd = c64_desktop_fd(c, a[0]);
		if (ffd < 0)
			return -EBADF;
		unsigned flags = (unsigned)a[1];
		int host_fd =
			(int)syscall(SYS_fsmount, ffd, flags | 1u /* FSMOUNT_CLOEXEC */, (unsigned)a[2]);
		return c64_desktop_install(p, host_fd, (flags & 1u) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 433: { /* fspick(dfd, path, flags) */
#ifdef SYS_fspick
		char path[C64_PATH_LIMIT];
		unsigned flags = (unsigned)a[2];
		int err = c64_desktop_path(c, a[0], a[1], (flags & 0x02u) == 0, path);
		if (err)
			return err;
		int dir = c64_desktop_dir(c, a[0], path);
		int host_fd = (int)syscall(SYS_fspick, dir, path, flags | 1u /* FSPICK_CLOEXEC */);
		return c64_desktop_install(p, host_fd, (flags & 1u) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 442: { /* mount_setattr(dfd, path, flags, uattr, usize) */
#ifdef SYS_mount_setattr
		char path[C64_PATH_LIMIT];
		int err = c64_desktop_path(c, a[0], a[1], (a[2] & (unsigned)AT_SYMLINK_NOFOLLOW) == 0, path);
		if (err)
			return err;
		int dir = c64_desktop_dir(c, a[0], path);
		size_t sz = (size_t)a[4];
		if (sz < 32 || sz > 256)
			return -EINVAL;
		alignas(8) uint8_t attr[256] = {0};
		if (!c64_desktop_read(p, a[3], attr, sz))
			return -EFAULT;
		uint64_t attr_set = 0;
		memcpy(&attr_set, attr, sizeof(attr_set));
		if (attr_set & 0x00100000ull /* MOUNT_ATTR_IDMAP */) {
			uint64_t gfd = 0;
			memcpy(&gfd, attr + 24, sizeof(gfd));
			int hfd = c64_desktop_fd(c, gfd);
			if (hfd < 0)
				return -EBADF;
			uint64_t hfd64 = (uint64_t)(unsigned)hfd;
			memcpy(attr + 24, &hfd64, sizeof(hfd64));
		}
		return c64_host_result(syscall(SYS_mount_setattr, dir, path, (unsigned)a[2], attr, sz));
#else
		return -ENOSYS;
#endif
	}
	case 457: { /* statmount(req, buf, bufsize, flags) */
#ifdef SYS_statmount
		uint32_t req_sz = 0;
		if (!c64_desktop_read(p, a[0], &req_sz, sizeof(req_sz)))
			return -EFAULT;
		if (req_sz < 24 || req_sz > 256)
			return -EINVAL;
		alignas(8) uint8_t req[256] = {0};
		if (!c64_desktop_read(p, a[0], req, req_sz))
			return -EFAULT;
		size_t bsz = (size_t)a[2];
		if (bsz > C64_IO_LIMIT)
			return -EINVAL;
		void *buf = bsz ? malloc(bsz) : nullptr;
		if (bsz && !buf)
			return -ENOMEM;
		int64_t rc = c64_host_result(syscall(SYS_statmount, req, buf, bsz, (unsigned)a[3]));
		if (rc == 0 && bsz && c64_copyout(p, a[1], buf, bsz))
			rc = -EFAULT;
		free(buf);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	case 458: { /* listmount(req, mnt_ids, nr_mnt_ids, flags) */
#ifdef SYS_listmount
		uint32_t req_sz = 0;
		if (!c64_desktop_read(p, a[0], &req_sz, sizeof(req_sz)))
			return -EFAULT;
		if (req_sz < 24 || req_sz > 256)
			return -EINVAL;
		alignas(8) uint8_t req[256] = {0};
		if (!c64_desktop_read(p, a[0], req, req_sz))
			return -EFAULT;
		size_t nr_ids = (size_t)a[2];
		if (nr_ids > 1024u * 1024u)
			return -EINVAL;
		uint64_t *ids = nr_ids ? malloc(nr_ids * sizeof(uint64_t)) : nullptr;
		if (nr_ids && !ids)
			return -ENOMEM;
		int64_t rc = c64_host_result(syscall(SYS_listmount, req, ids, nr_ids, (unsigned)a[3]));
		if (rc > 0 && c64_copyout(p, a[1], ids, (size_t)rc * sizeof(uint64_t)))
			rc = -EFAULT;
		free(ids);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	default:
		*handled = false;
		return 0;
	}
}
#endif
