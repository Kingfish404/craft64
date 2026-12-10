#include "compiler/storage.h"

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
