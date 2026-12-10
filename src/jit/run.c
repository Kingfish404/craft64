#include "jit/frontend.h"
#include "compiler/storage.h"
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "host/linux/host.h"

static c64_report_view jit_internal_exit(c64_engine *e, uint64_t retired, const char *site,
                                         uint64_t a, uint64_t b, uint64_t c) {
    const char *t = getenv("CRAFT64_TRACE_CRASH");
    if (t && t[0] && t[0] != '0') {
        int fd = STDERR_FILENO;
        bool close_fd = false;
        if (t[0] == '/') {
            fd = open(t, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd >= 0)
                close_fd = true;
            else
                fd = STDERR_FILENO;
        }
        (void)dprintf(fd,
                      "craft64-internal: pid=%d site=%s pc=0x%" PRIx64 " a=0x%" PRIx64
                      " b=0x%" PRIx64 " c=0x%" PRIx64 "\n",
                      (int)getpid(), site, e->context.pc.value, a, b, c);
        if (close_fd)
            close(fd);
    }
    return c64_boundary(e, C64_EXIT_INTERNAL, retired);
}

static int helper_profile_enabled(void) {
    static int state = -1;
    int s = __atomic_load_n(&state, __ATOMIC_RELAXED);
    if (s < 0) {
        const char *env = getenv("CRAFT64_PROFILE_HELPERS");
        s = (env && env[0] && env[0] != '0') ? 1 : 0;
        __atomic_store_n(&state, s, __ATOMIC_RELAXED);
    }
    return s;
}

static void helper_profile_record(c64_helper_id kind) {
    static uint64_t counts[C64_HELPER_COUNT];
    static uint64_t total;
    if ((unsigned)kind < C64_HELPER_COUNT)
        __atomic_fetch_add(&counts[(unsigned)kind], 1, __ATOMIC_RELAXED);
    uint64_t n = __atomic_add_fetch(&total, 1, __ATOMIC_RELAXED);
    if ((n & 0x7ffffu) != 0)
        return;
    char path[96];
    snprintf(path, sizeof(path), "/tmp/craft64_helpers.%d.txt", (int)getpid());
    FILE *fp = fopen(path, "w");
    if (!fp)
        return;
    fprintf(fp, "total %llu\n", (unsigned long long)n);
    for (unsigned i = 0; i < C64_HELPER_COUNT; ++i) {
        uint64_t c = __atomic_load_n(&counts[i], __ATOMIC_RELAXED);
        if (c)
            fprintf(fp, "%12llu %s\n", (unsigned long long)c, c64_helper_name((c64_helper_id)i));
    }
    fclose(fp);
}

static pthread_once_t shared_tramp_once = PTHREAD_ONCE_INIT;
static c64_executable shared_tramp;
static size_t shared_exit_off, shared_ras_off, shared_slow_off;
static c64_status shared_tramp_status = C64_ERR_ENGINE_UNAVAILABLE;

static void init_shared_trampoline(void) {
    shared_tramp_status =
        rv_trampoline(&shared_tramp, &shared_exit_off, &shared_ras_off, &shared_slow_off);
}

static c64_status acquire_trampoline(c64_jit *j) {
    pthread_once(&shared_tramp_once, init_shared_trampoline);
    if (shared_tramp_status != C64_OK)
        return shared_tramp_status;
    j->trampoline = shared_tramp;
    j->exit_offset = shared_exit_off;
    j->ras_offset = shared_ras_off;
    j->slow_offset = shared_slow_off;
    j->borrowed_trampoline = true;
    return C64_OK;
}

static bool alloc_cache(c64_jit *j, unsigned sets, unsigned ways) {
    size_t total = (size_t)sets * ways;
    j->set_count = sets;
    j->way_count = ways;
    j->blocks = c64_jit_blocks_alloc(total);
    j->set_next = calloc(sets, sizeof(*j->set_next));
    j->set_ref = calloc(sets, sizeof(*j->set_ref));
    j->incoming = calloc(sets, sizeof(*j->incoming));
    j->hi_tlb = malloc(C64_HI_TLB_SIZE * sizeof(*j->hi_tlb));
    if (j->hi_tlb) {
        memset(j->hi_tlb, 0xff, C64_HI_TLB_SIZE * sizeof(*j->hi_tlb));
        j->hi_tlb_mapping_epoch = UINT64_MAX;
        j->hi_tlb_code_epoch = UINT64_MAX;
    }
    return j->blocks && j->set_next && j->set_ref && j->incoming && j->hi_tlb;
}

c64_status c64_jit_enable(c64_engine *e, const c64_run_config *run, const c64_digest *image) {
    if (!e || c64_run_config_validate(run) != C64_OK)
        return C64_ERR_ARGUMENT;
    if (run->engine == C64_ENGINE_JIT && !c64_native_available())
        return C64_ERR_ENGINE_UNAVAILABLE;
    if (run->engine == C64_ENGINE_INTERP || !c64_native_available()) {
        c64_jit_destroy(e->jit);
        e->jit = nullptr;
        c64_direct_close(e->vm, true);
        return C64_OK;
    }
    c64_jit *j = calloc(1, sizeof(*j));
    if (!j || !alloc_cache(j, C64_CACHE_INIT_SETS, C64_CACHE_WAYS)) {
        c64_jit_destroy(j);
        return C64_ERR_NOMEM;
    }
    j->max_sets = C64_CACHE_SETS;
    j->is_worker = false;
    j->exact = run->jit_stats;
    j->arena_limit = C64_ARENA_LIMIT;
    j->region_diagnostics = run->region_diagnostics;
    j->mesh_diagnostics = run->hot_mesh_diagnostics;
    j->perf_map = run->perf_map;
    j->perf_dump = run->perf_dump && run->perf_map;
    j->perf_fd = -1;
    bool want_open = image && !run->budget.present;
    j->desktop = run->desktop;
    j->async_irq = want_open && !j->exact && j->desktop;
    j->open_budget = want_open && !j->async_irq;
    j->use_memo = true;
    j->va_mode = run->va_mode;
    c64_host_caps caps = c64_host_capabilities();
    j->isa = caps.scalar_isa | (caps.vlenb ? C64_RVV : 0u) |
             (caps.fast_lui_mem ? C64_FAST_LUI_MEM : 0u);
    if (!c64_signals_enable())
        j->va_mode = C64_VA_PORTABLE;
    j->table = c64_chain_table_create();
    if (!j->table) {
        c64_jit_destroy(j);
        return C64_ERR_NOMEM;
    }
    c64_status tramp = acquire_trampoline(j);
    if (tramp != C64_OK) {
        c64_jit_destroy(j);
        return tramp;
    }
    if (image)
        j->image = *image;
    c64_status st = c64_profile_identity(&e->profile, &j->profile);
    j->backend = calloc(1, sizeof(*j->backend));
    if (!j->backend) {
        c64_jit_destroy(j);
        return C64_ERR_NOMEM;
    }
    j->backend->disk.dir = -1;
    j->backend->process = run->compiler == C64_COMPILER_PROCESS;
    j->backend->aot = run->pretranslate == C64_PRETRANSLATE_AOT;
    bool want_shm = run->cache_mode == C64_CACHE_DEFAULT && !j->exact &&
                    run->pretranslate != C64_PRETRANSLATE_AOT;
    j->use_shm = c64_shm_enable(want_shm);
    if (run->cache_mode == C64_CACHE_DIRECTORY ||
        (image && run->pretranslate == C64_PRETRANSLATE_AOT &&
         run->cache_mode != C64_CACHE_OFF))
        c64_storage_open(&j->backend->disk, run);
    unsigned workers = run->compiler_workers ? run->compiler_workers :
                       c64_worker_count(run->pretranslate, caps.available_cpus);
    j->backend->inline_demand = !j->backend->process && !j->backend->aot &&
                                (workers == 1 || image != nullptr);
    if (!j->backend->inline_demand && st == C64_OK)
        st = c64_pool_open(run, &j->backend->pool);
    c64_jit *old = e->jit;
    e->jit = j;
    c64_direct_close(e->vm, true);
    c64_chain_sync(e);
    if (st == C64_OK && run->pretranslate == C64_PRETRANSLATE_ENTRY)
        st = c64_jit_seed(e);
    if (st != C64_OK) {
        e->jit = old;
        c64_jit_destroy(j);
    } else
        c64_jit_destroy(old);
    return st;
}

/* A guest thread created by clone gets a JIT of its own. Translation caches,
   chain tables, direct links and code slabs are then only ever read and
   written by one host thread, which keeps every single-thread invariant of
   the translator. The guest VM is shared. Secondary threads compile on demand
   in their own host thread, so they also translate in parallel. */
c64_status c64_jit_enable_thread(c64_engine *e, const c64_jit *parent) {
    if (!e || !parent)
        return C64_ERR_ARGUMENT;
    uint64_t avail = c64_host_memory_available();
    unsigned sets = C64_THREAD_CACHE_SETS;
    unsigned arena_limit = C64_THREAD_ARENA_LIMIT;
    if (avail >= (UINT64_C(6) << 30)) {
        sets = C64_THREAD_CACHE_SETS * 8u;
        arena_limit = C64_THREAD_ARENA_LIMIT * 8u;
    } else if (avail >= (UINT64_C(4) << 30)) {
        sets = C64_THREAD_CACHE_SETS * 4u;
        arena_limit = C64_THREAD_ARENA_LIMIT * 4u;
    } else if (avail >= (UINT64_C(2) << 30)) {
        sets = C64_THREAD_CACHE_SETS * 2u;
        arena_limit = C64_THREAD_ARENA_LIMIT * 2u;
    }
    c64_jit *j = calloc(1, sizeof(*j));
    if (!j || !alloc_cache(j, C64_CACHE_INIT_SETS, C64_THREAD_CACHE_WAYS)) {
        c64_jit_destroy(j);
        return C64_ERR_NOMEM;
    }
    j->max_sets = sets;
    j->is_worker = true;
    j->exact = parent->exact;
    j->arena_limit = arena_limit;
    j->region_diagnostics = parent->region_diagnostics;
    j->mesh_diagnostics = parent->mesh_diagnostics;
    j->perf_map = parent->perf_map;
    j->perf_dump = parent->perf_dump;
    j->perf_fd = -1;
    j->va_mode = parent->va_mode;
    j->desktop = parent->desktop;
    j->no_guard = parent->no_guard;
    j->use_memo = parent->use_memo;
    j->use_shm = parent->use_shm;
    j->isa = parent->isa;
    j->profile = parent->profile;
    j->image = parent->image;
    j->table = c64_chain_table_create();
    j->backend = calloc(1, sizeof(*j->backend));
    if (!j->table || !j->backend) {
        c64_jit_destroy(j);
        return C64_ERR_NOMEM;
    }
    j->backend->disk.dir = -1;
    j->backend->inline_demand = true;
    c64_status st = acquire_trampoline(j);
    if (st != C64_OK) {
        c64_jit_destroy(j);
        return st;
    }
    e->jit = j;
    c64_chain_sync(e);
    return C64_OK;
}

static c64_report_view fallback(c64_jit *j, c64_report_view v, bool helper) {
    if (j->exact) {
        ++j->stats.fallbacks;
        if (helper)
            ++j->stats.instruction_helper_calls;
        j->stats.fallback_instructions += v.instructions;
    }
    return v;
}

static void c64_native_ivau(c64_native_frame *f, uint64_t addr) {
    ++f->ctx->invalidation_epoch;
    uint64_t pg = addr / C64_PAGE_SIZE;
    c64_page *p = c64_translate_page(f->vm, pg);
    if (p && __atomic_exchange_n(&p->translated, false, __ATOMIC_SEQ_CST))
        c64_vm_bump_code_epoch(f->vm, pg, pg);
    if (f->jit)
        f->jit->last_ivau_page = pg;
}

static uint64_t c64_native_cntvct(c64_native_frame *f) {
    c64_engine *e = f->jit ? f->jit->engine : nullptr;
    if (!e)
        return 0;
    if (e->wall_clock_counter) {
        int64_t seconds;
        uint32_t ns;
        if (c64_host_time(1, &seconds, &ns))
            return (uint64_t)seconds * UINT64_C(1000000000) + ns;
    }
    return ++e->virtual_counter;
}

static void init_native_frame(c64_native_frame *f, c64_engine *e, c64_jit *j, bool exact,
                              bool real_open, bool async_irq) {
    memset(f, 0, offsetof(c64_native_frame, saved));
    f->ctx = &e->context;
    f->vm = e->vm;
    f->slow = c64_native_memory;
    f->vector_address = c64_native_vector_address;
    f->reservation = &e->reservation;
    f->libc_thunk = c64_native_libc_thunk;
    f->libm_table = c64_native_libm_table();
    f->resolve_flags = c64_native_resolve_flags;
    j->engine = e;
    j->ic_ivau = c64_native_ivau;
    j->cntvct = c64_native_cntvct;
    j->last_ivau_page = UINT64_MAX;
    f->exact = (uint64_t)(exact ? 1u : 0u) | (real_open ? 0u : (async_irq ? 4u : 2u));
    f->jit = j;
    f->exit = (uint8_t *)j->trampoline.base + j->exit_offset;
    f->ras_exit = (uint8_t *)j->trampoline.base + j->ras_offset;
    f->memory_slow = (uint8_t *)j->trampoline.base + j->slow_offset;
    f->table = j->table;
}

c64_report_view c64_jit_dispatch(c64_engine *e, uint64_t limit, bool open_budget) {
    if (!limit)
        return c64_boundary(e, C64_EXIT_LIMIT, 0);
    c64_jit *j = e->jit;
    bool exact = j->exact;
    c64_jit_stats *stats = &j->stats;
    int prof = helper_profile_enabled();
    c64_native_frame f;
    bool frame_ready = false;
    uint64_t total_retired = 0;

    for (;;) {
        bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
        bool async_irq = open_budget && !exact && (threaded || j->desktop);
        bool real_open = open_budget && !async_irq;
        j->open_budget = real_open;
        j->async_irq = async_irq;
        uint64_t remaining = open_budget ? UINT64_MAX : limit - total_retired;
        if (!remaining)
            return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
        if (!real_open && c64_interrupt_pending())
            return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
        if (!exact && (open_budget || (threaded && remaining >= 65536)) &&
            e->vm->direct.permissions &&
            c64_vm_maybe_pending_ifunc(e->vm, e->context.pc.value)) {
            bool is_ifunc = false;
            uint64_t resolver_pc = e->context.pc.value;
            if (c64_vm_lookup_libc_thunk(e->vm, resolver_pc, &is_ifunc) && is_ifunc) {
                uint64_t ret_pc = e->context.x[30];
                uint64_t retired = 0;
                for (unsigned step = 0; step < 256; ++step) {
                    c64_report_view v = c64_interp_step(e);
                    retired += v.instructions;
                    if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
                        v.instructions = total_retired + retired;
                        return v;
                    }
                    if (e->context.pc.value == ret_pc) {
                        c64_vm_resolve_libc_ifunc(e->vm, resolver_pc, e->context.x[0]);
                        total_retired += retired;
                        if (!open_budget && total_retired >= limit)
                            return c64_boundary(e, C64_EXIT_BRANCH, total_retired);
                        goto next_iter;
                    }
                }
                c64_vm_resolve_libc_ifunc(e->vm, resolver_pc, 0);
                total_retired += retired;
                if (!open_budget && total_retired >= limit)
                    return c64_boundary(e, C64_EXIT_BLOCK, total_retired);
                goto next_iter;
            }
        }
        uint64_t admitted = open_budget ? INT64_MAX : remaining > INT32_MAX ? INT32_MAX : remaining;
        c64_jit_block *b = nullptr;
        void *entry = nullptr;
        bool fast_stores = !exact && (open_budget || threaded);
        if (!exact &&
            ((j->flags & C64_OPEN_BUDGET) != 0) == real_open &&
            ((j->flags & C64_ASYNC_IRQ) != 0) == async_irq &&
            ((j->flags & C64_FAST_STORES) != 0) == fast_stores &&
            (j->flags & (C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_INDEX_GUARD)) ==
                e->vm->direct.flags &&
            j->mapping_epoch == e->vm->mapping_epoch &&
            j->code_epoch == __atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE)) {
            uint64_t pc = e->context.pc.value;
            const c64_chain_entry *ce = &j->table[rv_chain_slot(pc)];
            if (ce->entry && ce->pc == pc && admitted >= ce->count)
                entry = ce->entry;
        }
        if (!entry) {
            c64_status st = c64_jit_lookup(e, e->context.pc, false, &b);
            if (st != C64_OK) {
                if (st == C64_ERR_NOT_FOUND || st == C64_ERR_PERMISSION ||
                    st == C64_ERR_ALIGNMENT || st == C64_ERR_FORMAT || st == C64_ERR_CAPACITY) {
                    c64_report_view v = c64_interp_step(e);
                    total_retired += v.instructions;
                    if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
                        (!open_budget && total_retired >= limit)) {
                        v.instructions = total_retired;
                        return v;
                    }
                    continue;
                }
                return jit_internal_exit(e, total_retired, "lookup", (uint64_t)st, 0, 0);
            }
            if (b->negative) {
                c64_helper dh;
                bool use_helper = b->helper && c64_helper_classify((uint32_t)b->key.source_hash, &dh);
                if (use_helper && prof)
                    helper_profile_record(dh.id);
                c64_report_view v =
                    fallback(j, use_helper ? c64_execute_helper(e, &dh) : c64_interp_step(e),
                             use_helper);
                total_retired += v.instructions;
                if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
                    (!open_budget && total_retired >= limit)) {
                    v.instructions = total_retired;
                    return v;
                }
                continue;
            }
            if (admitted < b->key.count) {
                c64_status pst = c64_chain_prefix(e, b, (unsigned)admitted, &b);
                if (pst != C64_OK) {
                    if (pst == C64_ERR_FORMAT || pst == C64_ERR_CAPACITY) {
                        c64_report_view v = fallback(j, c64_interp_step(e), false);
                        total_retired += v.instructions;
                        if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
                            (!open_budget && total_retired >= limit)) {
                            v.instructions = total_retired;
                            return v;
                        }
                        continue;
                    }
                    return jit_internal_exit(e, total_retired, "prefix", (uint64_t)pst, admitted, b->key.count);
                }
            }
            entry = b->rx.base;
        }
        if (!open_budget && (j->flags & C64_DIRECT_VA) &&
            __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED) > UINT64_MAX - 2 * admitted) {
            /* A scalar instruction commits at most two stores. Leave overflow
               classification to checked memory when a full chain lacks headroom. */
            c64_report_view v = fallback(j, c64_interp_step(e), false);
            total_retired += v.instructions;
            if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
                total_retired >= limit) {
                v.instructions = total_retired;
                return v;
            }
            continue;
        }
        if (exact || !frame_ready) {
            init_native_frame(&f, e, j, exact, real_open, async_irq);
            frame_ready = true;
        } else {
            f.exact = (uint64_t)(exact ? 1u : 0u) | (real_open ? 0u : (async_irq ? 4u : 2u));
            f.status = C64_OK;
            f.stop = 0;
            f.flag_kind = 0;
        }
        f.entry = entry;
        f.bias = e->vm->direct.bias;
        j->last_ivau_page = UINT64_MAX;
        uint64_t start_mutation = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
        f.mutation = start_mutation;
        f.generations = e->vm->direct.generations;
        f.permissions = e->vm->direct.permissions;
        if (!exact && j->hi_tlb) {
            uint64_t vm_map = e->vm->mapping_epoch;
            if (j->hi_tlb_mapping_epoch != vm_map) {
                memset(j->hi_tlb, 0xff, C64_HI_TLB_SIZE * sizeof(*j->hi_tlb));
                j->hi_tlb_mapping_epoch = vm_map;
            }
            f.hi_tlb = j->hi_tlb;
        } else
            f.hi_tlb = nullptr;
        /* An interrupt that arrived before the frame became visible to the signal
           handler could not shorten the budget. Leave before entering native code. */
        c64_signal_frame(&f);
        if (c64_interrupt_pending()) {
            c64_signal_frame(nullptr);
            return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
        }
        uint64_t result = c64_native_call(&j->trampoline, &f, admitted);
        c64_signal_frame(nullptr);
        if (j->flags & C64_DIRECT_VA) {
            if (!threaded && e->vm->mutation != f.mutation)
                c64_native_commit_stores(&f);
            if (threaded && e->reservation.size) {
                if (e->reservation.epoch == f.mutation)
                    e->reservation.epoch = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
                else if (f.mutation != start_mutation) {
                    e->reservation.size = 0;
                    e->reservation.epoch = 0;
                    e->context.exclusive_address = 0;
                }
            }
        }
        if ((int64_t)f.flag_kind != RV_FLAGS_PACKED)
            c64_native_resolve_flags(&f);
        uint64_t retired = 0;
        if (!open_budget || exact) {
            if (f.remaining > admitted)
                return jit_internal_exit(e, total_retired, "remaining", f.remaining, admitted, result);
            retired = admitted - f.remaining;
        } else if (result != C64_GUARD_EXIT) {
            retired = (result >> 8) & 255;
        }
        total_retired += retired;
        if (exact) {
            ++stats->trampoline_calls;
            stats->body_host_instructions += f.body_words + j->trampoline.size / 4;
            stats->measured_host_instructions += f.measured_words + j->trampoline.size / 4;
            stats->frame_spills += f.spill_writes + 13;
            stats->frame_reloads += f.spill_reads + 13;
            stats->executed_blocks += f.blocks;
            stats->native_instructions += retired;
            stats->tlb_hits += f.hits;
            stats->tlb_misses += f.misses;
            stats->direct_loads += f.direct_loads;
            stats->direct_stores += f.direct_stores;
            stats->direct_slow += f.direct_slow;
            stats->direct_faults += f.direct_faults;
            stats->chain_hits += f.chain_hits;
            stats->chain_misses += f.chain_misses;
            stats->ras_hits += f.ras_hits;
            stats->ras_mismatches += f.ras_mismatches;
            stats->ras_overflows += f.ras_overflows;
            stats->ras_underflows += f.ras_underflows;
        }
        if (result == C64_GUARD_EXIT) {
            if (!exact)
                c64_jit_unguard(e, f.source_pc);
            c64_report_view v = fallback(j, c64_interp_step(e), false);
            total_retired += v.instructions;
            if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
                (!open_budget && total_retired >= limit)) {
                v.instructions = total_retired;
                return v;
            }
            continue;
        }
        c64_exit_kind kind = (c64_exit_kind)(result & 255);
        if (kind == C64_EXIT_BLOCK || kind == C64_EXIT_BRANCH) {
            if (async_irq && (f.remaining == 0 || c64_interrupt_pending()))
                return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
            if (open_budget || total_retired < limit) {
                unsigned local = (unsigned)(result >> 8) & 255;
                if (!local || !retired || ((!open_budget || exact) && local > retired))
                    return jit_internal_exit(e, total_retired, "branch_ret", local, retired, result);
                continue;
            }
            if (!exact && !f.source_pc)
                return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
        }
        if (kind == C64_EXIT_SYSCALL && !exact && e->fast_syscall && !c64_interrupt_pending() &&
            !(async_irq && f.remaining == 0)) {
            uint64_t svc_pc = e->context.pc.value - 4;
            if (e->vm->direct.mapping && e->vm->direct.permissions && svc_pc < C64_APERTURE &&
                (svc_pc & 3) == 0 && (e->vm->direct.permissions[svc_pc >> 12] & C64_PERM_READ)) {
                uint32_t svc_word;
                memcpy(&svc_word, (const void *)(e->vm->direct.bias + svc_pc), sizeof(svc_word));
                e->fast_syscall_yield = false;
                if (svc_word == 0xd4000001u && e->fast_syscall(e->fast_syscall_opaque, e, 0)) {
                    if (!e->fast_syscall_yield && !c64_interrupt_pending() &&
                        !(async_irq && f.remaining == 0) && (open_budget || total_retired < limit))
                        continue;
                    return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
                }
            }
        }
        if (!b || b->key.pc.value != f.source_pc)
            b = c64_chain_source(j, f.source_pc);
        if (!b)
            return jit_internal_exit(e, total_retired, "no_src", f.source_pc, result, retired);
        if (kind == C64_EXIT_FAULT) {
            if (exact && c64_memory_exit(f.status) == C64_EXIT_FAULT)
                ++stats->native_faults;
            c64_report_view v = c64_jit_recover(e, b, &f, result);
            v.instructions = total_retired;
            return v;
        }
        unsigned local = (unsigned)(result >> 8) & 255;
        if (!local || local > b->key.count || local > retired)
            return jit_internal_exit(e, total_retired, "local_oob", local, b->key.count, retired);
        c64_guest_pc origin = b->key.pc;
        uint64_t lr = 0;
        uint32_t word = 0;
        for (unsigned step = 0; step < local; ++step) {
            if (c64_vm_fetch(e->vm, origin.value, &word, nullptr) != C64_OK)
                return jit_internal_exit(e, total_retired, "fetch", origin.value, local, step);
            if (step + 1 < local)
                origin = c64_trace_step(origin, word, &lr);
        }
        if (kind == C64_EXIT_SYSCALL) {
            if (exact)
                ++stats->syscall_exits;
            c64_report_view v = c64_boundary(e, kind, total_retired);
            v.svc_immediate = (uint16_t)(word >> 5);
            return c64_instruction_exit(v, origin, word);
        }
        c64_report_view v = c64_boundary(e, kind, total_retired);
        return c64_instruction_exit(v, origin, word);
    next_iter:;
    }
}
