#!/usr/bin/env bash
# Build and install Apple Silicon macOS (arm64/arm64e/Universal) and iOS (arm64) Mach-O
# probe and graphical showcase binaries locally or onto an RV64 host (RV64_HOST=<user@host>).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

RV64_HOST="${RV64_HOST:-}"
BUILD_OUT="${DARWIN_APPS_BUILD:-$ROOT/build/darwin/apps}"

command -v clang >/dev/null 2>&1 || { echo "clang is required" >&2; exit 1; }
command -v ld64.lld >/dev/null 2>&1 || { echo "ld64.lld is required" >&2; exit 1; }

mkdir -p "$BUILD_OUT"

clang --target=arm64-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$ROOT/tools/darwin/apps/darwin_probe.c" -o "$BUILD_OUT/macos-probe.o"
ld64.lld -arch arm64 -platform_version macos 14.0 14.0 -e __start \
	"$BUILD_OUT/macos-probe.o" -o "$BUILD_OUT/macos-probe"

clang --target=arm64e-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$ROOT/tools/darwin/apps/darwin_probe.c" -o "$BUILD_OUT/macos-arm64e-probe.o"
ld64.lld -arch arm64e -platform_version macos 14.0 14.0 -e __start \
	"$BUILD_OUT/macos-arm64e-probe.o" -o "$BUILD_OUT/macos-arm64e-probe"

clang --target=arm64-apple-ios17 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$ROOT/tools/darwin/apps/darwin_probe.c" -o "$BUILD_OUT/ios-probe.o"
ld64.lld -arch arm64 -platform_version ios 17.0 17.0 -e __start \
	"$BUILD_OUT/ios-probe.o" -o "$BUILD_OUT/ios-probe"

if command -v llvm-lipo >/dev/null 2>&1; then
	printf '.globl __start\n__start:\n\tret\n' | \
		clang --target=x86_64-apple-macos14 -c -x assembler - -o "$BUILD_OUT/x86-stub.o"
	ld64.lld -arch x86_64 -platform_version macos 14.0 14.0 -e __start \
		"$BUILD_OUT/x86-stub.o" -o "$BUILD_OUT/x86-stub"
	llvm-lipo -create "$BUILD_OUT/x86-stub" "$BUILD_OUT/macos-probe" \
		-output "$BUILD_OUT/universal-probe"
else
	cp "$BUILD_OUT/macos-probe" "$BUILD_OUT/universal-probe"
fi

clang --target=arm64e-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$ROOT/tools/darwin/apps/darwin_gfx.c" -o "$BUILD_OUT/macos-gfx.o"
ld64.lld -arch arm64e -platform_version macos 14.0 14.0 -e __start \
	"$BUILD_OUT/macos-gfx.o" -o "$BUILD_OUT/macos-gfx"

python3 - "$BUILD_OUT/craft64-darwin-gfx.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = x - 64, y - 64
		dist = (dx * dx + dy * dy) ** 0.5
		if dist < 54:
			r, g, b, a = 58, 92, 198, 255
			if abs(dx) + abs(dy) < 32:
				r, g, b = 250, 195, 40
		elif dist < 60:
			r, g, b, a = 24, 34, 72, 255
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
APP_DIR="$HOME/Applications/darwin"
BIN_DIR="$HOME/.local/bin"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"

mkdir -p "$APP_DIR" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"
install -m 755 "$STAGE/macos-probe" "$APP_DIR/macos-probe"
install -m 755 "$STAGE/macos-arm64e-probe" "$APP_DIR/macos-arm64e-probe"
install -m 755 "$STAGE/ios-probe" "$APP_DIR/ios-probe"
install -m 755 "$STAGE/universal-probe" "$APP_DIR/universal-probe"
install -m 755 "$STAGE/macos-gfx" "$APP_DIR/macos-gfx"
install -m 644 "$STAGE/craft64-darwin-gfx.png" "$ICON_DIR/craft64-darwin-gfx.png"
install -m 644 "$STAGE/craft64-darwin-gfx.png" "$XDG_ICONS/craft64-darwin-gfx.png"

cat >"$APP_DIR/run-darwin-probe.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
DIR="$HOME/Applications/darwin"
target="${1:-all}"
case "$target" in
	macos) exec "$CRAFT64" "$DIR/macos-probe" ;;
	arm64e) exec "$CRAFT64" "$DIR/macos-arm64e-probe" ;;
	ios) exec "$CRAFT64" "$DIR/ios-probe" ;;
	universal) exec "$CRAFT64" "$DIR/universal-probe" ;;
	all)
		for bin in macos-probe macos-arm64e-probe ios-probe universal-probe; do
			printf '%s: ' "$bin"
			"$CRAFT64" "$DIR/$bin"
		done
		;;
	*) echo "Usage: craft64-darwin-probe [all|macos|arm64e|ios|universal]" >&2; exit 2 ;;
esac
EOF

cat >"$APP_DIR/run-darwin-gfx.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
if [[ -z "${DISPLAY+x}" ]]; then
	for sock in /tmp/.X11-unix/X*; do
		[[ -S "$sock" && -O "$sock" ]] && { export DISPLAY=":${sock##*/X}"; break; }
	done
	export DISPLAY="${DISPLAY:-:0}"
fi
if [[ -n "${DISPLAY:-}" && -z "${XAUTHORITY:-}" ]]; then
	auth="$(ps -eo args= | awk -v d="$DISPLAY" '
		index($0, " " d " ") || $0 ~ (" " d "$") {
			for (i = 1; i < NF; ++i) if ($i == "-auth") { print $(i + 1); exit }
		}')"
	if [[ -n "$auth" && -r "$auth" ]]; then
		export XAUTHORITY="$auth"
	elif [[ -r "$HOME/.Xauthority" ]]; then
		export XAUTHORITY="$HOME/.Xauthority"
	fi
fi
exec "$CRAFT64" --desktop "$HOME/Applications/darwin/macos-gfx" "$@"
EOF

chmod 755 "$APP_DIR/run-darwin-probe.sh" "$APP_DIR/run-darwin-gfx.sh"
ln -sfn "$APP_DIR/run-darwin-probe.sh" "$BIN_DIR/craft64-darwin-probe"
ln -sfn "$APP_DIR/run-darwin-gfx.sh" "$BIN_DIR/craft64-darwin-gfx"

cat >"$XDG_APPS/craft64-darwin-gfx.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Darwin Graphics
Comment=arm64e graphics showcase
Exec=$BIN_DIR/craft64-darwin-gfx
Icon=$XDG_ICONS/craft64-darwin-gfx.png
Terminal=false
Categories=Graphics;
EOF
chmod 755 "$XDG_APPS/craft64-darwin-gfx.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-darwin-gfx.desktop" "$HOME/Desktop/Darwin-GFX.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Darwin-GFX.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Darwin-GFX.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/Darwin-GFX.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "Installed Darwin Mach-O apps in $APP_DIR and $BIN_DIR"
SH
}

if [[ -n "$RV64_HOST" ]]; then
	remote_tmp="$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-darwin-apps.XXXXXXXX)"
	scp -q \
		"$BUILD_OUT/macos-probe" \
		"$BUILD_OUT/macos-arm64e-probe" \
		"$BUILD_OUT/ios-probe" \
		"$BUILD_OUT/universal-probe" \
		"$BUILD_OUT/macos-gfx" \
		"$BUILD_OUT/craft64-darwin-gfx.png" \
		"$RV64_HOST:$remote_tmp/"
	install_script | ssh -- "$RV64_HOST" "bash -s -- $(printf '%q' "$remote_tmp"); rm -rf -- $(printf '%q' "$remote_tmp")"
else
	install_script | bash -s -- "$BUILD_OUT"
fi
