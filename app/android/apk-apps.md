# Android APK Applications & Games

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Android `.apk` (ART Dalvik/DEX bytecode + `arm64-v8a` Bionic native `.so` libraries) |
| Runtime layer | Alpine Edge `aarch64` Android Translation Layer (`android-translation-layer` + `art_standalone` + `bionic_translation` + GTK4) under `craft64 --desktop --rootfs` |
| Install path | Shared `$HOME/Applications/atl-rootfs/` + per-app `$HOME/Applications/<id>/{app.json,app.apk,icon.png}` (zero `root`/`sudo` required) |
| Bundled APKs | **RAR for Android** (`~/Applications/rar/app.apk`) + **Vector Pinball** (`~/Applications/vector-pinball/app.apk`) |
| Launchers | `craft64 app run rar`, `craft64 app run vector-pinball`, or `craft64 app install <file.apk>` |
| Desktop entries | `RAR`, `Vector Pinball` (plus XDG MIME registration for `.apk` files) |

## Overview

- Runs Android `.apk` packages directly as native Linux desktop windows on RV64 hardware without containers, Waydroid, or `root` privileges.
- Combines standalone Android ART (`art_standalone`), Android framework translation (`android-translation-layer`), Bionic ELF shimming (`bionic_translation`), and GTK4/X11 windowing translated from `aarch64` to RV64.

## Declarative Manifest (`$HOME/Applications/rar/app.json`)

Each Android APK lives in its own version-free directory while sharing `$HOME/Applications/atl-rootfs/`. `craft64 app` reuses the ATL musl loader launch chain automatically and isolates multiple simultaneous APKs strictly by instance tag and canonical APK path:

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "rar",
	"name": "RAR",
	"domain": "android-apk",
	"apk": "app.apk",
	"args": ["-w", "960", "-h", "640"],
	"icon": "icon.png",
	"wm_class": "com.rarlab.rar",
	"categories": ["Utility", "Archiving"]
}
```

## Setup

Provision locally (provisions `atl-rootfs`, downloads RAR and Vector Pinball, writes `app.json`, and calls `craft64 app register`):

```sh
./tools/android/setup-atl.sh
```

Or deploy directly to a remote RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-atl.sh
```

Or install any local `.apk` file directly:

```sh
craft64 app install /path/to/your-app.apk
```

## Launch & Verification

```sh
# Launch RAR for Android
craft64 app run rar

# Launch Vector Pinball (can run concurrently with RAR; quit isolates them cleanly)
craft64 app run vector-pinball

# Stop a single APK without affecting other running APKs
craft64 app quit rar
craft64 app status
```

## Desktop Integration

`craft64 app register` installs icons, XDG menu entries under `${XDG_DATA_HOME:-$HOME/.local/share}/applications/`, and trusted desktop shortcuts under `$HOME/Desktop/`, and `craft64 app install <file.apk>` registers `application/vnd.android.package-archive` MIME handling.

## Cleanup

```sh
craft64 app quit rar
craft64 app quit vector-pinball
craft64 app unregister rar
craft64 app unregister vector-pinball
rm -rf "$HOME/Applications/atl-rootfs" "$HOME/Applications/rar" "$HOME/Applications/vector-pinball"
```
