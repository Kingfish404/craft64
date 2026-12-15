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
		if (launcher == nullptr || strlen(launcher) >= capacity) return false;
		strcpy(path, launcher);
	}
	const char *slash = strrchr(path, '/');
	if (slash == nullptr) return false;
	const size_t prefix = (size_t)(slash - path) + 1;
	if (sizeof(worker) > capacity - prefix) return false;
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

c64_guest_probe c64_cli_probe_binary(const c64_image_config *image) {
	c64_guest_probe out = {.abi = C64_GUEST_UNKNOWN};
	if (image == nullptr)
		return out;

	int fd = -1;
	bool owned_fd = false;
	if (image->use_program_fd && image->program_fd >= 0) {
		fd = image->program_fd;
	} else {
		const char *path =
			image->program != nullptr ? image->program
									: (image->argc > 0 && image->argv != nullptr ? image->argv[0] : nullptr);
		if (path == nullptr || path[0] == '\0')
			return out;
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return out;
		owned_fd = true;
	}

	uint8_t hdr[64] = {0};
	ssize_t got = pread_all(fd, hdr, sizeof(hdr), 0);
	if (got >= 4) {
#if defined(C64_ENABLE_DARWIN) && C64_ENABLE_DARWIN
		if (c64_macho_is_file((c64_byte_span){hdr, 4})) {
			out.abi = C64_GUEST_MACHO;
			if (owned_fd)
				close(fd);
			return out;
		}
#endif
	}

	if (got == 64 && hdr[0] == 0x7fu && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
		hdr[4] == 2u && hdr[5] == 1u) {
		uint64_t phoff = c64_load_le64(hdr + 32);
		uint16_t phentsize = c64_load_le16(hdr + 54);
		uint16_t phnum = c64_load_le16(hdr + 56);
		out.abi = C64_GUEST_ELF_STATIC;
		if (phoff > 0 && phentsize >= 56u && phnum > 0) {
			uint16_t limit = phnum > 64u ? 64u : phnum;
			for (uint16_t i = 0; i < limit; ++i) {
				uint8_t ph[56];
				uint64_t off = phoff + (uint64_t)i * (uint64_t)phentsize;
				if (pread_all(fd, ph, sizeof(ph), off) != (ssize_t)sizeof(ph))
					break;
				uint32_t p_type = c64_load_le32(ph);
				if (p_type != 3u) /* PT_INTERP */
					continue;
				uint64_t p_offset = c64_load_le64(ph + 8);
				uint64_t p_filesz = c64_load_le64(ph + 32);
				if (p_filesz > 0 && p_filesz < sizeof(out.interp)) {
					ssize_t n = pread_all(fd, (uint8_t *)out.interp, (size_t)p_filesz, p_offset);
					if (n > 0) {
						size_t ilen = (size_t)n;
						if (ilen >= sizeof(out.interp))
							ilen = sizeof(out.interp) - 1u;
						out.interp[ilen] = '\0';
						if (strstr(out.interp, "linker64") != nullptr)
							out.abi = C64_GUEST_ELF_ANDROID;
						else if (strstr(out.interp, "ld-musl-aarch64") != nullptr)
							out.abi = C64_GUEST_ELF_MUSL;
						else if (strstr(out.interp, "ld-linux-aarch64") != nullptr)
							out.abi = C64_GUEST_ELF_GLIBC;
						else
							out.abi = C64_GUEST_ELF_OTHER_DYN;
					}
				}
				break;
			}
		}
	}

	if (owned_fd)
		close(fd);
	return out;
}

/* Resolve guest_path strictly under rootfs symlink semantics (e.g. Android's
	/system/bin/linker64 -> /apex/com.android.runtime/bin/linker64). */
static bool rootfs_has_guest_file(const char *root, const char *guest_path) {
	if (root == nullptr || root[0] == '\0' || guest_path == nullptr || guest_path[0] != '/')
		return false;
	int rfd = c64_root_open(root);
	if (rfd < 0)
		return false;
	int fd = c64_root_file(rfd, guest_path, C64_O_CLOEXEC);
	struct stat st;
	bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
	if (fd >= 0)
		close(fd);
	close(rfd);
	return ok;
}

static bool has_aarch64_loader(const char *root, const char *required_interp) {
	if (required_interp != nullptr && required_interp[0] == '/')
		return rootfs_has_guest_file(root, required_interp);
	static const char *const loaders[] = {
		"/lib/ld-linux-aarch64.so.1",
		"/lib/ld-musl-aarch64.so.1",
	};
	for (size_t i = 0; i < sizeof(loaders) / sizeof(loaders[0]); ++i) {
		if (rootfs_has_guest_file(root, loaders[i]))
			return true;
	}
	return false;
}

static bool try_rootfs(c64_cli_options *options, const char *candidate, const char *required_interp) {
	if (candidate == nullptr || candidate[0] == '\0')
		return false;
	if (!has_aarch64_loader(candidate, required_interp))
		return false;
	if (!c64_format(options->default_rootfs, sizeof(options->default_rootfs), "%s", candidate))
		return false;
	options->image.rootfs = options->default_rootfs;
	return true;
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

static bool search_android_rootfs(c64_cli_options *options, const char *interp) {
	const char *req = (interp != nullptr && interp[0] == '/') ? interp : "/system/bin/linker64";
	const char *env_root = getenv("CRAFT64_ANDROID_ROOTFS");
	if (env_root != nullptr && env_root[0] == '/' && try_rootfs(options, env_root, req))
		return true;
	const char *home = getenv("HOME");
	if (home != nullptr && home[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/Applications/android-rootfs", home) &&
			try_rootfs(options, candidate, req))
			return true;
	}
	const char *xdg_data = getenv("XDG_DATA_HOME");
	if (xdg_data != nullptr && xdg_data[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/craft64/android-rootfs", xdg_data) &&
			try_rootfs(options, candidate, req))
			return true;
	}
	if (home != nullptr && home[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/.local/share/craft64/android-rootfs", home) &&
			try_rootfs(options, candidate, req))
			return true;
	}
	static const char *const standard[] = {
		"/usr/share/craft64/android-rootfs",
		"/usr/local/share/craft64/android-rootfs"
	};
	for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); ++i) {
		if (try_rootfs(options, standard[i], req))
			return true;
	}
	return false;
}

static bool search_linux_rootfs(c64_cli_options *options, const char *launcher,
								const char *required_interp, bool prefer_atl) {
	if (options->binfmt_active && try_rootfs(options, "/", required_interp))
		return true;
	if (prefer_atl) {
		const char *atl_env = getenv("CRAFT64_ATL_ROOTFS");
		if (atl_env != nullptr && atl_env[0] == '/' &&
			try_rootfs(options, atl_env, required_interp))
			return true;
		const char *home = getenv("HOME");
		if (home != nullptr && home[0] == '/') {
			char candidate[4096];
			if (c64_format(candidate, sizeof(candidate), "%s/Applications/atl-rootfs", home) &&
				try_rootfs(options, candidate, required_interp))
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
			if (c64_format(candidate, sizeof(candidate), "%s/%s", exe[0] ? exe : "/", relative[i]) &&
				try_rootfs(options, candidate, required_interp))
				return true;
		}
	}
	const char *xdg_data = getenv("XDG_DATA_HOME");
	if (xdg_data != nullptr && xdg_data[0] == '/') {
		char candidate[4096];
		if (c64_format(candidate, sizeof(candidate), "%s/craft64/rootfs", xdg_data) &&
			try_rootfs(options, candidate, required_interp))
			return true;
	}
	const char *home = getenv("HOME");
	if (home != nullptr && home[0] == '/') {
		static const char *const user_paths[] = {".local/share/craft64/rootfs",
												"Applications/desktop-rootfs"};
		for (size_t i = 0; i < sizeof(user_paths) / sizeof(user_paths[0]); ++i) {
			char candidate[4096];
			if (c64_format(candidate, sizeof(candidate), "%s/%s", home, user_paths[i]) &&
				try_rootfs(options, candidate, required_interp))
				return true;
		}
	}
	static const char *const standard[] = {
		"/usr/share/craft64/rootfs",
		"/usr/local/share/craft64/rootfs",
		"/usr/aarch64-linux-gnu",
		"/"
	};
	for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); ++i) {
		if (try_rootfs(options, standard[i], required_interp))
			return true;
	}
	return false;
}

bool c64_cli_default_rootfs_for(c64_cli_options *options, const char *launcher,
								const c64_guest_probe *probe) {
	if (probe == nullptr || probe->abi == C64_GUEST_UNKNOWN)
		return search_linux_rootfs(options, launcher, nullptr, false);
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
		return search_linux_rootfs(options, launcher, probe->interp, true);
	case C64_GUEST_ELF_GLIBC:
	case C64_GUEST_ELF_OTHER_DYN:
		return search_linux_rootfs(options, launcher, probe->interp, false);
	case C64_GUEST_UNKNOWN:
		break;
	}
	return search_linux_rootfs(options, launcher, nullptr, false);
}

bool c64_cli_default_rootfs(c64_cli_options *options, const char *launcher) {
	return c64_cli_default_rootfs_for(options, launcher, nullptr);
}
