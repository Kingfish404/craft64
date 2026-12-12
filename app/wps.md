# WPS Office (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Kingsoft WPS Office Linux ARM64 (`wps-office` `12.1.2.x`) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **WPS Office for Linux (ARM64 / `arm64`)** Debian package from `https://linux.wps.cn/` and save it as `$HOME/Applications/wps/wps-office-arm64.deb`.
   - Verified package: `wps-office` version `12.1.2.29183.AK.preread.sw` (`Architecture: arm64`, `.deb` size ~753 MiB, extracted tree ~3.2 GiB).
2. Extract without `root` into `$HOME/Applications/wps/app/`:
   ```sh
   mkdir -p "$HOME/Applications/wps/app"
   dpkg-deb -x "$HOME/Applications/wps/wps-office-arm64.deb" "$HOME/Applications/wps/app"
   ```
3. Component executables under `$HOME/Applications/wps/app/opt/kingsoft/wps-office/office6/`:
   - `wpsoffice`: Unified WPS Office hub (default when launched without arguments).
   - `wps`: WPS Writer (word processor; default when passed a file argument or `WPS_APP=wps`).
   - `et`: WPS Spreadsheets.
   - `wpp`: WPS Presentation.
   - Background helpers spawned automatically: `wpscloudsvr`, `promecefpluginhost`.

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 ARM64; see [README.md](README.md)).
- Bundled runtime libraries in `$office_dir` and `$office_dir/addons/cef` MUST be prepended to `LD_LIBRARY_PATH` so WPS resolves its bundled Qt/CEF libraries ahead of system packages.
- **`QT_ENABLE_REGEXP_JIT=0` is critical**: Prevents Qt's legacy PCRE/YARR JIT from emitting incompatible self-modifying code paths.

## 3. Launcher Script (`$HOME/Applications/wps/run-wps.sh`)

Symlink `$HOME/.local/bin/craft64-wps` -> `$HOME/Applications/wps/run-wps.sh`. Auto-selects `virgl` (when `craft64-virgl-server` is running), `thunk` (zero-daemon Route 1 host EGL/GLES 3.2 thunk with `QT_XCB_GL_INTEGRATION=xcb_egl` whenever `/dev/dri/renderD128` is accessible), or `sw` (software `llvmpipe` fallback):

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
office_dir="$dir/app/opt/kingsoft/wps-office/office6"
if [ -n "${WPS_APP:-}" ]; then
  app="$WPS_APP"
elif [ "$#" -gt 0 ]; then
  app="wps"
else
  app="wpsoffice"
fi
export DISPLAY="${DISPLAY:-:0}"
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
  export XAUTHORITY="$HOME/.Xauthority"
fi
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"
export QT_ENABLE_REGEXP_JIT="${QT_ENABLE_REGEXP_JIT:-0}"
export LD_LIBRARY_PATH="$office_dir:$office_dir/addons/cef${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
gpu_mode="${CRAFT64_GPU_MODE:-}"
if [ -z "$gpu_mode" ]; then
  if [ -S "${CRAFT64_VIRGL_SOCKET:-/tmp/.virgl_test}" ]; then
    gpu_mode="virgl"
  elif [ -r /dev/dri/renderD128 ] && [ -w /dev/dri/renderD128 ]; then
    gpu_mode="thunk"
  else
    gpu_mode="sw"
  fi
fi
case "$gpu_mode" in
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    ;;
  thunk)
    export CRAFT64_GRAPHICS_THUNKS=1
    export QT_XCB_GL_INTEGRATION="${QT_XCB_GL_INTEGRATION:-xcb_egl}"
    export LIBGL_ALWAYS_SOFTWARE=0
    unset GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
    export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-swrast}"
    export GALLIUM_DRIVER="${GALLIUM_DRIVER:-llvmpipe}"
    ;;
esac
cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi
exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$office_dir/$app" "$@"
```

### Selecting a Specific Component

```sh
WPS_APP=wps craft64-wps          # WPS Writer
WPS_APP=et  craft64-wps          # WPS Spreadsheets
WPS_APP=wpp craft64-wps          # WPS Presentation
craft64-wps /path/to/doc.docx    # Opens directly in WPS Writer
```

## 4. First-Run EULA & Configuration

- WPS stores user settings and EULA acceptance in `$HOME/.config/Kingsoft/Office.conf`.
- On a brand-new `HOME`, WPS presents a `524×317` EULA dialog first (~9.0–10.5 s on K3). Once accepted (or with `common\AcceptedEULA=true` in `Office.conf`), `WPS_APP=wps craft64-wps` opens the full `1920×1050` Writer editor directly (~1.87 GiB steady RSS).
- Login is **not** required to create/edit local documents.

## 5. Desktop Registration

- Icon: `$HOME/Applications/icons/craft64-wps.png` (`128x128` RGBA) installed to `~/.local/share/icons/hicolor/128x128/apps/craft64-wps.png`.
- Desktop Entry: `~/.local/share/applications/craft64-wps.desktop` (mirrored to `~/Desktop/WPS-Office.desktop`, mode `0755`, marked trusted via `gio set -t string ~/Desktop/WPS-Office.desktop metadata::trust true` and `metadata::trusted true` + `touch` so `pcmanfm-qt` shows no `!` badge), with `StartupWMClass=wps`, Office document `MimeType=` associations (`.doc`, `.docx`, `.xls`, `.xlsx`, `.ppt`, `.pptx`, `.pdf`, `.txt`), and right-click actions:
  - `Writer`: `env WPS_APP=wps craft64-wps %U`
  - `Spreadsheets`: `env WPS_APP=et craft64-wps %U`
  - `Presentation`: `env WPS_APP=wpp craft64-wps %U`
  - `Quit`: `craft64-appctl quit wps`
- Pinned in `tint2rc` launcher and `openbox/menu.xml` (`Craft64 Applications` + window-frame right-click `Quit App Completely`).

## 6. Clean Termination & Known Pitfalls

- **CRITICAL — Detached Background Daemons**: WPS Office spawns `wpscloudsvr` and `promecefpluginhost` in new process sessions (`setsid`). Closing the editor window (or sending `SIGTERM` only to the main `wps` PID) leaves those daemons running, which can accumulate high CPU and multi-GiB RAM usage if left behind.
- **Always terminate completely with** `craft64-appctl quit wps` (or right-click titlebar -> `Quit App Completely` / right-click icon -> `Quit WPS Office Completely`), then verify `wps stopped` via `craft64-appctl status`.
