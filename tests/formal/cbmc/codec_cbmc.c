#include "check.h"
#ifdef __CPROVER__
/* Small-scope array capacities keep the production codec.c/validate.c/keys.c
	wire format, arithmetic, bounds, and round-trip checks intact without
	bit-blasting 64 KiB stack buffers. Native execution verifies full sizes. */
#define C64_ABI_VERSIONS_H
enum {
	C64_ART_SCHEMA = 3,
	C64_NATIVE_ABI = 15,
	C64_BLOCK_INSNS = 1,
	C64_CODE_WORDS = 2,
	C64_RELOCS = 1,
	C64_LINKS = 1,
	C64_FAULTS = 2 * C64_BLOCK_INSNS,
	C64_DEOPTS = 1,
	C64_ART_WIRE_MAX = 384
};
#endif
#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include <string.h>

#ifdef __CPROVER__
#include "compile/artifact/codec.c"
#include "compile/artifact/validate.c"
#include "compile/artifact/keys.c"
#include "compile/target/rv64/encode.c"

/* Cover arbitrary corrupt headers up to a full multi-section artifact
	containing source words, RV64 words, relocs, a deopt, links, and seals. */
enum { LIMIT = HEADER + 4 * (C64_BLOCK_INSNS + C64_CODE_WORDS) + RELOC_BYTES * C64_RELOCS +
				DEOPT_BYTES * C64_DEOPTS + LINK_BYTES * C64_LINKS + TRAILER };

/* The wire proof permits all seal values, stable across validation and
	re-encoding. Hash compression itself uses intentional modular arithmetic.
	Keep the real key serialization, body serialization and seal comparisons. */
static c64_digest key_seal, body_seal;

c64_status c64_identity(const char *domain, uint32_t version, c64_byte_span payload,
						c64_digest *out) {
	assert(domain && __CPROVER_r_ok(payload.data, payload.size));
	*out = version == C64_NATIVE_ABI ? key_seal : body_seal;
	return C64_OK;
}

/* Over-approximate ISA and recovery acceptance. Even invalid instructions
	and deopts have to round-trip safely if admitted by these predicates.
	The native run below links the complete production validators. */
bool rv_decode(uint32_t w, rv_decoded *out) {
	*out = (rv_decoded){.opcode = w & 127, .rd = (w >> 7) & 31, .f3 = (w >> 12) & 7,
						.rs1 = (w >> 15) & 31, .rs2 = (w >> 20) & 31};
	return true;
}

bool rv_decode_isa(uint32_t w, unsigned isa, rv_decoded *out) {
	(void)isa;
	return rv_decode(w, out);
}

bool c64_deopts_valid(const c64_artifact *a) {
	(void)a;
	return true;
}

int main(void) {
	uint8_t wire[LIMIT], dst[LIMIT];
	__CPROVER_havoc_object(wire);
	__CPROVER_havoc_object(dst);
	__CPROVER_havoc_object(&key_seal);
	__CPROVER_havoc_object(&body_seal);
	size_t n = nondet_u32(), capacity = nondet_u32();
	__CPROVER_assume(n <= LIMIT && capacity <= LIMIT);
	size_t guard = nondet_u32();
	__CPROVER_assume(guard < LIMIT);
	uint8_t canary = dst[guard];
	c64_artifact a;
	a.word_count = UINT32_MAX;
	c64_status st = c64_artifact_decode((c64_byte_span){wire, n}, &a);
	if (st != C64_OK) {
		assert(st == C64_ERR_FORMAT && a.word_count == UINT32_MAX);
		return 0;
	}
	assert(a.key.count && a.word_count && body_size(&a) + TRAILER == n);
	size_t used = 0;
	st = c64_artifact_encode(&a, dst, capacity, &used);
	if (capacity < n) {
		assert(st == C64_ERR_CAPACITY && used == 0);
		assert(dst[guard] == canary);
		return 0;
	}
	assert(st == C64_OK && used == n && used <= capacity);
	if (guard >= n)
		assert(dst[guard] == canary);
	/* Universal byte equality without a second buffer-length loop. */
	size_t i = nondet_u32();
	if (i < n)
		assert(dst[i] == wire[i]);
	return 0;
}
#else
#include "fixture.h"

static void reject(const uint8_t *wire, size_t n) {
	c64_artifact a;
	a.word_count = UINT32_MAX;
	assert(c64_artifact_decode((c64_byte_span){wire, n}, &a) == C64_ERR_FORMAT);
	assert(a.word_count == UINT32_MAX);
}

static void round_trip(c64_artifact *a) {
	uint8_t input[513], output[514];
	uint8_t *wire = input + 1;
	size_t n = 0;
	assert(c64_artifact_seal(a) == C64_OK);
	assert(c64_artifact_encode(a, wire, sizeof(input) - 1, &n) == C64_OK);
	c64_artifact decoded;
	assert(c64_artifact_decode((c64_byte_span){wire, n}, &decoded) == C64_OK);
	memset(output, 0xa5, sizeof(output));
	for (size_t cap = 0; cap < n; ++cap) {
		size_t used = 0;
		assert(c64_artifact_encode(&decoded, output + 1, cap, &used) == C64_ERR_CAPACITY);
		assert(used == 0);
		reject(wire, cap);
	}
	for (size_t i = 0; i < sizeof(output); ++i)
		assert(output[i] == 0xa5);
	size_t used = 0;
	assert(c64_artifact_encode(&decoded, output + 1, n, &used) == C64_OK);
	assert(used == n && !memcmp(wire, output + 1, n));
	assert(output[0] == 0xa5 && output[n + 1] == 0xa5);
	for (size_t i = 0; i < n; ++i) {
		for (unsigned bit = 0; bit < 8; ++bit) {
			wire[i] ^= (uint8_t)(1u << bit);
			reject(wire, n);
			wire[i] ^= (uint8_t)(1u << bit);
		}
	}
	static const size_t counts[] = {20, 24, 28, 32, 192};
	for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i) {
		uint8_t *p = wire + counts[i];
		uint32_t saved = c64_load_le32(p);
		c64_store_le32(p, UINT32_MAX);
		reject(wire, n);
		c64_store_le32(p, saved);
	}
	printf("Codec passed %zu bytes, all truncations, short outputs and single-bit mutations\n", n);
}

int main(void) {
	c64_artifact a;
	init_artifact(&a);
	round_trip(&a);
	/* A patchable chained block exercises relocations and direct links. */
	a.key.flags = C64_CHAIN | C64_OPEN_BUDGET;
	for (unsigned i = 0; i < 12; ++i)
		a.host[i] = (uint8_t)(15 + i);
	a.word_count = 4;
	a.words[0] = rv_j(0, 0);
	a.words[1] = rv_u(RV_AUIPC, R_T1, 0);
	a.words[2] = rv_i(RV_LOAD, R_T2, 3, R_T1, 0);
	a.words[3] = rv_i(RV_JALR, 0, 0, R_T2, 0);
	a.deopts[0].offset = a.deopts[0].recovery = 12;
	a.link_count = a.reloc_count = 1;
	a.links[0] = (c64_direct_link){.target = {0x2000}, .check = 4};
	a.relocs[0] = (c64_reloc){.target = 4, .kind = C64_RELOC_JAL};
	round_trip(&a);
	return 0;
}
#endif
