# REAPER

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `aarch64` ELF |
| Upstream source | `https://www.reaper.fm/` (`reaper*_linux_aarch64.tar.xz`) |
| Install path | `$HOME/Applications/reaper/` |
| CLI launcher | `craft64 app run reaper` |
| Desktop icon | `REAPER` (registered via `craft64 app register`) |

## Setup

Install locally or deploy to an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app reaper
```

## Declarative Manifest (`$HOME/Applications/reaper/app.json`)

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "reaper",
	"name": "REAPER",
	"domain": "linux",
	"exec": "REAPER/reaper",
	"gpu": ["sw"],
	"ld_library_path": ["REAPER"],
	"env": {
		"GDK_BACKEND": "x11"
	},
	"icon": "REAPER/Resources/main.png",
	"categories": ["AudioVideo"]
}
```

## Launch & Verification

Double-click **REAPER** on the desktop, or launch from a terminal:

```sh
craft64 app run reaper
```

## Cleanup

User configuration (`$HOME/.config/REAPER`) is preserved:

```sh
craft64 app quit reaper
craft64 app unregister reaper
rm -rf "$HOME/Applications/reaper"
```
