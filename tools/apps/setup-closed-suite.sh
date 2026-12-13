#!/usr/bin/env bash
set -euo pipefail

# Download, verify, and deploy closed-source commercial ARM64 Linux desktop
# applications (REAPER DAW, Sublime Text 4, Geekbench 6) with native-style
# icons and trusted XDG desktop shortcuts, locally or onto RV64_HOST.
#
# Usage:
#   ./tools/apps/setup-closed-suite.sh [--app all|reaper|sublime|geekbench]
#   RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CACHE="$ROOT/build/apps"
RV64_HOST="${RV64_HOST:-}"
APP_SEL="all"

REAPER_URL="${REAPER_URL:-https://www.reaper.fm/files/7.x/reaper786_linux_aarch64.tar.xz}"
SUBLIME_URL="${SUBLIME_URL:-https://download.sublimetext.com/files/sublime-text_build-4215_arm64.deb}"
GEEKBENCH_URL="${GEEKBENCH_URL:-https://cdn.geekbench.com/Geekbench-6.6.0-LinuxARMPreview.tar.gz}"

while [[ $# -gt 0 ]]; do
	case "$1" in
	--app)
		APP_SEL="$2"
		shift 2
		;;
	-h|--help)
		sed -n '3,9p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

want_app() {
	[[ "$APP_SEL" == "all" || "$APP_SEL" == "$1" ]]
}

mkdir -p "$CACHE" "$CACHE/extracted"

fetch_file() {
	local url="$1"
	local dst="$2"
	if [[ -s "$dst" ]]; then
		echo "[closed-suite] cached: $(basename "$dst")"
		return 0
	fi
	echo "[closed-suite] downloading $(basename "$dst")"
	curl -fL --retry 3 -A "Mozilla/5.0" "$url" -o "$dst.tmp"
	mv "$dst.tmp" "$dst"
}

prepare_reaper() {
	local archive="$CACHE/$(basename "$REAPER_URL")"
	fetch_file "$REAPER_URL" "$archive"
	if [[ ! -x "$CACHE/extracted/reaper/reaper_linux_aarch64/REAPER/reaper" ]]; then
		rm -rf "$CACHE/extracted/reaper"
		mkdir -p "$CACHE/extracted/reaper"
		tar -xJf "$archive" -C "$CACHE/extracted/reaper"
	fi
}

prepare_sublime() {
	local deb="$CACHE/$(basename "$SUBLIME_URL")"
	fetch_file "$SUBLIME_URL" "$deb"
	if [[ ! -x "$CACHE/extracted/sublime/opt/sublime_text/sublime_text" ]]; then
		rm -rf "$CACHE/extracted/sublime"
		mkdir -p "$CACHE/extracted/sublime"
		dpkg-deb -x "$deb" "$CACHE/extracted/sublime"
	fi
}

prepare_geekbench() {
	local archive="$CACHE/$(basename "$GEEKBENCH_URL")"
	fetch_file "$GEEKBENCH_URL" "$archive"
	if [[ ! -x "$CACHE/extracted/geekbench/Geekbench-6.6.0-LinuxARMPreview/geekbench6" ]]; then
		rm -rf "$CACHE/extracted/geekbench"
		mkdir -p "$CACHE/extracted/geekbench"
		tar -xzf "$archive" -C "$CACHE/extracted/geekbench"
	fi
}

install_reaper_script() {
	cat <<'SH'
set -euo pipefail
APP_DIR="$HOME/Applications/reaper"
BIN_DIR="$HOME/.local/bin"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/256x256/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$APP_DIR" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

cat >"$APP_DIR/run-reaper.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
CRAFT64="${CRAFT64_BIN:-$(command -v craft64 || echo "$HOME/.local/bin/craft64")}"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PAYLOAD="$HOME/Applications/reaper/REAPER"
if [[ -z "${DISPLAY:-}" ]]; then
	for sock in /tmp/.X11-unix/X*; do
		[[ -S "$sock" && -O "$sock" ]] && { export DISPLAY=":${sock##*/X}"; break; }
	done
	export DISPLAY="${DISPLAY:-:0}"
fi
if [[ -z "${XAUTHORITY:-}" ]]; then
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
export GDK_BACKEND=x11
export XDG_SESSION_TYPE=x11
unset WAYLAND_DISPLAY
export GSETTINGS_SCHEMA_DIR="$ROOTFS/usr/share/glib-2.0/schemas"
export LD_LIBRARY_PATH="$PAYLOAD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
exec "$CRAFT64" --desktop --rootfs "$ROOTFS" -- "$PAYLOAD/reaper" "$@"
EOF
chmod 755 "$APP_DIR/run-reaper.sh"
ln -sfn "$APP_DIR/run-reaper.sh" "$BIN_DIR/craft64-reaper"

install -m 644 "$APP_DIR/REAPER/Resources/main.png" "$ICON_DIR/craft64-reaper.png"
install -m 644 "$APP_DIR/REAPER/Resources/main.png" "$XDG_ICONS/craft64-reaper.png"

cat >"$XDG_APPS/craft64-reaper.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=REAPER
Comment=Digital Audio Workstation
Exec=$BIN_DIR/craft64-reaper %F
Icon=$XDG_ICONS/craft64-reaper.png
Terminal=false
Categories=AudioVideo;
EOF
chmod 755 "$XDG_APPS/craft64-reaper.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-reaper.desktop" "$HOME/Desktop/REAPER.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/REAPER.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/REAPER.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/REAPER.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[closed-suite] installed REAPER"
SH
}

install_sublime_script() {
	cat <<'SH'
set -euo pipefail
APP_DIR="$HOME/Applications/sublime-text"
BIN_DIR="$HOME/.local/bin"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/256x256/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$APP_DIR" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

cat >"$APP_DIR/run-sublime-text.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
CRAFT64="${CRAFT64_BIN:-$(command -v craft64 || echo "$HOME/.local/bin/craft64")}"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PAYLOAD="$HOME/Applications/sublime-text/sublime_text"
if [[ -z "${DISPLAY:-}" ]]; then
	for sock in /tmp/.X11-unix/X*; do
		[[ -S "$sock" && -O "$sock" ]] && { export DISPLAY=":${sock##*/X}"; break; }
	done
	export DISPLAY="${DISPLAY:-:0}"
fi
if [[ -z "${XAUTHORITY:-}" ]]; then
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
export GDK_BACKEND=x11
export GDK_RENDERING="${GDK_RENDERING:-image}"
export XDG_SESSION_TYPE=x11
unset WAYLAND_DISPLAY
export GSETTINGS_SCHEMA_DIR="$ROOTFS/usr/share/glib-2.0/schemas"
export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
exec "$CRAFT64" --desktop --rootfs "$ROOTFS" -- "$PAYLOAD/sublime_text" -w "$@"
EOF
chmod 755 "$APP_DIR/run-sublime-text.sh"
ln -sfn "$APP_DIR/run-sublime-text.sh" "$BIN_DIR/craft64-sublime-text"

install -m 644 "$APP_DIR/sublime_text/Icon/256x256/sublime-text.png" "$ICON_DIR/craft64-sublime-text.png"
install -m 644 "$APP_DIR/sublime_text/Icon/256x256/sublime-text.png" "$XDG_ICONS/craft64-sublime-text.png"

cat >"$XDG_APPS/craft64-sublime-text.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Sublime Text
Comment=Sophisticated text editor for code, markup and prose
Exec=$BIN_DIR/craft64-sublime-text %F
Icon=$XDG_ICONS/craft64-sublime-text.png
Terminal=false
Categories=Development;
EOF
chmod 755 "$XDG_APPS/craft64-sublime-text.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-sublime-text.desktop" "$HOME/Desktop/Sublime-Text.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Sublime-Text.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Sublime-Text.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/Sublime-Text.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[closed-suite] installed Sublime Text"
SH
}

install_geekbench_script() {
	cat <<'SH'
set -euo pipefail
APP_DIR="$HOME/Applications/geekbench6"
BIN_DIR="$HOME/.local/bin"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$APP_DIR" "$BIN_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

cat >"$APP_DIR/run-geekbench6.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
CRAFT64="${CRAFT64_BIN:-$(command -v craft64 || echo "$HOME/.local/bin/craft64")}"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PAYLOAD="$HOME/Applications/geekbench6/Geekbench-6.6.0-LinuxARMPreview"
exec "$CRAFT64" --desktop --rootfs "$ROOTFS" -- "$PAYLOAD/geekbench_aarch64" "$@"
EOF

cat >"$APP_DIR/demo-geekbench6.sh" <<'EOF'
#!/usr/bin/env bash
set -u
export PATH="$HOME/.local/bin:$PATH"
printf '\033[1;36m============================================================\033[0m\n'
printf '\033[1;36m  Geekbench 6.6.0 (ARM64 Linux)\033[0m\n'
printf '\033[1;36m============================================================\033[0m\n\n'
craft64-geekbench6 --sysinfo
printf '\n\033[1;33mPress Enter to start full CPU benchmark (or Ctrl-C to cancel)...\033[0m'
read -r _
craft64-geekbench6 --cpu
printf '\nPress Enter to close...'
read -r _
EOF

cat >"$APP_DIR/launch-geekbench6-desktop.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
DEMO="$HOME/Applications/geekbench6/demo-geekbench6.sh"
if [[ -t 0 && -t 1 ]]; then
	exec "$DEMO"
fi
for term in qterminal x-terminal-emulator xfce4-terminal lxterminal konsole xterm; do
	if command -v "$term" >/dev/null 2>&1; then
		exec "$term" -e "$DEMO"
	fi
done
exec "$DEMO"
EOF

chmod 755 "$APP_DIR/run-geekbench6.sh" "$APP_DIR/demo-geekbench6.sh" "$APP_DIR/launch-geekbench6-desktop.sh"
ln -sfn "$APP_DIR/run-geekbench6.sh" "$BIN_DIR/craft64-geekbench6"

python3 - "$ICON_DIR/craft64-geekbench6.png" <<'PY'
import math, struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = x - 64.0, y - 64.0
		dist = math.hypot(dx, dy)
		r = g = b = a = 0
		if dist < 56.0:
			r, g, b, a = 24, 38, 66, 255
			# Speedometer gauge arc
			ang = math.atan2(-dy, dx)
			if 34.0 <= dist <= 46.0 and (-0.45 <= ang <= math.pi + 0.45):
				if ang < 0.7:
					r, g, b = 246, 124, 52
				else:
					r, g, b = 64, 178, 245
			# Needle pointing upper-right (~45 deg)
			if dist < 38.0 and dx > -4 and dy < 4:
				perp = abs(dx + dy) / 1.414
				if perp < 3.5:
					r, g, b = 252, 232, 92
			if dist < 8.0:
				r, g, b = 240, 245, 252
		elif dist < 60.0:
			r, g, b, a = 64, 178, 245, 255
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-geekbench6.png" "$XDG_ICONS/craft64-geekbench6.png"

cat >"$XDG_APPS/craft64-geekbench6.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Geekbench 6
Comment=Cross-platform CPU performance benchmark
Exec=$APP_DIR/launch-geekbench6-desktop.sh
Icon=$XDG_ICONS/craft64-geekbench6.png
Terminal=false
Categories=System;
EOF
chmod 755 "$XDG_APPS/craft64-geekbench6.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-geekbench6.desktop" "$HOME/Desktop/Geekbench-6.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Geekbench-6.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Geekbench-6.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/Geekbench-6.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[closed-suite] installed Geekbench 6"
SH
}

if want_app reaper; then
	prepare_reaper
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying REAPER to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/reaper" && rm -rf "$HOME/Applications/reaper/REAPER"'
		tar -C "$CACHE/extracted/reaper/reaper_linux_aarch64" -cf - REAPER | \
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/reaper" -xf -'
		install_reaper_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/reaper"
		rm -rf "$HOME/Applications/reaper/REAPER"
		cp -a "$CACHE/extracted/reaper/reaper_linux_aarch64/REAPER" "$HOME/Applications/reaper/"
		install_reaper_script | bash -s
	fi
fi

if want_app sublime; then
	prepare_sublime
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying Sublime Text 4 to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/sublime-text" && rm -rf "$HOME/Applications/sublime-text/sublime_text"'
		tar -C "$CACHE/extracted/sublime/opt" -cf - sublime_text | \
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/sublime-text" -xf -'
		install_sublime_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/sublime-text"
		rm -rf "$HOME/Applications/sublime-text/sublime_text"
		cp -a "$CACHE/extracted/sublime/opt/sublime_text" "$HOME/Applications/sublime-text/"
		install_sublime_script | bash -s
	fi
fi

if want_app geekbench; then
	prepare_geekbench
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying Geekbench 6 to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/geekbench6"'
		if ! ssh "$RV64_HOST" '[[ -x "$HOME/Applications/geekbench6/Geekbench-6.6.0-LinuxARMPreview/geekbench_aarch64" ]]'; then
			scp -q "$CACHE/$(basename "$GEEKBENCH_URL")" "$RV64_HOST:Applications/geekbench6/gb6.tar.gz"
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/geekbench6" -xzf "$HOME/Applications/geekbench6/gb6.tar.gz" && rm -f "$HOME/Applications/geekbench6/gb6.tar.gz"'
		else
			echo "[closed-suite] Geekbench 6 payload already present on $RV64_HOST"
		fi
		install_geekbench_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/geekbench6"
		rm -rf "$HOME/Applications/geekbench6/Geekbench-6.6.0-LinuxARMPreview"
		cp -a "$CACHE/extracted/geekbench/Geekbench-6.6.0-LinuxARMPreview" "$HOME/Applications/geekbench6/"
		install_geekbench_script | bash -s
	fi
fi
