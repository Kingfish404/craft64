# Android 13 Toybox & Bionic CLI (ARM64)

Runs genuine ARM64 Android 13 (API 33) Bionic dynamic binaries (`linker64`, `libc.so`, `libm.so`, `toybox`, and NDK C/C++ shared-library tools) directly on an RV64 Linux host via `craft64 --desktop --rootfs`.

## 1. Binary & Rootfs Acquisition

Provision `$HOME/Applications/android-rootfs` without `root` privileges using [setup-rootfs.sh](../../tools/android/setup-rootfs.sh):

```sh
# Locally:
./tools/android/setup-rootfs.sh

# Or deploy from a workstation to an RV64 board:
RV64_HOST=<user@rv64-host> ./tools/android/setup-rootfs.sh
```

To also install the NDK threading, TLS, `dlopen`/`dlclose` reload, and C++ exception verification utility (`craft64-android-ndk-check`), run:

```sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-apps.sh
```

## 2. Dependencies & Rootfs Requirements

- Host: `$HOME/.local/bin/craft64` installed via [install.sh](../../tools/rv64/install.sh).
- Guest rootfs: `$HOME/Applications/android-rootfs` containing:
  - `/system/bin/linker64` and `/apex/com.android.runtime/bin/linker64`
  - `/system/lib64/{libc.so,libm.so,libdl.so,libc++.so}`
  - `/linkerconfig/ld.config.txt` mapping `/system/bin/`, `/system/xbin/`, `/data/local/tmp/`, and `/apex/com.android.art/bin/`
  - Relative `/apex/*` symlinks pointing to `../system/apex/*`

## 3. Launcher Script

`tools/android/setup-apps.sh` installs `$HOME/Applications/android/run-android-toybox.sh` and symlinks `$HOME/.local/bin/craft64-android-toybox`:

```sh
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
ROOTFS="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
exec "$CRAFT64" --desktop --rootfs "$ROOTFS" \
	"$ROOTFS/system/bin/toybox" "$@"
```

## 4. Verification

```sh
# 1. Verify Bionic dynamic linking (with and without host libc/libm thunks):
craft64-android-toybox echo ANDROID_TOYBOX_OK
CRAFT64_HOST_THUNKS=0 craft64-android-toybox uname -m

# 2. Verify multi-threaded pthreads, _Thread_local TLS, errno, 3x dlopen/dlclose, and C++ exceptions:
craft64-android-ndk-check
```

Expected output:

- `ANDROID_TOYBOX_OK`
- `aarch64`
- `ANDROID_NDK_CHECK_OK dsos=8 threads=4 dlopen_rounds=3 cpp_unwind=ok`

## 5. Clean Termination & Known Pitfalls

- **Namespace isolation in Bionic `linker64`**: Executables placed outside `/system/bin/`, `/system/xbin/`, or `/data/local/tmp/` inside the Android rootfs may fail to locate `libm.so`/`libc++.so` unless their directory is listed in `/linkerconfig/ld.config.txt`. Keep Android guest executables in `$HOME/Applications/android-rootfs/system/bin/` or `/data/local/tmp/`.
- **Interactive shell & clean termination**: Use `craft64 shell android` (runs `/system/bin/sh` `mksh`, not `toybox sh`) for interactive Android sessions; CLI utilities exit on completion.
