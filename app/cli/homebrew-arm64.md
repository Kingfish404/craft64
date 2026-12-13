# Homebrew for ARM64 Linux

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `arm64` ELF (`arm64_linux` Homebrew + Portable Ruby) |
| Upstream source | `https://github.com/Homebrew/brew` + Ubuntu 24.04 `arm64` CLI overlay |
| Install path | `$HOME/.brew/` (short prefix <= 26 chars for pre-built `arm64_linux` bottle relocation, zero `root`/`sudo` required) |
| Launchers | `craft64-brew`, `craft64-brew-run` |
| Desktop entry | `Homebrew Linux` (`Homebrew-Linux.desktop`) |

## Overview

- Runs upstream Homebrew for ARM64 Linux (`arm64_linux`) with Portable Ruby under `craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs"`.
- Installs `arm64_linux` bottles via `craft64-brew install <formula>` with automatic shim generation in `$HOME/.brew/shims/` and execution via `craft64-brew-run <cmd>` or inside the `Homebrew Linux` interactive shell.

## Setup

Provision the Ubuntu 24.04 ARM64 CLI tools into `desktop-rootfs`, install Homebrew + official `arm64_linux` Portable Ruby, and verify on an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/linux/setup-homebrew-arm64.sh
```

## Usage

```sh
craft64-brew --version
craft64-brew search jq
craft64-brew install hello
craft64-brew-run hello
craft64-brew install figlet
craft64-brew-run figlet "Linux Brew"
```

## Desktop Integration

`setup-homebrew-arm64.sh` installs a `128x128` icon (`craft64-linux-homebrew.png`), `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-linux-homebrew.desktop`, and `$HOME/Desktop/Homebrew-Linux.desktop` (`Name=Homebrew Linux`). Opening the terminal puts `brew` and every installed ARM64 Linux formula shim directly on `PATH`.

## Cleanup

```sh
rm -rf "$HOME/.brew" \
       "$HOME/.local/bin/craft64-brew" \
       "$HOME/.local/bin/craft64-brew-run" \
       "$HOME/Applications/icons/craft64-linux-homebrew.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-linux-homebrew.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-linux-homebrew.desktop" \
       "$HOME/Desktop/Homebrew-Linux.desktop"
```
