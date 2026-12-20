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

## 3. Declarative Manifest & Registration (`$HOME/Applications/easyeda-pro/app.json`)

Write `$HOME/Applications/easyeda-pro/app.json` (no custom launcher script required):

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "easyeda-pro",
	"name": "EasyEDA Pro",
	"domain": "linux",
	"exec": "easyeda-pro/easyeda-pro",
	"args": ["--no-sandbox", "--gtk-version=3"],
	"gpu": ["virgl", "sw"],
	"gpu_args": {
		"sw": ["--disable-gpu"]
	},
	"ld_library_path": ["easyeda-pro"],
	"env": {
		"ELECTRON_DISABLE_SANDBOX": "1"
	},
	"icon": "easyeda-pro/icon/icon_256x256.png",
	"wm_class": "EasyEDA Pro",
	"mime_types": ["application/x-easyeda-pro"],
	"categories": ["Development", "Electronics"]
}
```

Validate, register (automatically installs hicolor icon, `.desktop`, `~/Desktop/EasyEDA Pro.desktop` with GVFS trust, and `Restart`/`Quit` actions), dry-run, and launch:

```sh
craft64 app validate "$HOME/Applications/easyeda-pro" --json
craft64 app register "$HOME/Applications/easyeda-pro"
craft64 app run easyeda-pro --dry-run --json
craft64 app run easyeda-pro
```

Pass `-- --remote-debugging-port=9222` to enable CDP debugging, or `CRAFT64_GPU_MODE=sw craft64 app run easyeda-pro` to force software `--disable-gpu`.

## 4. Runtime Notes & Configuration

- **Strict CLI Flag Validation**: EasyEDA Pro `4.1.126` rejects unrecognized Chromium flags (such as `--disable-setuid-sandbox`) with `UNKNOWN_FLAG` and exits immediately. Pass only `--no-sandbox`, `--gtk-version=3`, `--disable-gpu`, and optional `--remote-debugging-port=<port>`.
- **Hardware GPU Mode (`CRAFT64_GPU_MODE=virgl`, default when `virgl_test_server` is running or auto-started by `craft64 app`)**: Runs Chromium 136's GPU process with `GALLIUM_DRIVER=virpipe` (Mesa `25.2.8` in `desktop-rootfs` -> host `virgl_test_server` -> PowerVR B-Series BXM-4-64) without needing any non-whitelisted Chromium flags, exposing `ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)` directly to EasyEDA Pro's WebGL PCB/3D canvas while cutting total steady RSS from `7.05 GiB` to **`4.40 GiB`**. Because Chromium 136's Linux Ozone/GBM initialization probes `DRM_IOCTL_MODE_CREATE_DUMB` on `/dev/dri/renderD128` when no guest Mesa DRI driver is present, Route 2 (`virgl`) is recommended over Route 1 (`thunk`) for EasyEDA Pro. In software mode (`CRAFT64_GPU_MODE=sw`), `--disable-gpu` avoids GLX fallback loops.
- **V8 1.3 TiB Sandbox on `sv39` RISC-V**: Electron 36 reserves a >1 TiB virtual address cage for the V8 Sandbox above `craft64`'s 32 GiB Direct-VA aperture (sized so two Direct-VA mappings + FEX/Electron arenas fit comfortably inside `sv39`'s 256 GiB user VA). `craft64` handles sparse high-VA reservations in software, automatically unguards high-VA JIT blocks (`no_guard`), accelerates high-VA object loads/stores and LSE atomics through the per-thread 4,096-entry inline `hi_tlb`, and keeps unbounded host-library thunks (such as `libpixman` `pixman_fill`) restricted to contiguous Direct-VA buffers.
- **User Data & Local Projects**:
  - Electron cache/profile: `$HOME/.config/EasyEDA-Pro/cache.arm64.3/`
  - User config, SQLite DB (`web.db`), logs, and example projects: `$HOME/Documents/EasyEDA-Pro/`
  - First launch extracts ~50 MiB of bundled example `.eprj` projects into `$HOME/Documents/EasyEDA-Pro/example-projects/`.

## 5. Desktop Registration & MIME Types

- `craft64 app register "$HOME/Applications/easyeda-pro"` automatically installs the icon, `~/.local/share/applications/craft64-easyeda-pro.desktop` (`Exec=<craft64-app> run easyeda-pro -- %U`, `StartupWMClass=EasyEDA Pro`, `Restart` and `Quit` actions), and trusted `~/Desktop/EasyEDA Pro.desktop`.
- Optional project MIME types: copy `$HOME/Applications/easyeda-pro/easyeda-pro.xml` into `~/.local/share/mime/packages/` and run `update-mime-database ~/.local/share/mime`.

## 6. Clean Termination

- EasyEDA Pro spawns multiple Electron processes (browser, zygotes, renderer, service worker, 3 Web Workers, network service, and `chrome_crashpad_handler`).
- **Always terminate completely with** `craft64 app quit easyeda-pro` (or right-click titlebar -> `Quit App Completely` / right-click icon -> `Quit EasyEDA Pro Completely`), then verify `easyeda-pro stopped` via `craft64 app status easyeda-pro`.

## 7. Verified RV64 Results

- Full EasyEDA Pro `4.1.126` desktop IDE (`Start Page` with `Quick Start`, `New Project`, `Import Altium/KiCad/OrCAD`, `All Projects`, `Common Library`, `Library`, `Log`, `Order PCB/FPC`, Service Worker + 3 Web Workers) renders cleanly on a `1920x1080` X11 desktop with zero crashes and zero `SIGILL`.
- Renderer & memory metrics:
  - **Software mode (`--disable-gpu`)**: splash mapped in **~91 s**, main `1280x720` editor window + CDP ready in **~114-116 s**, warmed CDP RTT **5.2-7.6 ms** median (**8.0 ms** p95), **6/6 locked 60.0 FPS VSync (`16.68 ms`)**, **9.43 ms** 2D canvas 10x alpha-blend (`700x500`), total footprint **7.05 GiB RSS** across 8 processes (**1.05 GiB** / `144` JIT arenas in the main renderer).
  - **Hardware GPU mode (`CRAFT64_GPU_MODE=virgl`, `EASYEDA_GPU=1`)**: `1920x1050` maximized IDE window rendered via Chromium's live GPU process reporting **`ANGLE (Mesa, virgl (PowerVR B-Series BXM-4-64), OpenGL 3.3)`**, executing **60 WebGL offscreen frames (`800x600 x 200 tris`) + `gl.finish()` in `4.83 ms`** (exact shader pixel `(51,204,128,255)`), **8.73 ms** for 60 WebGL clears, **16.36 ms** warmed 2D canvas 10x alpha-blend, and **4.40 GiB total RSS** across 8 processes (**-37.6% RSS** vs software mode).
- Key `craft64` fixes unlocked during bring-up: `FMINV`/`FMAXV`/`FMINNMV`/`FMAXNMV` & pairwise `FMINP`/`FMAXP`, unguarded Direct-VA RVV lane-load dirty-flush fix (`node_sqlite3.node`), `sendmmsg`/`recvmmsg` (`getaddrinfo` DNS), per-thread 4,096-entry inline `hi_tlb` (V8 >1 TiB sandbox), high-VA bounds check in `c64_thunk_g2h()` preventing unbounded `libpixman` `pixman_fill` host-heap overruns across `c64_page` structs, `c64_ir_verify` whitelist for `ADC`/`ADCS`/`SBC`/`SBCS`/`PRFUM`/`PRFM_REG` (cutting BoringSSL `tls.createSecureContext()` **17.8x** from `9.05 s` to `508 ms` and HTTPS `.eext` extension fetches **~39x**), deferred-flag preservation on RV64 `atomic_emit`/`ISB` cold exits (`rv_fault_defer_flags_origin`), and automatic high-VA sparse page materialization in `desktop_ipc.c` `gather()` (preventing `-EFAULT` on Mojo `recvmsg` into untouched PartitionAlloc buffers).
