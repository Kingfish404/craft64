#!/usr/bin/env bash
set -euo pipefail

# Download, extract, and register closed-source commercial ARM64 Linux desktop
# applications (REAPER DAW, Sublime Text 4, Geekbench 6) using craft64-app
# declarative app.json manifests, locally or onto RV64_HOST.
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
		sed -n '4,10p' "$0" | sed 's/^# \{0,1\}//'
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
	local archive
	archive="$CACHE/$(basename "$REAPER_URL")"
	fetch_file "$REAPER_URL" "$archive"
	if [[ ! -x "$CACHE/extracted/reaper/reaper_linux_aarch64/REAPER/reaper" ]]; then
		rm -rf "$CACHE/extracted/reaper"
		mkdir -p "$CACHE/extracted/reaper"
		tar -xJf "$archive" -C "$CACHE/extracted/reaper"
	fi
}

prepare_sublime() {
	local deb
	deb="$CACHE/$(basename "$SUBLIME_URL")"
	fetch_file "$SUBLIME_URL" "$deb"
	if [[ ! -x "$CACHE/extracted/sublime/opt/sublime_text/sublime_text" ]]; then
		rm -rf "$CACHE/extracted/sublime"
		mkdir -p "$CACHE/extracted/sublime"
		dpkg-deb -x "$deb" "$CACHE/extracted/sublime"
	fi
}

prepare_geekbench() {
	local archive
	archive="$CACHE/$(basename "$GEEKBENCH_URL")"
	fetch_file "$GEEKBENCH_URL" "$archive"
	if [[ ! -d "$CACHE/extracted/geekbench" ]] || [[ -z "$(find "$CACHE/extracted/geekbench" -maxdepth 2 -name geekbench_aarch64 -print -quit)" ]]; then
		rm -rf "$CACHE/extracted/geekbench"
		mkdir -p "$CACHE/extracted/geekbench"
		tar -xzf "$archive" -C "$CACHE/extracted/geekbench"
	fi
}

register_reaper_script() {
	cat <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
APP_DIR="$HOME/Applications/reaper"
mkdir -p "$APP_DIR"
cat >"$APP_DIR/app.json" <<'JSON'
{
	"schema": 1,
	"id": "reaper",
	"name": "REAPER",
	"domain": "linux",
	"exec": "REAPER/reaper",
	"gpu": ["sw"],
	"ld_library_path": ["REAPER"],
	"env": {
		"GDK_BACKEND": "x11"
	},
	"icon": "REAPER/Resources/main.png",
	"categories": ["AudioVideo"]
}
JSON
craft64 app register "$APP_DIR"
echo "[closed-suite] registered REAPER (launch via: craft64 app run reaper)"
SH
}

register_sublime_script() {
	cat <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
APP_DIR="$HOME/Applications/sublime-text"
mkdir -p "$APP_DIR"
cat >"$APP_DIR/app.json" <<'JSON'
{
	"schema": 1,
	"id": "sublime-text",
	"name": "Sublime Text",
	"domain": "linux",
	"exec": "sublime_text/sublime_text",
	"args": ["-w"],
	"gpu": ["sw"],
	"env": {
		"GDK_BACKEND": "x11",
		"GDK_RENDERING": "image"
	},
	"icon": "sublime_text/Icon/256x256/sublime-text.png",
	"categories": ["Development"]
}
JSON
craft64 app register "$APP_DIR"
echo "[closed-suite] registered Sublime Text (launch via: craft64 app run sublime-text)"
SH
}

register_geekbench_script() {
	cat <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
APP_DIR="$HOME/Applications/geekbench6"
mkdir -p "$APP_DIR"
BIN_REL="$(cd "$APP_DIR" && find . -maxdepth 2 -name geekbench_aarch64 -type f -print -quit | sed 's|^\./||')"
[[ -n "$BIN_REL" ]] || { echo "[closed-suite] geekbench_aarch64 not found under $APP_DIR" >&2; exit 1; }

python3 - "$APP_DIR/icon.png" <<'PY'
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
			ang = math.atan2(-dy, dx)
			if 34.0 <= dist <= 46.0 and (-0.45 <= ang <= math.pi + 0.45):
				r, g, b = (246, 124, 52) if ang < 0.7 else (64, 178, 245)
			if dist < 38.0 and dx > -4 and dy < 4 and abs(dx + dy) / 1.414 < 3.5:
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

cat >"$APP_DIR/app.json" <<JSON
{
	"schema": 1,
	"id": "geekbench6",
	"name": "Geekbench 6",
	"domain": "linux",
	"ui": "terminal",
	"exec": "$BIN_REL",
	"icon": "icon.png",
	"categories": ["System"]
}
JSON
craft64 app register "$APP_DIR"
echo "[closed-suite] registered Geekbench 6 (launch via: craft64 app run geekbench6 -- --sysinfo)"
SH
}

if want_app reaper; then
	prepare_reaper
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying REAPER to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/reaper" && rm -rf "$HOME/Applications/reaper/REAPER"'
		tar -C "$CACHE/extracted/reaper/reaper_linux_aarch64" -cf - REAPER | \
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/reaper" -xf -'
		register_reaper_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/reaper"
		rm -rf "$HOME/Applications/reaper/REAPER"
		cp -a "$CACHE/extracted/reaper/reaper_linux_aarch64/REAPER" "$HOME/Applications/reaper/"
		register_reaper_script | bash -s
	fi
fi

if want_app sublime; then
	prepare_sublime
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying Sublime Text 4 to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/sublime-text" && rm -rf "$HOME/Applications/sublime-text/sublime_text"'
		tar -C "$CACHE/extracted/sublime/opt" -cf - sublime_text | \
			ssh "$RV64_HOST" 'tar -C "$HOME/Applications/sublime-text" -xf -'
		register_sublime_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/sublime-text"
		rm -rf "$HOME/Applications/sublime-text/sublime_text"
		cp -a "$CACHE/extracted/sublime/opt/sublime_text" "$HOME/Applications/sublime-text/"
		register_sublime_script | bash -s
	fi
fi

if want_app geekbench; then
	prepare_geekbench
	gb_top="$(find "$CACHE/extracted/geekbench" -mindepth 1 -maxdepth 1 -type d -print -quit)"
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying Geekbench 6 to $RV64_HOST"
		ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/geekbench6"'
		tar -C "$gb_top" -cf - . | ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/geekbench6/dist" && tar -C "$HOME/Applications/geekbench6/dist" -xf -'
		register_geekbench_script | ssh "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$HOME/Applications/geekbench6/dist"
		cp -a "$gb_top"/. "$HOME/Applications/geekbench6/dist/"
		register_geekbench_script | bash -s
	fi
fi
