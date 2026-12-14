#!/bin/sh
# Verify Linux binfmt_misc configuration, helper CLI, --argv0 and CRAFT64_* environment overrides.
set -eu
cli=$1
shift
tool=$(CDPATH= cd -- "$(dirname -- "$0")/../../tools/binfmt" && pwd)/craft64-binfmt
pkgdir=$(CDPATH= cd -- "$(dirname -- "$0")/../../packaging/binfmt" && pwd)
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

# 1. Registration line and systemd drop-in must match the packaged config byte-for-byte.
line=$("$tool" print --interpreter /usr/bin/craft64 --flags POCF)
grep -qxF "$line" "$pkgdir/craft64-aarch64.conf"
"$tool" systemd-conf --interpreter /usr/bin/craft64 --flags POCF | grep -qxF "$line"
grep -q '^preserve yes$' "$pkgdir/craft64-aarch64.binfmt"
grep -q '^credentials yes$' "$pkgdir/craft64-aarch64.binfmt"
grep -q '^fix_binary yes$' "$pkgdir/craft64-aarch64.binfmt"
static_line=$("$tool" print --static --interpreter /usr/bin/craft64-static --flags POCF)
"$tool" systemd-conf --static --interpreter /usr/bin/craft64-static --flags POCF | grep -qxF "$static_line"
printf '%s\n' "$static_line" | grep -q ':/usr/bin/craft64-static:POCF$'

# 2. Reject malformed flags, names and non-absolute interpreter paths, and expose reload / --disable-competing.
! "$tool" print --flags XYZ >/dev/null 2>&1
! "$tool" print --interpreter relative/craft64 >/dev/null 2>&1
! "$tool" print --name bad/name >/dev/null 2>&1
"$tool" --help >"$scratch/help.out"
grep -q 'reload' "$scratch/help.out"
grep -q -- '--disable-competing' "$scratch/help.out"

# 3. Verify status inspection and competing AArch64 handler warning on a mock procfs tree.
mock="$scratch/binfmt_misc"
mkdir -p "$mock"
printf 'enabled\n' > "$mock/status"
cat > "$mock/craft64-aarch64" <<'EOF'
enabled
interpreter /usr/bin/craft64-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
cat > "$mock/qemu-aarch64" <<'EOF'
enabled
interpreter /usr/bin/qemu-aarch64-static
flags: OCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
CRAFT64_BINFMT_PROC="$mock" "$tool" status >"$scratch/status.out" 2>"$scratch/status.err"
grep -q 'entry craft64-aarch64: registered' "$scratch/status.out"
grep -q 'warning: competing AArch64 handler active: qemu-aarch64' "$scratch/status.err"

# 4. Exercise --argv0 and CRAFT64_ENGINE / CRAFT64_JIT_PRETRANSLATE / CRAFT64_ROOTFS with a tiny static ELF.
perl -e '
	my @code = map { hex($_) } qw(d2800540 d2800ba8 d4000001);
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4078, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x4000, 0x4000, $size, $size, 4096);
	print pack("V*", @code);
' > "$scratch/exit42"
rc=0
CRAFT64_ENGINE=interp CRAFT64_JIT_PRETRANSLATE=off CRAFT64_ROOTFS=off \
	"$@" "$cli" --argv0 custom-applet -- "$scratch/exit42" || rc=$?
[ "$rc" -eq 42 ]

echo "binfmt integration checks passed"
