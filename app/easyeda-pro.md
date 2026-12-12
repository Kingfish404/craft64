# EasyEDA Pro / 嘉立创EDA专业版 (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating EasyEDA Pro Linux ARM64 (`easyeda-pro` `4.1.126`, Electron `36.3.1` / Chromium `136`) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **EasyEDA Pro for Linux (ARM64)** zip archive (`easyeda-pro-linux-arm64-4.1.126.zip`) from `https://pro.lceda.cn/download` / `https://easyeda.com/page/download` and save it to `$HOME/Downloads/easyeda-pro-linux-arm64-4.1.126.zip`.
   - Verified archive SHA-256: `4526bd28a1d7b36b74b82264c4caaa1f618e2e6accdec200e8fa2f0a429d3571`.
2. Extract into `$HOME/Applications/easyeda-pro/` without `root`:
   ```sh
   mkdir -p "$HOME/Applications/easyeda-pro"
   unzip -q "$HOME/Downloads/easyeda-pro-linux-arm64-4.1.126.zip" -d "$HOME/Applications/easyeda-pro"
   ln -sfn ../locales "$HOME/Applications/easyeda-pro/easyeda-pro/locales"
   ```
3. Key extracted paths:
   - Main Electron binary: `$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro` (ARM64 PIE, Electron `36.3.1`, V8 `13.6`).
   - App resources & built-in extensions: `$HOME/Applications/easyeda-pro/easyeda-pro/resources/app/`.
   - Icons: `$HOME/Applications/easyeda-pro/easyeda-pro/icon/icon_{16..512}x{16..512}.png`.
   - MIME package definition: `$HOME/Applications/easyeda-pro/easyeda-pro.xml` (`.eprj`, `.eprj2`, `.eprj3`, `.epro`, `.epro2`).

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 `noble` ARM64; see [README.md](README.md)).
- Electron 36 requires GTK3 and GSettings schemas in `desktop-rootfs`. On top of the base desktop sysroot, install these Ubuntu 24.04 `arm64` packages into `$HOME/Applications/desktop-rootfs` and record them in `packages.tsv`:
  - `libgtk-3-0t64`, `libgtk-3-common`, `libepoxy0`, `libcairo-gobject2`, `libcolord2`, `libcloudproviders0`, `liblcms2-2`, `gsettings-desktop-schemas`.
- Compile the GSettings schema cache once after extraction:
  ```sh
  glib-compile-schemas "$HOME/Applications/desktop-rootfs/usr/share/glib-2.0/schemas"
  ```
- Export `GSETTINGS_SCHEMA_DIR="$rootfs/usr/share/glib-2.0/schemas"` in the launcher so GTK3 file dialogs and settings do not abort on missing schemas.

## 3. Launcher Script (`$HOME/Applications/easyeda-pro/run-easyeda-pro.sh`)

Symlink `$HOME/.local/bin/craft64-easyeda-pro` -> `$HOME/Applications/easyeda-pro/run-easyeda-pro.sh`. When `craft64-virgl-server` is active (`/tmp/.virgl_test`), the launcher automatically selects `CRAFT64_GPU_MODE=virgl` so Chromium 136's GPU process renders WebGL and composited layers on the host GPU via `virpipe` (set `CRAFT64_GPU_MODE=sw` or `EASYEDA_GPU=0` to force software `--disable-gpu`):

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
app_dir="$dir/easyeda-pro"

export DISPLAY="${DISPLAY:-:0}"
export XAUTHORITY="${XAUTHORITY:-$HOME/.Xauthority}"
export XDG_SESSION_TYPE="x11"
unset WAYLAND_DISPLAY
export GSETTINGS_SCHEMA_DIR="$rootfs/usr/share/glib-2.0/schemas"
export LD_LIBRARY_PATH="$app_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export ELECTRON_DISABLE_SANDBOX=1

gpu_mode="${CRAFT64_GPU_MODE:-}"
if [ -z "$gpu_mode" ]; then
  if [ -S "${CRAFT64_VIRGL_SOCKET:-/tmp/.virgl_test}" ]; then
    gpu_mode="virgl"
  else
    gpu_mode="sw"
  fi
fi

# EasyEDA Pro 4.1.126 enforces strict CLI flag validation; pass only its official
# whitelisted Chromium/Electron flags (--no-sandbox --gtk-version=3 --disable-gpu).
extra_flags=(--no-sandbox --gtk-version=3)
case "$gpu_mode" in
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    if [ "${EASYEDA_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
  thunk)
    export CRAFT64_GRAPHICS_THUNKS=1
    export LIBGL_ALWAYS_SOFTWARE=0
    unset GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    if [ "${EASYEDA_GPU:-1}" = "0" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
    export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-swrast}"
    export GALLIUM_DRIVER="${GALLIUM_DRIVER:-llvmpipe}"
    if [ "${EASYEDA_GPU:-0}" != "1" ]; then
      extra_flags+=(--disable-gpu)
    fi
    ;;
esac

if [ -n "${EASYEDA_DEBUG_PORT:-}" ]; then
  extra_flags+=(--remote-debugging-port="$EASYEDA_DEBUG_PORT")
fi

cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi
exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$app_dir/easyeda-pro" "${extra_flags[@]}" "$@"
```

## 4. Runtime Notes & Configuration

- **Strict CLI Flag Validation**: EasyEDA Pro `4.1.126` rejects unrecognized Chromium flags (such as `--disable-setuid-sandbox`) with `UNKNOWN_FLAG` and exits immediately. Pass only `--no-sandbox`, `--gtk-version=3`, `--disable-gpu`, and optional `--remote-debugging-port=<port>`.
- **Hardware GPU Mode (`CRAFT64_GPU_MODE=virgl`, default when `craft64-virgl-server` is running)**: Runs Chromium 136's GPU process with `GALLIUM_DRIVER=virpipe` (Mesa `25.2.8` in `desktop-rootfs` -> host `virgl_test_server` -> PowerVR B-Series BXM-4-64) without needing any non-whitelisted Chromium flags, exposing `ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)` directly to EasyEDA Pro's WebGL PCB/3D canvas while cutting total steady RSS from `7.05 GiB` to **`4.40 GiB`**. Because Chromium 136's Linux Ozone/GBM initialization probes `DRM_IOCTL_MODE_CREATE_DUMB` on `/dev/dri/renderD128` when no guest Mesa DRI driver is present, Route 2 (`virgl`) is recommended over Route 1 (`thunk`) for EasyEDA Pro. In software mode (`CRAFT64_GPU_MODE=sw`), `--disable-gpu` avoids GLX fallback loops.
- **V8 1.3 TiB Sandbox on `sv39` RISC-V**: Electron 36 reserves a >1 TiB virtual address cage for the V8 Sandbox above `craft64`'s 32 GiB Direct-VA aperture (sized so two Direct-VA mappings + FEX/Electron arenas fit comfortably inside `sv39`'s 256 GiB user VA). `craft64` handles sparse high-VA reservations in software, automatically unguards high-VA JIT blocks (`no_guard`), accelerates high-VA object loads/stores and LSE atomics through the per-thread 4,096-entry inline `hi_tlb`, and keeps unbounded host-library thunks (such as `libpixman` `pixman_fill`) restricted to contiguous Direct-VA buffers.
- **User Data & Local Projects**:
  - Electron cache/profile: `$HOME/.config/EasyEDA-Pro/cache.arm64.3/`
  - User config, SQLite DB (`web.db`), logs, and example projects: `$HOME/Documents/EasyEDA-Pro/`
  - First launch extracts ~50 MiB of bundled example `.eprj` projects into `$HOME/Documents/EasyEDA-Pro/example-projects/`.

## 5. Desktop Registration

- Icons: `$HOME/Applications/icons/craft64-easyeda-pro.png` (`128x128`) and XDG hicolor sizes `128x128`, `256x256`, `512x512` under `~/.local/share/icons/hicolor/<size>/apps/craft64-easyeda-pro.png`.
- MIME types: `~/.local/share/mime/packages/easyeda-pro.xml` (refresh via `update-mime-database ~/.local/share/mime`).
- Desktop Entry: `~/.local/share/applications/craft64-easyeda-pro.desktop` (mirrored to `~/Desktop/EasyEDA-Pro.desktop`, mode `0755`, marked trusted via `gio set -t string ~/Desktop/EasyEDA-Pro.desktop metadata::trust true` and `metadata::trusted true` + `touch` so `pcmanfm-qt` shows no `!` badge), with `StartupWMClass=EasyEDA Pro`, project `MimeType=` associations, and right-click actions:
  - `Restart`: `craft64-appctl restart easyeda-pro`
  - `Quit`: `craft64-appctl quit easyeda-pro`
- Pinned in `tint2rc` launcher and `openbox/menu.xml` (`Craft64 Applications` + window-frame right-click `Quit App Completely`).

## 6. Clean Termination

- EasyEDA Pro spawns multiple Electron processes (browser, zygotes, renderer, service worker, 3 Web Workers, network service, and `chrome_crashpad_handler`).
- **Always terminate completely with** `craft64-appctl quit easyeda-pro` (or right-click titlebar -> `Quit App Completely` / right-click icon -> `Quit EasyEDA Pro Completely`), then verify `easyeda-pro stopped` via `craft64-appctl status`.

## 7. Verified RV64 Results

- Full EasyEDA Pro `4.1.126` desktop IDE (`Start Page` with `Quick Start`, `New Project`, `Import Altium/KiCad/OrCAD`, `All Projects`, `Common Library`, `Library`, `Log`, `Order PCB/FPC`, Service Worker + 3 Web Workers) renders cleanly on a `1920×1080` X11 desktop with zero crashes and zero `SIGILL`.
- Renderer & memory metrics:
  - **Software mode (`--disable-gpu`)**: splash mapped in **~91 s**, main `1280×720` editor window + CDP ready in **~114–116 s**, warmed CDP RTT **5.2–7.6 ms** median (**8.0 ms** p95), **6/6 locked 60.0 FPS VSync (`16.68 ms`)**, **9.43 ms** 2D canvas 10× alpha-blend (`700×500`), total footprint **7.05 GiB RSS** across 8 processes (**1.05 GiB** / `144` JIT arenas in the main renderer).
  - **Hardware GPU mode (`CRAFT64_GPU_MODE=virgl`, `EASYEDA_GPU=1`)**: `1920×1050` maximized IDE window rendered via Chromium's live GPU process reporting **`ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)`**, executing **60 WebGL offscreen frames (`800×600 × 200 tris`) + `gl.finish()` in `4.83 ms`** (exact shader pixel `(51,204,128,255)`), **8.73 ms** for 60 WebGL clears, **16.36 ms** warmed 2D canvas 10× alpha-blend, and **4.40 GiB total RSS** across 8 processes (**-37.6% RSS** vs software mode).
- Key `craft64` fixes unlocked during bring-up: `FMINV`/`FMAXV`/`FMINNMV`/`FMAXNMV` & pairwise `FMINP`/`FMAXP`, unguarded Direct-VA RVV lane-load dirty-flush fix (`node_sqlite3.node`), `sendmmsg`/`recvmmsg` (`getaddrinfo` DNS), per-thread 4,096-entry inline `hi_tlb` (V8 >1 TiB sandbox), high-VA bounds check in `c64_thunk_g2h()` preventing unbounded `libpixman` `pixman_fill` host-heap overruns across `c64_page` structs, `c64_ir_verify` whitelist for `ADC`/`ADCS`/`SBC`/`SBCS`/`PRFUM`/`PRFM_REG` (cutting BoringSSL `tls.createSecureContext()` **17.8×** from `9.05 s` to `508 ms` and HTTPS `.eext` extension fetches **~39×**), deferred-flag preservation on RV64 `atomic_emit`/`ISB` cold exits (`rv_fault_defer_flags_origin`), and automatic high-VA sparse page materialization in `desktop_ipc.c` `gather()` (preventing `-EFAULT` on Mojo `recvmsg` into untouched PartitionAlloc buffers).
