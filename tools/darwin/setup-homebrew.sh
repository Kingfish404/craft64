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

cat >"$BIN_DIR/craft64-macos-brew-run" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [[ \$# -lt 1 ]]; then
	echo "Usage: craft64-macos-brew-run <macos-brew-command> [args...]" >&2
	exit 2
fi
CRAFT64="\${CRAFT64_BIN:-\$(command -v craft64 || echo "\$HOME/.local/bin/craft64")}"
PREFIX="\${HOMEBREW_MACOS_PREFIX:-$PREFIX}"
CMD="\$1"
shift
if [[ "\$CMD" == /* ]]; then
	TARGET="\$CMD"
elif [[ -x "\$PREFIX/bin/\$CMD" ]]; then
	TARGET="\$PREFIX/bin/\$CMD"
elif [[ -x "\$PREFIX/sbin/\$CMD" ]]; then
	TARGET="\$PREFIX/sbin/\$CMD"
else
	echo "Command not found in \$PREFIX/bin: \$CMD" >&2
	exit 127
fi
export CRAFT64_DARWIN_PREFIX="\$PREFIX"
extra_args=()
# Route-A convenience until Route B maps /opt/homebrew -> \$CRAFT64_DARWIN_PREFIX in src/os/darwin/.
if [[ "\$(basename "\$TARGET")" == "figlet" ]]; then
	has_d=0
	for a in "\$@"; do
		[[ "\$a" == "-d" || "\$a" == -d* ]] && has_d=1 && break
	done
	if [[ "\$has_d" -eq 0 && -d "\$PREFIX/opt/figlet/share/figlet/fonts" ]]; then
		extra_args=(-d "\$PREFIX/opt/figlet/share/figlet/fonts")
	fi
fi
magic="\$(od -An -tx1 -N4 "\$TARGET" 2>/dev/null | tr -d ' \n')"
case "\$magic" in
cffaedfe|feedfacf|cafebabe|bebafeca)
	exec "\$CRAFT64" --desktop -- "\$TARGET" "\${extra_args[@]}" "\$@"
	;;
*)
	export PATH="\$PREFIX/shims:$BIN_DIR:\$PATH"
	exec "\$TARGET" "\${extra_args[@]}" "\$@"
	;;
esac
EOF
chmod 755 "$BIN_DIR/craft64-macos-brew-run"

# Convenience entrypoints delegating to unmodified Homebrew Cellar links.
for pair in "figlet:figlet" "tree:tree" "qjs:qjs" "tetris:tetris" "cmatrix:cmatrix" "clock:tty-clock"; do
	alias_name="${pair%%:*}"
	cmd_name="${pair#*:}"
	cat >"$BIN_DIR/craft64-macos-$alias_name" <<EOF
#!/usr/bin/env bash
set -euo pipefail
exec "$BIN_DIR/craft64-macos-brew-run" "$cmd_name" "\$@"
EOF
	chmod 755 "$BIN_DIR/craft64-macos-$alias_name"
done

cat >"$PREFIX/demo-macos-homebrew.sh" <<EOF
#!/usr/bin/env bash
set -u
export PATH="$PREFIX/shims:$BIN_DIR:\$PATH"
printf '\033[1;33m============================================================\033[0m\n'
printf '\033[1;33m  Homebrew macOS Apple Silicon (arm64_sequoia)\033[0m\n'
printf '\033[1;33m============================================================\033[0m\n\n'
command -v figlet >/dev/null 2>&1 && figlet "macOS Brew"
brew --version
printf '\n\033[1;36mInstalled Apple Silicon formulae:\033[0m\n'
brew list --formula 2>/dev/null || true
if command -v qjs >/dev/null 2>&1; then
	printf '\n\033[1;36mQuickJS ES2023 (arm64_sequoia):\033[0m\n'
	qjs -e 'const t0=Date.now(); let s=0n; for(let i=1n;i<=5000n;i++) s+=i*i; console.log("QuickJS BigInt sumSq(5000) =", s.toString(), "in", (Date.now()-t0)+"ms");'
fi
printf '\n\033[1;33mTry:\033[0m brew search game | brew info sl | brew install sl && sl | brew install ninvaders && ninvaders\n'
printf '\033[1;33mPreinstalled:\033[0m tetris, cmatrix, tty-clock -c -s -C 6, figlet, tree, qjs\n\n'
cat >"$PREFIX/shims/bashrc" <<'RC'
export PS1='\[\e[1;33m\]macos-brew\[\e[0m\]:\w\$ '
RC
exec bash --noprofile --rcfile "$PREFIX/shims/bashrc" -i
EOF

cat >"$PREFIX/launch-macos-homebrew-desktop.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
DEMO="$PREFIX/demo-macos-homebrew.sh"
if [[ -t 0 && -t 1 ]]; then
	exec "\$DEMO"
fi
for term in qterminal x-terminal-emulator xfce4-terminal lxterminal konsole xterm; do
	if command -v "\$term" >/dev/null 2>&1; then
		exec "\$term" -e "\$DEMO"
	fi
done
exec "\$DEMO"
EOF

cat >"$PREFIX/launch-macos-tetris-desktop.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
APP="$BIN_DIR/craft64-macos-tetris"
if [[ -t 0 && -t 1 ]]; then
	exec "\$APP"
fi
for term in qterminal x-terminal-emulator xfce4-terminal lxterminal konsole xterm; do
	if command -v "\$term" >/dev/null 2>&1; then
		exec "\$term" -e "\$APP"
	fi
done
exec "\$APP"
EOF

chmod 755 "$PREFIX/demo-macos-homebrew.sh" "$PREFIX/launch-macos-homebrew-desktop.sh" "$PREFIX/launch-macos-tetris-desktop.sh"
ln -sfn "$PREFIX/launch-macos-homebrew-desktop.sh" "$BIN_DIR/craft64-macos-homebrew"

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
Exec=$PREFIX/launch-macos-homebrew-desktop.sh
Icon=$XDG_ICONS/craft64-macos-homebrew.png
Terminal=false
Categories=System;TerminalEmulator;
EOF
cat >"$XDG_APPS/craft64-macos-tetris.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Tetris
Comment=Interactive color Tetris (macOS arm64)
Exec=$PREFIX/launch-macos-tetris-desktop.sh
Icon=$XDG_ICONS/craft64-macos-tetris.png
Terminal=false
Categories=Game;
EOF
chmod 755 "$XDG_APPS/craft64-macos-homebrew.desktop" "$XDG_APPS/craft64-macos-tetris.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-macos-homebrew.desktop" "$HOME/Desktop/macOS-Homebrew.desktop"
	install -m 755 "$XDG_APPS/craft64-macos-tetris.desktop" "$HOME/Desktop/Tetris.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		for f in "$HOME/Desktop/macOS-Homebrew.desktop" "$HOME/Desktop/Tetris.desktop"; do
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$f" metadata::trust true 2>/dev/null || true
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$f" metadata::trusted true 2>/dev/null || true
		done
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/macOS-Homebrew.desktop" "$HOME/Desktop/Tetris.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[darwin-homebrew] installed craft64-macos-brew, craft64-macos-brew-run, and desktop launchers"
SH
}

seed_formulae_script() {
	cat <<'SH'
set -euo pipefail
PREFIX="$1"
BIN_DIR="$2"
RUN_TEST="$3"
shift 3
missing=()
for pkg in "$@"; do
	if [[ ! -d "$PREFIX/Cellar/$pkg" ]]; then
		missing+=("$pkg")
	fi
done
if [[ "${#missing[@]}" -gt 0 ]]; then
	echo "[darwin-homebrew] installing unmodified macOS arm64_sequoia bottles via upstream brew: ${missing[*]}"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$BIN_DIR/craft64-macos-brew" install "${missing[@]}"
else
	echo "[darwin-homebrew] showcase formulae already installed in $PREFIX/Cellar"
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$BIN_DIR/craft64-macos-brew" link --overwrite "$@" >/dev/null 2>&1 || true
fi
if [[ "$RUN_TEST" -eq 1 ]]; then
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$BIN_DIR/craft64-macos-brew" --version
	HOMEBREW_MACOS_PREFIX="$PREFIX" "$BIN_DIR/craft64-macos-brew" list --formula
	"$BIN_DIR/craft64-macos-figlet" "CRaft64"
	"$BIN_DIR/craft64-macos-tree" -L 1 "$PREFIX/Cellar"
	"$BIN_DIR/craft64-macos-qjs" -e 'console.log("qjs-ok", 6 * 7, Math.sqrt(144))'
fi
SH
}

ensure_upstream_brew_cache

if [[ -n "$RV64_HOST" ]]; then
	echo "[darwin-homebrew] deploying unmodified upstream Homebrew/brew to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/.brew-macos/Library/Homebrew/vendor" "$HOME/Applications/desktop-rootfs" "$HOME/.local/bin"'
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
	scp -q "$ROOT/tools/darwin/craft64-macos-brew" "$RV64_HOST:.local/bin/craft64-macos-brew"
	ssh "$RV64_HOST" 'chmod 755 "$HOME/.local/bin/craft64-macos-brew"'
	install_runtime_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/Applications/desktop-rootfs" "$HOME/.brew-macos" "$HOME/.local/bin"'
	seed_formulae_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/.brew-macos" "$HOME/.local/bin" "'"$RUN_TEST"'" '"${FORMULAS[*]}"
else
	mkdir -p "$ROOTFS" "$PREFIX/Library/Homebrew/vendor" "$BIN_DIR"
	if [[ ! -x "$ROOTFS/usr/bin/git" || ! -x "$ROOTFS/usr/bin/curl" ]]; then
		tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -cf - . | tar -C "$ROOTFS" -xf - --keep-directory-symlink
	fi
	if [[ ! -x "$PREFIX/bin/brew" ]]; then
		cp -a "$BREW_SRC/." "$PREFIX/"
	fi
	if [[ ! -d "$PREFIX/Library/Homebrew/vendor/portable-ruby/current" ]]; then
		cp -a "$RUBY_DIR/portable-ruby" "$PREFIX/Library/Homebrew/vendor/"
	fi
	install -m 755 "$ROOT/tools/darwin/craft64-macos-brew" "$BIN_DIR/craft64-macos-brew"
	install_runtime_script | bash -s -- "$ROOTFS" "$PREFIX" "$BIN_DIR"
	CRAFT64_BIN="${CRAFT64_BIN:-$ROOT/build/host/craft64}" \
		seed_formulae_script | bash -s -- "$PREFIX" "$BIN_DIR" "$RUN_TEST" "${FORMULAS[@]}"
fi
echo "[darwin-homebrew] done"
