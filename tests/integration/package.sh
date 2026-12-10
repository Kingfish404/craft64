#!/usr/bin/env bash
set -euo pipefail
archives=$(cd "${1:?supply the package directory}" && pwd)
temp=$(mktemp -d)
trap 'rm -rf -- "$temp"' EXIT
qemu=$(command -v "${QEMU_RISCV64:-qemu-riscv64}")
exec 9<"$archives"
flock -s 9
for tier in rv64gc rva22 rva23; do
    kit=( "$archives"/craft64-*-"$tier".tar.gz )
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
        # Verify all DT_NEEDED objects resolve from the kit's own LP64D prefix.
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
                model=${RVA23_CPU:-${K3_CPU:-rv64,zba=true,zbb=true,zbs=true,zicond=true,v=true,vext_spec=v1.0,vlen=256}}
                isa=rva23
                ;;
        esac
        mkdir "$dest/home" "$dest/tmp"
        env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
            QEMU_RISCV64="$qemu" RV64_CPU="$model" CRAFT64_TEST_ISA="$isa" make --no-print-directory smoke
        # Verify packaged install/uninstall targets into a staging DESTDIR.
        env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
            make --no-print-directory install DESTDIR="$dest/stage" PREFIX=/usr
        test -x "$dest/stage/usr/bin/craft64-static"
        test -x "$dest/stage/usr/bin/craft64-binfmt"
        test -f "$dest/stage/usr/lib/binfmt.d/craft64-aarch64.conf"
        test -f "$dest/stage/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
        env -i PATH=/usr/bin:/bin HOME="$dest/home" TMPDIR="$dest/tmp" LC_ALL=C \
            make --no-print-directory uninstall DESTDIR="$dest/stage" PREFIX=/usr
        test ! -e "$dest/stage/usr/bin/craft64-static"
        printf 'damaged\n' >> fixtures/programs.txt
        if sha256sum --status -c SHA256SUMS; then exit 1; fi
    )
    echo "Offline package passed ($tier), including staged install and manifest corruption detection"
done
if command -v dpkg-deb >/dev/null 2>&1; then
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
        test -x "$debroot/usr/bin/craft64-binfmt"
        test -f "$debroot/usr/lib/binfmt.d/craft64-aarch64.conf"
        test -f "$debroot/usr/share/binfmts/craft64-aarch64"
        test -f "$debroot/usr/lib/riscv64-linux-gnu/libcraft64.a"
        test -f "$debroot/usr/lib/riscv64-linux-gnu/pkgconfig/craft64.pc"
        test -f "$debroot/usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1"
        if readelf -Wl "$debroot/usr/bin/craft64-static" | grep 'Requesting program interpreter'; then exit 1; fi
        echo "Debian package passed ($pkgname)"
    done
fi
