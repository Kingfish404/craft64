# Wine (Windows on ARM64 / WoA) Setup & Configuration Guide

Runbook for deploying, configuring, running, and tuning **upstream Wine (`--enable-archs=aarch64`)** on RV64 Linux hosts via `craft64` to execute native **Windows on ARM64 (WoA PE32+ AArch64)** CLI and GUI applications.

## 1. Compatibility & Runtime Notes

- **Zero Wine source patches required**: CRaft64 implements single-authority `MAP_PRIVATE` regular-file copy-on-write (including `MADV_DONTNEED` reload and exact past-EOF `SIGBUS`/`BUS_ADRERR`), exact AArch64 `ESR_MAGIC` / `BRK` / SVE `rt_sigreturn` signal ABI, and PE `.text` `static_code` caching for Shared RX and `/dev/shm` translation reuse.
- **Guest rootfs**: Uses the shared ARM64 desktop rootfs (`$HOME/Applications/desktop-rootfs`) for glibc, X11/XCB, FreeType, Fontconfig, ALSA/PulseAudio, and Mesa/Vulkan client libraries.
- **Direct-VA performance tuning (`CRAFT64_APERTURE_LIMIT=1`)**: By default, 64-bit Wine probes `mmap` downward from 128 TiB and places PE images, stacks, and heaps above CRaft64's Direct-VA aperture (`> 64 GiB` on `Sv39` hosts), routing every PE memory access through `hi_tlb`. Exporting `CRAFT64_APERTURE_LIMIT=1` caps `--desktop` `mmap` limits to the host Direct-VA aperture so unmodified upstream Wine automatically keeps PE images, stacks, and heaps inside Direct-VA (typically delivering **2x-9x** higher throughput on memory-intensive WoA workloads such as 7-Zip ARM64 and Python ARM64). Omit `CRAFT64_APERTURE_LIMIT=1` only for applications that explicitly require virtual address reservations larger than the Direct-VA aperture.

## 2. Directory Layout

Keep the ARM64 Wine distribution, Wine prefixes, and Windows applications self-contained under `$HOME/Applications/wine/` (never install ARM64 Wine binaries into host `/usr`):

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| ARM64 Wine install prefix | `$HOME/Applications/wine/wine-dist/` | Contains `bin/wine`, `bin/wineserver`, `lib/wine/aarch64-unix/`, and `lib/wine/aarch64-windows/`. |
| Default Wine prefix (`WINEPREFIX`) | `$HOME/Applications/wine/prefix/` | Must be owned by the current user (Wine refuses to initialize prefixes inside root-owned `/tmp`). |
| Windows ARM64 applications | `$HOME/Applications/wine/apps/` | Portable WoA ARM64 bundles (e.g., 7-Zip ARM64, Python ARM64 embeddable, Notepad++ ARM64). |

## 3. Obtaining ARM64 Wine

Either unpack an upstream Debian/Ubuntu `arm64` Wine package into `$HOME/Applications/wine/wine-dist/`, or cross-build upstream Wine (`--enable-archs=aarch64`) on an x86-64 workstation using `aarch64-linux-gnu-gcc`, `llvm-mingw` (UCRT `aarch64-w64-mingw32-clang`), and an Ubuntu `arm64` sysroot:

```sh
# Step 1 (workstation): build host wine-tools
mkdir -p build-tools && cd build-tools
../wine/configure --enable-win64
make -j"$(nproc)" __tooldeps__ nls/all

# Step 2 (workstation): cross-build ARM64 Wine (Unix + PE modules)
mkdir -p ../build-arm64 && cd ../build-arm64
../wine/configure \
  --host=aarch64-linux-gnu \
  --with-wine-tools=../build-tools \
  --enable-archs=aarch64 \
  --prefix="$HOME/Applications/wine/wine-dist" \
  --without-xrandr --without-xinerama --without-xcomposite --without-xcursor \
  --without-xfixes --without-xi --without-xrender --without-xshape --without-xshm \
  --without-gstreamer --without-oss --without-pulse --without-alsa \
  --without-dbus --without-krb5 --without-cups --without-sane --without-v4l2 \
  --without-gphoto --without-pcsclite --without-udev --without-usb \
  --without-wayland --without-vulkan --without-opengl \
  --without-netapi --without-pcap --without-pcsclite \
  CC="aarch64-linux-gnu-gcc --sysroot=$SYSROOT" \
  aarch64_CC="aarch64-w64-mingw32-clang"
make -j"$(nproc)"
make install DESTDIR="$STAGING"
```

*(Enable `--with-x`, `--with-freetype`, `--with-fontconfig`, and optionally `--with-opengl` / `--with-vulkan` when the corresponding `arm64` development libraries are present in `$SYSROOT`.)*

Copy the staged `wine-dist/` tree onto the RV64 host at `$HOME/Applications/wine/wine-dist/`.

## 4. Initializing a Prefix & Running WoA Applications

### 4.1 Prefix Initialization & CLI Usage

```sh
export WINE_ROOT="$HOME/Applications/wine"
export WINEPREFIX="$WINE_ROOT/prefix"
export WINE="$WINE_ROOT/wine-dist/bin/wine"
export WINESERVER="$WINE_ROOT/wine-dist/bin/wineserver"
export WINEDEBUG=-all
export CRAFT64_APERTURE_LIMIT=1

# Initialize a fresh Windows on ARM64 prefix
craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- "$WINE" wineboot --init

# Run Windows ARM64 CLI commands or portable executables
craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- "$WINE" cmd /c "echo WOA_OK && set PROCESSOR_ARCHITECTURE"
craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- "$WINE" "$WINE_ROOT/apps/7zip-woa/7z.exe" b 1 -md=21 -mmt1
craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- "$WINE" "$WINE_ROOT/apps/python-woa/python.exe" -c "import platform; print(platform.machine())"
```

### 4.2 Running GUI Applications (X11 / Xwayland / VNC)

Ensure an X11 display or Xwayland session (`DISPLAY="${DISPLAY:-:0}"`) is active, force X11 (`unset WAYLAND_DISPLAY`), and launch the Windows GUI executable:

```sh
export DISPLAY="${DISPLAY:-:0}"
export XDG_SESSION_TYPE=x11
unset WAYLAND_DISPLAY
[ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ] && export XAUTHORITY="$HOME/.Xauthority"

export WINEPREFIX="$HOME/Applications/wine/prefix"
export WINEDEBUG=-all
export CRAFT64_APERTURE_LIMIT=1

craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- \
  "$HOME/Applications/wine/wine-dist/bin/wine" notepad
```

## 5. Desktop Integration (`app.json`)

To manage a Wine-hosted Windows ARM64 GUI application with `craft64 app register` / `run` / `quit`, create a self-contained launcher script `$HOME/Applications/<id>/launch.sh` (invoking `craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- "$HOME/Applications/wine/wine-dist/bin/wine" ...` with `CRAFT64_APERTURE_LIMIT=1`) and a cleanup hook `cleanup.sh` (calling `wineserver -k`), paired with an `app.json` manifest:

<!-- schema: app.json -->
```json
{
  "schema": 1,
  "id": "wine-notepadpp",
  "name": "Notepad++ (Wine ARM64)",
  "domain": "linux",
  "launcher": "launch.sh",
  "hooks": {
    "post_quit": "cleanup.sh"
  },
  "env": {
    "CRAFT64_APERTURE_LIMIT": "1",
    "CRAFT64_GRAPHICS_THUNKS": "0",
    "WINEDEBUG": "-all"
  },
  "wm_class": "notepad++.exe"
}
```

Avoid `"gpu": ["sw"]` for Wine X11/GDI apps (it injects `LIBGL_ALWAYS_SOFTWARE=1` / `GALLIUM_DRIVER=llvmpipe` and triggers slow guest ARM64 LLVM shader initialization during `winex11.drv` startup).

Validate, register, and test with the standard lifecycle:

```sh
craft64 app validate "$HOME/Applications/wine-notepadpp" --json
craft64 app register "$HOME/Applications/wine-notepadpp" --json
craft64 app run wine-notepadpp --dry-run --json
craft64 app run wine-notepadpp
craft64 app quit wine-notepadpp
```

## 6. Verification & Clean Shutdown

1. **CLI smoke check**: Verify `cmd /c "echo WOA_OK"` prints `WOA_OK`, and verify ARM64 PE binaries report `ARM64` (`platform.machine()` / `PROCESSOR_ARCHITECTURE`).
2. **GUI check**: Launch `notepad` or a portable WoA GUI app (such as Notepad++ ARM64) under X11/Xwayland and confirm window rendering, keyboard input, and menu interaction.
3. **Clean shutdown**: Terminate `wineserver` and all background Wine services (`services.exe`, `winedevice.exe`, `plugplay.exe`) cleanly:

```sh
CRAFT64_APERTURE_LIMIT=1 craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs" -- \
  "$HOME/Applications/wine/wine-dist/bin/wineserver" -k
```
