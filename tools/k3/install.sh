#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."

K3_HOST=${K3_HOST:-}
if [[ -z $K3_HOST ]]; then
    echo "Usage: K3_HOST=<user@rv64-host> $0" >&2
    exit 1
fi
K3_REMOTE_DIR=${K3_REMOTE_DIR:-'~/craft64-install-src'}
K3_PREFIX=${K3_PREFIX:-'~/.local'}
K3_CROSS=${K3_CROSS:-1}
K3_CROSS_CC=${K3_CROSS_CC:-riscv64-linux-gnu-gcc-14}
K3_CROSS_AR=${K3_CROSS_AR:-riscv64-linux-gnu-ar}
K3_CC=${K3_CC:-gcc-15}
K3_CFLAGS=${K3_CFLAGS:--march=rv64gcv_zba_zbb_zbs_zicond -mabi=lp64d}
K3_LTO=${K3_LTO:-1}
K3_VERIFY=${K3_VERIFY:-1}

# Send configuration as quoted Bash assignments. Resolve ~ in the K3 account.
remote() {
    {
        printf 'set -euo pipefail\n'
        local key
        for key in K3_REMOTE_DIR K3_PREFIX K3_CC K3_CFLAGS K3_LTO K3_VERIFY; do
            printf '%s=%q\n' "$key" "${!key}"
        done
        cat
    } | ssh -- "$K3_HOST" bash -s
}

if [[ $K3_CROSS == 1 ]] && command -v "$K3_CROSS_CC" >/dev/null; then
    out=build/k3-cross
    flags=("BUILD_DIR=$out" "CC=$K3_CROSS_CC" "AR=$K3_CROSS_AR"
           'CFLAGS=-O3 -g -DNDEBUG' "ARCH_FLAGS=$K3_CFLAGS" "LTO=$K3_LTO")
    targets=(all)
    if [[ $K3_VERIFY == 1 ]]; then targets+=(unit); fi
    make -j"$(nproc)" "${flags[@]}" "${targets[@]}"
    bins=("$out/craft64" "$out/craft64-compiler-worker")
    if [[ $K3_VERIFY == 1 ]]; then bins+=("$out/unit-tests"); fi
    remote_tmp=$(ssh -- "$K3_HOST" mktemp -d /tmp/craft64-install.XXXXXXXX)
    scp -q "${bins[@]}" "$K3_HOST:$remote_tmp/"
    if [[ $K3_VERIFY == 1 ]]; then
        remote_dir=$(remote <<<'dir=${K3_REMOTE_DIR/#\~/$HOME}; mkdir -p -- "$dir/tests"; printf "%s\n" "$dir"')
        rsync -a -s --exclude='*.o' --exclude='*.d' tests/ "$K3_HOST:$remote_dir/tests/"
    fi
    remote <<REMOTE
trap 'rm -rf -- "$remote_tmp"' EXIT
prefix=\$(realpath -m -- "\${K3_PREFIX/#\\~\\//\$HOME/}")
if [[ \$K3_VERIFY == 1 ]]; then
    dir=\${K3_REMOTE_DIR/#\~\//\$HOME/}
    (cd -- "\$dir" && CRAFT64_EXPECT_VLEN=256 "$remote_tmp/unit-tests")
fi
mkdir -p -- "\$prefix/bin"
install -m 755 "$remote_tmp/craft64" "\$prefix/bin/craft64.new"
install -m 755 "$remote_tmp/craft64-compiler-worker" "\$prefix/bin/craft64-compiler-worker.new"
mv -f "\$prefix/bin/craft64.new" "\$prefix/bin/craft64"
mv -f "\$prefix/bin/craft64-compiler-worker.new" "\$prefix/bin/craft64-compiler-worker"
export PATH="\$prefix/bin:\$PATH"
craft64 --version
installed=\$(which craft64)
printf '%s\n' "\$installed"
[[ \$installed == "\$prefix/bin/craft64" && -x "\$prefix/bin/craft64-compiler-worker" ]]
REMOTE
    exit 0
fi

K3_REMOTE_DIR=$(remote <<'REMOTE'
dir=${K3_REMOTE_DIR/#\~\//$HOME/}
mkdir -p -- "$dir"
cd -- "$dir"
# Only mirror-delete in a directory this installer established.
if [[ ! -f .craft64-install-source ]]; then
    if [[ -n $(find . -mindepth 1 -maxdepth 1 -print -quit) ]]; then
        echo "K3_REMOTE_DIR must initially be empty: $PWD" >&2
        exit 1
    fi
    touch .craft64-install-source
fi
pwd -P
REMOTE
)

rsync -a -s --delete --exclude=/.craft64-install-source --exclude=.git \
    --exclude=build/ --exclude='*.o' --exclude='*.a' ./ "$K3_HOST:$K3_REMOTE_DIR/"

remote <<'REMOTE'
cd -- "$K3_REMOTE_DIR"
prefix=$(realpath -m -- "${K3_PREFIX/#\~\//$HOME/}")
cc=$K3_CC
if [[ $cc == gcc-15 ]] && ! command -v "$cc" >/dev/null; then
    cc=gcc
fi
mkdir -p build
# Isolate objects across changes of compiler, ISA flags and LTO settings.
out=$(mktemp -d build/k3-install.XXXXXXXX)
trap 'rm -rf -- "$out"' EXIT
flags=("BUILD_DIR=$out" "CC=$cc" 'CFLAGS=-O3 -g -DNDEBUG' "ARCH_FLAGS=$K3_CFLAGS" "LTO=$K3_LTO")
targets=(all)
if [[ $K3_VERIFY == 1 ]]; then targets+=(unit); fi
make -j"$(nproc)" "${flags[@]}" "${targets[@]}"
if [[ $K3_VERIFY == 1 ]]; then
    CRAFT64_EXPECT_VLEN=256 "$out/unit-tests"
fi
make "${flags[@]}" "PREFIX=$prefix" install
export PATH="$prefix/bin:$PATH"
craft64 --version
installed=$(which craft64)
printf '%s\n' "$installed"
[[ $installed == "$prefix/bin/craft64" && -x "$prefix/bin/craft64-compiler-worker" ]]
REMOTE
