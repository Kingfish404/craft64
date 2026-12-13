# Android NDK OpenGL ES 3.0 3D Showcase (ARM64)

Launches an ARM64 Android Bionic graphical application linked against genuine Android 13 `libEGL.so`, `libGLESv3.so`, `liblog.so`, `libm.so`, and `libc.so`. CRaft64 intercepts EGL/GLES3 calls via Route 1 host graphics thunks, provisions a host X11 window automatically for non-X11 `EGLNativeWindowType` handles, and renders directly on the host RV64 GPU (PowerVR B-Series OpenGL ES 3.2 on SpacemiT K1/K3, or Mesa on generic hosts).

## 1. Binary Acquisition

Source lives in [gles3_demo.c](../../tools/android/apps/gles3_demo.c). Compile with Android NDK (`aarch64-linux-android30-clang`) and deploy to an RV64 board via [setup-apps.sh](../../tools/android/setup-apps.sh):

```sh
# Ensure Android rootfs is provisioned first:
RV64_HOST=<user@rv64-host> ./tools/android/setup-rootfs.sh

# Build with Android NDK and deploy binary, wrapper, icon, and .desktop entry:
RV64_HOST=<user@rv64-host> ./tools/android/setup-apps.sh
```

## 2. Dependencies & Rootfs Requirements

- Host RV64 libraries: `libX11.so.6`, `libXext.so.6` (optional MIT-SHM), `libEGL.so.1` (or `libEGL_pvr.so.0`), and `libGLESv2.so.2` (dynamically opened at runtime via `dlopen`).
- Active X11 display (`DISPLAY=:0` on `Xwayland`/`Xorg`, or TigerVNC/Xvfb display) for windowed presentation, or `CRAFT64_EGL_SURFACELESS=1` for offscreen rendering.
- Guest Android rootfs at `$HOME/Applications/android-rootfs` containing `libEGL.so`, `libGLESv3.so`, `liblog.so`, and Bionic runtime libraries.

## 3. Launcher Script

Installed at `$HOME/Applications/android/run-android-gles3.sh` and symlinked to `$HOME/.local/bin/craft64-android-gles3`:

```sh
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
ROOTFS="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
export DISPLAY="${DISPLAY:-:0}"
export CRAFT64_GRAPHICS_THUNKS="${CRAFT64_GRAPHICS_THUNKS:-1}"
export CRAFT64_WINDOW_SIZE="${CRAFT64_WINDOW_SIZE:-640x480}"
export CRAFT64_WINDOW_TITLE="${CRAFT64_WINDOW_TITLE:-CRaft64 Android GLES3}"
exec "$CRAFT64" --desktop --rootfs "$ROOTFS" \
	"$ROOTFS/system/bin/craft64-android-gles3-bin" "$@"
```

## 4. Desktop Registration

`setup-apps.sh` installs:

- Icon: `$HOME/Applications/icons/craft64-android-gles3.png` and `${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-gles3.png`
- Entry: `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-gles3.desktop`

If you also copy the `.desktop` entry to `$HOME/Desktop/`, mark it trusted for LXQt/`pcmanfm-qt`:

```sh
cp "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-gles3.desktop" "$HOME/Desktop/"
chmod 755 "$HOME/Desktop/craft64-android-gles3.desktop"
DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
	gio set -t string "$HOME/Desktop/craft64-android-gles3.desktop" metadata::trust true
DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
	gio set -t string "$HOME/Desktop/craft64-android-gles3.desktop" metadata::trusted true
touch "$HOME/Desktop/craft64-android-gles3.desktop"
```

## 5. Verification

```sh
# Standard windowed run (auto-selects hardware ES 3.2):
DISPLAY="${DISPLAY:-:0}" CRAFT64_GFX_TRACE=1 craft64-android-gles3 --frames 60

# Optional: dump final rendered frame as PPM for pixel inspection:
DISPLAY="${DISPLAY:-:0}" craft64-android-gles3 --frames 30 --ppm /tmp/android-gles3.ppm
```

Verify output contains:

- `EGL 1.5 vendor=...`
- `GL_RENDERER=PowerVR ...` (or host GPU renderer) and `GL_VERSION=OpenGL ES 3.2 ...`
- `RENDER frames=60 ... fps=...`
- `ANDROID_GLES3_OK`

## 6. Clean Termination & Known Pitfalls

- **PowerVR Zink probe overhead**: On SpacemiT K1/K3 with PowerVR GPUs, `Xwayland` X11 EGL may initially probe Zink before CRaft64 auto-upgrades to surfaceless PowerVR OpenGL ES 3.2. Setting `CRAFT64_EGL_SURFACELESS=1` (or letting CRaft64's PowerVR auto-detect handle it) skips Zink probing and cuts cold-start latency.
- **Window dimensions**: Pass `CRAFT64_WINDOW_SIZE=800x600` (or any `WxH` in `[16, 4096]`) to override the default `640x480` window size.
- **Headless servers**: Unset `DISPLAY` and set `CRAFT64_EGL_SURFACELESS=1` to run offscreen Pbuffer rendering without an X server.
