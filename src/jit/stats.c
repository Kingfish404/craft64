#include "compiler/storage.h"
#include "jit/frontend.h"

void c64_jit_add_counters(c64_jit_totals *sum, const c64_jit_totals *delta) {
#define ADD(name) sum->jit.name += delta->jit.name;
	C64_JIT_COUNTERS(ADD)
#undef ADD
	for (unsigned i = 0; i < C64_CACHE_SOURCES; ++i) {
		sum->cache.source[i].lookups += delta->cache.source[i].lookups;
		sum->cache.source[i].rejects += delta->cache.source[i].rejects;
		sum->cache.source[i].installs += delta->cache.source[i].installs;
	}
}

void c64_jit_drain_counters(c64_jit_totals *sum, c64_jit *j) {
	c64_jit_totals delta = {j->stats, j->cache_stats};
	c64_jit_add_counters(sum, &delta);
	j->stats = (c64_jit_stats){0};
	j->cache_stats = (c64_cache_stats){0};
}

c64_jit_totals c64_engine_totals(const c64_engine *e) {
	c64_jit_totals totals = {.jit = c64_engine_jit_stats(e)};
	if (e && e->jit)
		totals.cache = e->jit->cache_stats;
	return totals;
}

c64_jit_stats c64_engine_jit_stats(const c64_engine *e) {
	if (!e || !e->jit)
		return (c64_jit_stats){0};
	const c64_jit *j = e->jit;
	c64_jit_stats s = j->stats;
	s.resident_blocks = j->host_count;
	for (size_t bi = 0; bi < j->bucket_count; ++bi)
		for (size_t i = 0; i < j->buckets[bi].count; ++i)
			s.resident_code_bytes +=
				j->buckets[bi].blocks[i]->rx.size + j->buckets[bi].blocks[i]->rx.cold_size;
	s.aot_index_entries = j->backend->bundle.count;
	s.artifact_cache_bytes = j->backend->disk.used;
	return s;
}
