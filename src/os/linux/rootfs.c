#define _GNU_SOURCE
#include "core/base/endian.h"
#include "os/linux/personality.h"
#include "runtime/executor/executor.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif

enum { C64_MAX_SYMLINKS = 40 };

int c64_guest_errno(int value) {
	switch (value) {
	case EEXIST: return C64_EEXIST;
	case ENOSPC: return C64_ENOSPC;
	case EROFS: return C64_EROFS;
	case ESPIPE: return C64_ESPIPE;
	case EFBIG: return C64_EFBIG;
	case EINTR: return C64_EINTR;
	case ENOENT:
		return C64_ENOENT;
	case ENOTDIR:
		return C64_ENOTDIR;
	case EISDIR:
		return C64_EISDIR;
	case EACCES:
	case EPERM:
	case EXDEV:
		return C64_EACCES;
	case EINVAL:
		return C64_EINVAL;
	case EAGAIN:
		return C64_EAGAIN;
	case ENOMEM:
		return C64_ENOMEM;
	case ELOOP:
		return C64_ELOOP;
	case EBADF:
		return C64_EBADF;
	case EMFILE:
	case ENFILE:
		return C64_EMFILE;
	case ENAMETOOLONG:
		return C64_ENAMETOOLONG;
	case EOVERFLOW:
		return C64_EOVERFLOW;
	default:
		return C64_EIO;
	}
}

int c64_root_open(const char *path) {
	return open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
}

int c64_guest_path(c64_vm *vm, uint64_t address, char out[C64_PATH_LIMIT]) {
	for (size_t i = 0; i < C64_PATH_LIMIT;) {
		size_t n = C64_PAGE_SIZE - (size_t)(address % C64_PAGE_SIZE);
		if (n > C64_PATH_LIMIT - i)
			n = C64_PATH_LIMIT - i;
		if (c64_exec_read(vm, address, out + i, n, nullptr) != C64_OK)
			return C64_EFAULT;
		if (memchr(out + i, 0, n))
			return 0;
		address += n;
		i += n;
	}
	return C64_ENAMETOOLONG;
}

static int fail(int error) {
	errno = error;
	return -1;
}

static int dir_step_flags(bool use_opath) {
#ifdef O_PATH
	if (use_opath)
		return O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#else
	(void)use_opath;
#endif
	return O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
}

static int dir_probe_flags(void) {
#ifdef O_PATH
	return O_PATH | O_DIRECTORY | O_CLOEXEC;
#else
	return O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#endif
}

typedef struct {
	const char *ptr;
	size_t len;
} path_comp;

static bool comp_eq(path_comp c, const char *lit) {
	size_t n = strlen(lit);
	return c.len == n && memcmp(c.ptr, lit, n) == 0;
}

/* Extract up to 3 leading path components while skipping redundant '/' and '.'
	and ignoring '..' only at root (before any named component). Never folds '..'
	after a named directory component. */
static size_t extract_prefix_comps(const char *path, path_comp out[3]) {
	if (!path || path[0] != '/')
		return 0;
	size_t count = 0;
	const char *p = path;
	while (*p && count < 3) {
		while (*p == '/')
			++p;
		if (!*p)
			break;
		const char *end = p;
		while (*end && *end != '/')
			++end;
		size_t len = (size_t)(end - p);
		if (len == 1 && p[0] == '.') {
			p = end;
			continue;
		}
		if (len == 2 && p[0] == '.' && p[1] == '.' && count == 0) {
			p = end;
			continue;
		}
		out[count++] = (path_comp){p, len};
		p = end;
	}
	return count;
}

bool c64_path_is_guest_overlay(const char *path, bool respect_container_ldso) {
	path_comp c[3];
	size_t n = extract_prefix_comps(path, c);
	if (!n)
		return false;
	if (n >= 3 && comp_eq(c[0], "usr") && comp_eq(c[1], "share") &&
		(comp_eq(c[2], "fonts") || comp_eq(c[2], "fontconfig")))
		return false;
	if (comp_eq(c[0], "lib") || comp_eq(c[0], "lib64"))
		return true;
	if (n >= 2 && comp_eq(c[0], "usr") &&
		(comp_eq(c[1], "lib") || comp_eq(c[1], "share") || comp_eq(c[1], "libexec")))
		return true;
	if (n >= 2 && comp_eq(c[0], "etc")) {
		if (comp_eq(c[1], "ssl"))
			return true;
		if (c[1].len >= 5 && memcmp(c[1].ptr, "ld.so", 5) == 0) {
			if (respect_container_ldso && access("/run/host/container-manager", F_OK) == 0)
				return false;
			return true;
		}
	}
	return false;
}

bool c64_path_is_guest_system(const char *path) {
	if (c64_path_is_guest_overlay(path, false))
		return true;
	path_comp c[3];
	size_t n = extract_prefix_comps(path, c);
	return n >= 1 && (comp_eq(c[0], "system") || comp_eq(c[0], "apex"));
}

/* Single-point symlink read & 40-hop budget enforcement shared by both guest
	and host walkers. Checks budget before incrementing so *links_used stays in
	0..40 on every path. */
static int read_symlink_step(int dirfd, const char *part, int open_err, unsigned *links_used,
							char link[C64_PATH_LIMIT], size_t *out_len) {
	ssize_t rlen = readlinkat(dirfd, part, link, C64_PATH_LIMIT);
	if (rlen < 0) {
		int rl_err = errno;
		return rl_err == EINVAL ? open_err : rl_err;
	}
	if ((size_t)rlen >= C64_PATH_LIMIT)
		return ENAMETOOLONG;
	if (rlen == 0)
		return ENOENT;
	if (*links_used >= C64_MAX_SYMLINKS)
		return ELOOP;
	++(*links_used);
	link[rlen] = '\0';
	*out_len = (size_t)rlen;
	return 0;
}

/* Check directory search permission on dirs[depth] before popping '..' or
	stopping on a trailing directory component. */
static int verify_dir_search(int dirfd, const char *entry) {
	int probe = openat(dirfd, entry, dir_probe_flags());
	if (probe < 0)
		return errno;
	close(probe);
	return 0;
}

/* Resolve link text as guest path components inside `root`. Every open
	disallows following links, and parent traversal uses the pinned directory
	stack. Replacing a directory or link between observations cannot redirect
	an open outside `root`. */
static int walk_in_root(int root, const char *path, int host_flags, unsigned *links_used,
						bool clamp_root_dotdot, bool use_opath_dirs) {
	char pending[C64_PATH_LIMIT], link[C64_PATH_LIMIT];
	int dirs[C64_PATH_LIMIT / 2 + 1];
	dirs[0] = root;
	size_t depth = 0;
	strcpy(pending, path);
	char *part = pending;
	int result = -1;
	int dflags = dir_step_flags(use_opath_dirs);
	for (;;) {
		while (*part == '/')
			++part;
		if (!*part) {
			if (use_opath_dirs) {
				int err = depth ? verify_dir_search(dirs[depth], ".") : 0;
				errno = err ? err : EISDIR;
			} else {
				result = fcntl(dirs[depth], F_DUPFD_CLOEXEC, 0);
			}
			break;
		}
		char *end = part + strcspn(part, "/");
		bool directory = *end == '/';
		char *rest = end + (size_t)directory;
		*end = 0;
		if (strcmp(part, ".") == 0) {
			part = rest;
			continue;
		}
		if (strcmp(part, "..") == 0) {
			if (!depth) {
				if (!clamp_root_dotdot) {
					errno = EACCES;
					break;
				}
				part = rest;
				continue;
			}
			int serr = verify_dir_search(dirs[depth], "..");
			if (serr) {
				errno = serr;
				break;
			}
			close(dirs[depth--]);
			part = rest;
			continue;
		}
		int step = directory ? dflags : (host_flags | O_NOFOLLOW);
		int fd = openat(dirs[depth], part, step);
		if (fd >= 0) {
			if (!directory) {
				result = fd;
				break;
			}
			if (depth + 1 == sizeof(dirs) / sizeof(dirs[0])) {
				close(fd);
				errno = ENAMETOOLONG;
				break;
			}
			dirs[++depth] = fd;
			part = rest;
			continue;
		}
		int error = errno;
		if ((!directory && (host_flags & O_NOFOLLOW)) || (error != ELOOP && error != ENOTDIR))
			break;
		size_t n = 0;
		int rerr = read_symlink_step(dirs[depth], part, error, links_used, link, &n);
		if (rerr) {
			errno = rerr;
			break;
		}
		size_t left = strlen(rest) + 1;
		if (n + (size_t)directory + left > sizeof(pending)) {
			errno = ENAMETOOLONG;
			break;
		}
		if (link[0] == '/')
			while (depth)
				close(dirs[depth--]);
		memmove(pending + n + (size_t)directory, rest, left);
		memcpy(pending, link, n);
		if (directory)
			pending[n] = '/';
		part = pending;
	}
	int error = errno;
	while (depth)
		close(dirs[depth--]);
	errno = error;
	return result;
}

static bool has_literal_dotdot(const char *path) {
	for (const char *s = path; *s;) {
		s += strspn(s, "/");
		size_t n = strcspn(s, "/");
		if (n == 2 && s[0] == '.' && s[1] == '.')
			return true;
		s += n;
	}
	return false;
}

int c64_root_file(int root, const char *path, unsigned guest_flags) {
	if (root < 0 || !path || !*path)
		return fail(ENOENT);
	if (strnlen(path, C64_PATH_LIMIT) == C64_PATH_LIMIT)
		return fail(ENAMETOOLONG);
	if (has_literal_dotdot(path))
		return fail(EACCES);
	int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
	if (guest_flags & C64_O_DIRECTORY)
		flags |= O_DIRECTORY;
	if (guest_flags & C64_O_NOFOLLOW)
		flags |= O_NOFOLLOW;
#ifdef O_PATH
	if (guest_flags & C64_STAT_LINK)
		flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
#endif
	int fd;
	unsigned links = 0;
#if defined(__linux__) && defined(SYS_openat2)
	struct open_how how = {.flags = (unsigned)flags,
							.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS};
	fd = (int)syscall(SYS_openat2, root, path, &how, sizeof(how));
	if (fd < 0 && (errno == ENOSYS || errno == EINVAL || errno == ELOOP))
		fd = walk_in_root(root, path, flags, &links, false, false);
#else
	fd = walk_in_root(root, path, flags, &links, false, false);
#endif
	if (fd >= 0) {
		struct stat st;
		int rc = fstat(fd, &st);
		if (rc < 0 || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) &&
						!((guest_flags & C64_STAT_LINK) && S_ISLNK(st.st_mode)))) {
			int error = rc < 0 ? errno : EACCES;
			close(fd);
			return fail(error);
		}
	}
	return fd;
}

/* Append `suffix` to canonical `base` (len `base_len` >= 1, starting with '/')
	into `dst` without inserting a duplicate '/' when `base` is "/". */
static bool join_abs_path(const char *base, size_t base_len, const char *suffix, size_t suffix_len,
						char dst[C64_PATH_LIMIT], size_t *out_len) {
	size_t sep = (base_len > 1u && suffix_len > 0u) ? 1u : 0u;
	if (base_len + sep + suffix_len >= C64_PATH_LIMIT)
		return false;
	memcpy(dst, base, base_len);
	if (sep)
		dst[base_len] = '/';
	if (suffix_len)
		memcpy(dst + base_len + sep, suffix, suffix_len);
	size_t total = base_len + sep + suffix_len;
	dst[total] = '\0';
	if (out_len)
		*out_len = total;
	return true;
}

void c64_host_walk_abs(int host_root_fd, const char *path, int host_leaf_flags,
						c64_path_predicate prefer_guest, bool follow_last,
						c64_host_walk_result *out) {
	if (!out)
		return;
	*out = (c64_host_walk_result){.kind = C64_HOST_WALK_ERROR, .fd = -1, .err = EINVAL};
	if (host_root_fd < 0)
		return;
	if (!path || path[0] != '/') {
		out->err = ENOENT;
		return;
	}
	if (strnlen(path, C64_PATH_LIMIT) == C64_PATH_LIMIT) {
		out->err = ENAMETOOLONG;
		return;
	}
	char pending[C64_PATH_LIMIT], link[C64_PATH_LIMIT], cur_path[C64_PATH_LIMIT];
	int dirs[C64_PATH_LIMIT / 2 + 1];
	size_t cur_lens[C64_PATH_LIMIT / 2 + 1];
	dirs[0] = host_root_fd;
	cur_path[0] = '/';
	cur_path[1] = '\0';
	cur_lens[0] = 1u;
	size_t depth = 0;
	unsigned links = 0;
	strcpy(pending, path);
	char *part = pending;
	int dflags = dir_step_flags(true);

	for (;;) {
		while (*part == '/')
			++part;
		if (!*part) {
			int serr = depth ? verify_dir_search(dirs[depth], ".") : 0;
			out->err = serr ? serr : EISDIR;
			out->links_used = links;
			break;
		}
		char *end = part + strcspn(part, "/");
		bool has_slash = *end == '/';
		char *rest = end + (size_t)has_slash;
		size_t part_len = (size_t)(end - part);
		bool is_last = !has_slash && *rest == '\0';
		*end = '\0';

		if (part_len == 1 && part[0] == '.') {
			if (is_last) {
				int serr = depth ? verify_dir_search(dirs[depth], ".") : 0;
				out->err = serr ? serr : EISDIR;
				out->links_used = links;
				break;
			}
			part = rest;
			continue;
		}
		if (part_len == 2 && part[0] == '.' && part[1] == '.') {
			if (depth > 0) {
				int serr = verify_dir_search(dirs[depth], "..");
				if (serr) {
					out->err = serr;
					out->links_used = links;
					break;
				}
				close(dirs[depth--]);
				cur_path[cur_lens[depth]] = '\0';
			}
			const char *rem = rest;
			while (*rem == '/')
				++rem;
			if (*rem && prefer_guest) {
				char cand[C64_PATH_LIMIT];
				if (!join_abs_path(cur_path, cur_lens[depth], rem, strlen(rem), cand, nullptr)) {
					out->err = ENAMETOOLONG;
					out->links_used = links;
					break;
				}
				if (prefer_guest(cand)) {
					out->kind = C64_HOST_WALK_GUEST_REDIRECT;
					out->fd = -1;
					out->err = 0;
					out->links_used = links;
					strcpy(out->resolved_path, cand);
					break;
				}
			}
			if (is_last) {
				out->err = EISDIR;
				out->links_used = links;
				break;
			}
			part = rest;
			continue;
		}

		int step = is_last ? (host_leaf_flags | O_NOFOLLOW) : dflags;
		int fd = openat(dirs[depth], part, step);
		if (fd >= 0) {
			if (is_last) {
				if (!join_abs_path(cur_path, cur_lens[depth], part, part_len, out->resolved_path,
									nullptr)) {
					close(fd);
					out->err = ENAMETOOLONG;
					out->links_used = links;
					break;
				}
				out->kind = C64_HOST_WALK_HOST_FD;
				out->fd = fd;
				out->err = 0;
				out->links_used = links;
				break;
			}
			size_t new_len = 0;
			if (depth + 1 == sizeof(dirs) / sizeof(dirs[0]) ||
				!join_abs_path(cur_path, cur_lens[depth], part, part_len, cur_path, &new_len)) {
				close(fd);
				out->err = ENAMETOOLONG;
				out->links_used = links;
				break;
			}
			dirs[++depth] = fd;
			cur_lens[depth] = new_len;
			part = rest;
			continue;
		}

		int open_err = errno;
		if ((is_last && !follow_last) || (open_err != ELOOP && open_err != ENOTDIR)) {
			out->err = open_err;
			out->links_used = links;
			break;
		}
		size_t n = 0;
		int rerr = read_symlink_step(dirs[depth], part, open_err, &links, link, &n);
		if (rerr) {
			out->err = rerr;
			out->links_used = links;
			break;
		}
		size_t left = strlen(rest) + 1;
		if (n + (size_t)has_slash + left > sizeof(pending)) {
			out->err = ENAMETOOLONG;
			out->links_used = links;
			break;
		}
		memmove(pending + n + (size_t)has_slash, rest, left);
		memcpy(pending, link, n);
		if (has_slash)
			pending[n] = '/';
		if (link[0] == '/') {
			if (prefer_guest && prefer_guest(pending)) {
				out->kind = C64_HOST_WALK_GUEST_REDIRECT;
				out->fd = -1;
				out->err = 0;
				out->links_used = links;
				strcpy(out->resolved_path, pending);
				break;
			}
			while (depth)
				close(dirs[depth--]);
			cur_path[0] = '/';
			cur_path[1] = '\0';
			cur_lens[0] = 1u;
		}
		part = pending;
	}

	while (depth)
		close(dirs[depth--]);
}

static int open_host_root(void) {
	int flags = dir_probe_flags();
	int fd = open("/proc/self/root", flags);
	if (fd >= 0)
		return fd;
	return open("/", flags);
}

void c64_host_probe_interp(const char *path, c64_host_walk_result *out) {
	if (!out)
		return;
	*out = (c64_host_walk_result){.kind = C64_HOST_WALK_ERROR, .fd = -1, .err = EINVAL};
	int host_root = open_host_root();
	if (host_root < 0) {
		out->err = errno;
		return;
	}
	int leaf_flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
	c64_host_walk_abs(host_root, path, leaf_flags, c64_path_is_guest_system, true, out);
	close(host_root);
	if (out->fd >= 0) {
		close(out->fd);
		out->fd = -1;
	}
}

static int validate_interp_fd(int fd, bool verify_aarch64_dyn) {
	struct stat st;
	if (fstat(fd, &st) < 0) {
		int err = errno;
		close(fd);
		return fail(err);
	}
	if (S_ISDIR(st.st_mode)) {
		close(fd);
		return fail(EISDIR);
	}
	if (!S_ISREG(st.st_mode)) {
		close(fd);
		return fail(EACCES);
	}
	if (verify_aarch64_dyn) {
		uint8_t hdr[20];
		size_t done = 0;
		while (done < sizeof(hdr)) {
			ssize_t r = pread(fd, hdr + done, sizeof(hdr) - done, (off_t)done);
			if (r < 0) {
				if (errno == EINTR)
					continue;
				int err = errno;
				close(fd);
				return fail(err);
			}
			if (r == 0)
				break;
			done += (size_t)r;
		}
		if (done != sizeof(hdr) || memcmp(hdr, "\177ELF", 4) != 0 || hdr[4] != 2u ||
			hdr[5] != 1u || c64_load_le16(hdr + 16) != 3u || c64_load_le16(hdr + 18) != 183u) {
			close(fd);
			return fail(ENOEXEC);
		}
	}
	return fd;
}

static int open_in_root_interp(int root, const char *path, int host_flags, unsigned *links_used,
								bool allow_dotdot, bool verify_aarch64_dyn) {
	if (!allow_dotdot && has_literal_dotdot(path))
		return fail(EACCES);
	int fd = -1;
#if defined(__linux__) && defined(SYS_openat2)
	if (*links_used == 0) {
		struct open_how how = {.flags = (unsigned)host_flags,
								.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS};
		fd = (int)syscall(SYS_openat2, root, path, &how, sizeof(how));
		if (fd < 0 && (errno == ENOSYS || errno == EINVAL || errno == ELOOP))
			fd = walk_in_root(root, path, host_flags, links_used, allow_dotdot, true);
	} else {
		fd = walk_in_root(root, path, host_flags, links_used, allow_dotdot, true);
	}
#else
	fd = walk_in_root(root, path, host_flags, links_used, allow_dotdot, true);
#endif
	if (fd < 0)
		return -1;
	return validate_interp_fd(fd, verify_aarch64_dyn);
}

int c64_root_open_interp(int root, const char *interp_path, bool allow_host,
						bool verify_aarch64_dyn, c64_interp_open_result *out) {
	if (!out)
		return fail(EINVAL);
	*out = (c64_interp_open_result){.fd = -1};
	if (!interp_path || interp_path[0] == '\0')
		return fail(ENOENT);
	if (strnlen(interp_path, C64_PATH_LIMIT) == C64_PATH_LIMIT)
		return fail(ENAMETOOLONG);

	char rel_abs[C64_PATH_LIMIT];
	if (interp_path[0] != '/') {
		/* Relative PT_INTERP (used by appimage-builder bundles after chdir(APPDIR))
			is resolved against the host cwd only in desktop mode; sandbox mode
			remains strictly confined to rootfs-absolute interpreters. */
		if (!allow_host)
			return fail(ENOENT);
		char cwd[C64_PATH_LIMIT];
		if (!getcwd(cwd, sizeof(cwd)))
			return -1;
		size_t clen = strlen(cwd), ilen = strlen(interp_path);
		bool need_sep = clen > 0 && cwd[clen - 1] != '/';
		if (clen + (need_sep ? 1u : 0u) + ilen >= sizeof(rel_abs))
			return fail(ENAMETOOLONG);
		memcpy(rel_abs, cwd, clen);
		size_t pos = clen;
		if (need_sep)
			rel_abs[pos++] = '/';
		memcpy(rel_abs + pos, interp_path, ilen + 1u);
		interp_path = rel_abs;
	}

	int host_flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
	int root_err = ENOENT;
	if (root >= 0) {
		unsigned links = 0;
		int fd = open_in_root_interp(root, interp_path, host_flags, &links, allow_host,
									verify_aarch64_dyn);
		if (fd >= 0) {
			out->fd = fd;
			out->from_host = false;
			out->guest_redirected = false;
			out->links_used = links;
			strcpy(out->resolved_path, interp_path);
			return 0;
		}
		root_err = errno;
		if (root_err != ENOENT && root_err != ENOTDIR)
			return fail(root_err);
	}
	if (!allow_host || c64_path_is_guest_system(interp_path))
		return fail(root_err);

	int host_root = open_host_root();
	if (host_root < 0)
		return -1;
	c64_host_walk_result wres;
	c64_host_walk_abs(host_root, interp_path, host_flags, c64_path_is_guest_system, true, &wres);
	close(host_root);

	if (wres.kind == C64_HOST_WALK_GUEST_REDIRECT) {
		if (root < 0)
			return fail(ENOENT);
		unsigned budget = wres.links_used;
		int fd = open_in_root_interp(root, wres.resolved_path, host_flags, &budget, true,
									verify_aarch64_dyn);
		if (fd < 0)
			return -1;
		out->fd = fd;
		out->from_host = false;
		out->guest_redirected = true;
		out->links_used = budget;
		strcpy(out->resolved_path, wres.resolved_path);
		return 0;
	}
	if (wres.kind == C64_HOST_WALK_HOST_FD) {
		int fd = validate_interp_fd(wres.fd, verify_aarch64_dyn);
		if (fd < 0)
			return -1;
		out->fd = fd;
		out->from_host = true;
		out->guest_redirected = false;
		out->links_used = wres.links_used;
		strcpy(out->resolved_path, wres.resolved_path);
		return 0;
	}
	return fail(wres.err ? wres.err : ENOENT);
}

bool c64_root_has_aarch64_dyn(int root, const char *guest_path, bool allow_dotdot) {
	if (root < 0 || !guest_path || guest_path[0] != '/') {
		errno = ENOENT;
		return false;
	}
	if (strnlen(guest_path, C64_PATH_LIMIT) == C64_PATH_LIMIT) {
		errno = ENAMETOOLONG;
		return false;
	}
	unsigned links = 0;
	int host_flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
	int fd = open_in_root_interp(root, guest_path, host_flags, &links, allow_dotdot, true);
	if (fd < 0)
		return false;
	close(fd);
	return true;
}
