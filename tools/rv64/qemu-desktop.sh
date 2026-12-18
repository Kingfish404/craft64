#!/usr/bin/env bash
# Manage an isolated Xvnc/Xvfb + xfwm4 virtual desktop and run ARM64 CLI/GUI
# applications through qemu-riscv64 -> craft64 (nested RV64 JIT on x86-64).
set -euo pipefail
REPO_ROOT=$(CDPATH='' cd -- "$(dirname "$0")/../.." && pwd)
# shellcheck source=tools/lib/common.sh
source "$REPO_ROOT/tools/lib/common.sh"

STATE_BASE=${RV64_QEMU_DESKTOP_STATE:-$REPO_ROOT/build/rv64-qemu-desktop}

usage() {
	cat <<'EOF'
Usage: tools/rv64/qemu-desktop.sh <command> [options] [-- PROGRAM [ARGS...]]

Commands:
  sysroot     Build a rootless Ubuntu 24.04 RV64 user-mode sysroot (build/rv64-sysroot)
  start       Start an isolated Xvnc (default) or Xvfb display + xfwm4 WM
  stop        Stop the virtual display and WM
  status      Show running display, VNC port, sysroot, and rootfs status
  screenshot  Capture the virtual display to a PNG file via scrot
  run         Execute an ARM64 CLI/GUI program via qemu-riscv64 -> craft64

Start / stop / status / screenshot options:
  --display :N          X11 display number (default: :10)
  --backend xvnc|xvfb   Display server backend (default: xvnc)
  --geometry WxH        Screen resolution (default: 1440x900)
  --vnc-port PORT       TCP port for Xvnc (default: 5900 + N)

Run options:
  --tier gc|rva22|rva23 RV64 ISA profile (default: rva23)
  --vlen 0|128..16384   RVV 1.0 vector length in bits (power of 2; default: 256, or 0 for gc)
  --display :N          Export DISPLAY=:N for GUI applications
  --sysroot PATH        RV64 QEMU_LD_PREFIX (auto: build/rv64-sysroot -> /usr/riscv64-linux-gnu)
  --rootfs PATH         ARM64 guest rootfs (auto: desktop-rootfs -> aarch64-rootfs)
  --craft64 PATH        RV64 craft64 binary (auto: build/release-<tier>/craft64 -> build/rv64/craft64)
  --gl sw|host          Graphics mode: sw (LIBGL_ALWAYS_SOFTWARE=1, default) or host (EGL/GLES thunks)
  --jit-stats           Pass --jit-stats to craft64
  --loader-timing       Pass --loader-timing to craft64
  --sandbox             Pass --sandbox to craft64
  --artifact-cache ARG  Pass --artifact-cache ARG to craft64 (default: unchanged)
  --env KEY=VAL         Extra environment variable for the nested run (repeatable)
EOF
}

resolve_cpu() {
	c64_qemu_cpu "$1" "$2" sifive-u54
}

resolve_sysroot() {
	if [[ -n ${1:-} ]]; then
		printf '%s\n' "$1"
		return
	fi
	for cand in "$REPO_ROOT/build/rv64-sysroot" /usr/riscv64-linux-gnu; do
		if [[ -d "$cand" ]]; then
			printf '%s\n' "$cand"
			return
		fi
	done
	echo "qemu-desktop.sh: no RV64 sysroot found" >&2
	exit 1
}

resolve_rootfs() {
	if [[ -n ${1:-} ]]; then
		printf '%s\n' "$1"
		return
	fi
	for cand in \
		"$REPO_ROOT/build/weixin/desktop-rootfs" \
		"${XDG_DATA_HOME:-$HOME/.local/share}/craft64/rootfs" \
		"$HOME/Applications/desktop-rootfs" \
		"$REPO_ROOT/build/cross/aarch64-rootfs" \
		/usr/aarch64-linux-gnu; do
		if [[ -e "$cand/lib/ld-linux-aarch64.so.1" || -e "$cand/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1" ]]; then
			printf '%s\n' "$cand"
			return
		fi
	done
	echo "qemu-desktop.sh: no ARM64 rootfs found" >&2
	exit 1
}

resolve_craft64() {
	local tier=$1 explicit=${2:-}
	if [[ -n $explicit ]]; then
		printf '%s\n' "$explicit"
		return
	fi
	local release_tier=$tier
	[[ $release_tier == gc ]] && release_tier=rv64gc
	for cand in \
		"$REPO_ROOT/build/release-${release_tier}/craft64" \
		"$REPO_ROOT/build/rv64-cross-${release_tier}/craft64" \
		"$REPO_ROOT/build/rv64/craft64"; do
		if [[ -x "$cand" ]]; then
			printf '%s\n' "$cand"
			return
		fi
	done
	echo "qemu-desktop.sh: no RV64 craft64 binary found; build with 'make rv64-release-rva23' or 'make cross-build'" >&2
	exit 1
}

display_num() {
	local d=${1#:}
	if [[ ! $d =~ ^[0-9]+$ ]]; then
		echo "qemu-desktop.sh: invalid display '$1' (expected :N)" >&2
		exit 2
	fi
	printf '%s\n' "$d"
}

cmd_start() {
	local disp=":10" backend="xvnc" geom="1440x900" vnc_port=""
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--display) disp=$2; shift 2 ;;
			--backend) backend=$2; shift 2 ;;
			--geometry) geom=$2; shift 2 ;;
			--vnc-port) vnc_port=$2; shift 2 ;;
			-h|--help) usage; exit 0 ;;
			*) echo "qemu-desktop.sh start: unknown option: $1" >&2; exit 2 ;;
		esac
	done
	local num
	num=$(display_num "$disp")
	disp=":$num"
	vnc_port=${vnc_port:-$((5900 + num))}
	local dir="$STATE_BASE/display-$num"
	mkdir -p "$dir"

	if [[ -f "$dir/xserver.pid" ]] && kill -0 "$(cat "$dir/xserver.pid")" 2>/dev/null; then
		echo "Display $disp is already running (pid $(cat "$dir/xserver.pid"))"
		return 0
	fi

	case "$backend" in
		xvnc)
			command -v Xvnc >/dev/null 2>&1 || { echo "Xvnc not installed" >&2; exit 1; }
			Xvnc "$disp" -geometry "$geom" -depth 24 -rfbport "$vnc_port" \
				-localhost yes -SecurityTypes None -AlwaysShared \
				>"$dir/xserver.log" 2>&1 &
			echo $! > "$dir/xserver.pid"
			echo "$vnc_port" > "$dir/vnc.port"
			;;
		xvfb)
			command -v Xvfb >/dev/null 2>&1 || { echo "Xvfb not installed" >&2; exit 1; }
			Xvfb "$disp" -screen 0 "${geom}x24" -ac +extension GLX +render -noreset \
				>"$dir/xserver.log" 2>&1 &
			echo $! > "$dir/xserver.pid"
			rm -f "$dir/vnc.port"
			;;
		*)
			echo "qemu-desktop.sh: invalid --backend '$backend' (use xvnc|xvfb)" >&2
			exit 2
			;;
	esac
	echo "$backend" > "$dir/backend"

	local ready=0
	for _ in $(seq 1 40); do
		if [[ -S "/tmp/.X11-unix/X$num" ]]; then
			ready=1
			break
		fi
		sleep 0.1
	done
	if [[ $ready != 1 ]]; then
		echo "Failed to start $backend on $disp; see $dir/xserver.log" >&2
		cat "$dir/xserver.log" >&2 || true
		exit 1
	fi

	if command -v xfwm4 >/dev/null 2>&1; then
		DISPLAY="$disp" xfwm4 --compositor=off >"$dir/wm.log" 2>&1 &
		echo $! > "$dir/wm.pid"
		sleep 0.3
	fi

	if [[ $backend == xvnc ]]; then
		echo "Started Xvnc desktop on DISPLAY=$disp ($geom, VNC 127.0.0.1:$vnc_port)"
	else
		echo "Started Xvfb headless desktop on DISPLAY=$disp ($geom)"
	fi
}

cmd_stop() {
	local disp=":10"
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--display) disp=$2; shift 2 ;;
			*) echo "qemu-desktop.sh stop: unknown option: $1" >&2; exit 2 ;;
		esac
	done
	local num
	num=$(display_num "$disp")
	local dir="$STATE_BASE/display-$num"
	for f in wm.pid xserver.pid; do
		if [[ -f "$dir/$f" ]]; then
			local pid
			pid=$(cat "$dir/$f")
			kill "$pid" 2>/dev/null || true
			rm -f "$dir/$f"
		fi
	done
	rm -f "$dir/vnc.port"
	echo "Stopped display :$num"
}

cmd_status() {
	local disp=":10"
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--display) disp=$2; shift 2 ;;
			*) echo "qemu-desktop.sh status: unknown option: $1" >&2; exit 2 ;;
		esac
	done
	local num
	num=$(display_num "$disp")
	local dir="$STATE_BASE/display-$num"
	if [[ -f "$dir/xserver.pid" ]] && kill -0 "$(cat "$dir/xserver.pid")" 2>/dev/null; then
		local be port_info=""
		be=$(cat "$dir/backend" 2>/dev/null || echo unknown)
		if [[ -f "$dir/vnc.port" ]]; then
			port_info=" vnc=127.0.0.1:$(cat "$dir/vnc.port")"
		fi
		echo "display=:$num state=running backend=$be xserver_pid=$(cat "$dir/xserver.pid")${port_info}"
	else
		echo "display=:$num state=stopped"
	fi
	echo "sysroot=$(resolve_sysroot "")"
	echo "rootfs=$(resolve_rootfs "")"
}

cmd_screenshot() {
	local disp=":10" out=""
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--display) disp=$2; shift 2 ;;
			-*) echo "qemu-desktop.sh screenshot: unknown option: $1" >&2; exit 2 ;;
			*) out=$1; shift ;;
		esac
	done
	[[ -n $out ]] || { echo "Usage: qemu-desktop.sh screenshot [--display :N] <out.png>" >&2; exit 2; }
	command -v scrot >/dev/null 2>&1 || { echo "scrot not installed" >&2; exit 1; }
	DISPLAY="$disp" scrot -o "$out"
	echo "Saved screenshot to $out"
}

cmd_run() {
	local tier="rva23" vlen="" disp="" sysroot="" rootfs="" craft64="" gl="sw"
	local jit_stats=0 loader_timing=0 sandbox=0 artifact_cache=""
	local extra_env=()
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--tier) tier=$2; shift 2 ;;
			--vlen) vlen=$2; shift 2 ;;
			--display) disp=$2; shift 2 ;;
			--sysroot) sysroot=$2; shift 2 ;;
			--rootfs) rootfs=$2; shift 2 ;;
			--craft64) craft64=$2; shift 2 ;;
			--gl) gl=$2; shift 2 ;;
			--jit-stats) jit_stats=1; shift ;;
			--loader-timing) loader_timing=1; shift ;;
			--sandbox) sandbox=1; shift ;;
			--artifact-cache) artifact_cache=$2; shift 2 ;;
			--env) extra_env+=("$2"); shift 2 ;;
			--) shift; break ;;
			-h|--help) usage; exit 0 ;;
			*) break ;;
		esac
	done
	[[ $# -ge 1 ]] || { echo "qemu-desktop.sh run: missing ARM64 program" >&2; exit 2; }

	if [[ -z $vlen ]]; then
		if [[ $tier == gc || $tier == rv64gc ]]; then vlen=0; else vlen=256; fi
	fi

	local cpu bin sr rf
	cpu=$(resolve_cpu "$tier" "$vlen")
	bin=$(resolve_craft64 "$tier" "$craft64")
	sr=$(resolve_sysroot "$sysroot")
	rf=$(resolve_rootfs "$rootfs")

	local run_env=(
		"QEMU_LD_PREFIX=$sr"
		"QEMU_CPU=$cpu"
	)
	if [[ -n $disp ]]; then
		run_env+=("DISPLAY=$disp")
	fi
	case "$gl" in
		sw)
			run_env+=("LIBGL_ALWAYS_SOFTWARE=1" "CRAFT64_GRAPHICS_THUNKS=0")
			;;
		host)
			run_env+=("CRAFT64_GRAPHICS_THUNKS=1")
			;;
		*)
			echo "qemu-desktop.sh: invalid --gl '$gl' (use sw|host)" >&2
			exit 2
			;;
	esac
	if [[ ${#extra_env[@]} -gt 0 ]]; then
		run_env+=("${extra_env[@]}")
	fi

	local c64_args=(--engine jit --rootfs "$rf")
	[[ $jit_stats == 1 ]] && c64_args+=(--jit-stats)
	[[ $loader_timing == 1 ]] && c64_args+=(--loader-timing)
	[[ $sandbox == 1 ]] && c64_args+=(--sandbox)
	[[ -n $artifact_cache ]] && c64_args+=(--artifact-cache "$artifact_cache")

	exec env "${run_env[@]}" "${QEMU_RISCV64:-qemu-riscv64}" -L "$sr" -cpu "$cpu" \
		"$bin" "${c64_args[@]}" -- "$@"
}

cmd_sysroot() {
	local sysroot=${RV64_SYSROOT:-$REPO_ROOT/build/rv64-sysroot}
	local mirror=${UBUNTU_PORTS_MIRROR:-http://ports.ubuntu.com/ubuntu-ports}
	local suite=${RV64_SYSROOT_SUITE:-noble}
	local force=0
	while [[ $# -gt 0 ]]; do
		case "$1" in
			--out) sysroot=${2:?missing --out}; shift 2 ;;
			--mirror) mirror=${2:?missing --mirror}; shift 2 ;;
			--force) force=1; shift ;;
			-h|--help) usage; exit 0 ;;
			*) echo "qemu-desktop.sh sysroot: unknown option: $1" >&2; exit 2 ;;
		esac
	done
	if [[ $force == 0 && -f "$sysroot/.craft64-sysroot-ready" ]]; then
		echo "RV64 sysroot already ready at $sysroot (use --force to rebuild)"
		return 0
	fi
	c64_require_cmds curl dpkg-deb python3
	local stage="${sysroot}.tmp.$$"
	local work
	work=$(mktemp -d)
	trap 'rm -rf -- "$stage" "$work"' RETURN
	mkdir -p "$stage/usr/lib/riscv64-linux-gnu" "$stage/usr/bin" "$stage/etc" "$work/debs"
	ln -s usr/lib "$stage/lib"
	ln -s usr/bin "$stage/bin"
	local pkgs=(
		libc6 libstdc++6 libgcc-s1 libatomic1
		zlib1g libzstd1 liblz4-1 libbrotli1 liblzma5 libbz2-1.0 libwebp7 libxxhash0 libssl3t64 libpixman-1-0
		libx11-6 libx11-xcb1 libxcb1 libxext6 libxrender1 libxfixes3
		libegl1 libgles2 libgl1 libglx-mesa0 libegl-mesa0 libgbm1 libdrm2
		libvulkan1 mesa-vulkan-drivers libwayland-client0 libwayland-egl1
	)
	local skip="debconf,dpkg,perl-base,sensible-utils,ucf,adduser,base-files,base-passwd,coreutils,dash,bash,init-system-helpers,systemd,udev,dbus,fontconfig-config,fonts-dejavu-core,x11-common,xkb-data,iso-codes,shared-mime-info,libglib2.0-data,ca-certificates,openssl,locales,tzdata"
	python3 -B "$REPO_ROOT/tools/lib/apt_fetch.py" \
		--base-url "$mirror" \
		--index "dists/$suite/main/binary-riscv64/Packages.gz" \
		--index "dists/$suite/universe/binary-riscv64/Packages.gz" \
		--index "dists/$suite-updates/main/binary-riscv64/Packages.gz" \
		--index "dists/$suite-updates/universe/binary-riscv64/Packages.gz" \
		--out "$stage" --cache-dir "$work/debs" --extractor dpkg \
		--skip "$skip" --normalize-symlinks "usr/lib,etc/alternatives" "${pkgs[@]}"
	if [[ ! -e "$stage/lib/ld-linux-riscv64-lp64d.so.1" && -e "$stage/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1" ]]; then
		ln -sf riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1 "$stage/usr/lib/ld-linux-riscv64-lp64d.so.1"
	fi
	printf '/usr/lib/riscv64-linux-gnu\n/lib/riscv64-linux-gnu\n/usr/lib\n/lib\n' > "$stage/etc/ld.so.conf"
	date -u +"%Y-%m-%dT%H:%M:%SZ" > "$stage/.craft64-sysroot-ready"
	rm -rf -- "$sysroot"
	mv "$stage" "$sysroot"
	echo "RV64 sysroot ready at $sysroot ($(du -sh "$sysroot" | awk '{print $1}'))"
}

cmd=${1:-}
shift || true
case "$cmd" in
	sysroot) cmd_sysroot "$@" ;;
	start) cmd_start "$@" ;;
	stop) cmd_stop "$@" ;;
	status) cmd_status "$@" ;;
	screenshot) cmd_screenshot "$@" ;;
	run) cmd_run "$@" ;;
	-h|--help|"") usage ;;
	*) echo "qemu-desktop.sh: unknown command '$cmd'" >&2; exit 2 ;;
esac
