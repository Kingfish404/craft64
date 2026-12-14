#ifndef C64_CORE_ABI_STATS_TYPES_H
#define C64_CORE_ABI_STATS_TYPES_H

#include "craft64/engine.h"

/* Wire order. Count actual translation reads, excluding speculative existence probes. */
typedef enum { C64_SHM, C64_MEMO, C64_BUNDLE, C64_PACK, C64_CACHE_SOURCES } c64_cache_source;
typedef struct {
	uint64_t lookups, rejects, installs;
} c64_cache_counts;
typedef struct {
	c64_cache_counts source[C64_CACHE_SOURCES];
} c64_cache_stats;
typedef struct {
	c64_jit_stats jit;
	c64_cache_stats cache;
} c64_jit_totals;

/* Preserve wire order. Only cumulative fields are added across worker lifetimes.
	Resident code and storage sizes are snapshots of the reporting engine. */
#define C64_JIT_COUNTERS(F) \
	F(compiled_blocks) F(pretranslated_blocks) F(cache_hits) F(cache_misses) F(negative_hits) \
	F(unsupported_blocks) F(invalidations) F(executed_blocks) F(native_instructions) F(fallbacks) \
	F(fallback_instructions) F(tlb_hits) F(tlb_misses) F(code_bytes) F(fault_points) F(loads) \
	F(stores) F(branches) F(jumps) F(native_faults) F(syscall_exits) F(instruction_helper_calls) \
	F(guest_code_instructions) F(frame_spills) F(frame_reloads) F(body_host_instructions) \
	F(measured_host_instructions) F(trampoline_calls) F(direct_loads) F(direct_stores) \
	F(direct_faults) F(direct_slow) F(chain_hits) F(chain_misses) F(ras_hits) F(ras_mismatches) \
	F(ras_overflows) F(ras_underflows) F(compile_requests) F(pack_hits) F(pack_writes) \
	F(aot_requests) F(aot_index_hits) F(aot_installs) F(vector_instructions) F(vector_configs) \
	F(aot_prepare_ns)
#define C64_JIT_SNAPSHOTS(F) \
	F(resident_blocks) F(resident_code_bytes) F(aot_index_entries) F(artifact_cache_bytes)

static inline void c64_jit_add_counters(c64_jit_totals *sum, const c64_jit_totals *delta) {
#define C64_ADD_CTR(name) sum->jit.name += delta->jit.name;
	C64_JIT_COUNTERS(C64_ADD_CTR)
#undef C64_ADD_CTR
	for (unsigned i = 0; i < C64_CACHE_SOURCES; ++i) {
		sum->cache.source[i].lookups += delta->cache.source[i].lookups;
		sum->cache.source[i].rejects += delta->cache.source[i].rejects;
		sum->cache.source[i].installs += delta->cache.source[i].installs;
	}
}

#endif
