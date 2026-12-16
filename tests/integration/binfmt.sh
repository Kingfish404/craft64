#!/bin/sh
# Verify Linux binfmt_misc configuration, helper CLI, --argv0 and CRAFT64_* environment overrides.
set -eu
cli=$1
shift
tool=$(CDPATH='' cd -- "$(dirname -- "$0")/../../tools/binfmt" && pwd)/craft64-binfmt
pkgdir=$(CDPATH='' cd -- "$(dirname -- "$0")/../../packaging/binfmt" && pwd)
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
CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >"$scratch/c_ok.out" 2>"$scratch/c_ok.err"

# status --darwin / --all fail when craft64-macho-arm64 is absent, succeed when registered.
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --darwin >/dev/null 2>&1
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --all >/dev/null 2>&1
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

# status --container must fail when global status is disabled.
printf 'disabled\n' > "$mock/status"
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1
printf 'enabled\n' > "$mock/status"

# status --container must fail when entry is disabled.
sed '1s/^enabled$/disabled/' "$mock/craft64-aarch64" > "$mock/craft64-aarch64.tmp"
mv "$mock/craft64-aarch64.tmp" "$mock/craft64-aarch64"
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1

# status --container must fail when F flag is missing.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POC
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1

# status --container must fail when interpreter is dynamically linked.
cli_abs=$(realpath "$cli")
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $cli_abs
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
! CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null 2>&1

# Non-English locale must not break readelf static linkage detection.
cat > "$mock/craft64-aarch64" <<EOF
enabled
interpreter $scratch/mock-static
flags: POCF
offset 0
magic 7f454c460201010000000000000000000200b700
mask ffffffffffffff00fffffffffffffffffeffffff
EOF
LANG=zh_CN.UTF-8 LC_MESSAGES=zh_CN.UTF-8 CRAFT64_BINFMT_PROC="$mock" "$tool" status --container >/dev/null

# 4. Exercise --argv0, CRAFT64_* env overrides and fixed 3-subcommand dispatch.
cp "$scratch/mock-static" "$scratch/exit42"
rc=0
CRAFT64_ENGINE=interp CRAFT64_JIT_PRETRANSLATE=off CRAFT64_ROOTFS=off \
	"$@" "$cli" --argv0 custom-applet -- "$scratch/exit42" || rc=$?
[ "$rc" -eq 42 ]

# Subcommand dispatch: craft64 app -> craft64-app on PATH, CRAFT64_NO_SUBCMD=1 and '-- app' bypass.
subbin="$scratch/subbin"
mkdir -p "$subbin"
cat > "$subbin/craft64-app" <<'EOF'
#!/bin/sh
printf 'helper:%s:%s\n' "${CRAFT64_BIN:-}" "$*"
EOF
chmod +x "$subbin/craft64-app"
if [ $# -eq 0 ]; then
	sub_out=$(PATH="$subbin:$PATH" "$cli" app list --json)
	printf '%s\n' "$sub_out" | grep -q "^helper:.*:list --json$"
	rc=0
	PATH="$subbin" "$cli" shell >/dev/null 2>"$scratch/miss.err" || rc=$?
	[ "$rc" -eq 125 ]
	grep -q "craft64-shell" "$scratch/miss.err"
	rc=0
	PATH="$subbin:$PATH" CRAFT64_NO_SUBCMD=1 "$cli" app >/dev/null 2>&1 || rc=$?
	[ "$rc" -eq 126 ]
	rc=0
	PATH="$subbin:$PATH" "$cli" -- app >/dev/null 2>&1 || rc=$?
	[ "$rc" -eq 126 ]
fi

echo "binfmt integration checks passed"
