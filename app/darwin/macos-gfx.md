# Apple Silicon `arm64e` Graphical Showcase (macOS Mach-O)

Runs an Apple Silicon `arm64e` macOS Mach-O graphical binary (compiled with `--target=arm64e-apple-macos14`, exercising `pacibsp`/`retab` PAC prologues/epilogues and NEON) under `craft64 --desktop`, presenting rendered RGBA frames to a host X11 window on RV64 Linux desktops.

## 1. Binary Acquisition

Source lives in [darwin_gfx.c](../../tools/darwin/apps/darwin_gfx.c). Build and deploy with [setup-env.sh](../../tools/darwin/setup-env.sh):

```sh
RV64_HOST=<user@rv64-host> ./tools/darwin/setup-env.sh
```

## 2. Dependencies & Requirements

- Host RV64 libraries: `libX11.so.6` (and optional `libXext.so.6` for MIT-SHM fast blitting), dynamically loaded at runtime via `dlopen`.
- Active X11 display (`DISPLAY=:0` on `Xwayland`/`Xorg` or VNC/Xvfb). When `DISPLAY` is unset, presentation succeeds as a headless no-op while still executing the full rendering and pixel verification loop on the RV64 JIT.

## 3. Running via `craft64 shell darwin`

`setup-env.sh` installs `$HOME/Applications/darwin/macos-gfx` directly with zero wrapper scripts. Launch it via `craft64 shell darwin --gui`:

```sh
craft64 shell darwin --gui -- macos-gfx
```

## 4. Desktop Registration

`setup-env.sh` installs:

- Icon: `$HOME/Applications/icons/craft64-darwin-gfx.png` and `${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-darwin-gfx.png`
- Entry: `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-darwin-gfx.desktop` (`Exec=$HOME/.local/bin/craft64 shell darwin --gui -- macos-gfx`)

For desktop shortcuts under `$HOME/Desktop/` on LXQt/`pcmanfm-qt`, apply GVFS trust metadata as documented in [app/README.md](../README.md).

## 5. Verification

```sh
DISPLAY="${DISPLAY:-:0}" craft64 shell darwin --gui -- macos-gfx
```

Expected output:

```text
DARWIN_ARM64E_GFX_OK frames=30 size=480x320
```

## 6. Clean Termination & Known Pitfalls

- The showcase renders 30 animated frames (480x320 RGBA), verifies center emblem pixels, unmaps the 16 KiB-aligned framebuffer, destroys its host X11 window cleanly, and exits with status `0`.
- For non-interactive or SSH-only benchmarks without a display server, run `DISPLAY= craft64 shell darwin -- macos-gfx`.
