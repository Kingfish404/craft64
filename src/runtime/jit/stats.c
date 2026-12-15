#include "compile/pool/compiler.h"
#include "runtime/jit/jit.h"
#include "compile/target/rv64/target.h"

void c64_jit_metrics(c64_jit_stats *s, const c64_artifact *a) {
	++s->compiled_blocks;
	s->guest_code_instructions += a->key.count;
	s->code_bytes += 4 * a->word_count;
	for (uint32_t i = 0; i < a->deopt_count; ++i)
		if (a->deopts[i].reason == C64_DEOPT_MEMORY)
			++s->fault_points;
	for (uint32_t i = 0; i < a->word_count; ++i) {
		switch (a->words[i] & 127) {
		case RV_VECTOR:
			if (((a->words[i] >> 12) & 7) == 7) ++s->vector_configs;
			else ++s->vector_instructions;
			break;
		case RV_FLOAD:
		case RV_LOAD:
			++s->loads;
			break;
		case RV_FSTORE:
		case RV_STORE:
			++s->stores;
			break;
		case RV_BRANCH:
			++s->branches;
			break;
		case RV_JAL:
		case RV_JALR:
			++s->jumps;
			break;
		default:
			break;
		}
	}
}

void c64_jit_drain_counters(c64_jit_totals *sum, c64_jit *j) {
	c64_jit_totals delta = {j->stats, j->cache_stats};
	c64_jit_add_counters(sum, &delta);
	j->stats = (c64_jit_stats){0};
	j->cache_stats = (c64_cache_stats){0};
}

c64_jit_stats c64_jit_collect_stats(const c64_jit *j) {
	if (!j)
		return (c64_jit_stats){0};
	c64_jit_stats s = j->stats;
	s.resident_blocks = j->host_count;
	for (size_t bi = 0; bi < j->bucket_count; ++bi)
		for (size_t i = 0; i < j->buckets[bi].count; ++i) {
			const c64_jit_block *b = c64_jit_bucket_block(j, j->buckets[bi].block_slots[i]);
			s.resident_code_bytes += b->rx.size + b->rx.cold_size;
		}
	s.aot_index_entries = j->backend->bundle.count;
	s.artifact_cache_bytes = j->backend->disk.used;
	return s;
}
