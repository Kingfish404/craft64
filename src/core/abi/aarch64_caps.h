#ifndef C64_ABI_AARCH64_CAPS_H
#define C64_ABI_AARCH64_CAPS_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	uint64_t hwcap;
	uint64_t hwcap2;
	uint64_t midr_el1;
	uint64_t ctr_el0;
	uint64_t id_aa64pfr0;
	uint64_t id_aa64zfr0;
	uint64_t id_aa64isar0;
	uint64_t id_aa64isar1;
	uint64_t id_aa64isar2;
	uint64_t id_aa64mmfr0;
	uint64_t id_aa64mmfr2;
	const char *cpuinfo_features;
	bool baseline;
	bool has_sve;
} c64_aarch64_caps;

c64_aarch64_caps c64_aarch64_caps_resolve(bool desktop_mode);

#endif
