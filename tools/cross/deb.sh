#!/usr/bin/env bash
# Build reproducible Debian/Ubuntu .deb packages for RV64GC, RVA22, and RVA23 tiers with binfmt_misc support.
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
build=${BUILD_ROOT:?}
out=${PACKAGE_DIR:?}
mkdir -p "$out"

version=$(awk '/^#define C64_VERSION / {gsub(/"/,"",$3); print $3}' include/craft64/version.h)
epoch=${SOURCE_DATE_EPOCH:-0}
stage=$(mktemp -d "$out/.debstage.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT

# Prepare shared AArch64 runtime rootfs once for all .deb tiers (release mode: no test fixtures).
shared_rootfs="$stage/rootfs"
rootfs_src=${AARCH64_SYSROOT:-${AARCH64_ROOTFS:?}/usr/aarch64-linux-gnu}
tools/cross/rootfs.sh --release "$rootfs_src" "$shared_rootfs"

build_deb() {
	local pkgname=$1
	local obj=$2
	local desc_tier=$3
	local extra_control=$4
	local root="$stage/$pkgname"
	local debfile="${pkgname}_${version}_riscv64.deb"

	install -d \
		"$root/DEBIAN" \
		"$root/usr/bin" \
		"$root/usr/lib/riscv64-linux-gnu/pkgconfig" \
		"$root/usr/include/craft64" \
		"$root/usr/lib/binfmt.d" \
		"$root/usr/share/binfmts" \
		"$root/usr/share/craft64" \
		"$root/usr/share/bash-completion/completions" \
		"$root/usr/share/zsh/site-functions" \
		"$root/usr/share/fish/completions" \
		"$root/usr/share/doc/$pkgname"

	install -m755 "$obj/craft64" "$root/usr/bin/craft64"
	install -m755 "$obj/craft64-static" "$root/usr/bin/craft64-static"
	install -m755 "$obj/craft64-compiler-worker" "$root/usr/bin/craft64-compiler-worker"
	install -m755 tools/app/craft64-app "$root/usr/bin/craft64-app"
	install -m755 tools/shell/craft64-shell "$root/usr/bin/craft64-shell"
	install -m755 tools/binfmt/craft64-binfmt "$root/usr/bin/craft64-binfmt"
	install -m755 tools/desktop/craft64-desktop-register "$root/usr/bin/craft64-desktop-register"
	install -m755 tools/desktop/craft64-appctl "$root/usr/bin/craft64-appctl"
	install -m644 app/schema.json "$root/usr/share/craft64/app-schema.json"
	install -m644 tools/app/craft64_app_pkg.py "$root/usr/share/craft64/craft64_app_pkg.py"
	install -m644 tools/completions/craft64.bash "$root/usr/share/bash-completion/completions/craft64"
	install -m644 tools/completions/_craft64 "$root/usr/share/zsh/site-functions/_craft64"
	install -m644 tools/completions/craft64.fish "$root/usr/share/fish/completions/craft64.fish"
	install -m644 "$obj/libcraft64.a" "$root/usr/lib/riscv64-linux-gnu/libcraft64.a"
	install -m644 include/craft64/*.h "$root/usr/include/craft64/"
	sed -e 's|@PREFIX@|/usr|g' \
		-e 's|@LIBDIR@|/usr/lib/riscv64-linux-gnu|g' \
		-e 's|@INCLUDEDIR@|/usr/include|g' \
		-e "s|@VERSION@|$version|g" \
		packaging/craft64.pc.in > "$root/usr/lib/riscv64-linux-gnu/pkgconfig/craft64.pc"
	chmod 644 "$root/usr/lib/riscv64-linux-gnu/pkgconfig/craft64.pc"

	install -m644 packaging/binfmt/craft64-aarch64.conf "$root/usr/lib/binfmt.d/craft64-aarch64.conf"
	install -m644 packaging/binfmt/craft64-aarch64.binfmt "$root/usr/share/binfmts/craft64-aarch64"
	cp -a "$shared_rootfs" "$root/usr/share/craft64/rootfs"
	install -m644 LICENSE "$root/usr/share/doc/$pkgname/copyright"

	local installed_kb
	installed_kb=$(du -sk "$root/usr" | awk '{print $1}')

	cat > "$root/DEBIAN/control" <<EOF
Package: $pkgname
Version: $version
Section: devel
Priority: optional
Architecture: riscv64
Maintainer: craft64 maintainers <maintainers@craft64.invalid>
Installed-Size: $installed_kb
Depends: libc6 (>= 2.34)
Recommends: systemd | binfmt-support
${extra_control}Description: AArch64 Linux userspace compatibility runtime for RV64 Linux ($desc_tier)
	craft64 executes little-endian AArch64 Linux user programs on RV64 Linux using
	a C23 JIT with optional RVA23 scalar and RVV 1.0 vector tiers, parallel AOT
	compilation, and transparent Linux binfmt_misc registration.
EOF

	cat > "$root/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
	if command -v update-binfmts >/dev/null 2>&1 && [ -f /usr/share/binfmts/craft64-aarch64 ]; then
		update-binfmts --import craft64-aarch64 >/dev/null 2>&1 || true
	elif [ -x /usr/lib/systemd/systemd-binfmt ] && [ -e /proc/sys/fs/binfmt_misc/register ]; then
		/usr/lib/systemd/systemd-binfmt /usr/lib/binfmt.d/craft64-aarch64.conf >/dev/null 2>&1 || true
	fi
	entry=/proc/sys/fs/binfmt_misc/craft64-aarch64
	if [ -f "$entry" ]; then
		off=$(awk '/^offset / {print $2; exit}' "$entry" 2>/dev/null || true)
		magic=$(awk '/^magic / {print tolower($2); exit}' "$entry" 2>/dev/null || true)
		mask=$(awk '/^mask / {print tolower($2); exit}' "$entry" 2>/dev/null || true)
		if [ "$off" != "0" ] || [ "$magic" != "7f454c460201010000000000000000000200b700" ] || [ "$mask" != "fffffffffffffffcfffffffffffffffffeffffff" ]; then
			printf -- '-1\n' > "$entry" 2>/dev/null || true
			printf 'craft64: rolled back malformed binfmt_misc entry (offset=%s magic=%s mask=%s)\n' "$off" "$magic" "$mask" >&2
		fi
	fi
fi
EOF
	chmod 755 "$root/DEBIAN/postinst"

	cat > "$root/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "remove" ] || [ "$1" = "deconfigure" ]; then
	if command -v update-binfmts >/dev/null 2>&1; then
		update-binfmts --package craft64 --remove craft64-aarch64 /usr/bin/craft64 >/dev/null 2>&1 || true
		update-binfmts --package craft64 --remove craft64-aarch64 /usr/bin/craft64-static >/dev/null 2>&1 || true
	fi
	if [ -w /proc/sys/fs/binfmt_misc/craft64-aarch64 ]; then
		printf -- '-1\n' > /proc/sys/fs/binfmt_misc/craft64-aarch64 2>/dev/null || true
	fi
fi
EOF
	chmod 755 "$root/DEBIAN/prerm"

	find "$root" -depth -exec touch -h -d "@$epoch" {} +
	dpkg-deb --root-owner-group --uniform-compression -Zgzip --build "$root" "$stage/$debfile" >/dev/null
	"$repo/tools/check/names.sh" --archive "$stage/$debfile"
	(cd "$stage" && sha256sum "$debfile" > "$debfile.sha256")
}

build_deb "craft64" "$build/release-rv64gc" "RV64GC universal baseline" ""
build_deb "craft64-rva22" "$build/release-rva22" "RVA22 scalar + runtime RVV 1.0 tier" \
	"Provides: craft64
Conflicts: craft64, craft64-rva23
Replaces: craft64, craft64-rva23
"
build_deb "craft64-rva23" "$build/release-rva23" "RVA23 scalar + runtime RVV 1.0 tier" \
	"Provides: craft64
Conflicts: craft64, craft64-rva22
Replaces: craft64, craft64-rva22
"

exec 9<"$out"
flock -x 9
for artifact in "$stage"/*.deb "$stage"/*.deb.sha256; do mv -f "$artifact" "$out/"; done
printf 'Debian packages in %s\n' "$out"
