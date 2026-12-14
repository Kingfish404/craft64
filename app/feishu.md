# Feishu / 飞书 (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Feishu Linux ARM64 (`bytedance-feishu-stable` `7.72.x / 8.4.23`, Electron / Chromium multi-process architecture with `backend`, `monitor`, and `jsruntime_service`) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **Feishu for Linux (ARM64 / `arm64`)** Debian package (`Feishu-linux_arm64-*.deb`) from `https://www.feishu.cn/download` and save it to `$HOME/Downloads/`.
2. Extract without `root` into `$HOME/Applications/feishu/`:
   ```sh
   mkdir -p "$HOME/Applications/feishu"
   dpkg-deb -x "$HOME/Downloads/Feishu-linux_arm64-"*.deb "$HOME/Applications/feishu"
   ```
3. Key extracted paths under `$HOME/Applications/feishu/opt/bytedance/feishu/`:
   - Main Electron binary: `feishu` (ARM64 PIE).
   - Core native libraries: `libframe.so` (~322 MiB), `liblark.so` (~94 MiB), `libbackend.so`, `lib_lightgbm.so`.
   - Icons: `product_logo_{16,24,32,48,64,128,256}.png`, `product_logo_{128,256}.svg`.
   - Web passport UI: `webcontent/passport/`.

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 `noble` ARM64; see [README.md](README.md)).
- **Required extra package - `libgomp1` (`arm64`)**: `libbackend.so` dynamically loads `liblark.so`, which links against `lib_lightgbm.so` -> `libgomp.so.1`. Without `libgomp.so.1` in `desktop-rootfs`, `dlopen("liblark.so")` fails silently and the `backend` helper crashes at `pc=0x0` with `"Oops, something went wrong. Please restart Feishu(backend)"`.
  Install Ubuntu 24.04 `arm64` `libgomp1` without `root` and record it in `packages.tsv`:
  ```sh
  curl -fL -o /tmp/libgomp1_arm64.deb \
    "http://ports.ubuntu.com/ubuntu-ports/pool/main/g/gcc-14/libgomp1_14-20240412-0ubuntu1_arm64.deb"
  dpkg-deb -x /tmp/libgomp1_arm64.deb "$HOME/Applications/desktop-rootfs"
  rm -f /tmp/libgomp1_arm64.deb
  ```
- **GTK3 & GSettings schemas**: Ensure `libgtk-3-0t64`, `libgtk-3-common`, `gsettings-desktop-schemas` are installed in `desktop-rootfs` and compile schemas once:
  ```sh
  glib-compile-schemas "$HOME/Applications/desktop-rootfs/usr/share/glib-2.0/schemas"
  ```

## 3. Launcher Script (`$HOME/Applications/feishu/run-feishu.sh`)

Symlink `$HOME/.local/bin/craft64-feishu` -> `$HOME/Applications/feishu/run-feishu.sh`:

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
export CRAFT64_APP="feishu"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
app_dir="$dir/opt/bytedance/feishu"

export DISPLAY="${DISPLAY:-:0}"
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
  export XAUTHORITY="$HOME/.Xauthority"
fi
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export GSETTINGS_SCHEMA_DIR="$rootfs/usr/share/glib-2.0/schemas"
export LD_LIBRARY_PATH="$app_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export ELECTRON_DISABLE_SANDBOX=1

gpu_mode="${CRAFT64_GPU_MODE:-}"
if [ -z "$gpu_mode" ]; then
  if [ -r /dev/dri/renderD128 ] && [ -w /dev/dri/renderD128 ]; then
    gpu_mode="thunk"
  elif [ -S "${CRAFT64_VIRGL_SOCKET:-/tmp/.virgl_test}" ]; then
    gpu_mode="virgl"
  else
    gpu_mode="sw"
  fi
fi

# Resolve the active XDG config directory (important for remote-desktop sessions
# that override XDG_CONFIG_HOME) and configure GPU + slow-core watchdog overrides.
suppress_watchdog="${FEISHU_SUPPRESS_WATCHDOG:-1}"
enable_hw_gpu=0
if [ "$gpu_mode" != "sw" ] && [ "${FEISHU_GPU:-1}" != "0" ]; then
  enable_hw_gpu=1
fi
if [ "$enable_hw_gpu" = "1" ] || [ "$suppress_watchdog" != "0" ]; then
  if command -v python3 >/dev/null 2>&1; then
    ENABLE_HW_GPU="$enable_hw_gpu" SUPPRESS_WATCHDOG="$suppress_watchdog" python3 - <<'PY' 2>/dev/null || true
import glob, json, os
from pathlib import Path

xdg_cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
cfg = Path(xdg_cfg) / "LarkShell"
cfg.mkdir(parents=True, exist_ok=True)
hw_gpu = os.environ.get("ENABLE_HW_GPU") == "1"
suppress = os.environ.get("SUPPRESS_WATCHDOG") != "0"

if hw_gpu:
	local = cfg / "Local State"
	ls = {}
	if local.exists():
		try:
			ls = json.loads(local.read_text())
		except Exception:
			ls = {}
	ls["hardware_acceleration_mode"] = {"enabled": True}
	local.write_text(json.dumps(ls))

want_en = []
want_dis = []
if hw_gpu:
	want_en.append("lark.linux_enable_gpu_by_default")
if suppress:
	want_en.extend([
		"lark.core.disable_page_recovery_toolbar",
		"lark.core.pc.mock_fg_from_cmd",
	])
	want_dis.extend([
		"lark.core.blank_paint_toast",
		"lark.pc.enable_frame_self_heartbeat_atomic_detect",
		"lark.unresponsive.dialog",
	])

targets = [cfg / "Remote_Feature_Default"] + [Path(p) for p in sorted(glob.glob(str(cfg / "Remote_Feature_*")))]
seen = set()
patched = False
for p in targets:
	if not p.exists():
		continue
	rp = p.resolve()
	if rp in seen:
		continue
	seen.add(rp)
	try:
		rf = json.loads(rp.read_text())
	except Exception:
		rf = {"content": {"disabled": [], "enabled": []}, "header": "269485321,1797043596,2066528917"}
	c = rf.setdefault("content", {})
	en = [x for x in c.get("enabled", []) if x not in want_dis]
	dis = [x for x in c.get("disabled", []) if x not in want_en]
	for x in want_en:
		if x not in en:
			en.append(x)
	for x in want_dis:
		if x not in dis:
			dis.append(x)
	c["enabled"] = en
	c["disabled"] = dis
	rp.write_text(json.dumps(rf))
	patched = True

if not patched:
	(cfg / "Remote_Feature_Default").write_text(json.dumps({
		"content": {"disabled": want_dis, "enabled": want_en},
		"header": "269485321,1797043596,2066528917",
	}))
PY
  fi
fi

extra_flags=(--no-sandbox --disable-dev-shm-usage)
if [ "$suppress_watchdog" != "0" ]; then
  en_fgs="lark.core.disable_page_recovery_toolbar"
  if [ "$enable_hw_gpu" = "1" ]; then
    en_fgs="$en_fgs,lark.linux_enable_gpu_by_default"
  fi
  extra_flags+=(
    --enable-fgs="$en_fgs"
    --disable-fgs="lark.core.blank_paint_toast,lark.pc.enable_frame_self_heartbeat_atomic_detect,lark.unresponsive.dialog"
  )
fi
case "$gpu_mode" in
  thunk)
    export CRAFT64_GRAPHICS_THUNKS=1
    export LIBGL_ALWAYS_SOFTWARE=0
    unset GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    if [ "${FEISHU_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    else
      extra_flags+=(--num-raster-threads=1 --disable-smooth-scrolling --disable-threaded-animation --animation-duration-scale=0)
    fi
    ;;
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    if [ "${FEISHU_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE=1
    export MESA_LOADER_DRIVER_OVERRIDE=swrast
    export GALLIUM_DRIVER=llvmpipe
    if [ "${FEISHU_GPU:-0}" != "1" ]; then
      extra_flags+=(--disable-gpu --num-raster-threads=1 --disable-smooth-scrolling --disable-threaded-animation --animation-duration-scale=0)
    fi
    ;;
esac

# Activate [DevtoolsMode] to keep Messenger inside the warm profile_main
# renderer instead of spawning renderer-messenger-standalone (which hits a
# 20 s SIGKILL watchdog loop on lower-clocked RV64 cores without zygote).
debug_port="${FEISHU_DEBUG_PORT:-9222}"
if [ -n "$debug_port" ] && [ "$debug_port" != "off" ] && [ "$debug_port" != "0" ]; then
  extra_flags+=(--remote-debugging-port="$debug_port")
fi

# Give utility processes (notably jsruntime_service) sufficient handshake time
# beyond Chromium's 15 s EnsureConnected() default while cold-loading 7-8
# processes simultaneously on RV64 boards.
ipc_timeout="${FEISHU_IPC_TIMEOUT:-120}"
if [ -n "$ipc_timeout" ] && [ "$ipc_timeout" != "0" ]; then
  extra_flags+=(--ipc-connection-timeout="$ipc_timeout")
fi

cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi
exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$app_dir/feishu" "${extra_flags[@]}" "$@"
```

Make executable and symlink:

```sh
chmod +x "$HOME/Applications/feishu/run-feishu.sh"
mkdir -p "$HOME/.local/bin"
ln -sfn "$HOME/Applications/feishu/run-feishu.sh" "$HOME/.local/bin/craft64-feishu"
```

## 4. Runtime Notes & Configuration

- **GPU settings.** When the render node is accessible, the launcher defaults to `CRAFT64_GPU_MODE=thunk`. On an existing profile, inspect `hardware_acceleration_mode.enabled` in `Local State` and look for `lark.linux_enable_gpu_by_default` in both `content.enabled` and `content.disabled` in `Remote_Feature_Default`. They can disagree. Older launchers rewrite both files on every hardware launch. Test those launchers only with an isolated home. Verify the GPU process and Chromium's `gpu_compositing` status after startup. Use `FEISHU_GPU=0` to test software compositing.
- **Presentation depends on the window.** Set `CRAFT64_GFX_TRACE=1` and correlate each `xid` with `xwininfo -id <xid>`. On K3 with PowerVR and X11, Feishu 8.4.23 used native EGL for the 24-bit main window (`native swap`, `pb=0`, `ok=1`). A 32-bit Apollo window on the same display required Pbuffer readback (`pb=1`, `shm=1`, `bgra=1`). The driver lacked a matching ARGB visual. Check the actual swap, dimensions, colors and alpha before attributing slow frames to a presentation path. A surfaceless flag alone cannot establish zero-copy presentation.
- **Shared translations.** Keep the default shared translation cache for the multi-process launch. Use `CRAFT64_SHARED_CACHE=off` to isolate its effect. Chromium's `--disable-dev-shm-usage` and CRaft64's optional disk artifact cache are independent controls.
- **Debug port.** Some versions use DevtoolsMode to keep Messenger in the warm renderer and avoid a cold-start watchdog. Feishu 8.4.23 exposed a working loopback CDP listener on port 9222 in an isolated profile. Set `FEISHU_DEBUG_PORT=off` when debugging is unnecessary. Keep the listener private and use an empty test home for measurements.
- **Repeatable latency checks.** Keep the same window size, focus, warm-up, cache state and GPU mode. Check for a continuously redrawing notification before measuring idle CPU and XDamage. Compare one renderer switch at a time and confirm the effective value in the child process. Use 80 wheel events spaced 100 ms apart for input-to-FRAME_SWAP percentiles, 20 spaced 500 ms apart for first XDamage, and two 30-iteration runs updating 300 rows for layout and double-requestAnimationFrame timing. Record notification state separately. These synthetic results do not measure signed-in chat.
- **CRITICAL - `--ipc-connection-timeout=120` (`FEISHU_IPC_TIMEOUT=120`, launcher default)**: Raises Chromium's `ChildThreadImpl::EnsureConnected()` IPC handshake timeout from 15 s to 120 s so `jsruntime_service` does not self-terminate with `exit(0)` during concurrent 7-8 process cold startup on 8-core RV64 boards.
- **Memory requirement**: Feishu's 7-8 process tree (`browser`, `monitor`, `gpu-process`, `NetworkService`, `StorageService`, `backend`, `jsruntime_service`, `renderer`) settles at **~7.5-10.5 GiB RSS** (with adaptive worker JIT caches on 16 GiB hosts leaving >5 GiB available). Hosts should have at least 16 GiB RAM (32 GiB recommended for concurrent heavy apps).
- **Software compositor anti-starvation flags (default in `sw` mode)**: In CPU software-compositing mode (`--disable-gpu`), Feishu's 60 FPS loading spinner sprite sheet (`7500x300`) can saturate 4 software rasterizer threads and starve the renderer main thread during `passport` / Messenger bootstrap on lower-clocked RV64 cores (e.g., SpacemiT K1 1.6 GHz). Passing `--num-raster-threads=1 --disable-smooth-scrolling --disable-threaded-animation --animation-duration-scale=0` cuts compositor overhead and prevents infinite loading.
- **Slow-core first-load watchdog banner (`FEISHU_SUPPRESS_WATCHDOG=1`, launcher default)**: On RV64 cores, cold-evaluating initial Messenger / Calendar / Docs JS bundles can exceed `AhaPageLoadMetricsMonitor`'s `maybe_load_error_timeout_in_seconds` watchdog (`OnPageLoadMaybeLoadError`) and pop up a non-fatal recovery banner (`检测到页面出现异常 重新加载` / `This page is experiencing an issue.`) even with zero crashes. Because Lark's server re-syncs `Remote_Feature_<uid>` after sign-in and older vs. newer Feishu versions use different FG keys (`lark.core.blank_paint_toast` in 7.x vs. inverted `lark.core.disable_page_recovery_toolbar` in 8.x), the launcher resolves `${XDG_CONFIG_HOME:-$HOME/.config}/LarkShell/`, seeds `lark.core.pc.mock_fg_from_cmd` into local `Remote_Feature_*` files at startup, and passes `--enable-fgs` / `--disable-fgs` overrides so suppression persists across server FG updates and newly opened tabs (set `FEISHU_SUPPRESS_WATCHDOG=0` to opt out).
- **Guest ANGLE pass-through over host EGL/GLES**: Under `CRAFT64_GRAPHICS_THUNKS=1`, CRaft64 preserves Feishu's bundled `libEGL.so` / `libGLESv2.so` (ANGLE) as the Chromium frontend while thunking ANGLE's backend `libEGL.so.1` / `libGLESv2.so.2` calls to host hardware EGL/GLES 3.2. This satisfies Chromium's Passthrough command decoder (`GL_ANGLE_robust_client_memory`, `ANGLEGetDisplayPlatform`), prevents PowerVR dual-source LCD glyph rendering glitches, and enables zero-copy native X11 `eglSwapBuffers` (`pb=0`).
- **User Data & Cache**: `${XDG_CONFIG_HOME:-$HOME/.config}/LarkShell/` (profile, local storage, logs).

## 5. Desktop Registration

1. Install themed icons:
   ```sh
   mkdir -p "$HOME/Applications/icons" \
     "$HOME/.local/share/icons/hicolor/128x128/apps" \
     "$HOME/.local/share/icons/hicolor/256x256/apps" \
     "$HOME/.local/share/icons/hicolor/scalable/apps"
   cp -f "$HOME/Applications/feishu/opt/bytedance/feishu/product_logo_128.png" \
     "$HOME/Applications/icons/craft64-feishu.png"
   cp -f "$HOME/Applications/feishu/opt/bytedance/feishu/product_logo_128.png" \
     "$HOME/.local/share/icons/hicolor/128x128/apps/craft64-feishu.png"
   cp -f "$HOME/Applications/feishu/opt/bytedance/feishu/product_logo_256.png" \
     "$HOME/.local/share/icons/hicolor/256x256/apps/craft64-feishu.png"
   cp -f "$HOME/Applications/feishu/opt/bytedance/feishu/product_logo_256.svg" \
     "$HOME/.local/share/icons/hicolor/scalable/apps/craft64-feishu.svg"
   ```
2. Install `$HOME/.local/share/applications/craft64-feishu.desktop` (and copy to `$HOME/Desktop/Feishu.desktop`, mode `0755`, replacing `/home/<user>` with `$HOME`):
   ```ini
   [Desktop Entry]
   Type=Application
   Version=1.5
   Name=Feishu
   Name[zh_CN]=飞书
   Comment=Feishu Desktop (ARM64 via Craft64)
   Exec=/home/<user>/.local/bin/craft64-feishu %U
   Icon=/home/<user>/.local/share/icons/hicolor/256x256/apps/craft64-feishu.png
   Terminal=false
   Categories=Network;InstantMessaging;Office;
   StartupWMClass=Bytedance-feishu
   Actions=Restart;Quit;

   [Desktop Action Restart]
   Name=Restart Feishu
   Name[zh_CN]=重启 飞书
   Exec=/home/<user>/.local/bin/craft64-appctl restart feishu

   [Desktop Action Quit]
   Name=Quit Feishu Completely
   Name[zh_CN]=彻底退出 飞书
   Exec=/home/<user>/.local/bin/craft64-appctl quit feishu
   ```
3. Mark the desktop shortcut as trusted (prevents `pcmanfm-qt` exclamation-mark `!` badge) and refresh desktop caches:
   ```sh
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/Feishu.desktop" metadata::trust true
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/Feishu.desktop" metadata::trusted true
   touch "$HOME/Desktop/Feishu.desktop"
   gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor"
   update-desktop-database "$HOME/.local/share/applications"
   ```

## 6. Clean Termination & Known Pitfalls

- Feishu spawns 7-8 processes across `browser`, `monitor`, `backend`, `jsruntime_service`, `NetworkService`, `StorageService`, and `renderer`, and keeps a system-tray icon alive when the main window is closed.
- **Always terminate completely with** `craft64-appctl quit feishu` (or right-click icon -> `Quit Feishu Completely`), then verify `feishu stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, 32 GiB RAM, X11 TigerVNC)**:
  - Main window (`1316x750`) mapped in **~31.9 s**, CDP passport target ready in **~54.7 s**, full QR login screen (`Log In With QR Code` + language switcher) rendered cleanly across **7-8 processes** (**~7.67-8.00 GiB steady RSS**), **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`)**:
  - Pre-login: Main window (`1052x628`) + tray icon mapped in **~84.5 s**, CDP passport target ready in **~155.5 s**, **0 crashes** and **0 `SIGILL`**.
  - Post-login (saved auto-login session with `--remote-debugging-port=9222 --ipc-connection-timeout=120`): Full 13-item navigation sidebar rendered in **~4m11s**, full 3-column workspace with live conversation list, avatars, and message previews rendered cleanly across **8 healthy processes** (`browser`, `gpu-process`, `NetworkService`, `StorageService`, `backend`, `jsruntime_service`, `2x renderer`) with **>5.3 GiB host RAM still available**, **0 crashes**, and **0 watchdog kills**.
- Key `craft64` fixes unlocked during bring-up:
  - Scalar 64-bit AdvSIMD `CMEQ_D` (`0x7ee08c00`) and sibling scalar-D compare helpers in `src/isa/aarch64/exec/neon_lanes.c`.
  - `libgomp1` (`arm64`) in `desktop-rootfs` for `liblark.so` -> `lib_lightgbm.so`.
  - Fixing `subload_mask` in `src/compile/ir/fold.c` (`size * 8` instead of unset `bits`) which resolved `jsruntime_service` high-VA crashes.
  - Reading `/proc/meminfo` `MemAvailable:` in `src/core/host/portable/host.c` (`probe_memory_available()`) instead of `sysinfo()` `freeram + bufferram`, preventing warm Linux page cache from triggering `< 2 GiB` worker JIT cache throttling and 256 KiB arena thrashing in `backend` and `jsruntime_service`.
