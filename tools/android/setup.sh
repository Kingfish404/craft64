#!/usr/bin/env bash
set -euo pipefail

# Provision ARM64 Android userspace, NDK showcase apps, Termux packages,
# llama.cpp, and Android Translation Layer (ATL) APKs locally or on RV64_HOST.
#
# Usage:
#   ./tools/android/setup.sh <rootfs|apps|termux|llama|atl|all> [options]
#   RV64_HOST=<user@rv64-host> ./tools/android/setup.sh <command> [options]
#
# Subcommands:
#   rootfs  Provision Android 13 ARM64 Bionic rootfs ($HOME/Applications/android-rootfs)
#   apps    Build & deploy NDK GLES3 demo, GLES3 benchmark, and ndk-check
#   termux  Install official Termux aarch64 packages (jq, lua54, sqlite, cmatrix)
#   llama   Build & deploy Android arm64-v8a llama.cpp + SmolLM2-135M GGUF model
#   atl     Provision Alpine Edge aarch64 ATL rootfs + RAR / Vector Pinball APKs
#   all     Run rootfs, apps, termux, and llama in sequence

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=tools/lib/common.sh
source "$ROOT/tools/lib/common.sh"

RV64_HOST="${RV64_HOST:-}"

usage() {
	sed -n '4,17p' "$0" | sed 's/^# \{0,1\}//'
}

cmd_rootfs() {
	local dest_local="${ANDROID_ROOTFS_DEST:-$HOME/Applications/android-rootfs}"
	local remote_dest="${ANDROID_ROOTFS_REMOTE_DEST:-~/Applications/android-rootfs}"
	local source_dir="${ANDROID_ROOTFS_SRC:-}"
	local system_img="${ANDROID_SYSTEM_IMG:-}"
	local cache_dir="${ANDROID_CACHE_DIR:-$ROOT/build/android}"
	local zip_name="lineage-20.0-20260927-VANILLA-waydroid_arm64-system.zip"
	local zip_url="https://sourceforge.net/projects/waydroid/files/images/system/lineage/waydroid_arm64/${zip_name}/download"
	local zip_sha="5fb8179ed4455f45919c5a2bfbfdd1591619295994ad321217f03bb1dcfc53a7"

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--dest) dest_local="$2"; remote_dest="$2"; shift 2 ;;
		--source-dir) source_dir="$2"; shift 2 ;;
		--system-img) system_img="$2"; shift 2 ;;
		--cache-dir) cache_dir="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) c64_die "rootfs: unknown option: $1" ;;
		esac
	done

	finalize_rootfs_layout() {
		local dir=$1 ap
		mkdir -p "$dir/apex" "$dir/dev/__properties__" "$dir/linkerconfig" "$dir/data/local/tmp" "$dir/tmp"
		if [[ -d "$dir/system/apex" ]]; then
			for ap in "$dir/system/apex"/*; do
				[[ -e "$ap" ]] && ln -sfn "../system/apex/$(basename "$ap")" "$dir/apex/$(basename "$ap")"
			done
		fi
		[[ -d "$dir/system/bin" && ! -e "$dir/bin" ]] && ln -sfn "system/bin" "$dir/bin"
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
		[[ -L "$1/system/bin/linker64" || -x "$1/system/bin/linker64" ]] &&
			[[ -x "$1/system/apex/com.android.runtime/bin/linker64" || -x "$1/system/bin/linker64" ]]
	}

	prepare_local_rootfs() {
		local target=$1
		if rootfs_ready "$target" && [[ -f "$target/linkerconfig/ld.config.txt" ]]; then
			finalize_rootfs_layout "$target"
			return 0
		fi
		[[ -z "$source_dir" ]] && rootfs_ready "$cache_dir/rootfs" && source_dir="$cache_dir/rootfs"
		if [[ -n "$source_dir" && "$source_dir" != "$target" ]]; then
			mkdir -p "$target"
			if command -v rsync >/dev/null 2>&1; then
				rsync -a "$source_dir/" "$target/"
			else
				cp -a "$source_dir/." "$target/"
			fi
			finalize_rootfs_layout "$target"
			return 0
		fi
		mkdir -p "$cache_dir"
		local img="$system_img"
		if [[ -z "$img" ]]; then
			if [[ -f "$cache_dir/img/system.img" ]]; then
				img="$cache_dir/img/system.img"
			elif [[ -f "$cache_dir/system.img" ]]; then
				img="$cache_dir/system.img"
			else
				local zip="$cache_dir/$zip_name"
				if [[ -f "$cache_dir/downloads/$zip_name" ]]; then
					zip="$cache_dir/downloads/$zip_name"
				elif [[ ! -f "$zip" ]]; then
					c64_fetch_cached "$zip_url" "$zip" "$zip_name"
				fi
				echo "$zip_sha  $zip" | sha256sum -c -
				img="$cache_dir/system.img"
				unzip -o -j "$zip" system.img -d "$cache_dir" >/dev/null
			fi
		elif [[ "$img" == *.zip ]]; then
			unzip -o -j "$img" system.img -d "$cache_dir" >/dev/null
			img="$cache_dir/system.img"
		fi
		c64_require_cmds debugfs
		mkdir -p "$target"
		debugfs -R "rdump /system $target" "$img" >/dev/null 2>&1 || true
		rootfs_ready "$target" || c64_die "extraction failed: $target/system/bin/linker64 not found"
		finalize_rootfs_layout "$target"
	}

	if [[ -n "$RV64_HOST" ]]; then
		local stage="${source_dir:-$cache_dir/rootfs}" remote_dir
		prepare_local_rootfs "$stage"
		echo "Deploying Android ARM64 rootfs to $RV64_HOST:$remote_dest ..."
		remote_dir="$(ssh -- "$RV64_HOST" "dir=${remote_dest/#\~/\$HOME}; mkdir -p \"\$dir\"; printf '%s\n' \"\$dir\"")"
		if ssh -- "$RV64_HOST" 'command -v rsync >/dev/null 2>&1' && command -v rsync >/dev/null 2>&1; then
			if [[ "${ANDROID_ROOTFS_FULL:-0}" == "1" ]]; then
				rsync -a --delete "$stage/" "$RV64_HOST:$remote_dir/"
			else
				rsync -a --delete \
					--exclude='/system/app/***' --exclude='/system/priv-app/***' \
					--exclude='/system/product/app/***' --exclude='/system/product/priv-app/***' \
					--exclude='/system/system_ext/app/***' --exclude='/system/system_ext/priv-app/***' \
					--exclude='/system/media/***' --exclude='/system/fonts/***' \
					"$stage/" "$RV64_HOST:$remote_dir/"
			fi
		else
			tar -C "$stage" -cf - . | ssh -- "$RV64_HOST" "tar -xf - -C $(printf '%q' "$remote_dir")"
		fi
		ssh -- "$RV64_HOST" "ls -lh \"$remote_dir/system/bin/linker64\" \"$remote_dir/system/lib64/libEGL.so\" \"$remote_dir/linkerconfig/ld.config.txt\""
		echo "Android rootfs ready on $RV64_HOST:$remote_dir"
	else
		prepare_local_rootfs "$dest_local"
		echo "Android rootfs ready at $dest_local"
	fi
}

cmd_apps() {
	while [[ $# -gt 0 ]]; do
		case "$1" in
		-h|--help) usage; exit 0 ;;
		*) c64_die "apps: unknown option: $1" ;;
		esac
	done

	local api="${ANDROID_API:-30}"
	local build_out="${ANDROID_APPS_BUILD:-$ROOT/build/android/apps}"
	local ndk_dir ndk_bin cc_a64 cxx_a64
	ndk_dir="$(c64_find_android_ndk "$ROOT")"
	ndk_bin="$(echo "$ndk_dir"/toolchains/llvm/prebuilt/*/bin | awk '{print $1}')"
	cc_a64="$ndk_bin/aarch64-linux-android${api}-clang"
	cxx_a64="$ndk_bin/aarch64-linux-android${api}-clang++"
	[[ -x "$cc_a64" ]] || c64_die "NDK compiler not found: $cc_a64"

	mkdir -p "$build_out"
	"$cc_a64" -std=c17 -O2 -Wall -Wextra "$ROOT/tools/android/apps/gles3_demo.c" -lEGL -lGLESv3 -llog -lm -o "$build_out/craft64-android-gles3-bin"
	"$cc_a64" -std=c17 -O2 -Wall -Wextra "$ROOT/tools/android/apps/gles3_bench.c" -lEGL -lGLESv3 -lm -o "$build_out/craft64-android-gles3-bench-bin"
	"$cxx_a64" -O2 -Wall -Wextra -shared -fPIC -fexceptions "$ROOT/tools/android/apps/ndk_plugin.cpp" -static-libstdc++ -o "$build_out/libcraft64_ndk_plugin.so"
	"$cc_a64" -std=c17 -O2 -Wall -Wextra "$ROOT/tools/android/apps/ndk_check.c" -ldl -o "$build_out/craft64-android-ndk-check-bin"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset android-gles3 --out "$build_out/craft64-android-gles3.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset android-gles3-bench --out "$build_out/craft64-android-gles3-bench.png"

	install_apps_script() {
		echo 'set -euo pipefail'
		c64_emit_desktop_helper
		cat <<'SH'
STAGE=$1
APP_DIR="$HOME/Applications/android"
ROOTFS="$HOME/Applications/android-rootfs"
BIN_DIR="$HOME/.local/bin"
mkdir -p "$APP_DIR" "$BIN_DIR" "$ROOTFS/system/bin" "$ROOTFS/system/lib64"
install -m 755 "$STAGE/craft64-android-gles3-bin" "$ROOTFS/system/bin/craft64-android-gles3-bin"
install -m 755 "$STAGE/craft64-android-gles3-bench-bin" "$ROOTFS/system/bin/craft64-android-gles3-bench-bin"
install -m 755 "$STAGE/craft64-android-ndk-check-bin" "$ROOTFS/system/bin/craft64-android-ndk-check-bin"
install -m 755 "$STAGE/libcraft64_ndk_plugin.so" "$ROOTFS/system/lib64/libcraft64_ndk_plugin.so"
ln -sfn craft64-android-gles3-bin "$ROOTFS/system/bin/gles3"
ln -sfn craft64-android-gles3-bench-bin "$ROOTFS/system/bin/gles3-bench"
ln -sfn craft64-android-ndk-check-bin "$ROOTFS/system/bin/ndk-check"
rm -f "$APP_DIR/run-android-gles3.sh" "$APP_DIR/run-android-gles3-bench.sh" \
	"$APP_DIR/run-android-toybox.sh" "$APP_DIR/run-android-ndk-check.sh" \
	"$APP_DIR/demo-android-gles3-bench.sh" "$APP_DIR/launch-android-gles3-bench-desktop.sh" \
	"$BIN_DIR/craft64-android-gles3" "$BIN_DIR/craft64-android-gles3-bench" \
	"$BIN_DIR/craft64-android-toybox" "$BIN_DIR/craft64-android-ndk-check"
install_desktop_entry "craft64-android-gles3" "GLES3 3D Demo" \
	"OpenGL ES 3.0 3D graphics showcase" \
	"$BIN_DIR/craft64 shell android --gui --title \"GLES3 3D Demo\" -- gles3 --frames 600" \
	"$STAGE/craft64-android-gles3.png" "Graphics;" "Android-GLES3.desktop"
install_desktop_entry "craft64-android-gles3-bench" "GLES3 Benchmark" \
	"OpenGL ES 3.0 multi-scene 3D GPU benchmark" \
	"$BIN_DIR/craft64 shell android --terminal --hold --gui --title \"GLES3 Benchmark\" -- gles3-bench --frames 120" \
	"$STAGE/craft64-android-gles3-bench.png" "Graphics;" "Android-GLES3-Bench.desktop"
echo "Installed Android apps in $ROOTFS/system/bin (run via: craft64 shell android)"
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		local remote_tmp
		remote_tmp="$(ssh -- "$RV64_HOST" mktemp -d /tmp/craft64-android-apps.XXXXXXXX)"
		scp -q "$build_out"/{craft64-android-gles3-bin,craft64-android-gles3-bench-bin,craft64-android-ndk-check-bin,libcraft64_ndk_plugin.so,craft64-android-gles3.png,craft64-android-gles3-bench.png} "$RV64_HOST:$remote_tmp/"
		install_apps_script | ssh -- "$RV64_HOST" "bash -s -- $(printf '%q' "$remote_tmp"); rm -rf -- $(printf '%q' "$remote_tmp")"
	else
		install_apps_script | bash -s -- "$build_out"
	fi
}

cmd_termux() {
	local local_cache="$ROOT/build/android/termux-overlay"
	local rootfs="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
	local bin_dir="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
	local run_test=1
	local packages=("jq" "lua54" "sqlite" "cmatrix")

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--rootfs) rootfs="$2"; shift 2 ;;
		--bin-dir) bin_dir="$2"; shift 2 ;;
		--no-test) run_test=0; shift ;;
		-h|--help) usage; exit 0 ;;
		*) c64_die "termux: unknown option: $1" ;;
		esac
	done

	mkdir -p "$local_cache"
	if [[ -f "$local_cache/.termux-showcase.ok" && -d "$local_cache/data/data/com.termux/files/usr/bin" ]]; then
		echo "[android-termux] using cached Termux overlay in $local_cache"
	else
		python3 -B "$ROOT/tools/lib/apt_fetch.py" \
			--base-url "https://packages.termux.dev/apt/termux-main/" \
			--index "dists/stable/main/binary-aarch64/Packages.gz" \
			--out "$local_cache" --cache-dir "$local_cache/.debs" \
			--extractor python --clean-debs --marker "$local_cache/.termux-showcase.ok" \
			"${packages[@]}"
		rm -rf "$local_cache/.debs"
		echo "[android-termux] overlay prepared"
	fi

	local icon_png="$local_cache/craft64-android-termux.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset android-termux --out "$icon_png"

	install_termux_script() {
		echo 'set -euo pipefail'
		c64_emit_desktop_helper
		cat <<'SH'
ROOTFS=$1 BIN_DIR=$2 ICON_SRC=$3
APP_DIR="$HOME/Applications/android"
mkdir -p "$BIN_DIR" "$APP_DIR"
TERMUX_USR="/data/data/com.termux/files/usr"
[[ -x "$ROOTFS$TERMUX_USR/bin/lua5.4" && ! -e "$ROOTFS$TERMUX_USR/bin/lua" ]] && ln -sfn lua5.4 "$ROOTFS$TERMUX_USR/bin/lua"
rm -f "$BIN_DIR/craft64-android-jq" "$BIN_DIR/craft64-android-lua" \
	"$BIN_DIR/craft64-android-sqlite3" "$BIN_DIR/craft64-android-cmatrix" \
	"$BIN_DIR/craft64-android-termux" "$APP_DIR/run-android-jq.sh" \
	"$APP_DIR/run-android-lua.sh" "$APP_DIR/run-android-sqlite3.sh" \
	"$APP_DIR/run-android-cmatrix.sh" "$APP_DIR/demo-android-termux.sh" \
	"$APP_DIR/launch-android-termux-desktop.sh"
rm -rf "$APP_DIR/termux-shims"
install_desktop_entry "craft64-android-termux" "Termux" \
	"Android terminal environment (jq, Lua, SQLite, cmatrix)" \
	"$BIN_DIR/craft64 shell android --terminal" "$ICON_SRC" \
	"System;TerminalEmulator;" "Android-Termux.desktop"
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		echo "[android-termux] deploying Termux overlay to $RV64_HOST"
		ssh -- "$RV64_HOST" 'mkdir -p "$HOME/Applications/android-rootfs" "$HOME/Applications/icons"'
		tar -C "$local_cache" -czf - data | ssh -- "$RV64_HOST" 'tar -C "$HOME/Applications/android-rootfs" -xzf -'
		scp -q "$icon_png" "$RV64_HOST:Applications/icons/craft64-android-termux.png"
		install_termux_script | ssh -- "$RV64_HOST" \
			'bash -s -- "$HOME/Applications/android-rootfs" "$HOME/.local/bin" "$HOME/Applications/icons/craft64-android-termux.png"'
		if [[ "$run_test" -eq 1 ]]; then
			ssh -- "$RV64_HOST" 'bash -s' <<'EOF'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
printf '{"runtime":"CRaft64","guest":"Android-Termux","nums":[1,2,3,4]}\n' | craft64 shell android -- jq -c '{runtime, guest, sum: (.nums | add)}'
craft64 shell android -- lua -e 'print("Termux Lua " .. _VERSION .. " sum=" .. (10+20+12))'
craft64 shell android -- sqlite3 :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
EOF
		fi
	else
		[[ -L "$rootfs/system/bin/linker64" || -x "$rootfs/system/bin/linker64" ]] || \
			c64_die "Android rootfs not found at $rootfs (run ./tools/android/setup.sh rootfs first)"
		cp -a "$local_cache/data" "$rootfs/"
		install_termux_script | bash -s -- "$rootfs" "$bin_dir" "$icon_png"
		if [[ "$run_test" -eq 1 ]]; then
			local c64="${CRAFT64_BIN:-$ROOT/build/host/craft64}"
			printf '{"runtime":"CRaft64","guest":"Android-Termux","nums":[1,2,3,4]}\n' | \
				CRAFT64_BIN="$c64" "$ROOT/tools/shell/craft64-shell" android --rootfs "$rootfs" -- jq -c '{runtime, guest, sum: (.nums | add)}'
			CRAFT64_BIN="$c64" "$ROOT/tools/shell/craft64-shell" android --rootfs "$rootfs" -- lua -e 'print("Termux Lua " .. _VERSION .. " sum=" .. (10+20+12))'
			CRAFT64_BIN="$c64" "$ROOT/tools/shell/craft64-shell" android --rootfs "$rootfs" -- sqlite3 :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
		fi
	fi
	echo "[android-termux] done"
}

cmd_llama() {
	local api="${ANDROID_API:-30}"
	local rootfs="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
	local bin_dir="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
	local src_dir="$ROOT/build/android/llama.cpp"
	local build_dir="$ROOT/build/android/llama-build"
	local out_bin="$ROOT/build/android/llama-bin"
	local model_dir="$ROOT/build/android/models"
	local model_name="${LLAMA_MODEL_NAME:-SmolLM2-135M-Instruct-Q4_K_M.gguf}"
	local model_url="${LLAMA_MODEL_URL:-https://huggingface.co/bartowski/SmolLM2-135M-Instruct-GGUF/resolve/main/SmolLM2-135M-Instruct-Q4_K_M.gguf}"
	local with_model=1

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--rootfs) rootfs="$2"; shift 2 ;;
		--bin-dir) bin_dir="$2"; shift 2 ;;
		--no-model) with_model=0; shift ;;
		-h|--help) usage; exit 0 ;;
		*) c64_die "llama: unknown option: $1" ;;
		esac
	done

	if [[ -x "$out_bin/llama-simple" && -x "$out_bin/llama-bench" ]]; then
		echo "[android-llama] using cached Android arm64-v8a binaries in $out_bin"
	else
		local ndk ndk_bin b
		ndk="$(c64_find_android_ndk "$ROOT")"
		ndk_bin="$(echo "$ndk"/toolchains/llvm/prebuilt/*/bin | awk '{print $1}')"
		if [[ ! -d "$src_dir/.git" ]]; then
			mkdir -p "$(dirname "$src_dir")"
			git clone --depth 1 https://github.com/ggml-org/llama.cpp.git "$src_dir"
		fi
		cmake -S "$src_dir" -B "$build_dir" \
			-DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
			-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-${api}" \
			-DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
			-DGGML_OPENMP=OFF -DGGML_NATIVE=OFF -DGGML_CPU_KLEIDIAI=OFF -DGGML_LLAMAFILE=OFF \
			-DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=ON -DLLAMA_BUILD_TOOLS=ON \
			-DLLAMA_BUILD_SERVER=OFF -DLLAMA_CURL=OFF -DLLAMA_OPENSSL=OFF
		cmake --build "$build_dir" --target llama-bench llama-simple -j"$(nproc)"
		mkdir -p "$out_bin"
		for b in llama-bench llama-simple; do
			cp "$build_dir/bin/$b" "$out_bin/$b"
			"$ndk_bin/llvm-strip" --strip-all "$out_bin/$b"
		done
	fi

	[[ "$with_model" -eq 1 ]] && c64_fetch_cached "$model_url" "$model_dir/$model_name" "$model_name"
	local icon_png="$out_bin/craft64-android-llama.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset android-llama --out "$icon_png"

	install_llama_script() {
		echo 'set -euo pipefail'
		c64_emit_desktop_helper
		cat <<'SH'
ROOTFS=$1 BIN_DIR=$2 MODEL_NAME=$3 ICON_SRC=$4
APP_DIR="$HOME/Applications/android"
MODEL_DST="$HOME/Applications/android/models"
mkdir -p "$APP_DIR" "$BIN_DIR" "$MODEL_DST" "$ROOTFS/system/bin"
rm -f "$APP_DIR/run-android-llama.sh" "$APP_DIR/run-android-llama-bench.sh" \
	"$APP_DIR/demo-android-llama.sh" "$APP_DIR/launch-android-llama-desktop.sh" \
	"$BIN_DIR/craft64-android-llama" "$BIN_DIR/craft64-android-llama-bench"
install_desktop_entry "craft64-android-llama" "Llama.cpp" \
	"Local LLM inference and benchmark (SmolLM2-135M)" \
	"$BIN_DIR/craft64 shell android --terminal --hold -- llama-simple -m $MODEL_DST/$MODEL_NAME -n 32 \"RISC-V is an open instruction set architecture that\"" \
	"$ICON_SRC" "Development;" "Android-Llama.desktop"
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		echo "[android-llama] deploying binaries to $RV64_HOST"
		ssh -- "$RV64_HOST" 'mkdir -p "$HOME/Applications/android-rootfs/system/bin" "$HOME/Applications/android/models" "$HOME/Applications/icons"'
		scp -q "$out_bin/llama-simple" "$out_bin/llama-bench" "$RV64_HOST:Applications/android-rootfs/system/bin/"
		scp -q "$icon_png" "$RV64_HOST:Applications/icons/craft64-android-llama.png"
		if [[ "$with_model" -eq 1 ]]; then
			local local_size remote_size
			local_size="$(stat -c%s "$model_dir/$model_name")"
			remote_size="$(ssh -- "$RV64_HOST" "stat -c%s \"\$HOME/Applications/android/models/$model_name\" 2>/dev/null || echo 0")"
			if [[ "$remote_size" != "$local_size" ]]; then
				echo "[android-llama] uploading $model_name to $RV64_HOST"
				scp -q "$model_dir/$model_name" "$RV64_HOST:Applications/android/models/$model_name"
			fi
		fi
		install_llama_script | ssh -- "$RV64_HOST" \
			"bash -s -- \"\$HOME/Applications/android-rootfs\" \"\$HOME/.local/bin\" $(printf '%q' "$model_name") \"\$HOME/Applications/icons/craft64-android-llama.png\""
	else
		mkdir -p "$rootfs/system/bin" "$HOME/Applications/android/models"
		install -m 755 "$out_bin/llama-simple" "$rootfs/system/bin/llama-simple"
		install -m 755 "$out_bin/llama-bench" "$rootfs/system/bin/llama-bench"
		if [[ "$with_model" -eq 1 && "$model_dir/$model_name" != "$HOME/Applications/android/models/$model_name" ]]; then
			cp -f "$model_dir/$model_name" "$HOME/Applications/android/models/$model_name"
		fi
		install_llama_script | bash -s -- "$rootfs" "$bin_dir" "$model_name" "$icon_png"
	fi
	echo "[android-llama] done"
}

cmd_atl() {
	local cache_rootfs="$ROOT/build/android/atl-rootfs"
	local cache_apks="$ROOT/build/android/atl-apks"
	local app_apks="$ROOT/build/android/apks"
	local target_rootfs="${CRAFT64_ATL_ROOTFS:-$HOME/Applications/atl-rootfs}"
	local force=0
	local rar_url="${RAR_URL:-https://www.rarlab.com/rar/rar-android-701.123.apk}"
	local pinball_url="${PINBALL_URL:-https://f-droid.org/repo/com.dozingcatsoftware.bouncy_43.apk}"

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--rootfs) target_rootfs="$2"; shift 2 ;;
		--force) force=1; shift ;;
		-h|--help) usage; exit 0 ;;
		*) c64_die "atl: unknown option: $1" ;;
		esac
	done

	if [[ "$force" -eq 0 && -f "$cache_rootfs/.atl-v1.ok" && -x "$cache_rootfs/usr/bin/android-translation-layer" ]]; then
		echo "[android-atl] using cached Alpine Edge aarch64 ATL rootfs"
	else
		mkdir -p "$cache_rootfs" "$cache_apks"
		python3 -B - "$cache_rootfs" "$cache_apks" <<'PY'
import concurrent.futures, io, os, sys, tarfile, urllib.request, zlib

root, cache = sys.argv[1], sys.argv[2]
pkgs, provides = {}, {}
for repo in ("main", "community", "testing"):
	url = f"https://dl-cdn.alpinelinux.org/alpine/edge/{repo}/aarch64/APKINDEX.tar.gz"
	req = urllib.request.Request(url, headers={"User-Agent": "craft64-atl/1.0"})
	with urllib.request.urlopen(req, timeout=30) as resp:
		data = resp.read()
	tf = tarfile.open(fileobj=io.BytesIO(data), mode="r:gz")
	idx = tf.extractfile("APKINDEX").read().decode("utf-8", errors="replace")
	for stanza in idx.split("\n\n"):
		kv = dict(line.split(":", 1) for line in stanza.splitlines() if ":" in line)
		p = kv.get("P")
		if not p:
			continue
		pkgs[p] = (repo, kv)
		provides.setdefault(p, []).append(p)
		for tok in kv.get("p", "").split():
			provides.setdefault(tok.split("=", 1)[0], []).append(p)

def strip_ver(dep):
	for sep in (">=", "<=", "=", ">", "<", "~"):
		if sep in dep:
			dep = dep.split(sep, 1)[0]
	return dep

seeds = [
	"android-translation-layer", "wolfssl-jni", "font-dejavu", "adwaita-icon-theme",
	"mesa-dri-gallium", "mesa-egl", "mesa-gles", "bash", "busybox", "gsettings-desktop-schemas",
]
resolved, queue = {}, list(seeds)
while queue:
	dep = queue.pop(0)
	if not dep or dep.startswith("!"):
		continue
	base = strip_ver(dep)
	if base in ("wolfssl", "so:libwolfssl.so.46"):
		base = "wolfssl-jni"
	if base in resolved:
		continue
	cands = provides.get(base)
	if not cands:
		continue
	chosen = base if base in pkgs else sorted(cands, key=lambda n: (n.endswith("-dbg"), "vulkan" in n, len(n)))[0]
	if chosen == "wolfssl":
		chosen = "wolfssl-jni"
	if chosen in resolved:
		continue
	repo, kv = pkgs[chosen]
	resolved[chosen] = (repo, kv)
	queue.extend(kv.get("D", "").split())

print(f"[android-atl] downloading {len(resolved)} Alpine aarch64 packages...")

def download_one(item):
	name, (repo, kv) = item
	fn = f"{name}-{kv['V']}.apk"
	dest = os.path.join(cache, fn)
	if os.path.exists(dest) and os.path.getsize(dest) > 0:
		return name, dest
	url = f"https://dl-cdn.alpinelinux.org/alpine/edge/{repo}/aarch64/{fn}"
	req = urllib.request.Request(url, headers={"User-Agent": "craft64-atl/1.0"})
	with urllib.request.urlopen(req, timeout=60) as resp:
		data = resp.read()
	tmp = dest + ".tmp"
	with open(tmp, "wb") as f:
		f.write(data)
	os.replace(tmp, dest)
	return name, dest

with concurrent.futures.ThreadPoolExecutor(max_workers=12) as ex:
	apk_items = list(ex.map(download_one, resolved.items()))
apk_items.sort(key=lambda x: (x[0] == "wolfssl-jni", x[0]))

root_abs = os.path.abspath(root)
for _name, path in apk_items:
	raw = open(path, "rb").read()
	pos, streams = 0, []
	while pos < len(raw) and raw[pos : pos + 2] == b"\x1f\x8b":
		dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
		streams.append(dec.decompress(raw[pos:]) + dec.flush())
		consumed = len(raw[pos:]) - len(dec.unused_data)
		if consumed <= 0:
			break
		pos += consumed
	for s in streams:
		if not s:
			continue
		try:
			tf = tarfile.open(fileobj=io.BytesIO(s), mode="r:")
			if any(n.startswith(".SIGN") for n in tf.getnames()):
				continue
			for m in tf.getmembers():
				if m.name.startswith(".") or m.isdev():
					continue
				target = os.path.normpath(os.path.join(root_abs, m.name))
				if not target.startswith(root_abs):
					continue
				if m.isdir():
					os.makedirs(target, exist_ok=True)
				elif m.issym():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					if os.path.lexists(target):
						os.unlink(target)
					os.symlink(m.linkname, target)
				elif m.islnk():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					src = os.path.normpath(os.path.join(root_abs, m.linkname))
					if os.path.lexists(target):
						os.unlink(target)
					if os.path.exists(src):
						os.link(src, target)
				elif m.isfile():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					if os.path.lexists(target):
						os.unlink(target)
					fobj = tf.extractfile(m)
					if fobj is not None:
						open(target, "wb").write(fobj.read())
						try:
							os.chmod(target, m.mode & 0o7777)
						except OSError:
							pass
		except tarfile.TarError:
			continue

for d in ("dev", "proc", "sys", "tmp", "run", "etc", "home", "root", "var/tmp", "var/cache", "usr/lib/art"):
	os.makedirs(os.path.join(root_abs, d), exist_ok=True)
open(os.path.join(root_abs, ".atl-v1.ok"), "w", encoding="utf-8").write(f"{len(apk_items)}\n")
print("[android-atl] rootfs ready")
PY
	fi

	mkdir -p "$app_apks"
	c64_fetch_cached "$rar_url" "$app_apks/rar.apk" "rar.apk"
	c64_fetch_cached "$pinball_url" "$app_apks/vector-pinball.apk" "vector-pinball.apk"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset rar --out "$app_apks/rar.png"
	python3 -B "$ROOT/tools/lib/make_icon.py" --preset vector-pinball --out "$app_apks/vector-pinball.png"

	register_atl_script() {
		cat <<'SH'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
mkdir -p "$HOME/Applications/rar" "$HOME/Applications/vector-pinball" "$HOME/.local/share/android_translation_layer"
cat >"$HOME/Applications/rar/app.json" <<'JSON'
{
	"schema": 1, "id": "rar", "name": "RAR", "domain": "android-apk",
	"apk": "app.apk", "args": ["-w", "960", "-h", "640"], "icon": "icon.png",
	"wm_class": "com.rarlab.rar", "categories": ["Utility", "Archiving"]
}
JSON
cat >"$HOME/Applications/vector-pinball/app.json" <<'JSON'
{
	"schema": 1, "id": "vector-pinball", "name": "Vector Pinball", "domain": "android-apk",
	"apk": "app.apk", "args": ["-w", "540", "-h", "820"], "icon": "icon.png",
	"wm_class": "com.dozingcatsoftware.bouncy", "categories": ["Game", "ArcadeGame"]
}
JSON
craft64 app register "$HOME/Applications/rar"
craft64 app register "$HOME/Applications/vector-pinball"
echo "[android-atl] registered rar and vector-pinball (launch via: craft64 app run rar | craft64 app run vector-pinball)"
SH
	}

	if [[ -n "$RV64_HOST" ]]; then
		echo "[android-atl] deploying to $RV64_HOST"
		ssh -- "$RV64_HOST" 'mkdir -p "$HOME/Applications/atl-rootfs" "$HOME/Applications/rar" "$HOME/Applications/vector-pinball"'
		if [[ "$force" -eq 1 ]] || ! ssh -- "$RV64_HOST" '[[ -f "$HOME/Applications/atl-rootfs/.atl-v1.ok" ]]'; then
			if command -v zstd >/dev/null 2>&1 && ssh -- "$RV64_HOST" 'command -v zstd >/dev/null 2>&1'; then
				tar -C "$cache_rootfs" -cf - . | zstd -T0 -1 | ssh -- "$RV64_HOST" 'zstd -dc | tar -C "$HOME/Applications/atl-rootfs" -xf -'
			else
				tar -C "$cache_rootfs" -czf - . | ssh -- "$RV64_HOST" 'tar -C "$HOME/Applications/atl-rootfs" -xzf -'
			fi
		fi
		scp -q "$app_apks/rar.apk" "$RV64_HOST:Applications/rar/app.apk"
		scp -q "$app_apks/rar.png" "$RV64_HOST:Applications/rar/icon.png"
		scp -q "$app_apks/vector-pinball.apk" "$RV64_HOST:Applications/vector-pinball/app.apk"
		scp -q "$app_apks/vector-pinball.png" "$RV64_HOST:Applications/vector-pinball/icon.png"
		register_atl_script | ssh -- "$RV64_HOST" 'bash -s'
	else
		mkdir -p "$target_rootfs" "$HOME/Applications/rar" "$HOME/Applications/vector-pinball"
		if [[ "$(cd "$cache_rootfs" && pwd)" != "$(cd "$target_rootfs" && pwd)" ]]; then
			tar -C "$cache_rootfs" -cf - . | tar -C "$target_rootfs" -xf -
		fi
		cp -f "$app_apks/rar.apk" "$HOME/Applications/rar/app.apk"
		install -m 644 "$app_apks/rar.png" "$HOME/Applications/rar/icon.png"
		cp -f "$app_apks/vector-pinball.apk" "$HOME/Applications/vector-pinball/app.apk"
		install -m 644 "$app_apks/vector-pinball.png" "$HOME/Applications/vector-pinball/icon.png"
		register_atl_script | bash -s
	fi
	echo "[android-atl] done"
}

cmd="${1:-}"
[[ $# -gt 0 ]] && shift
case "$cmd" in
	rootfs) cmd_rootfs "$@" ;;
	apps) cmd_apps "$@" ;;
	termux) cmd_termux "$@" ;;
	llama) cmd_llama "$@" ;;
	atl) cmd_atl "$@" ;;
	all)
		cmd_rootfs
		cmd_apps
		cmd_termux --no-test
		cmd_llama
		;;
	-h|--help|"") usage; [[ -n "$cmd" ]] && exit 0 || exit 2 ;;
	*) c64_die "unknown command: $cmd (use rootfs|apps|termux|llama|atl|all)" ;;
esac
