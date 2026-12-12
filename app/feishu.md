# Feishu / 飞书 (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Feishu Linux ARM64 (`bytedance-feishu-stable` `7.72.x`, Electron / Chromium multi-process architecture with `backend`, `monitor`, and `jsruntime_service`) under `craft64` on RISC-V.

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
- **Required extra package — `libgomp1` (`arm64`)**: `libbackend.so` dynamically loads `liblark.so`, which links against `lib_lightgbm.so` -> `libgomp.so.1`. Without `libgomp.so.1` in `desktop-rootfs`, `dlopen("liblark.so")` fails silently and the `backend` helper crashes at `pc=0x0` with `"Oops, something went wrong. Please restart Feishu(backend)"`.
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

# Feishu gates Linux GPU initialization on both Local State and Remote_Feature_Default
# ("lark.linux_enable_gpu_by_default"); enable them automatically in hardware GPU modes.
if [ "$gpu_mode" != "sw" ] && [ "${FEISHU_GPU:-1}" != "0" ] && command -v python3 >/dev/null 2>&1; then
  python3 - <<'PY' 2>/dev/null || true
import json, os
cfg = os.path.expanduser("~/.config/LarkShell")
os.makedirs(cfg, exist_ok=True)
ls_path = os.path.join(cfg, "Local State")
ls = {}
if os.path.exists(ls_path):
  try:
    with open(ls_path) as f:
      ls = json.load(f)
  except Exception:
    ls = {}
ls["hardware_acceleration_mode"] = {"enabled": True}
with open(ls_path, "w") as f:
  json.dump(ls, f)
rf_path = os.path.join(cfg, "Remote_Feature_Default")
rf = {"content": {"disabled": [], "enabled": []}, "header": "269485321,1797043596,2066528917"}
if os.path.exists(rf_path):
  try:
    with open(rf_path) as f:
      rf = json.load(f)
  except Exception:
    pass
c = rf.setdefault("content", {})
c["disabled"] = [x for x in c.get("disabled", []) if x != "lark.linux_enable_gpu_by_default"]
en = list(c.get("enabled", []))
if "lark.linux_enable_gpu_by_default" not in en:
  en.append("lark.linux_enable_gpu_by_default")
c["enabled"] = en
with open(rf_path, "w") as f:
  json.dump(rf, f)
PY
fi

extra_flags=(--no-sandbox --disable-dev-shm-usage)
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

- **Zero-daemon Hardware GPU Acceleration (`CRAFT64_GPU_MODE=thunk`, launcher default)**: When `/dev/dri/renderD128` is accessible, `run-feishu.sh` automatically enables Feishu's Linux GPU gate (`hardware_acceleration_mode.enabled = true` in `~/.config/LarkShell/Local State` and `"lark.linux_enable_gpu_by_default"` in `~/.config/LarkShell/Remote_Feature_Default`) and lets `craft64 --desktop` automatically steer Feishu's `--type=gpu-process` child onto `--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist`. On SpacemiT K3 (`PowerVR BXM-4-64`), Feishu renders via native zero-copy X11 EGL (`surfaceless=0`); on SpacemiT K1 (`PowerVR BXE-2-32`), `craft64` automatically selects `surfaceless=1` + persistent `XShmPutImage` + `GL_BGRA` presentation. Set `CRAFT64_GPU_MODE=sw` or `FEISHU_GPU=0` to force CPU software compositing.
- **Zero-disk `/dev/shm` shared cache (default)**: Feishu loads ~650 MiB of native `.so` code (`libframe.so` 322 MiB + `liblark.so` 94 MiB + helpers) across 7–8 processes. Leaving `--artifact-cache` unset uses `craft64`'s in-memory `/dev/shm` shared translation cache with **zero disk I/O** (safe on eMMC hosts) while sharing compiled code across all Feishu processes and relaunches. Avoid passing an explicit disk directory on eMMC boards; set `CRAFT64_ARTIFACT_CACHE=off` only on RAM-constrained hosts.
- **CRITICAL — `--remote-debugging-port=9222` (`FEISHU_DEBUG_PORT=9222`, launcher default)**: Because `--no-sandbox` disables Chromium's zygote, cold-spawning Feishu's separate `renderer-messenger-standalone` process requires re-loading `libframe.so` (322 MiB), which exceeds Feishu's ~20 s browser watchdog and causes an infinite `SIGKILL` respawn loop after login on lower-clocked RV64 cores. Passing `--remote-debugging-port=9222` activates Feishu's `[DevtoolsMode]`, keeping Messenger inside the already-warm `profile_main` renderer with zero watchdog kills (production Feishu keeps `lark.pc.devtools.enable=0`, so no external debugging socket is exposed).
- **CRITICAL — `--ipc-connection-timeout=120` (`FEISHU_IPC_TIMEOUT=120`, launcher default)**: Raises Chromium's `ChildThreadImpl::EnsureConnected()` IPC handshake timeout from 15 s to 120 s so `jsruntime_service` does not self-terminate with `exit(0)` during concurrent 7–8 process cold startup on 8-core RV64 boards.
- **Memory requirement**: Feishu's 7–8 process tree (`browser`, `monitor`, `gpu-process`, `NetworkService`, `StorageService`, `backend`, `jsruntime_service`, `renderer`) settles at **~7.5–10.5 GiB RSS** (with adaptive worker JIT caches on 16 GiB hosts leaving >5 GiB available). Hosts should have at least 16 GiB RAM (32 GiB recommended for concurrent heavy apps).
- **Software compositor anti-starvation flags (default in `sw` mode)**: In CPU software-compositing mode (`--disable-gpu`), Feishu's 60 FPS loading spinner sprite sheet (`7500x300`) can saturate 4 software rasterizer threads and starve the renderer main thread during `passport` / Messenger bootstrap on lower-clocked RV64 cores (e.g., SpacemiT K1 1.6 GHz). Passing `--num-raster-threads=1 --disable-smooth-scrolling --disable-threaded-animation --animation-duration-scale=0` cuts compositor overhead and prevents infinite loading.
- **Slow-core first-load watchdog banner on K1**: On lower-clocked RV64 cores (e.g., SpacemiT K1 1.6 GHz), cold-booting the initial passport or Messenger JS bundle can display Feishu's non-fatal toast banner (`检测到页面出现异常 重新加载`) before initial bundle evaluation finishes. Wait for the sidebar and chat list to finish painting (or click **重新加载** once warm if needed).
- **User Data & Cache**: `$HOME/.config/LarkShell/` (profile, local storage, logs).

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

- Feishu spawns 7–8 processes across `browser`, `monitor`, `backend`, `jsruntime_service`, `NetworkService`, `StorageService`, and `renderer`, and keeps a system-tray icon alive when the main window is closed.
- **Always terminate completely with** `craft64-appctl quit feishu` (or right-click icon -> `Quit Feishu Completely`), then verify `feishu stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, 32 GiB RAM, X11 TigerVNC)**:
  - Main window (`1316×750`) mapped in **~31.9 s**, CDP passport target ready in **~54.7 s**, full QR login screen (`Log In With QR Code` + language switcher) rendered cleanly across **7–8 processes** (**~7.67–8.00 GiB steady RSS**), **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`)**:
  - Pre-login: Main window (`1052×628`) + tray icon mapped in **~84.5 s**, CDP passport target ready in **~155.5 s**, **0 crashes** and **0 `SIGILL`**.
  - Post-login (saved auto-login session with `--remote-debugging-port=9222 --ipc-connection-timeout=120`): Full 13-item navigation sidebar rendered in **~4m11s**, full 3-column workspace with live conversation list, avatars, and message previews rendered cleanly across **8 healthy processes** (`browser`, `gpu-process`, `NetworkService`, `StorageService`, `backend`, `jsruntime_service`, `2× renderer`) with **>5.3 GiB host RAM still available**, **0 crashes**, and **0 watchdog kills**.
- Key `craft64` fixes unlocked during bring-up:
  - Scalar 64-bit AdvSIMD `CMEQ_D` (`0x7ee08c00`) and sibling scalar-D compare helpers in `src/aarch64/neon.c`.
  - `libgomp1` (`arm64`) in `desktop-rootfs` for `liblark.so` -> `lib_lightgbm.so`.
  - Fixing `subload_mask` in `src/ir/fold.c` (`size * 8` instead of unset `bits`) which resolved `jsruntime_service` high-VA crashes.
  - Reading `/proc/meminfo` `MemAvailable:` in `src/host/portable/host.c` (`probe_memory_available()`) instead of `sysinfo()` `freeram + bufferram`, preventing warm Linux page cache from triggering `< 2 GiB` worker JIT cache throttling and 256 KiB arena thrashing in `backend` and `jsruntime_service`.
