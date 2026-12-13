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
	while (s[n])
		++n;
	bsd_call(4, 1, (uint64_t)(uintptr_t)s, n, 0, 0, 0, 0);
}

static void fail(int code, const char *msg) {
	write_str("FAIL: ");
	write_str(msg);
	write_str("\n");
	bsd_call(1, (uint64_t)code, 0, 0, 0, 0, 0, 0);
}

__attribute__((noinline))
static uint64_t pac_strip_check(uint64_t v) {
	uint64_t r;
	__asm__ volatile(
		"mov x9, %[in]\n"
		"movk x9, #0x2a, lsl #48\n"
		".inst 0xdac147e9\n" /* xpacd x9 */
		"add %[out], x9, #1\n"
		: [out] "=r"(r) : [in] "r"(v) : "x9");
	return r;
}

void _start(void) {
	uint64_t c = 0;
	if (bsd_call(20, 0, 0, 0, 0, 0, 0, &c) == 0 || c)
		fail(2, "getpid");
	uint64_t err = bsd_call(4, 99, (uint64_t)(uintptr_t)"x", 1, 0, 0, 0, &c);
	if (!c || err != 9)
		fail(3, "ebadf");
	uint32_t pgsz = 0;
	uint64_t len = sizeof(pgsz);
	bsd_call(274, (uint64_t)(uintptr_t)"hw.pagesize", 0, (uint64_t)(uintptr_t)&pgsz,
			(uint64_t)(uintptr_t)&len, 0, 0, &c);
	if (c || pgsz != 16384u)
		fail(4, "pagesize");
	uint32_t tb[2] = {0, 0};
	if (mach_call(-89, (uint64_t)(uintptr_t)tb, 0, 0) != 0 || !tb[0] || !tb[1])
		fail(5, "timebase");
	if (mach_call(-28, 0, 0, 0) == 0)
		fail(6, "task_self");
	uint64_t tsd = 0x1ff400080ULL;
	mach_call((int64_t)0x80000000ULL, tsd, 0, 0);
	uint64_t got = 0;
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r"(got));
	if (got != tsd)
		fail(7, "tpidrro");
	const volatile uint8_t *cp = (const volatile uint8_t *)(uintptr_t)0x0000000fffffc000ULL;
	uint16_t cp_ver = (uint16_t)cp[0x1e] | ((uint16_t)cp[0x1f] << 8);
	if (cp_ver < 13)
		fail(8, "commpage");
	uint64_t map = bsd_call(197, 0, 16384, 3 | 4, 0x1002 | 0x0800, (uint64_t)-1, 0, &c);
	if (c || (map & 16383u) != 0)
		fail(9, "mmap");
	volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)map;
	p[0] = 0x1122334455667788ULL;
	if (pac_strip_check(0x000012345678ULL) != 0x000012345679ULL)
		fail(10, "xpacd");
	uint64_t tagged = map | (0x35ULL << 48);
	uint64_t loaded = 0;
	__asm__ volatile(
		"mov x10, %[ptr]\n"
		".inst 0xf820054b\n" /* ldraa x11, [x10, #0] */
		"mov %[out], x11\n"
		: [out] "=r"(loaded) : [ptr] "r"(tagged) : "x10", "x11", "memory");
	if (loaded != 0x1122334455667788ULL)
		fail(11, "ldraa");
	bsd_call(73, map, 16384, 0, 0, 0, 0, &c);
	if (c)
		fail(12, "munmap");
	write_str("DARWIN_PROBE_OK\n");
	bsd_call(1, 0, 0, 0, 0, 0, 0, 0);
}
