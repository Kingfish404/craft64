#!/usr/bin/env bash
set -euo pipefail

# Provision official Homebrew for ARM64 Linux (arm64_linux) under CRaft64's
# --desktop --rootfs environment (no root/sudo required).
#
# 1) Fetches minimal Ubuntu 24.04 (noble) arm64 CLI tools (git, curl, tar, gzip,
#    xz, bzip2, file, patchelf, gawk, sed, grep, findutils, diffutils, patch,
#    procps, ca-certificates) and extracts them into desktop-rootfs.
# 2) Clones Homebrew/brew and pre-seeds official arm64_linux Portable Ruby.
# 3) Installs $HOME/.local/bin/craft64-brew and $HOME/.local/bin/craft64-brew-run.
#
# Usage:
#   ./tools/linux/setup-homebrew-arm64.sh [--rootfs DIR] [--prefix DIR] [--no-test]
#   RV64_HOST=<user@rv64-host> ./tools/linux/setup-homebrew-arm64.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CACHE="$ROOT/build/linux"
CLI_OVERLAY="$CACHE/arm64-cli-overlay"
BREW_SRC="$CACHE/brew-repo"
RUBY_DIR="$CACHE/portable-ruby"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PREFIX="${HOMEBREW_ARM64_PREFIX:-$HOME/.brew}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
RV64_HOST="${RV64_HOST:-}"
RUN_TEST=1

while [[ $# -gt 0 ]]; do
	case "$1" in
	--rootfs)
		ROOTFS="$2"
		shift 2
		;;
	--prefix)
		PREFIX="$2"
		shift 2
		;;
	--no-test)
		RUN_TEST=0
		shift
		;;
	-h|--help)
		sed -n '3,15p' "$0" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	*)
		echo "Unknown option: $1" >&2
		exit 2
		;;
	esac
done

mkdir -p "$CACHE"

prepare_cli_overlay() {
	if [[ -f "$CLI_OVERLAY/.overlay-v1.ok" && -x "$CLI_OVERLAY/usr/bin/git" && -x "$CLI_OVERLAY/usr/bin/curl" ]]; then
		echo "[homebrew-arm64] using cached Ubuntu 24.04 arm64 CLI overlay"
		return 0
	fi
	rm -rf "$CLI_OVERLAY"
	mkdir -p "$CLI_OVERLAY"
	python3 - "$CLI_OVERLAY" "$CACHE/debs" <<'PY'
import gzip, hashlib, io, lzma, os, re, shutil, subprocess, sys, tarfile, urllib.request

out_dir = sys.argv[1]
deb_dir = sys.argv[2]
base = "http://ports.ubuntu.com/ubuntu-ports/"
indices = [
	"dists/noble/main/binary-arm64/Packages.gz",
	"dists/noble-updates/main/binary-arm64/Packages.gz",
	"dists/noble/universe/binary-arm64/Packages.gz",
	"dists/noble-updates/universe/binary-arm64/Packages.gz",
]

pkgs = {}
for idx in indices:
	print(f"[homebrew-arm64] fetching {idx}")
	raw = gzip.decompress(urllib.request.urlopen(base + idx, timeout=30).read()).decode("utf-8", "replace")
	for block in raw.strip().split("\n\n"):
		info = {}
		for line in block.splitlines():
			if ": " in line:
				k, v = line.split(": ", 1)
				info[k] = v
		name = info.get("Package")
		if name:
			pkgs[name] = info

roots = [
	"git", "curl", "tar", "gzip", "xz-utils", "bzip2", "unzip", "file",
	"patchelf", "patch", "findutils", "sed", "gawk", "grep", "diffutils",
	"procps", "coreutils", "debianutils", "ca-certificates", "libcurl4t64",
	"libcurl3t64-gnutls", "libexpat1", "libpcre2-8-0", "libmagic1t64",
	"libmagic-mgc", "libnghttp2-14", "librtmp1", "libssh-4", "libpsl5t64",
	"libldap2", "libsasl2-2", "libbrotli1", "libkrb5-3", "libgssapi-krb5-2",
	"libk5crypto3", "libkeyutils1", "libcom-err2", "libidn2-0", "libunistring5",
	"libgnutls30t64", "libhogweed6t64", "libnettle8t64", "libgmp10",
	"libtasn1-6", "libp11-kit0", "libmpfr6", "libsigsegv2", "libreadline8t64",
	"libtinfo6", "libproc2-0", "libsystemd0", "liblz4-1", "libzstd1",
	"liblzma5", "libbz2-1.0", "libacl1", "libattr1", "libselinux1",
	"libcap2", "libgcrypt20", "libgpg-error0", "libffi8", "libkrb5support0",
	"libssl3t64", "zlib1g", "libsqlite3-0", "libncursesw6", "libevent-2.1-7t64",
]

skip_prefixes = ("perl", "python3", "systemd", "init", "debconf", "dpkg", "apt", "tzdata", "openssh", "git-man", "locales")
seen, order = set(), []

def resolve(name, depth=0):
	name = re.sub(r":any$", "", name.split(" ")[0].strip())
	if not name or name in seen or name not in pkgs:
		return
	if depth > 0 and any(name == p or name.startswith(p + "-") for p in skip_prefixes):
		return
	seen.add(name)
	for dep_field in ("Pre-Depends", "Depends"):
		for grp in pkgs[name].get(dep_field, "").split(","):
			alts = [re.sub(r":any$", "", a.strip().split(" ")[0]) for a in grp.split("|") if a.strip()]
			chosen = None
			for a in alts:
				if a in pkgs:
					chosen = a
					break
			if chosen:
				resolve(chosen, depth + 1)
	order.append(name)

for r in roots:
	resolve(r, 0)

print(f"[homebrew-arm64] resolved {len(order)} Ubuntu 24.04 arm64 packages")
os.makedirs(deb_dir, exist_ok=True)
extract_kw = {"filter": "fully_trusted"} if sys.version_info >= (3, 12) else {}

for name in order:
	p = pkgs[name]
	rel = p["Filename"]
	sha = p.get("SHA256", "")
	deb_path = os.path.join(deb_dir, os.path.basename(rel))
	if not os.path.exists(deb_path):
		url = base + rel
		with urllib.request.urlopen(url, timeout=60) as resp, open(deb_path, "wb") as f:
			shutil.copyfileobj(resp, f)
	if sha:
		h = hashlib.sha256()
		with open(deb_path, "rb") as f:
			for chunk in iter(lambda: f.read(65536), b""):
				h.update(chunk)
		if h.hexdigest() != sha:
			os.remove(deb_path)
			raise RuntimeError(f"SHA256 mismatch for {name}")
	with open(deb_path, "rb") as f:
		if f.read(8) != b"!<arch>\n":
			raise RuntimeError(f"invalid deb: {deb_path}")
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
				if member.endswith(".zst"):
					tar_bytes = subprocess.check_output(["zstd", "-dc"], input=payload)
				elif member.endswith(".xz"):
					tar_bytes = lzma.decompress(payload)
				elif member.endswith(".gz"):
					tar_bytes = gzip.decompress(payload)
				else:
					tar_bytes = payload
				with tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:*") as tf:
					for m in tf.getmembers():
						if m.name.startswith("./usr/share/doc/") or m.name.startswith("./usr/share/man/") or m.name.startswith("./usr/share/locale/"):
							continue
						tf.extract(m, out_dir, set_attrs=False, **extract_kw)
						target = os.path.join(out_dir, m.name)
						if m.isfile() and not os.path.islink(target):
							os.chmod(target, m.mode & 0o777)
				break

# Ensure libcurl.so symlink exists for apps that dlopen("libcurl.so")
lib_dir = os.path.join(out_dir, "usr/lib/aarch64-linux-gnu")
if os.path.exists(os.path.join(lib_dir, "libcurl.so.4")) and not os.path.exists(os.path.join(lib_dir, "libcurl.so")):
	os.symlink("libcurl.so.4", os.path.join(lib_dir, "libcurl.so"))

with open(os.path.join(out_dir, ".overlay-v1.ok"), "w", encoding="utf-8") as mf:
	mf.write(f"{len(order)}\n")
print("[homebrew-arm64] CLI overlay ready")
PY
}

prepare_brew_and_ruby() {
	if [[ ! -d "$BREW_SRC/.git" ]]; then
		echo "[homebrew-arm64] cloning Homebrew/brew"
		git clone --depth 1 https://github.com/Homebrew/brew.git "$BREW_SRC"
	else
		echo "[homebrew-arm64] using cached Homebrew/brew repo"
	fi
	mkdir -p "$RUBY_DIR"
	python3 - "$BREW_SRC" "$RUBY_DIR" <<'PY'
import hashlib, os, re, shutil, sys, tarfile, urllib.request

brew_src, ruby_dir = sys.argv[1], sys.argv[2]
ver_file = os.path.join(brew_src, "Library/Homebrew/vendor/portable-ruby-version")
plat_file = os.path.join(brew_src, "Library/Homebrew/vendor/portable-ruby-arm64-linux")
if not (os.path.exists(ver_file) and os.path.exists(plat_file)):
	print("[homebrew-arm64] portable-ruby metadata not found; brew will fetch on demand")
	sys.exit(0)

ver = open(ver_file, encoding="utf-8").read().strip()
plat = open(plat_file, encoding="utf-8").read()
sha_m = re.search(r'ruby_SHA=([0-9a-f]{64})', plat)
if not ver or not sha_m:
	print("[homebrew-arm64] could not parse portable-ruby SHA; brew will fetch on demand")
	sys.exit(0)

sha = sha_m.group(1)
marker = os.path.join(ruby_dir, ".ruby.ok")
if os.path.exists(marker) and open(marker).read().strip() == f"{ver}:{sha}":
	print(f"[homebrew-arm64] using cached portable-ruby {ver} (arm64_linux)")
	sys.exit(0)

url = f"https://ghcr.io/v2/homebrew/core/portable-ruby/blobs/sha256:{sha}"
tgz = os.path.join(ruby_dir, f"portable-ruby-{ver}.arm64_linux.bottle.tar.gz")
print(f"[homebrew-arm64] downloading portable-ruby {ver} (arm64_linux)")
req = urllib.request.Request(url, headers={"Authorization": "Bearer QQ==", "User-Agent": "craft64-setup"})
h = hashlib.sha256()
with urllib.request.urlopen(req, timeout=120) as resp, open(tgz, "wb") as out:
	while True:
		chunk = resp.read(65536)
		if not chunk:
			break
		h.update(chunk)
		out.write(chunk)
if h.hexdigest() != sha:
	os.remove(tgz)
	raise RuntimeError(f"portable-ruby sha256 mismatch: got {h.hexdigest()} want {sha}")

shutil.rmtree(os.path.join(ruby_dir, "portable-ruby"), ignore_errors=True)
extract_kw = {"filter": "fully_trusted"} if sys.version_info >= (3, 12) else {}
with tarfile.open(tgz, "r:gz") as tf:
	tf.extractall(ruby_dir, **extract_kw)
os.remove(tgz)
with open(marker, "w", encoding="utf-8") as mf:
	mf.write(f"{ver}:{sha}\n")
print(f"[homebrew-arm64] extracted portable-ruby {ver}")
PY
}

install_wrappers_script() {
	cat <<'SH'
set -euo pipefail
ROOTFS="$1"
PREFIX="$2"
BIN_DIR="$3"
mkdir -p "$PREFIX" "$BIN_DIR" "$PREFIX/Cellar" "$PREFIX/Caskroom" "$PREFIX/bin" "$PREFIX/opt" "$PREFIX/var/homebrew"

# Link portable-ruby/current if pre-seeded
PR_ROOT="$PREFIX/Library/Homebrew/vendor/portable-ruby"
if [[ -d "$PR_ROOT" ]]; then
	ver_dir="$(find "$PR_ROOT" -mindepth 1 -maxdepth 1 -type d ! -name current | head -n 1 || true)"
	if [[ -n "$ver_dir" ]]; then
		ln -sfn "$(basename "$ver_dir")" "$PR_ROOT/current"
	fi
fi

# Ensure ca-certificates bundle is present inside desktop-rootfs
if [[ -r /etc/ssl/certs/ca-certificates.crt ]]; then
	mkdir -p "$ROOTFS/etc/ssl/certs"
	cp -f /etc/ssl/certs/ca-certificates.crt "$ROOTFS/etc/ssl/certs/ca-certificates.crt"
fi

cat >"$BIN_DIR/craft64-brew" <<EOF
#!/usr/bin/env bash
set -euo pipefail
CRAFT64="\${CRAFT64_BIN:-\$(command -v craft64 || echo "\$HOME/.local/bin/craft64")}"
ROOTFS="\${CRAFT64_ROOTFS:-$ROOTFS}"
export HOMEBREW_PREFIX="\${HOMEBREW_PREFIX:-$PREFIX}"
export HOMEBREW_CELLAR="\$HOMEBREW_PREFIX/Cellar"
export HOMEBREW_REPOSITORY="\$HOMEBREW_PREFIX"
export HOMEBREW_NO_AUTO_UPDATE="\${HOMEBREW_NO_AUTO_UPDATE:-1}"
export HOMEBREW_NO_ANALYTICS=1
export HOMEBREW_NO_ENV_HINTS=1
export HOMEBREW_FORCE_VENDOR_RUBY=1
export HOMEBREW_CURL_PATH="/usr/bin/curl"
export HOMEBREW_GIT_PATH="/usr/bin/git"
export SSL_CERT_FILE="/etc/ssl/certs/ca-certificates.crt"
export PATH="\$HOMEBREW_PREFIX/bin:\$HOMEBREW_PREFIX/sbin:/usr/local/bin:/usr/bin:/bin"
rc=0
"\$CRAFT64" --desktop --rootfs "\$ROOTFS" -- "\$ROOTFS/usr/bin/bash" "\$HOMEBREW_PREFIX/bin/brew" "\$@" || rc=\$?
if [[ -e "\$ROOTFS/lib/ld-linux-aarch64.so.1" ]]; then
	mkdir -p "\$HOMEBREW_PREFIX/lib"
	ln -sfn "\$ROOTFS/lib/ld-linux-aarch64.so.1" "\$HOMEBREW_PREFIX/lib/ld.so"
fi
mkdir -p "\$HOMEBREW_PREFIX/shims"
ln -sfn "\$HOME/.local/bin/craft64-brew" "\$HOMEBREW_PREFIX/shims/brew"
for f in "\$HOMEBREW_PREFIX/bin"/*; do
	[[ -e "\$f" ]] || continue
	b="\$(basename "\$f")"
	[[ "\$b" == "brew" ]] && continue
	printf '#!/usr/bin/env bash\nexec "%s/craft64-brew-run" "%s" "\$@"\n' "$BIN_DIR" "\$b" >"\$HOMEBREW_PREFIX/shims/\$b"
	chmod 755 "\$HOMEBREW_PREFIX/shims/\$b"
done
exit \$rc
EOF

cat >"$BIN_DIR/craft64-brew-run" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [[ \$# -lt 1 ]]; then
	echo "Usage: craft64-brew-run <brew-installed-command> [args...]" >&2
	exit 2
fi
CRAFT64="\${CRAFT64_BIN:-\$(command -v craft64 || echo "\$HOME/.local/bin/craft64")}"
ROOTFS="\${CRAFT64_ROOTFS:-$ROOTFS}"
PREFIX="\${HOMEBREW_PREFIX:-$PREFIX}"
if [[ -e "\$ROOTFS/lib/ld-linux-aarch64.so.1" ]]; then
	mkdir -p "\$PREFIX/lib"
	ln -sfn "\$ROOTFS/lib/ld-linux-aarch64.so.1" "\$PREFIX/lib/ld.so"
fi
CMD="\$1"
shift
if [[ "\$CMD" == /* ]]; then
	TARGET="\$CMD"
elif [[ -x "\$PREFIX/bin/\$CMD" ]]; then
	TARGET="\$PREFIX/bin/\$CMD"
elif [[ -x "\$PREFIX/sbin/\$CMD" ]]; then
	TARGET="\$PREFIX/sbin/\$CMD"
else
	echo "Command not found in \$PREFIX/bin: \$CMD" >&2
	exit 127
fi
export LD_LIBRARY_PATH="\$PREFIX/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export PATH="\$PREFIX/bin:\$PREFIX/sbin:/usr/local/bin:/usr/bin:/bin"
exec "\$CRAFT64" --desktop --rootfs "\$ROOTFS" -- "\$TARGET" "\$@"
EOF

chmod 755 "$BIN_DIR/craft64-brew" "$BIN_DIR/craft64-brew-run"

mkdir -p "$PREFIX/shims"
ln -sfn "$BIN_DIR/craft64-brew" "$PREFIX/shims/brew"
for f in "$PREFIX/bin"/*; do
	[[ -e "$f" ]] || continue
	b="$(basename "$f")"
	[[ "$b" == "brew" ]] && continue
	printf '#!/usr/bin/env bash\nexec "%s/craft64-brew-run" "%s" "$@"\n' "$BIN_DIR" "$b" >"$PREFIX/shims/$b"
	chmod 755 "$PREFIX/shims/$b"
done

ICON_DIR="$HOME/Applications/icons"
XDG_ICONS="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/128x128/apps"
XDG_APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$ICON_DIR" "$XDG_ICONS" "$XDG_APPS"

cat >"$PREFIX/demo-linux-homebrew.sh" <<EOF
#!/usr/bin/env bash
set -u
export PATH="$PREFIX/shims:$BIN_DIR:\$PATH"
printf '\033[1;32m============================================================\033[0m\n'
printf '\033[1;32m  Homebrew Linux ARM64 (arm64_linux)\033[0m\n'
printf '\033[1;32m============================================================\033[0m\n\n'
brew --version
printf '\n\033[1;36mInstalled formulae:\033[0m\n'
brew list --formula 2>/dev/null || true
printf '\n\033[1;32mTry:\033[0m brew search cowsay | brew install hello && hello | brew install figlet && figlet "Linux Brew"\n\n'
cat >"$PREFIX/shims/bashrc" <<'RC'
export PS1='\[\e[1;32m\]linux-brew\[\e[0m\]:\w\$ '
RC
exec bash --noprofile --rcfile "$PREFIX/shims/bashrc" -i
EOF

cat >"$PREFIX/launch-linux-homebrew-desktop.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
DEMO="$PREFIX/demo-linux-homebrew.sh"
if [[ -t 0 && -t 1 ]]; then
	exec "\$DEMO"
fi
for term in qterminal x-terminal-emulator xfce4-terminal lxterminal konsole xterm; do
	if command -v "\$term" >/dev/null 2>&1; then
		exec "\$term" -e "\$DEMO"
	fi
done
exec "\$DEMO"
EOF
chmod 755 "$PREFIX/demo-linux-homebrew.sh" "$PREFIX/launch-linux-homebrew-desktop.sh"

python3 - "$ICON_DIR/craft64-linux-homebrew.png" <<'PY'
import struct, sys, zlib

w, h = 128, 128
raw = bytearray(w * h * 4)
for y in range(h):
	for x in range(w):
		dx, dy = abs(x - 63.5), abs(y - 63.5)
		corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
		r = g = b = a = 0
		if corner <= 14.0 ** 2 and dx <= 58.0 and dy <= 58.0:
			r, g, b, a = 24, 42, 36, 255
			if corner >= 10.5 ** 2 or dx >= 54.5 or dy >= 54.5:
				r, g, b = 72, 206, 146
		if 38 <= x <= 82 and 46 <= y <= 96:
			r, g, b, a = 62, 198, 138, 255
		if 82 <= x <= 98 and 54 <= y <= 84 and (x >= 92 or y <= 60 or y >= 78):
			r, g, b, a = 62, 198, 138, 255
		if 34 <= x <= 86 and 32 <= y <= 48:
			r, g, b, a = 246, 250, 246, 255
		o = (y * w + x) * 4
		raw[o:o+4] = bytes((r, g, b, a))

def chunk(tag, data):
	return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

scan = b"".join(b"\x00" + bytes(raw[y*w*4:(y+1)*w*4]) for y in range(h))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(scan, 6)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
	f.write(png)
PY
install -m 644 "$ICON_DIR/craft64-linux-homebrew.png" "$XDG_ICONS/craft64-linux-homebrew.png"

cat >"$XDG_APPS/craft64-linux-homebrew.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Homebrew Linux
Comment=Homebrew package manager for ARM64 Linux (arm64_linux)
Exec=$PREFIX/launch-linux-homebrew-desktop.sh
Icon=$XDG_ICONS/craft64-linux-homebrew.png
Terminal=false
Categories=System;TerminalEmulator;
EOF
chmod 755 "$XDG_APPS/craft64-linux-homebrew.desktop"
if [[ -d "$HOME/Desktop" ]]; then
	install -m 755 "$XDG_APPS/craft64-linux-homebrew.desktop" "$HOME/Desktop/Homebrew-Linux.desktop"
	if command -v gio >/dev/null 2>&1; then
		bus="${DBUS_SESSION_BUS_ADDRESS:-}"
		[[ -z "$bus" && -S "/run/user/$(id -u)/bus" ]] && bus="unix:path=/run/user/$(id -u)/bus"
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Homebrew-Linux.desktop" metadata::trust true 2>/dev/null || true
		DBUS_SESSION_BUS_ADDRESS="$bus" gio set -t string "$HOME/Desktop/Homebrew-Linux.desktop" metadata::trusted true 2>/dev/null || true
	fi
	sleep 0.1
	touch -c "$HOME/Desktop/Homebrew-Linux.desktop"
fi
command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$XDG_APPS" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" >/dev/null 2>&1 || true
echo "[homebrew-arm64] installed craft64-brew, craft64-brew-run, and Homebrew Linux desktop launcher"
SH
}

prepare_cli_overlay
prepare_brew_and_ruby

if [[ -n "$RV64_HOST" ]]; then
	echo "[homebrew-arm64] deploying Ubuntu 24.04 arm64 CLI overlay to $RV64_HOST"
	tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -czf - . | \
		ssh "$RV64_HOST" 'tar -C "$HOME/Applications/desktop-rootfs" -xzf - --keep-directory-symlink'
	echo "[homebrew-arm64] deploying Homebrew ARM64 Linux + Portable Ruby to $RV64_HOST"
	ssh "$RV64_HOST" 'mkdir -p "$HOME/.brew/Library/Homebrew/vendor"'
	if ! ssh "$RV64_HOST" '[[ -x "$HOME/.brew/bin/brew" ]]'; then
		tar -C "$BREW_SRC" -czf - . | \
			ssh "$RV64_HOST" 'tar -C "$HOME/.brew" -xzf -'
	fi
	if [[ -d "$RUBY_DIR/portable-ruby" ]]; then
		tar -C "$RUBY_DIR" -czf - portable-ruby | \
			ssh "$RV64_HOST" 'tar -C "$HOME/.brew/Library/Homebrew/vendor" -xzf -'
	fi
	install_wrappers_script | ssh "$RV64_HOST" 'bash -s -- "$HOME/Applications/desktop-rootfs" "$HOME/.brew" "$HOME/.local/bin"'
	if [[ "$RUN_TEST" -eq 1 ]]; then
		ssh "$RV64_HOST" 'bash -s' <<'EOF'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
craft64-brew --version
craft64-brew install hello
craft64-brew-run hello
EOF
	fi
else
	mkdir -p "$ROOTFS" "$PREFIX/Library/Homebrew/vendor"
	tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -cf - . | tar -C "$ROOTFS" -xf - --keep-directory-symlink
	if [[ ! -x "$PREFIX/bin/brew" ]]; then
		cp -a "$BREW_SRC/." "$PREFIX/"
	fi
	if [[ -d "$RUBY_DIR/portable-ruby" ]]; then
		cp -a "$RUBY_DIR/portable-ruby" "$PREFIX/Library/Homebrew/vendor/"
	fi
	install_wrappers_script | bash -s -- "$ROOTFS" "$PREFIX" "$BIN_DIR"
fi
echo "[homebrew-arm64] done"
