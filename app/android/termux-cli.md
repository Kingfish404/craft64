# Termux (`aarch64` CLI)

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Android Bionic `aarch64` ELF (`DT_INTERP=/system/bin/linker64`) |
| Upstream source | Termux APT repository (`packages.termux.dev/apt/termux-main`) |
| Installed overlay | `$HOME/Applications/android-rootfs/data/data/com.termux/files/usr` |
| Launchers | `craft64-android-jq`, `craft64-android-lua`, `craft64-android-sqlite3`, `craft64-android-cmatrix` |

## Overview

- Runs upstream Termux Android `aarch64` `.deb` packages under the Android Bionic rootfs without recompiling.
- Automatic dependency closure resolution (`oniguruma`, `libandroid-support`, `ncurses`, `readline`, `zlib`) and SHA-256 verification.
- Android 13 `linker64` namespace compatibility using `LD_LIBRARY_PATH=/data/data/com.termux/files/usr/lib:/system/lib64:/apex/com.android.runtime/lib64/bionic` with `CRAFT64_HOST_THUNKS=0`.

## Setup

Install locally (requires `$HOME/Applications/android-rootfs` from `./tools/android/setup-rootfs.sh`):

```sh
./tools/android/setup-termux.sh
```

Or deploy directly to a remote RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/android/setup-termux.sh
```

## Launch & Verification

```sh
printf '{"runtime":"CRaft64","guest":"Termux-aarch64","nums":[1,2,3,4]}\n' | \
  craft64-android-jq -c '{runtime, guest, sum: (.nums | add)}'
craft64-android-lua -e 'print("Termux " .. _VERSION .. " sum=" .. (10+20+12))'
craft64-android-sqlite3 :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
craft64-android-cmatrix -b -u 4
```

## Desktop Integration

`setup-termux.sh` generates a `128x128` Termux PNG icon (`$HOME/Applications/icons/craft64-android-termux.png` and `${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-termux.png`), installs `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-termux.desktop`, and copies a desktop shortcut to `$HOME/Desktop/Android-Termux.desktop` (when `$HOME/Desktop` exists). Double-clicking the icon opens an interactive terminal window running live `jq`/`lua`/`sqlite3` checks with `jq`, `lua`, `sqlite3`, `cmatrix`, and `toybox` immediately on `PATH`.

## Cleanup

```sh
rm -rf "$HOME/Applications/android-rootfs/data/data/com.termux" \
       "$HOME/Applications/android/termux-shims" \
       "$HOME/Applications/android/"{run-android-jq,run-android-lua,run-android-sqlite3,run-android-cmatrix,demo-android-termux,launch-android-termux-desktop}.sh \
       "$HOME/.local/bin/craft64-android-"{termux,jq,lua,sqlite3,cmatrix} \
       "$HOME/Applications/icons/craft64-android-termux.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-android-termux.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-android-termux.desktop" \
       "$HOME/Desktop/Android-Termux.desktop"
```
