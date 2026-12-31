#!/usr/bin/env bash
set -euo pipefail
kind=release
if [[ ${1:-} == --devkit ]]; then
	kind=devkit
	shift
fi
archives=$(cd "${1:?supply the package directory}" && pwd)
if [[ $kind == devkit ]]; then
	tiers=${PACKAGE_TIERS:-rv64gc rva22 rva23}
else
	tiers=${PACKAGE_TIERS:-rv64gc rva22 rva23 x86_64 aarch64}
fi
temp=$(mktemp -d)
trap 'rm -rf -- "$temp"' EXIT
qemu_rv64=$(command -v "${QEMU_RISCV64:-qemu-riscv64}" || true)
qemu_arm64=$(command -v "${QEMU_AARCH64:-qemu-aarch64}" || true)
arm64_sysroot=${AARCH64_SYSROOT:-/usr/aarch64-linux-gnu}
host_uname=$(uname -m)
exec 9<"$archives"
flock -s 9

for tier in $tiers; do
	if [[ $kind == devkit ]]; then
		kit=( "$archives"/craft64-*-devkit-"$tier".tar.gz )
	else
		kit=( "$archives"/craft64-*-"$tier".tar.gz )
		filtered=()
		for f in "${kit[@]}"; do
			[[ $f == *-devkit-* ]] || filtered+=( "$f" )
		done
		kit=( "${filtered[@]}" )
	fi
	[[ ${#kit[@]} == 1 && -f ${kit[0]} ]]
	archive=${kit[0]##*/}
	test ! -e "$archives/$archive.sha256"
	dest="$temp/$tier"; mkdir "$dest"
	tar -xzf "${kit[0]}" --no-same-owner -C "$dest"
	pkg="$dest/${archive%.tar.gz}"
	(
		cd "$pkg"
		find . -type f ! -path './SHA256SUMS' -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > "$dest/inventory"
		cmp "$dest/inventory" SHA256SUMS
		if readelf -Wl bin/craft64-static | grep 'Requesting program interpreter'; then exit 1; fi
		mkdir "$dest/home" "$dest/tmp"
		expect_binfmt=1
		case "$tier" in
			rv64gc|rva22|rva23)
				[[ -n $qemu_rv64 ]] || { echo "Missing qemu-riscv64 for $tier" >&2; exit 1; }
				# Verify all DT_NEEDED objects resolve from the archive's own LP64D prefix.
				for binary in bin/craft64 bin/craft64-compiler-worker host/lib/*.so*; do
					readelf -Wd "$binary" | awk '/NEEDED/ {gsub(/[][]/,"",$NF); print $NF}' > "$dest/needed"
					while read -r soname; do test -f "host/lib/$soname"; done < "$dest/needed"
				done
				case "$tier" in
					rv64gc)
						model=${GC_CPU:-sifive-u54}
						isa=gc
						;;
					rva22)
						model=${RVA22_CPU:-rv64,zba=true,zbb=true,zbs=true,v=true,vext_spec=v1.0,vlen=256}
						isa=rva22
						;;
					rva23)
						model=${RVA23_CPU:-rv64,zba=true,zbb=true,zbs=true,zicond=true,v=true,vext_spec=v1.0,vlen=256}
						isa=rva23
						;;
				esac
				if [[ $kind == devkit ]]; then
					env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
						QEMU_RISCV64="$qemu_rv64" RV64_CPU="$model" CRAFT64_TEST_ISA="$isa" make --no-print-directory smoke
				else
					for forbidden in tests bench fixtures neon source SOURCES.tsv rootfs/probe.txt; do
						if [[ -e $forbidden ]]; then
							echo "FAIL: end-user release package contains developer artifact: $forbidden" >&2
							exit 1
						fi
					done
					env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
						make --no-print-directory verify
					"$qemu_rv64" -L "$pkg/host" -cpu "$model" "$pkg/bin/craft64" --version >/dev/null
					"$qemu_rv64" -cpu "$model" "$pkg/bin/craft64-static" --version >/dev/null
					if [[ -n ${GUEST_FIXTURE:-} && -x ${GUEST_FIXTURE:-} ]]; then
						out=$("$qemu_rv64" -L "$pkg/host" -cpu "$model" "$pkg/bin/craft64" --rootfs "$pkg/rootfs" -- "$GUEST_FIXTURE")
						[[ $out == *"Hello"* ]] || { echo "Unexpected guest output: $out" >&2; exit 1; }
					fi
				fi
				;;
			x86_64)
				for forbidden in tests bench fixtures neon source SOURCES.tsv rootfs/probe.txt host/lib; do
					if [[ -e $forbidden ]]; then
						echo "FAIL: x86_64 release package contains unexpected artifact: $forbidden" >&2
						exit 1
					fi
				done
				readelf -h bin/craft64 | grep -q 'X86-64'
				env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
					make --no-print-directory verify
				if [[ $host_uname == x86_64 ]]; then
					"$pkg/bin/craft64" --version >/dev/null
					"$pkg/bin/craft64-static" --version >/dev/null
					if [[ -n ${GUEST_FIXTURE:-} && -x ${GUEST_FIXTURE:-} ]]; then
						out=$("$pkg/bin/craft64" --rootfs "$pkg/rootfs" -- "$GUEST_FIXTURE")
						[[ $out == *"Hello"* ]] || { echo "Unexpected x86_64 guest output: $out" >&2; exit 1; }
						out_static=$("$pkg/bin/craft64-static" --rootfs "$pkg/rootfs" -- "$GUEST_FIXTURE")
						[[ $out_static == *"Hello"* ]] || { echo "Unexpected x86_64 static guest output: $out_static" >&2; exit 1; }
					fi
				fi
				;;
			aarch64)
				expect_binfmt=0
				for forbidden in tests bench fixtures neon source SOURCES.tsv rootfs/probe.txt host/lib share/binfmt.d share/binfmts; do
					if [[ -e $forbidden ]]; then
						echo "FAIL: aarch64 release package contains unexpected artifact: $forbidden" >&2
						exit 1
					fi
				done
				readelf -h bin/craft64 | grep -q 'AArch64'
				env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
					make --no-print-directory verify
				if [[ $host_uname == aarch64 ]]; then
					run_arm64=( )
				elif [[ -n $qemu_arm64 ]]; then
					run_arm64=( "$qemu_arm64" -L "$arm64_sysroot" )
				else
					echo "Missing qemu-aarch64 for aarch64 package test" >&2
					exit 1
				fi
				"${run_arm64[@]}" "$pkg/bin/craft64" --version >/dev/null
				if [[ $host_uname == aarch64 ]]; then
					"$pkg/bin/craft64-static" --version >/dev/null
				else
					"$qemu_arm64" "$pkg/bin/craft64-static" --version >/dev/null
				fi
				if [[ -n ${GUEST_FIXTURE:-} && -x ${GUEST_FIXTURE:-} ]]; then
					out=$("${run_arm64[@]}" "$pkg/bin/craft64" --rootfs "$pkg/rootfs" -- "$GUEST_FIXTURE")
					[[ $out == *"Hello"* ]] || { echo "Unexpected aarch64 guest output: $out" >&2; exit 1; }
				fi
				;;
			*)
				echo "Unknown tier: $tier" >&2
				exit 2
				;;
		esac
		# Verify packaged install/uninstall targets into a staging DESTDIR.
		env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
			make --no-print-directory install DESTDIR="$dest/stage" PREFIX=/usr
		test -x "$dest/stage/usr/bin/craft64-static"
		test -x "$dest/stage/usr/libexec/craft64/craft64-app"
		if [[ $expect_binfmt == 1 && $host_uname != aarch64 ]]; then
			test -f "$dest/stage/usr/lib/binfmt.d/craft64-aarch64.conf"
		else
			test ! -e "$dest/stage/usr/lib/binfmt.d/craft64-aarch64.conf"
		fi
		test -f "$dest/stage/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
		env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
			make --no-print-directory uninstall DESTDIR="$dest/stage" PREFIX=/usr
		test ! -e "$dest/stage/usr/bin/craft64-static"
		printf 'damaged\n' >> BUILD-INFO
		if sha256sum --status -c SHA256SUMS; then exit 1; fi
	)
	echo "Package ($kind/$tier) passed, including staged install and manifest corruption detection"
done

verify_deb() {
	local pkgname=$1
	local deb_arch=$2
	local multiarch_dir=$3
	local expect_binfmt=$4
	local debs=( "$archives/${pkgname}"_*_"${deb_arch}".deb )
	[[ ${#debs[@]} == 1 && -f ${debs[0]} ]]
	local deb=${debs[0]##*/}
	test ! -e "$archives/$deb.sha256"
	dpkg-deb --info "${debs[0]}" | grep -q "^ Package: ${pkgname}$"
	dpkg-deb --info "${debs[0]}" | grep -q "^ Architecture: ${deb_arch}$"
	local debroot="$temp/deb-${pkgname}-${deb_arch}"
	dpkg-deb --extract "${debs[0]}" "$debroot"
	test -x "$debroot/usr/bin/craft64"
	test -x "$debroot/usr/bin/craft64-static"
	test -x "$debroot/usr/bin/craft64-compiler-worker"
	test -x "$debroot/usr/libexec/craft64/craft64-app"
	if [[ $expect_binfmt == 1 ]]; then
		test -f "$debroot/usr/lib/binfmt.d/craft64-aarch64.conf"
		test -f "$debroot/usr/share/binfmts/craft64-aarch64"
	else
		test ! -e "$debroot/usr/lib/binfmt.d/craft64-aarch64.conf"
		test ! -e "$debroot/usr/share/binfmts/craft64-aarch64"
	fi
	test -f "$debroot/usr/lib/$multiarch_dir/libcraft64.a"
	test -f "$debroot/usr/lib/$multiarch_dir/pkgconfig/craft64.pc"
	test -f "$debroot/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
	test ! -e "$debroot/usr/share/craft64/rootfs/probe.txt"
	test ! -e "$debroot/usr/share/craft64/tests"
	test ! -e "$debroot/usr/share/craft64/bench"
	if readelf -Wl "$debroot/usr/bin/craft64-static" | grep 'Requesting program interpreter'; then exit 1; fi
	echo "Debian package passed (${pkgname}_${deb_arch})"
}

if [[ $kind == release ]]; then
	if [[ -e "$archives/SHA256SUMS" ]]; then
		echo "FAIL: unexpected top-level SHA256SUMS in release directory" >&2
		exit 1
	fi
	shopt -s nullglob
	src_archives=( "$archives"/craft64-*-src.tar.gz )
	shopt -u nullglob
	if [[ ${#src_archives[@]} -ne 0 ]]; then
		echo "FAIL: unexpected standalone source archive in release directory: ${src_archives[*]}" >&2
		exit 1
	fi
fi
if [[ $kind == release ]] && command -v dpkg-deb >/dev/null 2>&1; then
	for tier in $tiers; do
		case "$tier" in
			rv64gc)  verify_deb craft64       riscv64 riscv64-linux-gnu 1 ;;
			rva22)   verify_deb craft64-rva22 riscv64 riscv64-linux-gnu 1 ;;
			rva23)   verify_deb craft64-rva23 riscv64 riscv64-linux-gnu 1 ;;
			x86_64)  verify_deb craft64       amd64   x86_64-linux-gnu  1 ;;
			aarch64) verify_deb craft64       arm64   aarch64-linux-gnu 0 ;;
		esac
	done
fi
