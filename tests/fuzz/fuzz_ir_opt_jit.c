#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include "fuzz_gen.h"
#include "runtime/jit/jit.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size < 10)
		return 0;
	static const uint32_t open_tiers[] = {
		C64_CHAIN | C64_FAST_STORES,
		C64_CHAIN | C64_ZBA | C64_ZBB | C64_ZBS | C64_FAST_STORES,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV | C64_FAST_STORES,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV | C64_DIRECT_VA | C64_BIASED | C64_GUARD |
			C64_FAST_STORES,
		C64_CHAIN | C64_SCALAR_ISA | C64_RVV | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET |
			C64_FAST_STORES,
	};
	uint32_t flags = open_tiers[data[0] % (sizeof(open_tiers) / sizeof(*open_tiers))];
	bool structured = (data[1] & 1u) != 0;

	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;

	uint32_t raw_words[32];
	uint32_t raw_n = 0;
	if (structured) {
		/* Use libFuzzer bytes to seed structured multi-block CFG traces. */
		rng_t r = {c64_load_le64(data + 2)};
		fuzz_case fc;
		generate_case(&r, MODE_CFG, &fc);
		raw_n = fc.ninsns > 32u ? 32u : fc.ninsns;
		memcpy(raw_words, fc.insns, raw_n * sizeof(uint32_t));
	} else {
		/* Raw fuzzer bytes interpreted as AArch64 words for multi-block admission. */
		size_t n = (size - 2) / 4;
		if (n > 32)
			n = 32;
		for (size_t i = 0; i < n; ++i)
			raw_words[i] = c64_load_le32(data + 2 + i * 4);
		raw_n = (uint32_t)n;
	}
	if (!raw_n)
		return 0;

	/* Mirror frontend admission rules for multi-block superblocks (side exits + loops). */
	c64_frozen req = {
		.profile = prof,
		.key = {.pc = {FUZZ_CODE_ADDR},
			.generation = 1,
			.mapping_epoch = 1,
			.abi = C64_NATIVE_ABI,
			.exact = 0,
			.flags = flags},
	};
	if (c64_profile_identity(&req.profile, &req.key.profile) != C64_OK)
		abort();

	c64_guest_pc here = req.key.pc;
	c64_guest_pc visited[32];
	uint64_t inline_lr = 0;
	unsigned side_exits = 0, ext_exits = 0;
	for (uint32_t i = 0; i < raw_n && req.key.count < 32u; ++i) {
		if (here.value / C64_PAGE_SIZE != req.key.pc.value / C64_PAGE_SIZE)
			break;
		uint32_t word_idx = (uint32_t)((here.value - req.key.pc.value) >> 2);
		if (word_idx >= raw_n)
			break;
		uint32_t w = raw_words[word_idx];
		c64_decoded d;
		c64_helper h;
		if (!c64_jit_decode_tier(here, w, &prof, flags, &d, &h))
			break;
		visited[req.key.count] = here;
		req.key.source[req.key.count++] = w;
		if (d.info->effects & C64_EFFECT_FLOW) {
			bool cond = d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
						d.info->form == C64_FORM_COND19;
			uint64_t tgt = (cond || d.info->opcode == C64_OP_B) ? c64_pc_target(&d).value : 0;
			bool internal = false;
			if (cond) {
				for (uint32_t j = 0; j < req.key.count; ++j)
					if (visited[j].value == tgt) {
						internal = true;
						break;
					}
			}
			bool short_fwd = (flags & C64_OPEN_BUDGET) && cond && tgt > here.value &&
							tgt - here.value <= 64 && !internal;
			bool far_back = tgt < here.value && here.value - tgt >= 1024;
			bool side = cond && !internal && !far_back &&
						(short_fwd ? (side_exits < 12) : (ext_exits < 6 && side_exits < 12));
			if (side) {
				++side_exits;
				if (!short_fwd)
					++ext_exits;
			} else if (d.info->opcode != C64_OP_B) {
				break;
			}
		}
		here = c64_trace_step(here, w, &inline_lr);
		bool seen = false;
		for (uint32_t j = 0; j < req.key.count; ++j)
			if (visited[j].value == here.value) {
				seen = true;
				break;
			}
		if (seen)
			break;
	}
	if (!req.key.count)
		return 0;

	c64_artifact art, art2;
	c64_guest_pc edges[2], edges2[2];
	unsigned ecount = 0, ecount2 = 0;
	if (c64_jit_compile(&req, &art, edges, &ecount) == C64_OK) {
		if (c64_artifact_validate(&art) != C64_OK)
			abort();
		/* Determinism invariant: re-compiling identical trace must produce identical digest. */
		if (c64_jit_compile(&req, &art2, edges2, &ecount2) != C64_OK ||
			memcmp(art.digest.bytes, art2.digest.bytes, sizeof(art.digest.bytes)) != 0)
			abort();
		static uint8_t wire[C64_ART_WIRE_MAX];
		size_t used = 0;
		if (c64_artifact_encode(&art, wire, sizeof(wire), &used) == C64_OK) {
			c64_artifact rt;
			if (c64_artifact_decode((c64_byte_span){wire, used}, &rt) != C64_OK ||
				c64_artifact_validate(&rt) != C64_OK ||
				memcmp(rt.digest.bytes, art.digest.bytes, sizeof(art.digest.bytes)) != 0)
				abort();
		}
	}
	return 0;
}
