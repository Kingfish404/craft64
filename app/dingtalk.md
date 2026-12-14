# DingTalk / 钉钉 (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating DingTalk Linux ARM64 (`com.alibabainc.dingtalk` `9.0.0.261105002`, Qt5 + embedded `dtwebview` / Chromium) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **DingTalk for Linux (ARM64 / `arm64`)** Debian package from the official release endpoint:
   ```sh
   mkdir -p "$HOME/Downloads"
   curl -fL -o "$HOME/Downloads/com.alibabainc.dingtalk_9.0.0.261105002_arm64.deb" \
     "https://dtapp-pub.dingtalk.com/dingtalk-desktop/xc_dingtalk_update/linux_deb/Release/com.alibabainc.dingtalk_9.0.0.261105002_arm64.deb"
   ```
   - Verified package SHA-512: `538eb9bb10d812ec238a8bf98d5e1da42a3323e6d41d0c868b523f97ec5af157ca673de8b9209dee2ab40524b86daef547d5dc1efe84c67ed1c15493a2051b83` (~370 MiB).
2. Extract without `root` into `$HOME/Applications/dingtalk/app/`:
   ```sh
   mkdir -p "$HOME/Applications/dingtalk/app"
   dpkg-deb -x "$HOME/Downloads/com.alibabainc.dingtalk_9.0.0.261105002_arm64.deb" \
     "$HOME/Applications/dingtalk/app"
   ```
3. Release directory layout:
   - `$REL="$HOME/Applications/dingtalk/app/opt/apps/com.alibabainc.dingtalk/files/9.0.0-Release.261105002"`
   - Main executable: `$REL/com.alibabainc.dingtalk` (ARM64 PIE).
   - Embedded web engine: `$REL/plugins/dtwebview/`.
   - Application icon: `$REL/Resources/image/common/about/logo.png` (`256x256` RGBA PNG).

## 2. Dependencies, Rootfs & Bundled Syslib Cleanup (Mandatory)

1. **Shared sysroot**: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 `noble` ARM64; see [README.md](README.md)).
2. **Required extra package - `libcrypt1` (`arm64`)**: `dingtalk_dll.so` links against `libcrypt.so.1`. Install Ubuntu 24.04 `arm64` `libcrypt1` into `desktop-rootfs` without `root` and record it in `packages.tsv`:
   ```sh
   curl -fL -o /tmp/libcrypt1_arm64.deb \
     "http://ports.ubuntu.com/ubuntu-ports/pool/main/libx/libxcrypt/libcrypt1_4.4.36-4build1_arm64.deb"
   dpkg-deb -x /tmp/libcrypt1_arm64.deb "$HOME/Applications/desktop-rootfs"
   rm -f /tmp/libcrypt1_arm64.deb
   ```
3. **Quarantine conflicting bundled ancient syslibs & symlink `./libz.so.1`**:
   DingTalk bundles outdated system libraries (`libm-2.31.so`, `libstdc++.so.6`, `libz.so*`, `libcurl.so.4`, `libGL*`, `libgbm*`, `libharfbuzz*`, `libidn2*`, `libunistring*`) that conflict with Ubuntu 24.04 `desktop-rootfs`'s glibc 2.39 (`libm.so.6: version 'GLIBC_2.38' not found`) and Mesa 25.2.8. At the same time, `com.alibabainc.dingtalk` records a literal `./libz.so.1` entry in `DT_NEEDED`, so the release directory must provide a `./libz.so.1` symlink pointing to `desktop-rootfs`.
   Run once after extraction:
   ```sh
   REL="$(find "$HOME/Applications/dingtalk/app/opt/apps/com.alibabainc.dingtalk/files" \
     -maxdepth 1 -mindepth 1 -type d -name '*-Release.*' | sort | tail -n 1)"
   mkdir -p "$REL/disabled-syslibs"
   for pat in \
     'libm.so*' 'libm-*.so' 'libstdc++.so*' 'libz.so*' 'libcurl.so*' \
     'libGL*.so*' 'libEGL*.so*' 'libgbm.so*' 'libharfbuzz*.so*' \
     'libidn2.so*' 'libunistring.so*'; do
     for f in "$REL"/$pat; do
       [ -e "$f" ] || [ -L "$f" ] && mv -f "$f" "$REL/disabled-syslibs/"
     done
   done
   ln -sfn "$HOME/Applications/desktop-rootfs/usr/lib/aarch64-linux-gnu/libz.so.1" "$REL/libz.so.1"
   ```

## 3. Launcher Script (`$HOME/Applications/dingtalk/run-dingtalk.sh`)

Symlink `$HOME/.local/bin/craft64-dingtalk` -> `$HOME/Applications/dingtalk/run-dingtalk.sh`. Changing working directory (`cd "$rel_dir"`) is **mandatory** so `./libz.so.1` and relative Qt/resource lookups succeed:

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
export CRAFT64_APP="dingtalk"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
files_dir="$dir/app/opt/apps/com.alibabainc.dingtalk/files"
rel_dir="$(find "$files_dir" -maxdepth 1 -mindepth 1 -type d -name '*-Release.*' | sort | tail -n 1)"
if [ -z "$rel_dir" ] || [ ! -x "$rel_dir/com.alibabainc.dingtalk" ]; then
  echo "craft64-dingtalk: could not find DingTalk release directory under $files_dir" >&2
  exit 1
fi

export DISPLAY="${DISPLAY:-:0}"
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
  export XAUTHORITY="$HOME/.Xauthority"
fi
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"
export QT_ENABLE_REGEXP_JIT="${QT_ENABLE_REGEXP_JIT:-0}"
export QT_PLUGIN_PATH="$rel_dir:$rel_dir/plugins"
export LD_LIBRARY_PATH="$rel_dir:$rel_dir/plugins/dtwebview${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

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

case "$gpu_mode" in
  thunk)
    export CRAFT64_GRAPHICS_THUNKS=1
    export QT_XCB_GL_INTEGRATION="${QT_XCB_GL_INTEGRATION:-xcb_egl}"
    export QT_OPENGL="${QT_OPENGL:-es2}"
    export LIBGL_ALWAYS_SOFTWARE=0
    unset GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    ;;
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE=1
    export MESA_LOADER_DRIVER_OVERRIDE=swrast
    export GALLIUM_DRIVER=llvmpipe
    ;;
esac

cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi
cd "$rel_dir"
exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$rel_dir/com.alibabainc.dingtalk" --no-sandbox --disable-gpu --disable-gpu-compositing "$@"
```

Make executable and symlink:

```sh
chmod +x "$HOME/Applications/dingtalk/run-dingtalk.sh"
mkdir -p "$HOME/.local/bin"
ln -sfn "$HOME/Applications/dingtalk/run-dingtalk.sh" "$HOME/.local/bin/craft64-dingtalk"
```

## 4. Runtime Notes & Configuration

- **Zero-daemon Hardware GPU Acceleration for Qt5 (`CRAFT64_GPU_MODE=thunk`, launcher default)**: When `/dev/dri/renderD128` is accessible, `run-dingtalk.sh` enables Route 1 host EGL/GLES 3.2 thunks (`QT_XCB_GL_INTEGRATION=xcb_egl`, `QT_OPENGL=es2`, with `craft64`'s automatic `EGL_OPENGL_BIT -> EGL_OPENGL_ES2_BIT` config/API fallback and depth-32 Pbuffer + `XShmPutImage` presentation), while keeping `--disable-gpu --disable-gpu-compositing` on the command line for DingTalk's embedded `dtwebview` (CEF 109), which otherwise falls back to an unstable `in-process-gpu` mode on Linux.
- **`QT_ENABLE_REGEXP_JIT=0`**: Prevents Qt5's legacy PCRE/YARR JIT from emitting incompatible self-modifying code paths.
- **Lightweight footprint**: Unlike full Electron apps, DingTalk's Qt5 + `dtwebview` architecture uses only **4 processes** and **~1.7-1.9 GiB steady RSS** with ~0.1% idle CPU, making it well suited even for entry-level RV64 boards such as SpacemiT K1.
- **User Data & Cache**: `$HOME/.local/share/DingTalk/` and `$HOME/.config/DingTalk/`.

## 5. Desktop Registration

1. Install themed icon:
   ```sh
   REL="$(find "$HOME/Applications/dingtalk/app/opt/apps/com.alibabainc.dingtalk/files" \
     -maxdepth 1 -mindepth 1 -type d -name '*-Release.*' | sort | tail -n 1)"
   mkdir -p "$HOME/Applications/icons" \
     "$HOME/.local/share/icons/hicolor/128x128/apps" \
     "$HOME/.local/share/icons/hicolor/256x256/apps"
   cp -f "$REL/Resources/image/common/about/logo.png" "$HOME/Applications/icons/craft64-dingtalk.png"
   cp -f "$REL/Resources/image/common/about/logo.png" "$HOME/.local/share/icons/hicolor/128x128/apps/craft64-dingtalk.png"
   cp -f "$REL/Resources/image/common/about/logo.png" "$HOME/.local/share/icons/hicolor/256x256/apps/craft64-dingtalk.png"
   ```
2. Install `$HOME/.local/share/applications/craft64-dingtalk.desktop` (and copy to `$HOME/Desktop/DingTalk.desktop`, mode `0755`, replacing `/home/<user>` with `$HOME`):
   ```ini
   [Desktop Entry]
   Type=Application
   Version=1.5
   Name=DingTalk
   Name[zh_CN]=钉钉
   Comment=DingTalk Desktop (ARM64 via Craft64)
   Exec=/home/<user>/.local/bin/craft64-dingtalk %U
   Icon=/home/<user>/.local/share/icons/hicolor/256x256/apps/craft64-dingtalk.png
   Terminal=false
   Categories=Network;InstantMessaging;Office;
   StartupWMClass=com.alibabainc.dingtalk
   Actions=Restart;Quit;

   [Desktop Action Restart]
   Name=Restart DingTalk
   Name[zh_CN]=重启 钉钉
   Exec=/home/<user>/.local/bin/craft64-appctl restart dingtalk

   [Desktop Action Quit]
   Name=Quit DingTalk Completely
   Name[zh_CN]=彻底退出 钉钉
   Exec=/home/<user>/.local/bin/craft64-appctl quit dingtalk
   ```
3. Mark the desktop shortcut as trusted (prevents `pcmanfm-qt` exclamation-mark `!` badge) and refresh desktop caches:
   ```sh
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/DingTalk.desktop" metadata::trust true
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/DingTalk.desktop" metadata::trusted true
   touch "$HOME/Desktop/DingTalk.desktop"
   gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor"
   update-desktop-database "$HOME/.local/share/applications"
   ```

## 6. Clean Termination & Known Pitfalls

- Closing the login or chat window minimizes DingTalk to the system tray while keeping `dtwebview` helpers running.
- **Always terminate completely with** `craft64-appctl quit dingtalk` (or right-click icon -> `Quit DingTalk Completely`), then verify `dingtalk stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, 32 GiB RAM, X11 TigerVNC)**:
  - Main `480x638` login window with live scannable QR code (`扫码登录` / `账号登录` tabs, `自动登录` checkbox) rendered in **~31-43 s**, **4 processes**, **~1.70-1.90 GiB steady RSS**, ~0.1% idle CPU, **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`)**:
  - Main `480x638` login window with live scannable QR code rendered in **~87 s**, **4 processes**, **~1.70-2.20 GiB steady RSS**, **0 crashes**, **0 `SIGILL`**, and deterministic `libaliumidsdk.so` device `umid_token` across restarts.
- Key `craft64` fixes unlocked during bring-up:
  - Scalar 64-bit AdvSIMD `VNEG_D` (`0x7ee0b800`) and `VABS_D` (`0x5ee0b800`) helpers in `src/isa/aarch64/exec/neon_lanes.c`.
  - `libcrypt1` (`arm64`) in `desktop-rootfs` and quarantining DingTalk's bundled `libm-2.31.so`/`libstdc++`/`libz` with `./libz.so.1` symlinked to `desktop-rootfs`.
  - Write-only Direct-VA permission handling (`c64_direct_perm_bits()` in `src/core/vm/fast_va.h`, `src/core/vm/mapping.c`, `src/core/vm/direct_va.c`, `src/bridge/thunk/thunk.c`, `src/bridge/thunk/host_thunk.c`) fixing a post-login host `SIGSEGV` when `Sync_v2` maps `feynman_topic` as `MAP_SHARED | PROT_WRITE`.
  - Network interface enumeration ioctls (`SIOCGIFCONF` and peer address/metric/txqlen ioctls in `src/os/linux/desktop/vfs.c`) so `libaliumidsdk.so` computes a deterministic `umid_token` from the host NIC MAC instead of triggering server `/push/kickout` session invalidation on restart.
