# Craft64 Desktop Applications Guide (for Agents & Operators)

This directory standardizes how ARM64 Linux desktop applications are obtained, installed, registered with the desktop environment, launched, verified, and cleanly terminated under `craft64` on RV64 Linux hosts (e.g., SiFive P550, SpacemiT K1/K3, XuanTie C920). Each application has a dedicated runbook:

| Application | Runbook | Install Directory | Launcher Command | Pre-Setup Warning |
| --- | --- | --- | --- | --- |
| Steam Client (ARM64) | [steam.md](steam.md) | `$HOME/Applications/steam` | `craft64-steam` | None |
| WPS Office (ARM64) | [wps.md](wps.md) | `$HOME/Applications/wps` | `craft64-wps` | None |
| WeChat / 微信 (ARM64) | [weixin.md](weixin.md) | `$HOME/Applications/weixin` | `craft64-weixin` | **Account-ban risk — confirmation required** |
| EasyEDA Pro / 嘉立创EDA专业版 (ARM64) | [easyeda-pro.md](easyeda-pro.md) | `$HOME/Applications/easyeda-pro` | `craft64-easyeda-pro` | None |
| Feishu / 飞书 (ARM64) | [feishu.md](feishu.md) | `$HOME/Applications/feishu` | `craft64-feishu` | None |
| DingTalk / 钉钉 (ARM64) | [dingtalk.md](dingtalk.md) | `$HOME/Applications/dingtalk` | `craft64-dingtalk` | None |
| Obsidian (ARM64) | [obsidian.md](obsidian.md) | `$HOME/Applications/obsidian` | `craft64-obsidian` | None |
| Linux QQ (ARM64) | [qq.md](qq.md) | `$HOME/Applications/qq` | `craft64-qq` | None |

### CLI Applications (`app/cli/`)

| Application | Runbook | Install Path | Launcher Command | Pre-Setup Warning |
| --- | --- | --- | --- | --- |
| Herdr (ARM64 static CLI) | [cli/herdr.md](cli/herdr.md) | `$HOME/Applications/bin/herdr-linux-aarch64` | `craft64-herdr` | None |

## 0. Agent Runbook Standards (Mandatory for AI Agents)

These Markdown files under `app/` are designed as authoritative machine-readable runbooks for AI coding/operations agents. Any agent executing a runbook MUST follow these rules:

1. **Mandatory Pre-Setup Risk Confirmation (`AGENT CONFIRMATION REQUIRED`)**:
   - Before reading past the header or running any install/config/launch commands for an application, check whether its runbook contains a `[!CAUTION]` / `AGENT CONFIRMATION REQUIRED` notice (for example, [weixin.md](weixin.md) warns that logging into WeChat under a binary translator carries an account-ban risk and users should avoid primary accounts).
   - Whenever such a notice is present, the agent **MUST** explicitly present the warning to the user and receive **explicit confirmation** before setting up the application or launching its login flow.
2. **No Hardcoded Usernames, Private Hosts, or Display Numbers**:
   - Always resolve paths dynamically from `$HOME`, `${XDG_CONFIG_HOME:-$HOME/.config}`, `${XDG_DATA_HOME:-$HOME/.local/share}`, `${DISPLAY:-:0}`, and `${XAUTHORITY:-$HOME/.Xauthority}`. Do not hardcode machine-specific hostnames, usernames, or private VNC paths into scripts or documentation.
3. **Standard Runbook Structure**:
   - Every per-app runbook (`app/<app>.md`) follows a uniform layout: optional top `[!CAUTION]` confirmation gate -> `Binary Acquisition` -> `Dependencies & Rootfs Requirements` -> `Launcher Script` -> `Desktop Registration` -> `Verification` -> `Clean Termination & Known Pitfalls`.
4. **Non-Destructive, Reproducible Setup**:
   - Never install ARM64 payloads into host `/usr`, never overwrite a running `craft64` binary in place, and always use `craft64-appctl` for process cleanup.

## 1. Standard Directory & XDG Layout

Follow the **XDG Base Directory Specification**, **XDG Desktop Entry Specification (1.5)**, and **XDG Icon Theme Specification** so applications stay self-contained without requiring `root` privileges:

| Purpose | Standard Path | Notes |
| --- | --- | --- |
| Translator binaries & CLI wrappers | `$HOME/.local/bin/` | `craft64`, `craft64-compiler-worker`, `craft64-appctl`, `craft64-wm-decor`, `craft64-virgl-server`, `craft64-steam-compat`, desktop symlinks `craft64-<app>` -> `$HOME/Applications/<app>/run-<app>.sh`, and single-file CLI wrappers (`<cmd>` / `craft64-<cmd>`). |
| Single-file ARM64 CLI binaries | `$HOME/Applications/bin/` | Standalone single-binary ARM64 CLI tools (e.g., `herdr-linux-aarch64`), kept separate from multi-file GUI bundles under `$HOME/Applications/<app>/`. |
| Self-contained ARM64 GUI app payloads | `$HOME/Applications/<app>/` | Extracted `.deb` / AppImage / archive contents + `run-<app>.sh` for desktop GUI applications. Never install ARM64 binaries into host `/usr`. |
| Shared ARM64 desktop sysroot | `$HOME/Applications/desktop-rootfs/` | Ubuntu 24.04 (`noble`) ARM64 user-space libraries (214 packages recorded in `packages.tsv`), passed via `--rootfs`. |
| Application icons (source) | `$HOME/Applications/icons/` | Canonical PNG (`128x128` / `256x256`) and SVG icons named `craft64-<app>.{png,svg}`. |
| XDG themed icons | `${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/{128x128,256x256,scalable}/apps/` | Copy `craft64-<app>.{png,svg}` here and run `gtk-update-icon-cache -f -t ~/.local/share/icons/hicolor`. |
| XDG application menu entries | `${XDG_DATA_HOME:-$HOME/.local/share}/applications/craft64-<app>.desktop` | Mode `0755`. Refresh index with `update-desktop-database ~/.local/share/applications`. |
| Desktop shortcuts | `$HOME/Desktop/<App>.desktop` | Exact copies of the `.desktop` entry (mode `0755`) for `pcmanfm-qt` desktop icon rendering. |
| App user configuration | `${XDG_CONFIG_HOME:-$HOME/.config}/<vendor>/` | Note: some remote desktop sessions override `XDG_CONFIG_HOME` for the window manager while guest apps read `$HOME/.config/<vendor>`. |
| App persistent data / cache | `${XDG_DATA_HOME:-$HOME/.local/share}/` & `${XDG_CACHE_HOME:-$HOME/.cache}/` | Keep caches/user state out of `$HOME/Applications/<app>/` when possible so payloads remain reproducible. |

## 2. Shared ARM64 Desktop Rootfs (`desktop-rootfs`)

All GUI applications share `$HOME/Applications/desktop-rootfs` (~1.8 GiB, Ubuntu 24.04 ARM64 `ports.ubuntu.com`):

- Contains `/lib/ld-linux-aarch64.so.1`, glibc, libstdc++, X11/XCB, Fontconfig, FreeType, DejaVu fallback fonts, GTK/GDK/Cairo/Pango, Mesa `25.2.8` (`virpipe` / `llvmpipe` / `swrast` + `libvulkan_virtio.so`), ALSA/PulseAudio, OpenSSL 3, zlib, zstd, pixman, NSS/NSPR, AT-SPI2, and D-Bus client libraries. Under `--desktop --rootfs`, `craft64` prefers the host's `/usr/share/fonts`, `/usr/share/fontconfig`, and `/etc/fonts` (inheriting system CJK/emoji fonts, locale fontconfig rules, and `/var/cache/fontconfig`) and falls back to `desktop-rootfs` only when absent on the host.
- Package inventory with exact versions and SHA-256 digests is stored in `$HOME/Applications/desktop-rootfs/packages.tsv`.
- **Adding a missing ARM64 library without `root`**:
  1. Download the Ubuntu 24.04 `arm64` `.deb` from `http://ports.ubuntu.com/ubuntu-ports/pool/...`.
  2. Extract directly into `$HOME/Applications/desktop-rootfs` with `dpkg-deb -x <pkg>_arm64.deb "$HOME/Applications/desktop-rootfs"`.
  3. Record the package name, version, and SHA-256 in `packages.tsv`.
  4. Never overwrite host RV64 `/usr/lib/riscv64-linux-gnu` files.

## 3. Desktop Registration Standards

### 3.1 `.desktop` Entry Requirements

Every Craft64 desktop application MUST provide a valid XDG `.desktop` entry in `~/.local/share/applications/craft64-<app>.desktop` (and optionally a copy in `~/Desktop/`):

1. **Absolute `Exec=` paths**: Desktop sessions (such as `lxqt-session` / `openbox`) often omit `$HOME/.local/bin` from `PATH`. Always use full paths (`/home/<user>/.local/bin/craft64-<app> %U`).
2. **Absolute `Icon=` path**: Install the icon into `~/.local/share/icons/hicolor/{128x128,256x256}/apps/craft64-<app>.png` (and `scalable/apps/` when SVG is available), and point `Icon=` in `.desktop` files to the absolute file path (e.g., `Icon=/home/<user>/.local/share/icons/hicolor/256x256/apps/craft64-<app>.png`) so LXQt/`pcmanfm-qt` renders it immediately without showing a `?` placeholder.
3. **`StartupWMClass=`**: Set to the window's X11 `WM_CLASS` (verify with `xprop WM_CLASS`) so taskbars and launchers associate running windows with the entry.
4. **Right-Click Desktop Actions (`Actions=`)**: Always include at least a `Quit` action (and `Restart` or sub-app actions where useful) backed by `craft64-appctl`, because closing the main window of CEF/Qt apps (Steam, WeChat, WPS) leaves helper or tray daemons running in the background:

```ini
Actions=Restart;Quit;

[Desktop Action Restart]
Name=Restart <App>
Name[zh_CN]=重启 <App>
Exec=/home/<user>/.local/bin/craft64-appctl restart <app>

[Desktop Action Quit]
Name=Quit <App> Completely
Name[zh_CN]=彻底退出 <App>
Exec=/home/<user>/.local/bin/craft64-appctl quit <app>
```

After updating `.desktop` files or icons, run:

```sh
gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor"
update-desktop-database "$HOME/.local/share/applications"
```

5. **Mandatory Desktop Shortcut Trust Metadata & Icon Paths (Preventing `!` and `?` Badges)**:
   - On LXQt / `pcmanfm-qt` (`libfm-qt`) and GNOME/XFCE desktops (both X11/Openbox and Wayland/`labwc`), any `~/Desktop/*.desktop` launcher lacking GVFS trust metadata displays an untrusted exclamation-mark (`!`) badge and pops up a confirmation dialog on double-click.
   - Additionally, `pcmanfm-qt` on LXQt does not always reload newly installed icon names from `~/.local/share/icons/hicolor/` without a session restart, displaying a placeholder `?` icon. Use an **absolute `Icon=` file path** (e.g., `Icon=/home/<user>/.local/share/icons/hicolor/256x256/apps/craft64-<app>.png`) in `.desktop` files so icons render reliably immediately across both X11 and Wayland LXQt desktops.
   - Whenever creating or updating any `$HOME/Desktop/<App>.desktop` file, **ALWAYS** set `0755` permissions and **both** `metadata::trust` and `metadata::trusted` via `gio set` against the user session bus, then `touch` the file so `pcmanfm-qt` refreshes immediately:
   ```sh
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/<App>.desktop" metadata::trust true
   DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$(id -u)/bus}" \
     gio set -t string "$HOME/Desktop/<App>.desktop" metadata::trusted true
   touch "$HOME/Desktop/<App>.desktop"
   ```
   - Verify with `gio info -a "metadata::trust,metadata::trusted" "$HOME/Desktop/<App>.desktop"` (both must report `true`).

### 3.2 Panel Launcher (`tint2`) & Window-Frame Right-Click Menu (`openbox`)

On lightweight X11 desktop sessions running `openbox` (`$XDG_CONFIG_HOME/openbox/{rc.xml,menu.xml}`) + `pcmanfm-qt --desktop` + `tint2` (`$XDG_CONFIG_HOME/tint2/tint2rc`):

- **Panel launcher icons (`tint2`)**: Add `launcher_item_app = /home/<user>/.local/share/applications/craft64-<app>.desktop` in `tint2rc`, then reload live with `kill -USR1 "$(pgrep -x tint2)"`.
- **Window-frame right-click menu (`程序框右键菜单`)**: Openbox's default `client-menu` only sends `WM_DELETE_WINDOW` (`Close`), which does not terminate background helpers (`steamwebhelper`, `wpscloudsvr`, `promecefpluginhost`). Register a custom `craft64-client-menu` in `openbox/menu.xml` and bind Titlebar/Bottom/Icon right-click and `Alt+Space` in `openbox/rc.xml` to `craft64-client-menu`, including:
  - `Close Window / 关闭窗口` (`<action name="Close"/>`)
  - `Quit App Completely / 彻底退出应用` (`<action name="Execute"><command>/home/<user>/.local/bin/craft64-appctl kill-active</command></action>`)
- **Native decorations for frameless CSD apps (fixing window dragging permanently)**: Some frameless CSD applications running in software CEF mode (notably Steam's `CBrowserComposerSystem`, where CEF's native X11 child window intercepts `ButtonPress` before SDL3's `SDL_SetWindowHitTest`) fail to initiate `_NET_WM_MOVERESIZE` drags on Openbox. Even worse, in Openbox 3.6.x a client's `_MOTIF_WM_HINTS` (`decorations=0`) overrides `<application><decor>yes</decor></application>` in `openbox/rc.xml` whenever `steamwebhelper` maps or recreates a window. Deploy the event-driven X11 helper [tools/desktop/craft64-wm-decor](../tools/desktop/craft64-wm-decor) to `$HOME/.local/bin/craft64-wm-decor` (0% idle CPU, blocked in `XNextEvent`) and auto-start it from `run-steam.sh` alongside `<decor>yes</decor>` rules in `openbox/rc.xml`. Whenever a non-override-redirect `steam`/`steamwebhelper` `NORMAL`/`DIALOG` window (`>= 300x200`, not fullscreen) sets `_MOTIF_WM_HINTS` with `decorations == 0`, `craft64-wm-decor` immediately deletes `_MOTIF_WM_HINTS`, keeping native Openbox titlebar dragging, edge resizing, and right-click `Quit App Completely` intact across helper restarts while leaving popup menus and fullscreen games undecorated:

```xml
  <application class="steam" type="normal">
    <decor>yes</decor>
  </application>
  <application class="Steam" type="normal">
    <decor>yes</decor>
  </application>
  <application class="steam" type="dialog">
    <decor>yes</decor>
  </application>
  <application class="Steam" type="dialog">
    <decor>yes</decor>
  </application>
```

- **Desktop right-click menu (`root-menu`)**: Include a `Craft64 Applications` submenu with launch items and `Quit <App> Completely` / `Quit All Craft64 Apps` entries.
- **Live Openbox reload** (no X11/VNC session restart required):

```sh
openbox --reconfigure
```
*(If `openbox` is installed in a non-standard prefix or lacks `LD_LIBRARY_PATH`, you can also send an `_OB_CONTROL = 1` X11 `ClientMessage` to the root window.)*

### 3.3 Unified Lifecycle Helper (`craft64-appctl`)

Deploy [tools/desktop/craft64-appctl](../tools/desktop/craft64-appctl) to `$HOME/.local/bin/craft64-appctl` (`chmod +x`) for safe, full-tree lifecycle management across all Craft64 applications (including children re-executed in-process via `--cmdline-fd` when launchers export `CRAFT64_APP=<app>`):

- `craft64-appctl status`: Shows running state, process count, and total RSS for `steam`, `weixin`, `wps`, `easyeda-pro`, `feishu`, `dingtalk`, `obsidian`, and `qq`.
- `craft64-appctl quit <steam|weixin|wps|easyeda-pro|feishu|dingtalk|obsidian|qq|all>`: Sends `SIGTERM` to all matching Craft64 processes for that app, waits up to 2 s for clean flush, sends `SIGKILL` to any remaining stragglers, and cleans stale IPC (such as Steam `/dev/shm` handles).
- `craft64-appctl restart <steam|weixin|wps|easyeda-pro|feishu|dingtalk|obsidian|qq>`: Cleanly quits then relaunches the app detached.
- `craft64-appctl kill-active`: Invoked by Openbox's window-frame right-click menu; inspects `_NET_ACTIVE_WINDOW` via `xprop`, maps `_NET_WM_PID` / process ancestry / `WM_CLASS` to the owning Craft64 application, and terminates the entire process tree while protecting core desktop services (`openbox`, `tint2`, `labwc`, `wayvnc`, `Xwayland`, `pcmanfm-qt`, `lxqt-*`, `Xtigervnc`, `sshd`, `craft64-wm-decor`, `craft64-virgl-server`).

### 3.4 Wayland + Xwayland / `wayvnc` Desktop Sessions (e.g., LXQt Wayland / `labwc`)

On RV64 distributions that run a Wayland compositor (`labwc`) + `Xwayland :0` + `wayvnc` + `lxqt-session` (`pcmanfm-qt --desktop` + `lxqt-panel`), such as Bianbu on SpacemiT K1:

- **No `~/.Xauthority` file**: `Xwayland :0` typically accepts local connections without a `~/.Xauthority` file. Guard `XAUTHORITY` in launchers with `[ -z "${XAUTHORITY:-}" ] && [ -r "$HOME/.Xauthority" ] && export XAUTHORITY="$HOME/.Xauthority"` instead of pointing it unconditionally at a nonexistent path.
- **Force X11/XCB inside guest apps**: Export `DISPLAY="${DISPLAY:-:0}"`, `XDG_SESSION_TYPE=x11`, `unset WAYLAND_DISPLAY`, and `QT_QPA_PLATFORM=xcb` (for Qt apps) so guest ARM64 apps connect over `Xwayland :0` and display/interact seamlessly over `wayvnc`.
- **Desktop & Panel Icons**: Install `.desktop` files (mode `0755`, absolute `Exec=` paths) in both `~/.local/share/applications/craft64-<app>.desktop` (picked up by `lxqt-panel`) and `~/Desktop/<App>.desktop` (rendered by `pcmanfm-qt --desktop`), mark every `~/Desktop/<App>.desktop` as trusted with `gio set -t string ... metadata::trust true` and `metadata::trusted true` (plus `touch`) so `pcmanfm-qt` renders clean icons with no exclamation-mark badge, and run `gtk-update-icon-cache` and `update-desktop-database`.
- **VNC Screenshots for Verification**: Capture the live compositor output with `WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR="/run/user/$(id -u)" grim /tmp/screen.png`.

## 4. GPU Hardware Acceleration (Route 1 & Route 2)

`craft64` supports two complementary hardware GPU acceleration paths on RV64 Linux hosts with EGL 1.5 / OpenGL ES 3.2 GPUs (such as PowerVR B-Series BXM-4-64):

### Route 1: Direct Host EGL 1.5 + GLES 3.2 Thunk (`CRAFT64_GRAPHICS_THUNKS=1`, Zero Host Daemons)
- **How it works**: `craft64` dynamically `dlopen`s host `libX11.so.6`, `libXext.so.6` (MIT-SHM), `libEGL.so.1`, and `libGLESv2.so.2`, intercepting **68 EGL 1.5** and **312 GL/GLES 3.0–3.2** symbols from guest `libEGL.so.1` / `libGLESv2.so.2` while leaving Chromium/Electron's bundled ANGLE (`libEGL.so` / `libGLESv2.so`) intact so Chromium's passthrough command decoder retains all ANGLE extensions (`GL_ANGLE_robust_client_memory`, WebGL 2.0 / WebGPU / ES 3.2). No host daemons (`virgl_test_server`) and no `EGL_PLATFORM` / `CRAFT64_EGL_SURFACELESS` overrides are needed:
  - **Automatic PowerVR hardware selection**: Keeps native zero-copy X11 EGL for 24-bit windows on hosts with hardware X11 EGL (e.g., SpacemiT K3 `PowerVR BXM-4-64`), while automatically upgrading hosts whose X11 EGL falls back to Zink ES 2.0 (e.g., SpacemiT K1 `PowerVR BXE-2-32`) to native `EGL_PLATFORM_SURFACELESS_MESA` GLES 3.2.
  - **Depth-32 X11 visual matching & fast presentation**: Spreads host `RGBA8888` EGL configs across X11 32-bit `TrueColor` visuals and transparently promotes depth-32/surfaceless windows to hardware GPU Pbuffers presented via persistent **MIT-SHM (`XShmPutImage`)** with direct **`GL_BGRA` (`GL_EXT_read_format_bgra`)** readback (with automatic `XPutImage` fallback).
  - **Automatic Chromium/Electron/CEF GPU steering & Qt EGL/GLES defaults**: Under `--desktop`, whenever Route 1 graphics thunks are active and `/dev/dri/renderD128` is accessible (and neither software rendering nor `virpipe` is selected), `craft64` automatically sets `QT_XCB_GL_INTEGRATION=xcb_egl`, `QT_OPENGL=es2`, and `ANGLE_DEFAULT_PLATFORM=opengles` when unset, transparently remaps desktop `EGL_OPENGL_BIT`/`EGL_OPENGL_API` probes onto GLES 2/3 when the host driver is EGL/GLES-only, and steers `--type=gpu-process` children (unless explicitly `--disable-gpu`, `--use-gl=disabled`, or SwiftShader/Vulkan) onto `--use-gl=angle --use-angle=gles-egl --ignore-gpu-blocklist` (set `CRAFT64_AUTO_GLES_EGL=0` to disable steering).
  - **High-VA (`> 1 TiB`) & texture-upload fast paths**: Thread-local GL pixel-store & PBO shadow caching avoids per-upload driver queries; client-side vertex/index arrays (`glVertexAttrib[I]Pointer`, `glDrawArrays*`, `glDrawElements*`), `eglQueryDevicesEXT`, `eglSetDamageRegionKHR`, and `glInvalidateSubFramebuffer` safely stage High-VA PartitionAlloc/V8 buffers; `glMapBufferRange` maps host GPU buffers zero-copy into guest VA.
- **When to use**: Default zero-daemon GPU path for modern Chromium / Electron apps (Obsidian, Linux QQ, Feishu), direct EGL / OpenGL ES 3.x apps, and Qt5/Qt6 apps when `virgl_test_server` is not running (WPS Office, WeChat, DingTalk, Steam SDL3/GLES).
- **Environment**: Enabled automatically when `LIBGL_ALWAYS_SOFTWARE=1` and `GALLIUM_DRIVER=virpipe|llvmpipe` are unset (set `CRAFT64_GRAPHICS_THUNKS=0` or `CRAFT64_GPU_MODE=sw` to disable, `CRAFT64_EGL_SURFACELESS=1|0` to override auto-detection, or `CRAFT64_XSHM=0` to force `XPutImage`).

### Route 2: Mesa `virpipe` / `virgl_test_server` Unix-Socket Passthrough (`GALLIUM_DRIVER=virpipe`)
- **How it works**: Deploy [tools/desktop/craft64-virgl-server](../tools/desktop/craft64-virgl-server) to `$HOME/.local/bin/craft64-virgl-server` and run `craft64-virgl-server start`. It launches the native RV64 `virgl_test_server --use-egl-surfaceless --rendernode /dev/dri/renderD128 --socket-path /tmp/.virgl_test --use-gles` daemon backed by the host PowerVR EGL/GLES 3.2 driver (auto-selecting `--no-fork --multi-clients` on `virglrenderer >= 1.1` such as K3's `1.2.0`, and fork-per-client mode on `virglrenderer 1.0.x` such as K1's `1.0.0-1ubuntu2` to avoid `1.0.x`'s `--multi-clients` vtest protocol bug). Guest Mesa `25.2.8` (`noble-updates`, vtest protocol v3) in both ARM64 `desktop-rootfs` and x86-64 `fex-mesa` streams OpenGL 3.3 / GLES 3.2 commands over `/tmp/.virgl_test` directly to the host GPU.
- **When to use**: Full desktop OpenGL 3.3 + GLES 3.2 across Chromium <= 136 apps (EasyEDA Pro), Qt apps (WPS/WeChat), and **x86-64 games** (`box64`/`felix86`/FEX-Emu inside `SteamLinuxRuntime_soldier`, where host `/tmp` is bind-mounted into `srt-bwrap`). Note: `virglrenderer --use-gles` caps `MAX_SAMPLES=1` and omits UBO limits, so ANGLE downgrades `virpipe` to ES 2.0 — modern Chromium 140+ apps (which forbid ES 2.0 fallback) should use **Route 1 (`thunk`)** instead.
- **Environment**:
  ```sh
  craft64-virgl-server start
  export LIBGL_ALWAYS_SOFTWARE=1
  export GALLIUM_DRIVER=virpipe
  export MESA_GL_VERSION_OVERRIDE=3.3
  export MESA_GLSL_VERSION_OVERRIDE=330
  export MESA_GLES_VERSION_OVERRIDE=3.2
  ```
- **Upgrade note for Ubuntu 24.04 guest rootfs**: Ubuntu 24.04 GA Mesa `24.0.5` speaks vtest protocol v2, which host `virglrenderer 1.2.0` rejects (`protocol version too low (-22)`). Upgrade both `$HOME/Applications/desktop-rootfs` (`arm64`) and `$HOME/Applications/steam/fex-mesa` (`amd64`) to Ubuntu 24.04 `noble-updates` Mesa `25.2.8` (`libgl1-mesa-dri`, `libglx-mesa0`, `libegl-mesa0`, `libgbm1`, `libglapi-mesa`, `libgallium`, `libllvm20`, `libdrm2`, `mesa-vulkan-drivers`) and regenerate `fex-mesa`'s `ld.so.cache` via `FEX /sbin/ldconfig.real`.

## 5. Runtime Conventions & Operational Pitfalls (Read Before Acting)

1. **X11 / Wayland VNC Desktop Environment**:
   - Export `DISPLAY="${DISPLAY:-:0}"`, `XDG_SESSION_TYPE=x11`, and `unset WAYLAND_DISPLAY`. Under `--desktop --rootfs`, `craft64` automatically sets `XAUTHORITY=$HOME/.Xauthority` (when `DISPLAY` is set, `XAUTHORITY` is unset, and `~/.Xauthority` is readable) and `GSETTINGS_SCHEMA_DIR=<rootfs>/usr/share/glib-2.0/schemas` (when compiled schemas exist and `GSETTINGS_SCHEMA_DIR` is unset), eliminating per-host launcher boilerplate.
   - Select the graphics backend via `CRAFT64_GPU_MODE` (`thunk` for zero-daemon Route 1 direct Host EGL/GLES 3.2 thunk, `virgl` for Route 2 hardware GPU over `craft64-virgl-server`, or `sw` for software `llvmpipe` fallback).
   - For Qt5/Qt6 apps (WeChat, WPS, DingTalk): set `QT_QPA_PLATFORM=xcb` (and `QT_ENABLE_REGEXP_JIT=0` for WPS/DingTalk).
2. **`craft64` Launch Flags**:
   - Desktop apps require `--desktop --rootfs "$HOME/Applications/desktop-rootfs"`.
   - Leave `--artifact-cache` unset by default (only pass `--artifact-cache "$CRAFT64_ARTIFACT_CACHE"` when explicitly overridden) so `craft64` enables its zero-disk-I/O cross-process `/dev/shm` shared translation cache (`/dev/shm/craft64-<uid>/memo-*.shm`) without writing per-block files to disk.
   - Host library thunks (`libc`, `libm`, `vDSO`, `libz`, `libzstd`, `libcrypto`, `libpixman`) are enabled automatically in desktop mode; `CRAFT64_HOST_THUNKS=1` explicitly enables extended host thunks.
3. **Never Run Broad `pkill -9 -f craft64`**:
   - Broad `pkill` patterns can kill your own SSH shell command line or unrelated services. Always use `craft64-appctl quit <app>` or narrow bracketed patterns (`pkill -9 -f "[s]teamrtarm64"`, `pkill -9 -f "[w]ps-office/office6"`).
4. **Atomic Binary Deployment on RV64 Hosts**:
   - Never overwrite a running `~/.local/bin/craft64` in place (`ETXTBSY` or corrupt active mapping). Stage to `~/.local/bin/craft64.new`, `chmod +x`, and atomically `mv -f ~/.local/bin/craft64.new ~/.local/bin/craft64`.
5. **Detached Background Daemons**:
   - WPS spawns `wpscloudsvr` and `promecefpluginhost` in new sessions (`setsid`); Steam spawns `steamwebhelper` children; WeChat spawns `crashpad_handler`; Feishu keeps `backend`, `monitor`, `jsruntime_service`, and a tray icon alive; DingTalk minimizes to tray with `dtwebview` helpers. Always verify cleanup with `craft64-appctl status` before running CPU/memory benchmarks.
6. **Clean Benchmark Environment**:
   - Stop heavy desktop apps (`craft64-appctl quit all`) and verify low load (`uptime`) and free RAM (`free -h`) before running performance suites.
