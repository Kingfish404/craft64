#include "cli/subcmd.h"

bool c64_cli_is_subcmd(const char *name) {
	(void)name;
	return false;
}

void c64_cli_subcmd_usage(FILE *stream) {
	(void)stream;
}

bool c64_cli_try_subcmd(int argc, char **argv, const c64_binfmt_context *binfmt, int *out_status) {
	(void)argc;
	(void)argv;
	(void)binfmt;
	(void)out_status;
	return false;
}
