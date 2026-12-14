#include "core/base/endian.h"
#include "craft64/engine.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static uint64_t splitmix(uint64_t *s) {
	uint64_t z = (*s += UINT64_C(0x9e3779b97f4a7c15));
	z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
	return z ^ (z >> 31);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 12)
		return 0;
	uint64_t seed = c64_load_le64(data);
	const uint8_t *code = data + 8;
	size_t code_bytes = (size - 8) & ~(size_t)3u;
	if (code_bytes == 0)
		return 0;
	if (code_bytes > 256)
		code_bytes = 256;

	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_engine *eng = NULL;
	if (c64_engine_create(&prof, &eng) != C64_OK)
		return 0;
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_INTERP;
	cfg.va_mode = C64_VA_PORTABLE;
	if (c64_engine_configure(eng, &cfg) != C64_OK) {
		c64_engine_destroy(eng);
		return 0;
	}
	c64_vm *vm = c64_engine_memory(eng);
	c64_guest_range code_range = {{0x40000}, {C64_PAGE_SIZE}};
	c64_guest_range data_range = {{0x50000}, {2u * C64_PAGE_SIZE}};
	c64_fault fault = {0};
	if (c64_vm_map(vm, code_range, C64_PERM_READ | C64_PERM_WRITE) != C64_OK ||
		c64_vm_map(vm, data_range, C64_PERM_READ | C64_PERM_WRITE) != C64_OK) {
		c64_engine_destroy(eng);
		return 0;
	}
	if (c64_vm_write(vm, 0x40000, code, code_bytes, &fault) != C64_OK) {
		c64_engine_destroy(eng);
		return 0;
	}
	/* Append BRK #0 terminator so valid fall-through halts cleanly. */
	uint8_t brk[4];
	c64_store_le32(brk, UINT32_C(0xd4200000));
	(void)c64_vm_write(vm, 0x40000 + code_bytes, brk, 4, &fault);
	if (c64_vm_protect(vm, code_range, C64_PERM_READ | C64_PERM_EXEC) != C64_OK) {
		c64_engine_destroy(eng);
		return 0;
	}

	c64_guest_context *ctx = c64_engine_context(eng);
	ctx->pc.value = 0x40000;
	ctx->sp = 0x51000;
	ctx->nzcv = (uint32_t)(splitmix(&seed) & 0xfu) << 28;
	for (unsigned i = 0; i < 31; ++i) {
		uint64_t v = splitmix(&seed);
		if ((i & 3u) == 0)
			v = 0x50000 + (v & 0x1fc0u);
		ctx->x[i] = v;
	}
	for (unsigned i = 0; i < 32; ++i) {
		ctx->v[i].lo = splitmix(&seed);
		ctx->v[i].hi = splitmix(&seed);
	}
	(void)c64_engine_run(eng, (c64_budget){.present = true, .instructions = 64});
	c64_engine_destroy(eng);
	return 0;
}
