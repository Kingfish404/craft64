#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#ifdef __linux__
#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

c64_elf_arch c64_classify_elf_fd(int fd) {
	uint8_t header[20];
	if (fd < 0 || pread(fd, header, sizeof(header), 0) != sizeof(header) ||
		memcmp(header, ELFMAG, SELFMAG) != 0 || header[EI_DATA] != ELFDATA2LSB)
		return C64_ELF_OTHER;
	uint16_t machine = (uint16_t)header[18] | (uint16_t)((uint16_t)header[19] << 8);
	if (header[EI_CLASS] == ELFCLASS64) {
		if (machine == EM_AARCH64)
			return C64_ELF_AARCH64;
		if (machine == EM_X86_64)
			return C64_ELF_X86_64;
	} else if (header[EI_CLASS] == ELFCLASS32 && machine == EM_386) {
		return C64_ELF_I386;
	}
	return C64_ELF_OTHER;
}

static bool resolve_executable_in_path(const char *name, char out[C64_PATH_LIMIT]) {
	const char *path_env = getenv("PATH");
	if (!path_env || !*path_env)
		path_env = "/usr/local/bin:/usr/bin:/bin";
	size_t nlen = strlen(name);
	if (!nlen || nlen >= C64_PATH_LIMIT)
		return false;
	const char *cur = path_env;
	while (true) {
		const char *sep = strchr(cur, ':');
		size_t dlen = sep ? (size_t)(sep - cur) : strlen(cur);
		const char *dir = dlen ? cur : ".";
		size_t eff_dlen = dlen ? dlen : 1u;
		if (eff_dlen + 1u + nlen < C64_PATH_LIMIT) {
			char cand[C64_PATH_LIMIT];
			memcpy(cand, dir, eff_dlen);
			cand[eff_dlen] = '/';
			memcpy(cand + eff_dlen + 1u, name, nlen + 1u);
			struct stat st;
			if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
				char real[PATH_MAX];
				if (realpath(cand, real) && strlen(real) < C64_PATH_LIMIT)
					memcpy(out, real, strlen(real) + 1u);
				else
					memcpy(out, cand, eff_dlen + 1u + nlen + 1u);
				return true;
			}
		}
		if (!sep)
			break;
		cur = sep + 1;
	}
	return false;
}

void c64_runner_open(const char *spec, char **out_path, int *out_fd) {
	*out_path = nullptr;
	*out_fd = -1;
	if (!spec || !*spec || strcmp(spec, "off") == 0)
		return;
	char resolved[C64_PATH_LIMIT];
	if (strchr(spec, '/')) {
		char real[PATH_MAX];
		if (realpath(spec, real) && strlen(real) < C64_PATH_LIMIT)
			*out_path = strdup(real);
		else
			*out_path = strdup(spec);
	} else if (resolve_executable_in_path(spec, resolved)) {
		*out_path = strdup(resolved);
	} else {
		*out_path = strdup(spec);
	}
	if (!*out_path)
		return;
	int fd = open(*out_path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		int high = fcntl(fd, F_DUPFD_CLOEXEC, C64_FD_LIMIT);
		if (high >= 0) {
			close(fd);
			*out_fd = high;
		} else {
			*out_fd = fd;
		}
	}
}

static const char *path_basename(const char *path) {
	const char *slash = strrchr(path, '/');
	return slash && slash[1] ? slash + 1 : path;
}

static bool contains_icase(const char *haystack, const char *needle) {
	size_t nlen = strlen(needle);
	if (!nlen)
		return true;
	for (const char *p = haystack; *p; ++p) {
		size_t i = 0;
		while (i < nlen && p[i] &&
				tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			++i;
		if (i == nlen)
			return true;
	}
	return false;
}

static bool fex_flag_takes_value(const char *flag) {
	return strcmp(flag, "-c") == 0 || strcmp(flag, "--config") == 0 ||
			strcmp(flag, "-R") == 0 || strcmp(flag, "--rootfs") == 0 ||
			strcmp(flag, "-o") == 0 || strcmp(flag, "--output-log") == 0 ||
			strcmp(flag, "--thunks") == 0;
}

static bool is_shebang_fd(int fd) {
	char hdr[2];
	return pread(fd, hdr, sizeof(hdr), 0) == sizeof(hdr) && hdr[0] == '#' && hdr[1] == '!';
}

bool c64_x86_match_fex(const c64_process *p, const char *path, char *const argv[], size_t argc,
						size_t *out_target_idx, c64_elf_arch *out_arch,
						char resolved_target[C64_PATH_LIMIT]) {
	if (!p || !p->run.replace_fex || !p->x86_64_runner_path || !path || !argv || argc < 2)
		return false;
	const char *base = path_basename(path);
	bool is_interp = strcmp(base, "FEXInterpreter") == 0;
	bool is_loader = is_interp || strcmp(base, "FEX") == 0 || strcmp(base, "FEXLoader") == 0;
	if (!is_loader)
		return false;
	size_t tidx = argc;
	if (is_interp) {
		tidx = 1;
	} else {
		for (size_t i = 1; i < argc; ++i) {
			const char *arg = argv[i];
			if (!arg || !*arg)
				return false;
			if (strcmp(arg, "--") == 0) {
				tidx = i + 1;
				break;
			}
			if (arg[0] != '-') {
				tidx = i;
				break;
			}
			if (fex_flag_takes_value(arg) && i + 1 < argc)
				++i;
		}
	}
	if (tidx >= argc || !argv[tidx] || !*argv[tidx])
		return false;
	const char *target = argv[tidx];
	char cand[C64_PATH_LIMIT];
	if (strchr(target, '/')) {
		size_t tlen = strlen(target);
		if (tlen >= sizeof(cand))
			return false;
		memcpy(cand, target, tlen + 1u);
	} else if (!resolve_executable_in_path(target, cand)) {
		return false;
	}
	int tfd = open(cand, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (tfd < 0)
		return false;
	c64_elf_arch arch = c64_classify_elf_fd(tfd);
	bool shebang = arch == C64_ELF_OTHER && is_shebang_fd(tfd);
	close(tfd);
	if (arch == C64_ELF_AARCH64)
		return false;
	if (arch == C64_ELF_X86_64 || shebang) {
		*out_target_idx = tidx;
		*out_arch = C64_ELF_X86_64;
		memcpy(resolved_target, cand, strlen(cand) + 1u);
		return true;
	}
	if (arch == C64_ELF_I386 && (p->i386_runner_path || p->x86_64_runner_path)) {
		*out_target_idx = tidx;
		*out_arch = C64_ELF_I386;
		memcpy(resolved_target, cand, strlen(cand) + 1u);
		return true;
	}
	return false;
}

static bool is_arm64_lib_segment(const char *seg, size_t len, const char *rootfs_path) {
	if (!len)
		return true;
	if (rootfs_path && *rootfs_path) {
		size_t rlen = strlen(rootfs_path);
		if (len >= rlen && memcmp(seg, rootfs_path, rlen) == 0 &&
			(len == rlen || seg[rlen] == '/'))
			return true;
	}
	static const char *const arm_markers[] = {
		"aarch64-linux-gnu", "/steamrtarm64", "steamrtarm64/", "/linuxarm64", "linuxarm64/"
	};
	for (size_t i = 0; i < sizeof(arm_markers) / sizeof(arm_markers[0]); ++i) {
		size_t mlen = strlen(arm_markers[i]);
		if (len < mlen)
			continue;
		for (size_t off = 0; off + mlen <= len; ++off)
			if (memcmp(seg + off, arm_markers[i], mlen) == 0)
				return true;
	}
	if ((len == 12 && memcmp(seg, "steamrtarm64", 12) == 0) ||
		(len == 10 && memcmp(seg, "linuxarm64", 10) == 0))
		return true;
	return false;
}

static char *filter_ld_library_path(const char *value, const char *rootfs_path) {
	size_t vlen = strlen(value);
	char *out = malloc(vlen + 1u);
	if (!out)
		return nullptr;
	size_t pos = 0;
	const char *cur = value;
	while (true) {
		const char *sep = strchr(cur, ':');
		size_t slen = sep ? (size_t)(sep - cur) : strlen(cur);
		if (!is_arm64_lib_segment(cur, slen, rootfs_path)) {
			if (pos)
				out[pos++] = ':';
			memcpy(out + pos, cur, slen);
			pos += slen;
		}
		if (!sep)
			break;
		cur = sep + 1;
	}
	out[pos] = '\0';
	return out;
}

static char *filter_vk_layers(const char *value) {
	size_t vlen = strlen(value);
	char *out = malloc(vlen + 1u);
	if (!out)
		return nullptr;
	size_t pos = 0;
	const char *cur = value;
	while (true) {
		const char *sep = strchr(cur, ':');
		size_t slen = sep ? (size_t)(sep - cur) : strlen(cur);
		if (slen && !(slen >= 15u && memcmp(cur, "VK_LAYER_VALVE_", 15u) == 0)) {
			if (pos)
				out[pos++] = ':';
			memcpy(out + pos, cur, slen);
			pos += slen;
		}
		if (!sep)
			break;
		cur = sep + 1;
	}
	out[pos] = '\0';
	return out;
}

static bool match_vk_path_env(const char *entry, const char **out_key, const char **out_val) {
	static const char *const keys[] = {
		"VK_ICD_FILENAMES", "VK_DRIVER_FILES", "VK_ADD_DRIVER_FILES",
		"VK_LAYER_PATH", "VK_ADD_LAYER_PATH"
	};
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
		size_t klen = strlen(keys[i]);
		if (strncmp(entry, keys[i], klen) == 0 && entry[klen] == '=') {
			*out_key = keys[i];
			*out_val = entry + klen + 1u;
			return true;
		}
	}
	return false;
}

static int env_push(c64_x86_env *env, size_t *cap, char *entry) {
	if (!entry)
		return -ENOMEM;
	if (env->count + 1u >= *cap) {
		size_t ncap = *cap ? *cap * 2u : 32u;
		char **nv = realloc(env->v, ncap * sizeof(*nv));
		if (!nv) {
			free(entry);
			return -ENOMEM;
		}
		env->v = nv;
		*cap = ncap;
	}
	env->v[env->count++] = entry;
	env->v[env->count] = nullptr;
	return 0;
}

static char *join_kv(const char *key, const char *a, const char *b) {
	size_t klen = strlen(key);
	size_t alen = a ? strlen(a) : 0u;
	size_t blen = b ? strlen(b) : 0u;
	bool sep = alen > 0 && blen > 0;
	char *buf = malloc(klen + 1u + alen + (sep ? 1u : 0u) + blen + 1u);
	if (!buf)
		return nullptr;
	size_t pos = 0;
	memcpy(buf + pos, key, klen);
	pos += klen;
	buf[pos++] = '=';
	if (alen) {
		memcpy(buf + pos, a, alen);
		pos += alen;
	}
	if (sep)
		buf[pos++] = ':';
	if (blen) {
		memcpy(buf + pos, b, blen);
		pos += blen;
	}
	buf[pos] = '\0';
	return buf;
}

void c64_x86_env_destroy(c64_x86_env *env) {
	if (!env)
		return;
	for (size_t i = 0; i < env->count; ++i)
		free(env->v[i]);
	free(env->v);
	env->v = nullptr;
	env->count = 0;
}

int c64_x86_sanitize_env(const c64_process *p, const char *runner_path, char *const envp[],
						size_t envc, bool from_fex, c64_x86_env *out) {
	*out = (c64_x86_env){0};
	const char *base = runner_path ? path_basename(runner_path) : "";
	bool is_box = contains_icase(base, "box64") || contains_icase(base, "box32");
	bool is_felix = contains_icase(base, "felix86");
	bool keep_preload = false;
	bool has_box_ld = false;
	bool has_box_bash = false;
	bool has_orig_preload = false;
	bool has_felix_rootfs = false;
	bool has_felix_no_cfg = false;
	bool has_felix_no_rootfs = false;
	bool has_dbus_fatal = false;
	bool has_fna3d_driver = false;
	bool has_sdl_gpu_driver = false;
	bool is_virpipe = false;
	const char *ld_lib_val = nullptr;
	const char *preload_val = nullptr;
	const char *fex_rootfs_val = nullptr;

	for (size_t i = 0; i < envc && envp[i]; ++i) {
		const char *e = envp[i];
		if (strcmp(e, "CRAFT64_X86_KEEP_PRELOAD=1") == 0)
			keep_preload = true;
		else if (strncmp(e, "LD_LIBRARY_PATH=", 16) == 0)
			ld_lib_val = e + 16;
		else if (strncmp(e, "BOX64_LD_LIBRARY_PATH=", 22) == 0)
			has_box_ld = true;
		else if (strncmp(e, "BOX64_BASH=", 11) == 0)
			has_box_bash = true;
		else if (strncmp(e, "LD_PRELOAD=", 11) == 0)
			preload_val = e + 11;
		else if (strncmp(e, "CRAFT64_ORIG_LD_PRELOAD=", 24) == 0)
			has_orig_preload = true;
		else if (strncmp(e, "FEX_ROOTFS=", 11) == 0)
			fex_rootfs_val = e + 11;
		else if (strncmp(e, "FELIX86_ROOTFS=", 15) == 0)
			has_felix_rootfs = true;
		else if (strncmp(e, "FELIX86_NO_CONFIG_FILE=", 23) == 0)
			has_felix_no_cfg = true;
		else if (strncmp(e, "FELIX86_NO_ROOTFS=", 18) == 0)
			has_felix_no_rootfs = true;
		else if (strncmp(e, "DBUS_FATAL_WARNINGS=", 20) == 0)
			has_dbus_fatal = true;
		else if (strncmp(e, "FNA3D_FORCE_DRIVER=", 19) == 0)
			has_fna3d_driver = true;
		else if (strncmp(e, "SDL_GPU_DRIVER=", 15) == 0)
			has_sdl_gpu_driver = true;
		else if (strcmp(e, "GALLIUM_DRIVER=virpipe") == 0)
			is_virpipe = true;
	}

	const char *rootfs_path = p ? p->rootfs_path : nullptr;
	char *filtered_ld = ld_lib_val ? filter_ld_library_path(ld_lib_val, rootfs_path) : nullptr;
	if (ld_lib_val && !filtered_ld)
		return -ENOMEM;

	size_t cap = envc + 12u;
	out->v = calloc(cap, sizeof(*out->v));
	if (!out->v) {
		free(filtered_ld);
		return -ENOMEM;
	}

	int err = 0;
	for (size_t i = 0; !err && i < envc && envp[i]; ++i) {
		const char *e = envp[i];
		const char *vk_key = nullptr, *vk_val = nullptr;
		if (strncmp(e, "LD_LIBRARY_PATH=", 16) == 0) {
			if (!is_box && filtered_ld && *filtered_ld)
				err = env_push(out, &cap, join_kv("LD_LIBRARY_PATH", filtered_ld, nullptr));
			continue;
		}
		if (is_box && strncmp(e, "BOX64_LD_LIBRARY_PATH=", 22) == 0) {
			if (filtered_ld && *filtered_ld)
				err = env_push(out, &cap, join_kv("BOX64_LD_LIBRARY_PATH", filtered_ld, e + 22));
			else
				err = env_push(out, &cap, strdup(e));
			continue;
		}
		if (!keep_preload && strncmp(e, "LD_PRELOAD=", 11) == 0)
			continue;
		if (match_vk_path_env(e, &vk_key, &vk_val)) {
			char *cleaned = filter_ld_library_path(vk_val, rootfs_path);
			if (!cleaned) {
				err = -ENOMEM;
			} else {
				if (*cleaned)
					err = env_push(out, &cap, join_kv(vk_key, cleaned, nullptr));
				free(cleaned);
			}
			continue;
		}
		if (strncmp(e, "VK_INSTANCE_LAYERS=", 19) == 0) {
			char *cleaned = filter_vk_layers(e + 19);
			if (!cleaned) {
				err = -ENOMEM;
			} else {
				if (*cleaned)
					err = env_push(out, &cap, join_kv("VK_INSTANCE_LAYERS", cleaned, nullptr));
				free(cleaned);
			}
			continue;
		}
		err = env_push(out, &cap, strdup(e));
	}

	if (!err && is_box && !has_box_ld && filtered_ld && *filtered_ld)
		err = env_push(out, &cap, join_kv("BOX64_LD_LIBRARY_PATH", filtered_ld, nullptr));
	if (!err && is_box && !has_box_bash && fex_rootfs_val && *fex_rootfs_val) {
		char bash_path[C64_PATH_LIMIT];
		int n = snprintf(bash_path, sizeof(bash_path), "%s/usr/bin/bash", fex_rootfs_val);
		if (n > 0 && (size_t)n < sizeof(bash_path) && access(bash_path, X_OK) == 0)
			err = env_push(out, &cap, join_kv("BOX64_BASH", bash_path, nullptr));
	}
	if (!err && !keep_preload && !has_orig_preload && preload_val && *preload_val)
		err = env_push(out, &cap, join_kv("CRAFT64_ORIG_LD_PRELOAD", preload_val, nullptr));
	if (!err && !has_dbus_fatal)
		err = env_push(out, &cap, strdup("DBUS_FATAL_WARNINGS=0"));
	if (!err && is_virpipe && !has_fna3d_driver)
		err = env_push(out, &cap, strdup("FNA3D_FORCE_DRIVER=OpenGL"));
	if (!err && is_virpipe && !has_sdl_gpu_driver)
		err = env_push(out, &cap, strdup("SDL_GPU_DRIVER=opengl"));
	if (!err && is_felix && !has_felix_no_cfg && access("/etc/opt/felix86/config.toml", R_OK) != 0)
		err = env_push(out, &cap, strdup("FELIX86_NO_CONFIG_FILE=1"));
	if (!err && from_fex && is_felix && !has_felix_rootfs) {
		struct stat st;
		if (fex_rootfs_val && *fex_rootfs_val && stat(fex_rootfs_val, &st) == 0 &&
			S_ISDIR(st.st_mode))
			err = env_push(out, &cap, join_kv("FELIX86_ROOTFS", fex_rootfs_val, nullptr));
		else if (!has_felix_no_rootfs && access("/run/host/container-manager", F_OK) == 0)
			err = env_push(out, &cap, strdup("FELIX86_NO_ROOTFS=1"));
	}

	free(filtered_ld);
	if (err)
		c64_x86_env_destroy(out);
	return err;
}
#endif
