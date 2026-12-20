#define _POSIX_C_SOURCE 200809L
#include "cli/subcmd.h"
#include "cli/binfmt_cmd.h"
#include "cli/shell_cmd.h"
#include "core/base/checked.h"
#include "core/base/format.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	const char *name;
	const char *description;
} c64_subcmd_entry;

static const c64_subcmd_entry subcmd_table[] = {
#define C64_SUBCMD(name, desc) {name, desc},
#include "cli/subcmd.def"
#undef C64_SUBCMD
};

bool c64_cli_is_subcmd(const char *name) {
	if (name == nullptr || name[0] == '\0')
		return false;
	for (size_t i = 0; i < sizeof(subcmd_table) / sizeof(subcmd_table[0]); ++i) {
		if (strcmp(subcmd_table[i].name, name) == 0)
			return true;
	}
	return false;
}

void c64_cli_subcmd_usage(FILE *stream) {
	fputs("\nSubcommands\n", stream);
	for (size_t i = 0; i < sizeof(subcmd_table) / sizeof(subcmd_table[0]); ++i)
		fprintf(stream, "  %-16s %s\n", subcmd_table[i].name, subcmd_table[i].description);
}

static bool resolve_self_exe(const char *argv0, char *out, size_t cap) {
	ssize_t n = readlink("/proc/self/exe", out, cap - 1u);
	if (n > 0 && (size_t)n < cap) {
		out[n] = '\0';
		return true;
	}
	if (argv0 != nullptr && strlen(argv0) < cap) {
		strcpy(out, argv0);
		return true;
	}
	out[0] = '\0';
	return false;
}

static bool find_subcmd_helper(const char *self_dir, const char *subcmd, char *out, size_t cap) {
	char leaf[96];
	if (!c64_format(leaf, sizeof(leaf), "craft64-%s", subcmd))
		return false;

	if (self_dir != nullptr && self_dir[0] != '\0') {
		if (c64_format(out, cap, "%s/%s", self_dir, leaf) && access(out, X_OK) == 0)
			return true;
		if (c64_format(out, cap, "%s/../libexec/craft64/%s", self_dir, leaf) &&
			access(out, X_OK) == 0)
			return true;
	}

	const char *path_env = getenv("PATH");
	if (path_env != nullptr && path_env[0] != '\0') {
		const char *p = path_env;
		while (*p != '\0') {
			const char *colon = strchr(p, ':');
			size_t len = colon ? (size_t)(colon - p) : strlen(p);
			if (len > 0 && len < 3800u) {
				char dir[3840];
				memcpy(dir, p, len);
				dir[len] = '\0';
				if (c64_format(out, cap, "%s/%s", dir, leaf) && access(out, X_OK) == 0)
					return true;
			}
			if (colon == nullptr)
				break;
			p = colon + 1;
		}
	}

	return false;
}

bool c64_cli_try_subcmd(int argc, char **argv, const c64_binfmt_context *binfmt, int *out_status) {
	if (binfmt != nullptr && (binfmt->preserve_argv0 || binfmt->has_execfd))
		return false;
	if (argc < 2 || argv == nullptr || argv[1] == nullptr)
		return false;
	const char *subcmd = argv[1];
	if (subcmd[0] == '\0' || subcmd[0] == '-' || strchr(subcmd, '/') != nullptr)
		return false;
	const char *disabled = getenv("CRAFT64_NO_SUBCMD");
	if (disabled != nullptr && strcmp(disabled, "1") == 0)
		return false;
	if (!c64_cli_is_subcmd(subcmd))
		return false;

	char self_exe[4096];
	char self_dir[4096];
	self_exe[0] = '\0';
	self_dir[0] = '\0';
	if (resolve_self_exe(argv[0], self_exe, sizeof(self_exe))) {
		const char *slash = strrchr(self_exe, '/');
		if (slash != nullptr) {
			size_t dlen = slash == self_exe ? 1u : (size_t)(slash - self_exe);
			if (dlen < sizeof(self_dir)) {
				memcpy(self_dir, self_exe, dlen);
				self_dir[dlen] = '\0';
			}
		}
	}

	if (strcmp(subcmd, "binfmt") == 0) {
		int rc = c64_cli_cmd_binfmt(argc - 1, argv + 1, self_exe);
		if (out_status != nullptr)
			*out_status = rc;
		return true;
	}
	if (strcmp(subcmd, "shell") == 0) {
		int rc = c64_cli_cmd_shell(argc - 1, argv + 1, self_exe);
		if (out_status != nullptr)
			*out_status = rc;
		return true;
	}

	char helper[4096];
	if (!find_subcmd_helper(self_dir, subcmd, helper, sizeof(helper))) {
		fprintf(stderr,
				"craft64: subcommand helper 'craft64-%s' not found; install helper tools or run './%s' / 'craft64 -- %s' to execute a guest binary\n",
				subcmd, subcmd, subcmd);
		if (out_status != nullptr)
			*out_status = 125;
		return true;
	}

	if (self_exe[0] != '\0')
		(void)setenv("CRAFT64_BIN", self_exe, 0);

	size_t bytes = 0;
	if (!c64_mul_size((size_t)argc, sizeof(char *), &bytes)) {
		if (out_status != nullptr)
			*out_status = 125;
		return true;
	}
	char **exec_argv = malloc(bytes);
	if (exec_argv == nullptr) {
		if (out_status != nullptr)
			*out_status = 125;
		return true;
	}
	exec_argv[0] = helper;
	for (int i = 2; i < argc; ++i)
		exec_argv[i - 1] = argv[i];
	exec_argv[argc - 1] = nullptr;

	(void)execv(helper, exec_argv);
	fprintf(stderr, "craft64: failed to exec '%s': %s\n", helper, strerror(errno));
	free(exec_argv);
	if (out_status != nullptr)
		*out_status = 125;
	return true;
}
