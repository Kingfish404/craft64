#!/usr/bin/env bash
# Build reproducible Debian/Ubuntu .deb packages for RV64GC, RVA22, RVA23, amd64, and arm64.
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
build=${BUILD_ROOT:?}
out=${PACKAGE_DIR:?}
tiers=${PACKAGE_TIERS:-rv64gc rva22 rva23 x86_64 aarch64}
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
	local deb_arch=$3
	local multiarch_dir=$4
	local with_binfmt=$5
	local desc_short=$6
	local desc_body=$7
	local extra_control=$8
	local root="$stage/${pkgname}_${deb_arch}"
	local debfile="${pkgname}_${version}_${deb_arch}.deb"

	install -d \
		"$root/DEBIAN" \
		"$root/usr/bin" \
		"$root/usr/libexec/craft64" \
		"$root/usr/lib/$multiarch_dir/pkgconfig" \
		"$root/usr/include/craft64" \
		"$root/usr/share/craft64" \
		"$root/usr/share/bash-completion/completions" \
		"$root/usr/share/zsh/site-functions" \
		"$root/usr/share/fish/completions" \
		"$root/usr/share/doc/$pkgname"

	install -m755 "$obj/craft64" "$root/usr/bin/craft64"
	install -m755 "$obj/craft64-static" "$root/usr/bin/craft64-static"
	install -m755 "$obj/craft64-compiler-worker" "$root/usr/bin/craft64-compiler-worker"
	install -m755 tools/app/craft64-app "$root/usr/libexec/craft64/craft64-app"
	install -m644 app/schema.json "$root/usr/share/craft64/app-schema.json"
	install -m644 tools/app/craft64_app_pkg.py "$root/usr/share/craft64/craft64_app_pkg.py"
	install -m644 tools/completions/craft64.bash "$root/usr/share/bash-completion/completions/craft64"
	install -m644 tools/completions/_craft64 "$root/usr/share/zsh/site-functions/_craft64"
	install -m644 tools/completions/craft64.fish "$root/usr/share/fish/completions/craft64.fish"
	install -m644 "$obj/libcraft64.a" "$root/usr/lib/$multiarch_dir/libcraft64.a"
	install -m644 include/craft64/*.h "$root/usr/include/craft64/"
	sed -e 's|@PREFIX@|/usr|g' \
		-e "s|@LIBDIR@|/usr/lib/$multiarch_dir|g" \
		-e 's|@INCLUDEDIR@|/usr/include|g' \
		-e "s|@VERSION@|$version|g" \
		packaging/craft64.pc.in > "$root/usr/lib/$multiarch_dir/pkgconfig/craft64.pc"
	chmod 644 "$root/usr/lib/$multiarch_dir/pkgconfig/craft64.pc"

	local recommends_line=""
	if [[ $with_binfmt == 1 ]]; then
		install -d "$root/usr/lib/binfmt.d" "$root/usr/share/binfmts"
		install -m644 packaging/binfmt/craft64-aarch64.conf "$root/usr/lib/binfmt.d/craft64-aarch64.conf"
		install -m644 packaging/binfmt/craft64-aarch64.binfmt "$root/usr/share/binfmts/craft64-aarch64"
		recommends_line=$'Recommends: systemd | binfmt-support\n'
	fi
	cp -a "$shared_rootfs" "$root/usr/share/craft64/rootfs"
	install -m644 LICENSE "$root/usr/share/doc/$pkgname/copyright"

	local installed_kb
	installed_kb=$(du -sk "$root/usr" | awk '{print $1}')

	cat > "$root/DEBIAN/control" <<EOF
Package: $pkgname
Version: $version
Section: devel
Priority: optional
Architecture: $deb_arch
Maintainer: craft64 maintainers <maintainers@craft64.invalid>
Installed-Size: $installed_kb
Depends: libc6 (>= 2.34)
${recommends_line}${extra_control}Description: $desc_short
$desc_body
EOF

	if [[ $with_binfmt == 1 ]]; then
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
	fi

	find "$root" -depth -exec touch -h -d "@$epoch" {} +
	dpkg-deb --root-owner-group --uniform-compression -Zgzip --build "$root" "$stage/$debfile" >/dev/null
	"$repo/tools/check/names.sh" --archive "$stage/$debfile"
	(cd "$stage" && sha256sum "$debfile" > "$debfile.sha256")
}

rv64_desc=$'\tcraft64 executes little-endian AArch64 Linux user programs on RV64 Linux using\n\ta C23 JIT with optional RVA23 scalar and RVV 1.0 vector tiers, parallel AOT\n\tcompilation, and transparent Linux binfmt_misc registration.'
x86_desc=$'\tcraft64 executes little-endian AArch64 Linux, Android, and Darwin user programs\n\ton x86-64 Linux with Direct-VA execution, host library thunks, and transparent\n\tLinux binfmt_misc registration.'
arm64_desc=$'\tcraft64 executes little-endian AArch64 Linux, Android, and Darwin user programs\n\ton AArch64 Linux hosts for isolated sandboxing, cross-personality execution,\n\tand ARMv9/SVE emulation without intercepting native host ELFs.'

for tier in $tiers; do
	case "$tier" in
		rv64gc)
			build_deb "craft64" "$build/release-rv64gc" "riscv64" "riscv64-linux-gnu" 1 \
				"AArch64 Linux userspace compatibility runtime for RV64 Linux (RV64GC universal baseline)" \
				"$rv64_desc" ""
			;;
		rva22)
			build_deb "craft64-rva22" "$build/release-rva22" "riscv64" "riscv64-linux-gnu" 1 \
				"AArch64 Linux userspace compatibility runtime for RV64 Linux (RVA22 scalar + runtime RVV 1.0 tier)" \
				"$rv64_desc" "Provides: craft64
Conflicts: craft64, craft64-rva23
Replaces: craft64, craft64-rva23
"
			;;
		rva23)
			build_deb "craft64-rva23" "$build/release-rva23" "riscv64" "riscv64-linux-gnu" 1 \
				"AArch64 Linux userspace compatibility runtime for RV64 Linux (RVA23 scalar + runtime RVV 1.0 tier)" \
				"$rv64_desc" "Provides: craft64
Conflicts: craft64, craft64-rva22
Replaces: craft64, craft64-rva22
"
			;;
		x86_64)
			build_deb "craft64" "$build/release-x86_64" "amd64" "x86_64-linux-gnu" 1 \
				"AArch64 userspace compatibility runtime for x86-64 Linux" \
				"$x86_desc" ""
			;;
		aarch64)
			build_deb "craft64" "$build/release-aarch64" "arm64" "aarch64-linux-gnu" 0 \
				"AArch64 userspace compatibility runtime for AArch64 Linux" \
				"$arm64_desc" ""
			;;
		*)
			printf 'Unknown deb tier: %s\n' "$tier" >&2
			exit 2
			;;
	esac
done

exec 9<"$out"
flock -x 9
for artifact in "$stage"/*.deb "$stage"/*.deb.sha256; do mv -f "$artifact" "$out/"; done
printf 'Debian packages in %s\n' "$out"
