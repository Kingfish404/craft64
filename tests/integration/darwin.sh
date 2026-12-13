#!/bin/sh
set -eu
CLI="${1:?usage: darwin.sh <craft64> [runner]}"
shift
RUNNER="$*"

if ! command -v clang >/dev/null 2>&1 || ! command -v ld64.lld >/dev/null 2>&1; then
	echo "darwin integration: skipped (clang/ld64.lld not found)"
	exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cat >"$TMP/probe.c" <<'EOF'
#include <stdint.h>

static inline uint64_t bsd_call(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
								uint64_t a3, uint64_t a4, uint64_t a5, uint64_t *carry) {
	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;
	register uint64_t x5 __asm__("x5") = a5;
	register uint64_t x16 __asm__("x16") = nr;
	uint64_t c = 0;
	__asm__ volatile(
		"svc #0x80\n"
		"cset %[c], cs\n"
		: "+r"(x0), [c] "=r"(c)
		: "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
		: "cc", "memory");
	if (carry)
		*carry = c;
	return x0;
}

static inline uint64_t mach_call(int64_t trap, uint64_t a0, uint64_t a1, uint64_t a2) {
	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x16 __asm__("x16") = (uint64_t)trap;
	__asm__ volatile("svc #0x80\n" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "cc", "memory");
	return x0;
}

static void write_str(const char *s) {
	uint64_t n = 0;
	while (s[n]) ++n;
	bsd_call(4, 1, (uint64_t)(uintptr_t)s, n, 0, 0, 0, 0);
}

void _start(void) {
	uint64_t c = 0;
	uint64_t err = bsd_call(4, 99, (uint64_t)(uintptr_t)"x", 1, 0, 0, 0, &c);
	if (!c || err != 9)
		bsd_call(1, 2, 0, 0, 0, 0, 0, 0);
	uint32_t pgsz = 0;
	uint64_t len = sizeof(pgsz);
	bsd_call(274, (uint64_t)(uintptr_t)"hw.pagesize", 0, (uint64_t)(uintptr_t)&pgsz,
			(uint64_t)(uintptr_t)&len, 0, 0, &c);
	if (c || pgsz != 16384u)
		bsd_call(1, 3, 0, 0, 0, 0, 0, 0);
	uint64_t tsd = 0x1ff400080ULL;
	mach_call((int64_t)0x80000000ULL, tsd, 0, 0);
	uint64_t got = 0;
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r"(got));
	if (got != tsd)
		bsd_call(1, 4, 0, 0, 0, 0, 0, 0);
	uint64_t fb = bsd_call(197, 0, 32u * 32u * 4u, 3, 0x1002, (uint64_t)-1, 0, &c);
	if (c || !fb || (fb & 16383u) != 0)
		bsd_call(1, 5, 0, 0, 0, 0, 0, 0);
	uint8_t *px = (uint8_t *)(uintptr_t)fb;
	for (uint32_t i = 0; i < 32u * 32u * 4u; i += 4u) {
		px[i + 0] = 250u;
		px[i + 1] = 195u;
		px[i + 2] = 40u;
		px[i + 3] = 255u;
	}
	if (mach_call((int64_t)0x80000100ULL, fb, 32u, 32u) != 0)
		bsd_call(1, 6, 0, 0, 0, 0, 0, 0);
	bsd_call(73, fb, 32u * 32u * 4u, 0, 0, 0, 0, &c);
	if (c)
		bsd_call(1, 7, 0, 0, 0, 0, 0, 0);
	write_str("DARWIN_INTEGRATION_OK\n");
	bsd_call(1, 0, 0, 0, 0, 0, 0, 0);
}
EOF

clang --target=arm64-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$TMP/probe.c" -o "$TMP/macos.o"
ld64.lld -arch arm64 -platform_version macos 14.0 14.0 -e __start "$TMP/macos.o" -o "$TMP/macos"

clang --target=arm64e-apple-macos14 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$TMP/probe.c" -o "$TMP/arm64e.o"
ld64.lld -arch arm64e -platform_version macos 14.0 14.0 -e __start "$TMP/arm64e.o" -o "$TMP/arm64e"

clang --target=arm64-apple-ios17 -O2 -ffreestanding -fno-builtin -fno-stack-protector \
	-c "$TMP/probe.c" -o "$TMP/ios.o"
ld64.lld -arch arm64 -platform_version ios 17.0 17.0 -e __start "$TMP/ios.o" -o "$TMP/ios"

run_one() {
	out="$($RUNNER "$CLI" "$1")"
	if [ "$out" != "DARWIN_INTEGRATION_OK" ]; then
		echo "darwin integration failed for $1: got '$out'" >&2
		exit 1
	fi
}

run_one "$TMP/macos"
run_one "$TMP/arm64e"
run_one "$TMP/ios"

if command -v llvm-lipo >/dev/null 2>&1; then
	printf '.globl __start\n__start:\n\tret\n' | \
		clang --target=x86_64-apple-macos14 -c -x assembler - -o "$TMP/x86.o"
	ld64.lld -arch x86_64 -platform_version macos 14.0 14.0 -e __start "$TMP/x86.o" -o "$TMP/x86"
	llvm-lipo -create "$TMP/x86" "$TMP/macos" -output "$TMP/universal"
	run_one "$TMP/universal"
fi

echo "darwin integration: macOS arm64, arm64e, iOS arm64, Universal Mach-O passed"
