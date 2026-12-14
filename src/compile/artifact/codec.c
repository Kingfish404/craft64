#include "compile/artifact/artifact.h"
#include "core/base/digest.h"
#include "core/base/endian.h"
#include <stdlib.h>
#include <string.h>

enum { HEADER = 204, TRAILER = 32, RELOC_BYTES = 12, DEOPT_BYTES = 40, LINK_BYTES = 20 };
static const uint8_t magic[8] = "C64ART";

static size_t body_size(const c64_artifact *a) {
	if (!a->key.count || a->key.count > C64_BLOCK_INSNS || !a->word_count ||
		a->word_count > C64_CODE_WORDS || a->reloc_count > C64_RELOCS || a->deopt_count > C64_DEOPTS ||
		a->link_count > C64_LINKS)
		return 0;
	return HEADER + 4 * (a->key.count + a->word_count) + RELOC_BYTES * a->reloc_count +
			DEOPT_BYTES * a->deopt_count + LINK_BYTES * a->link_count;
}
static_assert(HEADER + 4 * (C64_BLOCK_INSNS + C64_CODE_WORDS) + RELOC_BYTES * C64_RELOCS +
				DEOPT_BYTES * C64_DEOPTS + LINK_BYTES * C64_LINKS + TRAILER <= C64_ART_WIRE_MAX);

/* Wire offsets and integer widths are independent of C struct layout. */
#define HEADER_FIELDS(F, a) \
	F(32, 12, (a).key.abi) F(32, 16, (a).key.exact) F(32, 20, (a).key.count) \
	F(32, 24, (a).word_count) F(32, 28, (a).reloc_count) F(32, 32, (a).deopt_count) F(32, 36, (a).key.flags) \
	F(64, 40, (a).key.pc.value) F(64, 48, (a).key.mapping_epoch) F(64, 56, (a).key.generation) \
	F(32, 192, (a).link_count) F(32, 196, (a).deferred_edges) F(32, 200, (a).kills_entry_flags)
#define RELOC_FIELDS(F, r) F(32, 0, (r).offset) F(32, 4, (r).target) F(32, 8, (r).kind)
#define DEOPT_FIELDS(F, d) \
	F(32, 0, (d).offset) F(32, 4, (d).recovery) F(32, 8, (d).instruction) F(32, 12, (d).element) \
	F(32, 16, (d).access) F(32, 20, (d).size) F(32, 24, (d).reason) F(32, 28, (d).frontier) \
	F(32, 32, (d).resume) F(32, 36, (d).slow)
#define LINK_FIELDS(F, l) F(64, 0, (l).target.value) F(32, 8, (l).address) F(32, 12, (l).check) F(32, 16, (l).jump)
#define PUT(bits, offset, field) c64_store_le##bits(p + (offset), field);
#define GET(bits, offset, field) (field) = c64_load_le##bits(p + (offset));

static void body(const c64_artifact *a, uint8_t *p) {
	const c64_block_key *k = &a->key;
	memcpy(p, magic, 8);
	c64_store_le32(p + 8, C64_ART_SCHEMA);
	HEADER_FIELDS(PUT, *a)
	memcpy(p + 64, k->image.bytes, 32);
	memcpy(p + 96, k->profile.bytes, 32);
	memcpy(p + 128, a->identity.bytes, 32);
	memcpy(p + 160, a->host, 32);
	p += HEADER;
	for (uint32_t i = 0; i < k->count; ++i, p += 4)
		c64_store_le32(p, k->source[i]);
	for (uint32_t i = 0; i < a->word_count; ++i, p += 4)
		c64_store_le32(p, a->words[i]);
	for (uint32_t i = 0; i < a->reloc_count; ++i, p += RELOC_BYTES) {
		RELOC_FIELDS(PUT, a->relocs[i])
	}
	for (uint32_t i = 0; i < a->deopt_count; ++i, p += DEOPT_BYTES) {
		DEOPT_FIELDS(PUT, a->deopts[i])
	}
	for (uint32_t i = 0; i < a->link_count; ++i, p += LINK_BYTES) {
		LINK_FIELDS(PUT, a->links[i])
	}
}

static c64_status digest_body(const uint8_t *bytes, size_t n, c64_digest *out) {
	return c64_identity("relocatable.artifact", C64_ART_SCHEMA, (c64_byte_span){bytes, n}, out);
}

c64_status c64_artifact_digest(const c64_artifact *a, c64_digest *out) {
	size_t n = a ? body_size(a) : 0;
	if (!n || !out)
		return C64_ERR_FORMAT;
	uint8_t bytes[C64_ART_WIRE_MAX];
	body(a, bytes);
	return digest_body(bytes, n, out);
}

/* Only for fresh, unsealed compiler output. Validate before encoding, then
	hash the actual wire bytes once. Imports must verify their supplied seals. */
c64_status c64_artifact_encode_local(c64_artifact *a, uint8_t **out, size_t *used) {
	if (!out || !used)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	*used = 0;
	c64_status st = c64_artifact_check_layout(a);
	if (st != C64_OK)
		return st;
	size_t n = body_size(a);
	if (!n || c64_block_identity(&a->key, &a->identity) != C64_OK)
		return C64_ERR_FORMAT;
	uint8_t *bytes = malloc(n + TRAILER);
	if (!bytes)
		return C64_ERR_NOMEM;
	body(a, bytes);
	st = digest_body(bytes, n, &a->digest);
	if (st != C64_OK) {
		free(bytes);
		return st;
	}
	memcpy(bytes + n, a->digest.bytes, TRAILER);
	*out = bytes;
	*used = n + TRAILER;
	return C64_OK;
}

c64_status c64_artifact_encode(const c64_artifact *a, uint8_t *out, size_t capacity, size_t *used) {
	if (!out || !used)
		return C64_ERR_ARGUMENT;
	c64_status st = c64_artifact_validate(a);
	if (st != C64_OK)
		return st;
	size_t n = body_size(a);
	if (capacity < n + TRAILER)
		return C64_ERR_CAPACITY;
	body(a, out);
	memcpy(out + n, a->digest.bytes, TRAILER);
	*used = n + TRAILER;
	return C64_OK;
}

c64_status c64_artifact_decode(c64_byte_span wire, c64_artifact *out) {
	const uint8_t *p = wire.data;
	if (!p || !out)
		return C64_ERR_ARGUMENT;
	if (wire.size < HEADER + TRAILER || wire.size > C64_ART_WIRE_MAX || memcmp(p, magic, 8) ||
		c64_load_le32(p + 8) != C64_ART_SCHEMA)
		return C64_ERR_FORMAT;
	c64_artifact a = {0};
	if (c64_load_le32(p + 200) > 1)
		return C64_ERR_FORMAT;
	HEADER_FIELDS(GET, a)
	size_t n = body_size(&a);
	if (!n || n + TRAILER != wire.size)
		return C64_ERR_FORMAT;
	memcpy(a.key.image.bytes, p + 64, 32);
	memcpy(a.key.profile.bytes, p + 96, 32);
	memcpy(a.identity.bytes, p + 128, 32);
	memcpy(a.host, p + 160, 32);
	memcpy(a.digest.bytes, p + n, TRAILER);
	p += HEADER;
	for (uint32_t i = 0; i < a.key.count; ++i, p += 4)
		a.key.source[i] = c64_load_le32(p);
	for (uint32_t i = 0; i < a.word_count; ++i, p += 4)
		a.words[i] = c64_load_le32(p);
	for (uint32_t i = 0; i < a.reloc_count; ++i, p += RELOC_BYTES) {
		RELOC_FIELDS(GET, a.relocs[i])
	}
	for (uint32_t i = 0; i < a.deopt_count; ++i, p += DEOPT_BYTES) {
		DEOPT_FIELDS(GET, a.deopts[i])
	}
	for (uint32_t i = 0; i < a.link_count; ++i, p += LINK_BYTES) {
		LINK_FIELDS(GET, a.links[i])
	}
	c64_status st = c64_artifact_validate(&a);
	if (st == C64_OK)
		*out = a;
	return st;
}
