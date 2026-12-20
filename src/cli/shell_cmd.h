#ifndef C64_CLI_SHELL_CMD_H
#define C64_CLI_SHELL_CMD_H

/* Built-in implementation of `craft64 shell [linux|android|darwin|container] [options] ...`.
	argv[0] is "shell"; argv[1..] are environment, options, and optional command. */
[[nodiscard]] int c64_cli_cmd_shell(int argc, char **argv, const char *self_exe);

#endif
