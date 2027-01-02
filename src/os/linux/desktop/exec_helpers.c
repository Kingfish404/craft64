#define _GNU_SOURCE
#include "os/linux/desktop/exec_internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include "core/base/endian.h"
#include "core/base/format.h"
#include "core/base/monotonic.h"
#include <inttypes.h>
#include "os/format/elf/elf.h"
#include "runtime/jit/jit.h"
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

void c64_exec_free_strings(c64_exec_strings *s) {
	for (size_t i = 0; i < s->count; ++i)
		free(s->v[i]);
	free(s->v);
}

int c64_exec_read_strings(c64_process *p, uint64_t address, c64_exec_strings *out) {
	size_t cap = 16, bytes = 0;
	out->v = calloc(cap, sizeof(*out->v));
	if (!out->v)
		return -ENOMEM;
	for (; address; address += 8) {
		uint64_t ptr;
		if (!c64_desktop_read(p, address, &ptr, sizeof(ptr)))
			return -EFAULT;
		if (!ptr)
			break;
		if (out->count + 1 == cap) {
			cap *= 2;
			char **v = realloc(out->v, cap * sizeof(*v));
			if (!v)
				return -ENOMEM;
			out->v = v;
		}
		size_t n = 0;
		char *str = nullptr;
		do {
			size_t chunk = C64_PAGE_SIZE - ptr % C64_PAGE_SIZE;
			if (n >= 131072 || bytes >= 2097152) {
				free(str);
				return -E2BIG;
			}
			if (chunk > 131072 - n)
				chunk = 131072 - n;
			char *buf = realloc(str, n + chunk);
			if (!buf) {
				free(str);
				return -ENOMEM;
			}
			str = buf;
			if (!c64_desktop_read(p, ptr, str + n, chunk)) {
				free(str);
				return -EFAULT;
			}
			if (memchr(str + n, 0, chunk))
				break;
			ptr += chunk;
			n += chunk;
		} while (true);
		bytes += strlen(str) + 1;
		out->v[out->count++] = str;
	}
	out->v[out->count] = nullptr;
	return 0;
}

/* Stage original targets outside the set of destination descriptors. Cycles are
	read from these copies. A failed exec restores every modified descriptor. */
static int remap_exec(c64_fd_slot *slots, const char *program, char *const argv[], char *const env[],
						int image_fd, char *image_number, int launcher_fd,
						bool is_craft64_launcher) {
	struct {
		int saved, flags, source;
		bool changed;
	} *map = calloc(C64_FD_LIMIT, sizeof(*map));
	if (!map)
		return -ENOMEM;
	int ret = 0;
	DIR *fddir = opendir("/proc/self/fd");
	for (int i = 0; i < C64_FD_LIMIT; ++i) {
		c64_fd_slot slot = slots[i];
		int src = slot.file && !slot.cloexec ? slot.file->host : -1;
		if (slot.file && !slot.cloexec && src < 0)
			src = slot.file->kind == C64_OUTPUT ? 1 : slot.file->kind == C64_ERROR ? 2 : -1;
		map[i].source = src;
		map[i].flags = fddir ? -1 : fcntl(i, F_GETFD);
		map[i].changed = false;
		map[i].saved = -1;
	}
	if (fddir) {
		int dfd = dirfd(fddir);
		struct dirent *de;
		while ((de = readdir(fddir))) {
			if (de->d_name[0] < '0' || de->d_name[0] > '9')
				continue;
			char *end = nullptr;
			long v = strtol(de->d_name, &end, 10);
			if (!end || *end || v < 0 || v >= C64_FD_LIMIT || v == dfd)
				continue;
			map[v].flags = fcntl((int)v, F_GETFD);
		}
		closedir(fddir);
	}
	int extra = -1;
	if (image_fd >= 0) {
		for (int i = 3; i < C64_FD_LIMIT; ++i)
			if (map[i].source < 0) {
				extra = i;
				break;
			}
		if (extra < 0)
			ret = -EMFILE;
		else {
			map[extra].source = image_fd;
			if (image_number) {
				if (is_craft64_launcher)
					snprintf(image_number, 32, "%d", extra);
				else
					snprintf(image_number, 32, "/proc/self/fd/%d", extra);
			}
		}
	}
	for (int i = 0; !ret && i < C64_FD_LIMIT; ++i) {
		if (map[i].source >= 0 && map[i].source != i && map[i].flags >= 0) {
			int minimum = 3;
			for (;;) {
				int copy = fcntl(i, F_DUPFD_CLOEXEC, minimum);
				if (copy < 0 || copy >= C64_FD_LIMIT || map[copy].source < 0) {
					map[i].saved = copy;
					break;
				}
				close(copy);
				minimum = copy + 1;
			}
			if (map[i].saved < 0) {
				ret = -errno;
				break;
			}
		}
	}
	for (int i = 0; !ret && i < C64_FD_LIMIT; ++i) {
		int src = map[i].source;
		if (src < 0 && map[i].flags < 0)
			continue;
		if (src < 0 || src == i) {
			int flags = src < 0 ? FD_CLOEXEC : 0;
			if (flags == map[i].flags)
				continue;
			if (fcntl(i, F_SETFD, flags) < 0)
				ret = -errno;
		} else {
			if (src < C64_FD_LIMIT && map[src].saved >= 0)
				src = map[src].saved;
			if (dup2(src, i) < 0)
				ret = -errno;
		}
		map[i].changed = ret == 0;
	}
	if (!ret) {
		if (program) {
			execve(program, argv, env);
			if (launcher_fd >= 0 &&
				(errno == ENOENT || errno == EACCES || errno == ENOTDIR))
				(void)syscall(SYS_execveat, launcher_fd, "", argv, env, AT_EMPTY_PATH);
#if defined(__riscv) && __riscv_xlen == 64
			if (launcher_fd >= 0 &&
				(errno == ENOENT || errno == EACCES || errno == ENOTDIR)) {
				const char *ldso = nullptr;
				if (access("/run/host/lib/ld-linux-riscv64-lp64d.so.1", X_OK) == 0)
					ldso = "/run/host/lib/ld-linux-riscv64-lp64d.so.1";
				else if (access("/run/host/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1", X_OK) == 0)
					ldso = "/run/host/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1";
				if (ldso) {
					size_t argc = 0;
					while (argv[argc])
						++argc;
					char **lv = calloc(argc + 9, sizeof(*lv));
					if (lv) {
						char fd_prog[64];
						const char *target_prog = program;
						bool uncloexec = false;
						if (access(program, R_OK) != 0) {
							if (fcntl(launcher_fd, F_SETFD, 0) == 0) {
								uncloexec = true;
								snprintf(fd_prog, sizeof(fd_prog), "/proc/self/fd/%d", launcher_fd);
								target_prog = fd_prog;
							}
						}
						size_t k = 0;
						lv[k++] = (char *)ldso;
						lv[k++] = "--library-path";
						lv[k++] = "/run/host/usr/lib/riscv64-linux-gnu:/run/host/lib/riscv64-linux-gnu";
						if (argc) {
							lv[k++] = "--argv0";
							lv[k++] = argv[0];
						}
						lv[k++] = (char *)target_prog;
						if (is_craft64_launcher) {
							lv[k++] = "--craft64-internal-launcher";
							lv[k++] = (char *)program;
						}
						for (size_t j = 1; j < argc; ++j)
							lv[k++] = argv[j];
						execve(ldso, lv, env);
						if (uncloexec)
							(void)fcntl(launcher_fd, F_SETFD, FD_CLOEXEC);
						free(lv);
					}
				}
			}
#endif
		} else if (is_craft64_launcher && launcher_fd >= 0) {
			(void)syscall(SYS_execveat, launcher_fd, "", argv, env, AT_EMPTY_PATH);
		} else if (extra >= 0 && fcntl(extra, F_SETFD, FD_CLOEXEC) == 0) {
			(void)syscall(SYS_execveat, extra, "", argv, env, AT_EMPTY_PATH);
		} else {
			errno = ENOENT;
		}
		ret = -errno;
	}
	for (unsigned i = 0; i < C64_FD_LIMIT; ++i) {
		if (map[i].changed) {
			if (map[i].flags < 0)
				close((int)i);
			else {
				if (map[i].saved >= 0)
					(void)dup2(map[i].saved, (int)i);
				(void)fcntl((int)i, F_SETFD, map[i].flags);
			}
		}
		if (map[i].saved >= 0)
			close(map[i].saved);
	}
	free(map);
	return ret;
}

typedef struct {
	c64_process *p;
	const char *program;
	char *const *argv, *const *env;
	c64_fd_slot *slots;
	int image_fd, launcher_fd, result;
	char *image_number;
	bool is_craft64_launcher;
} exec_request;

static void *exec_thread(void *opaque) {
	exec_request *r = opaque;
	/* Other threads may be entering host syscalls using retained descriptors.
		Remap an independent kernel descriptor table. If exec fails, the host
		drops that table when this helper returns. */
	pthread_mutex_lock(&r->p->fd_lock);
	int err = (int)syscall(SYS_close_range, 0u, UINT_MAX, CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC);
	if (err < 0)
		r->result = -errno;
	else
		r->result = remap_exec(r->slots, r->program, r->argv, r->env, r->image_fd, r->image_number,
								r->launcher_fd, r->is_craft64_launcher);
	pthread_mutex_unlock(&r->p->fd_lock);
	return nullptr;
}

int c64_exec_run_host(c64_process *p, const char *program, char *const argv[], char *const env[], int image_fd,
					char *image_number, int launcher_fd, bool is_craft64_launcher) {
	pthread_mutex_lock(&p->thread_lock);
	bool multiple = __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1;
	pthread_mutex_unlock(&p->thread_lock);
	if (multiple) {
		exec_request r = {p, program, argv, env, c64_fd_slots(p), image_fd, launcher_fd, 0,
							image_number, is_craft64_launcher};
		pthread_t helper;
		int err = pthread_create(&helper, nullptr, exec_thread, &r);
		if (err)
			return -err;
		pthread_join(helper, nullptr);
		return r.result;
	}
	pthread_mutex_lock(&p->fd_lock);
	int result = remap_exec(c64_fd_slots(p), program, argv, env, image_fd, image_number, launcher_fd,
							is_craft64_launcher);
	pthread_mutex_unlock(&p->fd_lock);
	return result;
}

bool c64_exec_is_arm64_elf_fd(int fd) {
	return c64_classify_elf_fd(fd) == C64_ELF_AARCH64;
}

bool c64_exec_is_bin_path(const char *path) {
	return !strncmp(path, "/bin/", 5) || !strncmp(path, "/usr/bin/", 9);
}

int c64_exec_open_rootfs_arm64(const c64_process *p, const char *guest_path,
							char resolved[C64_PATH_LIMIT]) {
	if (!p->rootfs_path || p->root < 0 || !c64_exec_is_bin_path(guest_path) ||
		access(p->rootfs_path, R_OK | X_OK) != 0)
		return -1;
	int fd = -1;
#ifdef RESOLVE_IN_ROOT
	struct open_how how = {.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK, .resolve = RESOLVE_IN_ROOT};
	fd = (int)syscall(SYS_openat2, p->root, guest_path, &how, sizeof(how));
	if (fd < 0 && errno == ENOSYS)
		fd = c64_root_file(p->root, guest_path, 0);
#else
	fd = c64_root_file(p->root, guest_path, 0);
#endif
	if (fd < 0)
		return -1;
	if (!c64_exec_is_arm64_elf_fd(fd)) {
		close(fd);
		return -1;
	}
	char proc[64];
	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
	ssize_t n = readlink(proc, resolved, C64_PATH_LIMIT - 1);
	if (n <= 0 || (size_t)n >= C64_PATH_LIMIT) {
		close(fd);
		return -1;
	}
	resolved[n] = 0;
	return fd;
}

bool c64_exec_parse_shebang(int fd, char interp[256], char interp_arg[256]) {
	char buf[256];
	ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
	if (n <= 2 || buf[0] != '#' || buf[1] != '!')
		return false;
	buf[n] = 0;
	char *nl = strchr(buf, '\n');
	if (nl)
		*nl = 0;
	size_t len = strlen(buf);
	if (len && buf[len - 1] == '\r')
		buf[--len] = 0;
	char *s = buf + 2;
	while (*s == ' ' || *s == '\t')
		++s;
	if (!*s)
		return false;
	char *end = s;
	while (*end && *end != ' ' && *end != '\t')
		++end;
	size_t ilen = (size_t)(end - s);
	if (!ilen || ilen >= 256)
		return false;
	memcpy(interp, s, ilen);
	interp[ilen] = 0;
	s = end;
	while (*s == ' ' || *s == '\t')
		++s;
	char *oend = s + strlen(s);
	while (oend > s && (oend[-1] == ' ' || oend[-1] == '\t'))
		--oend;
	size_t olen = (size_t)(oend - s);
	if (olen >= 256)
		olen = 255;
	memcpy(interp_arg, s, olen);
	interp_arg[olen] = 0;
	return true;
}

typedef struct {
	dev_t dev;
	ino_t ino;
	off_t size;
	struct timespec mtime;
	uint8_t *bytes;
	bool mapped;
} cached_elf_file;

static cached_elf_file interp_cache;

int c64_exec_read_fd_all(int fd, uint8_t **out_bytes, size_t *out_size, bool *out_mapped) {
	struct stat st;
	if (fstat(fd, &st) < 0)
		return -errno;
	if (!S_ISREG(st.st_mode) || st.st_size < 64)
		return -ENOEXEC;
	if ((uintmax_t)st.st_size > (uintmax_t)C64_IMAGE_PAGES * C64_PAGE_SIZE)
		return 1;
	size_t size = (size_t)st.st_size;
	if (out_mapped) {
		*out_mapped = false;
		if (size > 256u * 1024u) {
			void *mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
			if (mapped != MAP_FAILED) {
				*out_bytes = mapped;
				*out_size = size;
				*out_mapped = true;
				return 0;
			}
		}
	}
	if (size > 128u * 1024u * 1024u)
		return 1;
	uint8_t *buf = malloc(size);
	if (!buf)
		return -ENOMEM;
	for (size_t pos = 0; pos < size;) {
		size_t chunk = size - pos;
		if (chunk > 1024 * 1024)
			chunk = 1024 * 1024;
		ssize_t n = pread(fd, buf + pos, chunk, (off_t)pos);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			int err = n < 0 ? -errno : -ENOEXEC;
			free(buf);
			return err;
		}
		pos += (size_t)n;
	}
	*out_bytes = buf;
	*out_size = size;
	return 0;
}

int c64_exec_load_cached_interp(const c64_process *p, const char *interp_name, c64_byte_span *out,
								int *out_fd) {
	if (out_fd)
		*out_fd = -1;
	c64_interp_open_result ires;
	if (c64_root_open_interp(p->root, interp_name, true, false, &ires) != 0)
		return -errno;
	int ifd = ires.fd;
	struct stat st;
	if (fstat(ifd, &st) < 0) {
		int err = -errno;
		close(ifd);
		return err;
	}
	if (interp_cache.bytes && interp_cache.dev == st.st_dev && interp_cache.ino == st.st_ino &&
		interp_cache.size == st.st_size && interp_cache.mtime.tv_sec == st.st_mtim.tv_sec &&
		interp_cache.mtime.tv_nsec == st.st_mtim.tv_nsec) {
		if (out_fd)
			*out_fd = ifd;
		else
			close(ifd);
		*out = (c64_byte_span){interp_cache.bytes, (size_t)interp_cache.size};
		return 0;
	}
	uint8_t *buf = nullptr;
	size_t size = 0;
	bool mapped = false;
	int err = c64_exec_read_fd_all(ifd, &buf, &size, &mapped);
	if (err) {
		close(ifd);
		return err;
	}
	if (out_fd)
		*out_fd = ifd;
	else
		close(ifd);
	if (interp_cache.bytes) {
		if (interp_cache.mapped)
			munmap(interp_cache.bytes, (size_t)interp_cache.size);
		else
			free(interp_cache.bytes);
	}
	interp_cache = (cached_elf_file){
		.dev = st.st_dev,
		.ino = st.st_ino,
		.size = st.st_size,
		.mtime = st.st_mtim,
		.bytes = buf,
		.mapped = mapped,
	};
	*out = (c64_byte_span){buf, size};
	return 0;
}

static char *host_arg_start;
static size_t host_arg_len;

void c64_set_host_argv(int argc, char **argv) {
	if (argc <= 0 || !argv || !argv[0])
		return;
	char *start = argv[0];
	char *end = start;
	for (int i = 0; i < argc; ++i) {
		if (!argv[i] || argv[i] < end)
			return;
		end = argv[i] + strlen(argv[i]) + 1;
	}
	/* Verify argv[0] backs the kernel /proc/<pid>/cmdline (false under qemu-user). */
	int cfd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
	if (cfd >= 0) {
		char comm[32] = {0};
		ssize_t cn = read(cfd, comm, sizeof(comm) - 1);
		close(cfd);
		if (cn >= 5 && !memcmp(comm, "qemu-", 5))
			return;
	}
	char pbuf[64];
	snprintf(pbuf, sizeof(pbuf), "/proc/%d/cmdline", (int)getpid());
	int fd = open(pbuf, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	char probe[256];
	ssize_t n = read(fd, probe, sizeof(probe));
	close(fd);
	size_t len0 = strlen(argv[0]) + 1;
	if (n <= 0 || (size_t)n < (len0 < sizeof(probe) ? len0 : sizeof(probe)) ||
		memcmp(probe, argv[0], len0 < sizeof(probe) ? len0 : sizeof(probe)) != 0)
		return;
	host_arg_start = start;
	host_arg_len = (size_t)(end - start);
}

size_t c64_exec_format_host_cmdline(char *dst, size_t cap, const c64_process *p, const char *path,
									const c64_exec_strings *args) {
	const char *lpath = p->launcher_path ? p->launcher_path : "craft64";
	const char *base = strrchr(lpath, '/');
	const char *prog = base ? base + 1 : lpath;
	const char *argv0 = (args->count && strcmp(args->v[0], path) != 0) ? args->v[0] : nullptr;
	size_t pos = 0;
#define APPEND_TOK(s)                                                                              \
	do {                                                                                           \
		size_t _l = strlen(s) + 1;                                                                 \
		if (pos + _l > cap)                                                                        \
			return 0;                                                                              \
		memcpy(dst + pos, (s), _l);                                                                \
		pos += _l;                                                                                 \
	} while (0)
	APPEND_TOK(prog);
	APPEND_TOK("--desktop");
	if (argv0) {
		APPEND_TOK("--argv0");
		APPEND_TOK(argv0);
	}
	APPEND_TOK("--");
	APPEND_TOK(path);
	for (size_t i = 1; i < args->count; ++i)
		APPEND_TOK(args->v[i]);
#undef APPEND_TOK
	return pos;
}

int c64_exec_fallback(const c64_process *p, const char *reason) {
	if (p->run.loader_timing)
		c64_diagnostic("desktop_exec=%d fallback=%s", (int)getpid(), reason);
	return 1;
}

size_t c64_exec_host_argv_len(void) {
	return host_arg_start ? host_arg_len : 0;
}

void c64_exec_write_host_argv(const char *cmdline, size_t len) {
	if (!host_arg_start || !host_arg_len)
		return;
	size_t n = len < host_arg_len ? len : host_arg_len;
	memcpy(host_arg_start, cmdline, n);
	if (n < host_arg_len)
		memset(host_arg_start + n, 0, host_arg_len - n);
	host_arg_start[host_arg_len - 1] = '\0';
}
#else
void c64_set_host_argv(int argc, char **argv) {
	(void)argc;
	(void)argv;
}
#endif
