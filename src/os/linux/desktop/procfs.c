#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "core/base/endian.h"
#include "os/format/elf/elf.h"
#ifdef __linux__
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>


enum { arm_direct = 0x10000, arm_special = 0x3c000 };
int c64_open_flags(unsigned flags) {
	int host = (int)(flags & ~(unsigned)arm_special);
	if (flags & C64_O_DIRECTORY)
		host |= O_DIRECTORY;
	if (flags & C64_O_NOFOLLOW)
		host |= O_NOFOLLOW;
	if (flags & arm_direct)
		host |= O_DIRECT;
	return host;
}

unsigned c64_guest_flags(int flags) {
	/* F_GETFL reports the kernel's large-file bit even with 64-bit libc. */
	unsigned guest = (unsigned)flags & ~(unsigned)arm_special;
	if (flags & O_DIRECTORY)
		guest |= C64_O_DIRECTORY;
	if (flags & O_NOFOLLOW)
		guest |= C64_O_NOFOLLOW;
	if (flags & O_DIRECT)
		guest |= arm_direct;
	unsigned kernel_largefile = (unsigned)arm_special & ~(unsigned)(O_DIRECT | O_DIRECTORY | O_NOFOLLOW);
	if ((unsigned)flags & kernel_largefile)
		guest |= C64_O_LARGEFILE;
	return guest;
}

static const char *normalize_prefix_path(const char *path, char buf[C64_PATH_LIMIT]) {
	if (path[0] != '/')
		return path;
	size_t out = 0;
	for (size_t i = 0; path[i] && out + 2 < C64_PATH_LIMIT;) {
		if (path[i] == '/') {
			while (path[i] == '/')
				++i;
			if (path[i] == '.' && (!path[i + 1] || path[i + 1] == '/')) {
				++i;
				continue;
			}
			if (path[i] == '.' && path[i + 1] == '.' && (!path[i + 2] || path[i + 2] == '/')) {
				i += 2;
				while (out > 0 && buf[out - 1] != '/')
					--out;
				if (out > 0)
					--out;
				continue;
			}
			if (!path[i])
				break;
			buf[out++] = '/';
			while (path[i] && path[i] != '/' && out + 1 < C64_PATH_LIMIT)
				buf[out++] = path[i++];
		} else {
			buf[out++] = path[i++];
		}
	}
	if (!out)
		buf[out++] = '/';
	buf[out] = 0;
	return buf;
}

static bool rootfs_fallback_allowed(const char *raw) {
	char norm[C64_PATH_LIMIT];
	const char *path = normalize_prefix_path(raw, norm);
	static const char *const host_only[] = {"/proc", "/sys", "/dev",     "/tmp",     "/run",
											"/home", "/root", "/var/run", "/var/tmp", "/mnt",
											"/media"};
	for (size_t i = 0; i < sizeof(host_only) / sizeof(*host_only); ++i) {
		size_t n = strlen(host_only[i]);
		if (!strncmp(path, host_only[i], n) && (!path[n] || path[n] == '/'))
			return false;
	}
	return true;
}

static bool overlay_lib_path(const char *raw) {
	char norm[C64_PATH_LIMIT];
	const char *path = normalize_prefix_path(raw, norm);
	static const char *const roots[] = {"/lib", "/lib64", "/usr/lib"};
	for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
		size_t n = strlen(roots[i]);
		if (!strncmp(path, roots[i], n) && (!path[n] || path[n] == '/'))
			return true;
	}
	return false;
}

static bool host_path_is_foreign_elf(const char *path) {
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;
	struct stat st;
	unsigned char hdr[20];
	bool foreign = false;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		pread(fd, hdr, sizeof(hdr), 0) == (ssize_t)sizeof(hdr) && hdr[0] == 0x7fu &&
		hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F') {
		uint16_t machine = (uint16_t)((uint16_t)hdr[18] | ((uint16_t)hdr[19] << 8));
		if (hdr[4] != 2u || hdr[5] != 1u || machine != 183u)
			foreign = true;
	}
	close(fd);
	return foreign;
}

static bool overlay(const char *raw) {
	char norm[C64_PATH_LIMIT];
	const char *path = normalize_prefix_path(raw, norm);
	/* Fonts and fontconfig rules are architecture-independent; prefer the host
		desktop installation (CJK/emoji/locale rules and /var/cache/fontconfig)
		and fall back to the guest rootfs only when absent on the host. */
	if ((!strncmp(path, "/usr/share/fonts", 16) && (!path[16] || path[16] == '/')) ||
		(!strncmp(path, "/usr/share/fontconfig", 21) && (!path[21] || path[21] == '/')))
		return false;
	static const char *const roots[] = {"/lib",         "/lib64",       "/usr/lib",
										"/usr/share",   "/usr/libexec", "/etc/ssl"};
	for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
		size_t n = strlen(roots[i]);
		if (!strncmp(path, roots[i], n) && (!path[n] || path[n] == '/'))
			return true;
	}
	return !strncmp(path, "/etc/ld.so", 10);
}

static int guest_auxv(const c64_process *p) {
	int fd = memfd_create("auxv", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	size_t written = 0;
	while (written < p->auxv_size) {
		ssize_t n = write(fd, p->auxv_data + written, p->auxv_size - written);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int err = errno;
			close(fd);
			return -err;
		}
		written += (size_t)n;
	}
	(void)lseek(fd, 0, SEEK_SET);
	return fd;
}

static void maps_line(FILE *f, uint64_t start, uint64_t end, unsigned perm, bool shared,
						const char *name) {
	fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c 00000000 00:00 0", start, end,
			perm & C64_PERM_READ ? 'r' : '-', perm & C64_PERM_WRITE ? 'w' : '-',
			perm & C64_PERM_EXEC ? 'x' : '-', shared ? 's' : 'p');
	fprintf(f, name ? "%*s%s\n" : "\n", name ? 8 : 0, "", name ? name : "");
}

/* The host file describes the launcher. Describe the guest address space:
	committed pages from the VM in address order, merged by protection, and
	untouched PROT_NONE reservations. glibc consults this to locate the main
	stack and to check that format strings are read-only. */
static int guest_maps(c64_process *p) {
	int fd = memfd_create("maps", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int dup_fd = dup(fd);
	if (dup_fd < 0) {
		close(fd);
		return -errno;
	}
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		close(fd);
		return -ENOMEM;
	}
	c64_vm *vm = p->vm;
	c64_thread *t = c64_current_thread;
	bool entered = t && t->process == p && !c64_vm_gate_held;
	if (entered)
		c64_gate_enter_shared(p, t);
	c64_vm_rdlock(vm);
	size_t i = 0, s = 0;
	while (i < vm->count || s < p->sparse_count) {
		uint64_t page = i < vm->count ? vm->pages[i]->number * C64_PAGE_SIZE : UINT64_MAX;
		if (s < p->sparse_count && p->sparse[s].start < page) {
			maps_line(f, p->sparse[s].start, p->sparse[s].end, p->sparse[s].perm,
						p->sparse[s].file != nullptr, nullptr);
			++s;
			continue;
		}
		const c64_page *first = vm->pages[i];
		bool shared = c64_page_shared(first);
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number == first->number + (j - i) &&
				vm->pages[j]->permissions == first->permissions &&
				c64_page_shared(vm->pages[j]) == shared)
			++j;
		uint64_t start = page, end = (first->number + (j - i)) * C64_PAGE_SIZE;
		const char *name = nullptr;
		if (start < p->brk && end > p->heap_floor && start >= p->heap_floor)
			name = "[heap]";
		else if (end == C64_STACK_TOP)
			name = "[stack]";
		else if (start == C64_VDSO_BASE && end == C64_VDSO_BASE + C64_PAGE_SIZE)
			name = "[vdso]";
		maps_line(f, start, end, first->permissions, shared, name);
		i = j;
	}
	c64_vm_rdunlock(vm);
	if (entered)
		c64_gate_leave_shared(t);
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok) {
		close(fd);
		return -EIO;
	}
	(void)lseek(fd, 0, SEEK_SET);
	return fd;
}

static bool proc_cpuinfo_path(c64_desktop_call *c, uint64_t dir, const char *path) {
	if (!strcmp(path, "/proc/cpuinfo"))
		return true;
	if (strcmp(path, "cpuinfo") != 0 || (int)dir == AT_FDCWD)
		return false;
	int dfd = c64_desktop_fd(c, dir);
	if (dfd < 0)
		return false;
	char proc[64], target[C64_PATH_LIMIT];
	snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dfd);
	ssize_t n = readlink(proc, target, sizeof(target) - 1);
	if (n <= 0)
		return false;
	target[n] = 0;
	return !strcmp(target, "/proc");
}

/* Synthesize an AArch64 Linux /proc/cpuinfo matching CRaft64's advertised
	MIDR_EL1 (0x410fd400) and AT_HWCAP/AT_HWCAP2. Without this, host RISC-V
	/proc/cpuinfo leaks to AArch64 guests (e.g. pytorch/cpuinfo in Chromium/
	Electron/VS Code, ONNX Runtime, TFLite), leaving MIDR=0 and crashing on
	sysfs L2 cache topology mismatches. */
static int guest_cpuinfo(void) {
	int fd = memfd_create("cpuinfo", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int dup_fd = dup(fd);
	if (dup_fd < 0) {
		close(fd);
		return -errno;
	}
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		close(fd);
		return -ENOMEM;
	}
	long ncpu = sysconf(_SC_NPROCESSORS_CONF);
	if (ncpu < 1)
		ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpu < 1)
		ncpu = 1;
	if (ncpu > 256)
		ncpu = 256;
	const char *base_env = getenv("CRAFT64_HWCAP_BASELINE");
	bool baseline = base_env && (!strcmp(base_env, "1") || !strcmp(base_env, "on") ||
								!strcmp(base_env, "true"));
	const char *sve_env = getenv("CRAFT64_HWCAP_SVE");
	bool want_sve =
		sve_env && (!strcmp(sve_env, "1") || !strcmp(sve_env, "on") || !strcmp(sve_env, "true"));
	const char *features = baseline
		? "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp"
		: want_sve
			? "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
				"sve dit uscat ilrcpc flagm sb sve2 flagm2 frint svei8mm svebf16 i8mm bf16 rng mops hbc"
			: "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
				"dit uscat ilrcpc flagm sb flagm2 frint i8mm bf16 rng mops hbc";
	for (long i = 0; i < ncpu; ++i) {
		fprintf(f,
				"processor\t: %ld\n"
				"BogoMIPS\t: 2000.00\n"
				"Features\t: %s\n"
				"CPU implementer\t: 0x41\n"
				"CPU architecture: 8\n"
				"CPU variant\t: 0x0\n"
				"CPU part\t: 0xd40\n"
				"CPU revision\t: 0\n\n",
				i, features);
	}
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok) {
		close(fd);
		return -EIO;
	}
	(void)lseek(fd, 0, SEEK_SET);
	return fd;
}

static bool parse_decimal_pid(const char *s, size_t len, pid_t *out) {
	if (!len || len > 10 || *s < '1' || *s > '9')
		return false;
	unsigned long v = 0;
	for (size_t i = 0; i < len; ++i) {
		if (s[i] < '0' || s[i] > '9')
			return false;
		v = v * 10u + (unsigned long)(s[i] - '0');
	}
	if (!v || v > (unsigned long)INT_MAX)
		return false;
	*out = (pid_t)v;
	return true;
}

bool c64_desktop_parse_proc_leaf(c64_desktop_call *c, uint64_t dir, const char *path, const char *leaf,
							pid_t *pid_out, bool *is_self) {
	size_t leaf_len = strlen(leaf);
	if (!strncmp(path, "/proc/", 6)) {
		const char *rest = path + 6;
		if (!strncmp(rest, "self/", 5) && !strcmp(rest + 5, leaf)) {
			*pid_out = getpid();
			*is_self = true;
			return true;
		}
		if (!strncmp(rest, "thread-self/", 12) && !strcmp(rest + 12, leaf)) {
			*pid_out = getpid();
			*is_self = true;
			return true;
		}
		const char *slash = strchr(rest, '/');
		if (!slash || strcmp(slash + 1, leaf) != 0)
			return false;
		pid_t pid;
		if (!parse_decimal_pid(rest, (size_t)(slash - rest), &pid))
			return false;
		*pid_out = pid;
		*is_self = pid == getpid();
		return true;
	}
	if (strcmp(path, leaf) != 0 || (int)dir == AT_FDCWD)
		return false;
	int hdir = c64_desktop_fd(c, dir);
	if (hdir < 0)
		return false;
	char link[64], target[C64_PATH_LIMIT];
	snprintf(link, sizeof(link), "/proc/self/fd/%d", hdir);
	ssize_t n = readlink(link, target, sizeof(target) - 1);
	if (n <= 6 || strncmp(target, "/proc/", 6) != 0)
		return false;
	target[n] = 0;
	const char *spec = target + 6;
	if (strchr(spec, '/'))
		return false;
	if (!strcmp(spec, "self") || !strcmp(spec, "thread-self")) {
		*pid_out = getpid();
		*is_self = true;
		return true;
	}
	pid_t pid;
	if (!parse_decimal_pid(spec, strlen(spec), &pid))
		return false;
	(void)leaf_len;
	*pid_out = pid;
	*is_self = pid == getpid();
	return true;
}

static bool is_launcher_pid(pid_t pid) {
	if (pid == getpid())
		return true;
	char exe[64];
	snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)pid);
	struct stat self_st, other_st;
	return stat("/proc/self/exe", &self_st) == 0 && stat(exe, &other_st) == 0 &&
			self_st.st_dev == other_st.st_dev && self_st.st_ino == other_st.st_ino;
}

static bool launcher_option_takes_arg(const char *opt) {
	static const char *const valued[] = {
		"--engine",
		"--rootfs",
		"--argv0",
		"--max-instructions",
		"--jit-pretranslate",
		"--compiler",
		"--compiler-workers",
		"--compiler-worker",
		"--executor",
		"--artifact-cache",
		"--loader-repeat",
		"--x86-64-runner",
		"--i386-runner",
		"--craft64-internal-image-fd",
		"--craft64-internal-launcher",
		"--craft64-internal-executor-control-fd",
		"--craft64-internal-executor-generation",
	};
	for (size_t i = 0; i < sizeof(valued) / sizeof(*valued); ++i)
		if (!strcmp(opt, valued[i]))
			return true;
	return false;
}

bool c64_desktop_extract_guest_cmdline(const c64_process *p, pid_t pid, char **out_buf, size_t *out_len,
									char exe_out[C64_PATH_LIMIT]) {
	bool launcher = is_launcher_pid(pid);
	if (!launcher && !p->launcher_path)
		return false;
	char proc[64];
	snprintf(proc, sizeof(proc), "/proc/%d/cmdline", (int)pid);
	int fd = open(proc, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	size_t cap = 4096, used = 0;
	char *raw = malloc(cap);
	if (!raw) {
		close(fd);
		return false;
	}
	for (;;) {
		if (used + 1 >= cap) {
			if (cap >= 262144u)
				break;
			size_t next = cap * 2u;
			char *grown = realloc(raw, next);
			if (!grown) {
				free(raw);
				close(fd);
				return false;
			}
			raw = grown;
			cap = next;
		}
		ssize_t n = read(fd, raw + used, cap - used - 1);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		used += (size_t)n;
	}
	close(fd);
	if (!used) {
		free(raw);
		return false;
	}
	while (used > 1 && raw[used - 1] == 0 && raw[used - 2] == 0)
		--used;
	raw[used] = 0;
	size_t tok_cap = 32, ntok = 0;
	const char **toks = malloc(tok_cap * sizeof(*toks));
	if (!toks) {
		free(raw);
		return false;
	}
	for (size_t pos = 0; pos < used;) {
		if (ntok == tok_cap) {
			tok_cap *= 2u;
			const char **grown = realloc(toks, tok_cap * sizeof(*grown));
			if (!grown) {
				free(toks);
				free(raw);
				return false;
			}
			toks = grown;
		}
		toks[ntok++] = raw + pos;
		pos += strlen(raw + pos) + 1;
	}
	size_t start = 1;
	if (p->launcher_path) {
		const char *base = strrchr(p->launcher_path, '/');
		base = base ? base + 1 : p->launcher_path;
		bool found = false;
		for (size_t k = 0; k + 1 < ntok; ++k) {
			if ((!strcmp(toks[k], p->launcher_path) || !strcmp(toks[k], base)) &&
				!strcmp(toks[k + 1], "--desktop")) {
				start = k + 1;
				found = true;
				break;
			}
		}
		if (!found && !launcher) {
			free(toks);
			free(raw);
			return false;
		}
	}
	const char *argv0 = nullptr;
	size_t guest = ntok;
	for (size_t i = start; i < ntok; ++i) {
		if (!strcmp(toks[i], "--cmdline-fd") && i + 1 < ntok) {
			char *end = nullptr;
			long cfd = strtol(toks[i + 1], &end, 10);
			if (end && !*end && cfd >= 0 && cfd < 65536) {
				char fdpath[64];
				snprintf(fdpath, sizeof(fdpath), "/proc/%d/fd/%ld", (int)pid, cfd);
				int rfd = open(fdpath, O_RDONLY | O_CLOEXEC);
				if (rfd >= 0) {
					size_t ncap = 4096, nused = 0;
					char *nraw = malloc(ncap);
					if (nraw) {
						for (;;) {
							if (nused + 1 >= ncap) {
								if (ncap >= 262144u)
									break;
								char *grown = realloc(nraw, ncap * 2u);
								if (!grown) {
									free(nraw);
									nraw = nullptr;
									break;
								}
								nraw = grown;
								ncap *= 2u;
							}
							ssize_t nr = read(rfd, nraw + nused, ncap - nused - 1);
							if (nr < 0 && errno == EINTR)
								continue;
							if (nr <= 0)
								break;
							nused += (size_t)nr;
						}
					}
					close(rfd);
					if (nraw && nused) {
						nraw[nused] = 0;
						free(raw);
						raw = nraw;
						used = nused;
						ntok = 0;
						for (size_t pos = 0; pos < used;) {
							if (ntok == tok_cap) {
								tok_cap *= 2u;
								const char **grown = realloc(toks, tok_cap * sizeof(*grown));
								if (!grown) {
									free(toks);
									free(raw);
									return false;
								}
								toks = grown;
							}
							toks[ntok++] = raw + pos;
							pos += strlen(raw + pos) + 1;
						}
						argv0 = nullptr;
						guest = ntok;
						start = 0;
						i = 0;
						if (ntok >= 2 && !strcmp(toks[1], "--desktop"))
							i = 1;
						continue;
					}
					free(nraw);
				}
			}
			break;
		}
		if (!strcmp(toks[i], "--")) {
			guest = i + 1;
			break;
		}
		if (!strcmp(toks[i], "--argv0") && i + 1 < ntok) {
			argv0 = toks[++i];
			continue;
		}
		if (launcher_option_takes_arg(toks[i]) && i + 1 < ntok) {
			++i;
			continue;
		}
		if (toks[i][0] != '-') {
			guest = i;
			break;
		}
	}
	if (guest >= ntok || !toks[guest][0]) {
		free(toks);
		free(raw);
		return false;
	}
	bool ok = true;
	if (exe_out) {
		char candidate[C64_PATH_LIMIT];
		const char *prog = toks[guest];
		if (prog[0] != '/') {
			char cwd_link[64], cwd[C64_PATH_LIMIT];
			snprintf(cwd_link, sizeof(cwd_link), "/proc/%d/cwd", (int)pid);
			ssize_t cn = readlink(cwd_link, cwd, sizeof(cwd) - 1);
			if (cn > 0) {
				cwd[cn] = 0;
				int wn = snprintf(candidate, sizeof(candidate), "%s/%s", cwd, prog);
				if (wn > 0 && (size_t)wn < sizeof(candidate))
					prog = candidate;
			}
		}
		char resolved[PATH_MAX];
		const char *chosen = realpath(prog, resolved) ? resolved : prog;
		size_t len = strlen(chosen);
		if (len >= C64_PATH_LIMIT)
			ok = false;
		else
			memcpy(exe_out, chosen, len + 1);
	}
	if (ok && out_buf && out_len) {
		const char *first = argv0 ? argv0 : toks[guest];
		size_t total = strlen(first) + 1;
		for (size_t i = guest + 1; i < ntok; ++i)
			total += strlen(toks[i]) + 1;
		char *buf = malloc(total);
		if (!buf) {
			ok = false;
		} else {
			size_t off = strlen(first) + 1;
			memcpy(buf, first, off);
			for (size_t i = guest + 1; i < ntok; ++i) {
				size_t l = strlen(toks[i]) + 1;
				memcpy(buf + off, toks[i], l);
				off += l;
			}
			*out_buf = buf;
			*out_len = total;
		}
	}
	free(toks);
	free(raw);
	return ok;
}

static int guest_cmdline_fd(const c64_process *p, pid_t pid) {
	char *buf = nullptr;
	size_t len = 0;
	if (!c64_desktop_extract_guest_cmdline(p, pid, &buf, &len, nullptr))
		return -1;
	int fd = memfd_create("cmdline", MFD_CLOEXEC);
	if (fd < 0) {
		free(buf);
		return -1;
	}
	size_t written = 0;
	while (written < len) {
		ssize_t n = write(fd, buf + written, len - written);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			close(fd);
			free(buf);
			return -1;
		}
		written += (size_t)n;
	}
	free(buf);
	(void)lseek(fd, 0, SEEK_SET);
	return fd;
}

/* procfs exposes descriptor numbers in the calling task's guest table. Keep
	the target file pinned until the enclosing syscall finishes. */
int c64_desktop_proc_fd_path(c64_desktop_call *c, uint64_t dir, char path[C64_PATH_LIMIT]) {
	const char *name = nullptr;
	bool is_fdinfo = false;
	if (path[0] == '/') {
		if (!strcmp(path, "/dev/stdin"))
			name = "0";
		else if (!strcmp(path, "/dev/stdout"))
			name = "1";
		else if (!strcmp(path, "/dev/stderr"))
			name = "2";
		else if (path[1] == 'p' && !strncmp(path, "/proc/", 6)) {
			if (!strncmp(path, "/proc/self/fd/", 14))
				name = path + 14;
			else if (!strncmp(path, "/proc/thread-self/fd/", 21))
				name = path + 21;
			else if (!strncmp(path, "/proc/self/fdinfo/", 18)) {
				name = path + 18;
				is_fdinfo = true;
			} else if (!strncmp(path, "/proc/thread-self/fdinfo/", 25)) {
				name = path + 25;
				is_fdinfo = true;
			} else {
				char prefix[64];
				int plen = snprintf(prefix, sizeof(prefix), "/proc/%d/fd/", getpid());
				if (plen > 0 && !strncmp(path, prefix, (size_t)plen))
					name = path + plen;
				else {
					plen = snprintf(prefix, sizeof(prefix), "/proc/%d/fdinfo/", getpid());
					if (plen > 0 && !strncmp(path, prefix, (size_t)plen)) {
						name = path + plen;
						is_fdinfo = true;
					}
				}
			}
		} else if (path[1] == 'd' && !strncmp(path, "/dev/fd/", 8)) {
			name = path + 8;
		}
		if (!name)
			return 0;
	} else if (path[0] >= '0' && path[0] <= '9' && dir < C64_FD_LIMIT) {
		pthread_mutex_lock(&c->p->fd_lock);
		c64_file *file = c64_fd_get(c->p, dir);
		bool is_proc = file && file->proc_fd_dir;
		pthread_mutex_unlock(&c->p->fd_lock);
		if (!is_proc)
			return 0;
		name = path;
	} else
		return 0;
	char *end;
	if (*name < '0' || *name > '9')
		return 0;
	unsigned long guest = strtoul(name, &end, 10);
	if ((*end && *end != '/') || (*name == '0' && end - name > 1))
		return -ENOENT;
	int fd = c64_desktop_fd(c, guest);
	if (fd < 0)
		return -ENOENT;
	char buf[C64_PATH_LIMIT];
	int n = snprintf(buf, sizeof(buf), is_fdinfo ? "/proc/self/fdinfo/%d%s" : "/proc/self/fd/%d%s",
					fd, end);
	if (n < 0 || (size_t)n >= sizeof(buf))
		return -ENAMETOOLONG;
	memcpy(path, buf, (size_t)n + 1);
	return 0;
}

int c64_desktop_path(c64_desktop_call *c, uint64_t dir, uint64_t address, bool follow, char path[C64_PATH_LIMIT]) {
	c64_process *p = c->p;
	int err = c64_guest_path(p->vm, address, path);
	if (err)
		return -err;
	pid_t proc_pid = 0;
	bool proc_self = false;
	if (follow && c64_desktop_parse_proc_leaf(c, dir, path, "exe", &proc_pid, &proc_self)) {
		if (proc_self && p->exe_fd >= 0) {
			snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", p->exe_fd);
			return 0;
		}
		if (!proc_self) {
			char exe[C64_PATH_LIMIT];
			if (c64_desktop_extract_guest_cmdline(p, proc_pid, nullptr, nullptr, exe)) {
				memcpy(path, exe, strlen(exe) + 1);
				return 0;
			}
		}
	}
	if (follow && c->scratch_fd < 0 &&
		c64_desktop_parse_proc_leaf(c, dir, path, "cmdline", &proc_pid, &proc_self)) {
		int fd = guest_cmdline_fd(p, proc_pid);
		if (fd >= 0) {
			c->scratch_fd = fd;
			snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
			return 0;
		}
	}
	if (follow && c->scratch_fd < 0 &&
		c64_desktop_parse_proc_leaf(c, dir, path, "maps", &proc_pid, &proc_self) && proc_self) {
		int fd = guest_maps(p);
		if (fd < 0)
			return fd;
		c->scratch_fd = fd;
		snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
		return 0;
	}
	if (follow && c->scratch_fd < 0 && p->auxv_data && p->auxv_size &&
		c64_desktop_parse_proc_leaf(c, dir, path, "auxv", &proc_pid, &proc_self) && proc_self) {
		int fd = guest_auxv(p);
		if (fd < 0)
			return fd;
		c->scratch_fd = fd;
		snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
		return 0;
	}
	if (follow && c->scratch_fd < 0 && proc_cpuinfo_path(c, dir, path)) {
		int fd = guest_cpuinfo();
		if (fd < 0)
			return fd;
		c->scratch_fd = fd;
		snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
		return 0;
	}
	if (!p->rootfs_path)
		return c64_desktop_proc_fd_path(c, dir, path);
	bool in_overlay = overlay(path) &&
		!(!strncmp(path, "/etc/ld.so", 10) && access("/run/host/container-manager", F_OK) == 0);
	if (!in_overlay) {
		int rc = c64_desktop_proc_fd_path(c, dir, path);
		if (rc != 0 || path[0] != '/' || !rootfs_fallback_allowed(path))
			return rc;
		struct stat hst;
		if (lstat(path, &hst) == 0)
			return 0;
		char candidate[C64_PATH_LIMIT];
		int n = snprintf(candidate, sizeof(candidate), "%s%s", p->rootfs_path, path);
		if (n > 0 && n < (int)sizeof(candidate) && lstat(candidate, &hst) == 0)
			memcpy(path, candidate, (size_t)n + 1);
		return 0;
	}
	struct open_how how = {.flags = O_PATH | O_CLOEXEC | (follow ? 0u : O_NOFOLLOW),
							.resolve = RESOLVE_IN_ROOT};
	int fd = (int)syscall(SYS_openat2, p->root, path, &how, sizeof(how));
	if (fd < 0 && errno == ENOSYS)
		fd = c64_root_file(p->root, path, follow ? 0 : C64_STAT_LINK | C64_O_NOFOLLOW);
	if (fd >= 0) {
		char proc[64];
		snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
		ssize_t n = readlink(proc, path, C64_PATH_LIMIT);
		err = errno;
		close(fd);
		if (n < 0)
			return -err;
		if (n == C64_PATH_LIMIT)
			return -ENAMETOOLONG;
		path[n] = 0;
	} else {
		char candidate[C64_PATH_LIMIT];
		int n = snprintf(candidate, sizeof(candidate), "%s%s", p->rootfs_path, path);
		if (n < 0 || n >= (int)sizeof(candidate))
			return -ENAMETOOLONG;
		struct stat st;
		if (lstat(candidate, &st) == 0 || !strncmp(path, "/etc/ld.so", 10) ||
			(overlay_lib_path(path) && host_path_is_foreign_elf(path)))
			memcpy(path, candidate, (size_t)n + 1);
	}
	return 0;
}

int c64_desktop_dir(c64_desktop_call *call, uint64_t guest, const char *path) {
	return (path && *path == '/') || (int)guest == AT_FDCWD ? AT_FDCWD : c64_desktop_fd(call, guest);
}


int64_t c64_desktop_proc_fd_entries(c64_process *p, int fd, uint64_t out, size_t capacity) {
	pthread_mutex_lock(&p->fd_lock);
	off_t pos = lseek(fd, 0, SEEK_CUR);
	if (pos < 0) {
		int err = errno;
		pthread_mutex_unlock(&p->fd_lock);
		return -err;
	}
	uint8_t buf[8192] = {0};
	size_t used = 0;
	if (capacity > sizeof(buf))
		capacity = sizeof(buf);
	while (pos < C64_FD_LIMIT + 2) {
		char name[16];
		if (pos < 2)
			strcpy(name, pos ? ".." : ".");
		else {
			if (!c64_fd_get(p, (uint64_t)(pos - 2))) {
				++pos;
				continue;
			}
			snprintf(name, sizeof(name), "%u", (unsigned)(pos - 2));
		}
		size_t len = strlen(name) + 1, rec = (19 + len + 7) & ~(size_t)7;
		if (rec > capacity - used) {
			if (!used) {
				pthread_mutex_unlock(&p->fd_lock);
				return -EINVAL;
			}
			break;
		}
		uint8_t *entry = buf + used;
		c64_store_le64(entry, (uint64_t)pos + 1);
		c64_store_le64(entry + 8, (uint64_t)pos + 1);
		c64_store_le16(entry + 16, (uint16_t)rec);
		entry[18] = pos < 2 ? DT_DIR : DT_LNK;
		memcpy(entry + 19, name, len);
		used += rec;
		++pos;
	}
	pthread_mutex_unlock(&p->fd_lock);
	if (used && c64_copyout(p, out, buf, used))
		return -EFAULT;
	return lseek(fd, pos, SEEK_SET) < 0 ? -errno : (int64_t)used;
}

#endif
