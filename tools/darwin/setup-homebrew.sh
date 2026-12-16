#!/usr/bin/env bash
set -euo pipefail

# Provision unmodified upstream Homebrew/brew for Apple Silicon (arm64_sequoia)
# macOS bottles in a standard upstream prefix ($HOME/.brew-macos) under CRaft64.
#
# Route A (current): runs unmodified upstream Homebrew/brew with
#   HOMEBREW_SIMULATE_MACOS_ON_LINUX=1 to fetch, verify, pour, and link
#   genuine unmodified macOS arm64_sequoia bottles into $HOME/.brew-macos/Cellar.
# Route B (next): drop native macOS arm64 portable-ruby into
#   $HOME/.brew-macos/Library/Homebrew/vendor/portable-ruby-darwin and switch
#   CRAFT64_MACOS_BREW_RUNTIME=darwin-ruby without migrating Cellar/ or receipts.
#
# Usage:
#   ./tools/darwin/setup-homebrew.sh [--prefix DIR] [--rootfs DIR] [--bin-dir DIR] [--no-test]
#   RV64_HOST=<user@rv64-host> ./tools/darwin/setup-homebrew.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
LINUX_CACHE="$ROOT/build/linux"
CLI_OVERLAY="$LINUX_CACHE/arm64-cli-overlay"
BREW_SRC="$LINUX_CACHE/brew-repo"
RUBY_DIR="$LINUX_CACHE/portable-ruby"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PREFIX="${HOMEBREW_MACOS_PREFIX:-$HOME/.brew-macos}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
RV64_HOST="${RV64_HOST:-}"
RUN_TEST=1
FORMULAS=("figlet" "tree" "quickjs" "vitetris" "cmatrix" "tty-clock")

while [[ $# -gt 0 ]]; do
	case "$1" in
	--prefix)
		PREFIX="$2"
		shift 2
		;;
	--rootfs)
		ROOTFS="$2"
		shift 2
		;;
	--bin-dir)
		BIN_DIR="$2"
		shift 2
		;;
	--no-test)
		RUN_TEST=0
		shift
		;;
	-h|--help)
		sed -n '3,16p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

ensure_upstream_brew_cache() {
	if [[ -x "$BREW_SRC/bin/brew" && -d "$RUBY_DIR/portable-ruby" && -f "$CLI_OVERLAY/.overlay-v1.ok" ]]; then
		echo "[darwin-homebrew] using cached upstream Homebrew/brew + arm64 CLI overlay"
		return 0
	fi
	echo "[darwin-homebrew] seeding upstream Homebrew/brew cache via setup-homebrew-arm64.sh"
	RV64_HOST="" "$ROOT/tools/linux/setup-homebrew-arm64.sh" --no-test
}

install_runtime_script() {
	cat <<'SH'
set -euo pipefail
ROOTFS="$1"
PREFIX="$2"
BIN_DIR="$3"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$PREFIX/Cellar" "$PREFIX/Caskroom" "$PREFIX/shims" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

mkdir -p "$PREFIX/libexec" "$PREFIX/shims"
ln -sfn "$PREFIX/libexec/brew-driver" "$PREFIX/shims/brew"

# Remove legacy wrappers and launcher scripts; enter directly via `craft64 shell darwin`.
rm -f "$BIN_DIR"/craft64-macos-* \
	"$PREFIX/libexec/brew-run" \
	"$PREFIX/demo-macos-homebrew.sh" \
	"$PREFIX/launch-macos-homebrew-desktop.sh" \
	"$PREFIX/launch-macos-tetris-desktop.sh"

python3 - "$ICON_DIR/craft64-macos-homebrew.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 44, 34, 24, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 245, 176, 48
		if 38 <= x <= 82 and 46 <= y <= 96:
			r, g, b, a = 242, 168, 38, 255
		if 82 <= x <= 98 and 54 <= y <= 84 and (x >= 92 or y <= 60 or y >= 78):
			r, g, b, a = 242, 168, 38, 255
		if 34 <= x <= 86 and 32 <= y <= 48:
			r, g, b, a = 250, 246, 236, 255
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-macos-homebrew.png" "$XDG_ICONS/craft64-macos-homebrew.png"

python3 - "$ICON_DIR/craft64-macos-tetris.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 22, 26, 40, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 76, 175, 250
		blocks = [
			(28, 36, 50, 58, (235, 78, 92)),
			(52, 36, 74, 58, (235, 78, 92)),
			(76, 36, 98, 58, (235, 78, 92)),
			(52, 60, 74, 82, (235, 78, 92)),
			(28, 84, 50, 102, (56, 206, 148)),
			(52, 84, 74, 102, (56, 206, 148)),
			(76, 84, 98, 102, (246, 198, 58)),
		]
		for x0, y0, x1, y1, col in blocks:
			if x0 <= x <= x1 and y0 <= y <= y1:
				r, g, b, a = col[0], col[1], col[2], 255
				if x == x0 or y == y0 or x == x1 or y == y1:
					r, g, b = max(r - 45, 0), max(g - 45, 0), max(b - 45, 0)
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-macos-tetris.png" "$XDG_ICONS/craft64-macos-tetris.png"

cat >"$XDG_APPS/craft64-macos-homebrew.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Homebrew macOS
Comment=Homebrew package manager for Apple Silicon (arm64_sequoia)
Exec=$BIN_DIR/craft64 shell darwin --prefix $PREFIX --terminal
Icon=$XDG_ICONS/craft64-macos-homebrew.png
Terminal=false
Categories=System;TerminalEmulator;
EOF
cat >"$XDG_APPS/craft64-macos-tetris.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Tetris
Comment=Interactive color Tetris (macOS arm64)
Exec=$BIN_DIR/craft64 shell darwin --prefix $PREFIX --terminal -- tetris
Icon=$XDG_ICONS/craft64-macos-tetris.png
Terminal=false
Categories=Game;
EOF
chmod 755 "$XDG_APPS/craft64-macos-homebrew.desktop" "$XDG_APPS/craft64-macos-tetris.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-macos-homebrew.desktop" "$HOME/Desktop/macOS-Homebrew.desktop"
	install -m 755 "$XDG_APPS/craft64-macos-tetris.desktop" "$HOME/Desktop/Tetris.desktop"
	command -v craft64-trust-desktop >/dev/null 2>&1 && \
		craft64-trust-desktop "$HOME/Desktop/macOS-Homebrew.desktop" "$HOME/Desktop/Tetris.desktop" || true
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[darwin-homebrew] installed macOS Homebrew in $PREFIX (enter via: craft64 shell darwin)"
SH
}

seed_formulae_script() {
	cat <<'SH'
set -euo pipefail
PREFIX="$1"
BIN_DIR="$2"
RUN_TEST="$3"
shift 3
export PATH="$BIN_DIR:$PATH"
missing=()
for pkg in "$@"; do
	if [[ ! -d "$PREFIX/Cellar/$pkg" ]]; then
		missing+=("$pkg")
	fi
done
if [[ "${#missing[@]}" -gt 0 ]]; then
	echo "[darwin-homebrew] installing unmodified macOS arm64_sequoia bottles via upstream brew: ${missing[*]}"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$PREFIX/libexec/brew-driver" install "${missing[@]}"
else
	echo "[darwin-homebrew] showcase formulae already installed in $PREFIX/Cellar"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$PREFIX/libexec/brew-driver" link --overwrite "$@" >/dev/null 2>&1 || true
fi
if [[ "$RUN_TEST" -eq 1 ]]; then
	craft64 shell darwin --prefix "$PREFIX" -- brew --version
	craft64 shell darwin --prefix "$PREFIX" -- brew list --formula
	craft64 shell darwin --prefix "$PREFIX" -- figlet "CRaft64"
	craft64 shell darwin --prefix "$PREFIX" -- tree -L 1 "$PREFIX/Cellar"
	craft64 shell darwin --prefix "$PREFIX" -- qjs -e 'console.log("qjs-ok", 6 * 7, Math.sqrt(144))'
fi
SH
}

ensure_upstream_brew_cache

if [[ -n "$RV64_HOST" ]]; then
	echo "[darwin-homebrew] deploying unmodified upstream Homebrew/brew to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/.brew-macos/Library/Homebrew/vendor" "$HOME/.brew-macos/libexec" "$HOME/Applications/desktop-rootfs" "$HOME/.local/bin"'
	if ! ssh "$RV64_HOST" '[[ -x "$HOME/Applications/desktop-rootfs/usr/bin/git" && -x "$HOME/Applications/desktop-rootfs/usr/bin/curl" ]]'; then
		tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -czf - . | \
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/desktop-rootfs" -xzf - --keep-directory-symlink'
	fi
	if ! ssh "$RV64_HOST" '[[ -x "$HOME/.brew-macos/bin/brew" ]]'; then
		tar -C "$BREW_SRC" -czf - . | \
			ssh "$RV64_HOST" 'tar -C "$HOME/.brew-macos" -xzf -'
	fi
	if ! ssh "$RV64_HOST" '[[ -d "$HOME/.brew-macos/Library/Homebrew/vendor/portable-ruby/current" ]]'; then
		tar -C "$RUBY_DIR" -czf - portable-ruby | \
			ssh "$RV64_HOST" 'tar -C "$HOME/.brew-macos/Library/Homebrew/vendor" -xzf -'
	fi
	scp -q "$ROOT/tools/darwin/craft64-macos-brew" "$RV64_HOST:.brew-macos/libexec/brew-driver"
	ssh "$RV64_HOST" 'chmod 755 "$HOME/.brew-macos/libexec/brew-driver"'
	install_runtime_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/Applications/desktop-rootfs" "$HOME/.brew-macos" "$HOME/.local/bin"'
	seed_formulae_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/.brew-macos" "$HOME/.local/bin" "'"$RUN_TEST"'" '"${FORMULAS[*]}"
else
	mkdir -p "$ROOTFS" "$PREFIX/Library/Homebrew/vendor" "$PREFIX/libexec" "$BIN_DIR"
	if [[ ! -x "$ROOTFS/usr/bin/git" || ! -x "$ROOTFS/usr/bin/curl" ]]; then
		tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -cf - . | tar -C "$ROOTFS" -xf - --keep-directory-symlink
	fi
	if [[ ! -x "$PREFIX/bin/brew" ]]; then
		cp -a "$BREW_SRC/." "$PREFIX/"
	fi
	if [[ ! -d "$PREFIX/Library/Homebrew/vendor/portable-ruby/current" ]]; then
		cp -a "$RUBY_DIR/portable-ruby" "$PREFIX/Library/Homebrew/vendor/"
	fi
	install -m 755 "$ROOT/tools/darwin/craft64-macos-brew" "$PREFIX/libexec/brew-driver"
	install_runtime_script | bash -s -- "$ROOTFS" "$PREFIX" "$BIN_DIR"
	CRAFT64_BIN="${CRAFT64_BIN:-$ROOT/build/host/craft64}" \
		seed_formulae_script | bash -s -- "$PREFIX" "$BIN_DIR" "$RUN_TEST" "${FORMULAS[@]}"
fi
echo "[darwin-homebrew] done"
