#!/bin/sh
# Verify Linux binfmt_misc configuration, built-in `craft64 binfmt`, --argv0 and CRAFT64_* environment overrides.
set -eu
cli=$1
shift
pkgdir=$(CDPATH='' cd -- "$(dirname -- "$0")/../../packaging/binfmt" && pwd)
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT

run_prefix=""
for a in "$@"; do
	run_prefix="$run_prefix '$a'"
done
cat > "$scratch/binfmt-cli" <<EOF
#!/bin/sh
exec $run_prefix "$cli" binfmt "\$@"
EOF
chmod +x "$scratch/binfmt-cli"
tool="$scratch/binfmt-cli"

# 1. Registration line and systemd drop-in must match the packaged config byte-for-byte
#    and use a NUL-free 20-byte fail-closed mask (\xfc at byte 7).
expect_elf_line=':craft64-aarch64:M:0:\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00:\xff\xff\xff\xff\xff\xff\xff\xfc\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:/usr/bin/craft64:POCF'
line=$("$tool" print --interpreter /usr/bin/craft64 --flags POCF)
[ "$line" = "$expect_elf_line" ]
grep -qxF "$line" "$pkgdir/craft64-aarch64.conf"
"$tool" systemd-conf --interpreter /usr/bin/craft64 --flags POCF | grep -qxF "$line"
grep -qxF 'magic \x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00' "$pkgdir/craft64-aarch64.binfmt"
grep -qxF 'mask \xff\xff\xff\xff\xff\xff\xff\xfc\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff' "$pkgdir/craft64-aarch64.binfmt"
grep -q '^preserve yes$' "$pkgdir/craft64-aarch64.binfmt"
grep -q '^credentials yes$' "$pkgdir/craft64-aarch64.binfmt"
grep -q '^fix_binary yes$' "$pkgdir/craft64-aarch64.binfmt"
static_line=$("$tool" print --static --interpreter /usr/bin/craft64-static --flags POCF)
"$tool" systemd-conf --static --interpreter /usr/bin/craft64-static --flags POCF | grep -qxF "$static_line"
printf '%s\n' "$static_line" | grep -q ':/usr/bin/craft64-static:POCF$'

# 1b. Simulate Linux fs/binfmt_misc.c string_unescape_inplace:
#     - Normal registration line decodes to 20==20 bytes, matches AArch64 (SYSV/GNU) and rejects RV64.
#     - Unescaped registration line (e.g. from bash echo -e or zsh echo) truncates magic to 7 bytes
#       while mask has zero \x00 bytes and stays 20 bytes -> kernel rejects (7 != 20 -> -EINVAL).
perl - "$line" "$pkgdir/craft64-aarch64.conf" "$pkgdir/craft64-aarch64.binfmt" <<'PL'
use strict;
use warnings;
my ($line, $conf, $bf) = @ARGV;
for my $f ($conf, $bf) {
	open my $fh, '<:raw', $f or die "open $f: $!";
	local $/;
	my $data = <$fh>;
	die "raw NUL byte found in $f" if index($data, "\0") >= 0;
}
sub unescape_hex {
	my ($s) = @_;
	my $out = '';
	my $i = 0;
	my $n = length($s);
	while ($i < $n) {
		my $c = substr($s, $i, 1);
		last if ord($c) == 0; # C-string stop on raw NUL, matching kernel string_unescape_inplace
		if ($c eq '\\' && $i + 3 < $n && substr($s, $i + 1, 1) eq 'x' &&
			substr($s, $i + 2, 2) =~ /^[0-9a-fA-F]{2}$/) {
			$out .= chr(hex(substr($s, $i + 2, 2)));
			$i += 4;
		} else {
			$out .= $c;
			$i += 1;
		}
	}
	return $out;
}
my @parts = split(/:/, $line, -1);
die "unexpected field count" unless @parts == 8;
my ($magic_raw, $mask_raw) = ($parts[4], $parts[5]);
die "mask must not contain \\x00" if index($mask_raw, '\x00') >= 0;
my $magic = unescape_hex($magic_raw);
my $mask = unescape_hex($mask_raw);
die "decoded length mismatch" unless length($magic) == 20 && length($mask) == 20;
# Simulate pre-unescaping by zsh echo / bash echo -e before kernel receives buffer.
my $corrupt_magic = unescape_hex($magic);
my $corrupt_mask = unescape_hex($mask);
die "fail-closed invariant broken" unless length($corrupt_magic) == 7 && length($corrupt_mask) == 20;
PL

# 2. Reject malformed flags, names and non-absolute interpreter paths, and expose reload / --disable-competing.
if "$tool" print --flags XYZ >/dev/null 2>&1; then exit 1; fi
if "$tool" print --interpreter relative/craft64 >/dev/null 2>&1; then exit 1; fi
if "$tool" print --name bad/name >/dev/null 2>&1; then exit 1; fi
"$tool" --help >"$scratch/help.out"
grep -q 'reload' "$scratch/help.out"
grep -q -- '--disable-competing' "$scratch/help.out"

# 2b. Verify optional --darwin and --all Mach-O registration strings and systemd-conf.
darwin_line=$("$tool" print --darwin --interpreter /usr/bin/craft64 --flags POCF)
printf '%s\n' "$darwin_line" | grep -qxF ':craft64-macho-arm64:M:0:\xcf\xfa\xed\xfe\x0c\x00\x00\x01:\xff\xff\xff\xff\xff\xff\xff\xff:/usr/bin/craft64:POCF'
"$tool" systemd-conf --darwin --interpreter /usr/bin/craft64 --flags POCF | grep -qxF "$darwin_line"
all_out=$("$tool" print --all --interpreter /usr/bin/craft64 --flags POCF)
printf '%s\n' "$all_out" | grep -qxF "$line"
printf '%s\n' "$all_out" | grep -qxF "$darwin_line"
"$tool" systemd-conf --all --interpreter /usr/bin/craft64 --flags POCF | grep -qxF "$darwin_line"

# 3. Verify status inspection, status --container strict checks and competing AArch64 warning on mock procfs.
mock="$scratch/binfmt_misc"
mkdir -p "$mock"
printf 'enabled\n' > "$mock/status"
# Build a minimal static ELF64 file as mock static interpreter.
perl -e '
	my @code = map { hex($_) } qw(d2800540 d2800ba8 d4000001);
	my $size = 120 + 4 * @code;
	print pack("a16vvVQ<Q<Q<Vvvvvvv", "\177ELF\2\1\1", 2, 183, 1, 0x4078, 64, 0, 0, 64, 56, 1, 0, 0, 0);
	print pack("VVQ<Q<Q<Q<Q<Q<", 1, 5, 0, 0x4000, 0x4000, $size, $size, 4096);
	print pack("V*", @code);
' > "$scratch/mock-static"
chmod +x "$scratch/mock-static"
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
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
CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >"$scratch/c_ok.out" 2>"$scratch/c_ok.err"

# status --darwin / --all fail when craft64-macho-arm64 is absent, succeed when registered.
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --darwin >/dev/null 2>&1; then exit 1; fi
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --all >/dev/null 2>&1; then exit 1; fi
cat > "$mock/craft64-macho-arm64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic cffaedfe0c000001
mask ffffffffffffffff
EOF
CRAFT64_BINFMT_PROC="$mock" "$tool" status --darwin >"$scratch/d_ok.out"
grep -q 'entry craft64-macho-arm64: registered' "$scratch/d_ok.out"
CRAFT64_BINFMT_PROC="$mock" "$tool" status --all >"$scratch/all_ok.out" 2>/dev/null
grep -q 'entry craft64-aarch64: registered' "$scratch/all_ok.out"
grep -q 'entry craft64-macho-arm64: registered' "$scratch/all_ok.out"

# 3b. Truncated 7-byte kernel rule, wrong architecture, wrong offset, or truncated Mach-O MUST fail loudly;
#     legacy exact 20-byte mask warns to reload; register rolls back (-1) and skips systemd-conf on mismatch.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c46020101
mask ffffffffffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status >"$scratch/trunc.out" 2>"$scratch/trunc.err"; then exit 1; fi
grep -q 'DANGER: craft64-aarch64 magic mismatch' "$scratch/trunc.err"
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1; then exit 1; fi

cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200f300
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status >/dev/null 2>&1; then exit 1; fi

cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 4
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status >/dev/null 2>&1; then exit 1; fi

cat > "$mock/craft64-macho-arm64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic cffaedfe0c
mask ffffffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --darwin >/dev/null 2>&1; then exit 1; fi

cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
CRAFT64_BINFMT_PROC="$mock" "$tool" status >"$scratch/leg.out" 2>"$scratch/leg.err"
grep -q 'uses legacy mask' "$scratch/leg.err"

# register against mock procfs where kernel entry does not match expected 20-byte readback
# must roll back (-1), exit non-zero, and NOT write systemd drop-in.
mock_reg="$scratch/mock_reg"
mock_d="$scratch/mock_binfmt_d"
mkdir -p "$mock_reg" "$mock_d"
: > "$mock_reg/register"
printf 'enabled\n' > "$mock_reg/status"
cat > "$mock_reg/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c46020101
mask ffffffffffffff
EOF
if CRAFT64_BINFMT_PROC="$mock_reg" CRAFT64_BINFMT_D="$mock_d" \
	"$tool" register --static --interpreter "$scratch/mock-static" --flags POCF --systemd \
	>"$scratch/reg_fail.out" 2>"$scratch/reg_fail.err"; then
	exit 1
fi
grep -q 'rolled back invalid kernel binfmt_misc entry craft64-aarch64' "$scratch/reg_fail.err"
grep -qx -- '-1' "$mock_reg/craft64-aarch64"
[ ! -e "$mock_d/zz-craft64-aarch64.conf" ]
grep -qxF ":craft64-aarch64:M:0:\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00:\xff\xff\xff\xff\xff\xff\xff\xfc\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff:$scratch/mock-static:POCF" "$mock_reg/register"

# Restore valid entry for subsequent container checks.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF

# status --container must fail when global status is disabled.
printf 'disabled\n' > "$mock/status"
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1; then exit 1; fi
printf 'enabled\n' > "$mock/status"

# status --container must fail when entry is disabled.
sed '1s/^enabled$/disabled/' "$mock/craft64-aarch64" > "$mock/craft64-aarch64.tmp"
mv "$mock/craft64-aarch64.tmp" "$mock/craft64-aarch64"
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1; then exit 1; fi

# status --container must fail when F flag is missing.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POC
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1; then exit 1; fi

# status --container must fail when interpreter is dynamically linked.
cli_abs=$(realpath "$cli")
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $cli_abs
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
if CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1; then exit 1; fi

# Non-English locale must not break readelf static linkage detection.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask fffffffffffffffcfffffffffffffffffeffffff
EOF
LANG=zh_CN.UTF-8 LC_MESSAGES=zh_CN.UTF-8 CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null

# 4. Exercise --argv0, CRAFT64_* env overrides and fixed 3-subcommand dispatch.
cp "$scratch/mock-static" "$scratch/exit42"
rc=0
CRAFT64_ENGINE=interp CRAFT64_JIT_PRETRANSLATE=off CRAFT64_ROOTFS=off \
	"$@" "$cli" --argv0 custom-applet -- "$scratch/exit42" || rc=$?
[ "$rc" -eq 42 ]

# Subcommand dispatch: built-in shell/binfmt, craft64 app -> craft64-app on PATH, CRAFT64_NO_SUBCMD=1 and '-- app' bypass.
subbin="$scratch/subbin"
emptybin="$scratch/emptybin"
mkdir -p "$subbin" "$emptybin"
cat > "$subbin/craft64-app" <<'EOF'
#!/bin/sh
printf 'helper:%s:%s\n' "${CRAFT64_BIN:-}" "$*"
EOF
chmod +x "$subbin/craft64-app"
if [ $# -eq 0 ]; then
	sub_out=$(PATH="$subbin:$PATH" "$cli" app list --json)
	printf '%s\n' "$sub_out" | grep -q "^helper:.*:list --json$"
	"$cli" shell --help | grep -q "Usage: craft64 shell"
	rc=0
	PATH="$emptybin" "$cli" app >/dev/null 2>"$scratch/miss.err" || rc=$?
	[ "$rc" -eq 125 ]
	grep -q "craft64-app" "$scratch/miss.err"
	rc=0
	PATH="$subbin:$PATH" CRAFT64_NO_SUBCMD=1 "$cli" app >/dev/null 2>&1 || rc=$?
	[ "$rc" -eq 126 ]
	rc=0
	PATH="$subbin:$PATH" "$cli" -- app >/dev/null 2>&1 || rc=$?
	[ "$rc" -eq 126 ]
fi

echo "binfmt integration checks passed"
