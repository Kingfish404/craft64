#!/bin/sh
set -eu
if [ "$#" -eq 0 ]; then
    cd "$(dirname "$0")/../.."
    exec make cross-test
fi
fixtures=$1 rootfs=$2 host=$3 rv64=$4 arm_runner=$5
shift 5
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
count=0
run() (
    label=$1
    shift
    status=0
    env -i CRAFT64_FIXTURE='stack bytes' "$@" </dev/null >"$work/$label.out" 2>"$work/$label.err" || status=$?
    printf '%s\n' "$status" >"$work/$label.status"
)
while IFS= read -r fixture; do
    image="$fixtures/$fixture"
    status=0
    : >"$work/golden.out"
    : >"$work/golden.err"
    case "$fixture" in
        hello|hello-pie) printf 'hello\n' >"$work/golden.out" ;;
        hello-c) printf 'hello from C\n' >"$work/golden.out" ;;
        hello-stdio|hello-stdio-exec|hello-stdio-static|hello-stdio-static-pie) printf 'Hello, World!\n' >"$work/golden.out" ;;
        auxv) printf 'auxv ok\n' >"$work/golden.out" ;;
        abi) printf 'abi ok\n' >"$work/golden.out"; printf 'abi stderr\n' >"$work/golden.err" ;;
        armv9) printf 'armv9 ok\n' >"$work/golden.out" ;;
        exit-42) status=42 ;;
        memory) status=23 ;;
        tls_atomic) ;;
        *) echo "Missing fixture expectation for $fixture" >&2; exit 1 ;;
    esac
    case "$fixture" in
        hello-pie|hello-stdio-static-pie) expected='DYN static' ;;
        hello-stdio|auxv|abi|armv9) expected='DYN /lib/ld-linux-aarch64.so.1' ;;
        hello-stdio-exec) expected='EXEC /lib/ld-linux-aarch64.so.1' ;;
        *) expected='EXEC static' ;;
    esac
    shape=$(LC_ALL=C "${AARCH64_READELF:-aarch64-linux-gnu-readelf}" -Whl "$image" | awk '
        /Class:/ { class=$2 } /Data:/ { little=($0 ~ /little endian/) }
        /Machine:/ { machine=$2 } /Type:/ { type=$2 }
        /Requesting program interpreter:/ { interp=$NF; sub(/]$/, "", interp) }
        END {
            if (class != "ELF64" || !little || machine != "AArch64") exit 1
            print type, (interp ? interp : "static")
        }')
    if [ "$shape" != "$expected" ]; then
        echo "$fixture: ELF shape $shape, expected $expected" >&2
        exit 1
    fi
    printf '%s\n' "$status" >"$work/golden.status"
    run arm "$arm_runner" -L "$rootfs" "$image" --engine 'two words'
    run host "$host" --engine interp --max-instructions 2000000 --rootfs "$rootfs" -- "$image" --engine 'two words'
    for mode in interp jit auto; do
        run "rv64-$mode" "$@" "$rv64" --engine "$mode" --max-instructions 2000000 --rootfs "$rootfs" -- "$image" --engine 'two words'
    done
    for tier in arm host rv64-interp rv64-jit rv64-auto; do
        reference=arm
        if [ "$tier" = arm ]; then reference=golden; fi
        for field in status out err; do
            if ! cmp "$work/$reference.$field" "$work/$tier.$field"; then
                echo "$fixture: $tier $field differs, status $(cat "$work/$tier.status")" >&2
                cat "$work/$tier.err" >&2
                exit 1
            fi
        done
    done
    printf '%-16s stdout=%s stderr=%s exit=%s match\n' "$fixture" \
        "$(wc -c <"$work/arm.out" | tr -d ' ')" "$(wc -c <"$work/arm.err" | tr -d ' ')" "$status"
    count=$((count + 1))
done <"$fixtures/programs.txt"
test "$count" -eq 13
echo "Fixtures: $count/$count matched on all 5 configurations ($((count * 5)) executions, RV64 interp/jit/auto)"
