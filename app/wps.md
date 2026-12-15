# WPS Office (ARM64) Setup & Configuration Guide

Runbook for obtaining, installing, configuring, registering, launching, and cleanly terminating Kingsoft WPS Office Linux ARM64 (`wps-office` `12.1.2.x`) under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **WPS Office for Linux (ARM64 / `arm64`)** Debian package from `https://linux.wps.cn/` and save it as `$HOME/Applications/wps/wps-office-arm64.deb`.
   - Verified package: `wps-office` version `12.1.2.29183.AK.preread.sw` (`Architecture: arm64`, `.deb` size ~753 MiB, extracted tree ~3.2 GiB).
2. Extract without `root` into `$HOME/Applications/wps/app/`:
   ```sh
   mkdir -p "$HOME/Applications/wps/app"
   dpkg-deb -x "$HOME/Applications/wps/wps-office-arm64.deb" "$HOME/Applications/wps/app"
   ```
3. Component executables under `$HOME/Applications/wps/app/opt/kingsoft/wps-office/office6/`:
   - `wpsoffice`: Unified WPS Office hub (default when launched without arguments).
   - `wps`: WPS Writer (word processor; default when passed a file argument or `WPS_APP=wps`).
   - `et`: WPS Spreadsheets.
   - `wpp`: WPS Presentation.
   - Background helpers spawned automatically: `wpscloudsvr`, `promecefpluginhost`.

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 ARM64; see [README.md](README.md)).
- Bundled runtime libraries in `$office_dir` and `$office_dir/addons/cef` MUST be prepended to `LD_LIBRARY_PATH` so WPS resolves its bundled Qt/CEF libraries ahead of system packages.
- **`QT_ENABLE_REGEXP_JIT=0` is critical**: Prevents Qt's legacy PCRE/YARR JIT from emitting incompatible self-modifying code paths.

## 3. Declarative Manifest & Registration (`$HOME/Applications/wps/app.json`)

Write `$HOME/Applications/wps/app.json` using multi-component `components` (no custom launcher script required):

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "wps",
	"name": "WPS Office",
	"domain": "linux",
	"default_component": "wpsoffice",
	"default_component_with_args": "wps",
	"component_env": "WPS_APP",
	"components": {
		"wpsoffice": {"exec": "app/opt/kingsoft/wps-office/office6/wpsoffice", "label": "WPS Office"},
		"wps": {"exec": "app/opt/kingsoft/wps-office/office6/wps", "label": "Writer"},
		"et": {"exec": "app/opt/kingsoft/wps-office/office6/et", "label": "Spreadsheets"},
		"wpp": {"exec": "app/opt/kingsoft/wps-office/office6/wpp", "label": "Presentation"}
	},
	"gpu": ["virgl", "thunk", "sw"],
	"ld_library_path": [
		"app/opt/kingsoft/wps-office/office6",
		"app/opt/kingsoft/wps-office/office6/addons/cef"
	],
	"env": {
		"QT_QPA_PLATFORM": "xcb",
		"QT_ENABLE_REGEXP_JIT": "0"
	},
	"mime_types": [
		"application/msword",
		"application/vnd.openxmlformats-officedocument.wordprocessingml.document",
		"application/vnd.ms-excel",
		"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
		"application/vnd.ms-powerpoint",
		"application/vnd.openxmlformats-officedocument.presentationml.presentation",
		"application/pdf"
	],
	"wm_class": "wps",
	"categories": ["Office"],
	"process_match": ["app/opt/kingsoft/wps-office/office6"]
}
```

Validate, register (automatically generates right-click `Writer`, `Spreadsheets`, `Presentation`, `Restart`, and `Quit` desktop actions and Office `MimeType=` associations), and launch:

```sh
craft64 app validate "$HOME/Applications/wps" --json
craft64 app register "$HOME/Applications/wps"
craft64 app run wps                          # Unified WPS Office hub
craft64 app run wps --component wps          # WPS Writer
craft64 app run wps --component et           # WPS Spreadsheets
craft64 app run wps --component wpp          # WPS Presentation
craft64 app run wps -- /path/to/doc.docx     # Opens directly in WPS Writer
```

## 4. First-Run EULA & Configuration

- WPS stores user settings and EULA acceptance in `$HOME/.config/Kingsoft/Office.conf`.
- On a brand-new `HOME`, WPS presents a `524x317` EULA dialog first (~9.0-10.5 s on K3). Once accepted (or with `common\AcceptedEULA=true` in `Office.conf`), `craft64 app run wps --component wps` opens the full `1920x1050` Writer editor directly (~1.87 GiB steady RSS).
- Login is **not** required to create/edit local documents.

## 5. Desktop Registration

- `craft64 app register "$HOME/Applications/wps"` installs `~/.local/share/applications/craft64-wps.desktop` and trusted `~/Desktop/WPS Office.desktop` with `StartupWMClass=wps`, Office document `MimeType=` entries, and auto-generated right-click actions (`WPS Office`, `Writer`, `Spreadsheets`, `Presentation`, `Restart`, `Quit`).

## 6. Clean Termination & Known Pitfalls

- **CRITICAL - Detached Background Daemons**: WPS Office spawns `wpscloudsvr` and `promecefpluginhost` in new process sessions (`setsid`). Closing the editor window (or sending `SIGTERM` only to the main `wps` PID) leaves those daemons running, which can accumulate high CPU and multi-GiB RAM usage if left behind.
- **Always terminate completely with** `craft64 app quit wps` (or right-click titlebar -> `Quit App Completely` / right-click icon -> `Quit WPS Office Completely`), then verify `wps stopped` via `craft64 app status wps`.
