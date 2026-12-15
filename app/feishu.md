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

## 3. Declarative Manifest & Registration (`$HOME/Applications/feishu/app.json`)

Write `$HOME/Applications/feishu/app.json` (optionally pairing `hooks.pre_launch` with a small local `patch-feishu-config.py` if slow-core watchdog suppression in `${XDG_CONFIG_HOME:-$HOME/.config}/LarkShell/` is desired before launch):

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "feishu",
	"name": "Feishu",
	"domain": "linux",
	"exec": "opt/bytedance/feishu/feishu",
	"args": [
		"--no-sandbox",
		"--no-zygote",
		"--disable-dev-shm-usage",
		"--gtk-version=3",
		"--ipc-connection-timeout=120"
	],
	"gpu": ["thunk", "virgl", "sw"],
	"gpu_args": {
		"thunk": ["--use-gl=angle", "--use-angle=gles-egl", "--ignore-gpu-blocklist"],
		"sw": [
			"--disable-gpu",
			"--disable-gpu-compositing",
			"--num-raster-threads=1",
			"--disable-smooth-scrolling",
			"--disable-threaded-animation",
			"--animation-duration-scale=0"
		]
	},
	"ld_library_path": ["opt/bytedance/feishu"],
	"env": {
		"ELECTRON_DISABLE_SANDBOX": "1"
	},
	"icon": "opt/bytedance/feishu/product_logo_256.png",
	"wm_class": "Bytedance-feishu",
	"categories": ["Network", "InstantMessaging"],
	"process_match": ["opt/bytedance/feishu/feishu"]
}
```

Validate, register, dry-run, and launch:

```sh
craft64 app validate "$HOME/Applications/feishu" --json
craft64 app register "$HOME/Applications/feishu"
craft64 app run feishu --dry-run --json
craft64 app run feishu
```

### Optional Slow-Core Watchdog Pre-Launch Hook (`hooks.pre_launch`)

On slower RV64 cores (e.g., SpacemiT K1), if you want to seed `${XDG_CONFIG_HOME:-$HOME/.config}/LarkShell/Remote_Feature_*` before launch to suppress Feishu's non-fatal page-recovery toolbar, place an executable script in `$HOME/Applications/feishu/patch-feishu-config.py` that sets `hardware_acceleration_mode.enabled = True` in `Local State` and enables `lark.core.disable_page_recovery_toolbar` / `lark.core.pc.mock_fg_from_cmd` in `Remote_Feature_*`, then reference `"hooks": {"pre_launch": "patch-feishu-config.py"}` in `app.json`.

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

- `craft64 app register "$HOME/Applications/feishu"` installs themed icons, `~/.local/share/applications/craft64-feishu.desktop` (`StartupWMClass=Bytedance-feishu`, `Categories=Network;InstantMessaging;`, `Restart` and `Quit` actions), and trusted `~/Desktop/Feishu.desktop`.

## 6. Clean Termination & Known Pitfalls

- Feishu spawns 7-8 processes across `browser`, `monitor`, `backend`, `jsruntime_service`, `NetworkService`, `StorageService`, and `renderer`, and keeps a system-tray icon alive when the main window is closed.
- **Always terminate completely with** `craft64 app quit feishu` (or right-click icon -> `Quit Feishu Completely`), then verify `feishu stopped` via `craft64 app status feishu`.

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
