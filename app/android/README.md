# Android Applications

This directory provides reproducible, non-destructive runbooks for running ARM64 Android Bionic CLI, NDK graphical, and `.apk` applications under `craft64 --desktop` on RV64 Linux hosts (such as SpacemiT K1/K3, SiFive P550, and XuanTie C920) without requiring `root` privileges or modifying host `/usr`.

See individual `*.md` files in this directory for per-application setup and verification instructions.

## Shared Android Rootfs Layout

Android applications use self-contained user-space rootfs directories (zero `root` required):

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| Android ARM64 Bionic rootfs | `$HOME/Applications/android-rootfs/` | LineageOS 20.0 / Android 13 API 33 `waydroid_arm64` userspace (`/system/bin/linker64`, `/system/lib64/`, flattened `/apex/*`, `/dev/__properties__/`, `/linkerconfig/ld.config.txt`). |
| Android Translation Layer (ATL) rootfs | `$HOME/Applications/atl-rootfs/` | Alpine Edge `aarch64` userspace (`android-translation-layer`, `art_standalone`, `bionic_translation`, GTK4) for running Android `.apk` applications. |
| Android app launchers & APKs | `$HOME/Applications/android/` & `$HOME/Applications/android-apks/` | Wrapper scripts, models/APKs, and symlinks in `$HOME/.local/bin/craft64-android-*`. |
| Desktop icons & `.desktop` entries | `$HOME/Applications/icons/` & `${XDG_DATA_HOME:-$HOME/.local/share}/applications/` | Standard XDG entries with absolute `Exec=` and `Icon=` paths and GVFS trust metadata on `$HOME/Desktop/*.desktop`. |

## One-Command Provisioning

From a development workstation with SSH access to the RV64 board (or locally on an RV64 host):

```sh
# Provision CRaft64, Android ARM64 rootfs, and Android + Darwin environments together:
RV64_HOST=<user@rv64-host> ./tools/rv64/setup-cross-env.sh --verify

# Or provision Android components independently:
RV64_HOST=<user@rv64-host> ./tools/android/setup-rootfs.sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-apps.sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-atl.sh
```

## Runtime Tuning Variables

- `CRAFT64_GRAPHICS_THUNKS=1`: Routes guest Android `libEGL.so`, `libGLESv2.so`, `libGLESv3.so`, and `libvulkan.so` calls to the host RV64 GPU driver (PowerVR hardware OpenGL ES 3.2 on SpacemiT K1/K3, or Mesa on generic hosts).
- `CRAFT64_EGL_SURFACELESS=1`: Selects host surfaceless EGL + double-buffered MIT-SHM X11 presentation directly, avoiding X11 Zink probing overhead on PowerVR boards.
- `CRAFT64_WINDOW_SIZE=640x480`: Sets the auto-provisioned host X11 window size when an Android app passes a non-X11 `EGLNativeWindowType` (`NULL` or `ANativeWindow*`).
- `CRAFT64_HOST_THUNKS=0`: Disables all host library thunks (`libc`, `libm`, vDSO, graphics) for deterministic debugging.
- `CRAFT64_HWCAP_BASELINE=1`: Trims `AT_HWCAP`/`AT_HWCAP2` and `ID_AA64*` together to an ARMv8.2+NEON/LSE/Crypto baseline.
