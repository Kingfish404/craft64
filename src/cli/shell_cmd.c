#define _POSIX_C_SOURCE 200809L
#include "cli/shell_cmd.h"
#include "cli/binfmt_cmd.h"
#include "core/base/format.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef enum {
	SH_ENV_LINUX = 0,
	SH_ENV_ANDROID = 1,
	SH_ENV_DARWIN = 2,
	SH_ENV_CONTAINER = 3,
} sh_env_kind;

typedef struct {
	sh_env_kind env_kind;
	const char *rootfs;
	bool sandbox;
	char prefix[4096];
	char image[512];
	char name[256];
	char backend[64];
	bool ephemeral;
	bool terminal;
	bool hold;
	bool gui;
	const char *title;
	const char *opt_cmd;
	bool has_opt_cmd;
	int cmd_argc;
	char **cmd_argv;
	const char *self_exe;
} sh_opts;

typedef struct {
	char **items;
	size_t count;
	size_t cap;
} arg_vec;

static void sh_usage(FILE *out) {
	fputs(
		"Usage: craft64 shell [linux|android|darwin|container] [options] [-c CMD | -- <cmd...>]\n"
		"\n"
		"Environments:\n"
		"  linux       ARM64 Linux rootfs shell (default)\n"
		"  android     ARM64 Android Bionic / Termux shell (/system/bin/sh mksh; never toybox sh)\n"
		"  darwin      ARM64 macOS / Darwin managed shell (Homebrew shims & CRAFT64_DARWIN_PREFIX)\n"
		"  container   ARM64 OCI container shell via podman, docker, nerdctl or distrobox (requires binfmt --container)\n"
		"\n"
		"Common options:\n"
		"  -c CMD              Run a shell command string non-interactively\n"
		"  --rootfs PATH       Override guest rootfs directory (linux/android)\n"
		"  --sandbox           Use --sandbox instead of --desktop (linux)\n"
		"  --prefix PATH       Override Darwin prefix (default: ~/.brew-macos)\n"
		"  --image REF         Container image for new runs (default: ${CRAFT64_CONTAINER_IMAGE:-alpine:latest})\n"
		"  --name NAME         Existing container name to attach to (default: craft64-arm64)\n"
		"  --backend TOOL      Container backend: auto|podman|docker|nerdctl|distrobox (default: ${CRAFT64_CONTAINER_BACKEND:-auto})\n"
		"  --ephemeral         Always start a fresh --rm container instead of attaching to --name\n"
		"  --terminal          Open in a host terminal emulator when launched without a TTY (for .desktop entries)\n"
		"  --hold              Wait for Enter before closing after a non-interactive command completes\n"
		"  --gui               Auto-configure host X11 DISPLAY/XAUTHORITY and graphics thunks for GUI launches\n"
		"  --title TITLE       Set window title (CRAFT64_WINDOW_TITLE) for GUI launches\n"
		"  -h, --help          Show this help\n",
		out);
}

static bool copy_str(char *dst, size_t cap, const char *src) {
	if (src == nullptr)
		return false;
	size_t len = strlen(src);
	if (len >= cap)
		return false;
	memcpy(dst, src, len + 1u);
	return true;
}

static bool is_dir(const char *path) {
	struct stat st;
	return path != nullptr && path[0] != '\0' && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_exec_file(const char *path) {
	struct stat st;
	return path != nullptr && path[0] != '\0' && stat(path, &st) == 0 && !S_ISDIR(st.st_mode) &&
		access(path, X_OK) == 0;
}

static bool exists_path(const char *path) {
	return path != nullptr && path[0] != '\0' && access(path, F_OK) == 0;
}

static bool find_in_path(const char *cmd, char *out, size_t cap) {
	if (cmd == nullptr || cmd[0] == '\0')
		return false;
	if (strchr(cmd, '/') != nullptr)
		return is_exec_file(cmd) && copy_str(out, cap, cmd);
	const char *path_env = getenv("PATH");
	if (path_env == nullptr || path_env[0] == '\0')
		return false;
	const char *p = path_env;
	while (*p != '\0') {
		const char *colon = strchr(p, ':');
		size_t len = colon != nullptr ? (size_t)(colon - p) : strlen(p);
		if (len > 0 && len < 3800u) {
			char dir[3840];
			memcpy(dir, p, len);
			dir[len] = '\0';
			if (c64_format(out, cap, "%s/%s", dir, cmd) && is_exec_file(out))
				return true;
		}
		if (colon == nullptr)
			break;
		p = colon + 1;
	}
	return false;
}

static bool vec_push(arg_vec *v, const char *s) {
	if (v->count + 2u > v->cap) {
		size_t next = v->cap == 0 ? 16u : v->cap * 2u;
		char **grown = realloc(v->items, next * sizeof(char *));
		if (grown == nullptr)
			return false;
		v->items = grown;
		v->cap = next;
	}
	char *dup = strdup(s);
	if (dup == nullptr)
		return false;
	v->items[v->count++] = dup;
	v->items[v->count] = nullptr;
	return true;
}

static void vec_free(arg_vec *v) {
	for (size_t i = 0; i < v->count; ++i)
		free(v->items[i]);
	free(v->items);
	v->items = nullptr;
	v->count = 0;
	v->cap = 0;
}

static int wait_child_status(pid_t pid) {
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return 1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return 1;
}

static int exec_maybe_hold(arg_vec *v, bool hold) {
	if (v->count == 0)
		return 12;
	if (!hold) {
		(void)execvp(v->items[0], v->items);
		fprintf(stderr, "craft64 shell: failed to exec '%s': %s\n", v->items[0], strerror(errno));
		vec_free(v);
		return 127;
	}
	pid_t pid = fork();
	if (pid < 0) {
		fprintf(stderr, "craft64 shell: fork failed: %s\n", strerror(errno));
		vec_free(v);
		return 1;
	}
	if (pid == 0) {
		(void)execvp(v->items[0], v->items);
		fprintf(stderr, "craft64 shell: failed to exec '%s': %s\n", v->items[0], strerror(errno));
		_exit(127);
	}
	int rc = wait_child_status(pid);
	vec_free(v);
	fputs("\nPress Enter to close...", stdout);
	fflush(stdout);
	int ch = 0;
	while ((ch = getchar()) != '\n' && ch != EOF) {
	}
	return rc;
}

static bool run_capture(char *const argv[], char *out, size_t out_cap, int *exit_code) {
	int pipefd[2];
	if (pipe(pipefd) != 0)
		return false;
	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return false;
	}
	if (pid == 0) {
		close(pipefd[0]);
		(void)dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			(void)dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		(void)execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	size_t used = 0;
	if (out != nullptr && out_cap > 0) {
		while (used + 1u < out_cap) {
			ssize_t n = read(pipefd[0], out + used, out_cap - 1u - used);
			if (n < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (n == 0)
				break;
			used += (size_t)n;
		}
		out[used] = '\0';
		while (used > 0 && (out[used - 1] == '\n' || out[used - 1] == '\r'))
			out[--used] = '\0';
	} else {
		char drain[128];
		while (read(pipefd[0], drain, sizeof(drain)) > 0) {
		}
	}
	close(pipefd[0]);
	int rc = wait_child_status(pid);
	if (exit_code != nullptr)
		*exit_code = rc;
	return true;
}

static bool resolve_craft64_bin(const char *self_exe, char *out, size_t cap) {
	const char *env_bin = getenv("CRAFT64_BIN");
	if (env_bin != nullptr && env_bin[0] != '\0' && is_exec_file(env_bin))
		return copy_str(out, cap, env_bin);
	if (self_exe != nullptr && self_exe[0] != '\0' && is_exec_file(self_exe))
		return copy_str(out, cap, self_exe);
	const char *home = getenv("HOME");
	char home_bin[4096];
	if (home != nullptr && home[0] != '\0' &&
		c64_format(home_bin, sizeof(home_bin), "%s/.local/bin/craft64", home) &&
		is_exec_file(home_bin))
		return copy_str(out, cap, home_bin);
	if (is_exec_file("/usr/local/bin/craft64"))
		return copy_str(out, cap, "/usr/local/bin/craft64");
	if (is_exec_file("/usr/bin/craft64"))
		return copy_str(out, cap, "/usr/bin/craft64");
	return find_in_path("craft64", out, cap);
}

static bool find_linux_rootfs(const char *explicit_path, char *out, size_t cap) {
	if (explicit_path != nullptr && explicit_path[0] != '\0') {
		if (is_dir(explicit_path))
			return copy_str(out, cap, explicit_path);
		return false;
	}
	const char *home = getenv("HOME");
	const char *xdg = getenv("XDG_DATA_HOME");
	char c_home[4096];
	char c_xdg[4096];
	c_home[0] = '\0';
	c_xdg[0] = '\0';
	if (home != nullptr && home[0] != '\0')
		(void)c64_format(c_home, sizeof(c_home), "%s/Applications/desktop-rootfs", home);
	if (xdg != nullptr && xdg[0] != '\0')
		(void)c64_format(c_xdg, sizeof(c_xdg), "%s/craft64/rootfs", xdg);
	else if (home != nullptr && home[0] != '\0')
		(void)c64_format(c_xdg, sizeof(c_xdg), "%s/.local/share/craft64/rootfs", home);

	const char *cands[5] = {
		getenv("CRAFT64_ROOTFS"),
		c_home,
		c_xdg,
		"/usr/share/craft64/rootfs",
		"/usr/local/share/craft64/rootfs",
	};
	for (size_t i = 0; i < 5u; ++i) {
		if (!is_dir(cands[i]))
			continue;
		char ld_glibc[4200];
		char ld_musl[4200];
		if ((c64_format(ld_glibc, sizeof(ld_glibc), "%s/lib/ld-linux-aarch64.so.1", cands[i]) &&
				exists_path(ld_glibc)) ||
			(c64_format(ld_musl, sizeof(ld_musl), "%s/lib/ld-musl-aarch64.so.1", cands[i]) &&
				exists_path(ld_musl))) {
			return copy_str(out, cap, cands[i]);
		}
	}
	return false;
}

static bool find_android_rootfs(const char *explicit_path, char *out, size_t cap) {
	if (explicit_path != nullptr && explicit_path[0] != '\0') {
		if (is_dir(explicit_path))
			return copy_str(out, cap, explicit_path);
		return false;
	}
	const char *home = getenv("HOME");
	const char *xdg = getenv("XDG_DATA_HOME");
	char c_home[4096];
	char c_xdg[4096];
	c_home[0] = '\0';
	c_xdg[0] = '\0';
	if (home != nullptr && home[0] != '\0')
		(void)c64_format(c_home, sizeof(c_home), "%s/Applications/android-rootfs", home);
	if (xdg != nullptr && xdg[0] != '\0')
		(void)c64_format(c_xdg, sizeof(c_xdg), "%s/craft64/android-rootfs", xdg);
	else if (home != nullptr && home[0] != '\0')
		(void)c64_format(c_xdg, sizeof(c_xdg), "%s/.local/share/craft64/android-rootfs", home);

	const char *cands[5] = {
		getenv("CRAFT64_ANDROID_ROOTFS"),
		c_home,
		c_xdg,
		"/usr/share/craft64/android-rootfs",
		"/usr/local/share/craft64/android-rootfs",
	};
	for (size_t i = 0; i < 5u; ++i) {
		if (!is_dir(cands[i]))
			continue;
		char sh_path[4200];
		if (c64_format(sh_path, sizeof(sh_path), "%s/system/bin/sh", cands[i]) && exists_path(sh_path))
			return copy_str(out, cap, cands[i]);
	}
	return false;
}

static bool find_xauth_for_display(const char *display, char *out, size_t cap) {
	DIR *d = opendir("/proc");
	if (d == nullptr)
		return false;
	struct dirent *ent = nullptr;
	bool found = false;
	while (!found && (ent = readdir(d)) != nullptr) {
		if (!isdigit((unsigned char)ent->d_name[0]))
			continue;
		char path[128];
		if (!c64_format(path, sizeof(path), "/proc/%s/cmdline", ent->d_name))
			continue;
		int fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		char buf[4096];
		ssize_t n = read(fd, buf, sizeof(buf) - 1u);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = '\0';
		bool has_disp = false;
		const char *auth_path = nullptr;
		size_t pos = 0;
		while (pos < (size_t)n) {
			const char *tok = buf + pos;
			size_t tlen = strlen(tok);
			if (strcmp(tok, display) == 0)
				has_disp = true;
			if (strcmp(tok, "-auth") == 0 && pos + tlen + 1u < (size_t)n)
				auth_path = buf + pos + tlen + 1u;
			pos += tlen + 1u;
		}
		if (has_disp && auth_path != nullptr && access(auth_path, R_OK) == 0 &&
			copy_str(out, cap, auth_path))
			found = true;
	}
	closedir(d);
	return found;
}

static void ensure_x11_display(const char *opt_title) {
	if (getenv("DISPLAY") == nullptr) {
		char disp[64];
		disp[0] = '\0';
		DIR *d = opendir("/tmp/.X11-unix");
		if (d != nullptr) {
			uid_t uid = geteuid();
			struct dirent *ent = nullptr;
			while ((ent = readdir(d)) != nullptr) {
				if (ent->d_name[0] != 'X' || ent->d_name[1] == '\0')
					continue;
				char sock[256];
				struct stat st;
				if (c64_format(sock, sizeof(sock), "/tmp/.X11-unix/%s", ent->d_name) &&
					lstat(sock, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == uid) {
					(void)c64_format(disp, sizeof(disp), ":%s", ent->d_name + 1);
					break;
				}
			}
			closedir(d);
		}
		(void)setenv("DISPLAY", disp[0] != '\0' ? disp : ":0", 1);
	}
	const char *disp = getenv("DISPLAY");
	const char *xauth = getenv("XAUTHORITY");
	if (disp != nullptr && disp[0] != '\0' && (xauth == nullptr || xauth[0] == '\0')) {
		char found[4096];
		if (find_xauth_for_display(disp, found, sizeof(found))) {
			(void)setenv("XAUTHORITY", found, 1);
		} else {
			const char *home = getenv("HOME");
			if (home != nullptr && c64_format(found, sizeof(found), "%s/.Xauthority", home) &&
				access(found, R_OK) == 0)
				(void)setenv("XAUTHORITY", found, 1);
		}
	}
	(void)unsetenv("WAYLAND_DISPLAY");
	(void)setenv("XDG_SESSION_TYPE", "x11", 1);
	(void)setenv("CRAFT64_GRAPHICS_THUNKS", "1", 0);
	(void)setenv("CRAFT64_WINDOW_SIZE", "640x480", 0);
	if (opt_title != nullptr && opt_title[0] != '\0')
		(void)setenv("CRAFT64_WINDOW_TITLE", opt_title, 1);
}

static bool is_macho_file(const char *path) {
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return false;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	uint8_t magic[4];
	ssize_t n = read(fd, magic, sizeof(magic));
	close(fd);
	if (n < 4)
		return false;
	bool mh64_le = magic[0] == 0xcfu && magic[1] == 0xfau && magic[2] == 0xedu && magic[3] == 0xfeu;
	bool mh64_be = magic[0] == 0xfeu && magic[1] == 0xedu && magic[2] == 0xfau && magic[3] == 0xcfu;
	bool fat_be = magic[0] == 0xcau && magic[1] == 0xfeu && magic[2] == 0xbau && magic[3] == 0xbeu;
	bool fat_le = magic[0] == 0xbeu && magic[1] == 0xbau && magic[2] == 0xfeu && magic[3] == 0xcau;
	return mh64_le || mh64_be || fat_be || fat_le;
}

static int run_linux_shell(const sh_opts *o) {
	char c64[4096];
	if (!resolve_craft64_bin(o->self_exe, c64, sizeof(c64))) {
		fprintf(stderr, "craft64 shell: craft64 binary not found\n");
		return 12;
	}
	char rootfs[4096];
	if (!find_linux_rootfs(o->rootfs, rootfs, sizeof(rootfs))) {
		fprintf(stderr,
				"craft64 shell: ARM64 Linux rootfs not found "
				"(set --rootfs or CRAFT64_ROOTFS, or install ~/Applications/desktop-rootfs)\n");
		return 12;
	}
	static const char *const k_shells[4] = {"/usr/bin/bash", "/bin/bash", "/usr/bin/sh", "/bin/sh"};
	char shell_bin[4200];
	shell_bin[0] = '\0';
	for (size_t i = 0; i < 4u; ++i) {
		char cand[4200];
		if (c64_format(cand, sizeof(cand), "%s%s", rootfs, k_shells[i]) && is_exec_file(cand)) {
			(void)copy_str(shell_bin, sizeof(shell_bin), cand);
			break;
		}
	}
	if (shell_bin[0] == '\0') {
		fprintf(stderr, "craft64 shell: no shell binary found inside %s\n", rootfs);
		return 12;
	}

	const char *home = getenv("HOME");
	char guest_path[8192];
	(void)copy_str(guest_path, sizeof(guest_path),
				"/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
	if (home != nullptr && home[0] != '\0') {
		char apps_bin[4096];
		char brew_dir[4096];
		if (c64_format(apps_bin, sizeof(apps_bin), "%s/Applications/bin", home) && is_dir(apps_bin)) {
			char next[8192];
			if (c64_format(next, sizeof(next), "%s:%s", apps_bin, guest_path))
				(void)copy_str(guest_path, sizeof(guest_path), next);
		}
		if (c64_format(brew_dir, sizeof(brew_dir), "%s/.brew", home) && is_dir(brew_dir)) {
			char next[8192];
			if (c64_format(next, sizeof(next), "%s/bin:%s/sbin:%s", brew_dir, brew_dir, guest_path))
				(void)copy_str(guest_path, sizeof(guest_path), next);
			(void)setenv("HOMEBREW_PREFIX", brew_dir, 0);
			const char *hb = getenv("HOMEBREW_PREFIX");
			char cellar[4120];
			if (hb != nullptr && c64_format(cellar, sizeof(cellar), "%s/Cellar", hb))
				(void)setenv("HOMEBREW_CELLAR", cellar, 0);
			if (hb != nullptr)
				(void)setenv("HOMEBREW_REPOSITORY", hb, 0);
			(void)setenv("HOMEBREW_NO_AUTO_UPDATE", "1", 0);
			(void)setenv("HOMEBREW_NO_ANALYTICS", "1", 0);
			(void)setenv("HOMEBREW_NO_ENV_HINTS", "1", 0);
			(void)setenv("HOMEBREW_FORCE_VENDOR_RUBY", "1", 0);
			(void)setenv("HOMEBREW_CURL_PATH", "/usr/bin/curl", 0);
			(void)setenv("HOMEBREW_GIT_PATH", "/usr/bin/git", 0);
		}
	}

	(void)setenv("CRAFT64_SHELL", "linux", 1);
	(void)setenv("PATH", guest_path, 1);
	(void)setenv("PS1", "[craft64:linux \\W]\\$ ", 0);
	const char *ssl = getenv("SSL_CERT_FILE");
	char ca_path[4200];
	if ((ssl == nullptr || ssl[0] == '\0') &&
		c64_format(ca_path, sizeof(ca_path), "%s/etc/ssl/certs/ca-certificates.crt", rootfs) &&
		access(ca_path, R_OK) == 0)
		(void)setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);

	arg_vec v = {0};
	if (!vec_push(&v, c64) || !vec_push(&v, o->sandbox ? "--sandbox" : "--desktop") ||
		!vec_push(&v, "--rootfs") || !vec_push(&v, rootfs) || !vec_push(&v, "--") ||
		!vec_push(&v, shell_bin)) {
		vec_free(&v);
		return 1;
	}
	if (o->has_opt_cmd) {
		if (!vec_push(&v, "-c") || !vec_push(&v, o->opt_cmd)) {
			vec_free(&v);
			return 1;
		}
		return exec_maybe_hold(&v, o->hold);
	}
	if (o->cmd_argc > 0) {
		if (!vec_push(&v, "-c") || !vec_push(&v, "exec \"$@\"") || !vec_push(&v, "_")) {
			vec_free(&v);
			return 1;
		}
		for (int i = 0; i < o->cmd_argc; ++i) {
			if (!vec_push(&v, o->cmd_argv[i])) {
				vec_free(&v);
				return 1;
			}
		}
		return exec_maybe_hold(&v, o->hold);
	}
	if (!vec_push(&v, "-i")) {
		vec_free(&v);
		return 1;
	}
	return exec_maybe_hold(&v, false);
}

static int run_android_shell(const sh_opts *o) {
	char c64[4096];
	if (!resolve_craft64_bin(o->self_exe, c64, sizeof(c64))) {
		fprintf(stderr, "craft64 shell: craft64 binary not found\n");
		return 12;
	}
	char aroot[4096];
	if (!find_android_rootfs(o->rootfs, aroot, sizeof(aroot))) {
		fprintf(stderr,
				"craft64 shell: ARM64 Android rootfs not found "
				"(set --rootfs or CRAFT64_ANDROID_ROOTFS, or install ~/Applications/android-rootfs)\n");
		return 12;
	}
	static const char k_termux_usr[] = "/data/data/com.termux/files/usr";
	char shell_bin[4200];
	char termux_bash[4200];
	char sys_sh[4200];
	shell_bin[0] = '\0';
	if (c64_format(termux_bash, sizeof(termux_bash), "%s%s/bin/bash", aroot, k_termux_usr) &&
		is_exec_file(termux_bash)) {
		(void)copy_str(shell_bin, sizeof(shell_bin), termux_bash);
	} else if (c64_format(sys_sh, sizeof(sys_sh), "%s/system/bin/sh", aroot) &&
				is_exec_file(sys_sh)) {
		/* Always use Android /system/bin/sh (mksh); toybox sh is non-functional in this rootfs. */
		(void)copy_str(shell_bin, sizeof(shell_bin), sys_sh);
	} else {
		fprintf(stderr, "craft64 shell: neither Termux bash nor /system/bin/sh found in %s\n", aroot);
		return 12;
	}

	(void)setenv("CRAFT64_SHELL", "android", 1);
	if (!o->gui)
		(void)setenv("CRAFT64_HOST_THUNKS", "0", 0);
	(void)setenv("ANDROID_ROOT", "/system", 1);
	(void)setenv("ANDROID_DATA", "/data", 1);
	(void)setenv("PREFIX", k_termux_usr, 1);
	(void)setenv("PATH",
				"/data/data/com.termux/files/usr/bin:/system/bin:/apex/com.android.runtime/bin", 1);
	(void)setenv(
		"LD_LIBRARY_PATH",
		"/data/data/com.termux/files/usr/lib:/system/lib64:/apex/com.android.runtime/lib64/bionic:"
		"/apex/com.android.runtime/lib64",
		1);
	const char *ti_env = getenv("TERMINFO");
	char ti_dir[4200];
	if ((ti_env == nullptr || ti_env[0] == '\0') &&
		c64_format(ti_dir, sizeof(ti_dir), "%s%s/share/terminfo", aroot, k_termux_usr) &&
		is_dir(ti_dir)) {
		(void)setenv("TERMINFO", "/data/data/com.termux/files/usr/share/terminfo", 1);
	}
	(void)setenv("PS1", "[craft64:android $PWD]$ ", 1);

	arg_vec v = {0};
	if (!vec_push(&v, c64) || !vec_push(&v, "--desktop") || !vec_push(&v, "--rootfs") ||
		!vec_push(&v, aroot) || !vec_push(&v, "--") || !vec_push(&v, shell_bin)) {
		vec_free(&v);
		return 1;
	}
	if (o->has_opt_cmd) {
		if (!vec_push(&v, "-c") || !vec_push(&v, o->opt_cmd)) {
			vec_free(&v);
			return 1;
		}
		return exec_maybe_hold(&v, o->hold);
	}
	if (o->cmd_argc > 0) {
		if (!vec_push(&v, "-c") || !vec_push(&v, "exec \"$@\"") || !vec_push(&v, "_")) {
			vec_free(&v);
			return 1;
		}
		for (int i = 0; i < o->cmd_argc; ++i) {
			if (!vec_push(&v, o->cmd_argv[i])) {
				vec_free(&v);
				return 1;
			}
		}
		return exec_maybe_hold(&v, o->hold);
	}

	const char *rc_dir = getenv("XDG_RUNTIME_DIR");
	if (rc_dir == nullptr || rc_dir[0] == '\0')
		rc_dir = "/tmp";
	char rc_file[4200];
	bool has_rc = false;
	if (c64_format(rc_file, sizeof(rc_file), "%s/craft64-android-shrc.%" PRIuMAX, rc_dir,
					(uintmax_t)getpid())) {
		int fd = open(rc_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd >= 0) {
			static const char k_rc[] =
				"apk-run() {\n"
				"\tif [ $# -lt 1 ]; then\n"
				"\t\techo \"Usage: apk-run <app-id|file.apk>\" >&2\n"
				"\t\treturn 2\n"
				"\tfi\n"
				"\techo \"Launch Android APKs from the host shell via: craft64 app run <id> or craft64 app install <file.apk>\" >&2\n"
				"\treturn 0\n"
				"}\n";
			size_t rc_len = sizeof(k_rc) - 1u;
			ssize_t wn = write(fd, k_rc, rc_len);
			close(fd);
			if (wn == (ssize_t)rc_len) {
				(void)setenv("ENV", rc_file, 1);
				has_rc = true;
			} else {
				(void)unlink(rc_file);
			}
		}
	}
	pid_t pid = fork();
	if (pid < 0) {
		if (has_rc)
			(void)unlink(rc_file);
		vec_free(&v);
		return 1;
	}
	if (pid == 0) {
		(void)execvp(v.items[0], v.items);
		_exit(127);
	}
	int rc = wait_child_status(pid);
	if (has_rc)
		(void)unlink(rc_file);
	vec_free(&v);
	return rc;
}

static int run_darwin_shell(const sh_opts *o) {
	char c64[4096];
	bool has_c64 = resolve_craft64_bin(o->self_exe, c64, sizeof(c64));

	(void)setenv("CRAFT64_SHELL", "darwin", 1);
	(void)setenv("CRAFT64_DARWIN_PREFIX", o->prefix, 1);
	(void)setenv("HOMEBREW_PREFIX", o->prefix, 1);
	char cellar[4120];
	if (c64_format(cellar, sizeof(cellar), "%s/Cellar", o->prefix))
		(void)setenv("HOMEBREW_CELLAR", cellar, 1);
	(void)setenv("HOMEBREW_REPOSITORY", o->prefix, 1);

	const char *orig_path = getenv("PATH");
	char new_path[16384];
	(void)copy_str(new_path, sizeof(new_path), orig_path != nullptr ? orig_path : "/usr/bin:/bin");
	const char *home = getenv("HOME");
	char dirs[4][4120];
	size_t ndirs = 0;
	if (home != nullptr && home[0] != '\0') {
		if (c64_format(dirs[ndirs], sizeof(dirs[ndirs]), "%s/.local/bin", home) && is_dir(dirs[ndirs]))
			++ndirs;
		if (c64_format(dirs[ndirs], sizeof(dirs[ndirs]), "%s/Applications/darwin", home) &&
			is_dir(dirs[ndirs]))
			++ndirs;
	}
	if (c64_format(dirs[ndirs], sizeof(dirs[ndirs]), "%s/bin", o->prefix) && is_dir(dirs[ndirs]))
		++ndirs;
	if (c64_format(dirs[ndirs], sizeof(dirs[ndirs]), "%s/shims", o->prefix) && is_dir(dirs[ndirs]))
		++ndirs;
	for (size_t i = 0; i < ndirs; ++i) {
		char tmp[16384];
		if (c64_format(tmp, sizeof(tmp), "%s:%s", dirs[i], new_path))
			(void)copy_str(new_path, sizeof(new_path), tmp);
	}
	(void)setenv("PATH", new_path, 1);
	(void)setenv("PS1", "[craft64:darwin \\W]\\$ ", 1);

	arg_vec v = {0};
	if (o->has_opt_cmd) {
		if (!vec_push(&v, "bash") || !vec_push(&v, "-c") || !vec_push(&v, o->opt_cmd)) {
			vec_free(&v);
			return 1;
		}
		return exec_maybe_hold(&v, o->hold);
	}
	if (o->cmd_argc > 0) {
		const char *cmd = o->cmd_argv[0];
		char target[4200];
		target[0] = '\0';
		if (strchr(cmd, '/') != nullptr) {
			(void)copy_str(target, sizeof(target), cmd);
		} else {
			char search[3][4120];
			size_t ns = 0;
			if (home != nullptr && home[0] != '\0' &&
				c64_format(search[ns], sizeof(search[ns]), "%s/Applications/darwin", home))
				++ns;
			if (c64_format(search[ns], sizeof(search[ns]), "%s/bin", o->prefix))
				++ns;
			if (c64_format(search[ns], sizeof(search[ns]), "%s/sbin", o->prefix))
				++ns;
			for (size_t i = 0; i < ns; ++i) {
				char cand[4200];
				if (c64_format(cand, sizeof(cand), "%s/%s", search[i], cmd) && is_exec_file(cand) &&
					is_macho_file(cand)) {
					(void)copy_str(target, sizeof(target), cand);
					break;
				}
			}
		}
		if (target[0] != '\0' && is_macho_file(target)) {
			if (!has_c64) {
				fprintf(stderr, "craft64 shell: craft64 binary not found\n");
				return 12;
			}
			if (!vec_push(&v, c64) || !vec_push(&v, "--desktop") || !vec_push(&v, "--") ||
				!vec_push(&v, target)) {
				vec_free(&v);
				return 1;
			}
			for (int i = 1; i < o->cmd_argc; ++i) {
				if (!vec_push(&v, o->cmd_argv[i])) {
					vec_free(&v);
					return 1;
				}
			}
			return exec_maybe_hold(&v, o->hold);
		}
		if (!vec_push(&v, "bash") || !vec_push(&v, "-c") || !vec_push(&v, "exec \"$@\"") ||
			!vec_push(&v, "_")) {
			vec_free(&v);
			return 1;
		}
		for (int i = 0; i < o->cmd_argc; ++i) {
			if (!vec_push(&v, o->cmd_argv[i])) {
				vec_free(&v);
				return 1;
			}
		}
		return exec_maybe_hold(&v, o->hold);
	}
	if (!vec_push(&v, "bash") || !vec_push(&v, "-i")) {
		vec_free(&v);
		return 1;
	}
	return exec_maybe_hold(&v, false);
}

static int run_container_shell(const sh_opts *o) {
	if (!c64_cli_binfmt_container_ready()) {
		fprintf(stderr,
				"craft64 shell: binfmt_misc is not container-ready. "
				"Run: sudo craft64 binfmt register --static --systemd\n");
		return 12;
	}

	/* Never leak host desktop rootfs into OCI containers. */
	(void)unsetenv("CRAFT64_ROOTFS");

	char backend[64];
	(void)copy_str(backend, sizeof(backend), o->backend);
	char tool_path[4096];
	if (strcmp(backend, "auto") == 0) {
		static const char *const k_order[4] = {"podman", "docker", "nerdctl", "distrobox"};
		bool picked = false;
		for (size_t i = 0; i < 4u; ++i) {
			if (find_in_path(k_order[i], tool_path, sizeof(tool_path))) {
				(void)copy_str(backend, sizeof(backend), k_order[i]);
				picked = true;
				break;
			}
		}
		if (!picked) {
			fprintf(stderr,
					"craft64 shell: no supported container engine found in PATH "
					"(tried podman, docker, nerdctl, distrobox)\n");
			return 12;
		}
	}

	const char *tty_flag = nullptr;
	if (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))
		tty_flag = "-it";
	else if (!isatty(STDIN_FILENO))
		tty_flag = "-i";

	arg_vec cmd_vec = {0};
	if (o->has_opt_cmd) {
		if (!vec_push(&cmd_vec, "/bin/sh") || !vec_push(&cmd_vec, "-c") ||
			!vec_push(&cmd_vec, o->opt_cmd)) {
			vec_free(&cmd_vec);
			return 1;
		}
	} else {
		for (int i = 0; i < o->cmd_argc; ++i) {
			if (!vec_push(&cmd_vec, o->cmd_argv[i])) {
				vec_free(&cmd_vec);
				return 1;
			}
		}
	}

	arg_vec v = {0};
	if (strcmp(backend, "podman") == 0) {
		if (!find_in_path("podman", tool_path, sizeof(tool_path))) {
			fprintf(stderr, "craft64 shell: podman not found\n");
			vec_free(&cmd_vec);
			return 12;
		}
		bool attach = false;
		if (!o->ephemeral) {
			char name_buf[256];
			(void)copy_str(name_buf, sizeof(name_buf), o->name);
			char p_cmd[] = "podman";
			char p_sub[] = "container";
			char p_act[] = "exists";
			char *probe[] = {p_cmd, p_sub, p_act, name_buf, nullptr};
			int prc = 1;
			if (run_capture(probe, nullptr, 0, &prc) && prc == 0)
				attach = true;
		}
		if (!vec_push(&v, "podman") || !vec_push(&v, attach ? "exec" : "run")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (!attach && !vec_push(&v, "--rm")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (tty_flag != nullptr && !vec_push(&v, tty_flag)) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (attach) {
			if (!vec_push(&v, o->name)) {
				vec_free(&v);
				vec_free(&cmd_vec);
				return 1;
			}
		} else {
			if (!vec_push(&v, "--arch") || !vec_push(&v, "arm64") || !vec_push(&v, o->image)) {
				vec_free(&v);
				vec_free(&cmd_vec);
				return 1;
			}
		}
		if (cmd_vec.count > 0) {
			for (size_t i = 0; i < cmd_vec.count; ++i) {
				if (!vec_push(&v, cmd_vec.items[i])) {
					vec_free(&v);
					vec_free(&cmd_vec);
					return 1;
				}
			}
		} else if (!vec_push(&v, "/bin/sh")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		vec_free(&cmd_vec);
		return exec_maybe_hold(&v, false);
	}

	if (strcmp(backend, "docker") == 0 || strcmp(backend, "nerdctl") == 0) {
		if (!find_in_path(backend, tool_path, sizeof(tool_path))) {
			fprintf(stderr, "craft64 shell: %s not found\n", backend);
			vec_free(&cmd_vec);
			return 12;
		}
		bool attach = false;
		if (!o->ephemeral) {
			char name_buf[256];
			(void)copy_str(name_buf, sizeof(name_buf), o->name);
			char s_sub[] = "container";
			char s_act[] = "inspect";
			char s_fmt_flag[] = "--format";
			char s_fmt[] = "{{.State.Running}}";
			char *probe[] = {backend, s_sub, s_act, s_fmt_flag, s_fmt, name_buf, nullptr};
			char state[64];
			int prc = 1;
			if (run_capture(probe, state, sizeof(state), &prc) && prc == 0) {
				if (strcmp(state, "true") != 0) {
					char s_start[] = "start";
					char *start_argv[] = {backend, s_start, name_buf, nullptr};
					int src = 1;
					if (!run_capture(start_argv, nullptr, 0, &src) || src != 0) {
						vec_free(&cmd_vec);
						return src != 0 ? src : 1;
					}
				}
				attach = true;
			}
		}
		if (!vec_push(&v, backend) || !vec_push(&v, attach ? "exec" : "run")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (!attach && !vec_push(&v, "--rm")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (tty_flag != nullptr && !vec_push(&v, tty_flag)) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (attach) {
			if (!vec_push(&v, o->name)) {
				vec_free(&v);
				vec_free(&cmd_vec);
				return 1;
			}
		} else {
			if (!vec_push(&v, "--platform") || !vec_push(&v, "linux/arm64") ||
				!vec_push(&v, o->image)) {
				vec_free(&v);
				vec_free(&cmd_vec);
				return 1;
			}
		}
		if (cmd_vec.count > 0) {
			for (size_t i = 0; i < cmd_vec.count; ++i) {
				if (!vec_push(&v, cmd_vec.items[i])) {
					vec_free(&v);
					vec_free(&cmd_vec);
					return 1;
				}
			}
		} else if (!vec_push(&v, "/bin/sh")) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		vec_free(&cmd_vec);
		return exec_maybe_hold(&v, false);
	}

	if (strcmp(backend, "distrobox") == 0) {
		if (!find_in_path("distrobox", tool_path, sizeof(tool_path))) {
			fprintf(stderr, "craft64 shell: distrobox not found\n");
			vec_free(&cmd_vec);
			return 12;
		}
		if (!vec_push(&v, "distrobox") || !vec_push(&v, "enter") || !vec_push(&v, o->name)) {
			vec_free(&v);
			vec_free(&cmd_vec);
			return 1;
		}
		if (cmd_vec.count > 0) {
			if (!vec_push(&v, "--")) {
				vec_free(&v);
				vec_free(&cmd_vec);
				return 1;
			}
			for (size_t i = 0; i < cmd_vec.count; ++i) {
				if (!vec_push(&v, cmd_vec.items[i])) {
					vec_free(&v);
					vec_free(&cmd_vec);
					return 1;
				}
			}
		}
		vec_free(&cmd_vec);
		return exec_maybe_hold(&v, false);
	}

	fprintf(stderr,
			"craft64 shell: unsupported container backend '%s' "
			"(expected auto|podman|docker|nerdctl|distrobox)\n",
			backend);
	vec_free(&cmd_vec);
	return 2;
}

int c64_cli_cmd_shell(int argc, char **argv, const char *self_exe) {
	sh_opts o;
	memset(&o, 0, sizeof(o));
	o.env_kind = SH_ENV_LINUX;
	o.self_exe = self_exe;

	const char *env_prefix = getenv("CRAFT64_DARWIN_PREFIX");
	const char *home = getenv("HOME");
	if (env_prefix != nullptr && env_prefix[0] != '\0')
		(void)copy_str(o.prefix, sizeof(o.prefix), env_prefix);
	else if (home != nullptr && home[0] != '\0')
		(void)c64_format(o.prefix, sizeof(o.prefix), "%s/.brew-macos", home);
	else
		(void)copy_str(o.prefix, sizeof(o.prefix), ".brew-macos");

	const char *env_img = getenv("CRAFT64_CONTAINER_IMAGE");
	(void)copy_str(o.image, sizeof(o.image),
				(env_img != nullptr && env_img[0] != '\0') ? env_img : "alpine:latest");
	(void)copy_str(o.name, sizeof(o.name), "craft64-arm64");
	const char *env_be = getenv("CRAFT64_CONTAINER_BACKEND");
	(void)copy_str(o.backend, sizeof(o.backend),
				(env_be != nullptr && env_be[0] != '\0') ? env_be : "auto");

	int idx = 1;
	if (idx < argc && argv[idx] != nullptr) {
		if (strcmp(argv[idx], "linux") == 0) {
			o.env_kind = SH_ENV_LINUX;
			++idx;
		} else if (strcmp(argv[idx], "android") == 0) {
			o.env_kind = SH_ENV_ANDROID;
			++idx;
		} else if (strcmp(argv[idx], "darwin") == 0) {
			o.env_kind = SH_ENV_DARWIN;
			++idx;
		} else if (strcmp(argv[idx], "container") == 0) {
			o.env_kind = SH_ENV_CONTAINER;
			++idx;
		} else if (strcmp(argv[idx], "-h") == 0 || strcmp(argv[idx], "--help") == 0) {
			sh_usage(stdout);
			return 0;
		}
	}

	while (idx < argc) {
		const char *arg = argv[idx];
		if (strcmp(arg, "--") == 0) {
			++idx;
			o.cmd_argc = argc - idx;
			o.cmd_argv = argv + idx;
			break;
		}
		if (strcmp(arg, "-c") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for -c\n");
				return 2;
			}
			o.opt_cmd = argv[++idx];
			o.has_opt_cmd = true;
			++idx;
		} else if (strcmp(arg, "--rootfs") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --rootfs\n");
				return 2;
			}
			o.rootfs = argv[++idx];
			++idx;
		} else if (strcmp(arg, "--sandbox") == 0) {
			o.sandbox = true;
			++idx;
		} else if (strcmp(arg, "--prefix") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --prefix\n");
				return 2;
			}
			if (!copy_str(o.prefix, sizeof(o.prefix), argv[++idx])) {
				fprintf(stderr, "craft64 shell: --prefix too long\n");
				return 2;
			}
			++idx;
		} else if (strcmp(arg, "--image") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --image\n");
				return 2;
			}
			if (!copy_str(o.image, sizeof(o.image), argv[++idx])) {
				fprintf(stderr, "craft64 shell: --image too long\n");
				return 2;
			}
			++idx;
		} else if (strcmp(arg, "--name") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --name\n");
				return 2;
			}
			if (!copy_str(o.name, sizeof(o.name), argv[++idx])) {
				fprintf(stderr, "craft64 shell: --name too long\n");
				return 2;
			}
			++idx;
		} else if (strcmp(arg, "--backend") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --backend\n");
				return 2;
			}
			if (!copy_str(o.backend, sizeof(o.backend), argv[++idx])) {
				fprintf(stderr, "craft64 shell: --backend too long\n");
				return 2;
			}
			++idx;
		} else if (strcmp(arg, "--ephemeral") == 0) {
			o.ephemeral = true;
			++idx;
		} else if (strcmp(arg, "--terminal") == 0) {
			o.terminal = true;
			++idx;
		} else if (strcmp(arg, "--hold") == 0) {
			o.hold = true;
			++idx;
		} else if (strcmp(arg, "--gui") == 0) {
			o.gui = true;
			++idx;
		} else if (strcmp(arg, "--title") == 0) {
			if (idx + 1 >= argc) {
				fprintf(stderr, "craft64 shell: missing argument for --title\n");
				return 2;
			}
			o.title = argv[++idx];
			++idx;
		} else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
			sh_usage(stdout);
			return 0;
		} else if (arg[0] == '-') {
			fprintf(stderr, "craft64 shell: unknown option '%s'\n", arg);
			return 2;
		} else {
			o.cmd_argc = argc - idx;
			o.cmd_argv = argv + idx;
			break;
		}
	}

	if (o.terminal && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))) {
		static const char *const k_terms[6] = {
			"qterminal", "x-terminal-emulator", "xfce4-terminal",
			"lxterminal", "konsole", "xterm",
		};
		char term_path[4096];
		for (size_t i = 0; i < 6u; ++i) {
			if (!find_in_path(k_terms[i], term_path, sizeof(term_path)))
				continue;
			arg_vec v = {0};
			bool ok = vec_push(&v, term_path) && vec_push(&v, "-e") &&
				vec_push(&v, (self_exe != nullptr && self_exe[0] != '\0') ? self_exe : "craft64") &&
				vec_push(&v, "shell");
			bool stripped = false;
			for (int j = 1; ok && j < argc; ++j) {
				if (!stripped && strcmp(argv[j], "--terminal") == 0) {
					stripped = true;
					continue;
				}
				ok = vec_push(&v, argv[j]);
			}
			if (ok)
				(void)execv(term_path, v.items);
			vec_free(&v);
		}
	}

	if (o.gui)
		ensure_x11_display(o.title);

	switch (o.env_kind) {
	case SH_ENV_LINUX:
		return run_linux_shell(&o);
	case SH_ENV_ANDROID:
		return run_android_shell(&o);
	case SH_ENV_DARWIN:
		return run_darwin_shell(&o);
	case SH_ENV_CONTAINER:
		return run_container_shell(&o);
	}
	return 2;
}
