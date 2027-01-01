# Darling (macOS ARM64 GUI / AppKit) Setup & Configuration Guide

Runbook for deploying, configuring, and running **upstream Darling (`host-arm64` + universal `arm64` Mach-O frameworks)** in userspace (`DARLING_NONROOT=1`) on RV64 Linux hosts via `craft64 --desktop` to run Apple Silicon (`arm64`) macOS Cocoa / AppKit GUI applications.

## 1. Compatibility & Runtime Notes

- **Zero kernel module & zero root required**: Upstream Darling runs `darlingserver` and `mldr` completely in userspace with `DARLING_NONROOT=1` (no Linux kernel module, no setuid, no overlayfs, and no user namespaces required).
- **CRaft64 Linux AArch64 ABI support**: CRaft64 `--desktop` natively supports cross-process `process_vm_readv` / `process_vm_writev` (including untouched high-VA sparse extents used by `darlingserver` Mach IPC / procmem), `SIGCHLD` `SA_NOCLDWAIT` auto-reaping (`shellspawn`), Linux `MAP_GROWSDOWN` downward stack expansion below the Darwin commpage (`0x0000000fffffc000`), `AF_UNIX` `/proc/self/fd/<fd>/...` socket path translation (`shellspawn.sock`), and AArch64 PAC `prctl` controls (`PR_PAC_RESET_KEYS`, `PR_PAC_SET_ENABLED_KEYS`, `PR_PAC_GET_ENABLED_KEYS`).
- **Sv39 Direct-VA tuning (`CRAFT64_VA_LIMIT=4t`)**: Recent upstream Darling `dyld` probes a 4-32 TiB `DarlingDylibArena` before falling back to a 12 GiB arena. On RV64 `Sv39` hosts (64 GiB Direct-VA aperture), exporting `CRAFT64_VA_LIMIT=4t` rejects 4-32 TiB probes so `dyld` places macOS frameworks inside Direct-VA while still allowing the Darwin commpage and `0x10_0000_0000` stack mappings, cutting boot/launch latency and idle memory significantly.
- **Graphics thunks (`CRAFT64_GRAPHICS_THUNKS=0`)**: macOS `OpenGL.framework` requires Desktop OpenGL rather than GLES-only host EGL drivers; keep `CRAFT64_GRAPHICS_THUNKS=0` so Darling uses guest Mesa/OpenGL cleanly.
- **X11 / Xwayland display backend**: Force X11 (`DISPLAY="${DISPLAY:-:0}"`, `XDG_SESSION_TYPE=x11`, `unset WAYLAND_DISPLAY`) so Darling's `CGSWindowX11` presents Cocoa windows reliably on X11 and Wayland/Xwayland compositors.
- **Minimal Fontconfig (`FONTCONFIG_FILE`)**: Always supply a dedicated minimal `fonts.conf` pointing only to Darling's `$DPREFIX/System/Library/Fonts` and `/usr/share/fonts/truetype/dejavu`. Without it, `CoreText` / `libfreetype` scans all host system fonts (including large CJK `.ttc` collections) synchronously on the UI thread, delaying first-frame paint by minutes.
- **File descriptor limit (`ulimit -n 65536`)**: macOS GUI applications load hundreds of Mach-O frameworks and `.dylib` files; raise soft `RLIMIT_NOFILE` before starting `darlingserver` to avoid `Too many open files` (`EMFILE`) during `mmap`.
- **Guest rootfs libraries**: Uses `$HOME/Applications/desktop-rootfs` plus the ARM64 X11/OpenGL/SVG/GIF runtime libraries (`libglu1-mesa`, `libopengl0`, `librsvg2-2`, `libgif7`, `libxkbfile1`).

## 2. Directory Layout

Keep the ARM64 Darling runtime, non-root Darwin prefix, fontconfig file, and helper scripts self-contained under `$HOME/Applications/darling/` (never install ARM64 payloads into host `/usr`):

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| Relocatable Darling runtime | `$HOME/Applications/darling/darling-dist/` | Unpacked `host-arm64` ELF binaries (`bin/darling`, `bin/darlingserver`, `libexec/darling/mldr`) + `macho` macOS framework root (`libexec/darling/`). |
| Non-root Darwin prefix (`DPREFIX`) | `$HOME/Applications/darling/prefix/` | User-owned Darwin rootfs (`Applications/`, `System/`, `Users/`, `var/`). |
| Minimal Fontconfig XML | `$HOME/Applications/darling/fonts.conf` | Limits `libfontconfig` to Darling's macOS fonts + DejaVu for fast first-frame rendering. |
| Shared launch & cleanup helpers | `$HOME/Applications/darling/bin/` | `darling-launch.sh` and `darling-cleanup.sh`, invoked by registered `app.json` wrappers. |

## 3. Obtaining Darling (`host-arm64` + `macho`) & Rootfs Dependencies

### 3.1 Unpack Upstream Darling Nightly Archives

Download the matching `host-arm64.tar.xz` and `macho.tar.xz` archives from the official Darling nightly release storage (`darlinghq/darling`), then unpack both into `$HOME/Applications/darling/darling-dist/`:

```sh
mkdir -p "$HOME/Applications/darling/darling-dist" "$HOME/Applications/darling/bin"

# Unpack host-arm64 (aarch64 Linux ELF binaries) and macho (universal arm64 macOS frameworks)
tar -xf darling-*-host-arm64.tar.xz -C "$HOME/Applications/darling/darling-dist" --strip-components=3
tar -xf darling-*-macho.tar.xz -C "$HOME/Applications/darling/darling-dist" --strip-components=3
```

### 3.2 Add Missing ARM64 Desktop Rootfs Libraries

Ensure `$HOME/Applications/desktop-rootfs/usr/lib/aarch64-linux-gnu/` provides the extra shared libraries dynamically loaded by Darling's AppKit/CoreGraphics/OpenGL bridges (`libGLU.so.1`, `libOpenGL.so.0`, `librsvg-2.so.2`, `libgif.so.7`, `libxkbfile.so.1`). On a Debian/Ubuntu `arm64` mirror, extract the corresponding `.deb` packages (`libglu1-mesa`, `libopengl0`, `librsvg2-2`, `libgif7`, `libxkbfile1`) into `$HOME/Applications/desktop-rootfs/` via `dpkg-deb -x`.

## 4. Initializing the Prefix & Running macOS GUI Applications

### 4.1 Create Minimal Fontconfig & Shared Helpers

```sh
cat > "$HOME/Applications/darling/fonts.conf" <<EOF
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
	<dir>$HOME/Applications/darling/prefix/System/Library/Fonts</dir>
	<dir>/usr/share/fonts/truetype/dejavu</dir>
	<cachedir>$HOME/.cache/darling-fontconfig</cachedir>
</fontconfig>
EOF
```

Create `$HOME/Applications/darling/bin/darling-launch.sh`:

```sh
#!/usr/bin/env bash
set -euo pipefail
APP_BIN="$1"
shift

DARLING_ROOT="$HOME/Applications/darling"
C64="${CRAFT64_BIN:-$HOME/.local/bin/craft64}"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"

export DARLING_NONROOT=1
export DPREFIX="${DPREFIX:-$DARLING_ROOT/prefix}"
export CRAFT64_VA_LIMIT="${CRAFT64_VA_LIMIT:-4t}"
export CRAFT64_GRAPHICS_THUNKS="${CRAFT64_GRAPHICS_THUNKS:-0}"
export FONTCONFIG_FILE="${FONTCONFIG_FILE:-$DARLING_ROOT/fonts.conf}"
export DISPLAY="${DISPLAY:-:0}"
export XDG_SESSION_TYPE=x11
unset WAYLAND_DISPLAY
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
	export XAUTHORITY="$HOME/.Xauthority"
fi
if [ -S "${VTEST_SOCKET_NAME:-/tmp/.virgl_test}" ]; then
	export GALLIUM_DRIVER="${GALLIUM_DRIVER:-virpipe}"
	export VTEST_SOCKET_NAME="${VTEST_SOCKET_NAME:-/tmp/.virgl_test}"
fi

ulimit -n 65536 2>/dev/null || true

exec "$C64" --desktop --rootfs "$ROOTFS" -- \
	"$DARLING_ROOT/darling-dist/bin/darling" shell "$APP_BIN" "$@"
```

### 4.2 Bootstrap the Non-Root Prefix & Verify macOS Shell

```sh
chmod +x "$HOME/Applications/darling/bin/darling-launch.sh"

# First invocation initializes $HOME/Applications/darling/prefix/ and boots launchd
"$HOME/Applications/darling/bin/darling-launch.sh" /usr/bin/uname -a
# Expected: Darwin ... arm64

# Launch bundled Apple Silicon macOS TextEdit.app
"$HOME/Applications/darling/bin/darling-launch.sh" \
	/Applications/TextEdit.app/Contents/MacOS/TextEdit
```

### 4.3 Installing Third-Party Apple Silicon (`.app` / `.zip` / `.dmg`) Bundles

Extract `.zip` archives directly with `unzip`, or extract `.dmg` disk images with `7z x` / `dmg2img`, and copy the resulting `*.app` bundle into `$HOME/Applications/darling/prefix/Applications/`.

For **Sublime Text 4 (macOS)**: configure `"hardware_acceleration": "none"` in `$DPREFIX/Users/$USER/Library/Application Support/Sublime Text/Packages/User/Preferences.sublime-settings` because Darling's GLX/OpenGL bridge does not expose OpenGL 4.1 contexts.

## 5. Verified macOS ARM64 GUI Application Compatibility

| Application | Binary Slice | Status | Notes |
| --- | --- | --- | --- |
| **TextEdit.app** (bundled) | `arm64` | Working | Full Cocoa window, menu bar, text rendering, and idle event loop. |
| **Sublime Text 4** (macOS) | Universal (`arm64`) | Working | Full Cocoa UI, tabs, status bar, and menus with `"hardware_acceleration": "none"`. Note: `plugin_host-3.14` (`libpython3.14.dylib` / `mimalloc`) uses Apple-private `MRS TPIDRRO_EL0` inline assembly which is zero on Linux AArch64 (upstream Darling limitation); the main editor and `plugin_host-3.3` work normally. |
| **VLC 3.x** (macOS) | `arm64` | Working | Loads macOS VLC plugins and renders Cocoa playback controls (requires `ulimit -n 65536`). |
| **Typora** (macOS 12+) | Universal (`arm64`) | Not yet supported in upstream Darling | Requires macOS 12+ `PDFKit` (`_PDFDocumentProducerAttribute`), SF Symbols, and modern `WKWebView` / AppKit APIs not yet implemented in Darling's frameworks. |

## 6. Desktop Integration (`app.json`)

Register each Darling-hosted macOS GUI application under `$HOME/Applications/<id>/` with a `launch.sh` calling `darling-launch.sh`, a `cleanup.sh` hook (`killall -TERM <process>` inside Darling, or `darling shutdown` to stop the container), an extracted `icon.png` (from the `.app`'s `*.icns` `ic08` PNG chunk), and an `app.json` manifest:

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "darling-textedit",
	"name": "TextEdit (macOS)",
	"domain": "linux",
	"launcher": "launch.sh",
	"hooks": {
		"post_quit": "cleanup.sh"
	},
	"env": {
		"CRAFT64_VA_LIMIT": "4t",
		"CRAFT64_GRAPHICS_THUNKS": "0"
	},
	"icon": "icon.png",
	"wm_class": "TextEdit",
	"categories": [
		"Utility",
		"TextEditor"
	]
}
```

Avoid `"gpu": ["sw"]` in `app.json` for Darling X11/Cocoa apps (it forces guest ARM64 `llvmpipe` LLVM shader compilation during EGL probing).

Validate, register, and test with the standard lifecycle:

```sh
craft64 app validate "$HOME/Applications/darling-textedit"
craft64 app register "$HOME/Applications/darling-textedit"
craft64 app run darling-textedit --dry-run
craft64 app run darling-textedit
craft64 app quit darling-textedit
```

To shut down the background Darling container cleanly when finished:

```sh
DARLING_NONROOT=1 DPREFIX="$HOME/Applications/darling/prefix" \
	craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- \
	"$HOME/Applications/darling/darling-dist/bin/darling" shutdown
```
