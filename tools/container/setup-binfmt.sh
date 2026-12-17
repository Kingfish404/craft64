#!/usr/bin/env bash
# Build (or reuse), atomically deploy, and register craft64-static as the Linux
# binfmt_misc handler (flags=POCF) for little-endian AArch64 ELFs so rootless
# Podman, Docker, systemd-nspawn, chroot, and Distrobox can run ARM64 containers
# on RV64 Linux hosts with zero emulator binaries inside the container image.
#
# Usage:
#   ./tools/container/setup-binfmt.sh [options]
#   RV64_HOST=<user@rv64-host> ./tools/container/setup-binfmt.sh [options]
#
# Options:
#   --binary PATH          Use an existing static RV64 craft64-static binary
#   --bin-dir DIR          Target directory on RV64 host (default: /usr/local/bin)
#   --profile PROFILE      ISA tier: auto|rv64gc|rva22|rva23 (default: auto)
#   --flags FLAGS          binfmt_misc flags (default: POCF)
#   --name NAME            binfmt_misc entry name (default: craft64-aarch64)
#   --disable-competing    Disable competing active AArch64 handlers (e.g. qemu-aarch64)
#   --no-systemd           Skip writing /etc/binfmt.d/<name>.conf
#   --uninstall            Unregister craft64-aarch64 and remove systemd drop-in
#   --purge                With --uninstall, also remove craft64-static and craft64-binfmt
#   -h, --help             Show this help
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=tools/lib/common.sh
source "$ROOT/tools/lib/common.sh"

RV64_HOST="${RV64_HOST:-}"
BINARY=""
BIN_DIR="/usr/local/bin"
RV64_PROFILE="${RV64_PROFILE:-auto}"
RV64_LTO="${RV64_LTO:-1}"
RV64_CROSS_CC="${RV64_CROSS_CC:-}"
RV64_CROSS_AR="${RV64_CROSS_AR:-}"
FLAGS="POCF"
ENTRY_NAME="craft64-aarch64"
DISABLE_COMPETING=0
USE_SYSTEMD=1
UNINSTALL=0
PURGE=0

while [[ $# -gt 0 ]]; do
	case "$1" in
	--binary) BINARY="${2:?missing --binary}"; shift 2 ;;
	--bin-dir) BIN_DIR="${2:?missing --bin-dir}"; shift 2 ;;
	--profile) RV64_PROFILE="${2:?missing --profile}"; shift 2 ;;
	--flags) FLAGS="${2:?missing --flags}"; shift 2 ;;
	--name) ENTRY_NAME="${2:?missing --name}"; shift 2 ;;
	--disable-competing) DISABLE_COMPETING=1; shift ;;
	--no-systemd) USE_SYSTEMD=0; shift ;;
	--uninstall) UNINSTALL=1; shift ;;
	--purge) PURGE=1; shift ;;
	-h|--help) sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) c64_die "unknown option: $1" ;;
	esac
done

[[ "$BIN_DIR" == /* ]] || c64_die "--bin-dir must be an absolute path: $BIN_DIR"
[[ "$FLAGS" == *F* ]] || printf 'setup-binfmt: warning: flags "%s" omits F (fix-binary); containers without RV64 binaries will fail\n' "$FLAGS" >&2

if [[ "$UNINSTALL" -eq 1 ]]; then
	c64_run_target "$BIN_DIR" "$ENTRY_NAME" "$USE_SYSTEMD" "$PURGE" <<'REMOTE'
set -euo pipefail
bin_dir=$1 entry_name=$2 use_systemd=$3 purge=$4
sudo_cmd=""
if [[ "$(id -u)" -ne 0 ]]; then
	command -v sudo >/dev/null 2>&1 || { echo "root or sudo required" >&2; exit 1; }
	sudo_cmd="sudo"
fi
binfmt_tool=""
for cand in "$bin_dir/craft64-binfmt" /usr/local/bin/craft64-binfmt /usr/bin/craft64-binfmt; do
	[[ -x "$cand" ]] && { binfmt_tool="$cand"; break; }
done
if [[ -n "$binfmt_tool" ]]; then
	args=(unregister --name "$entry_name")
	[[ "$use_systemd" -eq 1 ]] && args+=(--systemd)
	$sudo_cmd "$binfmt_tool" "${args[@]}"
else
	[[ -f "/proc/sys/fs/binfmt_misc/$entry_name" ]] && printf -- '-1\n' | $sudo_cmd tee "/proc/sys/fs/binfmt_misc/$entry_name" >/dev/null
	[[ "$use_systemd" -eq 1 ]] && $sudo_cmd rm -f "/etc/binfmt.d/zz-$entry_name.conf" "/etc/binfmt.d/$entry_name.conf"
fi
if [[ "$purge" -eq 1 ]]; then
	$sudo_cmd rm -f "$bin_dir/craft64-static" "$bin_dir/craft64-binfmt"
	echo "setup-binfmt: removed $bin_dir/craft64-static and $bin_dir/craft64-binfmt"
fi
REMOTE
	exit 0
fi

if [[ -z "$BINARY" ]]; then
	c64_resolve_rv64_tier "$ROOT" "$RV64_PROFILE" "$RV64_HOST"
	out_dir="$ROOT/build/rv64-static-${C64_RV64_PROFILE}"
	if [[ "$(uname -m)" == "riscv64" && -z "$RV64_HOST" ]]; then
		cc=""
		for cand in gcc-16 gcc-15 gcc-14 gcc cc; do
			command -v "$cand" >/dev/null 2>&1 && { cc="$cand"; break; }
		done
		[[ -n "$cc" ]] || c64_die "no native RV64 C compiler found"
		printf 'setup-binfmt: building native RV64 craft64-static (profile=%s flags="%s")\n' "$C64_RV64_PROFILE" "$C64_RV64_CFLAGS"
		make -C "$ROOT" -j"$(nproc)" BUILD_DIR="$out_dir" CC="$cc" \
			CFLAGS='-O3 -g -DNDEBUG' ARCH_FLAGS="$C64_RV64_CFLAGS" LTO="$RV64_LTO" static-cli
	else
		c64_resolve_cross_cc
		c64_resolve_cross_ar
		command -v "$RV64_CROSS_CC" >/dev/null 2>&1 || c64_die "cross-compiler not found: $RV64_CROSS_CC (or pass --binary PATH)"
		printf 'setup-binfmt: cross-building RV64 craft64-static (profile=%s flags="%s")\n' "$C64_RV64_PROFILE" "$C64_RV64_CFLAGS"
		make -C "$ROOT" -j"$(nproc)" BUILD_DIR="$out_dir" CC="$RV64_CROSS_CC" AR="$RV64_CROSS_AR" \
			CFLAGS='-O3 -g -DNDEBUG' ARCH_FLAGS="$C64_RV64_CFLAGS" LTO="$RV64_LTO" static-cli
	fi
	BINARY="$out_dir/craft64-static"
fi

[[ -x "$BINARY" ]] || c64_die "binary is not executable: $BINARY"
if command -v readelf >/dev/null 2>&1; then
	LC_ALL=C readelf -Wl "$BINARY" 2>/dev/null | grep -qE 'Requesting program interpreter|^[[:space:]]*INTERP[[:space:]]' && \
		c64_die "$BINARY is dynamically linked (PT_INTERP present); container binfmt_misc requires craft64-static"
	LC_ALL=C readelf -h "$BINARY" 2>/dev/null | grep -qi 'RISC-V' || c64_die "$BINARY is not a RISC-V ELF executable"
fi

remote_tmp=""
stage_bin="$BINARY"
stage_tool="$ROOT/tools/binfmt/craft64-binfmt"
if [[ -n "$RV64_HOST" ]]; then
	remote_tmp=$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-binfmt-setup.XXXXXXXX)
	scp -q "$BINARY" "$stage_tool" "$RV64_HOST:$remote_tmp/"
	stage_bin="$remote_tmp/$(basename "$BINARY")"
	stage_tool="$remote_tmp/craft64-binfmt"
fi

c64_run_target "$stage_bin" "$stage_tool" "$BIN_DIR" "$ENTRY_NAME" "$FLAGS" "$USE_SYSTEMD" "$DISABLE_COMPETING" "$remote_tmp" <<'REMOTE'
set -euo pipefail
stage_bin=$1 stage_tool=$2 bin_dir=$3 entry_name=$4 flags=$5 use_systemd=$6 disable_competing=$7 cleanup_dir=$8
trap '[[ -n "$cleanup_dir" ]] && rm -rf -- "$cleanup_dir"' EXIT
[[ "$(uname -m)" == "riscv64" ]] || { echo "setup-binfmt: target host is $(uname -m), expected riscv64" >&2; exit 1; }
sudo_cmd=""
if [[ "$(id -u)" -ne 0 ]]; then
	command -v sudo >/dev/null 2>&1 || { echo "setup-binfmt: root or sudo privileges required" >&2; exit 1; }
	sudo_cmd="sudo"
fi
$sudo_cmd mkdir -p -- "$bin_dir"
$sudo_cmd install -m 755 "$stage_bin" "$bin_dir/craft64-static.new"
$sudo_cmd install -m 755 "$stage_tool" "$bin_dir/craft64-binfmt.new"
$sudo_cmd mv -f "$bin_dir/craft64-static.new" "$bin_dir/craft64-static"
$sudo_cmd mv -f "$bin_dir/craft64-binfmt.new" "$bin_dir/craft64-binfmt"

reg_args=(register --static --interpreter "$bin_dir/craft64-static" --flags "$flags" --name "$entry_name")
[[ "$use_systemd" -eq 1 ]] && reg_args+=(--systemd)
$sudo_cmd "$bin_dir/craft64-binfmt" "${reg_args[@]}"

if [[ "$disable_competing" -eq 1 && -d /proc/sys/fs/binfmt_misc ]]; then
	for entry in /proc/sys/fs/binfmt_misc/*; do
		base=$(basename "$entry")
		case "$base" in register|status|"$entry_name"|"*") continue ;; esac
		if [[ -f "$entry" ]] && grep -q '^enabled$' "$entry" && grep -qiE '^magic 7f454c46020101[0-9a-f]{22}b700$' "$entry"; then
			printf 'setup-binfmt: disabling competing AArch64 handler %s\n' "$base"
			printf '0\n' | $sudo_cmd tee "$entry" >/dev/null
		fi
	done
fi

"$bin_dir/craft64-binfmt" status --name "$entry_name"
"$bin_dir/craft64-static" --version
REMOTE
