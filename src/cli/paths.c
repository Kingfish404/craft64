#define _POSIX_C_SOURCE 200809L
#include "cli/options.h"
#include "core/base/endian.h"
#include "core/base/format.h"
#include "craft64/darwin.h"
#include "os/linux/personality.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool private_directory(const struct stat *st) {
	return S_ISDIR(st->st_mode) && st->st_uid == geteuid() && (st->st_mode & 0777) == 0700;
}

static bool writable_directory(const char *path) {
	return faccessat(AT_FDCWD, path, W_OK | X_OK, AT_EACCESS) == 0;
}

/* The launch configuration records a candidate only. The storage owner must
	revalidate the directory it actually opens, including after creation. */
static bool cache_candidate(c64_cli_options *options, const char *parent, const char *leaf) {
	if (!c64_format(options->default_cache, sizeof(options->default_cache), "%s/%s", parent, leaf))
		return false;
	struct stat st;
	if (lstat(options->default_cache, &st) == 0)
		return private_directory(&st) && writable_directory(options->default_cache);
	return errno == ENOENT && writable_directory(parent);
}

void c64_cli_default_cache(c64_cli_options *options, const char *runtime) {
	struct stat st;
	if (runtime != nullptr && runtime[0] == '/' && lstat(runtime, &st) == 0 &&
		private_directory(&st) && cache_candidate(options, runtime, "craft64-cache")) {
		options->run.cache_directory = options->default_cache;
		return;
	}

	char leaf[64];
	if (c64_format(leaf, sizeof(leaf), "craft64-cache-%" PRIuMAX, (uintmax_t)geteuid()) &&
		cache_candidate(options, "/tmp", leaf)) {
		options->run.cache_directory = options->default_cache;
		return;
	}
	options->run.cache_mode = C64_CACHE_OFF;
	options->run.cache_directory = nullptr;
}

bool c64_cli_default_worker(c64_cli_options *options, const char *launcher) {
	char *path = options->default_worker;
	const size_t capacity = sizeof(options->default_worker);
	static const char worker[] = "craft64-compiler-worker";
	/* Linux gives the executable path even when the launcher was found on PATH. */
	const ssize_t count = readlink("/proc/self/exe", path, capacity);
	if (count > 0 && (size_t)count < capacity) {
		path[count] = '\0';
	} else {
		if (launcher == nullptr || strlen(launcher) >= capacity)
			return false;
		strcpy(path, launcher);
	}
	const char *slash = strrchr(path, '/');
	if (slash == nullptr)
		return false;
	const size_t prefix = (size_t)(slash - path) + 1;
	if (sizeof(worker) > capacity - prefix)
		return false;
	memcpy(path + prefix, worker, sizeof(worker));
	options->run.compiler_worker = path;
	return true;
}

static ssize_t pread_all(int fd, uint8_t *buf, size_t len, uint64_t offset) {
	if (offset > (uint64_t)INT64_MAX)
		return -1;
	size_t done = 0;
	while (done < len) {
		ssize_t r = pread(fd, buf + done, len - done, (off_t)(offset + done));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			break;
		done += (size_t)r;
	}
	return (ssize_t)done;
}

static c64_guest_abi classify_interp_basename(const char *path) {
	if (path == nullptr || path[0] != '/')
		return C64_GUEST_ELF_OTHER_DYN;
	const char *slash = strrchr(path, '/');
	const char *base = slash ? slash + 1 : path;
	if (strcmp(base, "linker64") == 0)
		return C64_GUEST_ELF_ANDROID;
	if (strncmp(base, "ld-musl-aarch64", 15) == 0)
		return C64_GUEST_ELF_MUSL;
	if (strncmp(base, "ld-linux-aarch64", 16) == 0)
		return C64_GUEST_ELF_GLIBC;
	return C64_GUEST_ELF_OTHER_DYN;
}

void c64_cli_probe_binary(const c64_image_config *image, c64_guest_probe *out) {
	if (out == nullptr)
		return;
	*out = (c64_guest_probe){.abi = C64_GUEST_UNKNOWN};
	if (image == nullptr)
		return;

	int fd = -1;
	bool owned_fd = false;
	if (image->use_program_fd && image->program_fd >= 0) {
		fd = image->program_fd;
	} else {
		const char *path =
			image->program != nullptr
				? image->program
				: (image->argc > 0 && image->argv != nullptr ? image->argv[0] : nullptr);
		if (path == nullptr || path[0] == '\0')
			return;
		fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
		if (fd < 0)
			return;
		owned_fd = true;
	}

	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4)
		goto done;
	uint64_t file_size = (uint64_t)st.st_size;

	uint8_t hdr[64] = {0};
	ssize_t got = pread_all(fd, hdr, file_size < sizeof(hdr) ? (size_t)file_size : sizeof(hdr), 0);
	if (got >= 4) {
#if defined(C64_ENABLE_DARWIN) && C64_ENABLE_DARWIN
		if (c64_macho_is_file((c64_byte_span){hdr, 4})) {
			out->abi = C64_GUEST_MACHO;
			goto done;
		}
#endif
	}

	if (got != (ssize_t)sizeof(hdr) || memcmp(hdr, "\177ELF", 4) != 0 || hdr[4] != 2u ||
		hdr[5] != 1u || hdr[6] != 1u)
		goto done;
	uint16_t e_type = c64_load_le16(hdr + 16);
	uint16_t e_machine = c64_load_le16(hdr + 18);
	uint32_t e_version = c64_load_le32(hdr + 20);
	uint64_t e_phoff = c64_load_le64(hdr + 32);
	uint16_t e_ehsize = c64_load_le16(hdr + 52);
	uint16_t e_phentsize = c64_load_le16(hdr + 54);
	uint16_t e_phnum = c64_load_le16(hdr + 56);
	if ((e_type != 2u && e_type != 3u) || e_machine != 183u || e_version != 1u ||
		e_ehsize != 64u || e_phentsize != 56u || e_phnum == 0u || e_phoff < 64u)
		goto done;

	uint64_t ph_bytes = (uint64_t)e_phnum * 56u;
	if (e_phoff > file_size || ph_bytes > file_size - e_phoff)
		goto done;

	bool seen_interp = false;
	c64_guest_abi detected = C64_GUEST_ELF_STATIC;
	for (uint16_t i = 0; i < e_phnum; ++i) {
		uint8_t ph[56];
		uint64_t off = e_phoff + (uint64_t)i * 56u;
		if (pread_all(fd, ph, sizeof(ph), off) != (ssize_t)sizeof(ph)) {
			detected = C64_GUEST_UNKNOWN;
			out->interp[0] = '\0';
			break;
		}
		uint32_t p_type = c64_load_le32(ph);
		if (p_type != 3u) /* PT_INTERP */
			continue;
		if (seen_interp) {
			detected = C64_GUEST_UNKNOWN;
			out->interp[0] = '\0';
			break;
		}
		seen_interp = true;
		uint64_t p_offset = c64_load_le64(ph + 8);
		uint64_t p_filesz = c64_load_le64(ph + 32);
		if (p_filesz < 2u || p_filesz > sizeof(out->interp) || p_offset > file_size ||
			p_filesz > file_size - p_offset) {
			detected = C64_GUEST_UNKNOWN;
			out->interp[0] = '\0';
			break;
		}
		if (pread_all(fd, (uint8_t *)out->interp, (size_t)p_filesz, p_offset) !=
			(ssize_t)p_filesz) {
			detected = C64_GUEST_UNKNOWN;
			out->interp[0] = '\0';
			break;
		}
		if (out->interp[0] != '/' || out->interp[p_filesz - 1u] != '\0' ||
			memchr(out->interp, '\0', (size_t)p_filesz - 1u) != nullptr) {
			detected = C64_GUEST_UNKNOWN;
			out->interp[0] = '\0';
			break;
		}
		detected = classify_interp_basename(out->interp);
	}
	out->abi = detected;

done:
	if (owned_fd)
		close(fd);
}

static unsigned probe_errno_rank(int err) {
	if (err == 0)
		return 0;
	if (err == ENOENT)
		return 1;
	if (err == ENOTDIR)
		return 2;
	if (err == ENAMETOOLONG || err == EISDIR || err == EINVAL)
		return 3;
	if (err == EACCES || err == EPERM)
		return 4;
	if (err == ELOOP)
		return 5;
	if (err == ENOEXEC)
		return 6;
	/* ENOMEM, EMFILE, EIO, and other system/resource errors rank highest. */
	return 7;
}

static void record_probe_errno(c64_cli_options *options, int err) {
	if (err <= 0)
		return;
	if (probe_errno_rank(err) > probe_errno_rank(options->rootfs_probe_errno))
		options->rootfs_probe_errno = err;
}

/* Three-state host root identity check: returns 0 with *out_is_host_root set,
	or positive errno on fstat/stat("/") failure. */
static int check_dir_is_host_root(int rfd, bool *out_is_host_root) {
	struct stat cand_st, root_st;
	if (fstat(rfd, &cand_st) != 0)
		return errno;
	if (stat("/", &root_st) != 0)
		return errno;
	*out_is_host_root = (cand_st.st_dev == root_st.st_dev && cand_st.st_ino == root_st.st_ino);
	return 0;
}

static c64_guest_abi infer_target_abi(const char *resolved_path, const char *raw_interp,
									c64_guest_abi expected_abi) {
	c64_guest_abi abi = classify_interp_basename(resolved_path);
	if (abi != C64_GUEST_ELF_OTHER_DYN)
		return abi;
	abi = classify_interp_basename(raw_interp);
	if (abi != C64_GUEST_ELF_OTHER_DYN)
		return abi;
	return expected_abi;
}

static bool rootfs_has_system_loader_for_abi(int rfd, c64_guest_abi abi, bool allow_dotdot,
											int *out_err) {
	if (abi == C64_GUEST_ELF_ANDROID) {
		if (c64_root_has_aarch64_dyn(rfd, "/system/bin/linker64", allow_dotdot))
			return true;
		if (out_err)
			*out_err = errno;
		return false;
	}
	if (abi == C64_GUEST_ELF_MUSL) {
		if (c64_root_has_aarch64_dyn(rfd, "/lib/ld-musl-aarch64.so.1", allow_dotdot))
			return true;
		if (out_err)
			*out_err = errno;
		return false;
	}
	if (abi == C64_GUEST_ELF_GLIBC) {
		if (c64_root_has_aarch64_dyn(rfd, "/lib/ld-linux-aarch64.so.1", allow_dotdot))
			return true;
		if (out_err)
			*out_err = errno;
		return false;
	}
	int best = 0;
	static const char *const loaders[] = {
		"/lib/ld-linux-aarch64.so.1",
		"/lib/ld-musl-aarch64.so.1",
	};
	for (size_t i = 0; i < sizeof(loaders) / sizeof(loaders[0]); ++i) {
		if (c64_root_has_aarch64_dyn(rfd, loaders[i], allow_dotdot))
			return true;
		if (probe_errno_rank(errno) > probe_errno_rank(best))
			best = errno;
	}
	if (out_err)
		*out_err = best ? best : ENOENT;
	return false;
}

static bool try_rootfs_for_interp(c64_cli_options *options, const char *candidate,
								const char *raw_interp, c64_guest_abi expected_abi) {
	if (candidate == nullptr || candidate[0] == '\0')
		return false;
	int rfd = -1;
	c64_interp_open_result ires = {.fd = -1};
	bool ok = false;

	rfd = c64_root_open(candidate);
	if (rfd < 0) {
		record_probe_errno(options, errno);
		goto done;
	}
	bool candidate_is_host_root = false;
	int id_err = check_dir_is_host_root(rfd, &candidate_is_host_root);
	if (id_err != 0) {
		record_probe_errno(options, id_err);
		goto done;
	}
	if (!options->run.desktop && candidate_is_host_root && raw_interp != nullptr &&
		raw_interp[0] == '/' && !c64_path_is_guest_system(raw_interp))
		goto done;

	if (raw_interp != nullptr && raw_interp[0] == '/') {
		if (c64_root_open_interp(rfd, raw_interp, options->run.desktop, true, &ires) != 0) {
			record_probe_errno(options, errno);
			goto done;
		}
		close(ires.fd);
		ires.fd = -1;

		bool require_system_loader = ires.from_host || candidate_is_host_root;
		if (require_system_loader) {
			c64_guest_abi target_abi =
				infer_target_abi(ires.resolved_path, raw_interp, expected_abi);
			int sys_err = 0;
			if (!rootfs_has_system_loader_for_abi(rfd, target_abi, options->run.desktop,
												&sys_err)) {
				record_probe_errno(options, sys_err);
				goto done;
			}
		}
	} else {
		int sys_err = 0;
		if (!rootfs_has_system_loader_for_abi(rfd, expected_abi, options->run.desktop, &sys_err)) {
			record_probe_errno(options, sys_err);
			goto done;
		}
	}

	if (!c64_format(options->default_rootfs, sizeof(options->default_rootfs), "%s", candidate)) {
		record_probe_errno(options, ENAMETOOLONG);
		goto done;
	}
	options->image.rootfs = options->default_rootfs;
	ok = true;

done:
	if (ires.fd >= 0)
		close(ires.fd);
	if (rfd >= 0)
		close(rfd);
	return ok;
}

static bool set_rootfs_direct(c64_cli_options *options, const char *candidate) {
	struct stat st;
	if (candidate == nullptr || candidate[0] == '\0' || stat(candidate, &st) != 0 ||
		!S_ISDIR(st.st_mode))
		return false;
	if (!c64_format(options->default_rootfs, sizeof(options->default_rootfs), "%s", candidate))
		return false;
	options->image.rootfs = options->default_rootfs;
	return true;
}

static bool search_android_rootfs(c64_cli_options *options, const char *raw_interp) {
	const char *req =
		(raw_interp != nullptr && raw_interp[0] == '/') ? raw_interp : "/system/bin/linker64";
	const char *env_root = getenv("CRAFT64_ANDROID_ROOTFS");
	if (env_root != nullptr && env_root[0] == '/' &&
		try_rootfs_for_interp(options, env_root, req, C64_GUEST_ELF_ANDROID))
		return true;
	const char *home = getenv("HOME");
	if (home != nullptr && home[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/Applications/android-rootfs", home) &&
			try_rootfs_for_interp(options, candidate, req, C64_GUEST_ELF_ANDROID))
			return true;
	}
	const char *xdg_data = getenv("XDG_DATA_HOME");
	if (xdg_data != nullptr && xdg_data[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/craft64/android-rootfs", xdg_data) &&
			try_rootfs_for_interp(options, candidate, req, C64_GUEST_ELF_ANDROID))
			return true;
	}
	if (home != nullptr && home[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/.local/share/craft64/android-rootfs",
						home) &&
			try_rootfs_for_interp(options, candidate, req, C64_GUEST_ELF_ANDROID))
			return true;
	}
	static const char *const standard[] = {
		"/usr/share/craft64/android-rootfs",
		"/usr/local/share/craft64/android-rootfs",
	};
	for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); ++i) {
		if (try_rootfs_for_interp(options, standard[i], req, C64_GUEST_ELF_ANDROID))
			return true;
	}
	return false;
}

static bool search_linux_rootfs(c64_cli_options *options, const char *launcher,
								const char *raw_interp, c64_guest_abi expected_abi,
								bool prefer_atl) {
	if (options->binfmt_active && try_rootfs_for_interp(options, "/", raw_interp, expected_abi))
		return true;
	if (prefer_atl) {
		const char *atl_env = getenv("CRAFT64_ATL_ROOTFS");
		if (atl_env != nullptr && atl_env[0] == '/' &&
			try_rootfs_for_interp(options, atl_env, raw_interp, expected_abi))
			return true;
		const char *home = getenv("HOME");
		if (home != nullptr && home[0] == '/') {
			char candidate[4096];
			if (c64_format(candidate, sizeof(candidate), "%s/Applications/atl-rootfs", home) &&
				try_rootfs_for_interp(options, candidate, raw_interp, expected_abi))
				return true;
		}
	}
	char exe[4096];
	const ssize_t count = readlink("/proc/self/exe", exe, sizeof(exe));
	if (count > 0 && (size_t)count < sizeof(exe)) {
		exe[count] = '\0';
	} else if (launcher != nullptr && strlen(launcher) < sizeof(exe)) {
		strcpy(exe, launcher);
	} else {
		exe[0] = '\0';
	}
	char *slash = strrchr(exe, '/');
	if (slash != nullptr) {
		*slash = '\0';
		static const char *const relative[] = {"../share/craft64/rootfs", "../rootfs"};
		for (size_t i = 0; i < sizeof(relative) / sizeof(relative[0]); ++i) {
			char candidate[4096];
			if (c64_format(candidate, sizeof(candidate), "%s/%s", exe[0] ? exe : "/",
							relative[i]) &&
				try_rootfs_for_interp(options, candidate, raw_interp, expected_abi))
				return true;
		}
	}
	const char *xdg_data = getenv("XDG_DATA_HOME");
	if (xdg_data != nullptr && xdg_data[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/craft64/rootfs", xdg_data) &&
			try_rootfs_for_interp(options, candidate, raw_interp, expected_abi))
			return true;
	}
	const char *home = getenv("HOME");
	if (home != nullptr && home[0] == '/') {
		static const char *const user_paths[] = {".local/share/craft64/rootfs",
												"Applications/desktop-rootfs"};
		for (size_t i = 0; i < sizeof(user_paths) / sizeof(user_paths[0]); ++i) {
			char candidate[4096];
			if (c64_format(candidate, sizeof(candidate), "%s/%s", home, user_paths[i]) &&
				try_rootfs_for_interp(options, candidate, raw_interp, expected_abi))
				return true;
		}
	}
	static const char *const standard[] = {
		"/usr/share/craft64/rootfs",
		"/usr/local/share/craft64/rootfs",
		"/usr/aarch64-linux-gnu",
		"/",
	};
	for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); ++i) {
		if (try_rootfs_for_interp(options, standard[i], raw_interp, expected_abi))
			return true;
	}
	return false;
}

bool c64_cli_default_rootfs_for(c64_cli_options *options, const char *launcher,
								const c64_guest_probe *probe) {
	options->rootfs_probe_errno = 0;
	if (probe == nullptr || probe->abi == C64_GUEST_UNKNOWN)
		return search_linux_rootfs(options, launcher, nullptr, C64_GUEST_UNKNOWN, false);
	switch (probe->abi) {
	case C64_GUEST_MACHO:
		return false;
	case C64_GUEST_ELF_STATIC:
		/* Static ELF does not imply glibc; use '/' in containers, run without rootfs on host. */
		if (options->binfmt_active)
			return set_rootfs_direct(options, "/");
		return false;
	case C64_GUEST_ELF_ANDROID:
		return search_android_rootfs(options, probe->interp);
	case C64_GUEST_ELF_MUSL:
		return search_linux_rootfs(options, launcher, probe->interp, C64_GUEST_ELF_MUSL, true);
	case C64_GUEST_ELF_GLIBC:
		return search_linux_rootfs(options, launcher, probe->interp, C64_GUEST_ELF_GLIBC, false);
	case C64_GUEST_ELF_OTHER_DYN: {
		c64_guest_abi routed = C64_GUEST_ELF_OTHER_DYN;
		if (options->run.desktop && probe->interp[0] == '/' &&
			!c64_path_is_guest_system(probe->interp)) {
			c64_host_walk_result wres;
			c64_host_probe_interp(probe->interp, &wres);
			if (wres.kind == C64_HOST_WALK_GUEST_REDIRECT || wres.kind == C64_HOST_WALK_HOST_FD)
				routed = classify_interp_basename(wres.resolved_path);
		}
		if (routed == C64_GUEST_ELF_ANDROID) {
			if (search_android_rootfs(options, probe->interp))
				return true;
			return search_linux_rootfs(options, launcher, probe->interp, C64_GUEST_ELF_ANDROID,
										false);
		}
		if (routed == C64_GUEST_ELF_MUSL)
			return search_linux_rootfs(options, launcher, probe->interp, C64_GUEST_ELF_MUSL, true);
		return search_linux_rootfs(options, launcher, probe->interp, routed, false);
	}
	case C64_GUEST_UNKNOWN:
		break;
	}
	return search_linux_rootfs(options, launcher, nullptr, C64_GUEST_UNKNOWN, false);
}

bool c64_cli_default_rootfs(c64_cli_options *options, const char *launcher) {
	return c64_cli_default_rootfs_for(options, launcher, nullptr);
}
