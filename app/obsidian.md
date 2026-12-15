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

## 3. Declarative Manifest & Registration (`$HOME/Applications/obsidian/app.json`)

Write `$HOME/Applications/obsidian/app.json` (no custom launcher script required):

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "obsidian",
	"name": "Obsidian",
	"domain": "linux",
	"exec": "current/obsidian",
	"args": [
		"--no-sandbox",
		"--no-zygote",
		"--disable-dev-shm-usage",
		"--gtk-version=3",
		"--password-store=basic"
	],
	"gpu": ["thunk", "sw"],
	"gpu_args": {
		"thunk": ["--use-gl=angle", "--use-angle=gles-egl", "--ignore-gpu-blocklist"],
		"sw": ["--disable-gpu", "--disable-gpu-compositing"]
	},
	"ld_library_path": ["current"],
	"env": {
		"ELECTRON_DISABLE_SANDBOX": "1"
	},
	"icon": "current/resources/icon.png",
	"wm_class": "obsidian",
	"mime_types": ["x-scheme-handler/obsidian"],
	"categories": ["Office", "Utility", "TextEditor"]
}
```

Validate, register (automatically installs icon, `.desktop` with `x-scheme-handler/obsidian` and `Restart`/`Quit` actions, and trusted `~/Desktop/Obsidian.desktop`), dry-run, and launch:

```sh
craft64 app validate "$HOME/Applications/obsidian" --json
craft64 app register "$HOME/Applications/obsidian"
craft64 app run obsidian --dry-run --json
craft64 app run obsidian
```

## 4. Runtime Notes & Configuration

- **`--password-store=basic` (mandatory on lightweight desktops)**: Prevents Electron `safeStorage` from opening a blocking modal `gnome-keyring` unlock dialog on LXQt/Openbox/Wayland sessions without an unlocked login keyring.
- **Cross-process shared-memory JIT cache (default on)**: Omitting `--artifact-cache off` activates `craft64`'s `/dev/shm/craft64-<uid>/memo-*.shm` cache without touching disk/eMMC, sharing compiled blocks across Obsidian's 4-5 Electron processes and cutting warm startup times significantly (~2.15x faster on SpacemiT K3).
- **Automatic GPU selection (zero host daemons, zero EGL env vars)**: Because Electron 43 / Chromium 150 requires OpenGL ES 3.0+ (`GLES3 is unsupported and ES version fallback is disabled`, which `virglrenderer --use-gles` cannot satisfy), the launcher automatically selects **Route 1 direct PowerVR thunk (`thunk`)** with `--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist` whenever `/dev/dri/renderD128` is accessible, and falls back to software rendering (`sw`, `--disable-gpu --disable-gpu-compositing`) otherwise. `craft64` handles `GSETTINGS_SCHEMA_DIR`, `XAUTHORITY`, automatic K3/K1 PowerVR EGL selection, 32-bit X11 visual matching, and `XShmPutImage` + `GL_BGRA` hardware Pbuffer presentation internally. Override explicitly with `CRAFT64_GPU_MODE=sw`, `CRAFT64_GPU_MODE=thunk`, or `CRAFT64_GPU_MODE=virgl`.
- **User Data & Vaults**: App config is stored under `$HOME/.config/obsidian/`; Markdown vaults can live anywhere under `$HOME` (for example `$HOME/Documents/`).

## 5. Desktop Registration

- `craft64 app register "$HOME/Applications/obsidian"` installs themed icons, `~/.local/share/applications/craft64-obsidian.desktop` (`StartupWMClass=obsidian`, `MimeType=x-scheme-handler/obsidian;`, `Restart` and `Quit` actions), and trusted `~/Desktop/Obsidian.desktop`.

## 6. Clean Termination & Known Pitfalls

- Obsidian runs 4-5 Electron processes (`browser`, `gpu-process`, `NetworkService`, `StorageService`, `renderer`).
- **Always terminate completely with** `craft64 app quit obsidian` (or right-click icon -> `Quit Obsidian Completely`), then verify `obsidian stopped` via `craft64 app status obsidian`.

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
