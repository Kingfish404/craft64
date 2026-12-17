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
# shellcheck source=tools/lib/common.sh
source "$ROOT/tools/lib/common.sh"

CACHE="$ROOT/build/apps"
RV64_HOST="${RV64_HOST:-}"
APP_SEL="all"

REAPER_URL="${REAPER_URL:-https://www.reaper.fm/files/7.x/reaper786_linux_aarch64.tar.xz}"
SUBLIME_URL="${SUBLIME_URL:-https://download.sublimetext.com/files/sublime-text_build-4215_arm64.deb}"
GEEKBENCH_URL="${GEEKBENCH_URL:-https://cdn.geekbench.com/Geekbench-6.6.0-LinuxARMPreview.tar.gz}"

while [[ $# -gt 0 ]]; do
	case "$1" in
	--app) APP_SEL="$2"; shift 2 ;;
	-h|--help) sed -n '4,10p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) echo "Unknown option: $1" >&2; exit 2 ;;
	esac
done

want_app() { [[ "$APP_SEL" == "all" || "$APP_SEL" == "$1" ]]; }
mkdir -p "$CACHE/extracted"

deploy_app_payload() {
	local src_parent=$1 src_item=$2 app_sub=$3 dst_sub=$4
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying $app_sub to $RV64_HOST"
		ssh -- "$RV64_HOST" "mkdir -p \"\$HOME/Applications/$app_sub\" && rm -rf \"\$HOME/Applications/$app_sub/$dst_sub\""
		tar -C "$src_parent" -cf - "$src_item" | ssh -- "$RV64_HOST" "mkdir -p \"\$HOME/Applications/$app_sub\" && tar -C \"\$HOME/Applications/$app_sub\" -xf -"
	else
		mkdir -p "$HOME/Applications/$app_sub"
		rm -rf "$HOME/Applications/$app_sub/$dst_sub"
		cp -a "$src_parent/$src_item" "$HOME/Applications/$app_sub/"
	fi
}

register_manifest() {
	local app_sub=$1 manifest=$2 note=$3
	c64_run_target "$app_sub" "$manifest" "$note" <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
APP_DIR="$HOME/Applications/$1"
mkdir -p "$APP_DIR"
printf '%s\n' "$2" >"$APP_DIR/app.json"
craft64 app register "$APP_DIR"
echo "[closed-suite] $3"
SH
}

if want_app reaper; then
	archive="$CACHE/$(basename "$REAPER_URL")"
	c64_fetch_cached "$REAPER_URL" "$archive"
	if [[ ! -x "$CACHE/extracted/reaper/reaper_linux_aarch64/REAPER/reaper" ]]; then
		rm -rf "$CACHE/extracted/reaper" && mkdir -p "$CACHE/extracted/reaper"
		tar -xJf "$archive" -C "$CACHE/extracted/reaper"
	fi
	deploy_app_payload "$CACHE/extracted/reaper/reaper_linux_aarch64" REAPER reaper REAPER
	register_manifest reaper '{
	"schema": 1,
	"id": "reaper",
	"name": "REAPER",
	"domain": "linux",
	"exec": "REAPER/reaper",
	"gpu": ["sw"],
	"ld_library_path": ["REAPER"],
	"env": {"GDK_BACKEND": "x11"},
	"icon": "REAPER/Resources/main.png",
	"categories": ["AudioVideo"]
}' "registered REAPER (launch via: craft64 app run reaper)"
fi

if want_app sublime; then
	deb="$CACHE/$(basename "$SUBLIME_URL")"
	c64_fetch_cached "$SUBLIME_URL" "$deb"
	if [[ ! -x "$CACHE/extracted/sublime/opt/sublime_text/sublime_text" ]]; then
		rm -rf "$CACHE/extracted/sublime" && mkdir -p "$CACHE/extracted/sublime"
		dpkg-deb -x "$deb" "$CACHE/extracted/sublime"
	fi
	deploy_app_payload "$CACHE/extracted/sublime/opt" sublime_text sublime-text sublime_text
	register_manifest sublime-text '{
	"schema": 1,
	"id": "sublime-text",
	"name": "Sublime Text",
	"domain": "linux",
	"exec": "sublime_text/sublime_text",
	"args": ["-w"],
	"gpu": ["sw"],
	"env": {"GDK_BACKEND": "x11", "GDK_RENDERING": "image"},
	"icon": "sublime_text/Icon/256x256/sublime-text.png",
	"categories": ["Development"]
}' "registered Sublime Text (launch via: craft64 app run sublime-text)"
fi

if want_app geekbench; then
	archive="$CACHE/$(basename "$GEEKBENCH_URL")"
	c64_fetch_cached "$GEEKBENCH_URL" "$archive"
	if [[ ! -d "$CACHE/extracted/geekbench" ]] || [[ -z "$(find "$CACHE/extracted/geekbench" -maxdepth 2 -name geekbench_aarch64 -print -quit)" ]]; then
		rm -rf "$CACHE/extracted/geekbench" && mkdir -p "$CACHE/extracted/geekbench"
		tar -xzf "$archive" -C "$CACHE/extracted/geekbench"
	fi
	gb_top="$(find "$CACHE/extracted/geekbench" -mindepth 1 -maxdepth 1 -type d -print -quit)"
	gb_icon="$CACHE/geekbench6-icon.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset geekbench6 --out "$gb_icon"
	if [[ -n "$RV64_HOST" ]]; then
		echo "[closed-suite] deploying Geekbench 6 to $RV64_HOST"
		ssh -- "$RV64_HOST" 'mkdir -p "$HOME/Applications/geekbench6/dist"'
		tar -C "$gb_top" -cf - . | ssh -- "$RV64_HOST" 'tar -C "$HOME/Applications/geekbench6/dist" -xf -'
		scp -q "$gb_icon" "$RV64_HOST:Applications/geekbench6/icon.png"
	else
		mkdir -p "$HOME/Applications/geekbench6/dist"
		cp -a "$gb_top"/. "$HOME/Applications/geekbench6/dist/"
		install -m 644 "$gb_icon" "$HOME/Applications/geekbench6/icon.png"
	fi
	c64_run_target <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
APP_DIR="$HOME/Applications/geekbench6"
BIN_REL="$(cd "$APP_DIR" && find . -maxdepth 2 -name geekbench_aarch64 -type f -print -quit | sed 's|^\./||')"
[[ -n "$BIN_REL" ]] || { echo "[closed-suite] geekbench_aarch64 not found under $APP_DIR" >&2; exit 1; }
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
fi
