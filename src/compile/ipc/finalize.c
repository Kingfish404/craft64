#include "compile/ipc/wire.h"
#include "core/base/endian.h"
#include <stddef.h>
#include <string.h>

#define FIELD(name) offsetof(c64_jit_totals, jit.name),
#define CACHE(source_id) \
	offsetof(c64_jit_totals, cache.source[source_id].lookups), \
	offsetof(c64_jit_totals, cache.source[source_id].rejects), \
	offsetof(c64_jit_totals, cache.source[source_id].installs)
static const size_t offsets[] = {
	C64_JIT_COUNTERS(FIELD)
	C64_JIT_SNAPSHOTS(FIELD)
	CACHE(C64_SHM), CACHE(C64_MEMO), CACHE(C64_BUNDLE), CACHE(C64_PACK)
};
enum { VERSION = 3, FIELDS = sizeof(offsets) / sizeof(offsets[0]), WIRE_SIZE = 16 + FIELDS * 8 };
static_assert(sizeof(c64_jit_totals) == FIELDS * 8);

size_t c64_stats_encode(const c64_jit_totals *s, uint8_t *data) {
	memcpy(data, "C64LFIN", 8);
	c64_store_le32(data + 8, VERSION);
	c64_store_le32(data + 12, FIELDS);
	for (size_t i = 0; i < FIELDS; ++i)
		c64_store_le64(data + 16 + 8 * i, *(const uint64_t *)((const char *)s + offsets[i]));
	return WIRE_SIZE;
}

bool c64_stats_decode(c64_byte_span bytes, c64_jit_totals *s) {
	if (bytes.size != WIRE_SIZE || memcmp(bytes.data, "C64LFIN", 8) ||
		c64_load_le32(bytes.data + 8) != VERSION || c64_load_le32(bytes.data + 12) != FIELDS)
		return false;
	for (size_t i = 0; i < FIELDS; ++i)
		*(uint64_t *)((char *)s + offsets[i]) = c64_load_le64(bytes.data + 16 + 8 * i);
	return true;
}
