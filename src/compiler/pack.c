#define _GNU_SOURCE
#include "compiler/storage.h"
#include "base/endian.h"
#include "host/linux/host.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

bool c64_pack_id(const c64_block_key *k, c64_digest *out) {
    c64_block_key normalized = *k;
    normalized.image = (c64_digest){0};
    normalized.mapping_epoch = normalized.generation = 1;
    return c64_block_identity(&normalized, out) == C64_OK;
}
/* A capacity retry halves a trace and clears facts about its original exits.
   The pack name authenticates the entire request, including the unused suffix. */
bool c64_prefix_matches(const c64_block_key *request, const c64_block_key *built) {
    if (!built->count || built->count > request->count || request->count > C64_BLOCK_INSNS)
        return false;
    unsigned count = request->count, flags = request->flags;
    while (count > built->count) {
        count = (count + 1) / 2;
        flags &= C64_MODE_MASK;
    }
    return count == built->count && flags == built->flags && request->abi == built->abi &&
           request->pc.value == built->pc.value && request->exact == built->exact &&
           !memcmp(request->profile.bytes, built->profile.bytes, 32) &&
           !memcmp(request->source, built->source, count * sizeof(request->source[0]));
}
static bool rebind_artifact_impl(c64_frozen *r, c64_artifact *a, bool reseal) {
    if (!c64_prefix_matches(&r->key, &a->key))
        return false;
    if (a->key.generation != r->key.generation || a->key.mapping_epoch != r->key.mapping_epoch ||
        memcmp(a->key.image.bytes, r->key.image.bytes, 32)) {
        a->key.generation = r->key.generation;
        a->key.mapping_epoch = r->key.mapping_epoch;
        a->key.image = r->key.image;
        if (reseal && c64_artifact_seal(a) != C64_OK)
            return false;
    }
    r->key.count = a->key.count;
    r->key.flags = a->key.flags;
    return true;
}
bool c64_rebind_artifact(c64_frozen *r, c64_artifact *a) {
    return rebind_artifact_impl(r, a, true);
}
static bool pack_get_impl(c64_storage *s, c64_frozen *r, c64_artifact *a, bool reseal,
                          c64_digest *out_id, bool *have_id) {
    if (have_id)
        *have_id = false;
    c64_digest id;
    if (s->dir < 0 || !c64_pack_id(&r->key, &id))
        return false;
    if (out_id && have_id) {
        *out_id = id;
        *have_id = true;
    }
    uint8_t buf[80 + C64_ART_WIRE_MAX];
    size_t sz = c64_storage_read_pack(s, &id, buf, sizeof(buf));
    c64_digest tag;
    return sz >= 80 + 32 && !memcmp(buf, "C64PACK1", 8) &&
           c64_load_le32(buf + 8) == 2 && c64_load_le32(buf + 12) == sz - 80 &&
           !memcmp(buf + 16, id.bytes, 32) &&
           c64_storage_tag(s, "pack.tag", &id, buf + sz - 32, &tag) &&
           !memcmp(tag.bytes, buf + 48, 32) &&
           c64_artifact_decode((c64_byte_span){buf + 80, sz - 80}, a) == C64_OK &&
           rebind_artifact_impl(r, a, reseal);
}
bool c64_pack_get(c64_storage *s, c64_frozen *r, c64_artifact *a) {
    return pack_get_impl(s, r, a, true, nullptr, nullptr);
}
bool c64_pack_get_fast(c64_storage *s, c64_frozen *r, c64_artifact *a, c64_digest *out_id,
                       bool *have_id) {
    return pack_get_impl(s, r, a, false, out_id, have_id);
}
bool c64_pack_put_id(c64_storage *s, const c64_block_key *request, const c64_artifact *a,
                     const c64_digest *known_id) {
    uint8_t bytes[80 + C64_ART_WIRE_MAX] = "C64PACK1";
    c64_digest id;
    size_t n;
    if (s->dir < 0 || !c64_prefix_matches(request, &a->key))
        return false;
    if (known_id)
        id = *known_id;
    else if (!c64_pack_id(request, &id))
        return false;
    if (c64_artifact_encode(a, bytes + 80, C64_ART_WIRE_MAX, &n) != C64_OK)
        return false;
    c64_digest tag;
    if (!c64_storage_tag(s, "pack.tag", &id, a->digest.bytes, &tag))
        return false;
    memcpy(bytes + 48, tag.bytes, 32);
    c64_store_le32(bytes + 8, 2);
    c64_store_le32(bytes + 12, (uint32_t)n);
    memcpy(bytes + 16, id.bytes, 32);
    return c64_storage_write(s, &id, false, (c64_byte_span){bytes, n + 80});
}
bool c64_pack_put(c64_storage *s, const c64_block_key *request, const c64_artifact *a) {
    return c64_pack_put_id(s, request, a, nullptr);
}

/* Guest threads translate the same library code. One thread's locally compiled
   result is stored in a compact in-process record and reused by other threads
   without SHA-256 hashing or wire serialization. Entries are bump-allocated
   from mmap slabs so glibc's heap stays lean and forked children can release
   inherited slabs in O(1) without Copy-on-Write page faults. */
enum { MEMO_BUCKETS = 1u << 16, MEMO_SLAB_BYTES = 2u << 20 };
static size_t memo_budget_bytes(void) {
    uint64_t avail = c64_host_memory_available();
    if (avail < (UINT64_C(512) << 20))
        return (size_t)8 << 20;
    uint64_t target = avail / 64u;
    if (target < (UINT64_C(16) << 20))
        target = UINT64_C(16) << 20;
    uint64_t cap = c64_shm_active() ? (UINT64_C(32) << 20) : (UINT64_C(128) << 20);
    if (target > cap)
        target = cap;
    return (size_t)target;
}
typedef struct memo_slab {
    struct memo_slab *next;
    size_t used, capacity;
    alignas(8) uint8_t data[];
} memo_slab;
typedef struct memo_entry {
    struct memo_entry *next;
    uint64_t hash;
    uint64_t pc;
    c64_digest profile;
    uint32_t req_count, req_flags, abi;
    uint32_t built_count, built_flags;
    uint32_t word_count, reloc_count, deopt_count, link_count;
    uint32_t deferred_edges, cold_offset;
    bool exact, kills_entry_flags;
    uint8_t host[32];
    alignas(8) uint8_t payload[];
} memo_entry;
static memo_entry *memo[MEMO_BUCKETS];
static memo_slab *memo_slabs;
static size_t memo_bytes;
static size_t memo_entries;
static pthread_mutex_t memo_lock = PTHREAD_MUTEX_INITIALIZER;

static void *memo_alloc_locked(size_t total) {
    total = (total + 7u) & ~(size_t)7u;
    if (memo_bytes + total > memo_budget_bytes())
        return nullptr;
    memo_slab *s = memo_slabs;
    if (!s || s->capacity - s->used < total) {
        size_t cap = MEMO_SLAB_BYTES;
        if (sizeof(memo_slab) + total > cap)
            cap = (sizeof(memo_slab) + total + 4095u) & ~(size_t)4095u;
#if defined(__linux__)
        void *p = mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return nullptr;
        s = p;
#else
        s = malloc(cap);
        if (!s)
            return nullptr;
#endif
        s->next = memo_slabs;
        s->used = 0;
        s->capacity = cap - sizeof(memo_slab);
        memo_slabs = s;
    }
    void *out = s->data + s->used;
    s->used += total;
    memo_bytes += total;
    return out;
}

void c64_memo_prefork(void) {
    pthread_mutex_lock(&memo_lock);
    c64_shm_prefork();
}

void c64_memo_postfork_parent(void) {
    c64_shm_postfork_parent();
    pthread_mutex_unlock(&memo_lock);
}

void c64_memo_fork_child(void) {
    /* Called in single-threaded child right after fork(): retain small parent
       memo slabs via Linux CoW (sealing the head slab to avoid CoW faults on
       parent pages) so fork/exec children skip recompiling ld.so and libc.
       Drop large (>8 MiB) memos so heavy desktop zygotes stay isolated. */
    c64_shm_fork_child();
    pthread_mutex_unlock(&memo_lock);
    memo_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    if (memo_bytes <= (size_t)8 << 20) {
        if (memo_slabs)
            memo_slabs->used = memo_slabs->capacity;
        return;
    }
    memo_slab *s = memo_slabs;
    memo_slabs = nullptr;
    memo_bytes = 0;
    __atomic_store_n(&memo_entries, 0, __ATOMIC_RELAXED);
    while (s) {
        memo_slab *next = s->next;
        size_t cap = s->capacity + sizeof(memo_slab);
#if defined(__linux__)
        munmap(s, cap);
#else
        (void)cap;
        free(s);
#endif
        s = next;
    }
    memset(memo, 0, sizeof(memo));
}

uint64_t c64_memo_hash(const c64_block_key *k) {
    uint64_t h = UINT64_C(14695981039346656037);
    const uint64_t meta[4] = {
        k->pc.value,
        ((uint64_t)k->count << 32) | k->flags,
        ((uint64_t)k->abi << 1) | (uint64_t)k->exact,
        c64_load_le64(k->profile.bytes) ^ c64_load_le64(k->profile.bytes + 8),
    };
    for (unsigned i = 0; i < 4; ++i) {
        h ^= meta[i];
        h *= UINT64_C(1099511628211);
    }
    for (uint32_t i = 0; i < k->count; ++i) {
        h ^= k->source[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool memo_match(const memo_entry *m, uint64_t hash, const c64_block_key *k) {
    if (m->hash != hash || m->pc != k->pc.value || m->req_count != k->count ||
        m->req_flags != k->flags || m->abi != k->abi || m->exact != k->exact ||
        memcmp(m->profile.bytes, k->profile.bytes, 32))
        return false;
    return !memcmp(m->payload, k->source, k->count * sizeof(k->source[0]));
}

static size_t align8(size_t n) {
    return (n + 7u) & ~(size_t)7u;
}

bool c64_memo_exists(const c64_block_key *key) {
    if (!__atomic_load_n(&memo_entries, __ATOMIC_ACQUIRE) ||
        !key->count || key->count > C64_BLOCK_INSNS)
        return false;
    uint64_t h = c64_memo_hash(key);
    const memo_entry *m = __atomic_load_n(&memo[h % MEMO_BUCKETS], __ATOMIC_ACQUIRE);
    while (m && !memo_match(m, h, key))
        m = m->next;
    return m != nullptr;
}

bool c64_memo_get(c64_frozen *r, c64_artifact *a) {
    const c64_block_key *k = &r->key;
    if (!__atomic_load_n(&memo_entries, __ATOMIC_ACQUIRE) ||
        !k->count || k->count > C64_BLOCK_INSNS)
        return false;
    uint64_t h = c64_memo_hash(k);
    const memo_entry *m = __atomic_load_n(&memo[h % MEMO_BUCKETS], __ATOMIC_ACQUIRE);
    while (m && !memo_match(m, h, k))
        m = m->next;
    if (!m)
        return false;
    a->key = *k;
    a->key.count = m->built_count;
    a->key.flags = m->built_flags;
    a->word_count = m->word_count;
    a->reloc_count = m->reloc_count;
    a->deopt_count = m->deopt_count;
    a->link_count = m->link_count;
    a->deferred_edges = m->deferred_edges;
    a->cold_offset = m->cold_offset;
    a->kills_entry_flags = m->kills_entry_flags;
    memcpy(a->host, m->host, sizeof(a->host));
    const uint8_t *p = m->payload + align8(m->req_count * sizeof(uint32_t));
    if (m->word_count)
        memcpy(a->words, p, m->word_count * sizeof(a->words[0]));
    p += align8(m->word_count * sizeof(a->words[0]));
    if (m->reloc_count)
        memcpy(a->relocs, p, m->reloc_count * sizeof(a->relocs[0]));
    p += align8(m->reloc_count * sizeof(a->relocs[0]));
    if (m->deopt_count)
        memcpy(a->deopts, p, m->deopt_count * sizeof(a->deopts[0]));
    p += align8(m->deopt_count * sizeof(a->deopts[0]));
    if (m->link_count)
        memcpy(a->links, p, m->link_count * sizeof(a->links[0]));
    r->key.count = m->built_count;
    r->key.flags = m->built_flags;
    return true;
}

void c64_memo_put(const c64_block_key *request, c64_artifact *a) {
    if (!c64_prefix_matches(request, &a->key))
        return;
    uint64_t h = c64_memo_hash(request);
    unsigned b = (unsigned)(h % MEMO_BUCKETS);
    const memo_entry *dup = __atomic_load_n(&memo[b], __ATOMIC_ACQUIRE);
    while (dup && !memo_match(dup, h, request))
        dup = dup->next;
    if (dup)
        return;
    size_t s_src = align8(request->count * sizeof(uint32_t));
    size_t s_words = align8(a->word_count * sizeof(a->words[0]));
    size_t s_relocs = align8(a->reloc_count * sizeof(a->relocs[0]));
    size_t s_deopts = align8(a->deopt_count * sizeof(a->deopts[0]));
    size_t s_links = align8(a->link_count * sizeof(a->links[0]));
    size_t total = sizeof(memo_entry) + s_src + s_words + s_relocs + s_deopts + s_links;
    pthread_mutex_lock(&memo_lock);
    dup = memo[b];
    while (dup && !memo_match(dup, h, request))
        dup = dup->next;
    memo_entry *m = !dup ? memo_alloc_locked(total) : nullptr;
    if (m) {
        m->hash = h;
        m->pc = request->pc.value;
        m->profile = request->profile;
        m->req_count = request->count;
        m->req_flags = request->flags;
        m->abi = request->abi;
        m->built_count = a->key.count;
        m->built_flags = a->key.flags;
        m->word_count = a->word_count;
        m->reloc_count = a->reloc_count;
        m->deopt_count = a->deopt_count;
        m->link_count = a->link_count;
        m->deferred_edges = a->deferred_edges;
        m->cold_offset = a->cold_offset;
        m->exact = request->exact;
        m->kills_entry_flags = a->kills_entry_flags;
        memcpy(m->host, a->host, sizeof(m->host));
        uint8_t *p = m->payload;
        memcpy(p, request->source, request->count * sizeof(uint32_t));
        p += s_src;
        if (a->word_count)
            memcpy(p, a->words, a->word_count * sizeof(a->words[0]));
        p += s_words;
        if (a->reloc_count)
            memcpy(p, a->relocs, a->reloc_count * sizeof(a->relocs[0]));
        p += s_relocs;
        if (a->deopt_count)
            memcpy(p, a->deopts, a->deopt_count * sizeof(a->deopts[0]));
        p += s_deopts;
        if (a->link_count)
            memcpy(p, a->links, a->link_count * sizeof(a->links[0]));
        m->next = memo[b];
        __atomic_store_n(&memo[b], m, __ATOMIC_RELEASE);
        __atomic_fetch_add(&memo_entries, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&memo_lock);
}
