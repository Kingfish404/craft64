#ifndef C64_CLI_PROFILE_INI_H
#define C64_CLI_PROFILE_INI_H

#include "cli/options.h"

/* Lazy-load ${XDG_CACHE_HOME:-$HOME/.cache}/craft64/binfmt-profiles.ini
	when launched via binfmt_misc (or CRAFT64_BINFMT_PROFILE=1) and neither
	CRAFT64_PROFILE_APPLIED nor CRAFT64_APP is already set.
	Applies matched [exec-path] profile settings and sets CRAFT64_PROFILE_APPLIED
	and CRAFT64_APP so child execve() calls never double-inject.
	In craft64-static, profile_ini_static.c provides a no-op stub (0 I/O). */
bool c64_cli_apply_binfmt_profile(c64_cli_options *options);

#endif
