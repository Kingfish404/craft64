#!/bin/sh
set -eu
cli=$1 fixtures=$2 rootfs=$3
export CRAFT64_TEST_RVWORKER=$4
shift 4
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cat >"$work/worker" <<'WORKER'
#!/bin/sh
exec "$QEMU_RISCV64" -L "$QEMU_LD_PREFIX" "$CRAFT64_TEST_RVWORKER"
WORKER
chmod 700 "$work/worker"
printf 'abi ok\n' >"$work/expected.out"
printf 'abi stderr\n' >"$work/expected.err"
for compiler in local process; do
    for executor in local process; do
        (
            if [ "$compiler" = process ]; then
                set -- "$@" "$cli" --compiler-worker "$work/worker"
            else
                set -- "$@" "$cli"
            fi
            "$@" --engine jit --compiler "$compiler" --compiler-workers 2 --executor "$executor" \
                --artifact-cache off --max-instructions 2000000 --rootfs "$rootfs" -- "$fixtures/abi" \
                >"$work/out" 2>"$work/err"
        ) || { cat "$work/err" >&2; exit 1; }
        cmp "$work/expected.out" "$work/out"
        cmp "$work/expected.err" "$work/err"
        echo "compiler=$compiler executor=$executor dynamic ELF, file mmap, TLS, clock, entropy and output passed"
    done
done
