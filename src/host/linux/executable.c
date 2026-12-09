#define _GNU_SOURCE
#include "jit/frontend.h"
#include "host/linux/host.h"
#include "base/endian.h"
#include <string.h>
#include <stdlib.h>

#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64 &&                                    \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define C64_NATIVE 1
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/cachectl.h>
#include <unistd.h>
#else
#define C64_NATIVE 0
#endif

c64_chain_entry *c64_chain_table_create(void) {
#if C64_NATIVE
    void *p = mmap(nullptr, RV_CHAIN_SIZE * sizeof(c64_chain_entry), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#else
    return nullptr;
#endif
}
void c64_chain_table_reset(c64_chain_entry *table) {
    if (!table)
        return;
#if C64_NATIVE
    if (madvise(table, RV_CHAIN_SIZE * sizeof(*table), MADV_DONTNEED) != 0)
        memset(table, 0, RV_CHAIN_SIZE * sizeof(*table));
#else
    memset(table, 0, RV_CHAIN_SIZE * sizeof(*table));
#endif
}
void c64_chain_table_destroy(c64_chain_entry *table) {
#if C64_NATIVE
    if (table)
        munmap(table, RV_CHAIN_SIZE * sizeof(*table));
#else
    (void)table;
#endif
}
c64_jit_block *c64_jit_blocks_alloc(size_t count) {
    if (!count)
        return nullptr;
#if C64_NATIVE
    void *p = mmap(nullptr, count * sizeof(c64_jit_block), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#else
    return calloc(count, sizeof(c64_jit_block));
#endif
}
void c64_jit_blocks_reset(c64_jit_block *blocks, size_t count) {
    if (!blocks || !count)
        return;
#if C64_NATIVE
    size_t bytes = count * sizeof(*blocks);
    if (madvise(blocks, bytes, MADV_DONTNEED) != 0)
        memset(blocks, 0, bytes);
#else
    memset(blocks, 0, count * sizeof(*blocks));
#endif
}
void c64_jit_blocks_free(c64_jit_block *blocks, size_t count) {
    if (!blocks)
        return;
#if C64_NATIVE
    munmap(blocks, count * sizeof(*blocks));
#else
    (void)count;
    free(blocks);
#endif
}
bool c64_native_available(void) {
    return C64_NATIVE != 0;
}

#if C64_NATIVE
/* Per-JIT dual-mapped memfd RX arena packs many batches contiguously with
   strict W^X separation: [0..64 KiB) is private RW link storage,
   [64 KiB..320 KiB) is RX code, and a separate RW alias writes code without
   per-batch mmap, mprotect, or munmap syscalls. Each batch still owns a
   logical c64_rx_slab so c64_chain_discard_slab retires only its blocks. */
enum {
    FAULT_BATCH_MIN = 24,
    ARENA_LINK_BYTES = 256u << 10,
    ARENA_CODE_BYTES = 1024u << 10,
    THREAD_ARENA_LINK_BYTES = 64u << 10,
    THREAD_ARENA_CODE_BYTES = 256u << 10,
    ARENA_ACTIVE = 0,
    ARENA_SEALED = 1,
    ARENA_PROBATION = 2
};
typedef struct fault_chunk {
    struct fault_chunk *next;
    unsigned used, capacity;
    c64_fault_state points[];
} fault_chunk;

struct c64_rx_arena {
    c64_jit *owner;
    struct c64_rx_arena *prev, *next;
    uint8_t *base;
    uint8_t *rx;
    uint8_t *rw;
    size_t link_bytes, code_bytes;
    size_t used, live_bytes;
    unsigned cells, max_cells, references;
    uint32_t last_seen_epoch;
    uint8_t state;
};

struct c64_rx_slab {
    c64_rx_arena *arena;
    fault_chunk *faults;
    uintptr_t code_start;
    size_t start_off;
    size_t length, header, used;
    unsigned references, cells, max_cells;
    bool profiled, batched;
    struct c64_rx_slab *profile_next;
    alignas(16) c64_bound_link links[];
};

static void release_arena(c64_rx_arena *a) {
    if (!a || --a->references)
        return;
    c64_jit *j = a->owner;
    if (j) {
        if (j->gc_hand == a)
            j->gc_hand = a->next;
        if (a->prev)
            a->prev->next = a->next;
        else
            j->arena_head = a->next;
        if (a->next)
            a->next->prev = a->prev;
        else
            j->arena_tail = a->prev;
        --j->arena_count;
    }
    if (a->rw)
        munmap(a->rw, a->code_bytes);
    munmap(a->base, a->link_bytes + a->code_bytes);
    free(a);
}

static bool arena_pinned(const c64_jit *j, const c64_rx_arena *a) {
    return a == j->arena || (j->building && a == j->building->arena);
}

/* Zero-overhead Epoch + Probation-CLOCK Arena GC:
   1. Reclaim ARENA_PROBATION arenas untouched for >= 2 epochs (proven cold).
   2. Reclaim sealed/probation arenas fragmented below 25% of their actual used
      bytes (cur->live_bytes * 4 < cur->used) once above soft_min.
   3. When above soft_cap, advance a CLOCK hand to place old sealed arenas on
      probation (unlinking table/edges without discarding RX so hot direct loops
      promote back to SEALED in O(1) without recompilation).
   4. At arena_limit, evict the oldest probation arena or lowest occupancy/age
      sealed arena so active core runtime arenas stay resident. */
static void evict_arenas(c64_jit *j) {
    if (!j || !j->arena_limit)
        return;
    uint32_t epoch = ++j->gc_epoch;
    bool is_worker = j->set_count < C64_CACHE_SETS;
    unsigned soft_min = is_worker ? 4u : 16u;
    unsigned soft_cap = is_worker ? 16u : 512u;

    /* Pass 1: reclaim proven-cold probation arenas. */
    for (c64_rx_arena *cur = j->arena_head; cur && j->arena_count > soft_min;) {
        c64_rx_arena *next = cur->next;
        if (!arena_pinned(j, cur) && cur->state == ARENA_PROBATION &&
            (uint32_t)(epoch - cur->last_seen_epoch) >= 2u)
            c64_chain_discard_range(j, (uintptr_t)cur->rx, (uintptr_t)(cur->rx + cur->code_bytes));
        cur = next;
    }

    /* Pass 2: reclaim genuinely fragmented arenas (<25% of actual used bytes). */
    for (c64_rx_arena *cur = j->arena_head; cur && j->arena_count > soft_min;) {
        c64_rx_arena *next = cur->next;
        if (!arena_pinned(j, cur) && cur->used > 0 && cur->live_bytes * 4u < cur->used)
            c64_chain_discard_range(j, (uintptr_t)cur->rx, (uintptr_t)(cur->rx + cur->code_bytes));
        cur = next;
    }

    /* Pass 3: Probation-CLOCK hand when above soft_cap. */
    if (j->arena_count >= soft_cap) {
        unsigned checked = 0, demoted = 0;
        while (checked < 8u && demoted < 2u && j->arena_head) {
            if (!j->gc_hand)
                j->gc_hand = j->arena_head;
            c64_rx_arena *cur = j->gc_hand;
            j->gc_hand = cur->next;
            ++checked;
            if (!arena_pinned(j, cur) && cur->state == ARENA_SEALED &&
                (uint32_t)(epoch - cur->last_seen_epoch) >= 2u) {
                cur->state = ARENA_PROBATION;
                cur->last_seen_epoch = epoch;
                c64_chain_probation_range(j, (uintptr_t)cur->rx,
                                          (uintptr_t)(cur->rx + cur->code_bytes));
                ++demoted;
            }
        }
    }

    /* Pass 4: hard-cap fallback preferring probation, then oldest/sparsest. */
    while (j->arena_count >= j->arena_limit) {
        c64_rx_arena *victim = nullptr;
        uint64_t best_score = UINT64_MAX;
        for (c64_rx_arena *cur = j->arena_head; cur; cur = cur->next) {
            if (arena_pinned(j, cur))
                continue;
            uint32_t age = epoch - cur->last_seen_epoch;
            uint64_t score = (uint64_t)cur->live_bytes / (uint64_t)(1u + age);
            if (cur->state == ARENA_PROBATION)
                score >>= 2;
            if (!victim || score < best_score) {
                victim = cur;
                best_score = score;
            }
        }
        if (!victim)
            break;
        unsigned before = j->arena_count;
        c64_chain_discard_range(j, (uintptr_t)victim->rx,
                                (uintptr_t)(victim->rx + victim->code_bytes));
        if (j->arena_count >= before)
            break;
    }
}

static c64_rx_arena *new_arena(c64_jit *j) {
    evict_arenas(j);
    bool is_worker = j && j->set_count < C64_CACHE_SETS;
    size_t link_bytes = is_worker ? THREAD_ARENA_LINK_BYTES : ARENA_LINK_BYTES;
    size_t code_bytes = is_worker ? THREAD_ARENA_CODE_BYTES : ARENA_CODE_BYTES;
    size_t total_bytes = link_bytes + code_bytes;
    int fd = memfd_create("craft64-rx", MFD_CLOEXEC);
    if (fd < 0)
        return nullptr;
    if (ftruncate(fd, (off_t)code_bytes) != 0) {
        close(fd);
        return nullptr;
    }
    uint8_t *base = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        close(fd);
        return nullptr;
    }
    if (mmap(base + link_bytes, code_bytes, PROT_READ | PROT_EXEC,
             MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        munmap(base, total_bytes);
        close(fd);
        return nullptr;
    }
    uint8_t *rw = mmap(nullptr, code_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (rw == MAP_FAILED) {
        munmap(base, total_bytes);
        return nullptr;
    }
    c64_rx_arena *a = calloc(1, sizeof(*a));
    if (!a) {
        munmap(rw, code_bytes);
        munmap(base, total_bytes);
        return nullptr;
    }
    a->owner = j;
    a->base = base;
    a->rx = base + link_bytes;
    a->rw = rw;
    a->link_bytes = link_bytes;
    a->code_bytes = code_bytes;
    a->max_cells = (unsigned)(link_bytes / sizeof(c64_bound_link));
    a->references = 1;
    a->last_seen_epoch = j ? j->gc_epoch : 0;
    a->state = ARENA_ACTIVE;
    if (j) {
        a->prev = j->arena_tail;
        if (j->arena_tail)
            j->arena_tail->next = a;
        else
            j->arena_head = a;
        j->arena_tail = a;
        ++j->arena_count;
    }
    return a;
}

static c64_rx_slab *new_arena_slab(c64_jit *j, size_t need_code, unsigned need_links) {
    c64_rx_arena *a = j->arena;
    if (a && (a->code_bytes - a->used < need_code || a->max_cells - a->cells < need_links)) {
        a->state = ARENA_SEALED;
        a->last_seen_epoch = j->gc_epoch;
        release_arena(a);
        j->arena = a = nullptr;
    }
    if (!a) {
        a = new_arena(j);
        if (!a)
            return nullptr;
        j->arena = a;
    }
    c64_rx_slab *s = calloc(1, sizeof(*s));
    if (!s)
        return nullptr;
    s->arena = a;
    ++a->references;
    s->start_off = a->used;
    s->code_start = (uintptr_t)(a->rx + a->used);
    s->references = 1;
    return s;
}

static c64_rx_slab *new_slab(bool batch, unsigned batch_cap, size_t bytes) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return nullptr;
    size_t mask = (size_t)page - 1;
    unsigned cap = batch ? (batch_cap && batch_cap <= C64_JIT_BATCH ? batch_cap : C64_JIT_BATCH) : 1u;
    unsigned max_cells = cap * C64_LINKS;
    size_t header = (sizeof(c64_rx_slab) + (size_t)max_cells * sizeof(c64_bound_link) + mask) & ~mask;
    size_t space = batch ? (size_t)cap * C64_CODE_WORDS * sizeof(uint32_t) : bytes;
    if (space < bytes)
        space = bytes;
    size_t length = header + ((space + mask) & ~mask);
    c64_rx_slab *s = mmap(nullptr, length, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED)
        return nullptr;
    s->code_start = (uintptr_t)s + header;
    s->length = length;
    s->header = header;
    s->max_cells = max_cells;
    s->references = 1;
    return s;
}

static void release_slab(c64_rx_slab *s) {
    if (--s->references)
        return;
    while (s->faults) {
        fault_chunk *chunk = s->faults;
        s->faults = chunk->next;
        free(chunk);
    }
    if (s->arena) {
        if (s->arena->live_bytes >= s->used)
            s->arena->live_bytes -= s->used;
        else
            s->arena->live_bytes = 0;
        release_arena(s->arena);
        free(s);
    } else
        munmap(s, s->length);
}

static uint32_t *rw_word(const c64_rx_slab *s, uint32_t *rx_p) {
    if (!s->arena)
        return rx_p;
    return (uint32_t *)(void *)(s->arena->rw + ((uintptr_t)rx_p - (uintptr_t)s->arena->rx));
}

static c64_status seal(c64_rx_slab *s) {
    if (!s->used)
        return C64_OK;
    if (s->arena) {
        if (s->arena->owner) {
            s->arena->owner->icache_dirty = true;
            return C64_OK;
        }
        uint8_t *code = s->arena->rx + s->start_off;
        return __riscv_flush_icache(code, code + s->used, 0) ? C64_ERR_INTERNAL : C64_OK;
    }
    uint8_t *code = (uint8_t *)s + s->header;
    if (mprotect(code, s->used, PROT_READ | PROT_EXEC) ||
        __riscv_flush_icache(code, code + s->used, 0))
        return C64_ERR_INTERNAL;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t end = s->header + ((s->used + page - 1) & ~(page - 1));
    if (end < s->length && !munmap((uint8_t *)s + end, s->length - end))
        s->length = end;
    return C64_OK;
}

static void bind_jump(const c64_rx_slab *s, c64_bound_link *l, void *entry) {
    if (!entry)
        return;
    intptr_t delta = (intptr_t)((uintptr_t)entry - (uintptr_t)l->jump);
    if (delta < -1048576 || delta > 1048574)
        return;
    uint32_t *w = rw_word(s, l->jump);
    unsigned rd = l->admit_delta == 0 ? 0 : *w >> 7 & 31;
    *w = rv_j(rd, (int)delta);
    l->fixed_entry = entry;
}

/* A conditional exit can branch straight to a sealed same-slab successor
   when its original destination is just the other edge's unconditional JAL. */
static void bind_conditional(const c64_rx_slab *s, const c64_executable *rx) {
    if (rx->link_count != 2)
        return;
    const c64_bound_link *first = &rx->links[0], *second = &rx->links[1];
    if (first->admit_delta != 0 || second->admit_delta != 0 ||
        !second->fixed_entry || (void *)first->jump == rx->base)
        return;
    uint32_t *site = first->jump - 1;
    uint32_t *wsite = rw_word(s, site);
    uint32_t word = *wsite;
    if ((word & 127) != RV_BRANCH)
        return;
    intptr_t old = (intptr_t)((uintptr_t)second->jump - (uintptr_t)site);
    intptr_t next = (intptr_t)((uintptr_t)second->fixed_entry - (uintptr_t)site);
    if (old < -4096 || old > 4094 || next < -4096 || next > 4094)
        return;
    unsigned f = word >> 12 & 7, a = word >> 15 & 31, b = word >> 20 & 31;
    if (word == rv_b(f, a, b, (int)old))
        *wsite = rv_b(f, a, b, (int)next);
}
/* Keep a short backward conditional branch and its loop body on one code
   page. Only a loop that would straddle a page costs any padding. */
static size_t loop_padding(const c64_artifact *a, uintptr_t base) {
    for (unsigned i = 0; i < a->reloc_count; ++i) {
        const c64_reloc *r = &a->relocs[i];
        if (r->kind != C64_RELOC_BRANCH || r->target >= r->offset ||
            r->offset - r->target >= C64_PAGE_SIZE)
            continue;
        uintptr_t head = base + r->target, tail = base + r->offset;
        if (head / C64_PAGE_SIZE != tail / C64_PAGE_SIZE)
            return (0 - head) & (C64_PAGE_SIZE - 1);
    }
    return 0;
}
#endif

c64_fault_state *c64_slab_fault_states(c64_rx_slab *slab, unsigned count) {
#if C64_NATIVE
    if (!count || count > C64_FAULTS)
        return nullptr;
    fault_chunk *chunk = slab->faults;
    if (!chunk || chunk->capacity - chunk->used < count) {
        unsigned cap = slab->batched && count < FAULT_BATCH_MIN ? FAULT_BATCH_MIN : count;
        chunk = malloc(sizeof(*chunk) + (size_t)cap * sizeof(chunk->points[0]));
        if (!chunk)
            return nullptr;
        chunk->used = 0;
        chunk->capacity = cap;
        chunk->next = slab->faults;
        slab->faults = chunk;
    }
    c64_fault_state *points = chunk->points + chunk->used;
    chunk->used += count;
    return points;
#else
    (void)slab;
    (void)count;
    return nullptr;
#endif
}

uintptr_t c64_slab_base(const c64_rx_slab *slab) {
#if C64_NATIVE
    return slab ? slab->code_start : 0;
#else
    (void)slab;
    return 0;
#endif
}

bool c64_slab_arena_range(const c64_rx_slab *slab, uintptr_t *start, uintptr_t *limit) {
#if C64_NATIVE
    if (!slab || !slab->arena)
        return false;
    *start = (uintptr_t)slab->arena->rx;
    *limit = (uintptr_t)(slab->arena->rx + slab->arena->code_bytes);
    return true;
#else
    (void)slab;
    (void)start;
    (void)limit;
    return false;
#endif
}

void c64_slab_touch(c64_jit *j, const c64_rx_slab *slab) {
#if C64_NATIVE
    if (!j || !slab || !slab->arena)
        return;
    c64_rx_arena *a = slab->arena;
    a->last_seen_epoch = j->gc_epoch;
    if (a->state == ARENA_PROBATION)
        a->state = ARENA_SEALED;
#else
    (void)j;
    (void)slab;
#endif
}

void c64_jit_detach_arena(c64_jit *j) {
#if C64_NATIVE
    if (j) {
        j->gc_hand = nullptr;
        if (j->arena) {
            release_arena(j->arena);
            j->arena = nullptr;
        }
    }
#else
    (void)j;
#endif
}

void c64_link_patch(c64_jit *j, c64_bound_link *l, void *target) {
#if C64_NATIVE
    if (!l || !l->rw_jump)
        return;
    if (target) {
        intptr_t delta = (intptr_t)target - (intptr_t)l->jump;
        if (delta >= -1048576 && delta <= 1048574 && !(delta & 1)) {
            uint32_t w = rv_j(0, (int)delta);
            if (w) {
                __atomic_store_n(l->rw_jump, w, __ATOMIC_RELEASE);
                if (j)
                    j->icache_dirty = true;
                else
                    __riscv_flush_icache(l->jump, l->jump + 1, 0);
                l->patched = true;
                return;
            }
        }
    }
    if (l->patched) {
        __atomic_store_n(l->rw_jump, l->orig_word, __ATOMIC_RELEASE);
        if (j)
            j->icache_dirty = true;
        else
            __riscv_flush_icache(l->jump, l->jump + 1, 0);
        l->patched = false;
    }
#else
    (void)j;
    (void)l;
    (void)target;
#endif
}

c64_status c64_seal_batch(c64_jit *j, c64_jit_block *blocks, unsigned count) {
    j->batching = false;
    j->batch_cap = 0;
#if C64_NATIVE
    c64_rx_slab *s = j->building;
    if (!s)
        return C64_OK;
    j->building = nullptr;
    for (unsigned i = 0; i < count; ++i) {
        const c64_executable *rx = &blocks[i].rx;
        if (rx->slab != s)
            continue;
        for (unsigned k = 0; k < rx->link_count; ++k) {
            c64_bound_link *l = &rx->links[k];
            for (unsigned t = 0; t < count; ++t)
                if (blocks[t].rx.base && blocks[t].rx.slab == s &&
                    blocks[t].key.pc.value == l->pc) {
                    bool local = (l->pc >> 12) == (blocks[i].key.pc.value >> 12);
                    if ((local && (!l->needs_flags_kill || blocks[t].kills_flags)) || l->admit_delta != 0) {
                        bind_jump(s, l, blocks[t].rx.base);
                        if (l->fixed_entry)
                            l->rw_jump = nullptr;
                    }
                    if (l->admit_delta != 0 && l->fixed_entry && local)
                        *rw_word(s, l->jump + l->admit_delta) =
                            rv_i(RV_IMM, R_T0, 0, R_T3, -(int)blocks[t].key.count);
                    break;
                }
        }
        bind_conditional(s, rx);
    }
    c64_status st = seal(s);
    release_slab(s);
    return st;
#else
    (void)blocks;
    (void)count;
    return C64_OK;
#endif
}

c64_status c64_publish_links(const c64_artifact *a, c64_jit *j, bool locally_compiled,
                             c64_executable *out) {
    if (!out)
        return C64_ERR_ARGUMENT;
    *out = (c64_executable){0};
    if (!locally_compiled) {
        c64_status valid = c64_artifact_validate(a);
        if (valid != C64_OK)
            return valid;
    }
#if C64_NATIVE
    unsigned isa = j ? j->isa : 0;
    if (!j) {
        c64_host_caps caps = c64_host_capabilities();
        isa = caps.scalar_isa | (caps.vlenb ? C64_RVV : 0u);
    }
    if ((a->key.flags & (C64_SCALAR_ISA | C64_RVV) & ~isa) || (!locally_compiled && !c64_baseline_matches(a)))
        return C64_ERR_FORMAT;
    size_t n = a->word_count * 4;
    bool batch = j && j->batching;
    c64_rx_slab *s = batch ? j->building : nullptr;
    if (!s) {
        unsigned cap = batch && j->batch_cap && j->batch_cap <= C64_JIT_BATCH ? j->batch_cap : 1u;
        if (j) {
            /* Keep every block of one batch inside a single c64_rx_slab so
               intra-slab direct jumps and set eviction stay atomic. */
            size_t need_code = batch ? (size_t)cap * 1024u : n;
            size_t min_code = batch ? n + C64_PAGE_SIZE : n;
            if (need_code < min_code)
                need_code = min_code;
            if (need_code > 131072u && min_code <= 131072u)
                need_code = 131072u;
            unsigned need_links = batch ? cap * 3u : a->link_count;
            if (need_links < a->link_count)
                need_links = a->link_count;
            if (need_links > 512u)
                need_links = 512u;
            s = new_arena_slab(j, need_code, need_links);
        }
        if (!s)
            s = new_slab(batch, batch ? j->batch_cap : 1u, n);
        if (!s)
            return C64_ERR_NOMEM;
        s->batched = batch && cap > 1;
        if (batch)
            j->building = s;
    }
    c64_status st = C64_OK;
    c64_rx_arena *ar = s->arena;
    size_t avail = ar ? ar->code_bytes - ar->used : s->length - s->header - s->used;
    unsigned avail_links = ar ? ar->max_cells - ar->cells : s->max_cells - s->cells;
    if (avail < n || avail_links < a->link_count)
        st = C64_ERR_CAPACITY;
    uint8_t *rx_base = ar ? ar->rx + ar->used : (uint8_t *)s + s->header + s->used;
    uint8_t *rw_base = ar ? ar->rw + ar->used : rx_base;
    size_t padding = batch ? loop_padding(a, (uintptr_t)rx_base) : 0;
    if (st == C64_OK && padding <= avail - n) {
        rx_base += padding;
        rw_base += padding;
    } else
        padding = 0;
    if (st == C64_OK)
        memcpy(rw_base, a->words, n);
    for (uint32_t i = 0; st == C64_OK && i < a->reloc_count; ++i) {
        const c64_reloc *r = &a->relocs[i];
        uint32_t w;
        if (!c64_relocate_word(a->words[r->offset / 4], r, &w))
            st = C64_ERR_FORMAT;
        else
            c64_store_le32(rw_base + r->offset, w);
    }
    c64_bound_link *links =
        ar ? (c64_bound_link *)(void *)ar->base + ar->cells : s->links + s->cells;
    for (uint32_t i = 0; st == C64_OK && i < a->link_count; ++i) {
        c64_direct_link l = a->links[i];
        c64_bound_link *cell = &links[i];
        intptr_t delta_words = ((intptr_t)l.address - (intptr_t)l.jump) / 4;
        *cell = (c64_bound_link){.count = UINT64_MAX, .pc = l.target.value,
                                 .admit_delta = (int16_t)delta_words,
                                 .jump = (uint32_t *)(void *)(rx_base + l.jump)};
        bool compact = l.address == l.jump;
        bool in_place = rv_link_inline(a, l);
        if (compact) {
            cell->miss = rx_base + l.check + (in_place ? 0 : 12);
            cell->entry = cell->miss;
            cell->needs_flags_kill = (a->deferred_edges & (1u << i)) != 0;
        }
        uintptr_t field = compact ? (uintptr_t)&cell->entry : (uintptr_t)cell;
        uint32_t anchor_off = in_place ? l.address : l.check;
        uint8_t *anchor_rx = rx_base + anchor_off;
        uint8_t *anchor_rw = rw_base + anchor_off;
        intptr_t delta = (intptr_t)(field - (uintptr_t)anchor_rx);
        int low = (int)((delta + 2048) & 4095) - 2048;
        unsigned high = (unsigned)((delta - low) / 4096) & 0xfffff;
        c64_store_le32(anchor_rw, rv_u(RV_AUIPC, R_T1, high));
        c64_store_le32(anchor_rw + 4, compact ? rv_i(RV_LOAD, R_T2, 3, R_T1, low) :
                                                rv_i(RV_IMM, R_T1, 0, R_T1, low));
        if (compact && ar && (in_place || cell->needs_flags_kill)) {
            cell->rw_jump = (uint32_t *)(void *)(rw_base + l.jump);
            cell->orig_word = c64_load_le32(rw_base + l.jump);
        }
        if (j && !compact) {
            const c64_chain_entry *target = &j->table[rv_chain_slot(cell->pc)];
            if (target->pc == cell->pc)
                bind_jump(s, cell, target->entry);
        }
    }
    if (st == C64_OK) {
        if (ar) {
            ar->used += n + padding;
            ar->live_bytes += n + padding;
            ar->cells += a->link_count;
        } else
            s->cells += a->link_count;
        s->used += n + padding;
        if (!batch)
            st = seal(s);
    }
    if (st == C64_OK) {
        ++s->references;
        *out = (c64_executable){.base = rx_base, .size = (uint32_t)n, .slab = s,
                                .links = links, .link_count = a->link_count};
    }
    if (!batch)
        release_slab(s);
    return st;
#else
    (void)j;
    return C64_ERR_ENGINE_UNAVAILABLE;
#endif
}

c64_status c64_publish(const c64_artifact *a, c64_executable *out) {
    return c64_publish_links(a, nullptr, false, out);
}

c64_status c64_publish_words(const uint32_t *words, size_t count, c64_executable *out) {
#if C64_NATIVE
    if (!count || count > C64_CODE_WORDS)
        return C64_ERR_ARGUMENT;
    size_t n = count * 4;
    uint8_t *p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        return C64_ERR_NOMEM;
    for (size_t i = 0; i < count; ++i)
        c64_store_le32(p + 4 * i, words[i]);
    if (mprotect(p, n, PROT_READ | PROT_EXEC) || __riscv_flush_icache(p, p + n, 0)) {
        munmap(p, n);
        return C64_ERR_INTERNAL;
    }
    *out = (c64_executable){.base = p, .size = (uint32_t)n};
    return C64_OK;
#else
    (void)words;
    (void)count;
    (void)out;
    return C64_ERR_ENGINE_UNAVAILABLE;
#endif
}

uint64_t c64_native_call(const c64_executable *rx, c64_native_frame *frame, uint64_t limit) {
#if C64_NATIVE
    if (frame && frame->jit && frame->jit->icache_dirty) {
        __riscv_flush_icache(nullptr, nullptr, 0);
        frame->jit->icache_dirty = false;
    }
    c64_native_fn entry;
    static_assert(sizeof(entry) == sizeof(rx->base));
    memcpy(&entry, &rx->base, sizeof(entry));
    return entry(frame, limit);
#else
    (void)rx;
    (void)frame;
    (void)limit;
    return C64_EXIT_INTERNAL;
#endif
}

void c64_unpublish(c64_executable *rx) {
#if C64_NATIVE
    if (rx->slab)
        release_slab(rx->slab);
    else if (rx->base)
        munmap(rx->base, rx->size);
#endif
    *rx = (c64_executable){0};
}

#if C64_NATIVE
static int perf_map_open(void) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/perf-%jd.map", (intmax_t)getpid());
    int fd = open(path, O_CREAT | O_APPEND | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (fd >= 0) {
        struct stat st;
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
            st.st_uid == geteuid() && (st.st_mode & 0777) == 0600)
            return fd;
        close(fd);
    }
    return -1;
}

static bool perf_write(int fd, const uint8_t *bytes, size_t size) {
    while (size) {
        ssize_t n = write(fd, bytes, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        bytes += (size_t)n;
        size -= (size_t)n;
    }
    return true;
}
#endif

void c64_profile_block(c64_jit *j, const c64_jit_block *block) {
#if C64_NATIVE
    if (j->perf_fd < 0)
        j->perf_fd = perf_map_open();
    if (j->perf_fd < 0)
        return;
    const c64_executable *rx = &block->rx;
    uintptr_t start = (uintptr_t)rx->base;
    char line[128];
    int n = snprintf(line, sizeof(line), "%" PRIxPTR " %zx craft64_%" PRIx64 "\n",
                     start, (size_t)rx->size, block->key.pc.value);
    if (n <= 0 || (size_t)n >= sizeof(line) || !perf_write(j->perf_fd, (const uint8_t *)line, (size_t)n))
        return;
    if (rx->slab && !rx->slab->profiled) {
        ++rx->slab->references;
        rx->slab->profiled = true;
        rx->slab->profile_next = j->profiled_slabs;
        j->profiled_slabs = rx->slab;
    }
    if (j->perf_dump) {
        char path[96];
        snprintf(path, sizeof(path), "/tmp/perf-%jd-%" PRIxPTR ".bin", (intmax_t)getpid(), start);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            if (!perf_write(fd, rx->base, rx->size))
                unlink(path);
            close(fd);
        }
    }
#else
    (void)j;
    (void)block;
#endif
}

void c64_profile_close(c64_jit *j) {
#if C64_NATIVE
    if (j->perf_map && j->perf_fd >= 0)
        close(j->perf_fd);
    while (j->profiled_slabs) {
        c64_rx_slab *slab = j->profiled_slabs;
        j->profiled_slabs = slab->profile_next;
        release_slab(slab);
    }
#else
    (void)j;
#endif
}
