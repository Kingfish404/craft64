#!/usr/bin/env bash
# Shared helpers for CRaft64 repository-side developer and provisioning scripts.
# Standalone installed tools (craft64-binfmt, craft64-shell, craft64-app, etc.)
# must remain self-contained and must NOT source this file.

c64_die() {
	printf '%s: %s\n' "$(basename "$0")" "$*" >&2
	exit 1
}

c64_require_cmds() {
	local cmd
	for cmd in "$@"; do
		command -v "$cmd" >/dev/null 2>&1 || c64_die "missing required tool: $cmd"
	done
}

c64_resolve_cross_cc() {
	if [[ -n "${RV64_CROSS_CC:-}" ]]; then
		return 0
	fi
	local cand
	for cand in riscv64-linux-gnu-gcc-16 riscv64-linux-gnu-gcc-15 riscv64-linux-gnu-gcc-14 riscv64-linux-gnu-gcc; do
		if command -v "$cand" >/dev/null 2>&1; then
			RV64_CROSS_CC="$cand"
			return 0
		fi
	done
	RV64_CROSS_CC="riscv64-linux-gnu-gcc"
}

c64_resolve_cross_ar() {
	if [[ -n "${RV64_CROSS_AR:-}" ]]; then
		return 0
	fi
	if command -v riscv64-linux-gnu-gcc-ar >/dev/null 2>&1; then
		RV64_CROSS_AR="riscv64-linux-gnu-gcc-ar"
	else
		RV64_CROSS_AR="riscv64-linux-gnu-ar"
	fi
}

# Resolve target RV64 ISA profile and compiler flags into C64_RV64_PROFILE / C64_RV64_CFLAGS.
c64_resolve_rv64_tier() {
	local root=$1
	local profile=${2:-auto}
	local host=${3:-}
	local isa=""
	if [[ "$profile" == "auto" ]]; then
		if [[ -n "$host" ]]; then
			isa=$(ssh -- "$host" "awk -F: '/^isa[[:space:]]*:/ {gsub(/[[:space:]]/, \"\", \$2); print tolower(\$2); exit}' /proc/cpuinfo" 2>/dev/null || true)
		else
			isa=$(awk -F: '/^isa[[:space:]]*:/ {gsub(/[[:space:]]/, "", $2); print tolower($2); exit}' /proc/cpuinfo 2>/dev/null || true)
		fi
		C64_RV64_PROFILE=$(RV64_PROFILE=auto "$root/tools/rv64/detect-isa.sh" --profile --isa "$isa")
	else
		C64_RV64_PROFILE=$(RV64_PROFILE="$profile" "$root/tools/rv64/detect-isa.sh" --profile)
	fi
	export C64_RV64_PROFILE
	C64_RV64_CFLAGS=$(RV64_PROFILE="$C64_RV64_PROFILE" "$root/tools/rv64/detect-isa.sh" --cflags)
	export C64_RV64_CFLAGS
}

c64_find_android_ndk() {
	local root=$1
	if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt" ]]; then
		printf '%s\n' "$ANDROID_NDK_HOME"
		return 0
	fi
	local cand
	for cand in "$root/build/android"/android-ndk-* "$HOME/Android/Sdk/ndk"/* /opt/android-ndk*; do
		if [[ -d "$cand/toolchains/llvm/prebuilt" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	c64_die "Android NDK not found (set ANDROID_NDK_HOME or place NDK under build/android/android-ndk-*)"
}

c64_fetch_cached() {
	local url=$1
	local dst=$2
	local label=${3:-$(basename "$dst")}
	mkdir -p "$(dirname "$dst")"
	if [[ -s "$dst" ]]; then
		printf '[fetch] cached: %s\n' "$label"
		return 0
	fi
	printf '[fetch] downloading %s\n' "$label"
	curl -fL --retry 3 -A "Mozilla/5.0" "$url" -o "$dst.tmp"
	mv -f "$dst.tmp" "$dst"
}

# Run bash script read from stdin either on RV64_HOST (if set) or locally, forwarding args safely.
c64_run_target() {
	if [[ -n "${RV64_HOST:-}" ]]; then
		local cmd="bash -s --"
		local arg
		for arg in "$@"; do
			cmd+=" $(printf '%q' "$arg")"
		done
		ssh -- "$RV64_HOST" "$cmd"
	else
		bash -s -- "$@"
	fi
}

# Build QEMU -cpu flag for gc|rva22|rva23 + vlen (0 or power-of-2 in 128..65536; optional 3rd arg overrides gc+vlen=0 CPU).
c64_qemu_cpu() {
	local tier=$1
	local vlen=$2
	local gc_nov=${3:-rv64}
	case "$vlen" in
		0|128|256|512|1024|2048|4096|8192|16384|32768|65536) ;;
		*) c64_die "unsupported --vlen '$vlen' (use 0 or power-of-2 in 128..16384/65536)" ;;
	esac
	local base=""
	case "$tier" in
		gc|rv64gc)
			if [[ "$vlen" != "0" ]]; then
				printf 'rv64,v=true,vext_spec=v1.0,vlen=%s\n' "$vlen"
			else
				printf '%s\n' "$gc_nov"
			fi
			return 0
			;;
		rva22) base="rv64,zba=true,zbb=true,zbs=true" ;;
		rva23) base="rv64,zba=true,zbb=true,zbs=true,zicond=true" ;;
		*) c64_die "unsupported --tier '$tier' (use gc|rva22|rva23)" ;;
	esac
	if [[ "$vlen" != "0" ]]; then
		printf '%s,v=true,vext_spec=v1.0,vlen=%s\n' "$base" "$vlen"
	else
		printf '%s\n' "$base"
	fi
}

c64_detect_x11_display() {
	local override=${1:-}
	if [[ -n "$override" ]]; then
		printf '%s\n' "$override"
		return 0
	fi
	local sock
	for sock in /tmp/.X11-unix/X*; do
		[[ -S "$sock" ]] || continue
		if [[ -O "$sock" ]]; then
			printf ':%s\n' "${sock##*/X}"
			return 0
		fi
	done
	printf ''
}

c64_detect_xauthority() {
	local disp=${1:-}
	if [[ -n "${XAUTHORITY:-}" && -r "${XAUTHORITY}" ]]; then
		printf '%s\n' "$XAUTHORITY"
		return 0
	fi
	if [[ -n "$disp" ]]; then
		local auth
		auth=$(ps -eo args= | awk -v d="$disp" '
			index($0, " " d " ") || $0 ~ (" " d "$") {
				for (i = 1; i < NF; ++i) {
					if ($i == "-auth") { print $(i + 1); exit }
				}
			}')
		if [[ -n "$auth" && -r "$auth" ]]; then
			printf '%s\n' "$auth"
			return 0
		fi
	fi
	if [[ -r "$HOME/.Xauthority" ]]; then
		printf '%s\n' "$HOME/.Xauthority"
		return 0
	fi
	printf ''
}

# Print a reusable bash snippet defining install_desktop_entry(id, name, comment, exec, icon_src, categories, desktop_name).
c64_emit_desktop_helper() {
	cat <<'SH'
install_desktop_entry() {
	local id=$1 name=$2 comment=$3 exec_cmd=$4 icon_src=$5 cats=$6 desktop_name=${7:-}
	local icon_dir="$HOME/Applications/icons"
	local xdg_icons="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
	local xdg_apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
	mkdir -p "$icon_dir" "$xdg_icons" "$xdg_apps"
	install -m 644 "$icon_src" "$icon_dir/$id.png"
	install -m 644 "$icon_src" "$xdg_icons/$id.png"
	cat >"$xdg_apps/$id.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=$name
Comment=$comment
Exec=$exec_cmd
Icon=$xdg_icons/$id.png
Terminal=false
Categories=$cats
EOF
	chmod 755 "$xdg_apps/$id.desktop"
	if [[ -n "$desktop_name" && -d "$HOME/Desktop" ]]; then
		install -m 755 "$xdg_apps/$id.desktop" "$HOME/Desktop/$desktop_name"
		if command -v gio >/dev/null 2>&1; then
			local bus="${DBUS_SESSION_BUS_ADDRESS:-}"
			[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/$desktop_name" metadata::trust true 2>/dev/null || true
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/$desktop_name" metadata::trusted true 2>/dev/null || true
		fi
		touch -c "$HOME/Desktop/$desktop_name" 2>/dev/null || true
	fi
	command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$xdg_apps" >/dev/null 2>&1 || true
	command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
}
SH
}
