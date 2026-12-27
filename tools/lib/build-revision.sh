#!/bin/sh
# Run from the source root. A native RV64 install copies sources without .git.
set -eu
if [ "${CRAFT64_BUILD_REVISION+x}" = x ]; then
	rev=$CRAFT64_BUILD_REVISION
	[ -n "$rev" ] || exit 0
	hash=${rev%\*}
	case "$hash" in
		*[!0123456789abcdef]*) ;;
		????????????) printf '%s\n' "$rev"; exit 0 ;;
	esac
	echo 'CRAFT64_BUILD_REVISION must contain 12 lowercase hex digits and an optional *' >&2
	exit 1
fi

# Do not pick up a parent repository when building an extracted source tree.
if [ -e .git ] && head=$(git rev-parse --verify HEAD 2>/dev/null) &&
	changes=$(git --no-optional-locks status --porcelain --untracked-files=normal 2>/dev/null); then
	printf '%.12s%s\n' "$head" "${changes:+*}"
fi
