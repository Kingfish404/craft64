# Herdr (ARM64 CLI) Setup & Configuration Guide

Runbook for obtaining, installing, wrapping, verifying, and managing **Herdr** (`https://github.com/herdrdev/herdr`, terminal workspace manager for AI coding agents) on RV64 Linux hosts using the official statically linked ARM64 release (`herdr-linux-aarch64`) under `craft64`.

## 1. Binary Acquisition

Herdr publishes official Linux `aarch64` releases on GitHub (no official `riscv64` release):

- Upstream repository: `https://github.com/herdrdev/herdr`
- Verified release: `v0.9.5`
- Asset: `herdr-linux-aarch64` (26.6 MiB, statically linked AArch64 ELF, musl)
- SHA-256 (`v0.9.5`): `17d7536f2da50859523680ef279dffcac8e4a235f4e46fe8da6c2ec44141897c`

As a single-file CLI binary, install the ARM64 payload into `$HOME/Applications/bin/` (separate from multi-file GUI desktop bundles under `$HOME/Applications/<app>/`) without `root`:

```sh
mkdir -p "$HOME/Applications/bin" "$HOME/.local/bin"
curl -fL --retry 3 \
  "https://github.com/herdrdev/herdr/releases/download/v0.9.5/herdr-linux-aarch64" \
  -o "$HOME/Applications/bin/herdr-linux-aarch64.new"
chmod 755 "$HOME/Applications/bin/herdr-linux-aarch64.new"
mv -f "$HOME/Applications/bin/herdr-linux-aarch64.new" "$HOME/Applications/bin/herdr-linux-aarch64"
```

## 2. Dependencies & Rootfs Requirements

- **Guest rootfs**: None required (`herdr-linux-aarch64` is statically linked with musl and has no `DT_NEEDED` shared-library dependencies). The wrapper defaults to `CRAFT64_ROOTFS=off` so `craft64` does not auto-bind `$HOME/Applications/desktop-rootfs`, ensuring spawned shells inside Herdr panes execute the host's native RV64 `$SHELL` (`/bin/bash`, `/bin/zsh`, etc.) directly without double translation.
- **CRaft64 runtime**: Requires `craft64` with full Linux compatibility mode (default in CLI) and 32-bit `ioctl` command truncation + PTY `ioctl` support (`TIOCGPTN`, `TIOCSPTLCK`, `TIOCGPTPEER`, `TIOCSCTTY`) so musl's sign-extended `_IOR` `openpty()` calls succeed.

## 3. Running via `craft64 shell` or `binfmt_misc`

Place the binary in `$HOME/Applications/bin/herdr` (or install the upstream `arm64_linux` bottle via `craft64 shell brew install herdr`) and invoke it through `craft64 shell`:

```sh
ln -sf "herdr-linux-aarch64" "$HOME/Applications/bin/herdr"
craft64 shell herdr --version
```

If you want Herdr panes to spawn the host's native RV64 `$SHELL` directly without binding `desktop-rootfs`, run the static binary with `CRAFT64_ROOTFS=off`:

```sh
CRAFT64_ROOTFS=off craft64 -- "$HOME/Applications/bin/herdr-linux-aarch64" --version
```

*(If `craft64` is registered with Linux `binfmt_misc`, `$HOME/.brew/bin/herdr` or `$HOME/Applications/bin/herdr-linux-aarch64` can also be invoked directly.)*

## 4. Verification

1. **CLI smoke check**:
   ```sh
   herdr --version
   herdr --help
   ```
2. **End-to-end headless server + PTY + native RV64 shell verification** (isolated in a temporary XDG directory so existing user sessions are untouched):
   ```sh
   tmp="$(mktemp -d)"
   trap 'herdr server stop >/dev/null 2>&1 || true; rm -rf -- "$tmp"' EXIT
   export XDG_CONFIG_HOME="$tmp/cfg" XDG_RUNTIME_DIR="$tmp/run" XDG_STATE_HOME="$tmp/state"
   export HERDR_DISABLE_UPDATE_CHECK=1
   mkdir -p "$XDG_CONFIG_HOME" "$XDG_RUNTIME_DIR" "$XDG_STATE_HOME"
   chmod 700 "$XDG_RUNTIME_DIR"

   herdr server >/dev/null 2>&1 &
   sleep 2
   herdr status
   herdr workspace create --cwd "$tmp" --label verify
   herdr pane run w1:p1 "uname -m && echo HERDR_RV64_OK"
   herdr pane wait-output w1:p1 --match HERDR_RV64_OK --timeout 10000
   herdr pane read w1:p1 --lines 10
   herdr server stop
   ```
   Confirm `uname -m` prints `riscv64` and `HERDR_RV64_OK` appears in `herdr pane read`.

## 5. Lifecycle & Operational Notes

- **Configuration & logs**: Stored under `${XDG_CONFIG_HOME:-$HOME/.config}/herdr/` (`config.toml`, `herdr.log`, `herdr-client.log`, `herdr-server.log`, `herdr.sock`, `herdr-client.sock`). Override config path with `HERDR_CONFIG_PATH`.
- **Clean shutdown**: Stop the background server cleanly with `herdr server stop`.
- **Upgrades**: Stop any running server (`herdr server stop`), stage the new binary to `$HOME/Applications/bin/herdr-linux-aarch64.new`, and atomically `mv -f` into `$HOME/Applications/bin/herdr-linux-aarch64`.
- **Offline environments**: Set `HERDR_DISABLE_UPDATE_CHECK=1` to skip background release checks.
