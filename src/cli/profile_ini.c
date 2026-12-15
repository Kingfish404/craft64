#define _XOPEN_SOURCE 700
#include "cli/profile_ini.h"
#include "core/base/checked.h"
#include "core/base/format.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

enum { C64_PROFILE_MAX_ARGS = 64 };

static bool resolve_exec_path(const c64_image_config *image, char out[PATH_MAX]) {
	if (!image)
		return false;
#ifdef __linux__
	if (image->use_program_fd && image->program_fd >= 0) {
		char link[64];
		if (c64_format(link, sizeof(link), "/proc/self/fd/%d", image->program_fd)) {
			ssize_t n = readlink(link, out, PATH_MAX - 1u);
			if (n > 0) {
				out[(size_t)n] = '\0';
				static const char deleted[] = " (deleted)";
				size_t dlen = sizeof(deleted) - 1u;
				if ((size_t)n < dlen || strcmp(out + (size_t)n - dlen, deleted) != 0)
					return true;
			}
		}
	}
#endif
	const char *path =
		image->program ? image->program
					: (image->argc > 0 && image->argv ? image->argv[0] : nullptr);
	if (path && *path && realpath(path, out) != nullptr)
		return true;
	return false;
}

static bool resolve_ini_path(char out[PATH_MAX]) {
	const char *override = getenv("CRAFT64_BINFMT_PROFILES");
	if (override && *override)
		return c64_format(out, PATH_MAX, "%s", override);
	const char *xdg = getenv("XDG_CACHE_HOME");
	if (xdg && *xdg)
		return c64_format(out, PATH_MAX, "%s/craft64/binfmt-profiles.ini", xdg);
	const char *home = getenv("HOME");
	if (home && *home)
		return c64_format(out, PATH_MAX, "%s/.cache/craft64/binfmt-profiles.ini", home);
	return false;
}

static void trim_crlf(char *line) {
	size_t n = strlen(line);
	while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
		line[--n] = '\0';
}

static bool apply_ld_library_path(const char *val) {
	const char *cur = getenv("LD_LIBRARY_PATH");
	if (!cur || !*cur)
		return setenv("LD_LIBRARY_PATH", val, 1) == 0;
	size_t vlen = strlen(val), clen = strlen(cur);
	size_t total = 0;
	if (!c64_add_size(vlen, clen, &total) || !c64_add_size(total, 2u, &total))
		return false;
	char *buf = malloc(total);
	if (!buf)
		return false;
	memcpy(buf, val, vlen);
	buf[vlen] = ':';
	memcpy(buf + vlen + 1u, cur, clen + 1u);
	bool ok = setenv("LD_LIBRARY_PATH", buf, 1) == 0;
	free(buf);
	return ok;
}

static bool append_profile_args(c64_cli_options *options, char *const extra[], size_t extra_n) {
	if (!extra_n || !options->image.argv || !options->image.argc)
		return true;
	size_t orig_n = options->image.argc;
	size_t total = 0, ptr_bytes = 0;
	if (!c64_add_size(orig_n, extra_n, &total) || !c64_add_size(total, 1u, &total) ||
		!c64_mul_size(total, sizeof(char *), &ptr_bytes))
		return false;
	char **new_argv = malloc(ptr_bytes);
	char **owned = malloc(extra_n * sizeof(char *));
	if (!new_argv || !owned) {
		free(new_argv);
		free(owned);
		return false;
	}
	new_argv[0] = (char *)options->image.argv[0];
	for (size_t i = 0; i < extra_n; ++i) {
		new_argv[1u + i] = extra[i];
		owned[i] = extra[i];
	}
	for (size_t i = 1; i < orig_n; ++i)
		new_argv[extra_n + i] = (char *)options->image.argv[i];
	new_argv[orig_n + extra_n] = nullptr;
	free(options->guest_argv);
	options->guest_argv = new_argv;
	options->image.argv = new_argv;
	options->image.argc = orig_n + extra_n;
	options->profile_owned = owned;
	options->profile_owned_count = extra_n;
	return true;
}

bool c64_cli_apply_binfmt_profile(c64_cli_options *options) {
	if (!options || options->action != C64_CLI_RUN || options->executor_fd >= 0)
		return false;
	if (!options->binfmt_active) {
		const char *force = getenv("CRAFT64_BINFMT_PROFILE");
		if (!force || !*force || strcmp(force, "0") == 0)
			return false;
	}
	if (getenv("CRAFT64_PROFILE_APPLIED") != nullptr || getenv("CRAFT64_APP") != nullptr)
		return false;

	char exec_path[PATH_MAX], ini_path[PATH_MAX];
	if (!resolve_exec_path(&options->image, exec_path) || !resolve_ini_path(ini_path))
		return false;
	FILE *fp = fopen(ini_path, "r");
	if (!fp)
		return false;

	char line[4096], app_id[128] = "";
	char *extra_args[C64_PROFILE_MAX_ARGS];
	size_t extra_n = 0;
	bool in_section = false, matched = false;

	while (fgets(line, (int)sizeof(line), fp) != nullptr) {
		trim_crlf(line);
		if (line[0] == '\0' || line[0] == '#' || line[0] == ';')
			continue;
		if (line[0] == '[') {
			if (in_section)
				break;
			size_t len = strlen(line);
			if (len > 2u && line[len - 1u] == ']') {
				line[len - 1u] = '\0';
				if (strcmp(line + 1, exec_path) == 0) {
					in_section = true;
					matched = true;
				}
			}
			continue;
		}
		if (!in_section)
			continue;
		char *eq = strchr(line, '=');
		if (!eq || eq == line)
			continue;
		*eq = '\0';
		const char *key = line;
		const char *val = eq + 1;
		if (strcmp(key, "id") == 0) {
			(void)c64_format(app_id, sizeof(app_id), "%s", val);
		} else if (strcmp(key, "desktop") == 0) {
			options->run.desktop = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
		} else if (strcmp(key, "rootfs") == 0) {
			if (!options->image.rootfs && !options->rootfs_disabled && *val &&
				c64_format(options->default_rootfs, sizeof(options->default_rootfs), "%s", val))
				options->image.rootfs = options->default_rootfs;
		} else if (strcmp(key, "cwd") == 0) {
			if (*val && chdir(val) != 0)
				(void)0;
		} else if (strcmp(key, "unset") == 0) {
			if (*val)
				(void)unsetenv(val);
		} else if (strcmp(key, "env") == 0) {
			const char *veq = strchr(val, '=');
			if (veq && veq > val) {
				size_t klen = (size_t)(veq - val);
				char env_key[256];
				if (klen < sizeof(env_key)) {
					memcpy(env_key, val, klen);
					env_key[klen] = '\0';
					if (strcmp(env_key, "LD_LIBRARY_PATH") == 0)
						(void)apply_ld_library_path(veq + 1);
					else
						(void)setenv(env_key, veq + 1, 1);
				}
			}
		} else if (strcmp(key, "arg") == 0) {
			if (extra_n < C64_PROFILE_MAX_ARGS) {
				char *dup = strdup(val);
				if (dup)
					extra_args[extra_n++] = dup;
			}
		}
	}
	fclose(fp);

	if (!matched) {
		for (size_t i = 0; i < extra_n; ++i)
			free(extra_args[i]);
		return false;
	}
	if (!append_profile_args(options, extra_args, extra_n)) {
		for (size_t i = 0; i < extra_n; ++i)
			free(extra_args[i]);
	}
	const char *tag = app_id[0] ? app_id : "1";
	(void)setenv("CRAFT64_PROFILE_APPLIED", tag, 1);
	if (app_id[0])
		(void)setenv("CRAFT64_APP", app_id, 0);
	if (!options->guest_environment)
		options->image.envp = environ;
	return true;
}
