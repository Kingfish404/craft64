#!/usr/bin/env bash
set -euo pipefail
cli=$1 guest=$2
shift 2
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
CRAFT64_JIT_REGION_DIAGNOSTICS=1 CRAFT64_JIT_HOT_MESH_DIAGNOSTICS=1 \
    CRAFT64_JIT_PERF_MAP=1 CRAFT64_JIT_PERF_DUMP=1 "$@" "$cli" --engine jit \
    --artifact-cache off --jit-pretranslate off -- "$guest" > "$tmp/out" 2>"$tmp/err" &
pid=$!
trap 'rm -rf -- "$tmp"; rm -f -- "/tmp/perf-$pid.map" /tmp/perf-"$pid"-*.bin' EXIT
wait "$pid"
printf 'hello\n' > "$tmp/expected"
cmp "$tmp/expected" "$tmp/out"
grep -Eq 'region_pc=0x[0-9a-f]+ candidates=[1-9].*status=ok' "$tmp/err"
grep -Eq 'mesh_pc=0x[0-9a-f]+ successors=' "$tmp/err"
map="/tmp/perf-$pid.map"
test -s "$map"
while read -r address length name; do
    [[ $name =~ ^craft64_[0-9a-f]+$ ]]
    [[ $(wc -c < "/tmp/perf-$pid-$address.bin") == "$((16#$length))" ]]
done < "$map"
echo 'Region and demand-edge diagnostics, perf map symbols and matching raw code lengths passed'
