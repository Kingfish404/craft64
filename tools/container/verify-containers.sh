#!/usr/bin/env bash
# Verify zero-emulator ARM64 container execution on an RV64 Linux host using
# craft64-static registered in Linux binfmt_misc (POCF).
#
# Usage:
#   ./tools/container/verify-containers.sh [options]
#   RV64_HOST=<user@rv64-host> ./tools/container/verify-containers.sh [options]
#
# Options:
#   --engine LIST      Comma-separated: auto,podman,docker,nerdctl,distrobox,nspawn,chroot,all (default: auto)
#   --images LIST      Comma-separated OCI images for podman/docker/nerdctl (default: alpine,ubuntu:24.04)
#   --mirror PREFIX    Optional registry prefix for unqualified images (e.g. mirror.example/library)
#   --build            Also test zero-emulator ARM64 container image builds
#   --rootfs DIR       ARM64 rootfs directory for nspawn/chroot verification
#   --name NAME        binfmt_misc entry name (default: craft64-aarch64)
#   -h, --help         Show this help
set -euo pipefail

RV64_HOST="${RV64_HOST:-}"
ENGINES="auto"
IMAGES="alpine,ubuntu:24.04"
MIRROR=""
TEST_BUILD=0
ROOTFS=""
ENTRY_NAME="craft64-aarch64"

usage() {
	sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
}

die() {
	printf 'verify-containers: %s\n' "$*" >&2
	exit 1
}

while [[ $# -gt 0 ]]; do
	case "$1" in
	--engine)
		[[ $# -ge 2 ]] || die "missing value for --engine"
		ENGINES="$2"
		shift 2
		;;
	--images)
		[[ $# -ge 2 ]] || die "missing value for --images"
		IMAGES="$2"
		shift 2
		;;
	--mirror)
		[[ $# -ge 2 ]] || die "missing value for --mirror"
		MIRROR="${2%/}"
		shift 2
		;;
	--build)
		TEST_BUILD=1
		shift
		;;
	--rootfs)
		[[ $# -ge 2 ]] || die "missing value for --rootfs"
		ROOTFS="$2"
		shift 2
		;;
	--name)
		[[ $# -ge 2 ]] || die "missing value for --name"
		ENTRY_NAME="$2"
		shift 2
		;;
	-h|--help)
		usage
		exit 0
		;;
	*)
		die "unknown option: $1"
		;;
	esac
done

run_target() {
	if [[ -n "$RV64_HOST" ]]; then
		local cmd="bash -s --"
		local arg
		for arg in "$@"; do
			cmd+=" $(printf '%q' "$arg")"
		done
		ssh -- "$RV64_HOST" "$cmd"
	else
		bash -s -- "$@"
	fi
}

run_target "$ENGINES" "$IMAGES" "$MIRROR" "$TEST_BUILD" "$ROOTFS" "$ENTRY_NAME" <<'REMOTE'
set -euo pipefail
engines_csv=$1
images_csv=$2
mirror_prefix=$3
test_build=$4
rootfs_dir=$5
entry_name=$6

pass=0
fail=0
skip=0

log() { printf '[verify-containers] %s\n' "$*"; }
ok() { printf '[PASS] %s\n' "$*"; pass=$((pass + 1)); }
bad() { printf '[FAIL] %s\n' "$*" >&2; fail=$((fail + 1)); }
skipped() { printf '[SKIP] %s\n' "$*"; skip=$((skip + 1)); }

if [[ "$(uname -m)" != "riscv64" ]]; then
	echo "[FAIL] expected riscv64 host, got $(uname -m) (pass RV64_HOST=<user@rv64-host> to test remotely)" >&2
	exit 1
fi

log "checking binfmt_misc registration ($entry_name)"
entry_file="/proc/sys/fs/binfmt_misc/$entry_name"
if [[ ! -f "$entry_file" ]]; then
	echo "[FAIL] $entry_file is not registered; run ./tools/container/setup-binfmt.sh first" >&2
	exit 1
fi
if ! grep -q '^enabled$' "$entry_file"; then
	echo "[FAIL] $entry_file is not enabled" >&2
	exit 1
fi
flags_line=$(awk '/^flags:/ {print $2; exit}' "$entry_file")
interp_path=$(awk '/^interpreter / {print $2; exit}' "$entry_file")
case "$flags_line" in
	*F*) ok "binfmt_misc entry $entry_name enabled (interpreter=$interp_path flags=$flags_line)" ;;
	*) bad "binfmt_misc flags '$flags_line' missing F (fix-binary)" ;;
esac
if [[ -x "$interp_path" ]] && command -v readelf >/dev/null 2>&1; then
	if LC_ALL=C readelf -Wl "$interp_path" 2>/dev/null | grep -qE 'Requesting program interpreter|^[[:space:]]*INTERP[[:space:]]'; then
		bad "interpreter $interp_path is dynamically linked; containers require craft64-static"
	else
		ok "interpreter $interp_path is statically linked (zero PT_INTERP)"
	fi
fi
for other in /proc/sys/fs/binfmt_misc/*; do
	base=$(basename "$other")
	case "$base" in
		register|status|"$entry_name"|"*") continue ;;
	esac
	if [[ -f "$other" ]] && grep -q '^enabled$' "$other" && grep -qi '7f454c46020101.*b700' "$other"; then
		bad "competing AArch64 binfmt_misc handler active: $base"
	fi
done

want_engine() {
	local target=$1
	if [[ "$engines_csv" == "all" ]]; then
		return 0
	fi
	if [[ "$engines_csv" == "auto" ]]; then
		case "$target" in
			podman|docker|nerdctl|distrobox) command -v "$target" >/dev/null 2>&1; return $? ;;
			nspawn) command -v systemd-nspawn >/dev/null 2>&1 && [[ -n "$rootfs_dir" ]]; return $? ;;
			chroot) command -v chroot >/dev/null 2>&1 && [[ -n "$rootfs_dir" ]]; return $? ;;
		esac
	fi
	case ",$engines_csv," in
		*,"$target",*) return 0 ;;
		*) return 1 ;;
	esac
}

resolve_img() {
	local img=$1
	if [[ -n "$mirror_prefix" && "$img" != */* ]]; then
		printf '%s/%s\n' "$mirror_prefix" "$img"
	else
		printf '%s\n' "$img"
	fi
}

IFS=',' read -r -a image_list <<< "$images_csv"

if want_engine podman; then
	if ! command -v podman >/dev/null 2>&1; then
		bad "podman requested but not installed"
	else
		log "checking podman ($(podman --version))"
		if [[ "$(id -u)" -ne 0 ]]; then
			user_name=$(id -un)
			if grep -q "^${user_name}:" /etc/subuid 2>/dev/null && grep -q "^${user_name}:" /etc/subgid 2>/dev/null; then
				ok "rootless podman subuid/subgid configured for $user_name"
			else
				bad "missing /etc/subuid or /etc/subgid mapping for $user_name"
			fi
		fi
		for raw_img in "${image_list[@]}"; do
			[[ -n "$raw_img" ]] || continue
			img=$(resolve_img "$raw_img")
			log "podman run --arch arm64 $img"
			out=$(podman run --rm --arch arm64 "$img" /bin/sh -c '
				m=$(uname -m)
				if [ -e /usr/bin/craft64-static ] || [ -e /usr/local/bin/craft64-static ] || [ -e /usr/bin/qemu-aarch64-static ]; then
					echo "unexpected-emulator-in-container"
					exit 9
				fi
				printf "%s\n" "$m"
			' 2>&1) && rc=0 || rc=$?
			if [[ "$rc" -eq 0 && "$out" == "aarch64" ]]; then
				ok "podman --arch arm64 $img -> aarch64 (zero emulator in image)"
			else
				bad "podman --arch arm64 $img failed (rc=$rc): $out"
			fi
		done
		if [[ "$test_build" -eq 1 ]]; then
			build_base=$(resolve_img "alpine")
			tmp_ctx=$(mktemp -d /tmp/craft64-podman-build.XXXXXXXX)
			cat > "$tmp_ctx/Containerfile" <<EOF
FROM $build_base
RUN uname -m > /etc/craft64-built-arch && grep -qx aarch64 /etc/craft64-built-arch
EOF
			if podman build --arch arm64 -t craft64-verify-arm64:local "$tmp_ctx" >/dev/null 2>&1 &&
				[[ "$(podman run --rm --arch arm64 craft64-verify-arm64:local cat /etc/craft64-built-arch)" == "aarch64" ]]; then
				ok "podman build --arch arm64 produced native arm64 image"
			else
				bad "podman build --arch arm64 failed"
			fi
			podman rmi -f craft64-verify-arm64:local >/dev/null 2>&1 || true
			rm -rf -- "$tmp_ctx"
		fi
	fi
else
	skipped "podman"
fi

if want_engine docker; then
	if ! command -v docker >/dev/null 2>&1; then
		bad "docker requested but not installed"
	elif ! docker info >/dev/null 2>&1; then
		bad "docker daemon not reachable (check docker.service or docker group membership)"
	else
		log "checking docker ($(docker --version))"
		for raw_img in "${image_list[@]}"; do
			[[ -n "$raw_img" ]] || continue
			img=$(resolve_img "$raw_img")
			log "docker run --platform linux/arm64 $img"
			out=$(docker run --rm --platform linux/arm64 "$img" /bin/sh -c '
				if [ -e /usr/bin/craft64-static ] || [ -e /usr/local/bin/craft64-static ] || [ -e /usr/bin/qemu-aarch64-static ]; then
					echo "unexpected-emulator-in-container"
					exit 9
				fi
				uname -m
			' 2>&1) && rc=0 || rc=$?
			if [[ "$rc" -eq 0 && "$out" == "aarch64" ]]; then
				ok "docker --platform linux/arm64 $img -> aarch64 (zero emulator in image)"
			else
				bad "docker --platform linux/arm64 $img failed (rc=$rc): $out"
			fi
		done
		if [[ "$test_build" -eq 1 ]]; then
			build_base=$(resolve_img "alpine")
			tmp_ctx=$(mktemp -d /tmp/craft64-docker-build.XXXXXXXX)
			cat > "$tmp_ctx/Dockerfile" <<EOF
FROM $build_base
RUN uname -m > /etc/craft64-built-arch && grep -qx aarch64 /etc/craft64-built-arch
EOF
			build_ok=0
			if docker buildx version >/dev/null 2>&1; then
				if docker buildx build --platform linux/arm64 --load -t craft64-verify-arm64:local "$tmp_ctx" >/dev/null 2>&1; then
					build_ok=1
				fi
			elif docker build --platform linux/arm64 -t craft64-verify-arm64:local "$tmp_ctx" >/dev/null 2>&1; then
				build_ok=1
			fi
			if [[ "$build_ok" -eq 1 ]] &&
				[[ "$(docker run --rm --platform linux/arm64 craft64-verify-arm64:local cat /etc/craft64-built-arch)" == "aarch64" ]]; then
				ok "docker build --platform linux/arm64 produced native arm64 image"
			else
				bad "docker build --platform linux/arm64 failed"
			fi
			docker rmi -f craft64-verify-arm64:local >/dev/null 2>&1 || true
			rm -rf -- "$tmp_ctx"
		fi
	fi
else
	skipped "docker"
fi

if want_engine nerdctl; then
	if ! command -v nerdctl >/dev/null 2>&1; then
		bad "nerdctl requested but not installed"
	else
		log "checking nerdctl ($(nerdctl --version))"
		for raw_img in "${image_list[@]}"; do
			[[ -n "$raw_img" ]] || continue
			img=$(resolve_img "$raw_img")
			log "nerdctl run --platform linux/arm64 $img"
			out=$(nerdctl run --rm --platform linux/arm64 "$img" /bin/sh -c '
				if [ -e /usr/bin/craft64-static ] || [ -e /usr/local/bin/craft64-static ] || [ -e /usr/bin/qemu-aarch64-static ]; then
					echo "unexpected-emulator-in-container"
					exit 9
				fi
				uname -m
			' 2>&1) && rc=0 || rc=$?
			if [[ "$rc" -eq 0 && "$out" == "aarch64" ]]; then
				ok "nerdctl --platform linux/arm64 $img -> aarch64 (zero emulator in image)"
			else
				bad "nerdctl --platform linux/arm64 $img failed (rc=$rc): $out"
			fi
		done
	fi
else
	skipped "nerdctl"
fi

if want_engine distrobox; then
	if ! command -v distrobox >/dev/null 2>&1; then
		bad "distrobox requested but not installed"
	else
		box_name="craft64-verify-arm64-$$"
		box_arch_flag="--arch arm64"
		if ! command -v podman >/dev/null 2>&1 && command -v docker >/dev/null 2>&1; then
			box_arch_flag="--platform linux/arm64"
		fi
		log "checking distrobox ($box_name)"
		if distrobox create --yes --name "$box_name" --image alpine:latest --additional-flags "$box_arch_flag" >/dev/null 2>&1 &&
			[[ "$(distrobox enter --no-workdir "$box_name" -- uname -m 2>/dev/null | tail -n 1)" == "aarch64" ]]; then
			ok "distrobox arm64 container -> aarch64"
		else
			bad "distrobox arm64 container check failed"
		fi
		distrobox rm --force "$box_name" >/dev/null 2>&1 || true
	fi
else
	skipped "distrobox"
fi

if want_engine nspawn; then
	if ! command -v systemd-nspawn >/dev/null 2>&1; then
		bad "systemd-nspawn requested but not installed"
	elif [[ -z "$rootfs_dir" || ! -d "$rootfs_dir" ]]; then
		skipped "systemd-nspawn (pass --rootfs DIR with an ARM64 rootfs)"
	else
		sudo_cmd=""
		[[ "$(id -u)" -ne 0 ]] && sudo_cmd="sudo"
		out=$($sudo_cmd systemd-nspawn --quiet --directory="$rootfs_dir" /bin/uname -m 2>&1) && rc=0 || rc=$?
		if [[ "$rc" -eq 0 && "$out" == "aarch64" ]]; then
			ok "systemd-nspawn $rootfs_dir -> aarch64"
		else
			bad "systemd-nspawn $rootfs_dir failed (rc=$rc): $out"
		fi
	fi
else
	skipped "systemd-nspawn"
fi

if want_engine chroot; then
	if ! command -v chroot >/dev/null 2>&1; then
		bad "chroot requested but not installed"
	elif [[ -z "$rootfs_dir" || ! -d "$rootfs_dir" ]]; then
		skipped "chroot (pass --rootfs DIR with an ARM64 rootfs)"
	else
		sudo_cmd=""
		[[ "$(id -u)" -ne 0 ]] && sudo_cmd="sudo"
		out=$($sudo_cmd chroot "$rootfs_dir" /bin/uname -m 2>&1) && rc=0 || rc=$?
		if [[ "$rc" -eq 0 && "$out" == "aarch64" ]]; then
			ok "chroot $rootfs_dir -> aarch64"
		else
			bad "chroot $rootfs_dir failed (rc=$rc): $out"
		fi
	fi
else
	skipped "chroot"
fi

printf '\nSummary: %d passed, %d failed, %d skipped\n' "$pass" "$fail" "$skip"
[[ "$fail" -eq 0 ]]
REMOTE
