#!/usr/bin/env bash
# Provision a self-contained ARM64 Android 13 (LineageOS 20.0 API 33) Bionic rootfs
# without root privileges, locally or on a remote RV64 host (RV64_HOST=<user@host>).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

DEST_LOCAL="${ANDROID_ROOTFS_DEST:-$HOME/Applications/android-rootfs}"
REMOTE_DEST="${ANDROID_ROOTFS_REMOTE_DEST:-~/Applications/android-rootfs}"
RV64_HOST="${RV64_HOST:-}"
SOURCE_DIR="${ANDROID_ROOTFS_SRC:-}"
SYSTEM_IMG="${ANDROID_SYSTEM_IMG:-}"
CACHE_DIR="${ANDROID_CACHE_DIR:-$ROOT/build/android}"

LINEAGE_ZIP_NAME="lineage-20.0-20260927-VANILLA-waydroid_arm64-system.zip"
LINEAGE_URL="https://sourceforge.net/projects/waydroid/files/images/system/lineage/waydroid_arm64/${LINEAGE_ZIP_NAME}/download"
LINEAGE_SHA256="5fb8179ed4455f45919c5a2bfbfdd1591619295994ad321217f03bb1dcfc53a7"

usage() {
	cat <<EOF
Usage: [RV64_HOST=<user@rv64-host>] $0 [OPTIONS]
  --dest DIR         Target rootfs directory (default: \$HOME/Applications/android-rootfs)
  --source-dir DIR   Sync from an already prepared ARM64 Android rootfs
  --system-img FILE  Extract from a local system.img or Waydroid system .zip
  --cache-dir DIR    Download/extraction cache directory (default: build/android)
  -h, --help         Show this help
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--dest) DEST_LOCAL="$2"; REMOTE_DEST="$2"; shift 2 ;;
		--source-dir) SOURCE_DIR="$2"; shift 2 ;;
		--system-img) SYSTEM_IMG="$2"; shift 2 ;;
		--cache-dir) CACHE_DIR="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
	esac
done

finalize_rootfs_layout() {
	local dir="$1"
	mkdir -p "$dir/apex" "$dir/dev/__properties__" "$dir/linkerconfig" "$dir/data/local/tmp" "$dir/tmp"
	if [[ -d "$dir/system/apex" ]]; then
		local ap name
		for ap in "$dir/system/apex"/*; do
			[[ -e "$ap" ]] || continue
			name="$(basename "$ap")"
			ln -sfn "../system/apex/$name" "$dir/apex/$name"
		done
	fi
	if [[ -d "$dir/system/bin" && ! -e "$dir/bin" ]]; then
		ln -sfn "system/bin" "$dir/bin"
	fi
	cat >"$dir/linkerconfig/ld.config.txt" <<'CFG'
dir.system = /apex/com.android.art/bin/
dir.system = /system/bin/
dir.system = /system/xbin/
dir.system = /data/local/tmp/

[system]
additional.namespaces = runtime,vndk,art

namespace.default.isolated = false
namespace.default.search.paths = /system/lib64:/apex/com.android.runtime/lib64/bionic:/apex/com.android.art/lib64:/apex/com.android.i18n/lib64:/apex/com.android.conscrypt/lib64:/system/product/lib64:/system/system_ext/lib64:/data/local/tmp
namespace.default.permitted.paths = /system:/apex:/data:/tmp

namespace.runtime.isolated = false
namespace.runtime.search.paths = /apex/com.android.runtime/lib64/bionic:/system/lib64
namespace.runtime.permitted.paths = /system:/apex:/data:/tmp

namespace.vndk.isolated = false
namespace.vndk.search.paths = /apex/com.android.vndk.current/lib64:/system/lib64
namespace.vndk.permitted.paths = /system:/apex:/data:/tmp

namespace.art.isolated = false
namespace.art.search.paths = /apex/com.android.art/lib64:/apex/com.android.i18n/lib64:/apex/com.android.conscrypt/lib64:/system/lib64
namespace.art.permitted.paths = /system:/apex:/data:/tmp
CFG
}

rootfs_ready() {
	local dir="$1"
	[[ -L "$dir/system/bin/linker64" || -x "$dir/system/bin/linker64" ]] &&
		[[ -x "$dir/system/apex/com.android.runtime/bin/linker64" || -x "$dir/system/bin/linker64" ]]
}

extract_system_img() {
	local img="$1" dst="$2"
	command -v debugfs >/dev/null 2>&1 || { echo "Missing debugfs (install e2fsprogs)" >&2; exit 1; }
	mkdir -p "$dst"
	# Extract /system tree from ext4 system.img without root privileges.
	debugfs -R "rdump /system $dst" "$img" >/dev/null 2>&1 || true
	if ! rootfs_ready "$dst"; then
		echo "Extraction failed: $dst/system/bin/linker64 not found" >&2
		exit 1
	fi
	finalize_rootfs_layout "$dst"
}

prepare_local_rootfs() {
	local target="$1"
	if rootfs_ready "$target" && [[ -f "$target/linkerconfig/ld.config.txt" ]]; then
		finalize_rootfs_layout "$target"
		return 0
	fi
	if [[ -z "$SOURCE_DIR" ]] && rootfs_ready "$CACHE_DIR/rootfs"; then
		SOURCE_DIR="$CACHE_DIR/rootfs"
	fi
	if [[ -n "$SOURCE_DIR" && "$SOURCE_DIR" != "$target" ]]; then
		mkdir -p "$target"
		if command -v rsync >/dev/null 2>&1; then
			rsync -a "$SOURCE_DIR/" "$target/"
		else
			cp -a "$SOURCE_DIR/." "$target/"
		fi
		finalize_rootfs_layout "$target"
		return 0
	fi
	mkdir -p "$CACHE_DIR"
	local img="$SYSTEM_IMG"
	if [[ -z "$img" ]]; then
		if [[ -f "$CACHE_DIR/img/system.img" ]]; then
			img="$CACHE_DIR/img/system.img"
		elif [[ -f "$CACHE_DIR/system.img" ]]; then
			img="$CACHE_DIR/system.img"
		else
			local zip="$CACHE_DIR/$LINEAGE_ZIP_NAME"
			if [[ -f "$CACHE_DIR/downloads/$LINEAGE_ZIP_NAME" ]]; then
				zip="$CACHE_DIR/downloads/$LINEAGE_ZIP_NAME"
			elif [[ ! -f "$zip" ]]; then
				echo "Downloading Android 13 ARM64 system image to $zip ..."
				curl -fL --retry 3 -o "$zip.part" "$LINEAGE_URL"
				mv -f "$zip.part" "$zip"
			fi
			echo "$LINEAGE_SHA256  $zip" | sha256sum -c -
			img="$CACHE_DIR/system.img"
			unzip -o -j "$zip" system.img -d "$CACHE_DIR" >/dev/null
		fi
	elif [[ "$img" == *.zip ]]; then
		unzip -o -j "$img" system.img -d "$CACHE_DIR" >/dev/null
		img="$CACHE_DIR/system.img"
	fi
	extract_system_img "$img" "$target"
}

if [[ -n "$RV64_HOST" ]]; then
	stage="${SOURCE_DIR:-$CACHE_DIR/rootfs}"
	prepare_local_rootfs "$stage"
	echo "Deploying Android ARM64 rootfs to $RV64_HOST:$REMOTE_DEST ..."
	remote_dir="$(ssh -- "$RV64_HOST" "dir=${REMOTE_DEST/#\~/\$HOME}; mkdir -p \"\$dir\"; printf '%s\n' \"\$dir\"")"
	if ssh -- "$RV64_HOST" 'command -v rsync >/dev/null 2>&1' && command -v rsync >/dev/null 2>&1; then
		# Sync essential Android userspace (system/bin, system/lib64, system/apex, linkerconfig, etc.)
		# excluding large Java framework/app APKs not required for native/NDK/GLES apps unless requested.
		if [[ "${ANDROID_ROOTFS_FULL:-0}" == "1" ]]; then
			rsync -a --delete "$stage/" "$RV64_HOST:$remote_dir/"
		else
			rsync -a --delete \
				--exclude='/system/app/***' \
				--exclude='/system/priv-app/***' \
				--exclude='/system/product/app/***' \
				--exclude='/system/product/priv-app/***' \
				--exclude='/system/system_ext/app/***' \
				--exclude='/system/system_ext/priv-app/***' \
				--exclude='/system/media/***' \
				--exclude='/system/fonts/***' \
				"$stage/" "$RV64_HOST:$remote_dir/"
		fi
	else
		tar -C "$stage" -cf - . | ssh -- "$RV64_HOST" "tar -xf - -C $(printf '%q' "$remote_dir")"
	fi
	ssh -- "$RV64_HOST" "ls -lh \"$remote_dir/system/bin/linker64\" \"$remote_dir/system/lib64/libEGL.so\" \"$remote_dir/linkerconfig/ld.config.txt\""
	echo "Android rootfs ready on $RV64_HOST:$remote_dir"
else
	prepare_local_rootfs "$DEST_LOCAL"
	echo "Android rootfs ready at $DEST_LOCAL"
fi
