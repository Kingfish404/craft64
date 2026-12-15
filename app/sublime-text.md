# Sublime Text 4

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `arm64` ELF |
| Upstream source | `https://download.sublimetext.com/` (`sublime-text_build-*_arm64.deb`) |
| Install path | `$HOME/Applications/sublime-text/` |
| CLI launcher | `craft64 app run sublime-text` |
| Desktop icon | `Sublime Text` (registered via `craft64 app register`) |

## Setup

Install locally or deploy to an RV64 host (or let your AI Agent download the official ARM64 `.deb`, extract `opt/sublime_text`, write `app.json`, and run `craft64 app register`):

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app sublime
```

## Declarative Manifest (`$HOME/Applications/sublime-text/app.json`)

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "sublime-text",
	"name": "Sublime Text",
	"domain": "linux",
	"exec": "sublime_text/sublime_text",
	"args": ["-w"],
	"gpu": ["sw"],
	"env": {
		"GDK_BACKEND": "x11",
		"GDK_RENDERING": "image"
	},
	"icon": "sublime_text/Icon/256x256/sublime-text.png",
	"categories": ["Development"]
}
```

## Launch & Verification

Double-click **Sublime Text** on the desktop, or launch from a terminal:

```sh
craft64 app run sublime-text -- --version
craft64 app run sublime-text
```

Setting `GDK_BACKEND=x11` and `GDK_RENDERING=image` ensures GTK3 composes frames on a client-side Cairo image surface rather than server-side X11/glamor pixmaps, preventing partial-damage white flashes in the editor canvas under Xwayland.

## Cleanup

User configuration (`$HOME/.config/sublime-text`) is preserved:

```sh
craft64 app quit sublime-text
craft64 app unregister sublime-text
rm -rf "$HOME/Applications/sublime-text"
```
