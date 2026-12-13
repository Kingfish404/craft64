# REAPER

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `aarch64` ELF |
| Upstream source | `https://www.reaper.fm/` (`reaper*_linux_aarch64.tar.xz`) |
| Install path | `$HOME/Applications/reaper/` |
| CLI launcher | `craft64-reaper` |
| Desktop icon | `REAPER` (`$HOME/Desktop/REAPER.desktop`) |

## Setup

Install locally or deploy to an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app reaper
```

## Launch & Verification

Double-click **REAPER** on the desktop, or launch from a terminal:

```sh
craft64-reaper
```

## Cleanup

```sh
rm -rf "$HOME/Applications/reaper" \
       "$HOME/.local/bin/craft64-reaper" \
       "$HOME/Applications/icons/craft64-reaper.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/256x256/apps/craft64-reaper.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-reaper.desktop" \
       "$HOME/Desktop/REAPER.desktop"
```
