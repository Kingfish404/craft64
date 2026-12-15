# WeChat / 微信 (ARM64) Setup & Configuration Guide

> [!CAUTION]
> **ACCOUNT BAN RISK / 封号风险警告 - DO NOT USE YOUR PRIMARY ACCOUNT!**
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

## 3. Declarative Manifest & Risk-Gated Registration (`$HOME/Applications/weixin/app.json`)

Write `$HOME/Applications/weixin/app.json` (with mandatory `risk.confirm_required: true`):

<!-- schema: app.json -->
```json
{
	"schema": 1,
	"id": "weixin",
	"name": "WeChat",
	"domain": "linux",
	"exec": "app/wechat",
	"gpu": ["virgl", "thunk", "sw"],
	"env": {
		"QT_QPA_PLATFORM": "xcb"
	},
	"wm_class": "wechat",
	"categories": ["Network", "InstantMessaging"],
	"risk": {
		"level": "high",
		"confirm_required": true,
		"summary": "Running WeChat under a binary translator carries an account-ban risk; do not use a primary account."
	}
}
```

Validate first (no side effects). Only pass `--accept-risk` AFTER presenting the account-ban warning above and obtaining explicit user confirmation:

```sh
craft64 app validate "$HOME/Applications/weixin" --json
craft64 app register "$HOME/Applications/weixin" --accept-risk
craft64 app run weixin --dry-run --json
craft64 app run weixin
```

## 4. Desktop Registration

- `craft64 app register "$HOME/Applications/weixin" --accept-risk` installs `~/.local/share/applications/craft64-weixin.desktop` (`StartupWMClass=wechat`, `Categories=Network;InstantMessaging;`, `Restart` and `Quit` actions) and trusted `~/Desktop/WeChat.desktop`.

## 5. User Data & Verification

- Persistent user profile directory (always preserved by `craft64 app uninstall`): `$HOME/.xwechat` and `$HOME/Documents/xwechat_files`.
- Verified milestones (cold `--artifact-cache off` on X11 desktop):
  - Login window (`280x380`) maps and paints the scannable login QR code cleanly without crashes.
- Status check: `craft64 app status weixin`.

## 6. Clean Termination & Known Pitfalls

- Clicking the window close button minimizes WeChat to the system tray instead of exiting, leaving `wechat` and `crashpad_handler` alive.
- Always exit completely with `craft64 app quit weixin` (or right-click the titlebar / desktop icon -> `Quit WeChat Completely`).
- Keep `QT_QPA_PLATFORM=xcb` set when running under X11 / VNC so Qt does not attempt Wayland initialization.
