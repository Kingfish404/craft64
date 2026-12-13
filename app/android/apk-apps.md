# Android APK Applications & Games

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Android `.apk` (ART Dalvik/DEX bytecode + `arm64-v8a` Bionic native `.so` libraries) |
| Runtime layer | Alpine Edge `aarch64` Android Translation Layer (`android-translation-layer` + `art_standalone` + `bionic_translation` + GTK4) under `craft64 --desktop --rootfs` |
| Install path | `$HOME/Applications/atl-rootfs/` and `$HOME/Applications/android-apks/` (zero `root`/`sudo` required) |
| Bundled APKs | **RAR for Android 7.01** (`rar-android-701.apk`, 4 KiB-aligned `librarlab_rar.so`) + **Vector Pinball** (`vector-pinball.apk`) |
| Launchers | `craft64-android-apk <app.apk>`, `craft64-android-rar`, `craft64-android-pinball` |
| Desktop entries | `RAR` (`RAR.desktop`), `Vector Pinball` (`Vector-Pinball.desktop`) |

## Overview

- Runs Android `.apk` packages directly as native Linux desktop windows on RV64 hardware without containers, Waydroid, or `root` privileges.
- Combines standalone Android ART (`art_standalone`), Android framework translation (`android-translation-layer`), Bionic ELF shimming (`bionic_translation`), and GTK4/X11 windowing translated from `aarch64` to RV64.

## Setup

Provision locally:

```sh
./tools/android/setup-atl.sh
```

Or deploy directly to a remote RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-atl.sh
```

## Launch & Verification

```sh
# Launch RAR for Android
craft64-android-rar

# Launch Vector Pinball
craft64-android-pinball

# Launch any Android APK
craft64-android-apk /path/to/your-app.apk -w 960 -h 640
```

## Desktop Integration

`setup-atl.sh` installs `128x128` icons (`craft64-android-rar.png`, `craft64-android-pinball.png`), XDG menu entries under `${XDG_DATA_HOME:-$HOME/.local/share}/applications/`, and trusted desktop shortcuts `$HOME/Desktop/RAR.desktop` (`Name=RAR`) and `$HOME/Desktop/Vector-Pinball.desktop` (`Name=Vector Pinball`).

## Cleanup

```sh
rm -rf "$HOME/Applications/atl-rootfs" \
       "$HOME/Applications/android-apks" \
       "$HOME/.local/bin/craft64-android-"{apk,rar,pinball} \
       "$HOME/Applications/icons/craft64-android-"{rar,pinball}.png \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-"{rar,pinball}.png \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-"{rar,pinball}.desktop \
       "$HOME/Desktop/RAR.desktop" "$HOME/Desktop/Vector-Pinball.desktop"
```
