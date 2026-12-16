# Homebrew for macOS Apple Silicon (`craft64 shell darwin`)

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | macOS `arm64` Mach-O (`LC_DYLD_CHAINED_FIXUPS` + `/usr/lib/libSystem.B.dylib` + `/usr/lib/libncurses.5.4.dylib`) |
| Upstream source | Unmodified upstream `Homebrew/brew` + official GHCR `arm64_sequoia` bottles |
| Install prefix | `$HOME/.brew-macos` (standard upstream Homebrew layout: `bin/`, `Cellar/`, `opt/`, `Library/`, `libexec/`, `shims/`) |
| Entrypoint | `craft64 shell darwin` (`craft64 shell darwin brew ...`, `craft64 shell darwin <cmd>`, or interactive `craft64 shell darwin`) |
| Desktop entries | `Homebrew macOS` (`macOS-Homebrew.desktop`), `Tetris` (`Tetris.desktop`) |

## What It Demonstrates

- Running **unmodified upstream `Homebrew/brew`** directly for macOS Apple Silicon (`arm64_sequoia`) bottles, producing identical CLI UX and output to Linux Homebrew (`brew --version`, `brew config`, `brew search`, `brew info`, `brew deps`, `brew fetch`, `brew install`, `brew list`, `brew uninstall`).
- Zero modifications to upstream `Homebrew/brew` source and zero binary modifications to downloaded macOS `arm64` Mach-O bottles.
- **Route A (current)**: executes unmodified upstream `Homebrew/brew` with `HOMEBREW_SIMULATE_MACOS_ON_LINUX=1` (via `arm64_linux` Portable Ruby under `craft64`), fetches genuine `arm64_sequoia` bottles with `brew fetch --os=sequoia --arch=arm`, and pours/links them directly into `$HOME/.brew-macos/Cellar/`.
- **Route B ready**: uses the standard upstream `$HOME/.brew-macos` prefix and exposes `CRAFT64_MACOS_BREW_RUNTIME=auto|linux-ruby|darwin-ruby` so native macOS `arm64` Portable Ruby can drop into `$HOME/.brew-macos/Library/Homebrew/vendor/portable-ruby-darwin/` without relocating `Cellar/`.
- Built-in zero-dependency Darwin `libSystem.B.dylib` and `libncurses.5.4.dylib` runtime supporting interactive TTY/curses games (`vitetris`, `cmatrix`, `tty-clock`, `sl`, `ninvaders`) and CLI tools (`figlet`, `tree`, `quickjs`).

## Setup

Install locally:

```sh
./tools/darwin/setup-homebrew.sh
```

Or deploy directly to a remote RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/darwin/setup-homebrew.sh
```

## Usage & Verification

```sh
# Enter interactive Darwin shell (with $HOME/.brew-macos/shims on PATH):
craft64 shell darwin

# Or run one-shot commands directly via craft64 shell darwin:
craft64 shell darwin brew --version
craft64 shell darwin brew search game
craft64 shell darwin brew info sl
craft64 shell darwin brew install sl
craft64 shell darwin sl
craft64 shell darwin brew list

# Pre-installed Apple Silicon bottles (poured into $HOME/.brew-macos/Cellar)
craft64 shell darwin figlet "CRaft64"
craft64 shell darwin tree -L 1 "$HOME/.brew-macos/Cellar"
craft64 shell darwin qjs -e 'console.log("QuickJS arm64_sequoia:", [1,2,3,4,5].reduce((a,b)=>a+b,0), Math.PI.toFixed(6))'
craft64 shell darwin tetris
craft64 shell darwin cmatrix
craft64 shell darwin tty-clock -c -s -C 6
```

## Desktop Integration

`setup-homebrew.sh` installs `Homebrew macOS` (`$HOME/Desktop/macOS-Homebrew.desktop`) and `Tetris` (`$HOME/Desktop/Tetris.desktop`). Both launch via `craft64 shell darwin`, which puts `brew` and every installed Apple Silicon command shim in `$HOME/.brew-macos/shims/` onto `PATH` without polluting `$HOME/.local/bin/`.

## Cleanup

```sh
rm -rf "$HOME/.brew-macos" \
       "$HOME/Applications/icons/craft64-macos-"{homebrew,tetris}.png \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-macos-"{homebrew,tetris}.png \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-macos-"{homebrew,tetris}.desktop \
       "$HOME/Desktop/macOS-Homebrew.desktop" "$HOME/Desktop/Tetris.desktop"
```
