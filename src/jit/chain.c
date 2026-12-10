#include "jit/frontend.h"
#include <string.h>
#include <stdlib.h>

static size_t bucket_lower_bound(const c64_jit *j, uintptr_t start) {
    size_t lo = 0, hi = j->bucket_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (j->buckets[mid].start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static size_t find_arena_bucket(const c64_jit *j, uintptr_t pc) {
    size_t lo = 0, hi = j->bucket_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (j->buckets[mid].start <= pc)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo > 0) {
        const c64_host_bucket *bk = &j->buckets[lo - 1];
        if (bk->limit && pc >= bk->start && pc < bk->limit)
            return lo - 1;
    }
    return SIZE_MAX;
}

static size_t block_index(const c64_host_bucket *bk, uintptr_t base) {
    size_t lo = 0, hi = bk->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if ((uintptr_t)bk->blocks[mid]->rx.base < base)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static const c64_fault_map *lookup_fault_in_bucket(const c64_host_bucket *bk, uintptr_t pc) {
    size_t i = block_index(bk, pc + 1);
    if (!i)
        return nullptr;
    const c64_jit_block *b = bk->blocks[i - 1];
    return pc - (uintptr_t)b->rx.base < b->rx.size ? &b->faults : nullptr;
}

const c64_fault_map *c64_chain_fault_map(const c64_jit *j, uintptr_t pc) {
    if (pc == UINTPTR_MAX)
        return nullptr;
    size_t bi = find_arena_bucket(j, pc);
    if (bi != SIZE_MAX) {
        const c64_fault_map *m = lookup_fault_in_bucket(&j->buckets[bi], pc);
        if (m)
            return m;
    }
    if (j->bucket_count && j->buckets[0].start == 0)
        return lookup_fault_in_bucket(&j->buckets[0], pc);
    return nullptr;
}

static void remove_bucket(c64_jit *j, size_t bi) {
    free(j->buckets[bi].blocks);
    memmove(j->buckets + bi, j->buckets + bi + 1,
            (j->bucket_count - bi - 1) * sizeof(*j->buckets));
    --j->bucket_count;
}

static inline void bucket_track_page(c64_host_bucket *bk, uint64_t pg) {
    if (pg < C64_APERTURE / C64_PAGE_SIZE) {
        if (pg < bk->low_min_page)
            bk->low_min_page = pg;
        if (pg > bk->low_max_page)
            bk->low_max_page = pg;
    } else {
        if (pg < bk->hi_min_page)
            bk->hi_min_page = pg;
        if (pg > bk->hi_max_page)
            bk->hi_max_page = pg;
    }
    unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
    unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
    bk->page_bloom[b1 >> 6] |= UINT64_C(1) << (b1 & 63u);
    bk->page_bloom[b2 >> 6] |= UINT64_C(1) << (b2 & 63u);
}

static inline bool bucket_maybe_has_range(const c64_host_bucket *bk, uint64_t first, uint64_t last) {
    const uint64_t ap_pages = C64_APERTURE / C64_PAGE_SIZE;
    bool hit = false;
    if (first < ap_pages && bk->low_min_page <= bk->low_max_page &&
        bk->low_max_page >= first && bk->low_min_page <= last)
        hit = true;
    if (!hit && last >= ap_pages && bk->hi_min_page <= bk->hi_max_page &&
        bk->hi_max_page >= first && bk->hi_min_page <= last)
        hit = true;
    if (!hit)
        return false;
    if (last - first <= 8) {
        for (uint64_t pg = first; pg <= last; ++pg) {
            unsigned b1 = (unsigned)((pg * UINT64_C(0x9e3779b97f4a7c15)) >> 54);
            unsigned b2 = (unsigned)(((pg ^ (pg >> 17)) * UINT64_C(0xbf58476d1ce4e5b9)) >> 54);
            if ((bk->page_bloom[b1 >> 6] & (UINT64_C(1) << (b1 & 63u))) &&
                (bk->page_bloom[b2 >> 6] & (UINT64_C(1) << (b2 & 63u))))
                return true;
        }
        return false;
    }
    return true;
}

static c64_host_bucket *ensure_bucket(c64_jit *j, uintptr_t start, uintptr_t limit) {
    size_t bi = bucket_lower_bound(j, start);
    if (bi < j->bucket_count && j->buckets[bi].start == start)
        return &j->buckets[bi];
    if (j->bucket_count == j->bucket_cap) {
        size_t next = j->bucket_cap ? j->bucket_cap * 2 : 16;
        c64_host_bucket *grown = realloc(j->buckets, next * sizeof(*grown));
        if (!grown)
            return nullptr;
        j->buckets = grown;
        j->bucket_cap = next;
    }
    memmove(j->buckets + bi + 1, j->buckets + bi,
            (j->bucket_count - bi) * sizeof(*j->buckets));
    j->buckets[bi] = (c64_host_bucket){.start = start,
                                       .limit = limit,
                                       .low_min_page = UINT64_MAX,
                                       .low_max_page = 0,
                                       .hi_min_page = UINT64_MAX,
                                       .hi_max_page = 0};
    ++j->bucket_count;
    return &j->buckets[bi];
}

static bool bucket_insert(c64_host_bucket *bk, c64_jit_block *b) {
    uintptr_t base = (uintptr_t)b->rx.base;
    uint64_t pg = b->key.pc.value / C64_PAGE_SIZE;
    if (bk->count) {
        c64_jit_block *last = bk->blocks[bk->count - 1];
        if (last == b)
            return false;
        if ((uintptr_t)last->rx.base < base) {
            if (bk->count == bk->capacity) {
                size_t next = bk->capacity ? bk->capacity * 2 : 64;
                c64_jit_block **grown = realloc(bk->blocks, next * sizeof(*grown));
                if (!grown)
                    return false;
                bk->blocks = grown;
                bk->capacity = next;
            }
            bk->blocks[bk->count++] = b;
            bucket_track_page(bk, pg);
            return true;
        }
    }
    size_t i = block_index(bk, base);
    if (i < bk->count && bk->blocks[i] == b)
        return false;
    if (bk->count == bk->capacity) {
        size_t next = bk->capacity ? bk->capacity * 2 : 64;
        c64_jit_block **grown = realloc(bk->blocks, next * sizeof(*grown));
        if (!grown)
            return false;
        bk->blocks = grown;
        bk->capacity = next;
    }
    memmove(bk->blocks + i + 1, bk->blocks + i, (bk->count - i) * sizeof(*bk->blocks));
    bk->blocks[i] = b;
    ++bk->count;
    bucket_track_page(bk, pg);
    return true;
}

void c64_chain_destroy(c64_jit *j) {
    if (!j)
        return;
    for (size_t bi = 0; bi < j->bucket_count; ++bi)
        free(j->buckets[bi].blocks);
    free(j->buckets);
    j->buckets = nullptr;
    j->bucket_count = 0;
    j->bucket_cap = 0;
    j->host_count = 0;
    j->pic_head = nullptr;
}

static void clear_pics(c64_jit *j) {
    for (c64_bound_link *l = j->pic_head; l; l = l->next)
        l->pc = 1;
}
static size_t slot(uint64_t pc) {
    return rv_chain_slot(pc);
}

static_assert((RV_CHAIN_SIZE * sizeof(c64_chain_entry)) == 512u * 4096u);
static inline bool table_page_live(const c64_jit *j, size_t idx) {
    size_t pg = (idx * sizeof(c64_chain_entry)) >> 12;
    return (j->table_pages[pg >> 6] & (UINT64_C(1) << (pg & 63u))) != 0;
}
static inline void table_page_mark(c64_jit *j, size_t idx) {
    size_t pg = (idx * sizeof(c64_chain_entry)) >> 12;
    j->table_pages[pg >> 6] |= UINT64_C(1) << (pg & 63u);
}

static unsigned bucket(const c64_jit *j, uint64_t pc) {
    return (unsigned)((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) & (j->set_count - 1u);
}

static void refresh(c64_jit *j, uint64_t pc, const c64_jit_block *b) {
    for (c64_bound_link *l = j->incoming[bucket(j, pc)]; l; l = l->next) {
        if (l->pc != pc)
            continue;
        bool valid = b && (!l->fixed_entry || l->fixed_entry == b->rx.base);
        l->count = valid ? b->key.count : UINT64_MAX;
        l->entry = valid ? b->rx.base : l->miss;
        if (l->rw_jump)
            c64_link_patch(j, l,
                           (valid && (!l->needs_flags_kill || b->kills_flags)) ? b->rx.base : nullptr);
    }
}

static void unlink_block(c64_jit *j, const c64_jit_block *b) {
    bool active = b->key.mapping_epoch >= j->rebind_epoch;
    if (b != &j->prefix && active) {
        refresh(j, b->key.pc.value, nullptr);
        clear_pics(j);
    }
    if (b->incoming_epoch == j->incoming_epoch) {
        for (unsigned k = 0; k < b->rx.link_count; ++k) {
            c64_bound_link *l = &b->rx.links[k];
            if (l->previous) {
                *l->previous = l->next;
                if (l->next)
                    l->next->previous = l->previous;
                l->previous = nullptr;
            }
        }
    }
    if (active) {
        size_t sidx = slot(b->key.pc.value);
        if (table_page_live(j, sidx)) {
            c64_chain_entry *cell = &j->table[sidx];
            if (cell->entry == b->rx.base)
                *cell = (c64_chain_entry){0};
        }
    }
}

/* A slab occupies one contiguous address range within its arena bucket. Retire
   all its direct-linked members together and compact only that bucket. */
size_t c64_chain_discard_slab(c64_jit *j, c64_jit_block *b) {
    if (!b->rx.base) {
        *b = (c64_jit_block){0};
        return 0;
    }
    uintptr_t start = 0, limit = 0;
    if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
        start = 0;
        limit = 0;
    }
    size_t bi = bucket_lower_bound(j, start);
    if (bi >= j->bucket_count || j->buckets[bi].start != start) {
        unlink_block(j, b);
        c64_fault_map_destroy(&b->faults);
        c64_unpublish(&b->rx);
        *b = (c64_jit_block){0};
        return 0;
    }
    c64_host_bucket *bk = &j->buckets[bi];
    c64_rx_slab *slab = b->rx.slab;
    size_t first = block_index(bk, slab ? c64_slab_base(slab) : (uintptr_t)b->rx.base);
    size_t end = first;
    while (end < bk->count && (slab ? bk->blocks[end]->rx.slab == slab : bk->blocks[end] == b))
        ++end;
    for (size_t i = first; i < end; ++i) {
        c64_jit_block *member = bk->blocks[i];
        unlink_block(j, member);
        c64_fault_map_destroy(&member->faults);
        c64_unpublish(&member->rx);
        *member = (c64_jit_block){0};
    }
    memmove(bk->blocks + first, bk->blocks + end, (bk->count - end) * sizeof(*bk->blocks));
    bk->count -= end - first;
    j->host_count -= end - first;
    if (!bk->count) {
        remove_bucket(j, bi);
        return 0;
    }
    return first;
}

void c64_chain_discard_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
    size_t bi = 0;
    if (j->bucket_count && j->buckets[0].start != 0)
        bi = bucket_lower_bound(j, start);
    while (bi < j->bucket_count) {
        c64_host_bucket *bk = &j->buckets[bi];
        if (bk->start >= limit && bk->limit != 0)
            break;
        if (bk->limit && bk->limit <= start) {
            ++bi;
            continue;
        }
        if (bk->limit && bk->start >= start && bk->limit <= limit) {
            for (size_t i = 0; i < bk->count; ++i) {
                c64_jit_block *member = bk->blocks[i];
                unlink_block(j, member);
                c64_fault_map_destroy(&member->faults);
                c64_unpublish(&member->rx);
                *member = (c64_jit_block){0};
            }
            j->host_count -= bk->count;
            remove_bucket(j, bi);
            continue;
        }
        size_t first = block_index(bk, start);
        size_t end = first;
        while (end < bk->count && (uintptr_t)bk->blocks[end]->rx.base < limit)
            ++end;
        if (first < end) {
            for (size_t i = first; i < end; ++i) {
                c64_jit_block *member = bk->blocks[i];
                unlink_block(j, member);
                c64_fault_map_destroy(&member->faults);
                c64_unpublish(&member->rx);
                *member = (c64_jit_block){0};
            }
            memmove(bk->blocks + first, bk->blocks + end, (bk->count - end) * sizeof(*bk->blocks));
            bk->count -= end - first;
            j->host_count -= end - first;
            if (!bk->count) {
                remove_bucket(j, bi);
                continue;
            }
        }
        ++bi;
    }
}

/* Probation-CLOCK unlink: clear chain-table slots and incoming jumps for blocks
   in [start, limit) while leaving RX code and cache slots intact. Any live loop
   re-enters via find() + c64_chain_publish() in O(1) without recompiling and
   promotes the arena back to SEALED. */
void c64_chain_probation_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
    clear_pics(j);
    size_t bi = 0;
    if (j->bucket_count && j->buckets[0].start != 0)
        bi = bucket_lower_bound(j, start);
    for (; bi < j->bucket_count; ++bi) {
        c64_host_bucket *bk = &j->buckets[bi];
        if (bk->start >= limit && bk->limit != 0)
            break;
        if (bk->limit && bk->limit <= start)
            continue;
        for (size_t i = 0; i < bk->count; ++i) {
            c64_jit_block *b = bk->blocks[i];
            if (b == &j->prefix || b->key.mapping_epoch < j->rebind_epoch)
                continue;
            uintptr_t addr = (uintptr_t)b->rx.base;
            if (addr < start || addr >= limit)
                continue;
            uint64_t pc = b->key.pc.value;
            b->published = false;
            refresh(j, pc, nullptr);
            size_t sidx = slot(pc);
            if (table_page_live(j, sidx)) {
                c64_chain_entry *cell = &j->table[sidx];
                if (cell->entry == b->rx.base)
                    *cell = (c64_chain_entry){0};
            }
        }
    }
}

static void publish_target(c64_jit *j, c64_jit_block *b, c64_page *page) {
    if (page)
        __atomic_store_n(&page->translated, true, __ATOMIC_RELEASE);
    uint64_t pc = b->key.pc.value;
    refresh(j, pc, b);
    b->published = true;
    size_t sidx = slot(pc);
    table_page_mark(j, sidx);
    j->table[sidx] = (c64_chain_entry){.pc = pc, .count = b->key.count,
                                       .entry = b->rx.base,
                                       .kills_flags = b->kills_flags};
}
void c64_chain_publish(c64_engine *e, c64_jit_block *b) {
    if (!b->rx.base)
        return;
    c64_jit *j = e->jit;
    uint64_t pc = b->key.pc.value;
    size_t idx = slot(pc);
    if (table_page_live(j, idx) && j->table[idx].entry == b->rx.base)
        return;
    if (b->published && b != &j->prefix) {
        c64_slab_touch(j, b->rx.slab);
        table_page_mark(j, idx);
        j->table[idx] = (c64_chain_entry){.pc = pc, .count = b->key.count,
                                          .entry = b->rx.base,
                                          .kills_flags = b->kills_flags};
        return;
    }
    uintptr_t start = 0, limit = 0;
    if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
        start = 0;
        limit = 0;
    }
    c64_host_bucket *bk = ensure_bucket(j, start, limit);
    if (bk && bucket_insert(bk, b)) {
        ++j->host_count;
        b->incoming_epoch = j->incoming_epoch;
        for (unsigned k = 0; k < b->rx.link_count; ++k) {
            c64_bound_link *l = &b->rx.links[k];
            if (l->is_pic) {
                l->pc = 1;
                l->previous = &j->pic_head;
                l->next = j->pic_head;
                if (j->pic_head)
                    j->pic_head->previous = &l->next;
                j->pic_head = l;
                continue;
            }
            c64_bound_link **head = &j->incoming[bucket(j, l->pc)];
            l->previous = head;
            l->next = *head;
            if (*head)
                (*head)->previous = &l->next;
            *head = l;
            size_t tidx = slot(l->pc);
            if (table_page_live(j, tidx)) {
                const c64_chain_entry *target = &j->table[tidx];
                if (target->entry && target->pc == l->pc &&
                    (!l->fixed_entry || l->fixed_entry == target->entry)) {
                    l->count = target->count;
                    l->entry = target->entry;
                    if (l->rw_jump && (!l->needs_flags_kill || target->kills_flags))
                        c64_link_patch(j, l, target->entry);
                }
            }
        }
    }
    if (b == &j->prefix)
        return;
    c64_page *page = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
    publish_target(j, b, page);
}

void c64_chain_sync(c64_engine *e) {
    c64_jit *j = e->jit;
    bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
    bool fast_stores = !j->exact && (j->open_budget || j->async_irq || threaded);
    bool mode_match =
        ((j->flags & C64_OPEN_BUDGET) != 0) == j->open_budget &&
        ((j->flags & C64_ASYNC_IRQ) != 0) == j->async_irq &&
        ((j->flags & C64_FAST_STORES) != 0) == fast_stores &&
        (j->flags & (C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_INDEX_GUARD)) == e->vm->direct.flags;
    uint64_t vm_code = __atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE);
    if (mode_match && j->mapping_epoch == e->vm->mapping_epoch && j->code_epoch == vm_code)
        return;
    /* Pure data-page mmap/munmap/mprotect/brk does not change code_epoch or
       direct-VA mode; skip the O(N) block-table rescan when direct-VA is
       already settled and no new executable pages arrived for suspended slabs. */
    bool suspended_check = j->has_suspended && j->exec_map_epoch != e->vm->exec_map_epoch;
    if (mode_match && j->mapping_epoch != 0 && !suspended_check && j->code_epoch == vm_code &&
        (j->va_mode == C64_VA_PORTABLE || e->vm->direct.mapping != nullptr || threaded)) {
        j->mapping_epoch = e->vm->mapping_epoch;
        return;
    }
    /* Surgical page-range invalidation: when a guest JIT (e.g. V8) modifies or
       protects a few code pages, discard only overlapping slabs instead of
       clearing and relinking every block in libcef.so. */
    if (mode_match && j->mapping_epoch != 0 && !suspended_check && vm_code > j->code_epoch &&
        vm_code - j->code_epoch <= C64_CODE_INVAL_SLOTS &&
        (j->va_mode == C64_VA_PORTABLE || e->vm->direct.mapping != nullptr || threaded)) {
        uint64_t ranges_first[C64_CODE_INVAL_SLOTS], ranges_last[C64_CODE_INVAL_SLOTS];
        unsigned rcount = 0;
        bool exact_ranges = true;
        for (uint64_t ep = j->code_epoch + 1; ep <= vm_code; ++ep) {
            const c64_code_inval *s = &e->vm->code_inval[ep & (C64_CODE_INVAL_SLOTS - 1u)];
            uint64_t se = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
            uint64_t sf = __atomic_load_n(&s->first, __ATOMIC_RELAXED);
            uint64_t sl = __atomic_load_n(&s->last, __ATOMIC_RELAXED);
            uint64_t se2 = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
            if (se != ep || se2 != ep || sl == UINT64_MAX || sf > sl) {
                exact_ranges = false;
                break;
            }
            ranges_first[rcount] = sf;
            ranges_last[rcount] = sl;
            ++rcount;
        }
        if (exact_ranges) {
            for (size_t bi = 0; bi < j->bucket_count;) {
                const c64_host_bucket *bk = &j->buckets[bi];
                bool overlap = false;
                for (unsigned r = 0; r < rcount; ++r)
                    if (bucket_maybe_has_range(bk, ranges_first[r], ranges_last[r])) {
                        overlap = true;
                        break;
                    }
                if (!overlap) {
                    ++bi;
                    continue;
                }
                bool removed = false;
                for (size_t i = 0; i < j->buckets[bi].count;) {
                    c64_jit_block *b = j->buckets[bi].blocks[i];
                    uint64_t p0 = b->key.pc.value / C64_PAGE_SIZE;
                    bool hit = false;
                    for (unsigned r = 0; r < rcount; ++r)
                        if (p0 >= ranges_first[r] && p0 <= ranges_last[r]) {
                            hit = true;
                            break;
                        }
                    if (!hit) {
                        ++i;
                        continue;
                    }
                    ++j->stats.invalidations;
                    size_t prev_buckets = j->bucket_count;
                    i = c64_chain_discard_slab(j, b);
                    if (j->bucket_count < prev_buckets) {
                        removed = true;
                        break;
                    }
                }
                if (!removed)
                    ++bi;
            }
            j->mapping_epoch = e->vm->mapping_epoch;
            j->code_epoch = vm_code;
            return;
        }
    }
    /* All mapping changes occur outside native calls. Sweep incoming links in
       O(L) and reset the chain table in one pass before renewing valid blocks. */
    for (size_t bi = 0; bi < j->bucket_count; ++bi) {
        c64_host_bucket *bk = &j->buckets[bi];
        for (size_t i = 0; i < bk->count; ++i)
            if (bk->blocks[i]->key.mapping_epoch >= j->rebind_epoch)
                bk->blocks[i]->published = false;
    }
    for (unsigned s = 0; s < j->set_count; ++s) {
        for (c64_bound_link *l = j->incoming[s]; l; l = l->next) {
            l->count = UINT64_MAX;
            l->entry = l->miss;
            if (l->rw_jump)
                c64_link_patch(j, l, nullptr);
        }
    }
    clear_pics(j);
    if (j->table) {
        c64_chain_table_reset(j->table);
        memset(j->table_pages, 0, sizeof(j->table_pages));
    }
    /* Opening the aperture is a structural VM change. Once guest threads share
       the VM, only the exclusive holder of the execution gate may open it. */
    if (!threaded)
        c64_direct_open(e->vm, j->va_mode);
    j->flags = C64_CHAIN | j->isa | e->vm->direct.flags | (j->open_budget ? C64_OPEN_BUDGET : 0u) |
               (j->async_irq ? C64_ASYNC_IRQ : 0u) | (fast_stores ? C64_FAST_STORES : 0u);
    j->mapping_epoch = e->vm->mapping_epoch;
    j->code_epoch = e->vm->code_epoch;
    j->exec_map_epoch = e->vm->exec_map_epoch;
    /* A block contains no host page, TLB or bias pointer. Renew an installed
       block's lease if its source page and code-generation modes match.
       Suspended slabs from an earlier loader run re-verify every member's
       source words together once all member pages are executable, preserving
       intra-slab direct-link soundness across dynamic-library remapping. */
    bool any_suspended = false;
    for (size_t bi = 0; bi < j->bucket_count;) {
        bool removed = false;
        for (size_t i = 0; i < j->buckets[bi].count;) {
            c64_host_bucket *bk = &j->buckets[bi];
            c64_jit_block *b = bk->blocks[i];
            unsigned mask =
                b->unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
                             : C64_MODE_MASK;
            if (b == &j->prefix || b->key.mapping_epoch < j->rebind_epoch ||
                (b->key.flags & mask) != (j->flags & mask)) {
                ++i;
                continue;
            }
            if (b->key.mapping_epoch == 0) {
                c64_rx_slab *slab = b->rx.slab;
                size_t end = i + 1;
                while (slab && end < bk->count && bk->blocks[end]->rx.slab == slab)
                    ++end;
                bool all_mapped = true, mismatch = false;
                for (size_t m = i; m < end; ++m) {
                    c64_jit_block *mb = bk->blocks[m];
                    c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
                    if (!mp || !(mp->permissions & C64_PERM_EXEC)) {
                        all_mapped = false;
                        continue;
                    }
                    c64_guest_pc pc = mb->key.pc;
                    uint64_t lr = 0;
                    uint64_t h = UINT64_C(14695981039346656037);
                    for (unsigned k = 0; k < mb->key.count; ++k) {
                        uint32_t word;
                        if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK) {
                            mismatch = true;
                            break;
                        }
                        h ^= word;
                        h *= UINT64_C(1099511628211);
                        pc = c64_trace_step(pc, word, &lr);
                    }
                    if (!mismatch && h != mb->key.source_hash)
                        mismatch = true;
                    if (mismatch)
                        break;
                }
                if (mismatch) {
                    size_t prev_buckets = j->bucket_count;
                    i = c64_chain_discard_slab(j, b);
                    if (j->bucket_count < prev_buckets) {
                        removed = true;
                        break;
                    }
                    continue;
                }
                if (all_mapped) {
                    for (size_t m = i; m < end; ++m) {
                        c64_jit_block *mb = bk->blocks[m];
                        c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
                        mb->key.generation = mp->generation;
                        mb->key.mapping_epoch = j->mapping_epoch;
                        publish_target(j, mb, mp);
                    }
                } else {
                    any_suspended = true;
                }
                i = end;
                continue;
            }
            c64_page *p = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
            if (!p || !(p->permissions & C64_PERM_EXEC) || p->generation != b->key.generation) {
                ++i;
                continue;
            }
            b->key.mapping_epoch = j->mapping_epoch;
            publish_target(j, b, p);
            ++i;
        }
        if (!removed)
            ++bi;
    }
    j->has_suspended = any_suspended;
}

static bool reactivate_verify_block(c64_engine *e, c64_jit *j, c64_jit_block *mb, bool *mapped) {
    unsigned mask = mb->unguarded
                        ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
                        : C64_MODE_MASK;
    if ((mb->key.flags & mask) != (j->flags & mask))
        return false;
    c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
    if (!mp || !(mp->permissions & C64_PERM_EXEC)) {
        *mapped = false;
        return true;
    }
    c64_guest_pc pc = mb->key.pc;
    uint64_t lr = 0;
    uint64_t h = UINT64_C(14695981039346656037);
    for (unsigned k = 0; k < mb->key.count; ++k) {
        uint32_t word;
        if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK)
            return false;
        h ^= word;
        h *= UINT64_C(1099511628211);
        pc = c64_trace_step(pc, word, &lr);
    }
    return h == mb->key.source_hash;
}

static void reactivate_wire_links(c64_jit *j, c64_jit_block *mb) {
    for (unsigned k = 0; k < mb->rx.link_count; ++k) {
        c64_bound_link *l = &mb->rx.links[k];
        if (l->is_pic) {
            l->pc = 1;
            l->previous = &j->pic_head;
            l->next = j->pic_head;
            if (j->pic_head)
                j->pic_head->previous = &l->next;
            j->pic_head = l;
            continue;
        }
        c64_bound_link **head = &j->incoming[bucket(j, l->pc)];
        l->previous = head;
        l->next = *head;
        if (*head)
            (*head)->previous = &l->next;
        *head = l;
        size_t tidx = slot(l->pc);
        const c64_chain_entry *target = table_page_live(j, tidx) ? &j->table[tidx] : nullptr;
        bool valid = target && target->entry && target->pc == l->pc &&
                     (!l->fixed_entry || l->fixed_entry == target->entry);
        l->count = valid ? target->count : UINT64_MAX;
        l->entry = valid ? target->entry : l->miss;
        if (l->rw_jump)
            c64_link_patch(j, l,
                           (valid && (!l->needs_flags_kill || target->kills_flags))
                               ? target->entry
                               : nullptr);
    }
}

bool c64_chain_reactivate(c64_engine *e, c64_jit_block *b) {
    c64_jit *j = e->jit;
    if (!b || !b->rx.base || b == &j->prefix || b->key.mapping_epoch >= j->rebind_epoch)
        return false;
    if (c64_slab_is_single(b->rx.slab)) {
        bool mapped = true;
        if (!reactivate_verify_block(e, j, b, &mapped)) {
            c64_chain_discard_slab(j, b);
            return false;
        }
        if (!mapped)
            return false;
        c64_page *mp = c64_translate_page(e->vm, b->key.pc.value / C64_PAGE_SIZE);
        b->key.generation = mp->generation;
        b->key.mapping_epoch = j->mapping_epoch;
        b->incoming_epoch = j->incoming_epoch;
        b->published = false;
        publish_target(j, b, mp);
        reactivate_wire_links(j, b);
        return true;
    }
    uintptr_t start = 0, limit = 0;
    if (!c64_slab_arena_range(b->rx.slab, &start, &limit)) {
        start = 0;
        limit = 0;
    }
    size_t bi = bucket_lower_bound(j, start);
    if (bi >= j->bucket_count || j->buckets[bi].start != start)
        return false;
    c64_host_bucket *bk = &j->buckets[bi];
    c64_rx_slab *slab = b->rx.slab;
    size_t first = block_index(bk, slab ? c64_slab_base(slab) : (uintptr_t)b->rx.base);
    size_t end = first;
    while (end < bk->count && (slab ? bk->blocks[end]->rx.slab == slab : bk->blocks[end] == b))
        ++end;
    if (first >= end)
        return false;
    bool all_mapped = true;
    for (size_t m = first; m < end; ++m) {
        if (!reactivate_verify_block(e, j, bk->blocks[m], &all_mapped)) {
            c64_chain_discard_slab(j, b);
            return false;
        }
    }
    if (!all_mapped)
        return false;
    for (size_t m = first; m < end; ++m) {
        c64_jit_block *mb = bk->blocks[m];
        c64_page *mp = c64_translate_page(e->vm, mb->key.pc.value / C64_PAGE_SIZE);
        mb->key.generation = mp->generation;
        mb->key.mapping_epoch = j->mapping_epoch;
        mb->incoming_epoch = j->incoming_epoch;
        mb->published = false;
        publish_target(j, mb, mp);
    }
    for (size_t m = first; m < end; ++m)
        reactivate_wire_links(j, bk->blocks[m]);
    return true;
}

c64_jit_block *c64_chain_source(c64_jit *j, uint64_t pc) {
    size_t index = ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) % j->set_count;
    c64_jit_block *ways = &j->blocks[index * j->way_count];
    for (unsigned i = 0; i < j->way_count; ++i) {
        c64_jit_block *b = &ways[i];
        if (b->rx.base && b->key.pc.value == pc)
            return b;
    }
    return nullptr;
}

c64_status c64_chain_prefix(c64_engine *e, c64_jit_block *b, unsigned count, c64_jit_block **out) {
    if (!count || count > C64_BLOCK_INSNS)
        return C64_ERR_ARGUMENT;
    c64_frozen r = {
        .key = {.pc = b->key.pc,
                .mapping_epoch = e->vm->mapping_epoch,
                .generation = b->key.generation,
                .profile = e->jit->profile,
                .image = e->jit->image,
                .abi = C64_NATIVE_ABI,
                .exact = e->jit->exact,
                .count = count,
                .flags = b->key.flags},
        .profile = e->profile,
        .unguarded = b->unguarded,
    };
    c64_guest_pc pc = b->key.pc;
    uint64_t lr = 0;
    for (unsigned k = 0; k < count; ++k) {
        uint32_t word;
        c64_status fst = c64_vm_fetch(e->vm, pc.value, &word, nullptr);
        if (fst != C64_OK)
            return fst;
        r.key.source[k] = word;
        pc = c64_trace_step(pc, word, &lr);
    }
    c64_block_meta meta = c64_block_meta_from_key(&r.key);
    c64_jit_block *p = &e->jit->prefix;
    if (p->rx.base && !memcmp(&meta, &p->key, sizeof(meta))) {
        *out = p;
        return C64_OK;
    }
    c64_chain_discard_slab(e->jit, p);
    c64_artifact a;
    c64_status st = c64_jit_compile_local(e, &r, &a, p);
    if (st == C64_OK) {
        p->unguarded = r.unguarded;
        if (e->jit->perf_map)
            c64_profile_block(e->jit, p);
        c64_chain_publish(e, p);
        *out = p;
    }
    return st;
}
