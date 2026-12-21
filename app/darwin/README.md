# Darwin (Apple Silicon macOS & iOS) Applications

This directory provides reproducible runbooks for building, deploying, and running Apple Silicon (`arm64` / `arm64e` / Fat Universal) macOS and iOS Mach-O binaries directly under `craft64` on RV64 Linux hosts.

`craft64` automatically detects 64-bit ARM64 thin Mach-O and Fat/Universal Mach-O files and routes them into the Darwin runtime (`16 KiB` logical pages, `MAP_JIT` strict W^X, commpage at `0x0000000fffffc000`, `tpidrro_el0` inline RV64 JIT lowering, Stage 2 `arm64e` PAC stripping, `LC_DYLD_CHAINED_FIXUPS` binding for `libSystem.B.dylib` / `libncurses.5.4.dylib`, and `svc #0x80` BSD/Mach/MD dispatch).

See individual `*.md` files in this directory for per-application setup and verification instructions:

- [macos-cli.md](macos-cli.md) - Direct standalone Apple Silicon Mach-O CLI binaries.
- [macos-gfx.md](macos-gfx.md) - Direct standalone Apple Silicon Mach-O graphical demo (`libSystem` + Wayland/X11 bridge).
- [homebrew-cli.md](homebrew-cli.md) - Upstream Apple Silicon Homebrew (`arm64_sequoia`) CLI bottles.
- [darling-gui.md](darling-gui.md) - Upstream Darling (`host-arm64` + `macho`, `DARLING_NONROOT=1`) userspace macOS Cocoa/AppKit GUI applications (TextEdit, Sublime Text, VLC) via `craft64 --desktop`.

## One-Command Provisioning

From a workstation with `clang`, `ld64.lld`, and `llvm-lipo` installed:

```sh
# Deploy standalone Darwin Mach-O environment & graphical demo:
RV64_HOST=<user@rv64-host> ./tools/darwin/setup.sh env

# Provision upstream Homebrew for Apple Silicon (arm64_sequoia) bottles:
RV64_HOST=<user@rv64-host> ./tools/darwin/setup.sh homebrew

# Or run both together:
RV64_HOST=<user@rv64-host> ./tools/darwin/setup.sh all

# Or provision CRaft64 + Android + Darwin together and verify on hardware:
RV64_HOST=<user@rv64-host> ./tools/rv64/setup-cross-env.sh --verify
```

## Directory Layout

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| Standalone Mach-O binaries | `$HOME/Applications/darwin/` | Standalone `arm64`/`arm64e`/Universal Mach-O executables (zero wrapper scripts; invoked via `craft64 shell darwin`). |
| Darling macOS GUI runtime | `$HOME/Applications/darling/` | Upstream Darling (`host-arm64` + `macho`) userspace `DARLING_NONROOT=1` runtime (`darling-dist/`, `prefix/`, `fonts.conf`, `bin/`). |
| macOS Homebrew prefix | `$HOME/.brew-macos/` | Standard upstream `Homebrew/brew` layout (`bin/`, `Cellar/`, `opt/`, `Library/`, `shims/`) for `arm64_sequoia` bottles; `/opt/homebrew` paths map natively to `CRAFT64_DARWIN_PREFIX` inside `craft64`. |
| CLI entrypoints | `craft64 shell darwin` | Managed Darwin shell (`CRAFT64_DARWIN_PREFIX`, direct Mach-O execution, `--gui`/`--terminal` desktop flags). Optional `binfmt_misc` dispatch: `sudo craft64 binfmt register --darwin`. |
| Desktop registration | `${XDG_DATA_HOME:-$HOME/.local/share}/applications/` | Uses absolute `Exec=` and `Icon=` paths and GVFS trust metadata on `$HOME/Desktop/*.desktop`. |
