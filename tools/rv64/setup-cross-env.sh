#!/usr/bin/env bash
# End-to-end reusable provisioner for RV64 boards (SpacemiT K1/K3, SiFive P550, etc.):
# 1) Cross-build and atomically deploy CRaft64 (auto-detecting rv64gc/rva22/rva23)
# 2) Provision Android 13 ARM64 Bionic rootfs ($HOME/Applications/android-rootfs)
# 3) Deploy Android showcase apps & wrappers ($HOME/Applications/android, $HOME/.local/bin)
# 4) Deploy Darwin macOS/iOS/arm64e/Universal Mach-O apps ($HOME/Applications/darwin)
# 5) Optionally run on-device CLI + hardware GPU/X11 verification (--verify)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

RV64_HOST="${RV64_HOST:-}"
DO_INSTALL=1
DO_ANDROID=1
DO_DARWIN=1
DO_LLAMA=1
DO_VERIFY=0
DISPLAY_OVERRIDE=""

usage() {
	cat <<EOF
Usage: RV64_HOST=<user@rv64-host> $0 [OPTIONS]
  --skip-install     Skip cross-building and deploying craft64 binaries
  --skip-android     Skip Android rootfs, Termux, and Android showcase deployment
  --skip-darwin      Skip Darwin Mach-O probes and Homebrew macOS CLI deployment
  --skip-llama       Skip Android NDK llama.cpp + GGUF model deployment
  --verify           Run on-device Android + Darwin CLI, GPU, and LLM checks
  --display DISP     X11 DISPLAY to use during --verify (auto-detected if omitted)
  -h, --help         Show this help
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--skip-install) DO_INSTALL=0; shift ;;
		--skip-android) DO_ANDROID=0; shift ;;
		--skip-darwin) DO_DARWIN=0; shift ;;
		--skip-llama) DO_LLAMA=0; shift ;;
		--verify) DO_VERIFY=1; shift ;;
		--display) DISPLAY_OVERRIDE="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
	esac
done

if [[ -z "$RV64_HOST" ]]; then
	usage >&2
	exit 1
fi

export RV64_HOST

if [[ "$DO_INSTALL" == 1 ]]; then
	echo "==> [1/6] Deploying CRaft64 to $RV64_HOST"
	"$ROOT/tools/rv64/install.sh"
fi

if [[ "$DO_ANDROID" == 1 ]]; then
	echo "==> [2/6] Provisioning Android ARM64 rootfs on $RV64_HOST"
	"$ROOT/tools/android/setup.sh" rootfs
	echo "==> [3/6] Deploying Android NDK apps & GLES3 3D benchmark on $RV64_HOST"
	"$ROOT/tools/android/setup.sh" apps
	echo "==> [4/6] Deploying Termux official aarch64 packages on $RV64_HOST"
	"$ROOT/tools/android/setup.sh" termux --no-test
	if [[ "$DO_LLAMA" == 1 ]]; then
		echo "==> [5/6] Deploying Android NDK llama.cpp + GGUF model on $RV64_HOST"
		"$ROOT/tools/android/setup.sh" llama
	fi
fi

if [[ "$DO_DARWIN" == 1 ]]; then
	echo "==> [6/6] Deploying Darwin Mach-O & Homebrew Apple Silicon apps on $RV64_HOST"
	"$ROOT/tools/darwin/setup.sh" env
	"$ROOT/tools/darwin/setup.sh" homebrew --no-test
fi

if [[ "$DO_VERIFY" == 1 ]]; then
	echo "==> Running on-device verification on $RV64_HOST"
	ssh -- "$RV64_HOST" "DISPLAY_OVERRIDE=$(printf '%q' "$DISPLAY_OVERRIDE") bash -s" <<'REMOTE'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"

detect_display() {
	if [[ -n "${DISPLAY_OVERRIDE:-}" ]]; then
		printf '%s\n' "$DISPLAY_OVERRIDE"
		return
	fi
	local sock num
	for sock in /tmp/.X11-unix/X*; do
		[[ -S "$sock" ]] || continue
		if [[ -O "$sock" ]]; then
			num="${sock##*/X}"
			printf ':%s\n' "$num"
			return
		fi
	done
	printf ''
}

detect_xauthority() {
	local disp="$1"
	if [[ -n "${XAUTHORITY:-}" && -r "${XAUTHORITY:-}" ]]; then
		printf '%s\n' "$XAUTHORITY"
		return
	fi
	if [[ -n "$disp" ]]; then
		local auth
		auth="$(ps -eo args= | awk -v d="$disp" '
			index($0, " " d " ") || $0 ~ (" " d "$") {
				for (i = 1; i < NF; ++i) {
					if ($i == "-auth") { print $(i + 1); exit }
				}
			}')"
		if [[ -n "$auth" && -r "$auth" ]]; then
			printf '%s\n' "$auth"
			return
		fi
	fi
	if [[ -r "$HOME/.Xauthority" ]]; then
		printf '%s\n' "$HOME/.Xauthority"
		return
	fi
	printf ''
}

DISP="$(detect_display)"
XAUTH="$(detect_xauthority "$DISP")"
echo "Host=$(hostname) ISA=$(awk -F: '/^isa[[:space:]]*:/ {gsub(/[[:space:]]/, "", $2); print $2; exit}' /proc/cpuinfo) DISPLAY=${DISP:-none} XAUTHORITY=${XAUTH:-none}"
craft64 --version
if command -v craft64-app >/dev/null 2>&1; then
	echo "[verify] Registered apps:"
	craft64 app list
fi
if command -v craft64-shell >/dev/null 2>&1 && [[ -x "$HOME/Applications/android-rootfs/system/bin/sh" ]]; then
	echo "[verify] Android shell (/system/bin/sh mksh):"
	craft64 shell android -- /system/bin/sh -c 'echo ANDROID_SHELL_OK'
fi

if [[ -x "$HOME/Applications/android-rootfs/system/bin/toybox" ]]; then
	echo "[verify] Android Bionic toybox:"
	craft64 shell android -- toybox echo ANDROID_TOYBOX_OK
	echo "[verify] Android NDK pthread/TLS/dlopen/C++:"
	craft64 shell android -- craft64-android-ndk-check-bin
	echo "[verify] Android GLES3 3D showcase:"
	if [[ -n "$DISP" ]]; then
		DISPLAY="$DISP" XAUTHORITY="$XAUTH" CRAFT64_GFX_TRACE=1 craft64 shell android --gui -- gles3 --frames 60
		echo "[verify] Android GLES3 multi-scene 3D benchmark:"
		DISPLAY="$DISP" XAUTHORITY="$XAUTH" craft64 shell android --gui -- gles3-bench --frames 60
	else
		CRAFT64_EGL_SURFACELESS=1 CRAFT64_GFX_TRACE=1 craft64 shell android --gui -- gles3 --frames 60
		echo "[verify] Android GLES3 multi-scene 3D benchmark (surfaceless):"
		CRAFT64_EGL_SURFACELESS=1 craft64 shell android --gui -- gles3-bench --frames 60
	fi
fi

if [[ -x "$HOME/Applications/android-rootfs/data/data/com.termux/files/usr/bin/jq" ]]; then
	echo "[verify] Termux official aarch64 packages (jq, lua, sqlite3):"
	printf '{"runtime":"CRaft64","guest":"Termux-aarch64","nums":[1,2,3,4]}\n' | \
		craft64 shell android -- jq -c '{runtime, guest, sum: (.nums | add)}'
	craft64 shell android -- lua -e 'print("Termux " .. _VERSION .. " sum=" .. (10+20+12))'
	craft64 shell android -- sqlite3 :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
fi

if [[ -x "$HOME/Applications/android-rootfs/system/bin/llama-simple" ]]; then
	echo "[verify] Android arm64-v8a llama.cpp inference (SmolLM2-135M):"
	craft64 shell android -- llama-simple -m "$HOME/Applications/android/models/SmolLM2-135M-Instruct-Q4_K_M.gguf" \
		-n 16 "RISC-V is an open instruction set architecture that"
fi

if [[ -x "$HOME/.brew-macos/bin/figlet" ]]; then
	echo "[verify] Homebrew Apple Silicon macOS arm64_sequoia (figlet, tree, qjs):"
	craft64 shell darwin -- figlet "CRaft64"
	craft64 shell darwin -- tree -L 1 "$HOME/.brew-macos/Cellar"
	craft64 shell darwin -- qjs -e 'const t0=Date.now(); let s=0n; for(let i=1n;i<=5000n;i++) s+=i*i; console.log("QuickJS arm64_sequoia:", s.toString(), "ms="+(Date.now()-t0));'
fi

if [[ -x "$HOME/Applications/darwin/macos-probe" ]]; then
	echo "[verify] Darwin macOS/arm64e/iOS/Universal Mach-O probes:"
	for bin in macos-probe macos-arm64e-probe ios-probe universal-probe; do
		printf '%s: ' "$bin"
		craft64 shell darwin -- "$bin"
	done
	echo "[verify] Darwin arm64e graphical showcase:"
	if command -v python3 >/dev/null 2>&1; then
		DISPLAY="$DISP" XAUTHORITY="$XAUTH" python3 -c '
import subprocess, time
t0 = time.monotonic()
subprocess.run(["craft64", "shell", "darwin", "--gui", "--", "macos-gfx"], check=True)
print(f"darwin_gfx_ms={(time.monotonic() - t0) * 1000.0:.1f}")
'
	else
		DISPLAY="$DISP" XAUTHORITY="$XAUTH" craft64 shell darwin --gui -- macos-gfx
	fi
fi
REMOTE
fi
