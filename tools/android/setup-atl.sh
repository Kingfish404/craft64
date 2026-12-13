#!/usr/bin/env bash
set -euo pipefail

# Provision Android Translation Layer (ATL) + standalone ART + bionic_translation
# in a self-contained Alpine Edge aarch64 rootfs ($HOME/Applications/atl-rootfs,
# zero root/sudo required) and deploy real unmodified Android ARM64 APKs:
#   - RAR for Android (official closed-source commercial APK from rarlab.com)
#   - Vector Pinball (Android arm64-v8a Box2D interactive pinball game APK)
# Plus a universal `craft64-android-apk <file.apk>` runner for any user APK.
#
# Usage:
#   ./tools/android/setup-atl.sh [--rootfs DIR] [--apks-dir DIR] [--force]
#   RV64_HOST=<user@rv64-host> ./tools/android/setup-atl.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CACHE_ROOTFS="$ROOT/build/android/atl-rootfs"
CACHE_APKS="$ROOT/build/android/atl-apks"
APP_APKS="$ROOT/build/android/apks"
TARGET_ROOTFS="${CRAFT64_ATL_ROOTFS:-$HOME/Applications/atl-rootfs}"
TARGET_APKS="${CRAFT64_ANDROID_APKS:-$HOME/Applications/android-apks}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
RV64_HOST="${RV64_HOST:-}"
FORCE=0

RAR_URL="https://www.rarlab.com/rar/rar-android-701.123.apk"
PINBALL_URL="https://f-droid.org/repo/com.dozingcatsoftware.bouncy_43.apk"

while [[ $# -gt 0 ]]; do
	case "$1" in
	--rootfs)
		TARGET_ROOTFS="$2"
		shift 2
		;;
	--apks-dir)
		TARGET_APKS="$2"
		shift 2
		;;
	--force)
		FORCE=1
		shift
		;;
	-h|--help)
		sed -n '3,13p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

prepare_atl_rootfs() {
	if [[ "$FORCE" -eq 0 && -f "$CACHE_ROOTFS/.atl-v1.ok" && -x "$CACHE_ROOTFS/usr/bin/android-translation-layer" ]]; then
		echo "[android-atl] using cached Alpine Edge aarch64 ATL rootfs"
		return 0
	fi
	mkdir -p "$CACHE_ROOTFS" "$CACHE_APKS"
	python3 - "$CACHE_ROOTFS" "$CACHE_APKS" <<'PY'
import concurrent.futures, io, os, sys, tarfile, urllib.request, zlib

root = sys.argv[1]
cache = sys.argv[2]
repos = ["main", "community", "testing"]
pkgs = {}
provides = {}

for repo in repos:
	url = f"https://dl-cdn.alpinelinux.org/alpine/edge/{repo}/aarch64/APKINDEX.tar.gz"
	req = urllib.request.Request(url, headers={"User-Agent": "craft64-atl/1.0"})
	with urllib.request.urlopen(req, timeout=30) as resp:
		data = resp.read()
	tf = tarfile.open(fileobj=io.BytesIO(data), mode="r:gz")
	idx = tf.extractfile("APKINDEX").read().decode("utf-8", errors="replace")
	for stanza in idx.split("\n\n"):
		kv = {}
		for line in stanza.splitlines():
			if ":" in line:
				k, v = line.split(":", 1)
				kv[k] = v
		p = kv.get("P")
		if not p:
			continue
		pkgs[p] = (repo, kv)
		provides.setdefault(p, []).append(p)
		for tok in kv.get("p", "").split():
			base = tok.split("=", 1)[0]
			provides.setdefault(base, []).append(p)

def strip_ver(dep):
	for sep in (">=", "<=", "=", ">", "<", "~"):
		if sep in dep:
			dep = dep.split(sep, 1)[0]
	return dep

seeds = [
	"android-translation-layer",
	"wolfssl-jni",
	"font-dejavu",
	"adwaita-icon-theme",
	"mesa-dri-gallium",
	"mesa-egl",
	"mesa-gles",
	"bash",
	"busybox",
	"gsettings-desktop-schemas",
]
resolved = {}
queue = list(seeds)

while queue:
	dep = queue.pop(0)
	if not dep or dep.startswith("!"):
		continue
	base = strip_ver(dep)
	if base == "wolfssl" or base == "so:libwolfssl.so.46":
		base = "wolfssl-jni"
	if base in resolved:
		continue
	cands = provides.get(base)
	if not cands:
		continue
	chosen = base if base in pkgs else sorted(cands, key=lambda n: (n.endswith("-dbg"), "vulkan" in n, len(n)))[0]
	if chosen == "wolfssl":
		chosen = "wolfssl-jni"
	if chosen in resolved:
		continue
	repo, kv = pkgs[chosen]
	resolved[chosen] = (repo, kv)
	for d in kv.get("D", "").split():
		queue.append(d)

print(f"[android-atl] downloading {len(resolved)} Alpine aarch64 packages...")

def download_one(item):
	name, (repo, kv) = item
	fn = f"{name}-{kv['V']}.apk"
	dest = os.path.join(cache, fn)
	if os.path.exists(dest) and os.path.getsize(dest) > 0:
		return name, dest
	url = f"https://dl-cdn.alpinelinux.org/alpine/edge/{repo}/aarch64/{fn}"
	req = urllib.request.Request(url, headers={"User-Agent": "craft64-atl/1.0"})
	with urllib.request.urlopen(req, timeout=60) as resp:
		data = resp.read()
	tmp = dest + ".tmp"
	with open(tmp, "wb") as f:
		f.write(data)
	os.replace(tmp, dest)
	return name, dest

with concurrent.futures.ThreadPoolExecutor(max_workers=12) as ex:
	apk_items = list(ex.map(download_one, resolved.items()))

# Extract wolfssl-jni last so JNI symbols in libwolfssl.so are never clobbered.
apk_items.sort(key=lambda x: (x[0] == "wolfssl-jni", x[0]))

root_abs = os.path.abspath(root)
for _name, path in apk_items:
	with open(path, "rb") as f:
		raw = f.read()
	pos = 0
	streams = []
	while pos < len(raw) and raw[pos:pos + 2] == b"\x1f\x8b":
		dec = zlib.decompressobj(16 + zlib.MAX_WBITS)
		out = dec.decompress(raw[pos:]) + dec.flush()
		streams.append(out)
		consumed = len(raw[pos:]) - len(dec.unused_data)
		if consumed <= 0:
			break
		pos += consumed
	for s in streams:
		if not s:
			continue
		try:
			tf = tarfile.open(fileobj=io.BytesIO(s), mode="r:")
			if any(n.startswith(".SIGN") for n in tf.getnames()):
				continue
			for m in tf.getmembers():
				if m.name.startswith(".") or m.isdev():
					continue
				target = os.path.normpath(os.path.join(root_abs, m.name))
				if not target.startswith(root_abs):
					continue
				if m.isdir():
					os.makedirs(target, exist_ok=True)
				elif m.issym():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					if os.path.lexists(target):
						os.unlink(target)
					os.symlink(m.linkname, target)
				elif m.islnk():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					src = os.path.normpath(os.path.join(root_abs, m.linkname))
					if os.path.lexists(target):
						os.unlink(target)
					if os.path.exists(src):
						os.link(src, target)
				elif m.isfile():
					os.makedirs(os.path.dirname(target), exist_ok=True)
					if os.path.lexists(target):
						os.unlink(target)
					fobj = tf.extractfile(m)
					if fobj is not None:
						with open(target, "wb") as out_f:
							out_f.write(fobj.read())
						try:
							os.chmod(target, m.mode & 0o7777)
						except OSError:
							pass
		except tarfile.TarError:
			continue

for d in ("dev", "proc", "sys", "tmp", "run", "etc", "home", "root", "var/tmp", "var/cache", "usr/lib/art"):
	os.makedirs(os.path.join(root_abs, d), exist_ok=True)

with open(os.path.join(root_abs, ".atl-v1.ok"), "w", encoding="utf-8") as mf:
	mf.write(f"{len(apk_items)}\n")
print("[android-atl] rootfs ready")
PY
}

prepare_apks() {
	mkdir -p "$APP_APKS"
	if [[ ! -s "$APP_APKS/rar-android-701.apk" ]]; then
		echo "[android-atl] downloading official RAR for Android 7.01 APK"
		curl -fsSL -A "Mozilla/5.0" "$RAR_URL" -o "$APP_APKS/rar-android-701.apk.tmp"
		mv -f "$APP_APKS/rar-android-701.apk.tmp" "$APP_APKS/rar-android-701.apk"
	else
		echo "[android-atl] cached: rar-android-701.apk"
	fi
	if [[ ! -s "$APP_APKS/vector-pinball.apk" ]]; then
		echo "[android-atl] downloading Vector Pinball Android APK"
		curl -fsSL -L "$PINBALL_URL" -o "$APP_APKS/vector-pinball.apk.tmp"
		mv -f "$APP_APKS/vector-pinball.apk.tmp" "$APP_APKS/vector-pinball.apk"
	else
		echo "[android-atl] cached: vector-pinball.apk"
	fi
}

install_launchers_script() {
	cat <<'SH'
set -euo pipefail
ROOTFS="$1"
APKS_DIR="$2"
BIN_DIR="$3"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$BIN_DIR" "$APKS_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS" "$HOME/.local/share/android_translation_layer"

cat >"$BIN_DIR/craft64-android-apk" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [[ \$# -lt 1 ]]; then
	echo "Usage: craft64-android-apk <app.apk> [android-translation-layer options...]" >&2
	exit 2
fi
APK="\$1"
shift
CRAFT64="\${CRAFT64_BIN:-\$(command -v craft64 || echo "\$HOME/.local/bin/craft64")}"
ROOTFS="\${CRAFT64_ATL_ROOTFS:-$ROOTFS}"
# Force X11 + GTK4 Cairo + software EGL/GLES inside the ATL guest so desktop
# session variables (WAYLAND_DISPLAY, GSK_RENDERER=gl, GDK_GL=gles) never
# crash GTK4 realization or EGL context rebinding under Xwayland.
unset WAYLAND_DISPLAY GDK_GL
export DISPLAY="\${DISPLAY:-:0}"
if [[ -z "\${XAUTHORITY:-}" && -r "\$HOME/.Xauthority" ]]; then
	export XAUTHORITY="\$HOME/.Xauthority"
fi
export XDG_SESSION_TYPE="x11"
export GDK_BACKEND="x11"
export GSK_RENDERER="cairo"
export CRAFT64_GRAPHICS_THUNKS="\${CRAFT64_ATL_THUNKS:-0}"
export LIBGL_ALWAYS_SOFTWARE="\${CRAFT64_ATL_SWGL:-1}"
export LD_LIBRARY_PATH="/usr/lib:/lib"
export XDG_DATA_DIRS="/usr/share"
export XDG_RUNTIME_DIR="\${XDG_RUNTIME_DIR:-/run/user/\$(id -u)}"
mkdir -p "\$HOME/.local/share/android_translation_layer"
if [[ ! -t 1 ]] && command -v gdbus >/dev/null 2>&1; then
	bus="\${DBUS_SESSION_BUS_ADDRESS:-}"
	[[ -z "\$bus" && -S "\$XDG_RUNTIME_DIR/bus" ]] && bus="unix:path=\$XDG_RUNTIME_DIR/bus"
	if [[ -n "\$bus" ]]; then
		label="\${CRAFT64_APP_LABEL:-\$(basename "\$APK" .apk)}"
		DBUS_SESSION_BUS_ADDRESS="\$bus" gdbus call --session --timeout 2 \\
			--dest org.freedesktop.Notifications \\
			--object-path /org/freedesktop/Notifications \\
			--method org.freedesktop.Notifications.Notify \\
			"\$label" 0 "" "Starting \$label" "Loading Android runtime (~25s)..." "[]" "{}" 6000 \\
			>/dev/null 2>&1 &
	fi
fi
exec "\$CRAFT64" --desktop --rootfs "\$ROOTFS" -- \\
	"\$ROOTFS/lib/ld-musl-aarch64.so.1" /usr/bin/android-translation-layer \\
	-X "-Xnoimage-dex2oat" "\$@" "\$APK"
EOF

cat >"$BIN_DIR/craft64-android-rar" <<EOF
#!/usr/bin/env bash
set -euo pipefail
export CRAFT64_APP_LABEL="RAR"
exec "$BIN_DIR/craft64-android-apk" "$APKS_DIR/rar-android-701.apk" -w 960 -h 640 "\$@"
EOF

cat >"$BIN_DIR/craft64-android-pinball" <<EOF
#!/usr/bin/env bash
set -euo pipefail
export CRAFT64_APP_LABEL="Vector Pinball"
exec "$BIN_DIR/craft64-android-apk" "$APKS_DIR/vector-pinball.apk" -w 540 -h 820 "\$@"
EOF

chmod 755 "$BIN_DIR/craft64-android-apk" "$BIN_DIR/craft64-android-rar" "$BIN_DIR/craft64-android-pinball"

python3 - "$ICON_DIR/craft64-android-rar.png" "$ICON_DIR/craft64-android-pinball.png" <<'PY'
import struct, sys, zlib

def write_png(path, w, h, raw):
	def chunk(tag, data):
		return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
	scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
	png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
	with open(path, "wb") as f:
		f.write(png)

w, h = 128, 128

# Icon 1: RAR stacked archive books (magenta, blue, green + gold clasp)
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 28, 32, 44, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 230, 178, 52
		if 28 <= x <= 100:
			if 28 <= y <= 48:
				r, g, b, a = 196, 46, 134, 255
			elif 52 <= y <= 72:
				r, g, b, a = 42, 118, 214, 255
			elif 76 <= y <= 96:
				r, g, b, a = 48, 172, 86, 255
		if 56 <= x <= 72 and 26 <= y <= 98:
			r, g, b, a = 242, 198, 64, 255
		if 59 <= x <= 69 and 54 <= y <= 70:
			r, g, b, a = 176, 126, 28, 255
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))
write_png(sys.argv[1], w, h, raw)

# Icon 2: Vector Pinball glowing neon bumpers & steel pinball
raw2 = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 14, 18, 34, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 72, 224, 255
		# Three glowing neon bumpers + steel ball
		for bx, by, br, col in (
			(44.0, 44.0, 14.0, (255, 72, 138)),
			(84.0, 44.0, 14.0, (72, 238, 168)),
			(64.0, 74.0, 13.0, (255, 206, 62)),
			(64.0, 100.0, 8.0, (236, 242, 250)),
		):
			d2 = (x - bx) ** 2 + (y - by) ** 2
			if d2 <= br ** 2:
				r, g, b, a = col[0], col[1], col[2], 255
				if br >= 12.0 and d2 <= (br - 4.0) ** 2:
					r, g, b = col[0] // 3, col[1] // 3, col[2] // 3
		o = (y * w + x) * 4
		raw2[o:o+4] = bytes((r, g, b, a))
write_png(sys.argv[2], w, h, raw2)
PY

install -m 644 "$ICON_DIR/craft64-android-rar.png" "$XDG_ICONS/craft64-android-rar.png"
install -m 644 "$ICON_DIR/craft64-android-pinball.png" "$XDG_ICONS/craft64-android-pinball.png"

cat >"$XDG_APPS/craft64-android-rar.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=RAR
Comment=File archiver and extractor (Android arm64-v8a)
Exec=$BIN_DIR/craft64-android-rar
Icon=$XDG_ICONS/craft64-android-rar.png
Terminal=false
Categories=Utility;Archiving;
EOF

cat >"$XDG_APPS/craft64-android-pinball.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Vector Pinball
Comment=Physics arcade pinball game (Android arm64-v8a)
Exec=$BIN_DIR/craft64-android-pinball
Icon=$XDG_ICONS/craft64-android-pinball.png
Terminal=false
Categories=Game;ArcadeGame;
EOF

chmod 755 "$XDG_APPS/craft64-android-rar.desktop" "$XDG_APPS/craft64-android-pinball.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-android-rar.desktop" "$HOME/Desktop/RAR.desktop"
	install -m 755 "$XDG_APPS/craft64-android-pinball.desktop" "$HOME/Desktop/Vector-Pinball.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		for f in "$HOME/Desktop/RAR.desktop" "$HOME/Desktop/Vector-Pinball.desktop"; do
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$f" metadata::trust true 2>/dev/null || true
			DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$f" metadata::trusted true 2>/dev/null || true
		done
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/RAR.desktop" "$HOME/Desktop/Vector-Pinball.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[android-atl] installed craft64-android-apk, craft64-android-rar, craft64-android-pinball"
SH
}

prepare_atl_rootfs
prepare_apks

if [[ -n "$RV64_HOST" ]]; then
	echo "[android-atl] deploying to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/atl-rootfs" "$HOME/Applications/android-apks"'
	if [[ "$FORCE" -eq 1 ]] || ! ssh "$RV64_HOST" '[[ -f "$HOME/Applications/atl-rootfs/.atl-v1.ok" ]]'; then
		if command -v zstd >/dev/null 2>&1 && ssh "$RV64_HOST" 'command -v zstd >/dev/null 2>&1'; then
			tar -C "$CACHE_ROOTFS" -cf - . | zstd -T0 -1 | ssh "$RV64_HOST" 'zstd -dc | tar -C "$HOME/Applications/atl-rootfs" -xf -'
		else
			tar -C "$CACHE_ROOTFS" -czf - . | ssh "$RV64_HOST" 'tar -C "$HOME/Applications/atl-rootfs" -xzf -'
		fi
	else
		echo "[android-atl] remote atl-rootfs already provisioned (use --force to refresh)"
	fi
	scp -q "$APP_APKS/rar-android-701.apk" "$APP_APKS/vector-pinball.apk" "$RV64_HOST:Applications/android-apks/"
	install_launchers_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/Applications/atl-rootfs" "$HOME/Applications/android-apks" "$HOME/.local/bin"'
else
	mkdir -p "$TARGET_ROOTFS" "$TARGET_APKS"
	if [[ "$(cd "$CACHE_ROOTFS" && pwd)" != "$(cd "$TARGET_ROOTFS" && pwd)" ]]; then
		tar -C "$CACHE_ROOTFS" -cf - . | tar -C "$TARGET_ROOTFS" -xf -
	fi
	cp -f "$APP_APKS/rar-android-701.apk" "$APP_APKS/vector-pinball.apk" "$TARGET_APKS/"
	install_launchers_script | bash -s -- "$TARGET_ROOTFS" "$TARGET_APKS" "$BIN_DIR"
fi
echo "[android-atl] done"
