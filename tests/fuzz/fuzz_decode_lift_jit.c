#include "isa/aarch64/decode/helpers.h"
#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include "runtime/jit/jit.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 6)
		return 0;
	static const uint32_t flag_presets[] = {
		0u,
		C64_ZBA | C64_ZBB | C64_ZBS | C64_CHAIN,
		C64_SCALAR_ISA | C64_CHAIN,
		C64_SCALAR_ISA | C64_CHAIN | C64_RVV,
		C64_SCALAR_ISA | C64_CHAIN | C64_RVV | C64_DIRECT_VA | C64_BIASED | C64_GUARD,
		C64_SCALAR_ISA | C64_CHAIN | C64_RVV | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET |
			C64_FAST_STORES,
	};
	uint32_t flags = flag_presets[data[0] % (sizeof(flag_presets) / sizeof(*flag_presets))];
	uint32_t exact = (data[1] & 1u) && !(flags & C64_OPEN_BUDGET) ? 1u : 0u;
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;

	size_t nwords = (size - 2) / 4;
	if (nwords == 0)
		return 0;
	if (nwords > 32)
		nwords = 32;

	c64_frozen req = {
		.profile = prof,
		.key = {.pc = {0x40000},
			.generation = 1,
			.mapping_epoch = 1,
			.abi = C64_NATIVE_ABI,
			.exact = exact,
			.flags = flags},
	};
	if (c64_profile_identity(&req.profile, &req.key.profile) != C64_OK)
		abort();

	uint32_t count = 0;
	for (size_t i = 0; i < nwords; ++i) {
		uint32_t w = c64_load_le32(data + 2 + i * 4);
		c64_decoded dec = {0};
		bool is_scalar = c64_decode((c64_guest_pc){0x40000 + i * 4}, w, &prof, &dec) == C64_DECODED;
		c64_helper hlp = {0};
		bool is_helper = c64_helper_classify(w, &hlp);
		if (is_scalar && is_helper && !(dec.info->opcode == C64_OP_NOP && hlp.id == C64_H_HINT))
			abort();
		if (is_helper && !c64_helper_verify(&hlp))
			abort();
		req.key.source[count++] = w;
		if (!is_scalar && !is_helper)
			break;
		if (is_scalar && (dec.info->effects & C64_EFFECT_FLOW))
			break;
		if (is_scalar && !(flags & C64_CHAIN) && (dec.info->effects & C64_EFFECT_WRITE))
			break;
	}
	req.key.count = count;

	c64_artifact art;
	c64_guest_pc edges[2];
	unsigned ecount = 0;
	if (c64_jit_compile(&req, &art, edges, &ecount) == C64_OK) {
		if (c64_artifact_validate(&art) != C64_OK)
			abort();
		static uint8_t wire[C64_ART_WIRE_MAX];
		size_t used = 0;
		if (c64_artifact_encode(&art, wire, sizeof(wire), &used) == C64_OK) {
			c64_artifact roundtrip;
			if (c64_artifact_decode((c64_byte_span){wire, used}, &roundtrip) != C64_OK)
				abort();
			if (c64_artifact_validate(&roundtrip) != C64_OK)
				abort();
		}
	}
	return 0;
}
