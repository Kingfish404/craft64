#define _GNU_SOURCE
#include "test.h"
#include "core/base/endian.h"
#include "cli/options.h"
#include "cli/profile_ini.h"
#include "cli/subcmd.h"
#include "craft64/loader.h"
#include "os/linux/desktop/internal.h"

#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void binfmt_cli_modes(void) {
	c64_test_begin("binfmt_misc preserve-argv0, open-binary FD and environment precedence");
	c64_cli_options options;

	/* P flag: argv[1] is host ELF (even starting with '-'), argv[2] is guest argv[0]. */
	char *p_args[] = {"/usr/bin/craft64-static", "--guest-bin", "-sh", "-c", "echo hi"};
	char *env[] = {"CRAFT64_ROOTFS=/opt/arm64-sysroot", "CRAFT64_ENGINE=interp",
					"CRAFT64_JIT_PRETRANSLATE=aot", nullptr};
	c64_binfmt_context ctx = {.preserve_argv0 = true, .has_execfd = true, .execfd = 7};
	C64_REQUIRE(c64_cli_parse_binfmt((int)C64_COUNT(p_args), p_args, env, 4, &ctx, &options) == 0);
	C64_CHECK(options.binfmt_active);
	C64_CHECK(strcmp(options.image.program, "--guest-bin") == 0);
	C64_CHECK(options.image.use_program_fd && options.image.program_fd == 7);
	C64_CHECK(options.image.argc == 3 && strcmp(options.image.argv[0], "-sh") == 0);
	C64_CHECK(strcmp(options.image.argv[1], "-c") == 0 && strcmp(options.image.argv[2], "echo hi") == 0);
	C64_CHECK(strcmp(options.image.rootfs, "/opt/arm64-sysroot") == 0);
	C64_CHECK(options.run.engine == C64_ENGINE_INTERP &&
				options.run.pretranslate == C64_PRETRANSLATE_AOT);
	c64_cli_options_destroy(&options);

	/* O flag without P flag: argv[1] is both host program and guest argv[0], never parsed as option. */
	char *o_args[] = {"/usr/bin/craft64-static", "--help", "--version"};
	ctx = (c64_binfmt_context){.preserve_argv0 = false, .has_execfd = true, .execfd = 5};
	C64_REQUIRE(c64_cli_parse_binfmt((int)C64_COUNT(o_args), o_args, nullptr, 4, &ctx, &options) == 0);
	C64_CHECK(options.action == C64_CLI_RUN && options.binfmt_active);
	C64_CHECK(options.image.argc == 2 && strcmp(options.image.argv[0], "--help") == 0);
	C64_CHECK(strcmp(options.image.argv[1], "--version") == 0);
	c64_cli_options_destroy(&options);

	/* CLI options override CRAFT64_ROOTFS / CRAFT64_ENGINE / CRAFT64_JIT_PRETRANSLATE. */
	char *cli_args[] = {"craft64", "--engine", "auto", "--jit-pretranslate", "off",
						"--rootfs", "/explicit", "--argv0", "applet", "--", "/bin/host", "arg1"};
	C64_REQUIRE(c64_cli_parse((int)C64_COUNT(cli_args), cli_args, env, 4, &options) == 0);
	C64_CHECK(!options.binfmt_active);
	C64_CHECK(options.run.engine == C64_ENGINE_AUTO &&
				options.run.pretranslate == C64_PRETRANSLATE_OFF);
	C64_CHECK(strcmp(options.image.rootfs, "/explicit") == 0);
	C64_CHECK(strcmp(options.image.program, "/bin/host") == 0);
	C64_CHECK(options.image.argc == 2 && strcmp(options.image.argv[0], "applet") == 0 &&
				strcmp(options.image.argv[1], "arg1") == 0);
	c64_cli_options_destroy(&options);

	/* CRAFT64_ROOTFS=off disables auto-discovery; invalid CRAFT64_ENGINE returns usage error 2. */
	char *off_env[] = {"CRAFT64_ROOTFS=off", nullptr};
	char *simple[] = {"craft64", "guest"};
	C64_REQUIRE(c64_cli_parse(2, simple, off_env, 2, &options) == 0);
	C64_CHECK(options.rootfs_disabled && options.image.rootfs == nullptr);
	c64_cli_options_destroy(&options);

	char *bad_engine[] = {"CRAFT64_ENGINE=bogus", nullptr};
	C64_CHECK(c64_cli_parse(2, simple, bad_engine, 2, &options) == 2);
	char *bad_pre[] = {"CRAFT64_JIT_PRETRANSLATE=invalid", nullptr};
	C64_CHECK(c64_cli_parse(2, simple, bad_pre, 2, &options) == 2);

	/* CLI and binfmt default to full compatibility mode on Linux; --sandbox / CRAFT64_DESKTOP=0 opt out. */
	C64_REQUIRE(c64_cli_parse(2, simple, nullptr, 2, &options) == 0);
#ifdef __linux__
	C64_CHECK(options.run.desktop);
#else
	C64_CHECK(!options.run.desktop);
#endif
	c64_cli_options_destroy(&options);

	char *sandbox_args[] = {"craft64", "--sandbox", "guest"};
	C64_REQUIRE(c64_cli_parse(3, sandbox_args, nullptr, 2, &options) == 0);
	C64_CHECK(!options.run.desktop);
	c64_cli_options_destroy(&options);

	char *env_off[] = {"CRAFT64_DESKTOP=0", nullptr};
	C64_REQUIRE(c64_cli_parse(2, simple, env_off, 2, &options) == 0);
	C64_CHECK(!options.run.desktop);
	c64_cli_options_destroy(&options);

	char *env_false[] = {"CRAFT64_DESKTOP=false", nullptr};
	C64_REQUIRE(c64_cli_parse(2, simple, env_false, 2, &options) == 0);
	C64_CHECK(!options.run.desktop);
	c64_cli_options_destroy(&options);

	char *desktop_override[] = {"craft64", "--desktop", "guest"};
	C64_REQUIRE(c64_cli_parse(3, desktop_override, env_off, 2, &options) == 0);
	C64_CHECK(options.run.desktop);
	c64_cli_options_destroy(&options);

	/* Process executor automatically selects sandbox mode unless --desktop is explicitly set. */
	char *proc_exec[] = {"craft64", "--executor", "process", "guest"};
	C64_REQUIRE(c64_cli_parse(4, proc_exec, nullptr, 2, &options) == 0);
	C64_CHECK(!options.run.desktop);
	c64_cli_options_destroy(&options);

	char *proc_exec_desktop[] = {"craft64", "--desktop", "--executor", "process", "guest"};
	C64_REQUIRE(c64_cli_parse(5, proc_exec_desktop, nullptr, 2, &options) == 0);
	C64_CHECK(options.run.desktop);
	c64_cli_options_destroy(&options);
}

static void binfmt_program_fd_exec(void) {
	c64_test_begin("loader execution directly from unlinked AT_EXECFD descriptor");
	char tmpl[] = "/tmp/craft64-execfd-XXXXXX";
	int fd = mkstemp(tmpl);
	C64_REQUIRE(fd >= 0);
	/* Remove the directory entry immediately: loader must read strictly from program_fd. */
	C64_REQUIRE(unlink(tmpl) == 0);

	uint8_t elf[256] = {0};
	c64_test_elf_header(elf, 2, 0x4000c0, 1);
	c64_test_phdr(elf + 64, 1, 5, 0, 0x400000, sizeof(elf), sizeof(elf), 4096);
	/* mov x0, #55; mov x8, #93 (exit); svc #0 */
	const uint32_t code[] = {0xd28006e0u, 0xd2800ba8u, 0xd4000001u};
	for (size_t i = 0; i < C64_COUNT(code); ++i)
		c64_store_le32(elf + 0xc0 + 4 * i, code[i]);
	C64_REQUIRE(write(fd, elf, sizeof(elf)) == (ssize_t)sizeof(elf));
	/* Deliberately leave file offset at EOF so loader must rewind its dup. */
	char *args[] = {"preserved-name", nullptr};
	c64_image_config image = {
		.program = "/nonexistent/unlinked-path",
		.use_program_fd = true,
		.program_fd = fd,
		.argc = 1,
		.argv = args,
	};
	c64_run_config run = c64_run_config_default();
	run.engine = C64_ENGINE_INTERP;
	run.cache_mode = C64_CACHE_OFF;
	c64_loader *loader = nullptr;
	C64_REQUIRE(c64_loader_prepare(&image, &run, &loader) == C64_OK);
	close(fd);
	c64_run_report *report = nullptr;
	C64_REQUIRE(c64_loader_run(loader, &report) == C64_OK);
	c64_report_view view = c64_run_report_view(report);
	C64_CHECK(view.kind == C64_EXIT_PROCESS && view.process_status == 55);
	c64_run_report_destroy(report);
	c64_loader_destroy(loader);
}

static void rootfs_user_discovery(void) {
	c64_test_begin("default rootfs discovery probes XDG_DATA_HOME and HOME/Applications/desktop-rootfs");
	char dir[] = "/tmp/craft64-rootfs-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);
	char p1[128], p2[160], p3[192], ld[256];
	C64_REQUIRE(snprintf(p1, sizeof(p1), "%s/xdg", dir) > 0);
	C64_REQUIRE(snprintf(p2, sizeof(p2), "%s/xdg/craft64", dir) > 0);
	C64_REQUIRE(snprintf(p3, sizeof(p3), "%s/xdg/craft64/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/xdg/craft64/rootfs/lib", dir) > 0);
	C64_REQUIRE(mkdir(p1, 0700) == 0 && mkdir(p2, 0700) == 0 && mkdir(p3, 0700) == 0 &&
				mkdir(ld, 0700) == 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/xdg/craft64/rootfs/lib/ld-linux-aarch64.so.1", dir) > 0);
	int fd = open(ld, O_CREAT | O_WRONLY, 0600);
	C64_REQUIRE(fd >= 0);
	close(fd);

	const char *old_xdg = getenv("XDG_DATA_HOME");
	char *saved_xdg = old_xdg ? strdup(old_xdg) : nullptr;
	const char *old_home = getenv("HOME");
	char *saved_home = old_home ? strdup(old_home) : nullptr;

	C64_REQUIRE(setenv("XDG_DATA_HOME", p1, 1) == 0);
	C64_REQUIRE(setenv("HOME", dir, 1) == 0);
	c64_cli_options options = {0};
	C64_CHECK(c64_cli_default_rootfs(&options, "/nonexistent/craft64"));
	C64_CHECK(options.image.rootfs != nullptr && strcmp(options.image.rootfs, p3) == 0);

	C64_REQUIRE(unlink(ld) == 0);
	C64_REQUIRE(snprintf(p2, sizeof(p2), "%s/Applications", dir) > 0);
	C64_REQUIRE(snprintf(p3, sizeof(p3), "%s/Applications/desktop-rootfs", dir) > 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/Applications/desktop-rootfs/lib", dir) > 0);
	C64_REQUIRE(mkdir(p2, 0700) == 0 && mkdir(p3, 0700) == 0 && mkdir(ld, 0700) == 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/Applications/desktop-rootfs/lib/ld-linux-aarch64.so.1", dir) > 0);
	fd = open(ld, O_CREAT | O_WRONLY, 0600);
	C64_REQUIRE(fd >= 0);
	close(fd);

	options = (c64_cli_options){0};
	C64_CHECK(c64_cli_default_rootfs(&options, "/nonexistent/craft64"));
	C64_CHECK(options.image.rootfs != nullptr && strcmp(options.image.rootfs, p3) == 0);

	/* Verify musl loader (Alpine) is also recognized by rootfs auto-discovery. */
	C64_REQUIRE(unlink(ld) == 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/Applications/desktop-rootfs/lib/ld-musl-aarch64.so.1", dir) > 0);
	fd = open(ld, O_CREAT | O_WRONLY, 0600);
	C64_REQUIRE(fd >= 0);
	close(fd);
	options = (c64_cli_options){0};
	C64_CHECK(c64_cli_default_rootfs(&options, "/nonexistent/craft64"));
	C64_CHECK(options.image.rootfs != nullptr && strcmp(options.image.rootfs, p3) == 0);

	if (saved_xdg) {
		(void)setenv("XDG_DATA_HOME", saved_xdg, 1);
		free(saved_xdg);
	} else {
		(void)unsetenv("XDG_DATA_HOME");
	}
	if (saved_home) {
		(void)setenv("HOME", saved_home, 1);
		free(saved_home);
	} else {
		(void)unsetenv("HOME");
	}
	(void)unlink(ld);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/Applications/desktop-rootfs/lib", dir) > 0);
	(void)rmdir(ld);
	(void)rmdir(p3);
	(void)rmdir(p2);
	C64_REQUIRE(snprintf(p3, sizeof(p3), "%s/xdg/craft64/rootfs", dir) > 0);
	C64_REQUIRE(snprintf(ld, sizeof(ld), "%s/xdg/craft64/rootfs/lib", dir) > 0);
	(void)rmdir(ld);
	(void)rmdir(p3);
	C64_REQUIRE(snprintf(p2, sizeof(p2), "%s/xdg/craft64", dir) > 0);
	(void)rmdir(p2);
	(void)rmdir(p1);
	(void)rmdir(dir);
}

#ifdef __linux__
static const char *find_env_val(char *const env[], const char *key) {
	size_t klen = strlen(key);
	for (size_t i = 0; env && env[i]; ++i)
		if (strncmp(env[i], key, klen) == 0 && env[i][klen] == '=')
			return env[i] + klen + 1u;
	return nullptr;
}

static void write_fake_elf(const char *path, uint8_t cls, uint16_t machine) {
	uint8_t hdr[64] = {0};
	memcpy(hdr, ELFMAG, SELFMAG);
	hdr[EI_CLASS] = cls;
	hdr[EI_DATA] = ELFDATA2LSB;
	hdr[EI_VERSION] = EV_CURRENT;
	c64_store_le16(hdr + 16, ET_EXEC);
	c64_store_le16(hdr + 18, machine);
	int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0755);
	C64_REQUIRE(fd >= 0);
	C64_REQUIRE(write(fd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));
	close(fd);
}

static void x86_runner_dispatch_unit(void) {
	c64_test_begin("x86 runner CLI parsing, ELF classification, FEX match and env sanitization");
	c64_cli_options options;

	/* Env defaults + CLI overrides for --x86-64-runner, --i386-runner, --replace-fex. */
	char *simple[] = {"craft64", "guest"};
	char *renv[] = {"CRAFT64_X86_64_RUNNER=/usr/bin/felix86", "CRAFT64_I386_RUNNER=/usr/bin/box32",
					"CRAFT64_REPLACE_FEX=1", nullptr};
	C64_REQUIRE(c64_cli_parse(2, simple, renv, 2, &options) == 0);
	C64_CHECK(options.run.x86_64_runner && strcmp(options.run.x86_64_runner, "/usr/bin/felix86") == 0);
	C64_CHECK(options.run.i386_runner && strcmp(options.run.i386_runner, "/usr/bin/box32") == 0);
	C64_CHECK(options.run.replace_fex);
	c64_cli_options_destroy(&options);

	char *override_args[] = {"craft64", "--x86-64-runner", "/usr/bin/box64", "--i386-runner", "off",
							"guest"};
	C64_REQUIRE(c64_cli_parse((int)C64_COUNT(override_args), override_args, renv, 2, &options) == 0);
	C64_CHECK(options.run.x86_64_runner && strcmp(options.run.x86_64_runner, "/usr/bin/box64") == 0);
	C64_CHECK(options.run.i386_runner == nullptr);
	C64_CHECK(options.run.replace_fex);
	c64_cli_options_destroy(&options);

	char *cli_fex[] = {"craft64", "--x86-64-runner", "felix86", "--replace-fex", "guest"};
	char *fex_off[] = {"CRAFT64_REPLACE_FEX=0", nullptr};
	C64_REQUIRE(c64_cli_parse((int)C64_COUNT(cli_fex), cli_fex, fex_off, 2, &options) == 0);
	C64_CHECK(options.run.x86_64_runner && strcmp(options.run.x86_64_runner, "felix86") == 0);
	C64_CHECK(options.run.replace_fex);
	c64_cli_options_destroy(&options);

	/* ELF classification and FEX interception checks. */
	char dir[] = "/tmp/craft64-x86unit-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);
	char x64_path[160], i386_path[160], arm_path[160], script_path[160], rootfs_dir[160];
	C64_REQUIRE(snprintf(x64_path, sizeof(x64_path), "%s/game64", dir) > 0);
	C64_REQUIRE(snprintf(i386_path, sizeof(i386_path), "%s/game32", dir) > 0);
	C64_REQUIRE(snprintf(arm_path, sizeof(arm_path), "%s/helper_arm64", dir) > 0);
	C64_REQUIRE(snprintf(script_path, sizeof(script_path), "%s/launch.sh", dir) > 0);
	C64_REQUIRE(snprintf(rootfs_dir, sizeof(rootfs_dir), "%s/fex-rootfs", dir) > 0);
	C64_REQUIRE(mkdir(rootfs_dir, 0700) == 0);
	write_fake_elf(x64_path, ELFCLASS64, EM_X86_64);
	write_fake_elf(i386_path, ELFCLASS32, EM_386);
	write_fake_elf(arm_path, ELFCLASS64, EM_AARCH64);
	int sfd = open(script_path, O_CREAT | O_WRONLY | O_TRUNC, 0755);
	C64_REQUIRE(sfd >= 0);
	C64_REQUIRE(write(sfd, "#!/bin/sh\nexit 0\n", 17) == 17);
	close(sfd);

	int fd = open(x64_path, O_RDONLY);
	C64_REQUIRE(fd >= 0);
	C64_CHECK(c64_classify_elf_fd(fd) == C64_ELF_X86_64);
	close(fd);
	fd = open(i386_path, O_RDONLY);
	C64_REQUIRE(fd >= 0);
	C64_CHECK(c64_classify_elf_fd(fd) == C64_ELF_I386);
	close(fd);
	fd = open(arm_path, O_RDONLY);
	C64_REQUIRE(fd >= 0);
	C64_CHECK(c64_classify_elf_fd(fd) == C64_ELF_AARCH64);
	close(fd);
	fd = open(script_path, O_RDONLY);
	C64_REQUIRE(fd >= 0);
	C64_CHECK(c64_classify_elf_fd(fd) == C64_ELF_OTHER);
	close(fd);

	c64_process proc = {.rootfs_path = "/opt/arm64-sysroot",
						.x86_64_runner_path = "/usr/bin/felix86",
						.run = {.replace_fex = true}};
	size_t tidx = 0;
	c64_elf_arch farch = C64_ELF_OTHER;
	char resolved[C64_PATH_LIMIT] = {0};

	char *fex_interp_argv[] = {"FEXInterpreter", x64_path, "--windowed", nullptr};
	C64_CHECK(c64_x86_match_fex(&proc, "/opt/FEX/FEXInterpreter", fex_interp_argv, 3, &tidx, &farch,
								resolved));
	C64_CHECK(tidx == 1 && farch == C64_ELF_X86_64 && strcmp(resolved, x64_path) == 0);

	char *fex_loader_argv[] = {"FEX", "-c", "/tmp/cfg", "--", script_path, "arg1", nullptr};
	C64_CHECK(c64_x86_match_fex(&proc, "/opt/FEX/FEX", fex_loader_argv, 5, &tidx, &farch, resolved));
	C64_CHECK(tidx == 4 && farch == C64_ELF_X86_64 && strcmp(resolved, script_path) == 0);

	char *fex_ver_argv[] = {"FEX", "--version", nullptr};
	C64_CHECK(!c64_x86_match_fex(&proc, "/opt/FEX/FEX", fex_ver_argv, 2, &tidx, &farch, resolved));

	char *fex_arm_argv[] = {"FEXInterpreter", arm_path, nullptr};
	C64_CHECK(!c64_x86_match_fex(&proc, "/opt/FEX/FEXInterpreter", fex_arm_argv, 2, &tidx, &farch,
								resolved));

	/* Environment sanitization for box64 vs felix86. */
	char fex_rootfs_kv[192];
	C64_REQUIRE(snprintf(fex_rootfs_kv, sizeof(fex_rootfs_kv), "FEX_ROOTFS=%s", rootfs_dir) > 0);
	char *dirty_env[] = {
		"DISPLAY=:0",
		"LD_LIBRARY_PATH=/opt/arm64-sysroot/usr/lib:/usr/lib/aarch64-linux-gnu:/home/u/.local/share/Steam/steamrtarm64:/opt/game/lib64",
		"LD_PRELOAD=/home/u/.local/share/Steam/ubuntu12_64/gameoverlayrenderer.so",
		fex_rootfs_kv,
		nullptr
	};

	c64_x86_env box_env = {0};
	C64_REQUIRE(c64_x86_sanitize_env(&proc, "/usr/bin/box64", dirty_env, 4, false, &box_env) == 0);
	C64_CHECK(find_env_val(box_env.v, "LD_LIBRARY_PATH") == nullptr);
	C64_CHECK(find_env_val(box_env.v, "LD_PRELOAD") == nullptr);
	C64_CHECK(find_env_val(box_env.v, "CRAFT64_ORIG_LD_PRELOAD") != nullptr);
	const char *box_ld = find_env_val(box_env.v, "BOX64_LD_LIBRARY_PATH");
	C64_CHECK(box_ld != nullptr && strcmp(box_ld, "/opt/game/lib64") == 0);
	C64_CHECK(find_env_val(box_env.v, "DISPLAY") && strcmp(find_env_val(box_env.v, "DISPLAY"), ":0") == 0);
	c64_x86_env_destroy(&box_env);

	c64_x86_env felix_env = {0};
	C64_REQUIRE(c64_x86_sanitize_env(&proc, "/usr/bin/felix86", dirty_env, 4, true, &felix_env) == 0);
	const char *felix_ld = find_env_val(felix_env.v, "LD_LIBRARY_PATH");
	C64_CHECK(felix_ld != nullptr && strcmp(felix_ld, "/opt/game/lib64") == 0);
	C64_CHECK(find_env_val(felix_env.v, "LD_PRELOAD") == nullptr);
	const char *fr = find_env_val(felix_env.v, "FELIX86_ROOTFS");
	C64_CHECK(fr != nullptr && strcmp(fr, rootfs_dir) == 0);
	c64_x86_env_destroy(&felix_env);

	(void)unlink(x64_path);
	(void)unlink(i386_path);
	(void)unlink(arm_path);
	(void)unlink(script_path);
	(void)rmdir(rootfs_dir);
	(void)rmdir(dir);
}
#endif

static void subcmd_dispatch_unit(void) {
	c64_test_begin("fixed 3-subcommand table and skip rules");
	C64_CHECK(c64_cli_is_subcmd("app"));
	C64_CHECK(c64_cli_is_subcmd("shell"));
	C64_CHECK(c64_cli_is_subcmd("binfmt"));
	C64_CHECK(!c64_cli_is_subcmd("install"));
	C64_CHECK(!c64_cli_is_subcmd("unknown"));
	C64_CHECK(!c64_cli_is_subcmd(""));
	C64_CHECK(!c64_cli_is_subcmd(nullptr));

	int status = 0;
	char *app_argv[] = {"/nonexistent/craft64", "app", "list"};
	c64_binfmt_context bf = {.preserve_argv0 = true, .has_execfd = false, .execfd = -1};
	C64_CHECK(!c64_cli_try_subcmd(3, app_argv, &bf, &status));

	char *path_argv[] = {"/nonexistent/craft64", "./app"};
	C64_CHECK(!c64_cli_try_subcmd(2, path_argv, nullptr, &status));

	char *opt_argv[] = {"/nonexistent/craft64", "--help"};
	C64_CHECK(!c64_cli_try_subcmd(2, opt_argv, nullptr, &status));

	const char *old_no = getenv("CRAFT64_NO_SUBCMD");
	char *saved_no = old_no ? strdup(old_no) : nullptr;
	C64_REQUIRE(setenv("CRAFT64_NO_SUBCMD", "1", 1) == 0);
	C64_CHECK(!c64_cli_try_subcmd(3, app_argv, nullptr, &status));
	if (saved_no) {
		(void)setenv("CRAFT64_NO_SUBCMD", saved_no, 1);
		free(saved_no);
	} else {
		(void)unsetenv("CRAFT64_NO_SUBCMD");
	}
}

static void probe_and_android_symlink_rootfs(void) {
	c64_test_begin("unified program_fd binary probe, static ELF non-glibc and Android symlink rootfs");
	char dir[] = "/tmp/craft64-probe-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);

	/* 1. Static ELF via program_fd with offset at EOF -> C64_GUEST_ELF_STATIC. */
	char static_elf[192];
	C64_REQUIRE(snprintf(static_elf, sizeof(static_elf), "%s/static.elf", dir) > 0);
	uint8_t sbuf[128] = {0};
	c64_test_elf_header(sbuf, 2, 0x400080, 1);
	c64_test_phdr(sbuf + 64, 1, 5, 0, 0x400000, sizeof(sbuf), sizeof(sbuf), 4096);
	int fd = open(static_elf, O_CREAT | O_RDWR | O_TRUNC, 0700);
	C64_REQUIRE(fd >= 0);
	C64_REQUIRE(write(fd, sbuf, sizeof(sbuf)) == (ssize_t)sizeof(sbuf));
	c64_image_config img = {.use_program_fd = true, .program_fd = fd};
	c64_guest_probe sp = c64_cli_probe_binary(&img);
	C64_CHECK(sp.abi == C64_GUEST_ELF_STATIC && sp.interp[0] == '\0');
	close(fd);

	c64_cli_options opts = {0};
	C64_CHECK(!c64_cli_default_rootfs_for(&opts, "/nonexistent/craft64", &sp));
	C64_CHECK(opts.image.rootfs == nullptr);
	opts = (c64_cli_options){.binfmt_active = true};
	C64_CHECK(c64_cli_default_rootfs_for(&opts, "/nonexistent/craft64", &sp));
	C64_CHECK(opts.image.rootfs != nullptr && strcmp(opts.image.rootfs, "/") == 0);

	/* 2. Android ELF with PT_INTERP=/system/bin/linker64 + guest absolute symlink inside android-rootfs. */
	char android_elf[192];
	C64_REQUIRE(snprintf(android_elf, sizeof(android_elf), "%s/android.elf", dir) > 0);
	uint8_t abuf[256] = {0};
	const char interp[] = "/system/bin/linker64";
	c64_test_elf_header(abuf, 2, 0x4000c0, 1);
	c64_test_phdr(abuf + 64, 3, 4, 128, 0, sizeof(interp), sizeof(interp), 1); /* PT_INTERP */
	memcpy(abuf + 128, interp, sizeof(interp));
	fd = open(android_elf, O_CREAT | O_RDWR | O_TRUNC, 0700);
	C64_REQUIRE(fd >= 0);
	C64_REQUIRE(write(fd, abuf, sizeof(abuf)) == (ssize_t)sizeof(abuf));
	close(fd);

	c64_image_config aimg = {.program = android_elf};
	c64_guest_probe ap = c64_cli_probe_binary(&aimg);
	C64_CHECK(ap.abi == C64_GUEST_ELF_ANDROID && strcmp(ap.interp, interp) == 0);

	/* Construct android-rootfs with /system/bin/linker64 -> /apex/com.android.runtime/bin/linker64. */
	char aroot[192], p_sys[224], p_sysbin[224], p_apex[224], p_rt[256], p_rtbin[256], p_real[288], p_link[288];
	C64_REQUIRE(snprintf(aroot, sizeof(aroot), "%s/android-rootfs", dir) > 0);
	C64_REQUIRE(snprintf(p_sys, sizeof(p_sys), "%s/system", aroot) > 0);
	C64_REQUIRE(snprintf(p_sysbin, sizeof(p_sysbin), "%s/system/bin", aroot) > 0);
	C64_REQUIRE(snprintf(p_apex, sizeof(p_apex), "%s/apex", aroot) > 0);
	C64_REQUIRE(snprintf(p_rt, sizeof(p_rt), "%s/apex/com.android.runtime", aroot) > 0);
	C64_REQUIRE(snprintf(p_rtbin, sizeof(p_rtbin), "%s/apex/com.android.runtime/bin", aroot) > 0);
	C64_REQUIRE(snprintf(p_real, sizeof(p_real), "%s/apex/com.android.runtime/bin/linker64", aroot) > 0);
	C64_REQUIRE(snprintf(p_link, sizeof(p_link), "%s/system/bin/linker64", aroot) > 0);
	C64_REQUIRE(mkdir(aroot, 0700) == 0 && mkdir(p_sys, 0700) == 0 && mkdir(p_sysbin, 0700) == 0 &&
				mkdir(p_apex, 0700) == 0 && mkdir(p_rt, 0700) == 0 && mkdir(p_rtbin, 0700) == 0);
	fd = open(p_real, O_CREAT | O_WRONLY, 0600);
	C64_REQUIRE(fd >= 0);
	close(fd);
	C64_REQUIRE(symlink("/apex/com.android.runtime/bin/linker64", p_link) == 0);

	const char *old_ar = getenv("CRAFT64_ANDROID_ROOTFS");
	char *saved_ar = old_ar ? strdup(old_ar) : nullptr;
	C64_REQUIRE(setenv("CRAFT64_ANDROID_ROOTFS", aroot, 1) == 0);
	opts = (c64_cli_options){0};
	C64_CHECK(c64_cli_default_rootfs_for(&opts, "/nonexistent/craft64", &ap));
	C64_CHECK(opts.image.rootfs != nullptr && strcmp(opts.image.rootfs, aroot) == 0);
	if (saved_ar) {
		(void)setenv("CRAFT64_ANDROID_ROOTFS", saved_ar, 1);
		free(saved_ar);
	} else {
		(void)unsetenv("CRAFT64_ANDROID_ROOTFS");
	}

	/* 3. Mach-O probe via program_fd (when Darwin enabled). */
	char macho_file[192];
	C64_REQUIRE(snprintf(macho_file, sizeof(macho_file), "%s/hello.macho", dir) > 0);
	const uint8_t mhdr[8] = {0xcfu, 0xfau, 0xedu, 0xfeu, 0x0cu, 0x00u, 0x00u, 0x01u};
	fd = open(macho_file, O_CREAT | O_RDWR | O_TRUNC, 0700);
	C64_REQUIRE(fd >= 0);
	C64_REQUIRE(write(fd, mhdr, sizeof(mhdr)) == (ssize_t)sizeof(mhdr));
	c64_image_config mimg = {.use_program_fd = true, .program_fd = fd};
	c64_guest_probe mp = c64_cli_probe_binary(&mimg);
#if defined(C64_ENABLE_DARWIN) && C64_ENABLE_DARWIN
	C64_CHECK(mp.abi == C64_GUEST_MACHO);
	opts = (c64_cli_options){0};
	C64_CHECK(!c64_cli_default_rootfs_for(&opts, "/nonexistent/craft64", &mp));
#else
	C64_CHECK(mp.abi == C64_GUEST_UNKNOWN);
#endif
	close(fd);

	(void)unlink(macho_file);
	(void)unlink(p_link);
	(void)unlink(p_real);
	(void)rmdir(p_rtbin);
	(void)rmdir(p_rt);
	(void)rmdir(p_apex);
	(void)rmdir(p_sysbin);
	(void)rmdir(p_sys);
	(void)rmdir(aroot);
	(void)unlink(android_elf);
	(void)unlink(static_elf);
	(void)rmdir(dir);
}

static void binfmt_profile_ini_unit(void) {
	c64_test_begin("lazy binfmt-profiles.ini applies env/args once and skips when applied");
	char dir[] = "/tmp/craft64-prof-XXXXXX";
	C64_REQUIRE(mkdtemp(dir) != nullptr);
	char bin_path[192], ini_path[192], rfs_path[192];
	C64_REQUIRE(snprintf(bin_path, sizeof(bin_path), "%s/demo-app", dir) > 0);
	C64_REQUIRE(snprintf(ini_path, sizeof(ini_path), "%s/binfmt-profiles.ini", dir) > 0);
	C64_REQUIRE(snprintf(rfs_path, sizeof(rfs_path), "%s/rfs", dir) > 0);
	C64_REQUIRE(mkdir(rfs_path, 0700) == 0);
	write_fake_elf(bin_path, ELFCLASS64, EM_AARCH64);

	char real_bin[PATH_MAX];
	C64_REQUIRE(realpath(bin_path, real_bin) != nullptr);
	FILE *fp = fopen(ini_path, "w");
	C64_REQUIRE(fp != nullptr);
	fprintf(fp, "# generated\n[%s]\nid=demo-app\ndesktop=1\nrootfs=%s\nunset=C64_PROF_DROP\n"
				"env=C64_PROF_SET=hello\narg=--no-sandbox\narg=--gtk-version=3\n",
			real_bin, rfs_path);
	fclose(fp);

	const char *old_prof = getenv("CRAFT64_BINFMT_PROFILES");
	char *saved_prof = old_prof ? strdup(old_prof) : nullptr;
	C64_REQUIRE(setenv("CRAFT64_BINFMT_PROFILES", ini_path, 1) == 0);
	C64_REQUIRE(setenv("C64_PROF_DROP", "gone", 1) == 0);
	(void)unsetenv("CRAFT64_PROFILE_APPLIED");
	(void)unsetenv("CRAFT64_APP");
	(void)unsetenv("CRAFT64_BINFMT_PROFILE");
	(void)unsetenv("C64_PROF_SET");

	/* Non-binfmt launch must skip profile loading unless CRAFT64_BINFMT_PROFILE=1. */
	char *normal_argv[] = {"craft64", bin_path, "user-arg"};
	char *empty_env[] = {nullptr};
	c64_cli_options opts;
	C64_REQUIRE(c64_cli_parse(3, normal_argv, empty_env, 2, &opts) == 0);
	C64_CHECK(!c64_cli_apply_binfmt_profile(&opts));
	C64_CHECK(getenv("C64_PROF_SET") == nullptr);
	C64_REQUIRE(setenv("CRAFT64_BINFMT_PROFILE", "1", 1) == 0);
	C64_CHECK(c64_cli_apply_binfmt_profile(&opts));
	C64_CHECK(getenv("C64_PROF_SET") && strcmp(getenv("C64_PROF_SET"), "hello") == 0);
	C64_CHECK(getenv("CRAFT64_PROFILE_APPLIED") && strcmp(getenv("CRAFT64_PROFILE_APPLIED"), "demo-app") == 0);
	c64_cli_options_destroy(&opts);
	(void)unsetenv("CRAFT64_BINFMT_PROFILE");
	(void)unsetenv("CRAFT64_PROFILE_APPLIED");
	(void)unsetenv("CRAFT64_APP");
	(void)unsetenv("C64_PROF_SET");
	C64_REQUIRE(setenv("C64_PROF_DROP", "gone", 1) == 0);

	/* Binfmt launch matches [real_bin], injects args before user-arg, sets env & guard. */
	c64_binfmt_context bf = {.preserve_argv0 = true};
	char *bf_argv[] = {"craft64", bin_path, "demo-app", "user-arg"};
	C64_REQUIRE(c64_cli_parse_binfmt(4, bf_argv, empty_env, 2, &bf, &opts) == 0);
	C64_CHECK(c64_cli_apply_binfmt_profile(&opts));
	C64_CHECK(opts.image.rootfs != nullptr && strcmp(opts.image.rootfs, rfs_path) == 0);
	C64_CHECK(opts.image.argc == 4);
	C64_CHECK(strcmp(opts.image.argv[0], "demo-app") == 0);
	C64_CHECK(strcmp(opts.image.argv[1], "--no-sandbox") == 0);
	C64_CHECK(strcmp(opts.image.argv[2], "--gtk-version=3") == 0);
	C64_CHECK(strcmp(opts.image.argv[3], "user-arg") == 0);
	C64_CHECK(getenv("C64_PROF_DROP") == nullptr);
	C64_CHECK(getenv("C64_PROF_SET") && strcmp(getenv("C64_PROF_SET"), "hello") == 0);
	C64_CHECK(getenv("CRAFT64_PROFILE_APPLIED") && strcmp(getenv("CRAFT64_PROFILE_APPLIED"), "demo-app") == 0);
	C64_CHECK(getenv("CRAFT64_APP") && strcmp(getenv("CRAFT64_APP"), "demo-app") == 0);
	/* Second call in same tree must NOT double-inject. */
	C64_CHECK(!c64_cli_apply_binfmt_profile(&opts));
	C64_CHECK(opts.image.argc == 4);
	c64_cli_options_destroy(&opts);

	(void)unsetenv("CRAFT64_PROFILE_APPLIED");
	(void)unsetenv("CRAFT64_APP");
	(void)unsetenv("C64_PROF_SET");
	(void)unsetenv("C64_PROF_DROP");
	if (saved_prof) {
		(void)setenv("CRAFT64_BINFMT_PROFILES", saved_prof, 1);
		free(saved_prof);
	} else {
		(void)unsetenv("CRAFT64_BINFMT_PROFILES");
	}
	(void)unlink(ini_path);
	(void)unlink(bin_path);
	(void)rmdir(rfs_path);
	(void)rmdir(dir);
}

void c64_test_binfmt(void) {
	binfmt_cli_modes();
	binfmt_program_fd_exec();
	rootfs_user_discovery();
	subcmd_dispatch_unit();
	probe_and_android_symlink_rootfs();
	binfmt_profile_ini_unit();
#ifdef __linux__
	x86_runner_dispatch_unit();
#endif
}
