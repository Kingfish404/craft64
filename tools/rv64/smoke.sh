#!/usr/bin/env bash
set -euo pipefail
kit=$(cd "${PACKAGE_ROOT:-$(dirname "$0")/../..}" && pwd)
cd "$kit"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
export CRAFT64_FIXTURE='stack bytes' CRAFT64_ARTIFACT_CACHE=off
prefix=() worker=() limit=()
rv64_cpu=${RV64_CPU:-${K3_CPU:-}}
if [[ -n ${CRAFT64_INSTRUCTION_LIMIT:-} ]]; then limit=(--max-instructions "$CRAFT64_INSTRUCTION_LIMIT"); fi
if [[ -n ${QEMU_RISCV64:-} ]]; then
    export KIT_ROOT="$kit" RV64_CPU="${rv64_cpu:?CPU model required}" QEMU_RISCV64
    prefix=("$QEMU_RISCV64" -L "$kit/host" -cpu "$RV64_CPU")
    cat > "$tmp/worker" <<'WORKER'
#!/bin/sh
exec "$QEMU_RISCV64" -L "$KIT_ROOT/host" -cpu "$RV64_CPU" "$KIT_ROOT/bin/craft64-compiler-worker"
WORKER
    chmod 700 "$tmp/worker"
    worker=(--compiler-worker "$tmp/worker")
fi
run=("${prefix[@]}" "$kit/bin/craft64" --engine jit --rootfs "$kit/rootfs" "${limit[@]}")
"${prefix[@]}" bin/craft64 --version
code=0
env -u CRAFT64_COMPILER_FD "${prefix[@]}" bin/craft64-compiler-worker || code=$?
[[ $code == 2 ]]
count=0
while IFS= read -r name; do
    status=0; expected=0
    : > "$tmp/out"; : > "$tmp/err"
    case "$name" in
        hello|hello-pie) printf 'hello\n' > "$tmp/out" ;;
        hello-c) printf 'hello from C\n' > "$tmp/out" ;;
        hello-stdio*) printf 'Hello, World!\n' > "$tmp/out" ;;
        exit-42) expected=42 ;;
        memory) expected=23 ;;
        tls_atomic) ;;
        auxv) printf 'auxv ok\n' > "$tmp/out" ;;
        abi) printf 'abi ok\n' > "$tmp/out"; printf 'abi stderr\n' > "$tmp/err" ;;
        armv9) printf 'armv9 ok\n' > "$tmp/out" ;;
        *) exit 1 ;;
    esac
    "${run[@]}" -- "fixtures/$name" --engine 'two words' > "$tmp/actual" 2> "$tmp/diagnostics" || status=$?
    [[ $status == "$expected" ]]
    cmp "$tmp/out" "$tmp/actual"
    cmp "$tmp/err" "$tmp/diagnostics"
    ((count+=1))
done < fixtures/programs.txt
[[ $count == 13 ]]
printf 'hello\n' > "$tmp/out"
"${prefix[@]}" bin/craft64-static --artifact-cache off --engine jit -- fixtures/hello > "$tmp/actual"
cmp "$tmp/out" "$tmp/actual"
for pass in cold fresh; do
    "${run[@]}" --compiler process --compiler-workers 2 "${worker[@]}" --executor process \
        --artifact-cache "$tmp/cache" --jit-pretranslate aot --loader-timing -- fixtures/hello \
        > "$tmp/actual" 2> "$tmp/timing" || { cat "$tmp/timing" >&2; exit 1; }
    cmp "$tmp/out" "$tmp/actual"
    if [[ $pass == cold ]]; then
        grep -Eq 'aot_requests=[1-9][0-9]* aot_index_hits=0 aot_installs=[1-9]' "$tmp/timing"
    else
        grep -Eq 'compile_requests=0 .*aot_requests=0 aot_index_hits=1 aot_installs=[1-9]' "$tmp/timing"
    fi
done
"${prefix[@]}" neon/scalar > "$tmp/scalar"
cmp neon/expected "$tmp/scalar"
"${run[@]}" --jit-stats -- neon/guest > "$tmp/actual" 2> "$tmp/stats"
cmp "$tmp/scalar" "$tmp/actual"
expect_rvv=0
if [[ -n ${QEMU_RISCV64:-} ]]; then
    if [[ $rv64_cpu == *v=true* ]]; then expect_rvv=1; fi
elif [[ ${RV64_EXPECT_RVV:-} == 1 ]] || grep -qx 'tier=rva23' BUILD-INFO; then
    expect_rvv=1
fi
if [[ $expect_rvv == 1 ]]; then
    grep -Eq 'vector_instructions=[1-9]' "$tmp/stats"
    "${prefix[@]}" neon/native > "$tmp/actual"
    cmp "$tmp/scalar" "$tmp/actual"
fi
count=0
while IFS= read -r name; do
    "${run[@]}" -- "bench/embench/aarch64/src/$name/$name"
    "${prefix[@]}" "bench/embench/rv64/src/$name/$name"
    ((count+=1))
done < bench/embench/workloads.txt
[[ $count == 19 ]]
for arch in aarch64 rv64; do
    cmd=("${prefix[@]}")
    if [[ $arch == aarch64 ]]; then cmd=("${run[@]}" --); fi
    "${cmd[@]}" "bench/coremark/$arch/coremark.exe" 0 0 0x66 0 7 1 2000 > "$tmp/coremark"
    awk '/^seedcrc /{s=$NF=="0xe9f5"} /crclist /{l=$NF=="0xe714"} /crcmatrix /{m=$NF=="0x1fd7"}
         /crcstate /{t=$NF=="0x8e3a"} /^Total ticks /{d=$NF>=10000} /^Correct operation validated/{v=1}
         END {exit !(s && l && m && t && d && v)}' "$tmp/coremark"
done
echo '13/13 fixtures, static CLI, process worker/executor, cold/fresh AOT, vector bytes, 19/19 paired Embench and both CoreMark CRCs passed'
