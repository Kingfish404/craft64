#ifndef C64_CLI_SUBCMD_H
#define C64_CLI_SUBCMD_H

#include "cli/options.h"
#include <stdio.h>

/* Attempt Git-style subcommand dispatch (craft64 <subcmd> -> craft64-<subcmd>).
	Never returns on successful exec; returns false when argv should be parsed as
	a normal guest launch; sets *out_status and returns true if a known subcommand
	helper is missing or failed to exec. */
[[nodiscard]] bool c64_cli_try_subcmd(int argc, char **argv,
									const c64_binfmt_context *binfmt, int *out_status);
[[nodiscard]] bool c64_cli_is_subcmd(const char *name);
void c64_cli_subcmd_usage(FILE *stream);

#endif
