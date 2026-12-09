#include "jit/frontend.h"
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include "compiler/storage.h"

void c64_jit_destroy(c64_jit *j) {
    if (!j)
        return;
    for (size_t bi = 0; bi < j->bucket_count; ++bi) {
        for (size_t i = 0; i < j->buckets[bi].count; ++i) {
            c64_jit_block *b = j->buckets[bi].blocks[i];
            c64_fault_map_destroy(&b->faults);
            c64_unpublish(&b->rx);
        }
    }
    c64_chain_destroy(j);
    c64_unpublish(&j->trampoline);
    c64_profile_close(j);
    c64_jit_detach_arena(j);
    c64_chain_table_destroy(j->table);
    if (j->backend) {
        c64_pool_close(j->backend->pool);
        c64_bundle_close(&j->backend->bundle);
        c64_storage_close(&j->backend->disk);
        free(j->backend);
    }
    c64_jit_blocks_free(j->blocks, (size_t)j->set_count * j->way_count);
    free(j->hi_tlb);
    free(j->set_next);
    free(j->set_ref);
    free(j->incoming);
    free(j);
}

void c64_jit_fork_child(c64_jit *j) {
    if (!j)
        return;
    /* Pre-fork RX arenas are backed by MAP_SHARED memfds owned by the parent.
       Detach and discard all inherited blocks without touching shared rw_jump
       slots or dirtying parent block/chain-table CoW pages. */
    for (size_t bi = 0; bi < j->bucket_count; ++bi) {
        for (size_t i = 0; i < j->buckets[bi].count; ++i) {
            c64_jit_block *b = j->buckets[bi].blocks[i];
            c64_fault_map_destroy(&b->faults);
            c64_unpublish(&b->rx);
        }
    }
    if (j->prefix.rx.base) {
        c64_fault_map_destroy(&j->prefix.faults);
        c64_unpublish(&j->prefix.rx);
        j->prefix = (c64_jit_block){0};
    }
    c64_chain_destroy(j);
    c64_jit_detach_arena(j);
    c64_jit_blocks_reset(j->blocks, (size_t)j->set_count * j->way_count);
    c64_chain_table_reset(j->table);
    c64_memo_fork_child();
    if (j->incoming)
        memset(j->incoming, 0, j->set_count * sizeof(*j->incoming));
    if (j->set_next)
        memset(j->set_next, 0, j->set_count);
    if (j->set_ref)
        memset(j->set_ref, 0, j->set_count);
    j->gc_hand = nullptr;
    j->has_suspended = false;
    j->profiled_slabs = nullptr;
}

static c64_status compile_frozen(c64_engine *e, const c64_frozen *r, c64_status st, bool seed,
                                 c64_jit_block *fresh, c64_ticket *ticket) {
    if (st == C64_ERR_UNSUPPORTED) {
        fresh->key = c64_block_meta_from_key(&r->key);
        fresh->negative = true;
        fresh->unguarded = r->unguarded;
        c64_helper h;
        if (c64_helper_classify(r->key.source[0], &h) &&
            c64_profile_supports(&e->profile, h.features)) {
            fresh->helper = true;
            fresh->key.source_hash = r->key.source[0];
        }
        if (e->jit->exact)
            ++e->jit->stats.unsupported_blocks;
        return C64_OK;
    }
    if (st != C64_OK)
        return st;
    c64_artifact art;
    c64_frozen candidate = *r;
    for (;;) {
        c64_backend *backend = e->jit->backend;
        bool shared = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
        if (!candidate.libc_thunk && shared && c64_memo_get(&candidate, &art)) {
            st = c64_install_result(e, &candidate, &art, fresh, true);
            if (st == C64_OK || st == C64_ERR_CAPACITY) {
                if (ticket) {
                    c64_ticket_release(ticket);
                    ticket = nullptr;
                }
                if (st == C64_OK)
                    ++e->jit->stats.pack_hits;
                break;
            }
        }
        if (backend->inline_demand || candidate.libc_thunk) {
            bool imported = false;
            if (!candidate.libc_thunk && !ticket && backend->disk.dir >= 0) {
                imported = c64_bundle_get(&backend->bundle, &backend->disk, &candidate, &art);
                if (imported)
                    ++e->jit->stats.aot_installs;
                else if (c64_pack_get(&backend->disk, &candidate, &art)) {
                    imported = true;
                    ++e->jit->stats.pack_hits;
                }
            }
            if (imported) {
                st = c64_install_cached(e, &candidate, &art, fresh);
                if (st == C64_OK || st == C64_ERR_CAPACITY)
                    break;
            }
            if (!candidate.libc_thunk)
                ++e->jit->stats.compile_requests;
            bool need_seal = !candidate.libc_thunk && backend->disk.dir >= 0;
            c64_guest_pc successors[2];
            uint32_t successor_count = 0;
            st = c64_jit_lower(&candidate, &art, successors, &successor_count, need_seal);
            if (st == C64_OK) {
                st = c64_install_result(e, &candidate, &art, fresh, true);
                if ((st == C64_OK || st == C64_ERR_CAPACITY) && !candidate.libc_thunk &&
                    backend->disk.dir >= 0 && c64_pack_put(&backend->disk, &r->key, &art))
                    ++e->jit->stats.pack_writes;
                if ((st == C64_OK || st == C64_ERR_CAPACITY) && shared && !candidate.libc_thunk)
                    c64_memo_put(&r->key, &art);
                break;
            }
            if (st != C64_ERR_CAPACITY || candidate.key.count == 1)
                break;
            candidate.key.count = (candidate.key.count + 1) / 2;
            candidate.key.flags &= C64_MODE_MASK;
            continue;
        }
        bool imported = false;
        if (!ticket) {
            imported = c64_bundle_get(&backend->bundle, &backend->disk, &candidate, &art);
            if (imported)
                ++e->jit->stats.aot_installs;
            else if (c64_pack_get(&backend->disk, &candidate, &art)) {
                imported = true;
                ++e->jit->stats.pack_hits;
            }
        }
        if (imported) {
            st = c64_install_cached(e, &candidate, &art, fresh);
            if (st == C64_OK || st == C64_ERR_CAPACITY)
                break;
        }
        if (!ticket) {
            if (!candidate.libc_thunk)
                ++e->jit->stats.compile_requests;
            st = c64_submit(backend->pool, &candidate, C64_P0, &ticket);
        }
        bool compiled = false;
        if (ticket) {
            const c64_artifact *result;
            st = c64_ticket_wait(ticket, -1, &result);
            if (st == C64_OK) {
                compiled = true;
                art = *result;
                st = c64_install_result(e, &candidate, &art, fresh, !backend->process);
            }
            c64_ticket_release(ticket);
            ticket = nullptr;
        }
        if (compiled) {
            if ((st == C64_OK || st == C64_ERR_CAPACITY) && c64_pack_put(&backend->disk, &r->key, &art))
                ++e->jit->stats.pack_writes;
            if ((st == C64_OK || st == C64_ERR_CAPACITY) && shared)
                c64_memo_put(&r->key, &art);
            break;
        }
        if (st != C64_ERR_CAPACITY || candidate.key.count == 1)
            break;
        candidate.key.count = (candidate.key.count + 1) / 2;
        candidate.key.flags &= C64_MODE_MASK;
    }
    if (st == C64_OK) {
        fresh->unguarded = r->unguarded;
        if (e->jit->exact) {
            c64_jit_metrics(&e->jit->stats, &art);
            if (seed)
                ++e->jit->stats.pretranslated_blocks;
        }
    }
    return st;
}

static size_t cache_index(const c64_jit *j, uint64_t pc) {
    return ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) & (j->set_count - 1u);
}
static bool current(const c64_engine *e, const c64_jit_block *b, uint64_t generation) {
    unsigned mask =
        b->unguarded ? (C64_MODE_MASK & ~(C64_GUARD | C64_INDEX_GUARD)) : C64_MODE_MASK;
    return b->key.generation == generation && b->key.mapping_epoch != 0 &&
           e->jit->code_epoch == e->vm->code_epoch &&
           (b->key.flags & mask) == (e->jit->flags & mask);
}
static inline uint64_t fast_page_generation(c64_vm *vm, uint64_t address) {
    uint64_t num = address / C64_PAGE_SIZE;
    if (c64_vm_gate_held) {
        if (vm->direct.generations && vm->direct.permissions && c64_in_aperture(num) &&
            vm->direct.permissions[num])
            return __atomic_load_n(&vm->direct.generations[num], __ATOMIC_ACQUIRE);
        c64_page *p = c64_translate_page(vm, num);
        return p ? __atomic_load_n(&p->generation, __ATOMIC_ACQUIRE) : 0;
    }
    return c64_vm_page_generation(vm, address);
}
static c64_jit_block *find(c64_engine *e, c64_guest_pc pc) {
    size_t idx = cache_index(e->jit, pc.value);
    c64_jit_block *ways = &e->jit->blocks[idx * e->jit->way_count];
    for (unsigned w = 0; w < e->jit->way_count; ++w) {
        c64_jit_block *b = &ways[w];
        if (b->key.count && b->key.pc.value == pc.value) {
            uint64_t gen = fast_page_generation(e->vm, pc.value);
            if (!current(e, b, gen))
                return nullptr;
            e->jit->set_ref[idx] |= (uint8_t)(1u << w);
            c64_slab_touch(e->jit, b->rx.slab);
            return b;
        }
    }
    return nullptr;
}
static c64_jit_block *install_slot(c64_engine *e, c64_jit_block *fresh) {
    size_t idx = cache_index(e->jit, fresh->key.pc.value);
    c64_jit_block *ways = &e->jit->blocks[idx * e->jit->way_count];
    c64_jit_block *victim = nullptr;
    unsigned victim_way = 0;
    for (unsigned w = 0; w < e->jit->way_count; ++w) {
        c64_jit_block *b = &ways[w];
        if (b->key.count && b->key.pc.value == fresh->key.pc.value) {
            victim = b;
            victim_way = w;
            if (e->jit->exact)
                ++e->jit->stats.invalidations;
            break;
        }
        if (!victim && !b->key.count) {
            victim = b;
            victim_way = w;
        }
    }
    if (!victim) {
        /* 1-bit CLOCK (second-chance) replacement preserves hot blocks in 8-way
           sets so cold startup blocks do not punch holes in active arenas. */
        uint8_t ref = e->jit->set_ref[idx];
        for (unsigned tries = 0; tries < e->jit->way_count * 2u; ++tries) {
            unsigned w = e->jit->set_next[idx];
            e->jit->set_next[idx] = (uint8_t)((w + 1u) % e->jit->way_count);
            if (ref & (uint8_t)(1u << w)) {
                ref &= (uint8_t)~(1u << w);
                continue;
            }
            victim = &ways[w];
            victim_way = w;
            if (!fresh->rx.slab || victim->rx.slab != fresh->rx.slab)
                break;
        }
        if (!victim) {
            victim_way = e->jit->set_next[idx];
            e->jit->set_next[idx] = (uint8_t)((victim_way + 1u) % e->jit->way_count);
            victim = &ways[victim_way];
        }
        e->jit->set_ref[idx] = ref;
    }
    c64_chain_discard_slab(e->jit, victim);
    *victim = *fresh;
    e->jit->set_ref[idx] |= (uint8_t)(1u << victim_way);
    if (e->jit->perf_map && victim->rx.base)
        c64_profile_block(e->jit, victim);
    c64_chain_publish(e, victim);
    return victim;
}

void c64_jit_discover(const c64_frozen *r, c64_cfg_node *n) {
    c64_decoded d;
    if (!r->key.count)
        return;
    bool observed = false;
    c64_guest_pc pc = r->key.pc;
    for (uint32_t i = 0; i < r->key.count; ++i) {
        c64_helper h;
        if (!c64_jit_decode_tier(pc, r->key.source[i], &r->profile, r->key.flags, &d, &h))
            return;
        if (i + 1 < r->key.count &&
            (d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
             d.info->form == C64_FORM_COND19) &&
            n->side_count < 6)
            n->side_targets[n->side_count++] = (c64_guest_pc){c64_pc_target(&d).value};
        pc = c64_trace_next(pc, r->key.source[i]);
        unsigned fx = d.info->effects;
        if (!observed && (d.info->opcode == C64_OP_SIMD ||
                          ((fx & C64_EFFECT_FLOW) && d.info->opcode != C64_OP_B) ||
                          (fx & (C64_EFFECT_RFLAGS | C64_EFFECT_READ | C64_EFFECT_WRITE)))) {
            n->reads_flags = true;
            observed = true;
        }
        if (!observed && (fx & C64_EFFECT_WFLAGS)) {
            n->kills_flags = true;
            observed = true;
        }
    }
    c64_guest_pc next = {d.pc.value + 4};
    switch (d.info->form) {
    case C64_FORM_SVC:
        return;
    case C64_FORM_BR_REG:
        if (d.info->opcode == C64_OP_BLR)
            n->successor[n->count++] = next;
        return;
    case C64_FORM_B26:
    case C64_FORM_CB19:
    case C64_FORM_TB14:
    case C64_FORM_COND19:
        n->successor[n->count++] = (c64_guest_pc){c64_pc_target(&d).value};
        if (d.info->opcode == C64_OP_BL)
            n->is_call = true;
        if (d.info->opcode == C64_OP_B)
            return;
        break;
    default:
        break;
    }
    if (!n->count || next.value != n->successor[0].value)
        n->successor[n->count++] = next;
}

static bool peek_kills_flags(c64_engine *e, c64_guest_pc pc) {
    if (e->jit->exact || (pc.value & 3))
        return false;
    bool is_ifunc = false;
    if (c64_vm_lookup_libc_thunk(e->vm, pc.value, &is_ifunc))
        return false;
    c64_page *page = c64_translate_page(e->vm, pc.value / C64_PAGE_SIZE);
    if (!page || !(page->permissions & C64_PERM_EXEC))
        return false;
    uint64_t pnum = pc.value / C64_PAGE_SIZE;
    for (unsigned step = 0; step < 8; ++step) {
        if (pc.value / C64_PAGE_SIZE != pnum)
            return false;
        uint32_t word;
        if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK)
            return false;
        c64_decoded d;
        c64_helper h;
        if (!c64_jit_decode_tier(pc, word, &e->profile, e->jit->flags, &d, &h))
            return false;
        unsigned fx = d.info->effects;
        if (d.info->opcode == C64_OP_SIMD ||
            ((fx & C64_EFFECT_FLOW) && d.info->opcode != C64_OP_B) ||
            (fx & (C64_EFFECT_RFLAGS | C64_EFFECT_READ | C64_EFFECT_WRITE)))
            return false;
        if (fx & C64_EFFECT_WFLAGS)
            return true;
        pc = c64_trace_next(pc, word);
    }
    return false;
}

/* Lay out the frozen batch in guest-PC order and resolve its internal edges
   while writable. Publish cache entries only after the whole slab is RX. */
static c64_status batch(c64_engine *e, c64_guest_pc pc, unsigned limit, bool seed,
                        c64_jit_block **out) {
    if (limit > C64_CFG_LIMIT)
        limit = C64_CFG_LIMIT;
    c64_cfg_node nodes[C64_CFG_LIMIT] = {{.pc = pc}};
    c64_frozen requests[C64_CFG_LIMIT];
    c64_status status[C64_CFG_LIMIT];
    bool cached[C64_CFG_LIMIT] = {0};
    unsigned count = 1;
    for (unsigned i = 0; i < count; ++i) {
        c64_cfg_node *node = &nodes[i];
        c64_jit_block *existing = find(e, node->pc);
        if (existing) {
            cached[i] = true;
            node->kills_flags = existing->kills_flags;
            status[i] = C64_OK;
            continue;
        }
        status[i] = c64_jit_freeze_discover(e, node->pc, &requests[i], node);
        if (status[i] == C64_ERR_UNSUPPORTED) {
            c64_helper h;
            node->reads_flags = true;
            if (seed && c64_helper_classify(requests[i].key.source[0], &h))
                node->successor[node->count++] = (c64_guest_pc){node->pc.value + 4};
        } else if (status[i] != C64_OK && !seed && !i)
            return status[i];
        unsigned total_succ = (unsigned)node->count + (unsigned)node->side_count;
        for (unsigned s = 0; s < total_succ && count < limit; ++s) {
            if (!seed && node->is_call && s == 0)
                continue;
            c64_guest_pc target =
                s < node->count ? node->successor[s] : node->side_targets[s - node->count];
            bool is_ifunc = false;
            if (__atomic_load_n(&e->vm->pending_ifuncs, __ATOMIC_ACQUIRE) &&
                c64_vm_lookup_libc_thunk(e->vm, target.value, &is_ifunc) && is_ifunc)
                continue;
            unsigned k = 0;
            while (k < count && nodes[k].pc.value != target.value)
                ++k;
            if (k == count) {
                size_t set = cache_index(e->jit, target.value);
                unsigned in_set = 0;
                for (unsigned m = 0; m < count; ++m)
                    in_set += cache_index(e->jit, nodes[m].pc.value) == set;
                if (in_set < e->jit->way_count)
                    nodes[count++].pc = target;
            }
        }
    }
    /* Only an immediate, installed successor can authorize dropping a
       recipe. A later edge can still miss or encounter a budget boundary. */
    for (unsigned i = 0; i < count; ++i) {
        if (cached[i])
            continue;
        bool need_dead = e->jit->mesh_diagnostics || (nodes[i].has_wflags && !nodes[i].is_call);
        if (!need_dead)
            continue;
        for (unsigned s = 0; s < nodes[i].count; ++s) {
            bool found = false;
            for (unsigned t = 0; t < count; ++t)
                if (nodes[t].pc.value == nodes[i].successor[s].value) {
                    if (nodes[t].kills_flags)
                        nodes[i].dead_edges |= (uint8_t)(1u << s);
                    found = true;
                    break;
                }
            if (!found && peek_kills_flags(e, nodes[i].successor[s]))
                nodes[i].dead_edges |= (uint8_t)(1u << s);
        }
    }
    c64_jit_block fresh[C64_CFG_LIMIT];
    memset(fresh, 0, count * sizeof(fresh[0]));
    c64_status root_status = C64_OK;
    unsigned new_blocks = 0;
    for (unsigned i = 0; i < count; ++i)
        if (status[i] == C64_OK && !cached[i])
            ++new_blocks;
    e->jit->batching = true;
    e->jit->batch_cap = new_blocks ? new_blocks : 1u;
    unsigned order[C64_CFG_LIMIT];
    for (unsigned i = 0; i < count; ++i) {
        unsigned pos = i;
        while (pos && nodes[order[pos - 1]].pc.value > nodes[i].pc.value) {
            order[pos] = order[pos - 1];
            --pos;
        }
        order[pos] = i;
    }
    c64_ticket *tickets[C64_CFG_LIMIT] = {0};
    for (unsigned i = 0; i < count; ++i) {
        if (status[i] != C64_OK || cached[i])
            continue;
        c64_backend *be = e->jit->backend;
        bool in_bundle = c64_bundle_find(&be->bundle, nodes[i].pc.value).size != 0;
        if (!in_bundle)
            requests[i].key.flags |= (unsigned)nodes[i].dead_edges * C64_DEAD_TAKEN;
        bool shared = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
        if (be->inline_demand || requests[i].libc_thunk || in_bundle ||
            c64_pack_exists(&be->disk, &requests[i].key) ||
            (shared && c64_memo_exists(&requests[i].key)))
            continue;
        ++e->jit->stats.compile_requests;
        status[i] = c64_submit(be->pool, &requests[i], i ? C64_P2 : C64_P0, &tickets[i]);
        if (!i && status[i] != C64_OK)
            root_status = status[i];
    }
    for (unsigned k = 0; k < count; ++k) {
        unsigned i = order[k];
        if (status[i] != C64_OK && (status[i] != C64_ERR_UNSUPPORTED || (!seed && i)))
            continue;
        if (cached[i])
            continue;
        c64_status st = compile_frozen(e, &requests[i], status[i], seed, &fresh[i], tickets[i]);
        if (!i)
            root_status = st;
    }
    c64_status st = c64_seal_batch(e->jit, fresh, count);
    if (e->jit->region_diagnostics)
        fprintf(stderr, "craft64: region_pc=0x%" PRIx64 " candidates=%u seed=%u status=%s\n",
                pc.value, count, (unsigned)seed, c64_status_string(st == C64_OK ? root_status : st));
    if (!seed && e->jit->mesh_diagnostics)
        for (unsigned i = 0; i < count; ++i)
            fprintf(stderr, "craft64: mesh_pc=0x%" PRIx64 " successors=%u edge0=0x%" PRIx64
                    " edge1=0x%" PRIx64 " dead_flag_edges=%u\n", nodes[i].pc.value, nodes[i].count,
                    nodes[i].successor[0].value, nodes[i].successor[1].value, nodes[i].dead_edges);
    for (unsigned i = count; i--;) {
        if (st != C64_OK) {
            c64_fault_map_destroy(&fresh[i].faults);
            c64_unpublish(&fresh[i].rx);
        } else if (fresh[i].rx.base || fresh[i].negative) {
            c64_jit_block *b = install_slot(e, &fresh[i]);
            if (!i && out)
                *out = b;
        } else if (!i && out)
            *out = find(e, pc);
    }
    if (st == C64_OK && root_status == C64_ERR_CAPACITY && limit > 1)
        return batch(e, pc, 1, seed, out);
    return st == C64_OK ? root_status : st;
}
c64_status c64_jit_lookup(c64_engine *e, c64_guest_pc pc, bool seed, c64_jit_block **out) {
    c64_chain_sync(e);
    c64_jit_block *b = find(e, pc);
    if (b) {
        if (e->jit->exact) {
            if (b->negative)
                ++e->jit->stats.negative_hits;
            else
                ++e->jit->stats.cache_hits;
        }
        c64_chain_publish(e, b);
        *out = b;
        return C64_OK;
    }
    if (e->jit->exact)
        ++e->jit->stats.cache_misses;
    unsigned limit = e->jit->set_count < C64_CACHE_SETS ? C64_THREAD_JIT_BATCH : C64_JIT_BATCH;
    c64_status st = batch(e, pc, limit, seed, out);
    for (unsigned retry = 0; st == C64_ERR_FORMAT && retry < 2; ++retry) {
        c64_chain_sync(e);
        c64_jit_block *b2 = find(e, pc);
        if (b2) {
            c64_chain_publish(e, b2);
            *out = b2;
            return C64_OK;
        }
        st = batch(e, pc, 1, seed, out);
    }
    return st;
}
void c64_jit_unguard(c64_engine *e, uint64_t pc) {
    c64_jit_block *b = find(e, (c64_guest_pc){pc});
    if (!b || b->negative || b->unguarded)
        return;
    if (!e->jit->no_guard && ++b->guard_fails < 2)
        return;
    b->unguarded = true;
    if (++e->jit->unguards >= 32)
        e->jit->no_guard = true;
    unsigned flags = e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD);
    c64_frozen r;
    c64_status st = c64_jit_freeze_flags(e, (c64_guest_pc){pc}, flags, &r);
    c64_jit_block fresh = {0};
    if (st == C64_ERR_UNSUPPORTED) {
        fresh.key = c64_block_meta_from_key(&r.key);
        fresh.negative = true;
        fresh.unguarded = true;
        c64_helper h;
        if (c64_helper_classify(r.key.source[0], &h) &&
            c64_profile_supports(&e->profile, h.features)) {
            fresh.helper = true;
            fresh.key.source_hash = r.key.source[0];
        }
        install_slot(e, &fresh);
        return;
    }
    if (st != C64_OK)
        return;
    r.unguarded = true;
    if (compile_frozen(e, &r, C64_OK, false, &fresh, nullptr) != C64_OK)
        return;
    fresh.unguarded = true;
    install_slot(e, &fresh);
}
c64_status c64_jit_seed(c64_engine *e) {
    return batch(e, e->context.pc, C64_CFG_LIMIT, true, nullptr);
}

/* A new VM can reuse numeric page generations from an unrelated previous
   mutation, and dynamic libraries are not mapped until the guest loader runs.
   Suspend all installed slabs so c64_chain_sync re-verifies source bytes once
   each page is mapped instead of discarding shared-library translations. */
void c64_jit_rebind(c64_engine *e, c64_jit *j) {
    e->jit = j;
    for (size_t bi = 0; bi < j->bucket_count; ++bi) {
        for (size_t i = 0; i < j->buckets[bi].count; ++i) {
            c64_jit_block *b = j->buckets[bi].blocks[i];
            if (b == &j->prefix)
                continue;
            b->key.mapping_epoch = 0;
        }
    }
    size_t total = (size_t)j->set_count * j->way_count;
    for (size_t i = 0; i < total; ++i)
        if (j->blocks[i].negative)
            j->blocks[i] = (c64_jit_block){0};
    j->stats = (c64_jit_stats){0};
    j->mapping_epoch = 0;
    j->has_suspended = true;
    c64_chain_sync(e);
}
