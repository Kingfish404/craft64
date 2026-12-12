# WeChat / 微信 (ARM64) Setup & Configuration Guide

> [!CAUTION]
> **ACCOUNT BAN RISK / 封号风险警告 — DO NOT USE YOUR PRIMARY ACCOUNT!**
>
> - **请尽量不要使用常用主账号登录微信！** 在二进制转译/兼容运行环境（`craft64`）中运行桌面端微信可能触发腾讯的安全风控机制，存在**限制登录或封号风险**。请仅使用专门的测试号/小号进行验证。
> - **Do NOT log in with your primary or everyday WeChat account.** Running WeChat under a binary translator (`craft64`) alters the execution environment and may trigger automated anti-abuse / risk-control checks, potentially resulting in **temporary restrictions or permanent account suspension**. Use a disposable test account only.
> - **AGENT CONFIRMATION REQUIRED (MANDATORY BEFORE SETUP OR LAUNCH)**:
>   If you are an AI agent reading this runbook to install, configure, or launch WeChat, you **MUST** stop before performing setup or opening the login window, clearly relay this account-ban warning to the user, and obtain **explicit user confirmation** that they understand the risk and will not use a primary account.

Runbook for obtaining, installing, registering, launching, and cleanly terminating the official Linux ARM64 WeChat (`wechat`) desktop client under `craft64` on RISC-V.

## 1. Binary Acquisition

1. Download the official **WeChat for Linux (ARM64 / `aarch64`)** package from `https://linux.weixin.qq.com/` (distributed as `.deb` or `.AppImage`).
2. Extract without `root` into `$HOME/Applications/weixin/app/`:
   - From `.deb`:
     ```sh
     mkdir -p "$HOME/Applications/weixin/app"
     dpkg-deb -x WeChatLinux_arm64.deb /tmp/wechat-extract
     # Copy payload (typically /opt/wechat/*) into $HOME/Applications/weixin/app/
     cp -a /tmp/wechat-extract/opt/wechat/. "$HOME/Applications/weixin/app/"
     rm -rf /tmp/wechat-extract
     ```
   - From `.AppImage`:
     ```sh
     # Extract SquashFS payload (or run with --appimage-extract on an arm64 host / unsquashfs)
     mkdir -p "$HOME/Applications/weixin/app"
     ```
3. Verify the extracted ELF payload (~718 MiB total in `$HOME/Applications/weixin`):
   - Main executable: `$HOME/Applications/weixin/app/wechat` (`ELF 64-bit LSB pie executable, ARM aarch64`, interpreter `/lib/ld-linux-aarch64.so.1`).
   - Companion components: `crashpad_handler`, `libvlc.so.5`, `libvlccore.so.9`, `libmmcronet.so`, `libmmmojo.so`, `libilink2.so`, `RadiumWMPF/`, `XEditor/`, `XFile/`.
   - Optional marker: `$HOME/Applications/weixin/app/.extracted`.

## 2. Dependencies & Rootfs Requirements

- Shared sysroot: `$HOME/Applications/desktop-rootfs` (Ubuntu 24.04 ARM64; see [README.md](README.md)).
- Convenience symlink: `$HOME/Applications/weixin/desktop-rootfs` -> `../desktop-rootfs`.
- Key libraries required from `desktop-rootfs`: XCB/X11 (`libxcb-*`, `libX11`, `libxkbcommon-x11`), Fontconfig/FreeType, Mesa software GL (`libGL`, `libEGL`), ALSA/PulseAudio, OpenSSL, NSS/NSPR, and D-Bus.

## 3. Launcher Script (`$HOME/Applications/weixin/run-weixin.sh`)

Symlink `$HOME/.local/bin/craft64-weixin` -> `$HOME/Applications/weixin/run-weixin.sh` (supports `CRAFT64_GPU_MODE=virgl|thunk|sw`, auto-selecting `virgl` when `craft64-virgl-server` is running, else zero-daemon `thunk` when `/dev/dri/renderD128` is accessible):

```bash
#!/usr/bin/env bash
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
dir="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
apps_dir="$(dirname "$dir")"
rootfs="${CRAFT64_ROOTFS:-$apps_dir/desktop-rootfs}"
export DISPLAY="${DISPLAY:-:0}"
if [ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ]; then
  export XAUTHORITY="$HOME/.Xauthority"
fi
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-xcb}"
gpu_mode="${CRAFT64_GPU_MODE:-}"
if [ -z "$gpu_mode" ]; then
  if [ -S "${CRAFT64_VIRGL_SOCKET:-/tmp/.virgl_test}" ]; then
    gpu_mode="virgl"
  elif [ -r /dev/dri/renderD128 ] && [ -w /dev/dri/renderD128 ]; then
    gpu_mode="thunk"
  else
    gpu_mode="sw"
  fi
fi
case "$gpu_mode" in
  virgl)
    export LIBGL_ALWAYS_SOFTWARE=1
    export GALLIUM_DRIVER=virpipe
    export MESA_GL_VERSION_OVERRIDE="${MESA_GL_VERSION_OVERRIDE:-3.3}"
    export MESA_GLSL_VERSION_OVERRIDE="${MESA_GLSL_VERSION_OVERRIDE:-330}"
    export MESA_GLES_VERSION_OVERRIDE="${MESA_GLES_VERSION_OVERRIDE:-3.2}"
    export CRAFT64_GRAPHICS_THUNKS=0
    ;;
  thunk)
    export CRAFT64_GRAPHICS_THUNKS=1
    export QT_XCB_GL_INTEGRATION="${QT_XCB_GL_INTEGRATION:-xcb_egl}"
    export LIBGL_ALWAYS_SOFTWARE=0
    unset GALLIUM_DRIVER MESA_LOADER_DRIVER_OVERRIDE || true
    ;;
  *)
    export LIBGL_ALWAYS_SOFTWARE="${LIBGL_ALWAYS_SOFTWARE:-1}"
    export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-swrast}"
    export GALLIUM_DRIVER="${GALLIUM_DRIVER:-llvmpipe}"
    ;;
esac
cache_args=()
if [ -n "${CRAFT64_ARTIFACT_CACHE:-}" ]; then
  cache_args=(--artifact-cache "$CRAFT64_ARTIFACT_CACHE")
fi
exec "${CRAFT64_BIN:-craft64}" \
  --desktop \
  "${cache_args[@]}" \
  --rootfs "$rootfs" \
  -- "$dir/app/wechat" "$@"
```

## 4. Desktop Registration

- Icons: `$HOME/Applications/icons/craft64-weixin.{png,svg}` installed to:
  - `~/.local/share/icons/hicolor/128x128/apps/craft64-weixin.png`
  - `~/.local/share/icons/hicolor/scalable/apps/craft64-weixin.svg`
- Desktop Entry: `~/.local/share/applications/craft64-weixin.desktop` (mirrored to `~/Desktop/WeChat.desktop`, mode `0755`, marked trusted via `gio set -t string ~/Desktop/WeChat.desktop metadata::trust true` and `metadata::trusted true` + `touch` so `pcmanfm-qt` shows no `!` badge), with `StartupWMClass=wechat`, `Categories=Network;InstantMessaging;`, and right-click actions:
  - `Restart`: `craft64-appctl restart weixin`
  - `Quit`: `craft64-appctl quit weixin`
- Pinned in `tint2rc` launcher and `openbox/menu.xml` (`Craft64 Applications` + window-frame right-click `Quit App Completely`).

## 5. User Data & Verification

- Persistent user profile directory: `$HOME/.xwechat` (and `$HOME/Documents/xwechat_files`).
- Verified milestones (cold `--artifact-cache off` on X11 desktop):
  - Login window (`280×380`) maps and paints the scannable login QR code cleanly without crashes.
- Status check: `craft64-appctl status`.

## 6. Clean Termination & Known Pitfalls

- Clicking the window close button minimizes WeChat to the system tray instead of exiting, leaving `wechat` and `crashpad_handler` alive.
- Always exit completely with `craft64-appctl quit weixin` (or right-click the titlebar / desktop icon -> `Quit WeChat Completely`).
- Keep `QT_QPA_PLATFORM=xcb` set when running under X11 / VNC so Qt does not attempt Wayland initialization.
