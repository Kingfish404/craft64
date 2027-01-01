#!/bin/sh
# Exercise the installed entry point and both output streams, also under QEMU.
set -eu
cli=$1
shift
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
unset CRAFT64_COMPILER_FD
count=0
run() {
	want=$1
	shift
	actual=0
	"$@" >"$scratch/out" 2>"$scratch/err" || actual=$?
	if [ "$actual" -ne "$want" ]; then
		cat "$scratch/err" >&2
		echo "CLI exit $actual, expected $want" >&2
		exit 1
	fi
	count=$((count + 1))
}
run 0 "$@" "$cli" --help
for flag in --rootfs --max-instructions --engine --jit-pretranslate --jit-stats --compiler \
			--compiler-workers --compiler-worker --executor --artifact-cache --loader-repeat --loader-timing; do
	grep -q -- "$flag" "$scratch/out"
done
test ! -s "$scratch/err"
repo_root=$(cd "$(dirname "$0")/.." && pwd)
version_h="$repo_root/include/craft64/version.h"
want_ver=$(awk '/^#define C64_VERSION / {gsub(/"/,"",$3); print $3}' "$version_h")
want_calver=$(awk '/^#define C64_CALVER / {gsub(/"/,"",$3); print $3}' "$version_h")
test -n "$want_ver" && test -n "$want_calver"
run 0 "$@" "$cli" --version
revision=$(cd "$repo_root" && sh tools/lib/build-revision.sh)
printf 'craft64 %s (%s)%s\n' "$want_ver" "$want_calver" "${revision:+ $revision}" | cmp - "$scratch/out"
test ! -s "$scratch/err"
run 2 "$@" "$cli"
grep -q 'error=usage' "$scratch/err"
test ! -s "$scratch/out"
run 2 "$@" "$cli" --engine=jit guest
run 2 "$@" "$cli" --compiler-worker worker guest
run 2 "$@" "$cli" --max-instructions 18446744073709551616 guest
run 2 "$@" "$cli" --craft64-internal-executor-control-fd 0 guest
run 125 "$@" "$cli" --craft64-internal-executor-control-fd 0 \
	--craft64-internal-executor-generation 1 --executor process guest
grep -q 'error=launch option=--executor' "$scratch/err"
# Emit tiny static ELFs without a cross toolchain for the native-only check.
guest() {
	perl -e '
		use strict;
		use warnings;
		my @code = map { hex($_) } @ARGV;
		my $size = 120 + 4 * @code;
		print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4078, 64, 0, 0, 64, 56, 1, 0, 0, 0);
		print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x4000, 0x4000, $size, $size, 4096);
		print pack("V*", @code);
	' "$@"
}
guest d2800540 d2800ba8 d4000001 >"$scratch/exit"
guest 00000000 >"$scratch/illegal"
guest f9400000 >"$scratch/fault"
guest d61f0000 >"$scratch/fetch"
for engine in auto interp; do
	run 42 "$@" "$cli" --engine "$engine" -- "$scratch/exit" --engine jit --help
	test ! -s "$scratch/err" && test ! -s "$scratch/out"
	run 124 "$@" "$cli" --engine "$engine" --max-instructions 0 "$scratch/exit"
	printf 'craft64: error=instruction_limit pc=0x4078 instructions=0\n' | cmp - "$scratch/err"
done
run 42 "$@" "$cli" --max-instructions 3 --loader-repeat 2 "$scratch/exit"
run 124 "$@" "$cli" --max-instructions 2 "$scratch/exit"
# ELF e_machine is 243 for the RV64 runner, including under user-mode QEMU.
if [ "$(od -An -tu1 -j18 -N2 "$cli" | xargs)" = "243 0" ]; then
	native_blocks=1
	for pre in off entry; do
		run 42 "$@" "$cli" --engine jit --jit-pretranslate "$pre" --jit-stats "$scratch/exit"
		grep -q 'jit_stats compiled_blocks=1 ' "$scratch/err"
		grep -q 'codegen_abi_id=19$' "$scratch/err"
		grep -q 'native_instructions=3 fallbacks=0 ' "$scratch/err"
		if [ "$pre" = entry ]; then seeded=1; else seeded=0; fi
		grep -q "pretranslated_blocks=$seeded " "$scratch/err"
	done
else
	native_blocks=0
	run 125 "$@" "$cli" --engine jit -- --program --help
	printf 'craft64: error=engine_unavailable engine=jit requires=rv64gc-linux\n' | cmp - "$scratch/err"
fi
test ! -s "$scratch/out"
run 42 "$@" "$cli" --engine auto --jit-pretranslate off --jit-stats "$scratch/exit"
grep -q "jit_stats compiled_blocks=$native_blocks pretranslated_blocks=0 " "$scratch/err"
run 124 "$@" "$cli" --jit-pretranslate off --jit-stats --max-instructions 0 "$scratch/exit"
grep -q "jit_stats compiled_blocks=0 pretranslated_blocks=0 " "$scratch/err"
run 124 "$@" "$cli" --jit-pretranslate entry --jit-stats --max-instructions 0 "$scratch/exit"
grep -q "jit_stats compiled_blocks=$native_blocks pretranslated_blocks=$native_blocks " "$scratch/err"
run 126 "$@" "$cli" --rootfs "$scratch/absent" "$scratch/exit"
run 126 "$@" "$cli" -- --program --help
printf 'craft64: error=load detail=not_found\n' | cmp - "$scratch/err"
run 126 "$@" "$cli" -- "$scratch/out"
grep -q 'error=load detail=invalid_format' "$scratch/err"
run 132 "$@" "$cli" "$scratch/illegal"
grep -q 'error=illegal_instruction pc=0x4078 instructions=0 encoding=0x00000000' "$scratch/err"
run 139 "$@" "$cli" "$scratch/fault"
grep -q 'error=guest_fault pc=0x4078 instructions=0 encoding=0xf9400000 address=0x0' "$scratch/err"
run 139 "$@" "$cli" "$scratch/fetch"
printf 'craft64: error=guest_fault pc=0x0 instructions=1 address=0x0 access=0\n' | cmp - "$scratch/err"
run 42 env CRAFT64_SYSCALL_TRACE=1 "$@" "$cli" "$scratch/exit"
grep -q 'syscall=93 svc=0 x0=0x2a .* result=0' "$scratch/err"
test ! -s "$scratch/out"
run 126 env XDG_RUNTIME_DIR="$scratch" CRAFT64_ARTIFACT_CACHE="$scratch/from-env" \
	"$@" "$cli" --artifact-cache off guest --engine bad
test ! -e "$scratch/craft64-cache" && test ! -e "$scratch/from-env"
# Dynamic ELF with standalone host AArch64 PT_INTERP: verify CRAFT64_ROOTFS unset vs off vs "" and sandbox.
perl -e '
	use strict;
	use warnings;
	my @code = (0xd2800560, 0xd2800bc8, 0xd4000001); # mov x0,#43; mov x8,#94; svc #0
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 3, 183, 1, 120, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0, 0, $size, $size, 4096);
	print pack("V*", @code);
' >"$scratch/host-ld.so"
chmod 700 "$scratch/host-ld.so"
perl -e '
	use strict;
	use warnings;
	my $interp = $ARGV[0] . "\0";
	my $ilen = length($interp);
	my $off = 176;
	my $size = $off + $ilen;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4000b0, 64, 0, 0, 64, 56, 2, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x400000, 0x400000, $size, $size, 4096);
	print pack("VVQ<Q<Q<Q<Q<Q<", 3, 4, $off, 0x400000 + $off, 0x400000 + $off, $ilen, $ilen, 1);
	print $interp;
' "$scratch/host-ld.so" >"$scratch/dyn-host-ld"
chmod 700 "$scratch/dyn-host-ld"
mkdir -p "$scratch/empty-home" "$scratch/empty-xdg"
run 43 env HOME="$scratch/empty-home" XDG_DATA_HOME="$scratch/empty-xdg" CRAFT64_ROOTFS=off \
	"$@" "$cli" --desktop --engine interp --artifact-cache off "$scratch/dyn-host-ld"
run 43 env HOME="$scratch/empty-home" XDG_DATA_HOME="$scratch/empty-xdg" CRAFT64_ROOTFS="" \
	"$@" "$cli" --desktop --engine interp --artifact-cache off "$scratch/dyn-host-ld"
run 126 env HOME="$scratch/empty-home" XDG_DATA_HOME="$scratch/empty-xdg" CRAFT64_ROOTFS=off \
	"$@" "$cli" --sandbox --engine interp --artifact-cache off "$scratch/dyn-host-ld"
# Homebrew-style host symlink PT_INTERP -> /lib/ld-linux-aarch64.so.1 auto-discovers HOME/Applications/desktop-rootfs.
mkdir -p "$scratch/brew-home/Applications/desktop-rootfs/lib" "$scratch/brew-home/.brew/lib"
perl -e '
	use strict;
	use warnings;
	my @code = (0xd2800580, 0xd2800bc8, 0xd4000001); # mov x0,#44; mov x8,#94; svc #0
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 3, 183, 1, 120, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0, 0, $size, $size, 4096);
	print pack("V*", @code);
' >"$scratch/brew-home/Applications/desktop-rootfs/lib/ld-linux-aarch64.so.1"
chmod 700 "$scratch/brew-home/Applications/desktop-rootfs/lib/ld-linux-aarch64.so.1"
ln -s /lib/ld-linux-aarch64.so.1 "$scratch/brew-home/.brew/lib/ld.so"
perl -e '
	use strict;
	use warnings;
	my $interp = $ARGV[0] . "\0";
	my $ilen = length($interp);
	my $off = 176;
	my $size = $off + $ilen;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4000b0, 64, 0, 0, 64, 56, 2, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x400000, 0x400000, $size, $size, 4096);
	print pack("VVQ<Q<Q<Q<Q<Q<", 3, 4, $off, 0x400000 + $off, 0x400000 + $off, $ilen, $ilen, 1);
	print $interp;
' "$scratch/brew-home/.brew/lib/ld.so" >"$scratch/dyn-brew-ld"
chmod 700 "$scratch/dyn-brew-ld"
run 44 env -u CRAFT64_ROOTFS HOME="$scratch/brew-home" XDG_DATA_HOME="$scratch/empty-xdg" \
	"$@" "$cli" --desktop --engine interp --artifact-cache off "$scratch/dyn-brew-ld"
run 126 env -u CRAFT64_ROOTFS HOME="$scratch/brew-home" XDG_DATA_HOME="$scratch/empty-xdg" \
	"$@" "$cli" --sandbox --engine interp --artifact-cache off "$scratch/dyn-brew-ld"
if [ ! -e /lib/ld-linux-aarch64.so.1 ] && [ ! -e /usr/lib/ld-linux-aarch64.so.1 ] && \
	[ ! -e /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1 ] && \
	[ ! -e /usr/share/craft64/rootfs/lib/ld-linux-aarch64.so.1 ] && \
	[ ! -e /usr/local/share/craft64/rootfs/lib/ld-linux-aarch64.so.1 ]; then
	run 126 env -u CRAFT64_ROOTFS HOME="$scratch/empty-home" XDG_DATA_HOME="$scratch/empty-xdg" \
		"$@" "$cli" --desktop --engine interp --artifact-cache off "$scratch/dyn-host-ld"
	grep -q 'error=load detail=not_found' "$scratch/err"
fi
echo "CLI: $count tests passed"
