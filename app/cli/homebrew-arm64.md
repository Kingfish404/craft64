# Homebrew for ARM64 Linux

## Application Summary

| Field | Value |
| --- | --- |
| Guest ABI | Linux `arm64` ELF (`arm64_linux` Homebrew + Portable Ruby) |
| Upstream source | `https://github.com/Homebrew/brew` + Ubuntu 24.04 `arm64` CLI overlay |
| Install path | `$HOME/.brew/` (short prefix <= 26 chars for pre-built `arm64_linux` bottle relocation, zero `root`/`sudo` required) |
| Entrypoint | `craft64 shell` (`craft64 shell brew ...`, `craft64 shell <cmd>`, or interactive `craft64 shell`) |
| Desktop entry | `Homebrew Linux` (`Homebrew-Linux.desktop`) |

## Overview

- Runs upstream Homebrew for ARM64 Linux (`arm64_linux`) with Portable Ruby inside `craft64 shell` (backed by `craft64 --desktop --rootfs "$HOME/Applications/desktop-rootfs"`).
- Installs unmodified `arm64_linux` bottles via `craft64 shell brew install <formula>`; installed commands in `$HOME/.brew/bin/` run directly inside `craft64 shell` or transparently via `binfmt_misc` (with cross-host/rootfs `PT_INTERP` symlink resolution).

## Setup

Provision the Ubuntu 24.04 ARM64 CLI tools into `desktop-rootfs`, install Homebrew + official `arm64_linux` Portable Ruby, and verify on an RV64 host:

```sh
RV64_HOST=<user@rv64-host> ./tools/linux/setup-homebrew-arm64.sh
```

## Usage

```sh
# Enter interactive ARM64 Linux shell (with $HOME/.brew/bin on PATH):
craft64 shell

# Or invoke commands directly from the host shell:
craft64 shell brew --version
craft64 shell brew search jq
craft64 shell brew install hello
craft64 shell hello
craft64 shell brew install figlet
craft64 shell figlet "Linux Brew"
```

## Desktop Integration

`setup-homebrew-arm64.sh` installs a `128x128` icon (`craft64-linux-homebrew.png`), `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-linux-homebrew.desktop`, and `$HOME/Desktop/Homebrew-Linux.desktop` (`Name=Homebrew Linux`). Opening the terminal launches `craft64 shell` with `brew` and every installed ARM64 Linux formula directly on `PATH`.

## Cleanup

```sh
rm -rf "$HOME/.brew" \
       "$HOME/Applications/icons/craft64-linux-homebrew.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps/craft64-linux-homebrew.png" \
       "${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-linux-homebrew.desktop" \
       "$HOME/Desktop/Homebrew-Linux.desktop"
```
