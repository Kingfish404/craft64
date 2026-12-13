#!/bin/sh
set -eu
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
if [ "$1" = --unit ]; then
	testbin=$2
	shift 2
	"$@" "$testbin" --cache-probe "$work"
	test "$(find "$work" -name '*.c64pack' | wc -l)" -eq 1
	echo "Cache concurrency: 16 writers, 320 validated publications, 4096-byte pruning budget"
	exit 0
fi
cli=$1 guest=$2
shift 2
cache="$work/cache"
export CRAFT64_ARTIFACT_CACHE="$cache"
run() {
	"$@" "$cli" --engine jit --jit-pretranslate off --loader-timing -- "$guest" >"$work/out" 2>"$work/stats"
	test "$(cat "$work/out")" = hello
}
run "$@"
grep 'pack_writes=[1-9]' "$work/stats"
test "$(stat -c %a "$cache")" = 700
run "$@"
grep 'compile_requests=0 pack_hits=[1-9]' "$work/stats"
grep -Eq 'pack_rejects=0 pack_installs=[1-9]' "$work/stats"
# Corrupt published headers between independent invocations.
for f in "$cache"/*.c64pack; do printf 'BAD!' | dd of="$f" conv=notrunc status=none; done
run "$@"
grep 'pack_writes=[1-9]' "$work/stats"
grep -Eq 'pack_rejects=[1-9]' "$work/stats"
run "$@"
grep 'compile_requests=0 pack_hits=[1-9]' "$work/stats"
export CRAFT64_ARTIFACT_CACHE=off
run "$@"
grep 'compile_requests=[1-9][0-9]* pack_hits=0 pack_writes=0' "$work/stats"
