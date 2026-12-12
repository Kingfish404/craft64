# Linux QQ (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Linux QQ ARM64 (`linuxqq` `3.2.36-55123`, Electron `40.0.0` / Chromium `144.0.7559.60` with `major.node` + `wrapper.node` native NT core) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **Linux QQ (ARM64 / `arm64`)** Debian package from the official Linux QQ release channel (`https://im.qq.com/linuxqq/download.html`):
   ```sh
   mkdir -p "$HOME/Downloads"
   curl -fL -o "$HOME/Downloads/linuxqq_3.2.36-55123_arm64.deb" \
     "https://qqdl.gtimg.cn/qqfile/QQNT/9.9.38/beta/c5991759/linuxqq_3.2.36-55123_arm64.deb"
   ```
   - Verified package SHA-256: `9cb27974987d012d4997f7f86c5dabae0e8393f309c3171913a4eb815f771b25` (~200 MiB).
2. Extract without `root` into `$HOME/Applications/qq/`:
   ```sh
   mkdir -p "$HOME/Applications/qq"
   dpkg-deb -x "$HOME/Downloads/linuxqq_3.2.36-55123_arm64.deb" "$HOME/Applications/qq"
   ```
3. Key extracted paths under `$HOME/Applications/qq/`:
   - Main Electron binary: `opt/QQ/qq` (ARM64 PIE).
   - Native NT core libraries: `opt/QQ/resources/app/major.node` (~114 MiB), `opt/QQ/resources/app/wrapper.node` (~148 MiB), `opt/QQ/resources/app/ipc.node`, `opt/QQ/resources/app/libparent-ipc-core-arm64.so`, `opt/QQ/resources/app/liblinux_compat.so`.
   - Application icon: `usr/share/icons/hicolor/512x512/apps/qq.png` (`512×512` PNG).

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 `noble` ARM64; see [README.md](README.md)). No extra ARM64 `.deb` packages are required beyond the base desktop rootfs.
- Ensure compiled GTK3 GSettings schemas exist in `desktop-rootfs`:
  ```sh
  glib-compile-schemas "$HOME/Applications/desktop-rootfs/usr/share/glib-2.0/schemas"
  ```

## 3. Launcher Script (`$HOME/Applications/qq/run-qq.sh`)

Symlink `$HOME/.local/bin/craft64-qq` -> `$HOME/Applications/qq/run-qq.sh`. Note carefully that `--no-zygote` MUST **NOT** be passed to Linux QQ (see Section 4):

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
export CRAFT64_APP="qq"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
app_dir="$dir/opt/QQ"

export DISPLAY="${DISPLAY:-:0}"
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export LD_LIBRARY_PATH="$app_dir:$app_dir/resources/app${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export ELECTRON_DISABLE_SANDBOX=1

if [ -n "${CRAFT64_GPU_MODE:-}" ]; then
  gpu_mode="$CRAFT64_GPU_MODE"
elif [ -r /dev/dri/renderD128 ] && [ -w /dev/dri/renderD128 ]; then
  gpu_mode="thunk"
else
  gpu_mode="sw"
fi
extra_flags=(
  --no-sandbox
  --disable-gpu-sandbox
  --disable-seccomp-filter-sandbox
  --disable-dev-shm-usage
  --gtk-version=3
  --password-store=basic
)
case "$gpu_mode" in
  thunk)
    unset LIBGL_ALWAYS_SOFTWARE GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    if [ "${QQ_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    else
      extra_flags+=(--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist)
    fi
    ;;
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    if [ "${QQ_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
    export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-swrast}"
    export GALLIUM_DRIVER="${GALLIUM_DRIVER:-llvmpipe}"
    if [ "${QQ_GPU:-0}" != "1" ]; then
      extra_flags+=(--disable-gpu --disable-gpu-compositing)
    fi
    ;;
esac

if [ -n "${QQ_DEBUG_PORT:-}" ]; then
  extra_flags+=(--remote-debugging-port="$QQ_DEBUG_PORT")
fi

cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi

exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$app_dir/qq" "${extra_flags[@]}" "$@"
```

Make executable and symlink:

```sh
chmod +x "$HOME/Applications/qq/run-qq.sh"
mkdir -p "$HOME/.local/bin"
ln -sfn "$HOME/Applications/qq/run-qq.sh" "$HOME/.local/bin/craft64-qq"
```

## 4. Runtime Notes & Configuration

- **CRITICAL — Do NOT pass `--no-zygote`**: Linux QQ patches Electron's `ElectronMainDelegate` so that `resources/app/major.node` (which registers V8's `process._linkedBinding("major")`) is **only preloaded inside `--type=zygote` processes** (`[preload] succeeded. .../major.node`). Passing `--no-zygote` skips `major.node` preloading in renderer processes, causing `preload_login.js` (`window.electron.load('r_login')`) to throw a `TypeError` and leaving the `320×460` login window permanently blank (`#f2f2f2`).
- **CRITICAL — Pass `--disable-gpu-sandbox --disable-seccomp-filter-sandbox`**: With Chromium's zygote enabled alongside `--no-sandbox`, Chromium's `gpu-process` still attempts to initialize the Linux seccomp/GPU sandbox and trips `sandbox_linux.cc`'s single-thread `CHECK` (`SIGTRAP` / `brk #0`) unless both sandbox-disable flags are set.
- **`--password-store=basic`**: Prevents Electron `safeStorage` from blocking on an unlocked `gnome-keyring` dialog on lightweight LXQt/Openbox/Wayland desktop sessions.
- **`LD_LIBRARY_PATH`**: Must include both `$app_dir` (`opt/QQ`) and `$app_dir/resources/app` so `major.node`, `wrapper.node`, and `libparent-ipc-core-arm64.so` resolve cleanly.
- **Memory & cache notes**: QQ spawns 6–7 processes (`browser`, `2× zygote`, `gpu-process`, `NetworkService`, `StorageService`, `renderer`) and loads ~262 MiB of native `.node` libraries (`major.node` + `wrapper.node`). Total PSS settles around **4.6–5.1 GiB**; hosts should have at least 16 GiB RAM (32 GiB recommended for concurrent heavy apps). Leaving `--artifact-cache` unset enables `craft64`'s zero-disk-I/O `/dev/shm` shared JIT cache across QQ's child processes. On 16 GiB hosts where QQ's combined code footprint approaches the 1 GiB shared-memory cap, you can optionally pass `CRAFT64_ARTIFACT_CACHE=off` if you prefer lower shared-memory usage (~3.5 GiB PSS).
- **User Data & Cache**: `$HOME/.config/QQ/`.

## 5. Desktop Registration

1. Install themed icons from `usr/share/icons/hicolor/512x512/apps/qq.png`:
   ```sh
   mkdir -p "$HOME/Applications/icons" \
     "$HOME/.local/share/icons/hicolor/128x128/apps" \
     "$HOME/.local/share/icons/hicolor/256x256/apps" \
     "$HOME/.local/share/icons/hicolor/512x512/apps"
   cp -f "$HOME/Applications/qq/usr/share/icons/hicolor/512x512/apps/qq.png" \
     "$HOME/Applications/icons/craft64-qq.png"
   for sz in 128x128 256x256 512x512; do
     cp -f "$HOME/Applications/qq/usr/share/icons/hicolor/512x512/apps/qq.png" \
       "$HOME/.local/share/icons/hicolor/$sz/apps/craft64-qq.png"
   done
   ```
2. Install `$HOME/.local/share/applications/craft64-qq.desktop` (and copy to `$HOME/Desktop/QQ.desktop`, mode `0755`, replacing `/home/<user>` with `$HOME`):
   ```ini
   [Desktop Entry]
   Type=Application
   Version=1.5
   Name=QQ
   Name[zh_CN]=QQ
   Comment=Linux QQ Desktop (ARM64 via Craft64)
   Exec=/home/<user>/.local/bin/craft64-qq %U
   Icon=/home/<user>/.local/share/icons/hicolor/512x512/apps/craft64-qq.png
   Terminal=false
   Categories=Network;InstantMessaging;
   StartupWMClass=QQ
   Actions=Restart;Quit;

   [Desktop Action Restart]
   Name=Restart QQ
   Name[zh_CN]=重启 QQ
   Exec=/home/<user>/.local/bin/craft64-appctl restart qq

   [Desktop Action Quit]
   Name=Quit QQ Completely
   Name[zh_CN]=彻底退出 QQ
   Exec=/home/<user>/.local/bin/craft64-appctl quit qq
   ```
3. Mark the desktop shortcut as trusted (prevents `pcmanfm-qt` exclamation-mark `!` badge) and refresh desktop caches:
   ```sh
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/QQ.desktop" metadata::trust true
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/QQ.desktop" metadata::trusted true
   touch "$HOME/Desktop/QQ.desktop"
   gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor"
   update-desktop-database "$HOME/.local/share/applications"
   ```

## 6. Clean Termination & Known Pitfalls

- Closing the login or chat window keeps QQ's system-tray icon and `zygote`/helper processes running in the background.
- **Always terminate completely with** `craft64-appctl quit qq` (or right-click icon -> `Quit QQ Completely`), then verify `qq stopped` via `craft64-appctl status`.
- **Blank `#f2f2f2` login window**: Caused by passing `--no-zygote` (preventing `major.node` preload). Confirm `[preload] succeeded. .../major.node` appears twice in stderr when launching from a terminal.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, Route 1 zero-daemon `thunk`, native zero-copy X11 EGL on PowerVR B-Series BXM-4-64)**:
  - Runs with zero host daemons and zero EGL env vars (`--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist`); QQ's 24-bit login window uses native zero-copy X11 EGL (`depth=24`), rendering the full login UI (`QQ` logo, `手机QQ扫码登录`, live QR code, `自动登录`, `账密登录`, `注册账号`, tray icon) pixel-perfect with ~35% GPU process CPU, **0 crashes**, and **0 `SIGILL`**.
- **SpacemiT K3 (16-core X100/A100, 32 GiB RAM, X11 TigerVNC, `sw` fallback)**:
  - Main `320×460` login window mapped in **47.4–48.3 s**, full QQ login UI with live scannable QR code (`手机QQ扫码登录`), `自动登录` toggle, `账密登录` / `注册账号` links, and system-tray icon painted in **90.8–91.2 s** (vs. **95.3–98.4 s** with `--artifact-cache off`), **6–7 processes**, **~4.65–4.89 GiB total PSS**, ~0.5% idle CPU, **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`, `sw` mode)**:
  - Main `320×460` login window mapped in **126.9 s** (cold, shared cache) / **134.7 s** (`--artifact-cache off`), full QQ login UI (`QQ` logo, `手机QQ扫码登录`, `自动登录`, `账密登录`, `注册账号`, penguin tray icon) painted in **~276 s**, **7 processes**, **~3.45 GiB PSS** (`--artifact-cache off`) to **~5.07 GiB PSS** (with 908 MiB shared JIT cache), **0 crashes** and **0 `SIGILL`**.
- Key `craft64` / launch fixes unlocked during bring-up:
  - Removing `--no-zygote` and adding `--disable-gpu-sandbox --disable-seccomp-filter-sandbox --password-store=basic` so QQ's patched `ElectronMainDelegate` preloads `major.node` inside `--type=zygote` without tripping Chromium's `sandbox_linux.cc` `gpu-process` check.
  - Base ARMv8.0 AdvSIMD helpers (`VFCVTA` + RVV 1.0 lowering, `SUQADD`/`USQADD`, `SQABS`/`SQNEG`) ensuring zero `SIGILL` across Electron 40 / Chromium 144 rendering and native NT libraries.
