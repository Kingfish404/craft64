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
   - Application icon: `resources/icon.png` (`512×512` PNG).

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
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
  export XAUTHORITY="$HOME/.Xauthority"
fi
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export GSETTINGS_SCHEMA_DIR="$rootfs/usr/share/glib-2.0/schemas"
export LD_LIBRARY_PATH="$app_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export ELECTRON_DISABLE_SANDBOX=1

if [ -n "${CRAFT64_GPU_MODE:-}" ]; then
  gpu_mode="$CRAFT64_GPU_MODE"
elif [ -S /tmp/.virgl_test ]; then
  gpu_mode="virgl"
else
  gpu_mode="sw"
fi

extra_flags=(--no-sandbox --no-zygote --disable-dev-shm-usage --gtk-version=3 --password-store=basic)
case "$gpu_mode" in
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
- **Cross-process shared-memory JIT cache (default on)**: Omitting `--artifact-cache off` activates `craft64`'s `/dev/shm/craft64-<uid>/memo-*.shm` cache without touching disk/eMMC, sharing compiled blocks across Obsidian's 4–5 Electron processes and cutting warm startup times significantly (~2.15× faster on SpacemiT K3).
- **Automatic GPU selection**: The launcher automatically selects `virgl` when `/tmp/.virgl_test` (`craft64-virgl-server`) is available and falls back to software rendering (`sw`, `--disable-gpu --disable-gpu-compositing`) on boards without a running `virgl` daemon. Override explicitly with `CRAFT64_GPU_MODE=sw` or `CRAFT64_GPU_MODE=virgl`.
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

- Obsidian runs 4–5 Electron processes (`browser`, `gpu-process`, `NetworkService`, `StorageService`, `renderer`).
- **Always terminate completely with** `craft64-appctl quit obsidian` (or right-click icon -> `Quit Obsidian Completely`), then verify `obsidian stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- **SpacemiT K3 (16-core X100/A100, 32 GiB RAM, X11 TigerVNC, `virgl` GPU mode)**:
  - Without shared cache (`--artifact-cache off`): window mapped in **~45.0 s**, full Markdown workspace ready in **~66.1–73.1 s**.
  - With shared-memory JIT cache (default): **cold start** window mapped in **41.7 s**, workspace ready in **43.3 s**; **warm start** window mapped in **32.4 s**, workspace ready in **34.0 s** (**4 processes**, **~3.13 GiB total PSS** including ~602 MiB shared JIT cache, **~1.95 GiB steady workspace PSS**), **0 crashes** and **0 `SIGILL`**.
- **SpacemiT K1 (8-core X60 1.6 GHz, 16 GiB RAM, LXQt Wayland `labwc` + `Xwayland :0` + `wayvnc`, `sw` mode)**:
  - Without shared cache (`--artifact-cache off`): window mapped in **~118.7 s**, workspace ready in **~127.0 s**.
  - With shared-memory JIT cache (default): **cold start** window mapped in **113.4 s**, workspace ready in **120.0 s**; **warm start** window mapped in **91.4 s**, workspace ready in **97.7 s** (**5 processes**, **~3.23 GiB total PSS** including ~596 MiB shared JIT cache, **~1.87 GiB steady workspace PSS**), full Chinese/English Markdown editing and vault picker verified, **0 crashes** and **0 `SIGILL`**.
- Key `craft64` fixes unlocked during bring-up:
  - Base ARMv8.0 AdvSIMD vector `FCVTAS` / `FCVTAU` (`C64_H_VFCVTA` in `src/aarch64/helper_forms.def`, `src/aarch64/fp.c`, `src/aarch64/neon.c`) with native RVV 1.0 lowering via `fsrmi rmm` + `vfcvt.x.f.v` / `vfcvt.xu.f.v` (`src/jit/rv64/rvv.c`), fixing an immediate `SIGILL` (`0x6e21c800`) in Electron 43 / Chromium 150 Skia rendering.
  - Sibling base ARMv8.0 AdvSIMD saturating helpers `SUQADD` / `USQADD` (`C64_H_SUQADD`) and `SQABS` / `SQNEG` (`C64_H_SQABS_NEG`) verified against the QEMU AArch64 oracle (`350/350` helper coverage).
