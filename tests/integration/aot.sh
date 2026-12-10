#!/bin/sh
set -eu
cli=$1 worker=$2 dynamic=$3 rootfs=$4
shift 4
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
# Each fresh context must observe the initializer. Only the final run writes stdout.
cat >"$work/program.s" <<'ASM'
.text
.global _start
.type _start,%function
_start:
    bl increment
    mov x0,#1
    mov x2,#1
    mov x8,#64
    svc #0
.type finish,%function
finish:
    mov x0,#0
    mov x8,#93
    svc #0
.type increment,%function
increment:
    adrp x1,value
    add x1,x1,:lo12:value
    ldrb w3,[x1]
    add w3,w3,#1
    strb w3,[x1]
    ret
.type unused,%function
unused:
    add x0,x0,#9
    ret
.data
value: .byte 64
ASM
"${AARCH64_AS:-aarch64-linux-gnu-as}" "$work/program.s" -o "$work/program.o"
"${AARCH64_LD:-aarch64-linux-gnu-ld}" --build-id=none "$work/program.o" -o "$work/program"
run() (
    cache=$1 compiler=$2 workers=$3 executor=$4 repeat=$5
    shift 5
    if [ "$compiler" = process ]; then set -- "$@" "$cli" --compiler-worker "$worker"; else set -- "$@" "$cli"; fi
    "$@" --sandbox --engine jit --compiler "$compiler" --compiler-workers "$workers" --executor "$executor" \
        --artifact-cache "$cache" --jit-pretranslate aot --loader-repeat "$repeat" --loader-timing \
        -- "$work/program" >"$work/stdout" 2>"$work/timing" || { cat "$work/timing" >&2; exit 1; }
    test "$(cat "$work/stdout")" = A && test "$(wc -c <"$work/stdout")" -eq 1
)
for workers in 1 2 8; do
    for compiler in local process; do
        cache="$work/$compiler-$workers"
        run "$cache" "$compiler" "$workers" local 1 "$@"
        grep -Eq 'aot_requests=[1-9][0-9]* aot_index_hits=0 aot_installs=[1-9]' "$work/timing"
        setfile=$(find "$cache" -name '*.c64aot')
        if [ "$workers/$compiler" = 1/local ]; then
            cp "$setfile" "$work/expected"
            printf 'AOT cold '; cat "$work/timing"
        else
            cmp "$work/expected" "$setfile"
        fi
    done
done
cache="$work/local-1"
for executor in local process; do
    run "$cache" process 2 "$executor" 3 "$@"
    grep -Eq 'loader_run=1 .*compile_requests=0 .*aot_requests=0 aot_index_hits=1 aot_installs=[1-9]' "$work/timing"
    test "$(grep -c 'compile_requests=0 ' "$work/timing")" -eq 3
    awk '/loader_run=1 / {
        for (i=1;i<=NF;++i) {
            split($i,a,"=")
            if (a[1]=="aot_index_entries") planned=a[2]+0
            if (a[1]=="aot_installs") used=a[2]+0
        }
        if (!(0 < used && used < planned)) exit 1
    }' "$work/timing"
    if [ "$executor" = local ]; then grep -Eq 'loader_run=3 .*aot_installs=0 ' "$work/timing"; fi
    printf 'AOT fresh/warm executor=%s\n' "$executor"; cat "$work/timing"
done
# Damage the first executable member, leaving its index and signature intact.
bundle=$(find "$cache" -name '*.c64aot')
python3 - "$bundle" <<'PY'
import struct, sys
with open(sys.argv[1], 'r+b') as f:
    f.seek(80 + 8)
    offset, = struct.unpack('<I', f.read(4))
    f.seek(offset)
    f.write(b'BAD!')
PY
run "$cache" local 1 local 1 "$@"
grep -Eq 'compile_requests=[1-9]' "$work/timing"
run "$cache" local 2 local 1 "$@"
grep -Eq 'aot_requests=[1-9]' "$work/timing"
cmp "$work/expected" "$bundle"
run off local 2 process 3 "$@"
test "$(grep -c 'aot_requests=0 ' "$work/timing")" -eq 2
printf 'abi ok\n' >"$work/abi.out"
for pass in cold fresh; do
    "$@" "$cli" --engine jit --compiler-workers 4 --artifact-cache "$work/dynamic" --jit-pretranslate aot \
        --loader-timing --max-instructions 2000000 --rootfs "$rootfs" -- "$dynamic" \
        >"$work/stdout" 2>"$work/timing" || { cat "$work/timing" >&2; exit 1; }
    cmp "$work/abi.out" "$work/stdout"
    grep -qx 'abi stderr' "$work/timing"
    printf 'Dynamic AOT %s\n' "$pass"
    cat "$work/timing"
    if [ "$pass" = cold ]; then
        grep -Eq 'aot_requests=[1-9][0-9]* aot_index_hits=0 aot_installs=[1-9]' "$work/timing"
    else
        grep -Eq 'compile_requests=0 pack_hits=[1-9][0-9]* pack_writes=0 aot_requests=0 aot_index_hits=1 aot_installs=[1-9]' "$work/timing"
    fi
done
echo "AOT: 6 byte-identical bundles, lazy installation, repaired corruption, isolated repeats and dynamic cache hits passed"
