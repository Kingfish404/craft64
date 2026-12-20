#!/usr/bin/env bash
set -euo pipefail
kind=release
if [[ ${1:-} == --devkit ]]; then
	kind=devkit
	shift
fi
archives=$(cd "${1:?supply the package directory}" && pwd)
temp=$(mktemp -d)
trap 'rm -rf -- "$temp"' EXIT
qemu=$(command -v "${QEMU_RISCV64:-qemu-riscv64}")
exec 9<"$archives"
flock -s 9

for tier in rv64gc rva22 rva23; do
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
	(cd "$archives" && sha256sum --strict -c "$archive.sha256")
	dest="$temp/$tier"; mkdir "$dest"
	tar -xzf "${kit[0]}" --no-same-owner -C "$dest"
	pkg="$dest/${archive%.tar.gz}"
	(
		cd "$pkg"
		find . -type f ! -path './SHA256SUMS' -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > "$dest/inventory"
		cmp "$dest/inventory" SHA256SUMS
		# Verify all DT_NEEDED objects resolve from the archive's own LP64D prefix.
		for binary in bin/craft64 bin/craft64-compiler-worker host/lib/*.so*; do
			readelf -Wd "$binary" | awk '/NEEDED/ {gsub(/[][]/,"",$NF); print $NF}' > "$dest/needed"
			while read -r soname; do test -f "host/lib/$soname"; done < "$dest/needed"
		done
		if readelf -Wl bin/craft64-static | grep 'Requesting program interpreter'; then exit 1; fi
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
		mkdir "$dest/home" "$dest/tmp"
		if [[ $kind == devkit ]]; then
			env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
				QEMU_RISCV64="$qemu" RV64_CPU="$model" CRAFT64_TEST_ISA="$isa" make --no-print-directory smoke
		else
			# End-user release packages must NOT contain developer tests, fixtures, benchmarks or sources.
			for forbidden in tests bench fixtures neon source SOURCES.tsv rootfs/probe.txt; do
				if [[ -e $forbidden ]]; then
					echo "FAIL: end-user release package contains developer artifact: $forbidden" >&2
					exit 1
				fi
			done
			env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
				make --no-print-directory verify
			"$qemu" -L "$pkg/host" -cpu "$model" "$pkg/bin/craft64" --version >/dev/null
			"$qemu" -cpu "$model" "$pkg/bin/craft64-static" --version >/dev/null
			if [[ -n ${GUEST_FIXTURE:-} && -x ${GUEST_FIXTURE:-} ]]; then
				out=$("$qemu" -L "$pkg/host" -cpu "$model" "$pkg/bin/craft64" --rootfs "$pkg/rootfs" -- "$GUEST_FIXTURE")
				[[ $out == *"Hello"* ]] || { echo "Unexpected guest output: $out" >&2; exit 1; }
			fi
		fi
		# Verify packaged install/uninstall targets into a staging DESTDIR.
		env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
			make --no-print-directory install DESTDIR="$dest/stage" PREFIX=/usr
		test -x "$dest/stage/usr/bin/craft64-static"
		test -x "$dest/stage/usr/libexec/craft64/craft64-app"
		test -f "$dest/stage/usr/lib/binfmt.d/craft64-aarch64.conf"
		test -f "$dest/stage/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
		env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
			make --no-print-directory uninstall DESTDIR="$dest/stage" PREFIX=/usr
		test ! -e "$dest/stage/usr/bin/craft64-static"
		printf 'damaged\n' >> BUILD-INFO
		if sha256sum --status -c SHA256SUMS; then exit 1; fi
	)
	echo "Package ($kind/$tier) passed, including staged install and manifest corruption detection"
done

if [[ $kind == release ]] && command -v dpkg-deb >/dev/null 2>&1; then
	for pkgname in craft64 craft64-rva22 craft64-rva23; do
		debs=( "$archives/${pkgname}"_*_riscv64.deb )
		[[ ${#debs[@]} == 1 && -f ${debs[0]} ]]
		deb=${debs[0]##*/}
		(cd "$archives" && sha256sum --strict -c "$deb.sha256")
		dpkg-deb --info "${debs[0]}" | grep -q "^ Package: ${pkgname}$"
		dpkg-deb --info "${debs[0]}" | grep -q '^ Architecture: riscv64$'
		debroot="$temp/deb-$pkgname"
		dpkg-deb --extract "${debs[0]}" "$debroot"
		test -x "$debroot/usr/bin/craft64"
		test -x "$debroot/usr/bin/craft64-static"
		test -x "$debroot/usr/bin/craft64-compiler-worker"
		test -x "$debroot/usr/libexec/craft64/craft64-app"
		test -f "$debroot/usr/lib/binfmt.d/craft64-aarch64.conf"
		test -f "$debroot/usr/share/binfmts/craft64-aarch64"
		test -f "$debroot/usr/lib/riscv64-linux-gnu/libcraft64.a"
		test -f "$debroot/usr/lib/riscv64-linux-gnu/pkgconfig/craft64.pc"
		test -f "$debroot/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
		test ! -e "$debroot/usr/share/craft64/rootfs/probe.txt"
		test ! -e "$debroot/usr/share/craft64/tests"
		test ! -e "$debroot/usr/share/craft64/bench"
		if readelf -Wl "$debroot/usr/bin/craft64-static" | grep 'Requesting program interpreter'; then exit 1; fi
		echo "Debian package passed ($pkgname)"
	done
fi
