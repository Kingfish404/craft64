#!/usr/bin/env bash
# End-to-end integration test for craft64-app, craft64-desktop-register,
# craft64-shell, craft64-appctl, and pure-shell Bash Tab completions.
set -euo pipefail

BASE="$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)"
APP_TOOL="$BASE/tools/app/craft64-app"
SHELL_TOOL="$BASE/tools/shell/craft64-shell"
BINFMT_TOOL="$BASE/tools/binfmt/craft64-binfmt"
APPCTL_TOOL="$BASE/tools/desktop/craft64-appctl"
BASH_COMP="$BASE/tools/completions/craft64.bash"

# Serialize concurrent invocations (e.g. `make -j sanitize tsan`) so /proc CRAFT64_APP scans do not cross-talk.
if command -v flock >/dev/null 2>&1; then
	exec 9>"/tmp/craft64-app-shell-test-$(id -u).lock"
	flock 9
fi

WORK="$(mktemp -d)"
CLEANUP_PIDS=()
cleanup() {
	for p in "${CLEANUP_PIDS[@]:-}"; do
		[ -n "$p" ] && kill -KILL "$p" 2>/dev/null || true
	done
	rm -rf -- "$WORK"
}
trap cleanup EXIT

export HOME="$WORK/home"
export XDG_DATA_HOME="$WORK/xdg-data"
export XDG_CACHE_HOME="$WORK/xdg-cache"
export XDG_RUNTIME_DIR="$WORK/xdg-runtime"
export XDG_CONFIG_HOME="$WORK/xdg-config"
unset DBUS_SESSION_BUS_ADDRESS CRAFT64_CGROUP CRAFT64_RC_SYSTEM CRAFT64_RC_USER || true
mkdir -p "$HOME/Applications" "$HOME/Desktop" "$XDG_DATA_HOME" "$XDG_CACHE_HOME" "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$WORK/bin"

# Mock craft64 binary that executes the guest payload directly (after '--').
cat >"$WORK/bin/craft64" <<'EOF'
#!/bin/sh
set -eu
while [ "$#" -gt 0 ]; do
	if [ "$1" = "--" ]; then
		shift
		break
	fi
	shift
done
exec "$@"
EOF
chmod +x "$WORK/bin/craft64"
export CRAFT64_BIN="$WORK/bin/craft64"
export PATH="$WORK/bin:$PATH"

# Helper: create a dummy 1x1 PNG file.
make_png() {
	python3 - "$1" <<'PY'
import struct, sys, zlib
def chunk(t, d):
	return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(b"\x00\xff\x00\x00\xff")) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
}

# ============================================================================
# 1. Stage 1A: EasyEDA Pro (exec), WPS (components), Steam (custom launcher)
# ============================================================================

# --- EasyEDA Pro ---
mkdir -p "$HOME/Applications/easyeda-pro/easyeda-pro/icon"
cat >"$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
chmod +x "$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro"
make_png "$HOME/Applications/easyeda-pro/easyeda-pro/icon/icon_256x256.png"
cat >"$HOME/Applications/easyeda-pro/app.json" <<'JSON'
{
	"schema": 1,
	"id": "easyeda-pro",
	"name": "EasyEDA Pro",
	"domain": "linux",
	"exec": "easyeda-pro/easyeda-pro",
	"args": ["--no-sandbox", "--gtk-version=3"],
	"gpu": ["virgl", "sw"],
	"gpu_args": {
		"sw": ["--disable-gpu"]
	},
	"ld_library_path": ["easyeda-pro"],
	"env": {
		"ELECTRON_DISABLE_SANDBOX": "1"
	},
	"icon": "easyeda-pro/icon/icon_256x256.png",
	"wm_class": "EasyEDA Pro",
	"mime_types": ["application/x-easyeda-pro"]
}
JSON

val_json="$("$APP_TOOL" validate "$HOME/Applications/easyeda-pro" --json)"
python3 - "$val_json" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and d["code"] == "OK" and d["data"]["id"] == "easyeda-pro"
PY

"$APP_TOOL" register "$HOME/Applications/easyeda-pro" --json >/dev/null
# Verify .desktop calls installed craft64-app absolute path + WMClass + MimeType.
desktop_file="$XDG_DATA_HOME/applications/craft64-easyeda-pro.desktop"
test -f "$desktop_file"
grep -q "^Exec=$APP_TOOL run easyeda-pro -- %U$" "$desktop_file"
grep -q "^StartupWMClass=EasyEDA Pro$" "$desktop_file"
grep -q "^MimeType=application/x-easyeda-pro;$" "$desktop_file"

# Idempotent same-id/same-dir re-register preserves ownership=external.
"$APP_TOOL" register "$HOME/Applications/easyeda-pro" --json >/dev/null
python3 - "$XDG_DATA_HOME/craft64/apps/easyeda-pro.json" <<'PY'
import json, sys
r = json.load(open(sys.argv[1]))
assert r["ownership"] == "external" and r["id"] == "easyeda-pro"
PY

# Same-id + different-dir conflict -> exit 10.
mkdir -p "$WORK/dup-easyeda/easyeda-pro"
cp "$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro" "$WORK/dup-easyeda/easyeda-pro/"
cp "$HOME/Applications/easyeda-pro/app.json" "$WORK/dup-easyeda/"
rc=0
"$APP_TOOL" register "$WORK/dup-easyeda" --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 10 ]

# Different-id + same-dir conflict -> exit 10.
mkdir -p "$WORK/same-dir-test"
cp "$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro" "$WORK/same-dir-test/bin"
cat >"$WORK/same-dir-test/app.json" <<'JSON'
{"schema": 1, "id": "alpha-app", "name": "Alpha", "domain": "linux", "ui": "cli", "exec": "bin"}
JSON
"$APP_TOOL" register "$WORK/same-dir-test" >/dev/null
cat >"$WORK/same-dir-test/app.json" <<'JSON'
{"schema": 1, "id": "beta-app", "name": "Beta", "domain": "linux", "ui": "cli", "exec": "bin"}
JSON
rc=0
"$APP_TOOL" register "$WORK/same-dir-test" --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 10 ]
"$APP_TOOL" unregister alpha-app >/dev/null

# Reserved ID ('all') -> exit 10.
mkdir -p "$WORK/bad-id"
cp "$HOME/Applications/easyeda-pro/easyeda-pro/easyeda-pro" "$WORK/bad-id/bin"
cat >"$WORK/bad-id/app.json" <<'JSON'
{"schema": 1, "id": "all", "name": "Bad", "domain": "linux", "ui": "cli", "exec": "bin"}
JSON
rc=0
"$APP_TOOL" validate "$WORK/bad-id" --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 10 ]

# Dry-run JSON: virgl mode vs sw mode; verify complete GPU env, rootfs=auto, zero side effects.
touch "$WORK/virgl.sock"
dry_virgl="$(CRAFT64_VIRGL_SOCKET="$WORK/virgl.sock" "$APP_TOOL" run easyeda-pro --dry-run --json)"
dry_sw="$(CRAFT64_GPU_MODE=sw "$APP_TOOL" run easyeda-pro --dry-run --json -- /tmp/board.eprj)"
python3 - "$dry_virgl" "$dry_sw" <<'PY'
import json, sys
dv = json.loads(sys.argv[1])
assert dv["ok"] is True and dv["command"] == "run.dry_run"
data = dv["data"]
assert data["mode"] == "direct" and data["rootfs"] == "auto" and data["gpu_mode"] == "virgl"
assert data["env_set"]["GALLIUM_DRIVER"] == "virpipe"
assert data["env_set"]["MESA_GL_VERSION_OVERRIDE"] == "3.3"
assert data["env_set"]["CRAFT64_GRAPHICS_THUNKS"] == "0"
assert data["env_set"]["ELECTRON_DISABLE_SANDBOX"] == "1"
assert "MESA_LOADER_DRIVER_OVERRIDE" in data["env_unset"]
assert "--disable-gpu" not in data["argv"]

ds = json.loads(sys.argv[2])["data"]
assert ds["gpu_mode"] == "sw"
assert ds["env_set"]["GALLIUM_DRIVER"] == "llvmpipe"
assert ds["env_set"]["MESA_LOADER_DRIVER_OVERRIDE"] == "swrast"
assert "--disable-gpu" in ds["argv"]
assert ds["argv"][-1] == "/tmp/board.eprj"
PY
# Confirm dry-run created no runtime instance files, and reports warning if craft64 binary is missing.
test ! -d "$XDG_RUNTIME_DIR/craft64/apps/easyeda-pro"
dry_miss="$(CRAFT64_BIN="$WORK/no-such-craft64" "$APP_TOOL" run easyeda-pro --dry-run --json)"
python3 - "$dry_miss" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and any("craft64 binary not found" in w for w in d["warnings"])
PY

# run --json without --dry-run -> exit 2.
rc=0
"$APP_TOOL" run easyeda-pro --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 2 ]

# --- WPS multi-component ---
mkdir -p "$HOME/Applications/wps/office6"
for c in wpsoffice wps et wpp; do
	printf '#!/usr/bin/env bash\nexit 0\n' >"$HOME/Applications/wps/office6/$c"
	chmod +x "$HOME/Applications/wps/office6/$c"
done
cat >"$HOME/Applications/wps/app.json" <<'JSON'
{
	"schema": 1,
	"id": "wps",
	"name": "WPS Office",
	"domain": "linux",
	"default_component": "wpsoffice",
	"default_component_with_args": "wps",
	"component_env": "WPS_APP",
	"components": {
		"wpsoffice": {"exec": "office6/wpsoffice", "label": "WPS Office"},
		"wps": {"exec": "office6/wps", "label": "Writer"},
		"et": {"exec": "office6/et", "label": "Spreadsheets"},
		"wpp": {"exec": "office6/wpp", "label": "Presentation"}
	},
	"gpu": ["sw"],
	"mime_types": ["application/msword", "application/pdf"],
	"wm_class": "wps"
}
JSON
"$APP_TOOL" register "$HOME/Applications/wps" >/dev/null
wps_desktop="$XDG_DATA_HOME/applications/craft64-wps.desktop"
grep -q '^\[Desktop Action Comp-et\]$' "$wps_desktop"
grep -q '^MimeType=application/msword;application/pdf;$' "$wps_desktop"
w_def="$("$APP_TOOL" run wps --dry-run --json)"
w_arg="$("$APP_TOOL" run wps --dry-run --json -- /tmp/report.docx)"
w_et="$("$APP_TOOL" run wps --component et --dry-run --json)"
w_env="$(WPS_APP=wpp "$APP_TOOL" run wps --dry-run --json)"
python3 - "$w_def" "$w_arg" "$w_et" "$w_env" <<'PY'
import json, sys
assert json.loads(sys.argv[1])["data"]["component"] == "wpsoffice"
assert json.loads(sys.argv[2])["data"]["component"] == "wps"
assert json.loads(sys.argv[3])["data"]["component"] == "et"
assert json.loads(sys.argv[4])["data"]["component"] == "wpp"
PY

# --- Steam custom launcher + post_quit hook ---
mkdir -p "$HOME/Applications/steam"
cat >"$HOME/Applications/steam/launch-steam.sh" <<'EOF'
#!/usr/bin/env bash
touch "$CRAFT64_APP_DIR/.launched"
exit 0
EOF
cat >"$HOME/Applications/steam/cleanup-steam.sh" <<'EOF'
#!/usr/bin/env bash
touch "$HOME/Applications/steam/.cleaned"
EOF
chmod +x "$HOME/Applications/steam/launch-steam.sh" "$HOME/Applications/steam/cleanup-steam.sh"
cat >"$HOME/Applications/steam/app.json" <<'JSON'
{
	"schema": 1,
	"id": "steam",
	"name": "Steam",
	"domain": "linux",
	"launcher": "launch-steam.sh",
	"hooks": {"post_quit": "cleanup-steam.sh"},
	"gpu": ["sw"],
	"wm_class": "steamwebhelper",
	"mime_types": ["x-scheme-handler/steam", "x-scheme-handler/steamlink"]
}
JSON
"$APP_TOOL" register "$HOME/Applications/steam" >/dev/null
dry_steam="$("$APP_TOOL" run steam --dry-run --json)"
python3 - "$dry_steam" <<'PY'
import json, sys
d = json.loads(sys.argv[1])["data"]
assert d["mode"] == "custom_launcher" and d["static_argv"] is None
PY
test ! -e "$HOME/Applications/steam/.launched"
test ! -e "$HOME/Applications/steam/.cleaned"

# ============================================================================
# 2. Stage 1B: Terminal exit passthrough, Risk gate, Multi-instance, APK isolation
# ============================================================================

# --- Foreground terminal exit-code passthrough (including exit 13!) ---
mkdir -p "$HOME/Applications/term-exit"
cat >"$HOME/Applications/term-exit/run.sh" <<'EOF'
#!/usr/bin/env bash
exit "${1:-42}"
EOF
chmod +x "$HOME/Applications/term-exit/run.sh"
cat >"$HOME/Applications/term-exit/app.json" <<'JSON'
{"schema": 1, "id": "term-exit", "name": "Term Exit", "domain": "linux", "ui": "terminal", "exec": "run.sh"}
JSON
"$APP_TOOL" register "$HOME/Applications/term-exit" >/dev/null
grep -q '^Terminal=true$' "$XDG_DATA_HOME/applications/craft64-term-exit.desktop"
rc=0; "$APP_TOOL" run term-exit -- 42 || rc=$?; [ "$rc" -eq 42 ]
rc=0; "$APP_TOOL" run term-exit -- 13 || rc=$?; [ "$rc" -eq 13 ]

# --- Risk confirmation (WeChat) ---
mkdir -p "$HOME/Applications/weixin/app"
cat >"$HOME/Applications/weixin/app/wechat" <<'EOF'
#!/usr/bin/env bash
sleep 30
EOF
chmod +x "$HOME/Applications/weixin/app/wechat"
cat >"$HOME/Applications/weixin/app.json" <<'JSON'
{
	"schema": 1,
	"id": "weixin",
	"name": "WeChat",
	"domain": "linux",
	"exec": "app/wechat",
	"risk": {
		"level": "high",
		"confirm_required": true,
		"summary": "Account-ban risk under binary translation."
	}
}
JSON
# Non-interactive register without --accept-risk -> exit 13.
rc=0
"$APP_TOOL" register "$HOME/Applications/weixin" --json </dev/null >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 13 ]
# Register with --accept-risk succeeds and persists digest.
"$APP_TOOL" register "$HOME/Applications/weixin" --accept-risk --json >/dev/null
# Subsequent run without --accept-risk succeeds immediately (backgrounded).
"$APP_TOOL" run weixin </dev/null >/dev/null 2>&1 &
wx_bg=$!
CLEANUP_PIDS+=("$wx_bg")
sleep 0.4
# Change risk summary -> restart without --accept-risk must fail with 13 WITHOUT killing running instance!
cat >"$HOME/Applications/weixin/app.json" <<'JSON'
{
	"schema": 1,
	"id": "weixin",
	"name": "WeChat",
	"domain": "linux",
	"exec": "app/wechat",
	"risk": {
		"level": "high",
		"confirm_required": true,
		"summary": "Updated account-ban risk summary."
	}
}
JSON
rc=0
"$APP_TOOL" restart weixin </dev/null >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 13 ]
# Running instance MUST still be alive!
st_wx="$("$APP_TOOL" status weixin --json)"
python3 - "$st_wx" <<'PY'
import json, sys
apps = json.loads(sys.argv[1])["data"]["apps"]
assert apps[0]["running"] is True and len(apps[0]["pids"]) >= 1
PY
"$APP_TOOL" quit weixin >/dev/null
wait "$wx_bg" 2>/dev/null || true

# --- Multi-instance strict isolation, detached setsid daemon, active-instance guard & PGID safety ---
mkdir -p "$HOME/Applications/multi-demo"
cat >"$HOME/Applications/multi-demo/app.sh" <<'EOF'
#!/usr/bin/env bash
# Spawn a detached setsid helper that inherits CRAFT64_APP_INSTANCE.
setsid sleep 60 >/dev/null 2>&1 </dev/null &
exec sleep 60
EOF
cat >"$HOME/Applications/multi-demo/post-quit.sh" <<'EOF'
#!/usr/bin/env bash
touch "$HOME/Applications/multi-demo/.post-quit-ran"
EOF
chmod +x "$HOME/Applications/multi-demo/app.sh" "$HOME/Applications/multi-demo/post-quit.sh"
cat >"$HOME/Applications/multi-demo/app.json" <<'JSON'
{
	"schema": 1,
	"id": "multi-demo",
	"name": "Multi Demo",
	"domain": "linux",
	"exec": "app.sh",
	"hooks": {"post_quit": "post-quit.sh"}
}
JSON
"$APP_TOOL" register "$HOME/Applications/multi-demo" >/dev/null
"$APP_TOOL" run multi-demo </dev/null >/dev/null 2>&1 &
m1=$!
"$APP_TOOL" run multi-demo </dev/null >/dev/null 2>&1 &
m2=$!
CLEANUP_PIDS+=("$m1" "$m2")
sleep 0.5

# Active instance must block unregister (exit 14).
rc=0
"$APP_TOOL" unregister multi-demo --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 14 ]

# Get both instance IDs.
st_m="$("$APP_TOOL" status multi-demo --json)"
read -r iid1 iid2 < <(python3 - "$st_m" <<'PY'
import json, sys
insts = json.loads(sys.argv[1])["data"]["apps"][0]["instances"]
assert len(insts) == 2
print(insts[0]["instance_id"], insts[1]["instance_id"])
PY
)

# Kill ONLY instance 1; instance 2 MUST stay completely alive!
"$APP_TOOL" quit multi-demo --instance "$iid1" --json >/dev/null
sleep 0.2
st_after1="$("$APP_TOOL" status multi-demo --json)"
python3 - "$st_after1" "$iid2" <<'PY'
import json, sys
insts = json.loads(sys.argv[1])["data"]["apps"][0]["instances"]
assert len(insts) == 1 and insts[0]["instance_id"] == sys.argv[2]
assert len(insts[0]["pids"]) >= 2
PY
test ! -f "$XDG_RUNTIME_DIR/craft64/apps/multi-demo/$iid1.json"

# PGID safety: unrelated process in its own PGID with stale ledger pointing to dead main PID.
setsid sleep 60 >/dev/null 2>&1 </dev/null &
bystander_pid=$!
CLEANUP_PIDS+=("$bystander_pid")
sleep 0.1
bystander_pgid="$(ps -o pgid= -p "$bystander_pid" | tr -d ' ')"
cat >"$XDG_RUNTIME_DIR/craft64/apps/multi-demo/stale-inst.json" <<JSON
{
	"id": "multi-demo",
	"instance_id": "stale-inst",
	"pid": 99999999,
	"pgid": $bystander_pgid,
	"own_pgid": true,
	"start_time_ticks": 1,
	"started_at": 1
}
JSON
stale_q="$("$APP_TOOL" quit multi-demo --instance stale-inst --json)"
kill -0 "$bystander_pid"
python3 - "$stale_q" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and any("skipped unverified pgid" in w for w in d["warnings"])
PY
kill -KILL "$bystander_pid" 2>/dev/null || true
wait "$bystander_pid" 2>/dev/null || true

# Stop whole app -> kills instance 2 and runs post_quit hook!
"$APP_TOOL" quit multi-demo >/dev/null
wait "$m1" "$m2" 2>/dev/null || true
test -f "$HOME/Applications/multi-demo/.post-quit-ran"

# --- Android APK simultaneous launch & isolation (RAR + Vector Pinball) ---
mkdir -p "$HOME/Applications/atl-rootfs/lib" "$HOME/Applications/rar" "$HOME/Applications/vector-pinball"
cat >"$HOME/Applications/atl-rootfs/lib/ld-musl-aarch64.so.1" <<'EOF'
#!/usr/bin/env bash
# Mock ATL musl loader: stays alive holding the APK path in argv.
exec sleep 60
EOF
chmod +x "$HOME/Applications/atl-rootfs/lib/ld-musl-aarch64.so.1"
touch "$HOME/Applications/rar/app.apk" "$HOME/Applications/vector-pinball/app.apk"
make_png "$HOME/Applications/rar/icon.png"
make_png "$HOME/Applications/vector-pinball/icon.png"
cat >"$HOME/Applications/rar/app.json" <<'JSON'
{"schema": 1, "id": "rar", "name": "RAR", "domain": "android-apk", "apk": "app.apk", "args": ["-w", "960", "-h", "640"], "icon": "icon.png"}
JSON
cat >"$HOME/Applications/vector-pinball/app.json" <<'JSON'
{"schema": 1, "id": "vector-pinball", "name": "Vector Pinball", "domain": "android-apk", "apk": "app.apk", "args": ["-w", "540", "-h", "820"], "icon": "icon.png"}
JSON
"$APP_TOOL" register "$HOME/Applications/rar" >/dev/null
"$APP_TOOL" register "$HOME/Applications/vector-pinball" >/dev/null

"$APP_TOOL" run rar </dev/null >/dev/null 2>&1 &
rar_bg=$!
"$APP_TOOL" run vector-pinball </dev/null >/dev/null 2>&1 &
pin_bg=$!
CLEANUP_PIDS+=("$rar_bg" "$pin_bg")
sleep 0.5

# Quit RAR -> Vector Pinball MUST remain running!
"$APP_TOOL" quit rar >/dev/null
wait "$rar_bg" 2>/dev/null || true
st_apk="$("$APP_TOOL" status --json)"
python3 - "$st_apk" <<'PY'
import json, sys
by_id = {a["id"]: a for a in json.loads(sys.argv[1])["data"]["apps"]}
assert by_id["rar"]["running"] is False
assert by_id["vector-pinball"]["running"] is True
PY
"$APP_TOOL" quit vector-pinball >/dev/null
wait "$pin_bg" 2>/dev/null || true

# Verify craft64-appctl compatibility wrapper delegates cleanly.
"$APPCTL_TOOL" status >/dev/null

# --- unregister + reindex (never resurrects unregistered apps; warns on corrupt manifest) ---
"$APP_TOOL" unregister easyeda-pro >/dev/null
test -d "$HOME/Applications/easyeda-pro"
test ! -f "$desktop_file"
rm -f "$XDG_CACHE_HOME/craft64/apps.tsv"
"$APP_TOOL" reindex --json >/dev/null
! grep -q '^easyeda-pro	' "$XDG_CACHE_HOME/craft64/apps.tsv"
grep -q '^wps	linux	WPS Office	' "$XDG_CACHE_HOME/craft64/apps.tsv"

# Corrupt one registered app.json -> reindex skips with warning while preserving registration.
printf '{invalid json\n' >"$HOME/Applications/term-exit/app.json"
ri_out="$("$APP_TOOL" reindex --json)"
python3 - "$ri_out" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["ok"] is True and any("term-exit" in w for w in d["warnings"])
PY
test -f "$XDG_DATA_HOME/craft64/apps/term-exit.json"

# ============================================================================
# 3. Stage 3: Local install/uninstall (.deb & .apk), craft64-shell, Bash completion
# ============================================================================

# --- Local .deb install & uninstall (preserves user data) ---
deb_stage="$WORK/deb-stage"
mkdir -p "$deb_stage/DEBIAN" "$deb_stage/usr/bin" "$deb_stage/usr/share/applications"
cat >"$deb_stage/DEBIAN/control" <<'EOF'
Package: sample-tool
Version: 1.0
Architecture: arm64
Maintainer: test <test@example.invalid>
Description: Sample ARM64 app
EOF
perl -e '
	my @code = map { hex($_) } qw(d2800000 d2800ba8 d4000001);
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4078, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x4000, 0x4000, $size, $size, 4096);
	print pack("V*", @code);
' >"$deb_stage/usr/bin/sample-tool"
chmod +x "$deb_stage/usr/bin/sample-tool"
cat >"$deb_stage/usr/share/applications/sample-tool.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Sample Tool
Exec=env FOO=1 /usr/bin/sample-tool %U
StartupWMClass=sample-tool
EOF
dpkg-deb --build "$deb_stage" "$WORK/sample-tool.deb" >/dev/null

"$APP_TOOL" install "$WORK/sample-tool.deb" --json >/dev/null
test -f "$HOME/Applications/sample-tool/app.json"
# Re-installing to existing directory must fail (exit 10, no --force).
rc=0
"$APP_TOOL" install "$WORK/sample-tool.deb" --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 10 ]
# User data outside Applications/<id> MUST survive uninstall.
mkdir -p "$XDG_CONFIG_HOME/sample-tool"
printf 'keep-me\n' >"$XDG_CONFIG_HOME/sample-tool/prefs.txt"
"$APP_TOOL" uninstall sample-tool --json >/dev/null
test ! -d "$HOME/Applications/sample-tool"
test -f "$XDG_CONFIG_HOME/sample-tool/prefs.txt"

# --- Local .apk install (zipfile icon extraction + MIME registration) ---
make_png "$WORK/ic_launcher.png"
python3 - "$WORK/demo.apk" "$WORK/ic_launcher.png" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as zf:
	zf.write(sys.argv[2], "res/mipmap-xxhdpi/ic_launcher.png")
	zf.writestr("AndroidManifest.xml", b"stub")
PY
"$APP_TOOL" install "$WORK/demo.apk" --id demo-apk --json >/dev/null
test -L "$HOME/Applications/demo-apk/current"
test -f "$HOME/Applications/demo-apk/current/app.apk"
test -f "$HOME/Applications/demo-apk/current/icon.png"
test -f "$XDG_DATA_HOME/applications/craft64-apk-handler.desktop"
python3 - "$HOME/Applications/demo-apk/app.json" <<'PY'
import json, sys
m = json.loads(open(sys.argv[1]).read())
assert m["name"] != "app", f"APK fallback name must use original filename stem, got {m['name']!r}"
assert m["apk"] == "current/app.apk"
PY
"$APP_TOOL" uninstall demo-apk --json >/dev/null
test ! -d "$HOME/Applications/demo-apk"

# --- kill-active with mock xprop + non-TTY GUI risk confirmation with mock zenity ---
"$APP_TOOL" run multi-demo </dev/null >/dev/null 2>&1 &
ka_bg=$!
CLEANUP_PIDS+=("$ka_bg")
sleep 0.4
ka_pid="$(python3 - "$("$APP_TOOL" status multi-demo --json)" <<'PY'
import json, sys
print(json.loads(sys.argv[1])["data"]["apps"][0]["pids"][0])
PY
)"
cat >"$WORK/bin/xprop" <<EOF
#!/bin/sh
if [ "\$1" = "-root" ]; then
	echo "_NET_ACTIVE_WINDOW(WINDOW): window id # 0x12345"
else
	echo "_NET_WM_PID(CARDINAL) = $ka_pid"
fi
EOF
chmod +x "$WORK/bin/xprop"
"$APP_TOOL" kill-active
wait "$ka_bg" 2>/dev/null || true
python3 - "$("$APP_TOOL" status multi-demo --json)" <<'PY'
import json, sys
assert json.loads(sys.argv[1])["data"]["apps"][0]["running"] is False
PY

# Mock zenity GUI risk dialog on non-TTY launch (deny -> exit 13, accept -> launches and persists).
printf '#!/bin/sh\nexit 1\n' >"$WORK/bin/zenity"
chmod +x "$WORK/bin/zenity"
rc=0
DISPLAY=:99 "$APP_TOOL" run weixin </dev/null >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 13 ]
printf '#!/bin/sh\nexit 0\n' >"$WORK/bin/zenity"
DISPLAY=:99 "$APP_TOOL" run weixin </dev/null >/dev/null 2>&1 &
wx_gui=$!
CLEANUP_PIDS+=("$wx_gui")
sleep 0.3
"$APP_TOOL" quit weixin >/dev/null
wait "$wx_gui" 2>/dev/null || true
rm -f "$WORK/bin/zenity" "$WORK/bin/xprop"

# --- craft64-shell (linux, android /system/bin/sh, darwin, container) ---
mkdir -p "$WORK/linux-root/lib" "$WORK/linux-root/usr/bin"
touch "$WORK/linux-root/lib/ld-linux-aarch64.so.1"
ln -s "$(command -v bash)" "$WORK/linux-root/usr/bin/bash"
out_linux="$("$SHELL_TOOL" linux --rootfs "$WORK/linux-root" -- sh -c 'printf "%s:%s\n" "$CRAFT64_SHELL" "$(echo ok | tr a-z A-Z)"')"
[ "$out_linux" = "linux:OK" ]
out_linux_c="$("$SHELL_TOOL" linux --rootfs "$WORK/linux-root" -c 'printf "%s:c\n" "$CRAFT64_SHELL"')"
[ "$out_linux_c" = "linux:c" ]

# Android shell: MUST pick /system/bin/sh (never toybox sh), handle sequential cmds, pipes, non-zero exit & SIGINT.
mkdir -p "$WORK/android-root/system/bin"
ln -s "$(command -v sh)" "$WORK/android-root/system/bin/sh"
printf '#!/usr/bin/env bash\necho BROKEN_TOYBOX >&2; exit 99\n' >"$WORK/android-root/system/bin/toybox"
chmod +x "$WORK/android-root/system/bin/toybox"
out_android="$("$SHELL_TOOL" android --rootfs "$WORK/android-root" -- /bin/sh -c 'a=$(echo one); b=$(echo two | /usr/bin/tr a-z A-Z); printf "%s:%s:%s:%s\n" "$CRAFT64_SHELL" "$CRAFT64_HOST_THUNKS" "$a" "$b"')"
[ "$out_android" = "android:0:one:TWO" ]
out_android_c="$("$SHELL_TOOL" android --rootfs "$WORK/android-root" -c 'printf "%s:c\n" "$CRAFT64_SHELL"')"
[ "$out_android_c" = "android:c" ]
rc=0
"$SHELL_TOOL" android --rootfs "$WORK/android-root" -- /bin/sh -c 'echo step1 >/dev/null; exit 7' || rc=$?
[ "$rc" -eq 7 ]
# Verify SIGINT to the foreground process group terminates Android command cleanly (simulating Ctrl-C).
python3 - "$SHELL_TOOL" "$WORK/android-root" <<'PY'
import os, signal, subprocess, sys, time
p = subprocess.Popen(
	[sys.argv[1], "android", "--rootfs", sys.argv[2], "--", "/bin/sh", "-c", 'trap "exit 130" INT; /bin/sleep 10'],
	start_new_session=True,
)
time.sleep(0.2)
os.killpg(p.pid, signal.SIGINT)
rc = p.wait(timeout=5)
assert rc != 0, f"expected non-zero exit after SIGINT, got {rc}"
PY

# Darwin shell.
out_darwin="$("$SHELL_TOOL" darwin --prefix "$WORK/darwin-brew" -- sh -c 'printf "%s:%s\n" "$CRAFT64_SHELL" "$CRAFT64_DARWIN_PREFIX"')"
[ "$out_darwin" = "darwin:$WORK/darwin-brew" ]

# Container shell: fails when binfmt --container fails, succeeds and unsets CRAFT64_ROOTFS when ready.
mock_bf="$WORK/mock-binfmt"
mkdir -p "$mock_bf"
printf 'disabled\n' >"$mock_bf/status"
rc=0
CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" "$SHELL_TOOL" container -- true >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 12 ]

# Prepare passing container binfmt + mock podman.
perl -e '
	my @code = map { hex($_) } qw(d2800540 d2800ba8 d4000001);
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4078, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x4000, 0x4000, $size, $size, 4096);
	print pack("V*", @code);
' >"$WORK/mock-static-interp"
chmod +x "$WORK/mock-static-interp"
printf 'enabled\n' >"$mock_bf/status"
cat >"$mock_bf/craft64-aarch64" <<EOF
enabled
interpreter $WORK/mock-static-interp
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
cat >"$WORK/bin/podman" <<'EOF'
#!/usr/bin/env bash
if [ "${1:-}" = "container" ] && [ "${2:-}" = "exists" ]; then
	exit 1
fi
printf 'podman:rootfs=%s:args=%s\n' "${CRAFT64_ROOTFS:-UNSET}" "$*"
EOF
chmod +x "$WORK/bin/podman"
out_ctr="$(CRAFT64_ROOTFS=/host/should/not/leak CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --backend podman --image alpine:latest -- uname -m)"
printf '%s\n' "$out_ctr" | grep -q '^podman:rootfs=UNSET:args=run --rm .*--arch arm64 alpine:latest uname -m$'

# Mock docker backend: ephemeral run, running-container attach, stopped-container start+exec, --ephemeral, and auto-detection.
cat >"$WORK/bin/docker" <<'EOF'
#!/usr/bin/env bash
if [ "${1:-}" = "container" ] && [ "${2:-}" = "inspect" ]; then
	name="${5:-}"
	case "$name" in
		running-box) printf 'true\n'; exit 0 ;;
		stopped-box) printf 'false\n'; exit 0 ;;
		*) exit 1 ;;
	esac
fi
if [ "${1:-}" = "start" ]; then
	printf 'started:%s\n' "${2:-}" >>"${MOCK_DOCKER_LOG:?}"
	exit 0
fi
printf 'docker:rootfs=%s:args=%s\n' "${CRAFT64_ROOTFS:-UNSET}" "$*"
EOF
chmod +x "$WORK/bin/docker"
out_dkr="$(CRAFT64_ROOTFS=/host/should/not/leak CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --backend docker --image alpine:latest -- uname -m)"
printf '%s\n' "$out_dkr" | grep -q '^docker:rootfs=UNSET:args=run --rm .*--platform linux/arm64 alpine:latest uname -m$'
out_dkr_run="$(CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --backend docker --name running-box -- id)"
printf '%s\n' "$out_dkr_run" | grep -q '^docker:rootfs=UNSET:args=exec .*running-box id$'
out_dkr_eph="$(CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --backend docker --name running-box --ephemeral --image ubuntu:24.04 -- id)"
printf '%s\n' "$out_dkr_eph" | grep -q '^docker:rootfs=UNSET:args=run --rm .*--platform linux/arm64 ubuntu:24.04 id$'
: >"$WORK/docker-start.log"
out_dkr_stop="$(MOCK_DOCKER_LOG="$WORK/docker-start.log" CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --backend docker --name stopped-box -- id)"
grep -qx 'started:stopped-box' "$WORK/docker-start.log"
printf '%s\n' "$out_dkr_stop" | grep -q '^docker:rootfs=UNSET:args=exec .*stopped-box id$'
# Environment override CRAFT64_CONTAINER_BACKEND=docker and auto-detection fallback.
out_dkr_env="$(CRAFT64_CONTAINER_BACKEND=docker CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
	"$SHELL_TOOL" container --image alpine:latest -- uname -m)"
printf '%s\n' "$out_dkr_env" | grep -q '^docker:rootfs=UNSET:args=run --rm .*--platform linux/arm64 alpine:latest uname -m$'
if [ ! -x /usr/bin/podman ] && [ ! -x /bin/podman ]; then
	mkdir -p "$WORK/bin-docker-only"
	ln -sf "$WORK/bin/docker" "$WORK/bin-docker-only/docker"
	out_dkr_auto="$(PATH="$WORK/bin-docker-only:/usr/bin:/bin" CRAFT64_BINFMT_PROC="$mock_bf" CRAFT64_BINFMT_BIN="$BINFMT_TOOL" \
		"$SHELL_TOOL" container --image alpine:latest -- uname -m)"
	printf '%s\n' "$out_dkr_auto" | grep -q '^docker:rootfs=UNSET:args=run --rm .*--platform linux/arm64 alpine:latest uname -m$'
fi

# --- Pure-shell Bash completion test (functional + latency) & Zsh syntax check ---
comp_out="$(bash -c '
	source "'"$BASH_COMP"'"
	COMP_WORDS=(craft64 "")
	COMP_CWORD=1
	_craft64
	printf "TOP:%s\n" "${COMPREPLY[*]}"
	COMP_WORDS=(craft64 app run "")
	COMP_CWORD=3
	_craft64
	printf "IDS:%s\n" "${COMPREPLY[*]}"
	COMP_WORDS=(craft64 app run wps --component "")
	COMP_CWORD=5
	_craft64
	printf "COMPS:%s\n" "${COMPREPLY[*]}"
	COMP_WORDS=(craft64 shell container --backend "")
	COMP_CWORD=4
	_craft64
	printf "BACKENDS:%s\n" "${COMPREPLY[*]}"
')"
printf '%s\n' "$comp_out" | grep -q 'TOP:.*app.*shell.*binfmt'
printf '%s\n' "$comp_out" | grep -q 'IDS:.*wps'
printf '%s\n' "$comp_out" | grep -q 'COMPS:.*et'
printf '%s\n' "$comp_out" | grep -q 'BACKENDS:.*podman.*docker.*nerdctl.*distrobox'
if command -v zsh >/dev/null 2>&1; then
	zsh -n "$BASE/tools/completions/_craft64"
fi

# ============================================================================
# 4. Stage 4 (V2): craft64rc, .AppImage + atomic slot upgrade, binfmt-profiles.ini, cgroup v2
# ============================================================================

# Re-register easyeda-pro (was unregistered in Stage 1B) for V2 checks.
"$APP_TOOL" register "$HOME/Applications/easyeda-pro" --no-shortcut --json >/dev/null

# --- 4.1 craft64rc (system + user override precedence) ---
sys_rc="$WORK/sys-craft64rc"
usr_rc="$XDG_CONFIG_HOME/craft64/craft64rc"
mkdir -p "$(dirname "$usr_rc")"
cat >"$sys_rc" <<'INI'
[defaults]
gpu = sw
env.RC_LAYER = system-default
env.RC_ONLY_SYS = yes
args = --sys-flag

[app:easyeda-pro]
env.RC_LAYER = system-app
INI
cat >"$usr_rc" <<'INI'
[defaults]
env.RC_LAYER = user-default
cgroup = off

[app:easyeda-pro]
env.RC_LAYER = user-app
unset_env = RC_ONLY_SYS
extra_args = --user-flag
INI
rc_dry="$(CRAFT64_RC_SYSTEM="$sys_rc" CRAFT64_RC_USER="$usr_rc" "$APP_TOOL" run easyeda-pro --dry-run --json)"
python3 - "$rc_dry" "$sys_rc" "$usr_rc" <<'PY'
import json, sys
d = json.loads(sys.argv[1])["data"]
assert d["gpu_mode"] == "sw", d
assert d["env_set"]["RC_LAYER"] == "user-app", d["env_set"]
assert "RC_ONLY_SYS" not in d["env_set"] and "RC_ONLY_SYS" in d["env_unset"]
assert "--sys-flag" in d["argv"] and "--user-flag" in d["argv"]
assert d["cgroup_mode"] == "off"
assert d["config_files"] == [sys.argv[2], sys.argv[3]]
PY
rm -f "$sys_rc" "$usr_rc"

# --- 4.2 Local .AppImage install (fallback --appimage-extract) + alternating-slot atomic upgrade ---
cat >"$WORK/fake-app.AppImage" <<'EOF'
#!/bin/sh
if [ "$1" = "--appimage-extract" ]; then
	mkdir -p squashfs-root/usr/bin squashfs-root/usr/lib
	printf '#!/bin/sh\necho appimage-v1\n' >squashfs-root/AppRun
	chmod +x squashfs-root/AppRun
	printf '[Desktop Entry]\nType=Application\nName=Fake AppImage\nExec=AppRun\nStartupWMClass=fake-ai\n' >squashfs-root/fake.desktop
	exit 0
fi
exit 0
EOF
chmod +x "$WORK/fake-app.AppImage"
ai_inst="$("$APP_TOOL" install "$WORK/fake-app.AppImage" --id fake-ai --no-shortcut --json)"
python3 - "$ai_inst" "$HOME/Applications/fake-ai" <<'PY'
import json, os, sys
from pathlib import Path
r = json.loads(sys.argv[1])
assert r["ok"] is True and r["data"]["format"] == "appimage" and r["data"]["slot"] == "slot-a"
base = Path(sys.argv[2])
assert os.readlink(base / "current") == "slot-a"
m = json.loads((base / "app.json").read_text())
assert m["exec"] == "current/AppRun" and m["wm_class"] == "fake-ai"
PY

# Atomic alternating-slot upgrade: slot-a -> slot-b, then slot-b -> slot-a, preserving user data.
mkdir -p "$XDG_CONFIG_HOME/fake-ai"
printf 'persist-across-upgrade\n' >"$XDG_CONFIG_HOME/fake-ai/state.txt"
cat >"$WORK/fake-app-v2.AppImage" <<'EOF'
#!/bin/sh
if [ "$1" = "--appimage-extract" ]; then
	mkdir -p squashfs-root/usr/bin
	printf '#!/bin/sh\necho appimage-v2\n' >squashfs-root/AppRun
	chmod +x squashfs-root/AppRun
	printf '[Desktop Entry]\nType=Application\nName=Fake AppImage V2\nExec=AppRun\nStartupWMClass=fake-ai\n' >squashfs-root/fake.desktop
	exit 0
fi
exit 0
EOF
chmod +x "$WORK/fake-app-v2.AppImage"
ai_up="$("$APP_TOOL" upgrade fake-ai "$WORK/fake-app-v2.AppImage" --no-shortcut --json)"
python3 - "$ai_up" "$HOME/Applications/fake-ai" <<'PY'
import json, os, sys
from pathlib import Path
r = json.loads(sys.argv[1])
assert r["ok"] is True and r["data"]["slot"] == "slot-b" and r["data"]["previous_slot"] == "slot-a"
base = Path(sys.argv[2])
assert os.readlink(base / "current") == "slot-b"
assert not (base / "slot-a").exists()
assert json.loads((base / "app.json").read_text())["name"] == "Fake AppImage V2"
PY
grep -q "persist-across-upgrade" "$XDG_CONFIG_HOME/fake-ai/state.txt"
# Upgrading an external app must be rejected (exit 10).
rc=0
"$APP_TOOL" upgrade easyeda-pro "$WORK/fake-app-v2.AppImage" --json >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 10 ]
"$APP_TOOL" uninstall fake-ai --json >/dev/null
test ! -d "$HOME/Applications/fake-ai"
grep -q "persist-across-upgrade" "$XDG_CONFIG_HOME/fake-ai/state.txt"

# --- 4.3 binfmt-profiles.ini auto-generation ---
"$APP_TOOL" reindex --json >/dev/null
bf_ini="$XDG_CACHE_HOME/craft64/binfmt-profiles.ini"
test -f "$bf_ini"
grep -q "id=easyeda-pro" "$bf_ini"
grep -q "arg=--no-sandbox" "$bf_ini"
grep -q "env=ELECTRON_DISABLE_SANDBOX=1" "$bf_ini"

# --- 4.4 cgroup v2 enforcement check (CRAFT64_CGROUP=on fails with 12 when systemd user bus unavailable) ---
rc=0
CRAFT64_CGROUP=on "$APP_TOOL" run easyeda-pro </dev/null >/dev/null 2>&1 || rc=$?
[ "$rc" -eq 12 ]

echo "app_shell integration checks passed"
