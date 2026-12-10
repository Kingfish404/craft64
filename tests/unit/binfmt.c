#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "base/endian.h"
#include "cli/options.h"
#include "craft64/loader.h"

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

void c64_test_binfmt(void) {
    binfmt_cli_modes();
    binfmt_program_fd_exec();
    rootfs_user_discovery();
}
