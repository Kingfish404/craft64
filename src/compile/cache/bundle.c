#include "compile/cache/storage.h"
#include "core/base/endian.h"
#include "core/base/digest.h"
#include <stdlib.h>
#include <string.h>

/* The sorted fixed-width index can be searched directly in the file mapping. */
enum { HEADER = 80, ENTRY = 48, BUNDLE_VERSION = 4 };
static bool index_valid(c64_byte_span file, const c64_digest *plan, unsigned *count) {
	if (file.size < HEADER || memcmp(file.data, "C64AOT01", 8) ||
		c64_load_le32(file.data + 8) != BUNDLE_VERSION ||
		memcmp(file.data + 16, plan->bytes, 32))
		return false;
	unsigned n = c64_load_le32(file.data + 12);
	size_t pos = HEADER + (size_t)n * ENTRY;
	c64_digest digest;
	if (!n || n > C64_AOT_LIMIT || pos > file.size ||
		c64_identity("aot.index", 1, (c64_byte_span){file.data + HEADER, n * ENTRY}, &digest) != C64_OK ||
		memcmp(digest.bytes, file.data + 48, 32))
		return false;
	uint64_t last = 0;
	for (unsigned i = 0; i < n; ++i) {
		const uint8_t *p = file.data + HEADER + i * ENTRY;
		uint64_t pc = c64_load_le64(p);
		unsigned size = c64_load_le32(p + 12);
		if ((pc & 3) || (i && pc <= last) || c64_load_le32(p + 8) != pos || size < 32 ||
			size > C64_ART_WIRE_MAX || size > file.size - pos)
			return false;
		pos += size;
		last = pc;
	}
	*count = n;
	return pos == file.size;
}
bool c64_bundle_open(c64_bundle *b, c64_storage *s, const c64_digest *plan) {
	ino_t inode = 0;
	c64_byte_span file = c64_storage_read(s, plan, true, C64_AOT_BYTES, &inode);
	unsigned n;
	if (!index_valid(file, plan, &n)) {
		c64_storage_unmap(file);
		return false;
	}
	*b = (c64_bundle){.file = file, .count = n, .inode = inode};
	return true;
}
void c64_bundle_close(c64_bundle *b) {
	if (b->borrowed) {
		*b = (c64_bundle){0};
		return;
	}
	if (b->heap)
		free((void *)b->file.data);
	else
		c64_storage_unmap(b->file);
	*b = (c64_bundle){0};
}
static int pc_order(const void *left, const void *right) {
	const c64_record *a = left, *b = right;
	return (a->pc > b->pc) - (a->pc < b->pc);
}
bool c64_bundle_build(c64_bundle *b, c64_storage *s, const c64_digest *plan, c64_record *r, unsigned n) {
	if (!n || n > C64_AOT_LIMIT)
		return false;
	qsort(r, n, sizeof(*r), pc_order);
	size_t total = HEADER + n * ENTRY;
	for (unsigned i = 0; i < n; ++i) {
		if (r[i].size < 32 || r[i].size > C64_AOT_BYTES - total || (i && r[i - 1].pc == r[i].pc))
			return false;
		total += r[i].size;
	}
	uint8_t *file = malloc(total);
	if (!file)
		return false;
	memcpy(file, "C64AOT01", 8);
	c64_store_le32(file + 8, BUNDLE_VERSION);
	c64_store_le32(file + 12, n);
	memcpy(file + 16, plan->bytes, 32);
	unsigned pos = HEADER + n * ENTRY;
	for (unsigned i = 0; i < n; ++i) {
		uint8_t *p = file + HEADER + ENTRY * i;
		c64_store_le64(p, r[i].pc);
		c64_store_le32(p + 8, pos);
		c64_store_le32(p + 12, (uint32_t)r[i].size);
		memcpy(p + 16, r[i].data + r[i].size - 32, 32);
		memcpy(file + pos, r[i].data, r[i].size);
		pos += (unsigned)r[i].size;
	}
	c64_digest digest;
	if (c64_identity("aot.index", 1, (c64_byte_span){file + HEADER, n * ENTRY}, &digest) != C64_OK) {
		free(file);
		return false;
	}
	memcpy(file + 48, digest.bytes, 32);
	*b = (c64_bundle){.file = {file, total}, .count = n, .heap = true};
	if (c64_storage_write(s, plan, true, b->file)) {
		c64_bundle mapped;
		if (c64_bundle_open(&mapped, s, plan)) {
			free(file);
			*b = mapped;
		}
	}
	return true;
}
static int match_pc(const void *key, const void *record) {
	uint64_t pc = *(const uint64_t *)key, found = c64_load_le64(record);
	return (pc > found) - (pc < found);
}
static unsigned entry_index(const c64_bundle *b, const uint8_t *p) {
	return (unsigned)(p - (b->file.data + HEADER)) / ENTRY;
}
static const uint8_t *entry(const c64_bundle *b, uint64_t pc) {
	if (!b->count)
		return nullptr;
	const uint8_t *p = bsearch(&pc, b->file.data + HEADER, b->count, ENTRY, match_pc);
	if (!p)
		return nullptr;
	unsigned i = entry_index(b, p);
	return (b->rejected[i / 64] & (UINT64_C(1) << (i % 64))) ? nullptr : p;
}
static c64_byte_span member(const c64_bundle *b, const uint8_t *p) {
	return (c64_byte_span){b->file.data + c64_load_le32(p + 8), c64_load_le32(p + 12)};
}
c64_byte_span c64_bundle_find(const c64_bundle *b, uint64_t pc) {
	const uint8_t *p = entry(b, pc);
	return p ? member(b, p) : (c64_byte_span){0};
}
c64_cache_lookup c64_bundle_get(c64_bundle *b, c64_storage *s, c64_frozen *r, c64_artifact *a) {
	const uint8_t *p = entry(b, r->key.pc.value);
	if (!p)
		return C64_CACHE_MISS;
	c64_byte_span bytes = member(b, p);
	if (!memcmp(p + 16, bytes.data + bytes.size - 32, 32) && c64_artifact_decode(bytes, a) == C64_OK)
		return c64_rebind_artifact(r, a) ? C64_CACHE_HIT : C64_CACHE_REJECT;
	/* A mismatched request can change on the next lookup. Corrupt bytes cannot. */
	unsigned i = entry_index(b, p);
	b->rejected[i / 64] |= UINT64_C(1) << (i % 64);
	if (b->heap)
		return C64_CACHE_REJECT;
	c64_digest plan;
	memcpy(plan.bytes, b->file.data + 16, 32);
	c64_storage_discard_bundle(s, &plan, b->inode);
	return C64_CACHE_REJECT;
}
