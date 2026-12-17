#!/usr/bin/env bash
set -euo pipefail

# Provision official Homebrew for ARM64 Linux (arm64_linux) under CRaft64's
# --desktop --rootfs environment (no root/sudo required).
#
# Usage:
#   ./tools/linux/setup-homebrew-arm64.sh [--rootfs DIR] [--prefix DIR] [--no-test]
#   RV64_HOST=<user@rv64-host> ./tools/linux/setup-homebrew-arm64.sh

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=tools/lib/common.sh
source "$ROOT/tools/lib/common.sh"

CACHE="$ROOT/build/linux"
CLI_OVERLAY="$CACHE/arm64-cli-overlay"
BREW_SRC="$CACHE/brew-repo"
RUBY_DIR="$CACHE/portable-ruby"
ROOTFS="${CRAFT64_ROOTFS:-$HOME/Applications/desktop-rootfs}"
PREFIX="${HOMEBREW_ARM64_PREFIX:-$HOME/.brew}"
BIN_DIR="${CRAFT64_BIN_DIR:-$HOME/.local/bin}"
RV64_HOST="${RV64_HOST:-}"
RUN_TEST=1

CLI_PKGS=(
	git curl tar gzip xz-utils bzip2 unzip file patchelf patch findutils sed gawk grep
	diffutils procps coreutils debianutils ca-certificates libcurl4t64 libcurl3t64-gnutls
	libexpat1 libpcre2-8-0 libmagic1t64 libmagic-mgc libnghttp2-14 librtmp1 libssh-4
	libpsl5t64 libldap2 libsasl2-2 libbrotli1 libkrb5-3 libgssapi-krb5-2 libk5crypto3
	libkeyutils1 libcom-err2 libidn2-0 libunistring5 libgnutls30t64 libhogweed6t64
	libnettle8t64 libgmp10 libtasn1-6 libp11-kit0 libmpfr6 libsigsegv2 libreadline8t64
	libtinfo6 libproc2-0 libsystemd0 liblz4-1 libzstd1 liblzma5 libbz2-1.0 libacl1
	libattr1 libselinux1 libcap2 libgcrypt20 libgpg-error0 libffi8 libkrb5support0
	libssl3t64 zlib1g libsqlite3-0 libncursesw6 libevent-2.1-7t64
)

while [[ $# -gt 0 ]]; do
	case "$1" in
	--rootfs) ROOTFS="$2"; shift 2 ;;
	--prefix) PREFIX="$2"; shift 2 ;;
	--no-test) RUN_TEST=0; shift ;;
	-h|--help) sed -n '4,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) echo "Unknown option: $1" >&2; exit 2 ;;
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
	python3 -B "$ROOT/tools/lib/apt_fetch.py" \
		--base-url "http://ports.ubuntu.com/ubuntu-ports/" \
		--index "dists/noble/main/binary-arm64/Packages.gz" \
		--index "dists/noble-updates/main/binary-arm64/Packages.gz" \
		--index "dists/noble/universe/binary-arm64/Packages.gz" \
		--index "dists/noble-updates/universe/binary-arm64/Packages.gz" \
		--out "$CLI_OVERLAY" \
		--cache-dir "$CACHE/debs" \
		--extractor python \
		--strip-docs \
		--skip-prefix "perl,python3,systemd,init,debconf,dpkg,apt,tzdata,openssh,git-man,locales" \
		--marker "$CLI_OVERLAY/.overlay-v1.ok" \
		"${CLI_PKGS[@]}"
	local lib_dir="$CLI_OVERLAY/usr/lib/aarch64-linux-gnu"
	if [[ -e "$lib_dir/libcurl.so.4" && ! -e "$lib_dir/libcurl.so" ]]; then
		ln -s libcurl.so.4 "$lib_dir/libcurl.so"
	fi
	echo "[homebrew-arm64] CLI overlay ready"
}

prepare_brew_and_ruby() {
	if [[ ! -d "$BREW_SRC/.git" ]]; then
		echo "[homebrew-arm64] cloning Homebrew/brew"
		git clone --depth 1 https://github.com/Homebrew/brew.git "$BREW_SRC"
	else
		echo "[homebrew-arm64] using cached Homebrew/brew repo"
	fi
	mkdir -p "$RUBY_DIR"
	python3 -B - "$BREW_SRC" "$RUBY_DIR" <<'PY'
import hashlib, os, re, shutil, sys, tarfile, urllib.request

brew_src, ruby_dir = sys.argv[1], sys.argv[2]
ver_file = os.path.join(brew_src, "Library/Homebrew/vendor/portable-ruby-version")
plat_file = os.path.join(brew_src, "Library/Homebrew/vendor/portable-ruby-arm64-linux")
if not (os.path.exists(ver_file) and os.path.exists(plat_file)):
	sys.exit(0)
ver = open(ver_file, encoding="utf-8").read().strip()
sha_m = re.search(r"ruby_SHA=([0-9a-f]{64})", open(plat_file, encoding="utf-8").read())
if not ver or not sha_m:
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
	for chunk in iter(lambda: resp.read(65536), b""):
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
open(marker, "w", encoding="utf-8").write(f"{ver}:{sha}\n")
PY
}

install_wrappers_script() {
	echo 'set -euo pipefail'
	c64_emit_desktop_helper
	cat <<'SH'
ROOTFS=$1 PREFIX=$2 BIN_DIR=$3 ICON_SRC=$4
mkdir -p "$PREFIX" "$BIN_DIR" "$PREFIX/Cellar" "$PREFIX/Caskroom" "$PREFIX/bin" "$PREFIX/opt" "$PREFIX/var/homebrew"
PR_ROOT="$PREFIX/Library/Homebrew/vendor/portable-ruby"
if [[ -d "$PR_ROOT" ]]; then
	ver_dir="$(find "$PR_ROOT" -mindepth 1 -maxdepth 1 -type d ! -name current | head -n 1 || true)"
	[[ -n "$ver_dir" ]] && ln -sfn "$(basename "$ver_dir")" "$PR_ROOT/current"
fi
if [[ -r /etc/ssl/certs/ca-certificates.crt ]]; then
	mkdir -p "$ROOTFS/etc/ssl/certs"
	cp -f /etc/ssl/certs/ca-certificates.crt "$ROOTFS/etc/ssl/certs/ca-certificates.crt"
fi
rm -f "$BIN_DIR/craft64-brew" "$BIN_DIR/craft64-brew-run" \
	"$PREFIX/demo-linux-homebrew.sh" "$PREFIX/launch-linux-homebrew-desktop.sh"
rm -rf "$PREFIX/shims"
install_desktop_entry "craft64-linux-homebrew" "Homebrew Linux" \
	"Homebrew package manager for ARM64 Linux (arm64_linux)" \
	"$BIN_DIR/craft64 shell --terminal" "$ICON_SRC" "System;TerminalEmulator;" "Homebrew-Linux.desktop"
echo "[homebrew-arm64] installed Homebrew Linux ARM64 (enter via: craft64 shell)"
SH
}

prepare_cli_overlay
prepare_brew_and_ruby
ICON_PNG="$CACHE/craft64-linux-homebrew.png"
python3 -B "$ROOT/tools/lib/make_icon.py" --preset linux-homebrew --out "$ICON_PNG"

if [[ -n "$RV64_HOST" ]]; then
	echo "[homebrew-arm64] deploying Ubuntu 24.04 arm64 CLI overlay to $RV64_HOST"
	tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -czf - . | \
		ssh -- "$RV64_HOST" 'tar -C "$HOME/Applications/desktop-rootfs" -xzf - --keep-directory-symlink'
	ssh -- "$RV64_HOST" 'mkdir -p "$HOME/.brew/Library/Homebrew/vendor" "$HOME/Applications/icons"'
	if ! ssh -- "$RV64_HOST" '[[ -x "$HOME/.brew/bin/brew" ]]'; then
		tar -C "$BREW_SRC" -czf - . | ssh -- "$RV64_HOST" 'tar -C "$HOME/.brew" -xzf -'
	fi
	if [[ -d "$RUBY_DIR/portable-ruby" ]]; then
		tar -C "$RUBY_DIR" -czf - portable-ruby | ssh -- "$RV64_HOST" 'tar -C "$HOME/.brew/Library/Homebrew/vendor" -xzf -'
	fi
	scp -q "$ICON_PNG" "$RV64_HOST:Applications/icons/craft64-linux-homebrew.png"
	install_wrappers_script | ssh -- "$RV64_HOST" \
		'bash -s -- "$HOME/Applications/desktop-rootfs" "$HOME/.brew" "$HOME/.local/bin" "$HOME/Applications/icons/craft64-linux-homebrew.png"'
	if [[ "$RUN_TEST" -eq 1 ]]; then
		ssh -- "$RV64_HOST" 'bash -s' <<'EOF'
set -euo pipefail
export PATH="$HOME/.local/bin:$PATH"
craft64 shell brew --version
craft64 shell brew install hello
craft64 shell hello
EOF
	fi
else
	mkdir -p "$ROOTFS" "$PREFIX/Library/Homebrew/vendor"
	tar -C "$CLI_OVERLAY" --exclude=.overlay-v1.ok -cf - . | tar -C "$ROOTFS" -xf - --keep-directory-symlink
	[[ -x "$PREFIX/bin/brew" ]] || cp -a "$BREW_SRC/." "$PREFIX/"
	[[ -d "$RUBY_DIR/portable-ruby" ]] && cp -a "$RUBY_DIR/portable-ruby" "$PREFIX/Library/Homebrew/vendor/"
	install_wrappers_script | bash -s -- "$ROOTFS" "$PREFIX" "$BIN_DIR" "$ICON_PNG"
fi
echo "[homebrew-arm64] done"
