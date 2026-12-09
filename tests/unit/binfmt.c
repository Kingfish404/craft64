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

void c64_test_binfmt(void) {
    binfmt_cli_modes();
    binfmt_program_fd_exec();
}
