#include "ipc/wire.h"
#include "base/endian.h"
#include <stddef.h>
#include <string.h>

/* This order is the version-two finalization ABI. */
#define FIELD(name) offsetof(c64_jit_stats, name)
static const size_t offsets[] = {
    FIELD(compiled_blocks), FIELD(pretranslated_blocks), FIELD(cache_hits), FIELD(cache_misses),
    FIELD(negative_hits), FIELD(unsupported_blocks), FIELD(invalidations), FIELD(executed_blocks),
    FIELD(native_instructions), FIELD(fallbacks), FIELD(fallback_instructions), FIELD(tlb_hits),
    FIELD(tlb_misses), FIELD(code_bytes), FIELD(fault_points), FIELD(loads), FIELD(stores),
    FIELD(branches), FIELD(jumps), FIELD(native_faults), FIELD(syscall_exits),
    FIELD(instruction_helper_calls), FIELD(guest_code_instructions), FIELD(frame_spills),
    FIELD(frame_reloads), FIELD(body_host_instructions), FIELD(measured_host_instructions),
    FIELD(trampoline_calls), FIELD(direct_loads), FIELD(direct_stores), FIELD(direct_faults),
    FIELD(direct_slow), FIELD(chain_hits), FIELD(chain_misses), FIELD(ras_hits), FIELD(ras_mismatches),
    FIELD(ras_overflows), FIELD(ras_underflows), FIELD(compile_requests), FIELD(pack_hits),
    FIELD(pack_writes), FIELD(aot_requests), FIELD(aot_index_hits), FIELD(aot_installs),
    FIELD(vector_instructions), FIELD(vector_configs), FIELD(aot_prepare_ns), FIELD(resident_blocks),
    FIELD(resident_code_bytes), FIELD(aot_index_entries), FIELD(artifact_cache_bytes)
};
enum { FIELDS = sizeof(offsets) / sizeof(offsets[0]), WIRE_SIZE = 16 + FIELDS * 8 };
static_assert(sizeof(c64_jit_stats) == FIELDS * 8);

size_t c64_stats_encode(const c64_jit_stats *s, uint8_t *data) {
    memcpy(data, "C64LFIN", 8);
    c64_store_le32(data + 8, 2);
    c64_store_le32(data + 12, FIELDS);
    for (size_t i = 0; i < FIELDS; ++i)
        c64_store_le64(data + 16 + 8 * i, *(const uint64_t *)((const char *)s + offsets[i]));
    return WIRE_SIZE;
}

bool c64_stats_decode(c64_byte_span bytes, c64_jit_stats *s) {
    if (bytes.size != WIRE_SIZE || memcmp(bytes.data, "C64LFIN", 8) ||
        c64_load_le32(bytes.data + 8) != 2 || c64_load_le32(bytes.data + 12) != FIELDS)
        return false;
    for (size_t i = 0; i < FIELDS; ++i)
        *(uint64_t *)((char *)s + offsets[i]) = c64_load_le64(bytes.data + 16 + 8 * i);
    return true;
}
