# Sublime Text 4

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `arm64` ELF |
| Upstream source | `https://download.sublimetext.com/` (`sublime-text_build-*_arm64.deb`) |
| Install path | `$HOME/Applications/sublime-text/` |
| CLI launcher | `craft64-sublime-text` |
| Desktop icon | `Sublime Text` (`$HOME/Desktop/Sublime-Text.desktop`) |

## Setup

Install locally or deploy to an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app sublime
```

## Launch & Verification

Double-click **Sublime Text** on the desktop, or launch from a terminal:

```sh
craft64-sublime-text --version
craft64-sublime-text
```

The launcher sets `GDK_BACKEND=x11` and `GDK_RENDERING=image` so GTK3 composes frames on a client-side Cairo image surface rather than server-side X11/glamor pixmaps, preventing partial-damage white flashes in the editor canvas under Xwayland.

## Cleanup

```sh
rm -rf "$HOME/Applications/sublime-text" \
       "$HOME/.local/bin/craft64-sublime-text" \
       "$HOME/Applications/icons/craft64-sublime-text.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/256x256/apps/craft64-sublime-text.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-sublime-text.desktop" \
       "$HOME/Desktop/Sublime-Text.desktop"
```
