#define _GNU_SOURCE
#include "core/host/linux/host.h"
#ifdef __linux__
#include "core/abi/isa.h"
#include <sched.h>
#include <sys/prctl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#if defined(__riscv) && __has_include(<asm/hwprobe.h>)
#include <asm/hwprobe.h>
#include <sys/syscall.h>
#endif
#if defined(__riscv)
#include <sys/auxv.h>
#ifndef PR_RISCV_V_SET_CONTROL
#define PR_RISCV_V_SET_CONTROL 69
#endif
#ifndef PR_RISCV_V_GET_CONTROL
#define PR_RISCV_V_GET_CONTROL 70
#endif
#ifndef PR_RISCV_V_VSTATE_CTRL_ON
#define PR_RISCV_V_VSTATE_CTRL_ON 2
#endif
#ifndef PR_RISCV_V_VSTATE_CTRL_CUR_MASK
#define PR_RISCV_V_VSTATE_CTRL_CUR_MASK 0x3
#endif
#ifndef PR_RISCV_V_VSTATE_CTRL_INHERIT
#define PR_RISCV_V_VSTATE_CTRL_INHERIT (1 << 4)
#endif
#endif
#include <unistd.h>

static uint32_t available_cpus(void) {
	cpu_set_t allowed;
	if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0)
		return (uint32_t)CPU_COUNT(&allowed);
	long online = sysconf(_SC_NPROCESSORS_ONLN);
	return online > 0 && (unsigned long)online <= UINT32_MAX ? (uint32_t)online : 1;
}

c64_host_caps c64_host_capabilities(void) {
	unsigned isa = 0, ext = 0, vlenb = 0;
	bool fast_lui_mem = false, zvfh = false;
#if defined(__riscv)
	bool hwcap_v = (getauxval(AT_HWCAP) & (1ul << ('V' - 'A'))) != 0;
	bool vector = hwcap_v;
#endif
#if defined(SYS_riscv_hwprobe) && defined(RISCV_HWPROBE_KEY_IMA_EXT_0)
#ifndef RISCV_HWPROBE_IMA_V
#define RISCV_HWPROBE_IMA_V (UINT64_C(1) << 2)
#endif
#ifndef RISCV_HWPROBE_EXT_ZBA
#define RISCV_HWPROBE_EXT_ZBA (UINT64_C(1) << 3)
#endif
#ifndef RISCV_HWPROBE_EXT_ZBB
#define RISCV_HWPROBE_EXT_ZBB (UINT64_C(1) << 4)
#endif
#ifndef RISCV_HWPROBE_EXT_ZBS
#define RISCV_HWPROBE_EXT_ZBS (UINT64_C(1) << 5)
#endif
	struct riscv_hwprobe p = {.key = RISCV_HWPROBE_KEY_IMA_EXT_0};
	if (!syscall(SYS_riscv_hwprobe, &p, 1u, 0u, nullptr, 0u) && p.key >= 0) {
		/* Under abi.riscv_v_default_allow=0, Linux clears HWCAP_V until this thread
			opts in via PR_RISCV_V_SET_CONTROL; trust hwprobe IMA_V for hardware presence. */
		vector = (p.value & RISCV_HWPROBE_IMA_V) != 0;
		if (p.value & RISCV_HWPROBE_EXT_ZBA)
			isa |= C64_ZBA;
		if (p.value & RISCV_HWPROBE_EXT_ZBB)
			isa |= C64_ZBB;
		if (p.value & RISCV_HWPROBE_EXT_ZBS)
			isa |= C64_ZBS;
		if (p.value & (UINT64_C(1) << 7)) /* Zbc */
			ext |= C64_ZBC;
		if (p.value & (UINT64_C(1) << 17)) /* Zvbb */
			ext |= C64_ZVBB;
		if ((p.value & ((UINT64_C(1) << 18) | (UINT64_C(1) << 21) | (UINT64_C(1) << 22))) ==
			((UINT64_C(1) << 18) | (UINT64_C(1) << 21) | (UINT64_C(1) << 22))) /* Zvbc+Zvkned+Zvknha */
			ext |= C64_ZVCRYPTO;
		if (p.value & (UINT64_C(1) << 27)) /* Zfh */
			ext |= C64_ZFH;
		if (p.value & (UINT64_C(1) << 30)) { /* Zvfh */
			zvfh = true;
			ext |= C64_ZVFH;
		}
		if (p.value & (UINT64_C(1) << 35))
			isa |= C64_ZICOND;
		if (p.value & (UINT64_C(1) << 32))
			fast_lui_mem = true;
	}
#endif
#if defined(__riscv)
	/* The B bit in the ELF capabilities denotes the complete B extension. */
	if (getauxval(AT_HWCAP) & (1ul << ('B' - 'A')))
		isa |= C64_ZBA | C64_ZBB | C64_ZBS;
#endif
	unsigned probed = isa;
#if defined(__riscv)
	const char *override = secure_getenv("CRAFT64_TEST_ISA");
	const char *disable = secure_getenv("CRAFT64_TEST_RVV");
	bool rvv_disabled =
		(override && !strcmp(override, "gc")) || (disable && !strcmp(disable, "off"));
	if (vector && !rvv_disabled) {
		int control = prctl(PR_RISCV_V_GET_CONTROL, 0ul, 0ul, 0ul, 0ul);
		if (control >= 0 &&
			(control & PR_RISCV_V_VSTATE_CTRL_CUR_MASK) != PR_RISCV_V_VSTATE_CTRL_ON) {
			/* Under sysctl abi.riscv_v_default_allow=0, opt this thread (and future
				execve children) into V context; fall back to current-thread-only if
				policy forbids inheritance, or safely stay scalar if denied. */
			unsigned long req = (unsigned long)PR_RISCV_V_VSTATE_CTRL_ON |
								((unsigned long)PR_RISCV_V_VSTATE_CTRL_ON << 2) |
								(unsigned long)PR_RISCV_V_VSTATE_CTRL_INHERIT;
			if (prctl(PR_RISCV_V_SET_CONTROL, req, 0ul, 0ul, 0ul) != 0)
				(void)prctl(PR_RISCV_V_SET_CONTROL, (unsigned long)PR_RISCV_V_VSTATE_CTRL_ON,
							0ul, 0ul, 0ul);
			control = prctl(PR_RISCV_V_GET_CONTROL, 0ul, 0ul, 0ul, 0ul);
		}
		if ((control >= 0 &&
			(control & PR_RISCV_V_VSTATE_CTRL_CUR_MASK) == PR_RISCV_V_VSTATE_CTRL_ON) ||
			(control < 0 && (errno == EINVAL || errno == ENOSYS) && hwcap_v)) {
			unsigned long bytes;
			__asm__ volatile("csrr %0, 0xc22" : "=r"(bytes));
			if (bytes >= C64_RVV_MIN_VLENB && bytes <= C64_RVV_MAX_VLENB &&
				!(bytes & (bytes - 1)))
				vlenb = (unsigned)bytes;
		}
	}
	if (override && !strcmp(override, "gc")) {
		isa = 0;
		ext = 0;
		vlenb = 0;
	}
	if (!vlenb) {
		ext &= ~(unsigned)(C64_ZVBB | C64_ZVFH | C64_ZVCRYPTO);
		zvfh = false;
	}
	if (override && !strcmp(override, "rva22")) {
		isa = C64_ZBA | C64_ZBB | C64_ZBS;
		ext &= ~(unsigned)(C64_ZBC | C64_ZVBB | C64_ZVFH | C64_ZFH | C64_ZVCRYPTO);
		zvfh = false;
	} else if (override && !strcmp(override, "rva23")) {
		isa = C64_SCALAR_ISA;
	}
#endif
	return (c64_host_caps){.scalar_isa = isa,
							.ext_isa = ext,
							.vlenb = vlenb,
							.probed_isa = probed,
							.available_cpus = available_cpus(),
							.fast_lui_mem = fast_lui_mem,
							.zvfh = zvfh};
}
#endif
