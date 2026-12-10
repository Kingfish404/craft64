#!/usr/bin/env bash
# Assemble the offline runtime, corresponding build inputs and native workloads.
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
build=${BUILD_ROOT:?}
out=${PACKAGE_DIR:?}
mkdir -p "$out"
stage=$(mktemp -d "$out/.stage.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
common="$stage/common"
install -d "$common"/{fixtures,rootfs,host/lib,neon,tools/rv64,tools/bench,lib,include/craft64,share/binfmt.d,share/binfmts,notices,source/craft64}
install -m644 LICENSE "$common"
install -m644 tools/rv64/Makefile "$common"
install tools/rv64/smoke.sh tools/rv64/detect-isa.sh "$common/tools/rv64"
install tools/bench/*.sh tools/bench/measure.py "$common/tools/bench"
install -m644 include/craft64/*.h "$common/include/craft64/"
install -m644 packaging/binfmt/craft64-aarch64.conf "$common/share/binfmt.d/"
install -m644 packaging/binfmt/craft64-aarch64.binfmt "$common/share/binfmts/craft64-aarch64"
cp -R Makefile .github README.md CONTRIBUTING.md SECURITY.md CITATION.cff LICENSE include mk packaging src tests tools docs "$common/source/craft64/"
tools/cross/rootfs.sh "$AARCH64_ROOTFS/usr/aarch64-linux-gnu" "$common/rootfs"
for soname in ld-linux-riscv64-lp64d.so.1 libc.so.6 libm.so.6; do
    install "$RV64_SYSROOT/lib/$soname" "$common/host/lib/"
done
install -m644 "$build/cross/aarch64-linux/programs.txt" "$common/fixtures"
while IFS= read -r f; do install "$build/cross/aarch64-linux/$f" "$common/fixtures/"; done < "$common/fixtures/programs.txt"
for suffix in '' -long; do
    install "$build/neon/scalar-rv64$suffix" "$common/neon/scalar$suffix"
    install "$build/neon/guest$suffix" "$build/neon/native$suffix" "$common/neon"
    install -m644 "$build/neon/expected$suffix" "$common/neon"
done
install -D -m644 tests/embench/workloads.txt "$common/bench/embench/workloads.txt"
for arch in aarch64 rv64; do
    install -D "$build/bench/coremark/$arch/coremark.exe" "$common/bench/coremark/$arch/coremark.exe"
    while IFS= read -r name; do
        file="embench/$arch/src/$name/$name"
        install -D "$build/bench/$file" "$common/bench/$file"
    done < tests/embench/workloads.txt
done
# Use the verified build's source and provenance, including alternate cache locations.
for suite in coremark embench; do
    dir=$(MAKEFLAGS= make -s -C "tests/$suite" OUT="$build/bench/$suite" source-path)
    dst="$common/source/$suite"
    mkdir -p "$dst"
    MAKEFLAGS= make -s -C "tests/$suite" OUT="$build/bench/$suite" source-manifest >> "$common/SOURCES.tsv"
    case "$suite" in
        coremark)
            cp -R "$dir"/{LICENSE.md,README.md,Makefile,linux,posix,core*.c,coremark.h,coremark.md5} "$dst"
            cp "$dir/LICENSE.md" "$common/notices/CoreMark" ;;
        embench)
            cp -R "$dir"/{AUTHORS,COPYING,sconstruct.py,support} "$dst"
            cp -R tests/embench/linux-host "$dst"
            cp "$dir/COPYING" "$common/notices/Embench"
            while IFS= read -r name; do
                mkdir -p "$dst/src/$name"
                if [[ $name != sglib-combined ]]; then
                    cp -R "$dir/src/$name/." "$dst/src/$name/"
                    continue
                fi
                # Use consistent ordering-function names in the distributed C.
                # Preserve notices, macro structure and all algorithmic code.
                src="$dir/src/$name"
                for f in combined.c sglib.h; do
                    sed 's/[c]omparator/ordering/g; s/[C]OMPARATOR/ORDERING/g' "$src/$f" > "$dst/src/$name/$f"
                done
                for cc in "$AARCH64_CC" "$RV64_CC"; do
                    for tree in "$dir" "$dst"; do
                        $cc -O2 -fno-builtin -DGLOBAL_SCALE_FACTOR="$EMBENCH_GSF" -DWARMUP_HEAT=1 \
                            -I"$dst/linux-host" -I"$dst/support" -c "$tree/src/$name/combined.c" -o "$stage/probe.o"
                        if [[ $tree == "$dir" ]]; then cp "$stage/probe.o" "$stage/original.o"
                        else cmp "$stage/original.o" "$stage/probe.o"; fi
                    done
                done
            done < tests/embench/workloads.txt ;;
    esac
done
for spec in arm64 riscv64; do
    cp "/usr/share/doc/libc6-$spec-cross/copyright" "$common/notices/glibc-$spec"
    dpkg-query -W -f='${Package}\t${Version}\n' "libc6-$spec-cross" >> "$common/SYSROOT-PACKAGES"
done
dpkg-query -W -f='${Package}\t${Version}\n' libgcc-s1-arm64-cross libstdc++6-arm64-cross >> "$common/SYSROOT-PACKAGES"
install -m644 /usr/share/common-licenses/{LGPL-2.1,GPL-2,GPL-3} "$common/notices"
awk '/^GCC RUNTIME LIBRARY EXCEPTION$/{p=1} /^libquadmath\//{p=0} p' \
    /usr/share/doc/libgcc-s1-riscv64-cross/copyright > "$common/notices/GCC-runtime"
cat > "$common/README.txt" <<'GUIDE'
craft64 offline runtime for RV64 Linux

Run make verify from this directory, then make smoke on the indicated CPU tier.
Use bin/craft64 --rootfs rootfs -- fixtures/hello-stdio for the dynamic guest.
The static launcher is bin/craft64-static. The process compiler lives beside it.
The host/ directory supplies the LP64D loader and libraries for QEMU -L.
The rootfs/ directory supplies AArch64 libraries to the translated process.

The package Makefile also provides run, coremark, embench, neon, startup and bench.
The benchmark commands require Python 3. Smoke uses Bash, Make and coreutils.
Sources and the technical manual are under source/craft64. The SDK library and
objects for relinking the launcher are in lib/. Upstream workload digests and
source locations are in SOURCES.tsv. The hosted Embench source distribution
uses consistent SGLIB ordering-function names. Packaging checks object equality
with the pinned source on both architectures. Source notices are preserved.
GUIDE
version=$(awk '/^#define C64_VERSION / {gsub(/"/,"",$3); print $3}' include/craft64/types.h)
abi=$(awk '/C64_NATIVE_ABI =/ {gsub(/,/,"",$3); print $3}' src/artifact/artifact.h)
source_id=$(cd "$common/source/craft64" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum)
for tier in rv64gc rva22 rva23; do
    case "$tier" in
        rv64gc) obj="$build/release-rv64gc"; flags=$RV64_CFLAGS ;;
        rva22)  obj="$build/release-rva22";  flags=$RVA22_CFLAGS ;;
        rva23)  obj="$build/release-rva23";  flags=$RVA23_CFLAGS ;;
    esac
    name="craft64-$version-$tier"
    pkg="$stage/$name"
    cp -a "$common" "$pkg"
    mkdir "$pkg/bin"
    install "$obj"/{craft64,craft64-static,craft64-compiler-worker} "$pkg/bin/"
    install -m755 tools/binfmt/craft64-binfmt "$pkg/bin/craft64-binfmt"
    install -m644 "$obj/libcraft64.a" "$obj"/src/cli/{main,options,paths}.o "$pkg/lib/"
    {
        printf 'version=%s\ntier=%s\ncodegen_abi=%s\nflags=%s %s\nembench_gsf=%s\n' "$version" "$tier" "$abi" "$RELEASE_FLAGS" "$flags" "$EMBENCH_GSF"
        printf 'rv64_cc=%s\naarch64_cc=%s\n' "$($RV64_CC --version | sed -n '1p')" "$($AARCH64_CC --version | sed -n '1p')"
        printf 'source_sha256=%s\n' "${source_id%% *}"
        (cd "$pkg" && sha256sum host/lib/* rootfs/usr/aarch64-linux-gnu/lib/*)
        readelf -A "$pkg/bin/craft64" | sed -n 's/^ *Tag_RISCV_arch: /elf_arch=/p'
    } > "$pkg/BUILD-INFO"
    (cd "$pkg" && find . -type f ! -path './SHA256SUMS' -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS)
    tar --sort=name --format=gnu --mtime="@${SOURCE_DATE_EPOCH:-0}" --owner=0 --group=0 --numeric-owner -C "$stage" -cf - "$name" |
        gzip -n -9 > "$stage/$name.tar.gz"
    "$repo/tools/check/names.sh" --archive "$stage/$name.tar.gz"
    (cd "$stage" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256")
done
exec 9<"$out"
flock -x 9
for artifact in "$stage"/*.tar.gz "$stage"/*.sha256; do mv -f "$artifact" "$out/"; done
printf 'Offline packages in %s\n' "$out"
