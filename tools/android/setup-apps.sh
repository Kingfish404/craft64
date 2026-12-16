#!/usr/bin/env bash
# Build and install ARM64 Android Bionic showcase apps (GLES3 3D demo, NDK check, Toybox CLI)
# locally or onto an RV64 host (RV64_HOST=<user@host>), with XDG launcher wrappers and icons.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

RV64_HOST="${RV64_HOST:-}"
ANDROID_API="${ANDROID_API:-30}"
BUILD_OUT="${ANDROID_APPS_BUILD:-$ROOT/build/android/apps}"
NDK_DIR="${ANDROID_NDK_HOME:-}"

if [[ -z "$NDK_DIR" ]]; then
	for cand in "$ROOT/build/android"/android-ndk-* "$HOME/Android/Sdk/ndk"/* /opt/android-ndk*; do
		if [[ -d "$cand/toolchains/llvm/prebuilt" ]]; then
			NDK_DIR="$cand"
			break
		fi
	done
fi

if [[ -z "$NDK_DIR" || ! -d "$NDK_DIR" ]]; then
	echo "Android NDK not found. Set ANDROID_NDK_HOME or place NDK under build/android/android-ndk-*" >&2
	exit 1
fi

NDK_BIN="$(echo "$NDK_DIR"/toolchains/llvm/prebuilt/*/bin)"
CC_A64="$NDK_BIN/aarch64-linux-android${ANDROID_API}-clang"
CXX_A64="$NDK_BIN/aarch64-linux-android${ANDROID_API}-clang++"
if [[ ! -x "$CC_A64" ]]; then
	echo "NDK compiler not found: $CC_A64" >&2
	exit 1
fi

mkdir -p "$BUILD_OUT"
"$CC_A64" -std=c17 -O2 -Wall -Wextra \
	"$ROOT/tools/android/apps/gles3_demo.c" -lEGL -lGLESv3 -llog -lm \
	-o "$BUILD_OUT/craft64-android-gles3-bin"
"$CC_A64" -std=c17 -O2 -Wall -Wextra \
	"$ROOT/tools/android/apps/gles3_bench.c" -lEGL -lGLESv3 -lm \
	-o "$BUILD_OUT/craft64-android-gles3-bench-bin"
"$CXX_A64" -O2 -Wall -Wextra -shared -fPIC -fexceptions \
	"$ROOT/tools/android/apps/ndk_plugin.cpp" -static-libstdc++ \
	-o "$BUILD_OUT/libcraft64_ndk_plugin.so"
"$CC_A64" -std=c17 -O2 -Wall -Wextra \
	"$ROOT/tools/android/apps/ndk_check.c" -ldl \
	-o "$BUILD_OUT/craft64-android-ndk-check-bin"

# Generate a clean 128x128 PNG icon (pure Python stdlib, zero external deps).
python3 - "$BUILD_OUT/craft64-android-gles3.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = x - 64, y - 64
		dist = (dx * dx + dy * dy) ** 0.5
		if dist < 54:
			r, g, b, a = 46, 184, 114, 255
			if abs(dx) + abs(dy) < 30:
				r, g, b = 245, 200, 66
		elif dist < 60:
			r, g, b, a = 24, 52, 92, 255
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

install_script() {
	cat <<'SH'
set -euo pipefail
STAGE="$1"
APP_DIR="$HOME/Applications/android"
ROOTFS="$HOME/Applications/android-rootfs"
BIN_DIR="$HOME/.local/bin"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"

mkdir -p "$APP_DIR" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"
mkdir -p "$ROOTFS/system/bin" "$ROOTFS/system/lib64"

install -m 755 "$STAGE/craft64-android-gles3-bin" "$ROOTFS/system/bin/craft64-android-gles3-bin"
install -m 755 "$STAGE/craft64-android-gles3-bench-bin" "$ROOTFS/system/bin/craft64-android-gles3-bench-bin"
install -m 755 "$STAGE/craft64-android-ndk-check-bin" "$ROOTFS/system/bin/craft64-android-ndk-check-bin"
install -m 755 "$STAGE/libcraft64_ndk_plugin.so" "$ROOTFS/system/lib64/libcraft64_ndk_plugin.so"
install -m 644 "$STAGE/craft64-android-gles3.png" "$ICON_DIR/craft64-android-gles3.png"
install -m 644 "$STAGE/craft64-android-gles3.png" "$XDG_ICONS/craft64-android-gles3.png"

ln -sfn craft64-android-gles3-bin "$ROOTFS/system/bin/gles3"
ln -sfn craft64-android-gles3-bench-bin "$ROOTFS/system/bin/gles3-bench"
ln -sfn craft64-android-ndk-check-bin "$ROOTFS/system/bin/ndk-check"

# Remove legacy wrapper/launcher scripts; all Android tools run via `craft64 shell android`.
rm -f "$APP_DIR/run-android-gles3.sh" "$APP_DIR/run-android-gles3-bench.sh" \
	"$APP_DIR/run-android-toybox.sh" "$APP_DIR/run-android-ndk-check.sh" \
	"$APP_DIR/demo-android-gles3-bench.sh" "$APP_DIR/launch-android-gles3-bench-desktop.sh" \
	"$BIN_DIR/craft64-android-gles3" "$BIN_DIR/craft64-android-gles3-bench" \
	"$BIN_DIR/craft64-android-toybox" "$BIN_DIR/craft64-android-ndk-check"

cat >"$XDG_APPS/craft64-android-gles3.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=GLES3 3D Demo
Comment=OpenGL ES 3.0 3D graphics showcase
Exec=$BIN_DIR/craft64 shell android --gui --title "GLES3 3D Demo" -- gles3 --frames 600
Icon=$XDG_ICONS/craft64-android-gles3.png
Terminal=false
Categories=Graphics;
EOF
chmod 755 "$XDG_APPS/craft64-android-gles3.desktop"

python3 - "$ICON_DIR/craft64-android-gles3-bench.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = x - 64, y - 64
		dist = (dx * dx + dy * dy) ** 0.5
		if dist < 56:
			r, g, b, a = 18, 34, 62, 255
			if abs(dx) + abs(dy) < 38:
				if dx < 0 and dy < 0:
					r, g, b = 46, 204, 132
				elif dx >= 0 and dy < 0:
					r, g, b = 64, 180, 232
				else:
					r, g, b = 248, 196, 58
		elif dist < 60:
			r, g, b, a = 70, 218, 150, 255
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
install -m 644 "$ICON_DIR/craft64-android-gles3-bench.png" "$XDG_ICONS/craft64-android-gles3-bench.png"

cat >"$XDG_APPS/craft64-android-gles3-bench.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=GLES3 Benchmark
Comment=OpenGL ES 3.0 multi-scene 3D GPU benchmark
Exec=$BIN_DIR/craft64 shell android --terminal --hold --gui --title "GLES3 Benchmark" -- gles3-bench --frames 120
Icon=$XDG_ICONS/craft64-android-gles3-bench.png
Terminal=false
Categories=Graphics;
EOF
chmod 755 "$XDG_APPS/craft64-android-gles3-bench.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-android-gles3.desktop" "$HOME/Desktop/Android-GLES3.desktop"
	install -m 755 "$XDG_APPS/craft64-android-gles3-bench.desktop" "$HOME/Desktop/Android-GLES3-Bench.desktop"
	command -v craft64-trust-desktop >/dev/null 2>&1 && \
		craft64-trust-desktop "$HOME/Desktop/Android-GLES3.desktop" "$HOME/Desktop/Android-GLES3-Bench.desktop" || true
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "Installed Android apps in $ROOTFS/system/bin (run via: craft64 shell android)"
SH
}

if [[ -n "$RV64_HOST" ]]; then
	remote_tmp="$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-android-apps.XXXXXXXX)"
	scp -q \
		"$BUILD_OUT/craft64-android-gles3-bin" \
		"$BUILD_OUT/craft64-android-gles3-bench-bin" \
		"$BUILD_OUT/craft64-android-ndk-check-bin" \
		"$BUILD_OUT/libcraft64_ndk_plugin.so" \
		"$BUILD_OUT/craft64-android-gles3.png" \
		"$RV64_HOST:$remote_tmp/"
	install_script | ssh -- "$RV64_HOST" "bash -s -- $(printf '%q' "$remote_tmp"); rm -rf -- $(printf '%q' "$remote_tmp")"
else
	install_script | bash -s -- "$BUILD_OUT"
fi
