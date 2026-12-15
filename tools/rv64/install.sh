#!/usr/bin/env bash
# Cross-compile or natively build, verify, and atomically deploy CRaft64 to an RV64 Linux host.
# Auto-detects the target board's ISA tier (rv64gc, rva22, or rva23) via /proc/cpuinfo so
# the same script works across SpacemiT K1/K3, SiFive P550, XuanTie C920, and generic RV64 hosts.
set -euo pipefail
cd "$(dirname "$0")/../.."

RV64_HOST=${RV64_HOST:-}
if [[ -z $RV64_HOST ]]; then
	echo "Usage: RV64_HOST=<user@rv64-host> $0" >&2
	exit 1
fi
RV64_REMOTE_DIR=${RV64_REMOTE_DIR:-${K3_REMOTE_DIR:-'~/craft64-install-src'}}
RV64_PREFIX=${RV64_PREFIX:-${K3_PREFIX:-'~/.local'}}
RV64_CROSS=${RV64_CROSS:-${K3_CROSS:-1}}
RV64_CROSS_CC=${RV64_CROSS_CC:-${K3_CROSS_CC:-}}
if [[ -z $RV64_CROSS_CC ]]; then
	for cand in riscv64-linux-gnu-gcc-16 riscv64-linux-gnu-gcc-15 riscv64-linux-gnu-gcc-14 riscv64-linux-gnu-gcc; do
		if command -v "$cand" >/dev/null 2>&1; then
			RV64_CROSS_CC=$cand
			break
		fi
	done
	RV64_CROSS_CC=${RV64_CROSS_CC:-riscv64-linux-gnu-gcc}
fi
RV64_CROSS_AR=${RV64_CROSS_AR:-${K3_CROSS_AR:-$(command -v riscv64-linux-gnu-gcc-ar >/dev/null 2>&1 && echo riscv64-linux-gnu-gcc-ar || echo riscv64-linux-gnu-ar)}}
RV64_CC=${RV64_CC:-${K3_CC:-}}
RV64_PROFILE=${RV64_PROFILE:-auto}
RV64_CFLAGS=${RV64_CFLAGS:-${K3_CFLAGS:-}}
RV64_LTO=${RV64_LTO:-${K3_LTO:-1}}
# Default to runtime-only install (no tests synced/run). Pass RV64_VERIFY=1 for developer verification.
# Pass RV64_STATIC=1 to also build and deploy craft64-static and craft64-binfmt (for OCI containers).
RV64_VERIFY=${RV64_VERIFY:-${K3_VERIFY:-0}}
RV64_STATIC=${RV64_STATIC:-0}
RV64_EXPECT_VLEN=${RV64_EXPECT_VLEN:-${CRAFT64_EXPECT_VLEN:-}}

# Resolve the target ISA flags from the remote host when not explicitly overridden.
if [[ -z $RV64_CFLAGS ]]; then
	if [[ $RV64_PROFILE == auto ]]; then
		remote_isa=$(ssh -- "$RV64_HOST" "awk -F: '/^isa[[:space:]]*:/ {gsub(/[[:space:]]/, \"\", \$2); print tolower(\$2); exit}' /proc/cpuinfo" 2>/dev/null || true)
		resolved_profile=$(RV64_PROFILE=auto tools/rv64/detect-isa.sh --profile --isa "$remote_isa")
		RV64_CFLAGS=$(RV64_PROFILE="$resolved_profile" tools/rv64/detect-isa.sh --cflags)
	else
		resolved_profile=$(RV64_PROFILE="$RV64_PROFILE" tools/rv64/detect-isa.sh --profile)
		RV64_CFLAGS=$(RV64_PROFILE="$resolved_profile" tools/rv64/detect-isa.sh --cflags)
	fi
else
	resolved_profile=${RV64_PROFILE}
	if [[ $resolved_profile == auto ]]; then
		resolved_profile=custom
	fi
fi
printf 'Target %s: profile=%s flags="%s"\n' "$RV64_HOST" "$resolved_profile" "$RV64_CFLAGS"

# Send configuration as quoted Bash assignments. Resolve ~ in the remote account.
remote() {
	{
		printf 'set -euo pipefail\n'
		local key
		for key in RV64_REMOTE_DIR RV64_PREFIX RV64_CC RV64_CFLAGS RV64_LTO RV64_VERIFY RV64_STATIC RV64_EXPECT_VLEN; do
			printf '%s=%q\n' "$key" "${!key}"
		done
		cat
	} | ssh -- "$RV64_HOST" bash -s
}

if [[ $RV64_CROSS == 1 ]] && command -v "$RV64_CROSS_CC" >/dev/null; then
	out="build/rv64-cross-${resolved_profile}"
	flags=("BUILD_DIR=$out" "CC=$RV64_CROSS_CC" "AR=$RV64_CROSS_AR"
			'CFLAGS=-O3 -g -DNDEBUG' "ARCH_FLAGS=$RV64_CFLAGS" "LTO=$RV64_LTO")
	targets=(all)
	if [[ $RV64_STATIC == 1 ]]; then targets+=(static-cli); fi
	if [[ $RV64_VERIFY == 1 ]]; then targets+=(unit); fi
	make -j"$(nproc)" "${flags[@]}" "${targets[@]}"
	bins=(
		"$out/craft64" "$out/craft64-compiler-worker"
		"tools/app/craft64-app" "tools/shell/craft64-shell" "tools/binfmt/craft64-binfmt"
		"tools/desktop/craft64-desktop-register" "tools/desktop/craft64-appctl"
		"app/schema.json" "tools/app/craft64_app_pkg.py"
		"tools/completions/craft64.bash" "tools/completions/_craft64" "tools/completions/craft64.fish"
	)
	if [[ $RV64_STATIC == 1 ]]; then bins+=("$out/craft64-static"); fi
	if [[ $RV64_VERIFY == 1 ]]; then bins+=("$out/unit-tests"); fi
	remote_tmp=$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-install.XXXXXXXX)
	scp -q "${bins[@]}" "$RV64_HOST:$remote_tmp/"
	if [[ $RV64_VERIFY == 1 ]]; then
		remote_dir=$(remote <<<'dir=${RV64_REMOTE_DIR/#\~/$HOME}; mkdir -p -- "$dir/tests"; printf "%s\n" "$dir"')
		if ssh -- "$RV64_HOST" 'command -v rsync >/dev/null'; then
			rsync -a -s --exclude='*.o' --exclude='*.d' tests/ "$RV64_HOST:$remote_dir/tests/"
		else
			tar --exclude='*.o' --exclude='*.d' -cf - tests/ |
				ssh -- "$RV64_HOST" "tar -xf - -C $(printf '%q' "$remote_dir")"
		fi
	fi
	remote <<REMOTE
trap 'rm -rf -- "$remote_tmp"' EXIT
prefix=\$(realpath -m -- "\${RV64_PREFIX/#\\~\\//\$HOME/}")
if [[ \$RV64_VERIFY == 1 ]]; then
	dir=\${RV64_REMOTE_DIR/#\~\//\$HOME/}
	if [[ -n \$RV64_EXPECT_VLEN ]]; then
		(cd -- "\$dir" && CRAFT64_EXPECT_VLEN="\$RV64_EXPECT_VLEN" "$remote_tmp/unit-tests")
	else
		(cd -- "\$dir" && "$remote_tmp/unit-tests")
	fi
fi
mkdir -p -- "\$prefix/bin" "\$prefix/share/craft64" \
	"\$prefix/share/bash-completion/completions" \
	"\$prefix/share/zsh/site-functions" \
	"\$prefix/share/fish/completions"
for b in craft64 craft64-compiler-worker craft64-app craft64-shell craft64-binfmt craft64-desktop-register craft64-appctl; do
	install -m 755 "$remote_tmp/\$b" "\$prefix/bin/\$b.new"
	mv -f "\$prefix/bin/\$b.new" "\$prefix/bin/\$b"
done
if [[ \$RV64_STATIC == 1 ]]; then
	install -m 755 "$remote_tmp/craft64-static" "\$prefix/bin/craft64-static.new"
	mv -f "\$prefix/bin/craft64-static.new" "\$prefix/bin/craft64-static"
fi
install -m 644 "$remote_tmp/schema.json" "\$prefix/share/craft64/app-schema.json"
install -m 644 "$remote_tmp/craft64_app_pkg.py" "\$prefix/share/craft64/craft64_app_pkg.py.new"
mv -f "\$prefix/share/craft64/craft64_app_pkg.py.new" "\$prefix/share/craft64/craft64_app_pkg.py"
install -m 644 "$remote_tmp/craft64.bash" "\$prefix/share/bash-completion/completions/craft64"
install -m 644 "$remote_tmp/_craft64" "\$prefix/share/zsh/site-functions/_craft64"
install -m 644 "$remote_tmp/craft64.fish" "\$prefix/share/fish/completions/craft64.fish"
if [[ -d "\$HOME/.oh-my-zsh/custom" ]]; then
	mkdir -p -- "\$HOME/.oh-my-zsh/custom/completions"
	install -m 644 "$remote_tmp/_craft64" "\$HOME/.oh-my-zsh/custom/completions/_craft64"
fi
export PATH="\$prefix/bin:\$PATH"
craft64 --version
installed=\$(which craft64)
printf '%s\n' "\$installed"
[[ \$installed == "\$prefix/bin/craft64" && -x "\$prefix/bin/craft64-compiler-worker" && -x "\$prefix/bin/craft64-app" ]]
REMOTE
	exit 0
fi

RV64_REMOTE_DIR=$(remote <<'REMOTE'
dir=${RV64_REMOTE_DIR/#\~\//$HOME/}
mkdir -p -- "$dir"
cd -- "$dir"
# Only mirror-delete in a directory this installer established.
if [[ ! -f .craft64-install-source ]]; then
    if [[ -n $(find . -mindepth 1 -maxdepth 1 -print -quit) ]]; then
        echo "RV64_REMOTE_DIR must initially be empty: $PWD" >&2
        exit 1
    fi
    touch .craft64-install-source
fi
pwd -P
REMOTE
)

extra_excludes=()
if [[ $RV64_VERIFY != 1 ]]; then
	extra_excludes+=(--exclude=tests/ --exclude=docs/)
fi
if ssh -- "$RV64_HOST" 'command -v rsync >/dev/null'; then
	rsync -a -s --delete --exclude=/.craft64-install-source --exclude=.git \
		--exclude=build/ --exclude='*.o' --exclude='*.a' "${extra_excludes[@]}" \
		./ "$RV64_HOST:$RV64_REMOTE_DIR/"
else
	tar --exclude=.git --exclude=build --exclude='*.o' --exclude='*.a' "${extra_excludes[@]}" \
		-cf - . | ssh -- "$RV64_HOST" "tar -xf - -C $(printf '%q' "$RV64_REMOTE_DIR")"
fi

remote <<'REMOTE'
cd -- "$RV64_REMOTE_DIR"
prefix=$(realpath -m -- "${RV64_PREFIX/#\~\//$HOME/}")
cc=$RV64_CC
if [[ -z $cc ]]; then
    for cand in gcc-16 gcc-15 gcc-14 gcc cc; do
        if command -v "$cand" >/dev/null 2>&1; then
            cc=$cand
            break
        fi
    done
    cc=${cc:-gcc}
fi
mkdir -p build
# Isolate objects across changes of compiler, ISA flags and LTO settings.
out=$(mktemp -d build/rv64-install.XXXXXXXX)
trap 'rm -rf -- "$out"' EXIT
flags=("BUILD_DIR=$out" "CC=$cc" 'CFLAGS=-O3 -g -DNDEBUG' "ARCH_FLAGS=$RV64_CFLAGS" "LTO=$RV64_LTO")
targets=(all)
if [[ $RV64_STATIC == 1 ]]; then targets+=(static-cli); fi
if [[ $RV64_VERIFY == 1 ]]; then targets+=(unit); fi
make -j"$(nproc)" "${flags[@]}" "${targets[@]}"
if [[ $RV64_VERIFY == 1 ]]; then
    if [[ -n $RV64_EXPECT_VLEN ]]; then
        CRAFT64_EXPECT_VLEN="$RV64_EXPECT_VLEN" "$out/unit-tests"
    else
        "$out/unit-tests"
    fi
fi
make "${flags[@]}" "PREFIX=$prefix" install
export PATH="$prefix/bin:$PATH"
craft64 --version
installed=$(which craft64)
printf '%s\n' "$installed"
[[ $installed == "$prefix/bin/craft64" && -x "$prefix/bin/craft64-compiler-worker" ]]
REMOTE
