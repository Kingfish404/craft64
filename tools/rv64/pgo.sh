#!/usr/bin/env bash
# Native RV64 Linux profile-guided build driver (LTO + PGO gen/train/use).
# Auto-detects the board's ISA tier (rv64gc, rva22, or rva23) unless RV64_CFLAGS or RV64_PROFILE is set.
set -euo pipefail
cd "$(dirname "$0")/../.."
[[ $(uname -m) == riscv64 ]] || { echo "rv64-pgo requires native RV64 Linux" >&2; exit 2; }
build=${BUILD_ROOT:-$PWD/build}
inputs=${RV64_INPUTS:-${K3_INPUTS:-$build}}
apps=${RV64_APP_BIN:-${K3_APP_BIN:-$build/apps/bin}}
base=${RV64_PGO_ROOT:-${K3_PGO_ROOT:-$build/rv64-pgo}}
expect_vlen=${RV64_EXPECT_VLEN:-${CRAFT64_EXPECT_VLEN:-}}
arch_flags=${RV64_CFLAGS:-${K3_CFLAGS:-$(RV64_PROFILE="${RV64_PROFILE:-auto}" tools/rv64/detect-isa.sh --cflags)}}
mkdir -p "$base"
# A new run prevents stale counts from an earlier source tree or compiler.
run=$(mktemp -d "$(realpath "$base")/run.XXXXXXXX")
profiles=$run/profiles
mkdir "$profiles"
cc=${CC:-cc}
flags=(-C "$PWD" --no-print-directory "CC=$cc" "ARCH_FLAGS=$arch_flags"
       'CFLAGS=-O3 -g -DNDEBUG' "PGO_DIR=$profiles")
build_phase() {
    local phase=$1
    make "${flags[@]}" "BUILD_DIR=$run/$phase" "PGO=$phase" all unit "$run/$phase/compiler-throughput"
}
build_phase gen
export CRAFT64_ARTIFACT_CACHE=off
train() {
    local dir=$run/$1
    if [[ -n $expect_vlen ]]; then
        CRAFT64_EXPECT_VLEN="$expect_vlen" "$dir/unit-tests"
    else
        "$dir/unit-tests"
    fi
    "$dir/compiler-throughput"
    python3 -B tools/rv64/train.py "$dir/craft64" "$inputs" "$apps" "$run"
}
train gen
if "$cc" --version | head -n 1 | grep -qi clang; then
    "${LLVM_PROFDATA:-llvm-profdata}" merge -output="$profiles/craft64.profdata" "$profiles"/*.profraw
fi
build_phase use
train use
echo "Qualified RV64 PGO build ($arch_flags) in $run/use"
