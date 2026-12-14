# Obsidian (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Obsidian Linux ARM64 (`1.15.1`, Electron `43.8.9` / Chromium `150.0.7871.250`) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **Obsidian for Linux (ARM64 / `arm64`)** tarball from the official GitHub releases page (`https://obsidian.md/download`):
   ```sh
   mkdir -p "$HOME/Downloads"
   curl -fL -o "$HOME/Downloads/obsidian-1.15.1-arm64.tar.gz" \
     "https://github.com/obsidianmd/obsidian-releases/releases/download/v1.15.1/obsidian-1.15.1-arm64.tar.gz"
   ```
   - Verified archive SHA-256: `acc219e57e2630c4936e7655126572b62167ea02c2e66f8c25c948ad072b4e70` (~126 MiB).
2. Extract without `root` into `$HOME/Applications/obsidian/` and create a stable `current` symlink:
   ```sh
   mkdir -p "$HOME/Applications/obsidian"
   tar -xzf "$HOME/Downloads/obsidian-1.15.1-arm64.tar.gz" -C "$HOME/Applications/obsidian"
   ln -sfn "$HOME/Applications/obsidian/obsidian-1.15.1-arm64" "$HOME/Applications/obsidian/current"
   ```
3. Key extracted paths under `$HOME/Applications/obsidian/current/`:
   - Main Electron binary: `obsidian` (ARM64 PIE).
   - App bundles: `resources/app.asar`, `resources/obsidian.asar`.
   - Application icon: `resources/icon.png` (`512x512` PNG).

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 `noble` ARM64; see [README.md](README.md)). No additional ARM64 `.deb` packages are required beyond the base desktop rootfs.
- Ensure compiled GTK3 GSettings schemas exist in `desktop-rootfs`:
  ```sh
  glib-compile-schemas "$HOME/Applications/desktop-rootfs/usr/share/glib-2.0/schemas"
  ```

## 3. Launcher Script (`$HOME/Applications/obsidian/run-obsidian.sh`)

Symlink `$HOME/.local/bin/craft64-obsidian` -> `$HOME/Applications/obsidian/run-obsidian.sh`. Leave `--artifact-cache` unset by default so `craft64` enables its zero-disk-I/O cross-process shared-memory JIT cache (`/dev/shm/craft64-<uid>/memo-*.shm`):

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
export CRAFT64_APP="obsidian"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
app_dir="$dir/current"

export DISPLAY="${DISPLAY:-:0}"
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export LD_LIBRARY_PATH="$app_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export ELECTRON_DISABLE_SANDBOX=1

if [ -n "${CRAFT64_GPU_MODE:-}" ]; then
  gpu_mode="$CRAFT64_GPU_MODE"
elif [ -r /dev/dri/renderD128 ] && [ -w /dev/dri/renderD128 ]; then
  gpu_mode="thunk"
else
  gpu_mode="sw"
fi

extra_flags=(--no-sandbox --no-zygote --disable-dev-shm-usage --gtk-version=3 --password-store=basic)
case "$gpu_mode" in
  thunk)
    unset LIBGL_ALWAYS_SOFTWARE GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    if [ "${OBSIDIAN_GPU:-1}" = "0" ]; then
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
    if [ "${OBSIDIAN_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
    export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-swrast}"
    export GALLIUM_DRIVER="${GALLIUM_DRIVER:-llvmpipe}"
    if [ "${OBSIDIAN_GPU:-0}" != "1" ]; then
      extra_flags+=(--disable-gpu --disable-gpu-compositing)
    fi
    ;;
esac

if [ -n "${OBSIDIAN_DEBUG_PORT:-}" ]; then
  extra_flags+=(--remote-debugging-port="$OBSIDIAN_DEBUG_PORT")
fi

cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi

exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$app_dir/obsidian" "${extra_flags[@]}" "$@"
```

Make executable and symlink:

```sh
chmod +x "$HOME/Applications/obsidian/run-obsidian.sh"
mkdir -p "$HOME/.local/bin"
ln -sfn "$HOME/Applications/obsidian/run-obsidian.sh" "$HOME/.local/bin/craft64-obsidian"
```

## 4. Runtime Notes & Configuration

- **`--password-store=basic` (mandatory on lightweight desktops)**: Prevents Electron `safeStorage` from opening a blocking modal `gnome-keyring` unlock dialog on LXQt/Openbox/Wayland sessions without an unlocked login keyring.
- **Cross-process shared-memory JIT cache (default on)**: Omitting `--artifact-cache off` activates `craft64`'s `/dev/shm/craft64-<uid>/memo-*.shm` cache without touching disk/eMMC, sharing compiled blocks across Obsidian's 4-5 Electron processes and cutting warm startup times significantly (~2.15x faster on SpacemiT K3).
- **Automatic GPU selection (zero host daemons, zero EGL env vars)**: Because Electron 43 / Chromium 150 requires OpenGL ES 3.0+ (`GLES3 is unsupported and ES version fallback is disabled`, which `virglrenderer --use-gles` cannot satisfy), the launcher automatically selects **Route 1 direct PowerVR thunk (`thunk`)** with `--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist` whenever `/dev/dri/renderD128` is accessible, and falls back to software rendering (`sw`, `--disable-gpu --disable-gpu-compositing`) otherwise. `craft64` handles `GSETTINGS_SCHEMA_DIR`, `XAUTHORITY`, automatic K3/K1 PowerVR EGL selection, 32-bit X11 visual matching, and `XShmPutImage` + `GL_BGRA` hardware Pbuffer presentation internally. Override explicitly with `CRAFT64_GPU_MODE=sw`, `CRAFT64_GPU_MODE=thunk`, or `CRAFT64_GPU_MODE=virgl`.
- **User Data & Vaults**: App config is stored under `$HOME/.config/obsidian/`; Markdown vaults can live anywhere under `$HOME` (for example `$HOME/Documents/`).

## 5. Desktop Registration

1. Install themed icons from `resources/icon.png`:
   ```sh
   mkdir -p "$HOME/Applications/icons" \
     "$HOME/.local/share/icons/hicolor/128x128/apps" \
     "$HOME/.local/share/icons/hicolor/256x256/apps" \
     "$HOME/.local/share/icons/hicolor/512x512/apps"
   cp -f "$HOME/Applications/obsidian/current/resources/icon.png" \
     "$HOME/Applications/icons/craft64-obsidian.png"
   for sz in 128x128 256x256 512x512; do
     cp -f "$HOME/Applications/obsidian/current/resources/icon.png" \
       "$HOME/.local/share/icons/hicolor/$sz/apps/craft64-obsidian.png"
   done
   ```
2. Install `$HOME/.local/share/applications/craft64-obsidian.desktop` (and copy to `$HOME/Desktop/Obsidian.desktop`, mode `0755`, replacing `/home/<user>` with `$HOME`):
   ```ini
   [Desktop Entry]
   Type=Application
   Version=1.5
   Name=Obsidian
   Comment=Obsidian Knowledge Base (ARM64 via Craft64)
   Exec=/home/<user>/.local/bin/craft64-obsidian %U
   Icon=/home/<user>/.local/share/icons/hicolor/512x512/apps/craft64-obsidian.png
   Terminal=false
   Categories=Office;Utility;TextEditor;
   MimeType=x-scheme-handler/obsidian;
   StartupWMClass=obsidian
   Actions=Restart;Quit;

   [Desktop Action Restart]
   Name=Restart Obsidian
   Name[zh_CN]=重启 Obsidian
   Exec=/home/<user>/.local/bin/craft64-appctl restart obsidian

   [Desktop Action Quit]
   Name=Quit Obsidian Completely
   Name[zh_CN]=彻底退出 Obsidian
   Exec=/home/<user>/.local/bin/craft64-appctl quit obsidian
   ```
3. Mark the desktop shortcut as trusted (prevents `pcmanfm-qt` exclamation-mark `!` badge) and refresh desktop caches:
   ```sh
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/Obsidian.desktop" metadata::trust true
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/Obsidian.desktop" metadata::trusted true
   touch "$HOME/Desktop/Obsidian.desktop"
   gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor"
   update-desktop-database "$HOME/.local/share/applications"
   ```

## 6. Clean Termination & Known Pitfalls

- Obsidian runs 4-5 Electron processes (`browser`, `gpu-process`, `NetworkService`, `StorageService`, `renderer`).
- **Always terminate completely with** `craft64-appctl quit obsidian` (or right-click icon -> `Quit Obsidian Completely`), then verify `obsidian stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, Route 1 zero-daemon `thunk`, PowerVR B-Series BXM-4-64)**:
  - True hardware GPU compositing (`gpu_compositing: enabled`, `rasterization: enabled`, `2d_canvas: enabled`, `webgl: enabled`, `webgpu: enabled`) via ANGLE OpenGL ES 3.2 + `XShmPutImage` + `GL_BGRA` with zero host daemons and zero EGL env vars: **60 WebGL2 frames (`800x600`) + `gl.finish()` in `2.6-3.4 ms`**, steady-state GPU process CPU **~53%** (vs **161%** software compositing), sustained `15.2 FPS` composited transform animation, pixel-perfect UI, toolbar SVG icons, and Chinese fonts, **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`, Route 1 `thunk` PowerVR B-Series BXE-2-32)**:
  - Live CDP verification: page ready in **78 s** (vs **91-113 s** in `sw` mode), **4 processes / 3.46 GiB RSS** (**-42.2% RSS** vs `5.99 GiB` in `sw` mode), WebGL 2.0 reporting **`ANGLE (Imagination Technologies, PowerVR B-Series BXE-2-32, OpenGL ES 3.2)`**, executing **60 WebGL2 frames (`800x600 x 200 tris`) + `gl.finish()` in `17.0 ms`** (exact shader pixel `(51,204,128,255)`), **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K3 / K1 baseline (`sw` fallback)**:
  - K3 without shared cache (`--artifact-cache off`): window mapped in **~45.0 s**, workspace ready in **~66.1-73.1 s**; with shared cache: cold **41.7 s** / warm **32.4 s** (**~1.95 GiB steady workspace PSS**).
  - K1 without shared cache: **~118.7 s**; with shared cache: cold **113.4 s** / warm **91.4 s** (**~1.87 GiB steady workspace PSS**).
- Key `craft64` fixes unlocked during bring-up:
  - Base ARMv8.0 AdvSIMD vector `FCVTAS` / `FCVTAU` (`C64_H_VFCVTA` in `src/isa/aarch64/decode/helper_forms.def`, `src/isa/aarch64/exec/fp.c`, `src/isa/aarch64/exec/neon_lanes.c`) with native RVV 1.0 lowering via `fsrmi rmm` + `vfcvt.x.f.v` / `vfcvt.xu.f.v` (`src/compile/backend/rv64/rvv/alu.c`), fixing an immediate `SIGILL` (`0x6e21c800`) in Electron 43 / Chromium 150 Skia rendering.
  - Sibling base ARMv8.0 AdvSIMD saturating helpers `SUQADD` / `USQADD` (`C64_H_SUQADD`) and `SQABS` / `SQNEG` (`C64_H_SQABS_NEG`) verified against the QEMU AArch64 oracle (`350/350` helper coverage).
