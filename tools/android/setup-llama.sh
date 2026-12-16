#!/usr/bin/env bash
set -euo pipefail

# Cross-compile llama.cpp (llama-simple, llama-bench) for Android arm64-v8a
# using the Android NDK, fetch a compact GGUF model (SmolLM2-135M-Instruct Q4_K_M),
# and install wrappers locally or onto an RV64 host (RV64_HOST=<user@host>).
#
# Usage:
#   ./tools/android/setup-llama.sh [--rootfs DIR] [--bin-dir DIR] [--no-model]
#   RV64_HOST=<user@rv64-host> ./tools/android/setup-llama.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RV64_HOST="${RV64_HOST:-}"
ANDROID_API="${ANDROID_API:-30}"
ROOTFS="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
SRC_DIR="$ROOT/build/android/llama.cpp"
BUILD_DIR="$ROOT/build/android/llama-build"
OUT_BIN="$ROOT/build/android/llama-bin"
MODEL_DIR="$ROOT/build/android/models"
MODEL_NAME="${LLAMA_MODEL_NAME:-SmolLM2-135M-Instruct-Q4_K_M.gguf}"
MODEL_URL="${LLAMA_MODEL_URL:-https://huggingface.co/bartowski/SmolLM2-135M-Instruct-GGUF/resolve/main/SmolLM2-135M-Instruct-Q4_K_M.gguf}"
WITH_MODEL=1

while [[ $# -gt 0 ]]; do
	case "$1" in
	--rootfs)
		ROOTFS="$2"
		shift 2
		;;
	--bin-dir)
		BIN_DIR="$2"
		shift 2
		;;
	--no-model)
		WITH_MODEL=0
		shift
		;;
	-h|--help)
		sed -n '3,10p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

find_ndk() {
	if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME:-}/toolchains/llvm/prebuilt" ]]; then
		printf '%s\n' "$ANDROID_NDK_HOME"
		return 0
	fi
	local cand
	for cand in "$ROOT/build/android"/android-ndk-* "$HOME/Android/Sdk/ndk"/* /opt/android-ndk*; do
		if [[ -d "$cand/toolchains/llvm/prebuilt" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	echo "Android NDK not found. Set ANDROID_NDK_HOME or place NDK under build/android/android-ndk-*" >&2
	exit 1
}

build_llama() {
	if [[ -x "$OUT_BIN/llama-simple" && -x "$OUT_BIN/llama-bench" ]]; then
		echo "[android-llama] using cached Android arm64-v8a binaries in $OUT_BIN"
		return 0
	fi
	local ndk
	ndk="$(find_ndk)"
	local ndk_bin
	ndk_bin="$(echo "$ndk"/toolchains/llvm/prebuilt/*/bin | awk '{print $1}')"
	if [[ ! -d "$SRC_DIR/.git" ]]; then
		mkdir -p "$(dirname "$SRC_DIR")"
		git clone --depth 1 https://github.com/ggml-org/llama.cpp.git "$SRC_DIR"
	fi
	cmake -S "$SRC_DIR" -B "$BUILD_DIR" \
		-DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
		-DANDROID_ABI=arm64-v8a \
		-DANDROID_PLATFORM="android-${ANDROID_API}" \
		-DANDROID_STL=c++_static \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF \
		-DGGML_OPENMP=OFF \
		-DGGML_NATIVE=OFF \
		-DGGML_CPU_KLEIDIAI=OFF \
		-DGGML_LLAMAFILE=OFF \
		-DLLAMA_BUILD_TESTS=OFF \
		-DLLAMA_BUILD_EXAMPLES=ON \
		-DLLAMA_BUILD_TOOLS=ON \
		-DLLAMA_BUILD_SERVER=OFF \
		-DLLAMA_CURL=OFF \
		-DLLAMA_OPENSSL=OFF
	cmake --build "$BUILD_DIR" --target llama-bench llama-simple -j"$(nproc)"
	mkdir -p "$OUT_BIN"
	for b in llama-bench llama-simple; do
		cp "$BUILD_DIR/bin/$b" "$OUT_BIN/$b"
		"$ndk_bin/llvm-strip" --strip-all "$OUT_BIN/$b"
	done
}

fetch_model() {
	if [[ "$WITH_MODEL" -eq 0 ]]; then
		return 0
	fi
	mkdir -p "$MODEL_DIR"
	local path="$MODEL_DIR/$MODEL_NAME"
	if [[ -s "$path" ]]; then
		echo "[android-llama] using cached GGUF model: $path"
		return 0
	fi
	echo "[android-llama] downloading $MODEL_NAME"
	curl -fL --retry 3 "$MODEL_URL" -o "$path.tmp"
	mv "$path.tmp" "$path"
}

install_wrappers() {
	cat <<'SH'
set -euo pipefail
ROOTFS="$1"
BIN_DIR="$2"
MODEL_NAME="$3"
APP_DIR="$HOME/Applications/android"
MODEL_DST="$HOME/Applications/android/models"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$APP_DIR" "$BIN_DIR" "$MODEL_DST" "$ROOTFS/system/bin" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

# Remove legacy wrapper and launcher scripts; invoke via `craft64 shell android -- llama-simple|llama-bench`.
rm -f "$APP_DIR/run-android-llama.sh" "$APP_DIR/run-android-llama-bench.sh" \
	"$APP_DIR/demo-android-llama.sh" "$APP_DIR/launch-android-llama-desktop.sh" \
	"$BIN_DIR/craft64-android-llama" "$BIN_DIR/craft64-android-llama-bench"

python3 - "$ICON_DIR/craft64-android-llama.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = x - 64, y - 64
		dist = (dx * dx + dy * dy) ** 0.5
		if dist < 56:
			r, g, b, a = 42, 30, 88, 255
			# 4-point AI spark star
			if (abs(dx) ** 0.5 + abs(dy) ** 0.5) < 6.0:
				r, g, b = 110, 232, 255
			elif (abs(dx) ** 0.5 + abs(dy) ** 0.5) < 6.9:
				r, g, b = 192, 132, 252
		elif dist < 60:
			r, g, b, a = 120, 210, 255, 255
		else:
			r, g, b, a = 0, 0, 0, 0
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-android-llama.png" "$XDG_ICONS/craft64-android-llama.png"

cat >"$XDG_APPS/craft64-android-llama.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Llama.cpp
Comment=Local LLM inference and benchmark (SmolLM2-135M)
Exec=$BIN_DIR/craft64 shell android --terminal --hold -- llama-simple -m $MODEL_DST/$MODEL_NAME -n 32 "RISC-V is an open instruction set architecture that"
Icon=$XDG_ICONS/craft64-android-llama.png
Terminal=false
Categories=Development;
EOF
chmod 755 "$XDG_APPS/craft64-android-llama.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-android-llama.desktop" "$HOME/Desktop/Android-Llama.desktop"
	command -v craft64-trust-desktop >/dev/null 2>&1 && craft64-trust-desktop "$HOME/Desktop/Android-Llama.desktop" || true
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
SH
}

build_llama
fetch_model

if [[ -n "$RV64_HOST" ]]; then
	echo "[android-llama] deploying binaries to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/android-rootfs/system/bin" "$HOME/Applications/android/models"'
	scp -q "$OUT_BIN/llama-simple" "$OUT_BIN/llama-bench" \
		"$RV64_HOST:Applications/android-rootfs/system/bin/"
	if [[ "$WITH_MODEL" -eq 1 ]]; then
		local_size="$(stat -c%s "$MODEL_DIR/$MODEL_NAME")"
		remote_size="$(ssh "$RV64_HOST" "stat -c%s \"\$HOME/Applications/android/models/$MODEL_NAME\" 2>/dev/null || echo 0")"
		if [[ "$remote_size" != "$local_size" ]]; then
			echo "[android-llama] uploading $MODEL_NAME to $RV64_HOST"
			scp -q "$MODEL_DIR/$MODEL_NAME" "$RV64_HOST:Applications/android/models/$MODEL_NAME"
		else
			echo "[android-llama] model already present on $RV64_HOST"
		fi
	fi
	install_wrappers | ssh "$RV64_HOST" "bash -s -- \"\$HOME/Applications/android-rootfs\" \"\$HOME/.local/bin\" $(printf '%q' "$MODEL_NAME")"
else
	mkdir -p "$ROOTFS/system/bin" "$HOME/Applications/android/models"
	install -m 755 "$OUT_BIN/llama-simple" "$ROOTFS/system/bin/llama-simple"
	install -m 755 "$OUT_BIN/llama-bench" "$ROOTFS/system/bin/llama-bench"
	if [[ "$WITH_MODEL" -eq 1 && "$MODEL_DIR/$MODEL_NAME" != "$HOME/Applications/android/models/$MODEL_NAME" ]]; then
		cp -f "$MODEL_DIR/$MODEL_NAME" "$HOME/Applications/android/models/$MODEL_NAME"
	fi
	install_wrappers | bash -s -- "$ROOTFS" "$BIN_DIR" "$MODEL_NAME"
fi
echo "[android-llama] done"
