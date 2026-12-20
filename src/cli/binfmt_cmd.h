#ifndef C64_CLI_BINFMT_CMD_H
#define C64_CLI_BINFMT_CMD_H

/* Built-in implementation of `craft64 binfmt <command> [options]`.
	argv[0] is "binfmt"; argv[1..] are command and options. */
[[nodiscard]] int c64_cli_cmd_binfmt(int argc, char **argv, const char *self_exe);

/* Check whether Linux binfmt_misc is strictly container-ready (global enabled,
	entry enabled, valid 20-byte AArch64 ELF magic/mask, F flag, static ELF). */
[[nodiscard]] bool c64_cli_binfmt_container_ready(void);

#endif
