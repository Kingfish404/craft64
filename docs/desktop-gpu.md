# Desktop mode and GPU acceleration

With `--desktop --rootfs <arm64-sysroot>` (or `CRAFT64_DESKTOP=1`), CRaft64 enables multi-threaded per-thread JIT execution, retained Direct-VA across `clone(CLONE_THREAD)`, writable host path overlay, host X11/Wayland/D-Bus sockets, `fork`/`execve`, `epoll`, `inotify`, `rseq`, `openat2`, SysV `shm`/`sem`, and `/proc/self/{exe,fd,maps}`.

## Verified desktop applications

Step-by-step installation, XDG desktop registration, lifecycle management (`craft64-app`), and troubleshooting runbooks live in [app/README.md](../app/README.md):

| Application | Runbook | Notes |
| --- | --- | --- |
| Steam Client (ARM64) + FEX-Emu games | [app/steam.md](../app/steam.md) | Logged-in Store/Library UI, Stardew Valley via unmodified Steam + `SteamLinuxRuntime_soldier` + `FEX-Emu`, native Openbox dragging via [craft64-wm-decor](../tools/desktop/craft64-wm-decor) |
| WPS Office / Writer (ARM64) | [app/wps.md](../app/wps.md) | Login-free `1920x1050` Writer/Spreadsheets/Presentation workspace |
| EasyEDA Pro `4.1.126` (ARM64) | [app/easyeda-pro.md](../app/easyeda-pro.md) | Electron `36.3.1` / Chromium `136` (>1 TiB V8 sandbox via 4,096-entry inline `hi_tlb`), hardware WebGL via `virpipe` |
| WeChat / Weixin (ARM64) | [app/weixin.md](../app/weixin.md) | Login / QR UI (review the account-ban risk notice in the runbook before setup) |

## Dual-route hardware GPU acceleration

CRaft64 supports two complementary hardware GPU acceleration routes on RV64 Linux hosts (validated on PowerVR B-Series BXM-4-64 with native EGL 1.5 + OpenGL ES 3.2):

### Route 1: Direct host EGL 1.5 / GLES 3.2 / Vulkan thunk

- **Implementation**: [src/bridge/graphics/graphics_thunk.c](../src/bridge/graphics/graphics_thunk.c) dynamically loads host `libX11.so.6`, `libEGL.so.1`, `libGLESv2.so.2`, and `libvulkan.so.1` via `dlopen` (zero extra link dependencies), intercepting host EGL 1.5, GL/GLES 3.0-3.2, and Vulkan symbols.
- **Display & memory bridging**: Bridges guest X11 `Display*` handles to host `XOpenDisplay(getenv("DISPLAY"))` with 32-bit XID passthrough; transparently promotes virtual-X11 (TigerVNC) `EGL_BAD_MATCH` window surfaces to hardware Pbuffers blitted via `XPutImage` on `eglSwapBuffers`; handles >1 TiB high-VA data pointers with bounce buffers; and maps `glMapBufferRange` zero-copy into guest VA via `c64_vm_map_host_buffer`.
- **Control**: Set `CRAFT64_GRAPHICS_THUNKS=1` (`0` to disable; auto-disabled when `LIBGL_ALWAYS_SOFTWARE=1` or `GALLIUM_DRIVER` selects `virpipe`, `llvmpipe`, or `softpipe`). Use `CRAFT64_EGL_THUNKS=0/1` and `CRAFT64_VULKAN_THUNKS=0/1` to control EGL/GLES/GL/GLX/GBM and Vulkan thunks independently (`GALLIUM_DRIVER=zink` auto-disables EGL/GL thunks; `CRAFT64_VULKAN_THUNKS=1` requires an exact-VA `bias == 0` aperture).

### Route 2: Mesa `virpipe` / `virgl_test_server` Unix-socket passthrough

- **Implementation**: [tools/app/craft64_app_pkg.py](../tools/app/craft64_app_pkg.py) (`ensure_virgl_server()`) automatically starts the native RV64 `virgl_test_server` daemon on `/tmp/.virgl_test` backed by surfaceless host EGL/GLES 3.2 whenever an app manifest requests `"virgl"`.
- **Cross-architecture reach**: Both ARM64 `desktop-rootfs` and x86-64 `fex-mesa` (Ubuntu 24.04 `noble-updates` Mesa `25.2.8` with vtest protocol v3) stream OpenGL 3.3 and GLES 3.2 commands over `/tmp/.virgl_test` directly to the host GPU - accelerating Chromium/Electron WebGL and double-translated FEX games without cross-architecture pointer marshaling.
- **Control**: Launch via the `app run` subcommand (which auto-starts `virgl_test_server` and exports `GALLIUM_DRIVER=virpipe`, `LIBGL_ALWAYS_SOFTWARE=1`, `MESA_GL_VERSION_OVERRIDE=3.3`, `MESA_GLSL_VERSION_OVERRIDE=330`, and `MESA_GLES_VERSION_OVERRIDE=3.2`; overridable via `CRAFT64_GPU_MODE=virgl|thunk|sw`).

Full GPU throughput and desktop application measurements are recorded in [Release benchmarks](testing/benchmarks.md#hardware-gpu-acceleration).
