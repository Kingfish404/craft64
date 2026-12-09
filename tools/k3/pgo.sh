#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
[[ $(uname -m) == riscv64 ]] || { echo "k3-pgo requires native RV64 Linux" >&2; exit 2; }
build=${BUILD_ROOT:-$PWD/build}
inputs=${K3_INPUTS:-$build}
apps=${K3_APP_BIN:-$build/apps/bin}
base=${K3_PGO_ROOT:-$build/k3-pgo}
mkdir -p "$base"
# A new run prevents stale counts from an earlier source tree or compiler.
run=$(mktemp -d "$(realpath "$base")/run.XXXXXXXX")
profiles=$run/profiles
mkdir "$profiles"
cc=${CC:-cc}
flags=(-C "$PWD" --no-print-directory "CC=$cc" "ARCH_FLAGS=${K3_CFLAGS:--march=rv64gcv_zba_zbb_zbs_zicond -mabi=lp64d}"
       'CFLAGS=-O3 -g -DNDEBUG' "PGO_DIR=$profiles")
build_phase() {
    local phase=$1
    make "${flags[@]}" "BUILD_DIR=$run/$phase" "PGO=$phase" all unit "$run/$phase/compiler-throughput"
}
build_phase gen
export CRAFT64_ARTIFACT_CACHE=off
train() {
    local dir=$run/$1
    CRAFT64_EXPECT_VLEN=256 "$dir/unit-tests"
    "$dir/compiler-throughput"
    python3 -B tools/k3/train.py "$dir/craft64" "$inputs" "$apps" "$run"
}
train gen
if "$cc" --version | head -n 1 | grep -qi clang; then
    "${LLVM_PROFDATA:-llvm-profdata}" merge -output="$profiles/craft64.profdata" "$profiles"/*.profraw
fi
build_phase use
train use
echo "Qualified K3 PGO build in $run/use"
