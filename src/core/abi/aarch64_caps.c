#include "core/abi/aarch64_caps.h"
#include <stdlib.h>
#include <string.h>

static bool env_truthy(const char *name) {
	const char *v = getenv(name);
	return v && (!strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "true"));
}

c64_aarch64_caps c64_aarch64_caps_resolve(bool desktop_mode) {
	bool baseline = env_truthy("CRAFT64_HWCAP_BASELINE");
	bool want_sve = env_truthy("CRAFT64_HWCAP_SVE");
	bool want_mops = env_truthy("CRAFT64_HWCAP_MOPS");
	/* In --desktop mode, omit SVE/SVE2 and MOPS by default so libraries select
		JIT-lowered 128-bit NEON+DotProd+I8MM and native scalar/NEON memcpy paths
		instead of C-helper MOPS traps, unless CRAFT64_HWCAP_{SVE,MOPS}=1 is set.
		CRAFT64_HWCAP_BASELINE always takes precedence. */
	bool has_sve = !baseline && (!desktop_mode || want_sve);
	bool has_mops = !baseline && (!desktop_mode || want_mops);

	uint64_t hwcap = baseline ? UINT64_C(0x0012f9fb)
							: has_sve ? UINT64_C(0x2f52f9fb)
										: (UINT64_C(0x2f52f9fb) & ~UINT64_C(0x00400000));
	uint64_t hwcap2 = baseline ? UINT64_C(0) : UINT64_C(0x180000017382);
	if (!has_sve)
		hwcap2 &= ~UINT64_C(0x1202);
	if (!has_mops)
		hwcap2 &= ~(UINT64_C(1) << 43);

	uint64_t pfr0 = baseline ? 0 : ((has_sve ? (UINT64_C(1) << 32) : 0) | (UINT64_C(1) << 48));
	uint64_t zfr0 =
		has_sve ? (UINT64_C(1) | (UINT64_C(1) << 20) | (UINT64_C(1) << 44)) : UINT64_C(0);
	uint64_t isar0 = (UINT64_C(2) << 4) | (UINT64_C(1) << 8) | (UINT64_C(1) << 12) |
					(UINT64_C(1) << 16) | (UINT64_C(2) << 20) | (UINT64_C(1) << 28) |
					(UINT64_C(1) << 32) | (UINT64_C(1) << 44);
	if (!baseline)
		isar0 |= (UINT64_C(2) << 52) | (UINT64_C(1) << 60);
	uint64_t isar1 = (UINT64_C(1) << 12) | (UINT64_C(1) << 16) |
					((baseline ? UINT64_C(1) : UINT64_C(2)) << 20);
	if (!baseline)
		isar1 |= (UINT64_C(1) << 32) | (UINT64_C(1) << 36) | (UINT64_C(1) << 44) |
				(UINT64_C(1) << 52);
	uint64_t isar2 =
		baseline ? 0 : ((has_mops ? (UINT64_C(1) << 16) : 0) | (UINT64_C(1) << 20));
	/* Derive ID_AA64MMFR2_EL1.AT (FEAT_LSE2) directly from HWCAP_USCAT (bit 25). */
	uint64_t mmfr2 = (hwcap & (UINT64_C(1) << 25)) ? (UINT64_C(1) << 32) : UINT64_C(0);

	const char *features = baseline
		? "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp"
		: has_sve
			? (has_mops
					? "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
						"sve dit uscat ilrcpc flagm sb sve2 flagm2 frint svei8mm svebf16 i8mm bf16 rng mops hbc"
					: "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
						"sve dit uscat ilrcpc flagm sb sve2 flagm2 frint svei8mm svebf16 i8mm bf16 rng hbc")
			: (has_mops
					? "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
						"dit uscat ilrcpc flagm sb flagm2 frint i8mm bf16 rng mops hbc"
					: "fp asimd aes pmull sha1 sha2 crc32 atomics cpuid asimdrdm jscvt fcma lrcpc sha3 asimddp "
						"dit uscat ilrcpc flagm sb flagm2 frint i8mm bf16 rng hbc");

	return (c64_aarch64_caps){
		.hwcap = hwcap,
		.hwcap2 = hwcap2,
		.midr_el1 = 0x410fd400u,
		.ctr_el0 = 0x8444c004u,
		.id_aa64pfr0 = pfr0,
		.id_aa64zfr0 = zfr0,
		.id_aa64isar0 = isar0,
		.id_aa64isar1 = isar1,
		.id_aa64isar2 = isar2,
		.id_aa64mmfr0 = UINT64_C(0x00000002),
		.id_aa64mmfr2 = mmfr2,
		.cpuinfo_features = features,
		.baseline = baseline,
		.has_sve = has_sve,
	};
}
