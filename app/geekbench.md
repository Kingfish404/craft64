# Geekbench 6

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `aarch64` ELF |
| Upstream source | `https://cdn.geekbench.com/` (`Geekbench-*-LinuxARMPreview.tar.gz`) |
| Install path | `$HOME/Applications/geekbench6/` |
| CLI launcher | `craft64 app run geekbench6 -- --sysinfo` |
| Desktop icon | `Geekbench 6` (`ui: "terminal"` -> `Terminal=true`) |

## Setup

Install locally or deploy to an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/apps/setup-closed-suite.sh --app geekbench
```

## Declarative Manifest (`$HOME/Applications/geekbench6/app.json`)

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "geekbench6",
	"name": "Geekbench 6",
	"domain": "linux",
	"ui": "terminal",
	"exec": "dist/geekbench_aarch64",
	"icon": "icon.png",
	"categories": ["System"]
}
```

## Launch & Verification

Double-click **Geekbench 6** on the desktop (opens in a terminal via `Terminal=true`), or run directly in the foreground terminal with full TTY/signal/exit-code passthrough:

```sh
craft64 app run geekbench6 -- --sysinfo
craft64 app run geekbench6 -- --cpu
```

## Cleanup

```sh
craft64 app quit geekbench6
craft64 app unregister geekbench6
rm -rf "$HOME/Applications/geekbench6"
```
