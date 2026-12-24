#!/usr/bin/env bash
# Assemble end-user multi-arch Linux release archives (rv64gc, rva22, rva23, x86_64, aarch64)
# or developer offline RV64 qualification/benchmark kits (--devkit / PACKAGE_KIND=devkit).
set -euo pipefail
cd "$(dirname "$0")/../.."
repo=$PWD
kind=${PACKAGE_KIND:-release}
if [[ ${1:-} == --devkit ]]; then
	kind=devkit
	shift
fi
build=${BUILD_ROOT:?}
out=${PACKAGE_DIR:?}
if [[ $kind == devkit ]]; then
	tiers=${PACKAGE_TIERS:-rv64gc rva22 rva23}
else
	tiers=${PACKAGE_TIERS:-rv64gc rva22 rva23 x86_64 aarch64}
fi
has_rv64=0
for tier in $tiers; do
	case "$tier" in
		rv64gc|rva22|rva23) has_rv64=1 ;;
	esac
done
mkdir -p "$out"
stage=$(mktemp -d "$out/.stage.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
common="$stage/common"

install -d "$common"/{rootfs,lib,include/craft64,share/craft64,share/bash-completion/completions,share/zsh/site-functions,share/fish/completions,notices}
install -m644 LICENSE "$common"
install -m644 include/craft64/*.h "$common/include/craft64/"
install -m644 app/schema.json "$common/share/craft64/app-schema.json"
install -m644 tools/app/craft64_app_pkg.py "$common/share/craft64/craft64_app_pkg.py"
install -m644 tools/completions/craft64.bash "$common/share/bash-completion/completions/craft64"
install -m644 tools/completions/_craft64 "$common/share/zsh/site-functions/_craft64"
install -m644 tools/completions/craft64.fish "$common/share/fish/completions/craft64.fish"

rootfs_src=${AARCH64_SYSROOT:-${AARCH64_ROOTFS:?}/usr/aarch64-linux-gnu}
if [[ $kind == devkit ]]; then
	tools/cross/rootfs.sh "$rootfs_src" "$common/rootfs"
else
	tools/cross/rootfs.sh --release "$rootfs_src" "$common/rootfs"
fi

cp /usr/share/doc/libc6-arm64-cross/copyright "$common/notices/glibc-arm64"
dpkg-query -W -f='${Package}\t${Version}\n' libc6-arm64-cross libgcc-s1-arm64-cross libstdc++6-arm64-cross >> "$common/SYSROOT-PACKAGES"
install -m644 /usr/share/common-licenses/{LGPL-2.1,GPL-2,GPL-3} "$common/notices"
gcc_copyright=/usr/share/doc/libgcc-s1-arm64-cross/copyright
if [[ $has_rv64 == 1 && -f /usr/share/doc/libgcc-s1-riscv64-cross/copyright ]]; then
	gcc_copyright=/usr/share/doc/libgcc-s1-riscv64-cross/copyright
fi
awk '/^GCC RUNTIME LIBRARY EXCEPTION$/{p=1} /^libquadmath\//{p=0} p' \
	"$gcc_copyright" > "$common/notices/GCC-runtime"

if [[ $has_rv64 == 1 ]]; then
	rv64_extra="$stage/rv64-extra"
	install -d "$rv64_extra"/{host/lib,tools/rv64,notices}
	install tools/rv64/detect-isa.sh "$rv64_extra/tools/rv64"
	for soname in ld-linux-riscv64-lp64d.so.1 libc.so.6 libm.so.6; do
		install "$RV64_SYSROOT/lib/$soname" "$rv64_extra/host/lib/"
	done
	cp /usr/share/doc/libc6-riscv64-cross/copyright "$rv64_extra/notices/glibc-riscv64"
fi

if [[ $kind == devkit ]]; then
	install -d "$common"/{fixtures,neon,tests/integration,tests/bench,source/craft64}
	install -m644 tests/integration/devkit.mk "$common/Makefile"
	install tests/integration/rv64-smoke.sh "$common/tests/integration"
	install tests/bench/*.sh tests/bench/measure.py "$common/tests/bench"
	cp -R Makefile .github README.md CONTRIBUTING.md SECURITY.md CITATION.cff LICENSE app include mk packaging src tests tools docs "$common/source/craft64/"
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
	for suite in coremark embench; do
		dir=$(MAKEFLAGS='' make -s -C "tests/$suite" OUT="$build/bench/$suite" source-path)
		dst="$common/source/$suite"
		mkdir -p "$dst"
		MAKEFLAGS='' make -s -C "tests/$suite" OUT="$build/bench/$suite" source-manifest >> "$common/SOURCES.tsv"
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
	cat > "$common/README.txt" <<'GUIDE'
craft64 developer qualification and benchmark kit for RV64 Linux

Run make verify from this directory, then make smoke on the indicated CPU tier.
Use bin/craft64 --rootfs rootfs -- fixtures/hello-stdio for the dynamic guest.
The static launcher is bin/craft64-static. The process compiler lives beside it.
The host/ directory supplies the LP64D loader and libraries for QEMU -L.
The rootfs/ directory supplies AArch64 libraries to the translated process.

The kit Makefile also provides run, coremark, embench, neon, startup and bench.
The benchmark commands require Python 3. Smoke uses Bash, Make and coreutils.
Sources and the technical manual are under source/craft64. Upstream workload
digests and source locations are in SOURCES.tsv.
GUIDE
else
	install -m644 tools/rv64/Makefile "$common/Makefile"
fi

version=$(awk '/^#define C64_VERSION / {gsub(/"/,"",$3); print $3}' include/craft64/version.h)
calver=$(awk '/^#define C64_CALVER / {gsub(/"/,"",$3); print $3}' include/craft64/version.h)
abi=$(awk '/C64_NATIVE_ABI =/ {gsub(/,/,"",$3); print $3}' src/core/abi/versions.h)
source_id=$(find include src mk Makefile -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum)
for tier in $tiers; do
	case "$tier" in
		rv64gc)
			obj="$build/release-rv64gc"
			flags=$RV64_CFLAGS
			host_arch=riscv64
			tier_cc=$RV64_CC
			with_binfmt=1
			;;
		rva22)
			obj="$build/release-rva22"
			flags=$RVA22_CFLAGS
			host_arch=riscv64
			tier_cc=$RV64_CC
			with_binfmt=1
			;;
		rva23)
			obj="$build/release-rva23"
			flags=$RVA23_CFLAGS
			host_arch=riscv64
			tier_cc=$RV64_CC
			with_binfmt=1
			;;
		x86_64)
			obj="$build/release-x86_64"
			flags=${X86_64_CFLAGS:-}
			host_arch=x86_64
			tier_cc=${X86_64_CC:-cc}
			with_binfmt=1
			;;
		aarch64)
			obj="$build/release-aarch64"
			flags=${AARCH64_HOST_CFLAGS:-}
			host_arch=aarch64
			tier_cc=${AARCH64_HOST_CC:-aarch64-linux-gnu-gcc}
			with_binfmt=0
			;;
		*)
			printf 'Unknown package tier: %s\n' "$tier" >&2
			exit 2
			;;
	esac
	if [[ $kind == devkit ]]; then
		name="craft64-$version-devkit-$tier"
	else
		name="craft64-$version-$tier"
	fi
	pkg="$stage/$name"
	cp -a "$common" "$pkg"
	if [[ $host_arch == riscv64 ]]; then
		cp -a "$rv64_extra"/. "$pkg/"
		dpkg-query -W -f='${Package}\t${Version}\n' libc6-riscv64-cross >> "$pkg/SYSROOT-PACKAGES"
	fi
	if [[ $with_binfmt == 1 ]]; then
		install -d "$pkg/share/binfmt.d" "$pkg/share/binfmts"
		install -m644 packaging/binfmt/craft64-aarch64.conf "$pkg/share/binfmt.d/"
		install -m644 packaging/binfmt/craft64-aarch64.binfmt "$pkg/share/binfmts/craft64-aarch64"
	fi
	if [[ $kind != devkit ]]; then
		case "$host_arch" in
			riscv64)
				cat > "$pkg/README.txt" <<'GUIDE'
craft64 runtime release for RV64 Linux

Run make verify from this directory to validate SHA256SUMS, then install with:
  sudo make install PREFIX=/usr
  sudo make install-binfmt PREFIX=/usr

Or run a dynamic AArch64 binary directly with the bundled runtime rootfs:
  bin/craft64 --rootfs rootfs -- /path/to/aarch64-binary

bin/craft64-static provides a statically linked launcher; bin/craft64-compiler-worker
handles out-of-process compilation. lib/ and include/craft64/ contain the static SDK
library and public C headers. Developer test suites and benchmarks are distributed
separately from end-user runtime releases.
GUIDE
				;;
			x86_64)
				cat > "$pkg/README.txt" <<'GUIDE'
craft64 runtime release for x86-64 Linux

Run make verify from this directory to validate SHA256SUMS, then install with:
  sudo make install PREFIX=/usr
  sudo make install-binfmt PREFIX=/usr

Or run a dynamic AArch64 binary directly with the bundled runtime rootfs:
  bin/craft64 --rootfs rootfs -- /path/to/aarch64-binary

bin/craft64-static provides a statically linked launcher; bin/craft64-compiler-worker
handles out-of-process compilation. lib/ and include/craft64/ contain the static SDK
library and public C headers.
GUIDE
				;;
			aarch64)
				cat > "$pkg/README.txt" <<'GUIDE'
craft64 runtime release for AArch64 Linux

Run make verify from this directory to validate SHA256SUMS, then install with:
  sudo make install PREFIX=/usr

Run an AArch64 Linux, Android, or Darwin binary under craft64 directly:
  bin/craft64 --rootfs rootfs -- /path/to/aarch64-binary

Note: binfmt_misc auto-registration is intentionally omitted on AArch64 hosts so
native host AArch64 binaries are not intercepted. bin/craft64-static provides a
statically linked launcher; lib/ and include/craft64/ contain the static SDK
library and public C headers.
GUIDE
				;;
		esac
	fi
	mkdir -p "$pkg/bin" "$pkg/libexec/craft64"
	install "$obj"/{craft64,craft64-static,craft64-compiler-worker} "$pkg/bin/"
	install -m755 tools/app/craft64-app "$pkg/libexec/craft64/craft64-app"
	install -m644 "$obj/libcraft64.a" "$obj"/src/cli/{main,options,paths,subcmd,binfmt_cmd,shell_cmd,profile_ini}.o "$pkg/lib/"
	{
		printf 'version=%s\ncalver=%s\nkind=%s\ntier=%s\nhost_arch=%s\ncodegen_abi=%s\nflags=%s %s\n' \
			"$version" "$calver" "$kind" "$tier" "$host_arch" "$abi" "$RELEASE_FLAGS" "$flags"
		if [[ $kind == devkit ]]; then
			printf 'embench_gsf=%s\n' "$EMBENCH_GSF"
			printf 'aarch64_cc=%s\n' "$($AARCH64_CC --version | sed -n '1p')"
		fi
		case "$host_arch" in
			riscv64) printf 'rv64_cc=%s\n' "$($tier_cc --version | sed -n '1p')" ;;
			x86_64)  printf 'x86_64_cc=%s\n' "$($tier_cc --version | sed -n '1p')" ;;
			aarch64) printf 'aarch64_host_cc=%s\n' "$($tier_cc --version | sed -n '1p')" ;;
		esac
		printf 'source_sha256=%s\n' "${source_id%% *}"
		if [[ $host_arch == riscv64 ]]; then
			(cd "$pkg" && sha256sum host/lib/* rootfs/usr/aarch64-linux-gnu/lib/*)
			readelf -A "$pkg/bin/craft64" | sed -n 's/^ *Tag_RISCV_arch: /elf_arch=/p'
		else
			(cd "$pkg" && sha256sum rootfs/usr/aarch64-linux-gnu/lib/*)
			readelf -h "$pkg/bin/craft64" | sed -n 's/^ *Machine: */elf_machine=/p'
		fi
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
if [[ $kind == devkit ]]; then
	printf 'Developer qualification kits in %s\n' "$out"
else
	printf 'End-user runtime packages in %s\n' "$out"
fi
