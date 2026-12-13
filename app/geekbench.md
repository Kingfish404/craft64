# Geekbench 6

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `aarch64` ELF |
| Upstream source | `https://cdn.geekbench.com/` (`Geekbench-*-LinuxARMPreview.tar.gz`) |
| Install path | `$HOME/Applications/geekbench6/` |
| CLI launcher | `craft64-geekbench6` |
| Desktop icon | `Geekbench 6` (`$HOME/Desktop/Geekbench-6.desktop`) |

## Setup

Install locally or deploy to an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app geekbench
```

## Launch & Verification

Double-click **Geekbench 6** on the desktop, or run from a terminal:

```sh
craft64-geekbench6 --sysinfo
craft64-geekbench6 --cpu
```

## Cleanup

```sh
rm -rf "$HOME/Applications/geekbench6" \
       "$HOME/.local/bin/craft64-geekbench6" \
       "$HOME/Applications/icons/craft64-geekbench6.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-geekbench6.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-geekbench6.desktop" \
       "$HOME/Desktop/Geekbench-6.desktop"
```
