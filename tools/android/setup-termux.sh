#!/usr/bin/env bash
set -euo pipefail

# Fetch, verify, and install unmodified official Termux aarch64 Android packages
# (jq, lua54, sqlite, cmatrix + direct library dependencies) into CRaft64's
# Android Bionic rootfs, locally or on a remote RV64 host.
#
# Usage:
#   ./tools/android/setup-termux.sh [--rootfs DIR] [--bin-dir DIR] [--no-test]
#   RV64_HOST=<user@rv64-host> ./tools/android/setup-termux.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
LOCAL_CACHE="$ROOT/build/android/termux-overlay"
ROOTFS="${CRAFT64_ANDROID_ROOTFS:-$HOME/Applications/android-rootfs}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
RV64_HOST="${RV64_HOST:-}"
RUN_TEST=1
PACKAGES=("jq" "lua54" "sqlite" "cmatrix")

while [[ $# -gt 0 ]]; do
	case "$1" in
	--rootfs)
		ROOTFS="$2"
		shift 2
		;;
	--bin-dir)
		BIN_DIR="$2"
		shift 2
		;;
	--no-test)
		RUN_TEST=0
		shift
		;;
	-h|--help)
		sed -n '4,10p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

fetch_termux() {
	mkdir -p "$LOCAL_CACHE"
	if [[ -f "$LOCAL_CACHE/.termux-showcase.ok" && -d "$LOCAL_CACHE/data/data/com.termux/files/usr/bin" ]]; then
		echo "[android-termux] using cached Termux overlay in $LOCAL_CACHE"
		return 0
	fi
	python3 - "$LOCAL_CACHE" "${PACKAGES[@]}" <<'PY'
import gzip, hashlib, io, lzma, os, shutil, subprocess, sys, tarfile, urllib.request

out_dir = sys.argv[1]
roots = sys.argv[2:]
base_url = "https://packages.termux.dev/apt/termux-main/"
idx_url = base_url + "dists/stable/main/binary-aarch64/Packages.gz"

print(f"[android-termux] fetching package index: {idx_url}")
req = urllib.request.Request(idx_url, headers={"User-Agent": "craft64-setup"})
raw = gzip.decompress(urllib.request.urlopen(req, timeout=30).read()).decode("utf-8", "replace")

pkgs = {}
for block in raw.strip().split("\n\n"):
	info = {}
	for line in block.splitlines():
		if ": " in line:
			k, v = line.split(": ", 1)
			info[k] = v
	if "Package" in info:
		pkgs[info["Package"]] = info

seen, order = set(), []
def resolve(name):
	name = name.split(" ")[0].strip()
	if not name or name in seen or name not in pkgs:
		return
	seen.add(name)
	for dep in pkgs[name].get("Depends", "").split(","):
		dep = dep.split("|")[0].strip()
		if dep:
			resolve(dep)
	order.append(name)

for r in roots:
	resolve(r)

print(f"[android-termux] resolved {len(order)} packages: {', '.join(order)}")
deb_dir = os.path.join(out_dir, ".debs")
os.makedirs(deb_dir, exist_ok=True)

for name in order:
	p = pkgs[name]
	rel = p["Filename"]
	sha = p.get("SHA256", "")
	deb_path = os.path.join(deb_dir, os.path.basename(rel))
	if not os.path.exists(deb_path):
		url = base_url + rel
		print(f"[android-termux] downloading {name} ({p.get('Version', '?')})")
		dreq = urllib.request.Request(url, headers={"User-Agent": "craft64-setup"})
		with urllib.request.urlopen(dreq, timeout=60) as resp, open(deb_path, "wb") as f:
			shutil.copyfileobj(resp, f)
	if sha:
		h = hashlib.sha256()
		with open(deb_path, "rb") as f:
			for chunk in iter(lambda: f.read(65536), b""):
				h.update(chunk)
		if h.hexdigest() != sha:
			os.remove(deb_path)
			raise RuntimeError(f"SHA256 mismatch for {name}")
	# Parse ar archive for data.tar.*
	with open(deb_path, "rb") as f:
		magic = f.read(8)
		if magic != b"!<arch>\n":
			raise RuntimeError(f"invalid deb archive: {deb_path}")
		extracted = False
		while True:
			hdr = f.read(60)
			if len(hdr) < 60:
				break
			member = hdr[:16].decode("ascii", "replace").strip().rstrip("/")
			size = int(hdr[48:58].decode("ascii").strip())
			payload = f.read(size)
			if size & 1:
				f.read(1)
			if member.startswith("data.tar"):
				if member.endswith(".xz"):
					tar_bytes = lzma.decompress(payload)
				elif member.endswith(".gz"):
					tar_bytes = gzip.decompress(payload)
				elif member.endswith(".zst"):
					tar_bytes = subprocess.check_output(["zstd", "-dc"], input=payload)
				else:
					tar_bytes = payload
				with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:*") as tf:
					tf.extractall(out_dir)
				extracted = True
				break
		if not extracted:
			raise RuntimeError(f"no data.tar.* found in {deb_path}")

shutil.rmtree(deb_dir, ignore_errors=True)
with open(os.path.join(out_dir, ".termux-showcase.ok"), "w", encoding="utf-8") as mf:
	mf.write(" ".join(order) + "\n")
print("[android-termux] overlay prepared")
PY
}

install_wrappers() {
	cat <<'SH'
set -euo pipefail
ROOTFS="$1"
BIN_DIR="$2"
APP_DIR="$HOME/Applications/android"
ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$BIN_DIR" "$APP_DIR" "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

TERMUX_USR="/data/data/com.termux/files/usr"

write_wrap() {
	local name="$1"
	local guest_bin="$2"
	cat >"$APP_DIR/run-android-$name.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="\${CRAFT64_BIN:-\$(command -v craft64 || echo "\$HOME/.local/bin/craft64")}"
ROOTFS="\${CRAFT64_ANDROID_ROOTFS:-$ROOTFS}"
export CRAFT64_HOST_THUNKS=0
export LD_LIBRARY_PATH="$TERMUX_USR/lib:/system/lib64:/apex/com.android.runtime/lib64/bionic"
export TERMINFO="$TERMUX_USR/share/terminfo"
exec "\$CRAFT64" --desktop --rootfs "\$ROOTFS" -- "\$ROOTFS$TERMUX_USR/bin/$guest_bin" "\$@"
EOF
	chmod 755 "$APP_DIR/run-android-$name.sh"
	ln -sfn "$APP_DIR/run-android-$name.sh" "$BIN_DIR/craft64-android-$name"
}

write_wrap "jq" "jq"
write_wrap "lua" "lua5.4"
write_wrap "sqlite3" "sqlite3"
write_wrap "cmatrix" "cmatrix"

# Interactive Termux showcase shell (callable directly or from desktop shortcut).
cat >"$APP_DIR/demo-android-termux.sh" <<'EOF'
#!/usr/bin/env bash
set -u
export PATH="$HOME/.local/bin:$PATH"
SHIM_DIR="$HOME/Applications/android/termux-shims"
mkdir -p "$SHIM_DIR"
ln -sfn "$HOME/.local/bin/craft64-android-jq" "$SHIM_DIR/jq"
ln -sfn "$HOME/.local/bin/craft64-android-lua" "$SHIM_DIR/lua"
ln -sfn "$HOME/.local/bin/craft64-android-sqlite3" "$SHIM_DIR/sqlite3"
ln -sfn "$HOME/.local/bin/craft64-android-cmatrix" "$SHIM_DIR/cmatrix"
if [[ -x "$HOME/.local/bin/craft64-android-toybox" ]]; then
	ln -sfn "$HOME/.local/bin/craft64-android-toybox" "$SHIM_DIR/toybox"
fi
export PATH="$SHIM_DIR:$PATH"

printf '\033[1;32m============================================================\033[0m\n'
printf '\033[1;32m  CRaft64 Android Termux (Unmodified aarch64 Packages)\033[0m\n'
printf '\033[1;32m============================================================\033[0m\n\n'
printf '\033[1;36m[1/3] Termux jq 1.8.2 (aarch64):\033[0m\n'
printf '{"runtime":"CRaft64","guest":"Termux-aarch64","nums":[1,2,3,4]}\n' | \
	jq -C '{runtime, guest, sum: (.nums | add)}'
printf '\n\033[1;36m[2/3] Termux Lua 5.4.9 (aarch64):\033[0m\n'
lua -e 'print("Hello from " .. _VERSION .. " running on CRaft64! 6*7=" .. (6*7))'
printf '\n\033[1;36m[3/3] Termux SQLite 3.55.0 (aarch64):\033[0m\n'
sqlite3 -box :memory: "CREATE TABLE apps(name TEXT, abi TEXT); INSERT INTO apps VALUES('jq','android-aarch64'),('lua5.4','android-aarch64'),('sqlite3','android-aarch64'),('cmatrix','android-aarch64'); SELECT * FROM apps;"
printf '\n\033[1;33mTry commands:\033[0m jq, lua, sqlite3, cmatrix -b -u 4, toybox (or exit to close)\n\n'
cat >"$SHIM_DIR/bashrc" <<'RC'
export PS1='\[\e[1;32m\]termux-aarch64\[\e[0m\]:\w\$ '
RC
exec bash --noprofile --rcfile "$SHIM_DIR/bashrc" -i
EOF

cat >"$APP_DIR/launch-android-termux-desktop.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
DEMO="$HOME/Applications/android/demo-android-termux.sh"
if [[ -t 0 && -t 1 ]]; then
	exec "$DEMO"
fi
for term in qterminal x-terminal-emulator xfce4-terminal lxterminal konsole xterm; do
	if command -v "$term" >/dev/null 2>&1; then
		exec "$term" -e "$DEMO"
	fi
done
exec "$DEMO"
EOF
chmod 755 "$APP_DIR/demo-android-termux.sh" "$APP_DIR/launch-android-termux-desktop.sh"
ln -sfn "$APP_DIR/launch-android-termux-desktop.sh" "$BIN_DIR/craft64-android-termux"

# Generate 128x128 Termux icon (dark terminal square with bright green ">_" glyph).
python3 - "$ICON_DIR/craft64-android-termux.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 24, 29, 36, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 58, 198, 126
		# Draw ">" chevron (x in 28..58, y in 38..90)
		if 28 <= x <= 58:
			cy_top = 38 + (x - 28) * 0.85
			cy_bot = 90 - (x - 28) * 0.85
			if abs(y - cy_top) <= 5.5 or abs(y - cy_bot) <= 5.5:
				if y <= 66 and abs(y - cy_top) <= 5.5 or y >= 62 and abs(y - cy_bot) <= 5.5:
					r, g, b, a = 232, 245, 238, 255
		# Draw "_" underscore bar (x in 66..100, y in 79..89)
		if 66 <= x <= 100 and 79 <= y <= 89:
			r, g, b, a = 68, 224, 142, 255
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-android-termux.png" "$XDG_ICONS/craft64-android-termux.png"

cat >"$XDG_APPS/craft64-android-termux.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Termux
Comment=Android terminal environment (jq, Lua, SQLite, cmatrix)
Exec=$APP_DIR/launch-android-termux-desktop.sh
Icon=$XDG_ICONS/craft64-android-termux.png
Terminal=false
Categories=System;TerminalEmulator;
EOF
chmod 755 "$XDG_APPS/craft64-android-termux.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-android-termux.desktop" "$HOME/Desktop/Android-Termux.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Android-Termux.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Android-Termux.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/Android-Termux.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
SH
}

fetch_termux

if [[ -n "$RV64_HOST" ]]; then
	echo "[android-termux] deploying Termux overlay to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/Applications/android-rootfs"'
	tar -C "$LOCAL_CACHE" -czf - data | \
		ssh "$RV64_HOST" 'tar -C "$HOME/Applications/android-rootfs" -xzf -'
	install_wrappers | ssh "$RV64_HOST" 'bash -s -- "$HOME/Applications/android-rootfs" "$HOME/.local/bin"'
	if [[ "$RUN_TEST" -eq 1 ]]; then
		ssh "$RV64_HOST" 'bash -s' <<'EOF'
set -euo pipefail
printf '{"runtime":"CRaft64","guest":"Android-Termux","nums":[1,2,3,4]}\n' | "$HOME/.local/bin/craft64-android-jq" -c '{runtime, guest, sum: (.nums | add)}'
"$HOME/.local/bin/craft64-android-lua" -e 'print("Termux Lua " .. _VERSION .. " sum=" .. (10+20+12))'
"$HOME/.local/bin/craft64-android-sqlite3" :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
EOF
	fi
else
	if [[ ! -L "$ROOTFS/system/bin/linker64" && ! -x "$ROOTFS/system/bin/linker64" ]]; then
		echo "Android rootfs not found at $ROOTFS — run ./tools/android/setup-rootfs.sh first" >&2
		exit 1
	fi
	cp -a "$LOCAL_CACHE/data" "$ROOTFS/"
	install_wrappers | bash -s -- "$ROOTFS" "$BIN_DIR"
	if [[ "$RUN_TEST" -eq 1 ]]; then
		C64="${CRAFT64_BIN:-$ROOT/build/host/craft64}"
		printf '{"runtime":"CRaft64","guest":"Android-Termux","nums":[1,2,3,4]}\n' | \
			CRAFT64_BIN="$C64" "$BIN_DIR/craft64-android-jq" -c '{runtime, guest, sum: (.nums | add)}'
		CRAFT64_BIN="$C64" "$BIN_DIR/craft64-android-lua" -e 'print("Termux Lua " .. _VERSION .. " sum=" .. (10+20+12))'
		CRAFT64_BIN="$C64" "$BIN_DIR/craft64-android-sqlite3" :memory: "CREATE TABLE t(k TEXT, v INT); INSERT INTO t VALUES('craft64',42),('rv64',256); SELECT k, v FROM t ORDER BY v;"
	fi
fi
echo "[android-termux] done"
