#ifndef C64_CLI_OPTIONS_H
#define C64_CLI_OPTIONS_H

#include "craft64/loader.h"
#include "os/linux/personality.h"
#include <stdio.h>

typedef enum { C64_CLI_RUN, C64_CLI_HELP, C64_CLI_VERSION } c64_cli_action;

/* Kernel-provided Linux binfmt_misc launch state (AT_FLAGS / AT_EXECFD). */
typedef struct {
	bool preserve_argv0;
	bool has_execfd;
	int execfd;
} c64_binfmt_context;

typedef struct {
	c64_run_config run;
	c64_image_config image;
	c64_cli_action action;
	int executor_fd, compiler_fd, image_fd;
	uint64_t executor_generation;
	const char *test_worker;
	const char *argv0;
	const char *error;
	const char *error_option;
	bool rootfs_disabled;
	bool binfmt_active;
	int rootfs_probe_errno;
	char **guest_argv;
	char **guest_environment;
	char **profile_owned;
	size_t profile_owned_count;
	char default_cache[4096], default_worker[4096], default_rootfs[4096];
} c64_cli_options;

/* argv/envp strings are borrowed. Keep out at a stable address and destroy it
	before reuse. available is the number of CPUs available to this process. */
[[nodiscard]] int c64_cli_parse(int argc, char *const argv[], char *const envp[],
								uint32_t available, c64_cli_options *out);
[[nodiscard]] int c64_cli_parse_binfmt(int argc, char *const argv[], char *const envp[],
										uint32_t available, const c64_binfmt_context *binfmt,
										c64_cli_options *out);
void c64_cli_options_destroy(c64_cli_options *options);
void c64_cli_usage(FILE *stream);
[[nodiscard]] const char *c64_cli_engine_name(c64_engine_mode mode);

typedef enum {
	C64_GUEST_UNKNOWN = 0,
	C64_GUEST_ELF_STATIC,
	C64_GUEST_ELF_GLIBC,
	C64_GUEST_ELF_MUSL,
	C64_GUEST_ELF_ANDROID,
	C64_GUEST_ELF_OTHER_DYN,
	C64_GUEST_MACHO
} c64_guest_abi;

typedef struct {
	c64_guest_abi abi;
	uint16_t elf_machine;
	char interp[C64_PATH_LIMIT];
} c64_guest_probe;

/* Resolve default paths without opening a channel or creating cache storage. */
void c64_cli_default_cache(c64_cli_options *options, const char *runtime);
[[nodiscard]] bool c64_cli_default_worker(c64_cli_options *options, const char *launcher);
void c64_cli_probe_binary(const c64_image_config *image, c64_guest_probe *out);
[[nodiscard]] bool c64_cli_default_rootfs_for(c64_cli_options *options, const char *launcher,
											const c64_guest_probe *probe);
[[nodiscard]] bool c64_cli_default_rootfs(c64_cli_options *options, const char *launcher);

#endif
