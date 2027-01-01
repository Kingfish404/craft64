#include "core/abi/thunk_hooks.h"
#include "core/base/arena.h"
#include "core/host/linux/rx_mem.h"
#include "runtime/jit/arena.h"
#include "runtime/jit/hi_tlb.h"
#include "runtime/jit/shared_rx.h"
#include "compile/pool/compiler.h"
#include <stdlib.h>
#include <string.h>

static void clear_gmalloc(c64_jit *j) {
	memset(&j->gm_cache, 0, sizeof(j->gm_cache));
	j->gm_owner = nullptr;
}

void c64_jit_drain_gmalloc(c64_jit *j, c64_vm *vm) {
	if (!j || !j->gm_owner)
		return;
	if (vm) {
		const c64_thunk_hooks *th = __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE);
		if (th && th->gmalloc_drain)
			th->gmalloc_drain(vm, &j->gm_cache);
	}
	clear_gmalloc(j);
}

void c64_jit_destroy(c64_jit *j) {
	if (!j)
		return;
	c64_jit_drain_gmalloc(j, j->engine ? j->engine->vm : nullptr);
	for (size_t bi = 0; bi < j->bucket_count; ++bi) {
		for (size_t i = 0; i < j->buckets[bi].count; ++i) {
			c64_jit_block *b = c64_jit_bucket_block(j, j->buckets[bi].block_slots[i]);
			c64_fault_map_destroy(&b->faults);
			c64_unpublish(&b->rx);
		}
	}
	c64_chain_destroy(j);
	if (!j->borrowed_trampoline)
		c64_unpublish(&j->trampoline);
	c64_profile_close(j);
	c64_jit_detach_arena(j);
	c64_shared_rx_release(j->shared);
	j->shared = nullptr;
	c64_chain_table_destroy(j->table);
	if (j->backend) {
		c64_pool_close(j->backend->pool);
		if (j->backend->demand_worker.path)
			c64_worker_close(&j->backend->demand_worker);
		free(j->backend->demand_worker_path);
		c64_bundle_close(&j->backend->bundle);
		c64_storage_close(&j->backend->disk);
		free(j->backend);
	}
	c64_jit_blocks_free(j->blocks, (size_t)j->set_count * j->way_count);
	free(j->hi_tlb);
	free(j->set_next);
	free(j->set_ref);
	free(j->set_tags);
	free(j->incoming);
	free(j->arena_slots);
	free(j->pic_log);
	free(j->cold_counts);
	free(j->tier_counts);
	free(j->tier2_bits);
	free(j);
}

void c64_jit_destroy_detached(c64_jit *j) {
	if (!j)
		return;
	if (j->backend)
		j->backend->pool = nullptr;
	c64_jit_destroy(j);
}

static void jit_reset_common(c64_jit *j, bool fork_child) {
	if (!j)
		return;
	/* Pre-fork RX arenas are backed by MAP_SHARED memfds owned by the parent.
		Detach and discard all inherited blocks without touching shared rw_jump
		slots or dirtying parent block/chain-table CoW pages. */
	for (size_t bi = 0; bi < j->bucket_count; ++bi) {
		for (size_t i = 0; i < j->buckets[bi].count; ++i) {
			c64_jit_block *b = c64_jit_bucket_block(j, j->buckets[bi].block_slots[i]);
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
	memset(j->table_pages, 0, sizeof(j->table_pages));
	(void)fork_child;
	c64_hi_tlb_reset(j, UINT64_MAX, false);
	if (j->incoming)
		memset(j->incoming, 0, (size_t)j->set_count * C64_INCOMING_SCALE * sizeof(*j->incoming));
	if (j->set_next)
		memset(j->set_next, 0, j->set_count);
	if (j->set_ref)
		memset(j->set_ref, 0, j->set_count);
	if (j->set_tags)
		memset(j->set_tags, 0, (size_t)j->set_count * j->way_count * sizeof(*j->set_tags));
	if (j->cold_counts)
		memset(j->cold_counts, 0, C64_COLD_SLOTS * sizeof(*j->cold_counts));
	if (j->tier_counts)
		memset(j->tier_counts, 0, C64_TIER_SLOTS * sizeof(*j->tier_counts));
	if (j->tier2_bits)
		memset(j->tier2_bits, 0, 1024u * sizeof(*j->tier2_bits));
	j->gc_hand = nullptr;
	j->has_suspended = false;
	j->keep_async_irq = false;
	j->rebind_epoch = 0;
	j->incoming_epoch = 0;
	j->unguard_rebind_epoch = 0;
	j->negative_count = 0;
	j->neg_overflow = false;
	j->profiled_slabs = nullptr;
	j->last_ivau_page = 0;
	j->exec_ready_time = 0;
	j->exec_dispatch_ns = 0;
}

void c64_jit_prefork(c64_jit *j) {
	if (!j)
		return;
	c64_jit_drain_gmalloc(j, j->engine ? j->engine->vm : nullptr);
	c64_jit_arena_prefork(j);
	c64_shared_rx_prefork(j->shared);
}

void c64_jit_fork_child(c64_jit *j) {
	jit_reset_common(j, true);
	if (j) {
		clear_gmalloc(j);
		c64_shared_rx_release(j->shared);
		j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
		j->shared_icache_epoch = 0;
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
		j->fork_cold_filter = !j->exact;
		j->fork_repeats = 0;
		j->fork_cold_steps = 0;
		memset(j->fork_seen, 0, sizeof(j->fork_seen));
		memset(j->fork_hits, 0, sizeof(j->fork_hits));
	}
}

bool c64_jit_fork_child_keep(c64_jit *j, const c64_vm *vm) {
	if (!j || !vm || !vm->direct.mapping)
		return false;
	if ((j->flags & C64_DIRECT_FLAGS) != vm->direct.flags)
		return false;
	clear_gmalloc(j);
	c64_shared_rx_fork_child_keep(j->shared);
	j->mapping_epoch = vm->mapping_epoch;
	j->use_memo = false;
	j->keep_async_irq = (j->flags & C64_ASYNC_IRQ) != 0;
	j->fork_cold_filter = !j->exact;
	j->fork_repeats = 0;
	j->fork_cold_steps = 0;
	memset(j->fork_seen, 0, sizeof(j->fork_seen));
	memset(j->fork_hits, 0, sizeof(j->fork_hits));
	c64_hi_tlb_reset(j, UINT64_MAX, false);
	return true;
}

void c64_jit_reset_exec(c64_jit *j) {
	if (!j)
		return;
	clear_gmalloc(j);
	jit_reset_common(j, false);
	c64_shared_rx_release(j->shared);
	j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
	j->shared_icache_epoch = 0;
	j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
	j->fork_cold_filter = false;
	if (j->backend) {
		c64_bundle_close(&j->backend->bundle);
		j->backend->bundle = (c64_bundle){0};
	}
	j->mapping_epoch = 0;
	j->code_epoch = 0;
	j->exec_map_epoch = 0;
	j->flags &= ~C64_DIRECT_FLAGS;
}

static bool current(const c64_engine *e, const c64_jit_block *b, uint64_t generation) {
	unsigned mask =
		b->unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD)) : C64_MODE_MASK;
	return b->key.generation == generation && b->key.mapping_epoch >= e->jit->rebind_epoch &&
			b->key.mapping_epoch != 0 &&
			(!b->shared || b->incoming_epoch == e->jit->shared_inval_epoch) &&
			e->jit->code_epoch == e->vm->code_epoch &&
			(b->key.flags & mask) == (e->jit->flags & mask);
}
static inline uint64_t fast_page_generation(c64_vm *vm, uint64_t address) {
	uint64_t num = address / C64_PAGE_SIZE;
	if (c64_vm_gate_held) {
		if (vm->direct.generations && vm->direct.permissions && c64_vm_in_aperture(vm, num) &&
			vm->direct.permissions[num])
			return __atomic_load_n(&vm->direct.generations[num], __ATOMIC_ACQUIRE);
		c64_page *p = c64_translate_page(vm, num);
		return p ? __atomic_load_n(&p->generation, __ATOMIC_ACQUIRE) : 0;
	}
	return c64_vm_page_generation(vm, address);
}

uint64_t c64_jit_page_generation(c64_vm *vm, uint64_t address) {
	return fast_page_generation(vm, address);
}

c64_jit_block *c64_jit_find(c64_engine *e, c64_guest_pc pc, c64_miss_reason *reason) {
	if (reason)
		*reason = C64_MISS_COLD;
	c64_jit *j = e->jit;
	size_t idx = c64_jit_cache_index(j, pc.value);
	size_t base = idx * j->way_count;
	const uint64_t *tags = &j->set_tags[base];
	uint64_t want = pc.value | UINT64_C(1);
	for (unsigned w = 0; w < j->way_count; ++w) {
		if (tags[w] != want)
			continue;
		c64_jit_block *b = &j->blocks[base + w];
		if (!b->key.count || b->key.pc.value != pc.value)
			continue;
		if (!b->negative && b->rx.base && b->key.mapping_epoch < j->rebind_epoch) {
			if (b->shared)
				return nullptr;
			c64_reactivate_status rst = c64_chain_reactivate(e, b);
			if (rst != C64_REACT_OK) {
				if (reason)
					*reason = rst == C64_REACT_SOURCE ? C64_MISS_SOURCE : C64_MISS_EPOCH;
				return nullptr;
			}
			j->set_ref[idx] |= (uint8_t)(1u << w);
			c64_slab_touch(j, b->rx.slab);
			return b;
		}
		uint64_t gen = fast_page_generation(e->vm, pc.value);
		if (!current(e, b, gen)) {
			if (reason)
				*reason = b->key.generation != gen ? C64_MISS_SOURCE : C64_MISS_EPOCH;
			return nullptr;
		}
		j->set_ref[idx] |= (uint8_t)(1u << w);
		c64_slab_touch(j, b->rx.slab);
		return b;
	}
	return nullptr;
}

c64_jit_block *c64_jit_install_slot_defer_pic(c64_engine *e, c64_jit_block *fresh,
												uintptr_t *out_start, uintptr_t *out_limit) {
	if (out_start)
		*out_start = 0;
	if (out_limit)
		*out_limit = 0;
	size_t idx = c64_jit_cache_index(e->jit, fresh->key.pc.value);
	c64_jit_block *ways = &e->jit->blocks[idx * e->jit->way_count];
	c64_jit_block *victim = nullptr;
	unsigned victim_way = 0;
	/* Probe the compact tag array before touching the much larger blocks. */
	const uint64_t *tags = &e->jit->set_tags[idx * e->jit->way_count];
	uint64_t want = fresh->key.pc.value | UINT64_C(1);
	for (unsigned w = 0; w < e->jit->way_count; ++w) {
		c64_jit_block *b = &ways[w];
		if (tags[w] == want && b->key.pc.value == fresh->key.pc.value) {
			victim = b;
			victim_way = w;
			if (e->jit->exact)
				++e->jit->stats.invalidations;
			break;
		}
		if (!victim && !tags[w]) {
			victim = b;
			victim_way = w;
		}
	}
	if (!victim) {
		if (e->jit->set_count < e->jit->max_sets)
			e->jit->set_overflowed = true;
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
	if (victim->negative && e->jit->negative_count)
		--e->jit->negative_count;
	if (victim->shared && victim->published &&
		victim->key.pc.value != fresh->key.pc.value &&
		victim->key.mapping_epoch >= e->jit->rebind_epoch &&
		victim->incoming_epoch == (uint32_t)e->jit->shared_inval_epoch) {
		/* Shared RX owns the executable code independently; evicting a local
			handle for capacity keeps its entry in the 131K native chain table
			and preserves incoming private links until shared_inval_epoch bumps. */
		c64_jit_clear_slot(e->jit, victim);
	} else {
		c64_chain_discard_slab_defer_pic(e->jit, victim, out_start, out_limit);
	}
	*victim = *fresh;
	c64_jit_set_tag(e->jit, victim);
	if (victim->negative) {
		if (!e->jit->neg_overflow && e->jit->negative_count < 64u)
			e->jit->neg_slots[e->jit->negative_count] = (uint32_t)(victim - e->jit->blocks);
		else
			e->jit->neg_overflow = true;
		++e->jit->negative_count;
	}
	e->jit->set_ref[idx] |= (uint8_t)(1u << victim_way);
	if (e->jit->perf_map && victim->rx.base)
		c64_profile_block(e->jit, victim);
	c64_chain_publish(e, victim);
	return victim;
}

c64_jit_block *c64_jit_install_slot(c64_engine *e, c64_jit_block *fresh) {
	return c64_jit_install_slot_defer_pic(e, fresh, nullptr, nullptr);
}

static void relink_incoming_block(c64_jit *j, c64_jit_block *b, unsigned new_sets,
									uint32_t *new_incoming) {
	if (b->incoming_epoch != (uint32_t)j->incoming_epoch)
		return;
	for (unsigned k = 0; k < b->rx.link_count; ++k) {
		c64_bound_link *l = &b->rx.links[k];
		if ((l->meta & C64_LINK_IS_PIC) || l->arena_id == C64_LINK_NO_ARENA)
			continue;
		unsigned bi = (unsigned)((l->pc >> 2) ^ (l->pc >> 12) ^ (l->pc >> 22)) &
						(new_sets * C64_INCOMING_SCALE - 1u);
		uint32_t ref = c64_jit_link_ref(j, l);
		uint32_t old = new_incoming[bi];
		l->prev_ref = C64_LINK_PREV_HEAD | bi;
		l->next_ref = old;
		if (old)
			c64_jit_link_ptr(j, old)->prev_ref = ref;
		new_incoming[bi] = ref;
	}
}

static bool should_grow_cache(const c64_jit *j) {
	if (j->set_count >= j->max_sets)
		return false;
	if (j->host_count >= (size_t)j->set_count * 4u)
		return true;
	return j->set_overflowed && j->host_count >= (size_t)j->set_count * 2u;
}

static void grow_cache(c64_jit *j) {
	if (!should_grow_cache(j))
		return;
	unsigned new_sets = j->set_count * 2u;
	if (new_sets > j->max_sets)
		return;
	size_t new_total = (size_t)new_sets * j->way_count;
	c64_jit_block *new_blocks = c64_jit_blocks_alloc(new_total);
	uint8_t *new_next = calloc(new_sets, sizeof(*new_next));
	uint8_t *new_ref = calloc(new_sets, sizeof(*new_ref));
	uint64_t *new_tags = calloc(new_total, sizeof(*new_tags));
	uint32_t *new_incoming =
		calloc((size_t)new_sets * C64_INCOMING_SCALE, sizeof(*new_incoming));
	if (!new_blocks || !new_next || !new_ref || !new_tags || !new_incoming) {
		c64_jit_blocks_free(new_blocks, new_total);
		free(new_next);
		free(new_ref);
		free(new_tags);
		free(new_incoming);
		return;
	}
	for (size_t bi = 0; bi < j->bucket_count; ++bi) {
		c64_host_bucket *bk = &j->buckets[bi];
		for (size_t i = 0; i < bk->count; ++i) {
			c64_jit_block *old_b = c64_jit_bucket_block(j, bk->block_slots[i]);
			if (old_b == &j->prefix) {
				relink_incoming_block(j, old_b, new_sets, new_incoming);
				continue;
			}
			size_t nidx = ((old_b->key.pc.value >> 2) ^ (old_b->key.pc.value >> 12) ^
							(old_b->key.pc.value >> 22)) &
							(new_sets - 1u);
			c64_jit_block *ways = &new_blocks[nidx * j->way_count];
			c64_jit_block *dst = nullptr;
			unsigned dst_way = 0;
			for (unsigned w = 0; w < j->way_count; ++w) {
				if (!ways[w].key.count) {
					dst = &ways[w];
					dst_way = w;
					break;
				}
			}
			if (dst) {
				*dst = *old_b;
				new_tags[nidx * j->way_count + dst_way] =
					dst->key.count ? (dst->key.pc.value | UINT64_C(1)) : 0;
				bk->block_slots[i] = (uint32_t)(dst - new_blocks);
				relink_incoming_block(j, dst, new_sets, new_incoming);
			}
		}
	}
	c64_jit_blocks_free(j->blocks, (size_t)j->set_count * j->way_count);
	free(j->set_next);
	free(j->set_ref);
	free(j->set_tags);
	free(j->incoming);
	j->blocks = new_blocks;
	j->set_next = new_next;
	j->set_ref = new_ref;
	j->set_tags = new_tags;
	j->incoming = new_incoming;
	j->set_count = new_sets;
	j->negative_count = 0;
	j->neg_overflow = false;
	j->set_overflowed = false;
}

/* Keep recent demotions across slab evictions. Full aligned PC tags prevent
	collisions from disabling guards on a different block, including PC zero. */
static size_t unguarded_set(uint64_t pc) {
	uint64_t hash = (pc >> 2) * UINT64_C(0x9e3779b97f4a7c15);
	return (size_t)(hash >> (64 - C64_UNGUARD_SET_BITS));
}

static bool guard_history_current(const c64_engine *e) {
	const c64_jit *j = e->jit;
	return j->unguard_rebind_epoch == j->rebind_epoch + 1u;
}

unsigned c64_jit_pc_flags(const c64_engine *e, uint64_t pc) {
	const c64_jit *j = e->jit;
	if (!(j->flags & C64_GUARD) || !guard_history_current(e))
		return j->flags;
	const uint64_t *set = j->unguarded_pcs[unguarded_set(pc)];
	for (unsigned i = 0; i < C64_UNGUARD_WAYS && set[i]; ++i)
		if (set[i] == (pc | UINT64_C(1)))
			return j->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD);
	return j->flags;
}

void c64_jit_remember_unguarded(c64_engine *e, uint64_t pc) {
	c64_jit *j = e->jit;
	/* Unguarded code is always architecturally sound; retain demotions across
		data-page mmap/brk and peer code_epoch changes and reset lazily only
		after rebind (new guest image / execve). */
	if (!guard_history_current(e)) {
		memset(j->unguarded_pcs, 0, sizeof(j->unguarded_pcs));
		j->unguard_rebind_epoch = j->rebind_epoch + 1u;
	}
	uint64_t *set = j->unguarded_pcs[unguarded_set(pc)];
	uint64_t tag = pc | UINT64_C(1);
	unsigned i = 0;
	while (i + 1 < C64_UNGUARD_WAYS && set[i] && set[i] != tag)
		++i;
	memmove(set + 1, set, i * sizeof(*set));
	set[0] = tag;
}

static bool try_shm_fast_pc(c64_engine *e, c64_guest_pc pc, c64_jit_block **out) {
	if (e->jit->exact || e->jit->region_diagnostics || e->jit->mesh_diagnostics ||
		!e->jit->use_shm || !c64_shm_active() || !c64_icache_fast() || (pc.value & 3u) != 0)
		return false;
	bool is_ifunc = false;
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, pc.value, &is_ifunc))
		return false;
	unsigned flags = c64_jit_pc_flags(e, pc.value);
	size_t amark = 0;
	c64_artifact *art = c64_host_scratch_push(sizeof(*art), &amark);
	if (!art)
		return false;
	uint64_t gen = 0;
	c64_cache_lookup lk = C64_CACHE_MISS;
	c64_vm_rdlock(e->vm);
	c64_page *p = c64_translate_page(e->vm, pc.value >> 12);
	if (p && p->static_code && !p->may_bus &&
		(p->permissions & (C64_PERM_READ | C64_PERM_EXEC | C64_PERM_WRITE)) ==
			(C64_PERM_READ | C64_PERM_EXEC)) {
		if (!__atomic_load_n(&p->translated, __ATOMIC_ACQUIRE))
			__atomic_store_n(&p->translated, true, __ATOMIC_SEQ_CST);
		const uint8_t *page_data = c64_page_data(e->vm, p);
		gen = c64_page_version(e->vm, p);
		lk = c64_shm_lookup_pc(pc.value, flags, C64_NATIVE_ABI, e->jit->exact, &e->jit->profile,
								page_data, art);
	}
	c64_vm_rdunlock(e->vm);
	if (lk != C64_CACHE_HIT) {
		c64_host_scratch_pop(art, amark);
		return false;
	}
	c64_frozen req;
	req.key.pc = pc;
	req.key.abi = C64_NATIVE_ABI;
	req.key.profile = e->jit->profile;
	req.key.image = e->jit->image;
	req.key.exact = e->jit->exact;
	req.key.count = art->key.count;
	req.key.flags = art->key.flags;
	memcpy(req.key.source, art->key.source, (size_t)art->key.count * sizeof(uint32_t));
	req.key.mapping_epoch = e->vm->mapping_epoch;
	req.key.generation = gen;
	req.static_code = true;
	req.unguarded = flags != e->jit->flags;
	req.predecoded = nullptr;
	req.libc_thunk = 0;
	req.libc_thunk_mops = false;
	req.plt_got_addr = 0;
	req.plt_got_guarded = false;
	req.plt_target = 0;
	req.kills_flags_known = false;
	req.kills_flags = false;
	req.baseline = false;
	req.tier_up_mode = 0;
	req.page2_known = false;
	req.page2_delta = 0;
	c64_jit_block fresh = {0};
	if (c64_shared_rx_eligible(e, &req, art)) {
		c64_status sst = c64_shared_rx_publish(e, &req, art, true, false, &fresh);
		if (sst == C64_OK) {
			c64_host_scratch_pop(art, amark);
			c64_jit_block *installed = c64_jit_install_slot(e, &fresh);
			if (out)
				*out = installed;
			return true;
		}
		if (sst != C64_ERR_CAPACITY) {
			c64_host_scratch_pop(art, amark);
			return false;
		}
	}
	e->jit->batching = true;
	e->jit->batch_cap = 1u;
	c64_status st = c64_install_result(e, &req, art, &fresh, true);
	c64_host_scratch_pop(art, amark);
	if (st != C64_OK) {
		e->jit->batching = false;
		return false;
	}
	fresh.unguarded = req.unguarded;
	st = c64_seal_batch(e->jit, &fresh, 1);
	if (st != C64_OK) {
		c64_fault_map_destroy(&fresh.faults);
		c64_unpublish(&fresh.rx);
		return false;
	}
	c64_jit_block *installed = c64_jit_install_slot(e, &fresh);
	if (out)
		*out = installed;
	return true;
}

c64_status c64_jit_lookup(c64_engine *e, c64_guest_pc pc, bool seed, c64_jit_block **out) {
	if (should_grow_cache(e->jit))
		grow_cache(e->jit);
	c64_chain_sync(e);
	c64_miss_reason reason = C64_MISS_COLD;
	c64_jit_block *b = c64_jit_find(e, pc, &reason);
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
	if (!seed && e->jit->shared && !e->jit->exact &&
		__atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE)) {
		uint64_t gen = fast_page_generation(e->vm, pc.value);
		unsigned flags = c64_jit_pc_flags(e, pc.value);
		c64_jit_block shared_blk = {0};
		if (gen && c64_shared_rx_lookup(e, pc, gen, flags, &shared_blk)) {
			c64_jit_block *installed = c64_jit_install_slot(e, &shared_blk);
			if (out)
				*out = installed;
			return C64_OK;
		}
	}
	if (!seed && try_shm_fast_pc(e, pc, out))
		return C64_OK;
	unsigned limit = C64_JIT_BATCH;
	if (e->jit->is_worker)
		limit = C64_THREAD_JIT_BATCH;
	c64_status st = c64_jit_compile_batch(e, pc, limit, seed, reason, out);
	for (unsigned retry = 0; st == C64_ERR_FORMAT && retry < 2; ++retry) {
		c64_chain_sync(e);
		c64_miss_reason retry_reason = C64_MISS_COLD;
		c64_jit_block *b2 = c64_jit_find(e, pc, &retry_reason);
		if (b2) {
			c64_chain_publish(e, b2);
			*out = b2;
			return C64_OK;
		}
		st = c64_jit_compile_batch(e, pc, 1, seed, retry_reason, out);
	}
	return st;
}

/* A new VM can reuse numeric page generations from an unrelated previous
	mutation, and dynamic libraries are not mapped until the guest loader runs.
	Advance rebind_epoch and incoming_epoch in O(1) without writing to j->blocks
	(avoiding thousands of CoW page faults after fork+execve); c64_chain_reactivate
	verifies each slab lazily on first execution in the new address space. */
static void clear_negative_slots(c64_jit *j) {
	if (!j->negative_count && !j->neg_overflow)
		return;
	if (!j->neg_overflow && j->negative_count <= 64u) {
		for (unsigned ni = 0; ni < j->negative_count; ++ni) {
			uint32_t slot = j->neg_slots[ni];
			if (j->blocks[slot].negative)
				c64_jit_clear_slot(j, &j->blocks[slot]);
		}
	} else {
		size_t total = (size_t)j->set_count * j->way_count;
		for (size_t i = 0; i < total; ++i)
			if (j->blocks[i].negative)
				c64_jit_clear_slot(j, &j->blocks[i]);
	}
	j->negative_count = 0;
	j->neg_overflow = false;
}

static void bind_address_space(c64_engine *e, c64_jit *j) {
	/* A new allocator may reuse the old owner's host address. Neither
		its slab bitmap nor the cached guest chunks survive a VM change. */
	clear_gmalloc(j);
	j->engine = e;
	e->jit = j;
}

static void rebind(c64_engine *e, c64_jit *j) {
	bind_address_space(e, j);
	if (j->shared) {
		if (!c64_shared_rx_reset_if_empty(j->shared)) {
			c64_shared_rx_release(j->shared);
			j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
		}
		j->shared_icache_epoch = 0;
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
	}
	if (e->vm->mapping_epoch <= j->mapping_epoch)
		e->vm->mapping_epoch = j->mapping_epoch + 1;
	if (e->vm->mapping_epoch <= j->rebind_epoch)
		e->vm->mapping_epoch = j->rebind_epoch + 1;
	j->rebind_epoch = e->vm->mapping_epoch;
	j->unguard_rebind_epoch = 0;
	++j->incoming_epoch;
	if (j->incoming)
		memset(j->incoming, 0, (size_t)j->set_count * C64_INCOMING_SCALE * sizeof(*j->incoming));
	j->pic_head = 0;
	j->pic_log_len = 0;
	if (j->table)
		c64_chain_table_clear_dirty(j->table, j->table_pages);
	clear_negative_slots(j);
	c64_hi_tlb_reset(j, UINT64_MAX, false);
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	bool async_sig = __atomic_load_n(&e->vm->async_signals, __ATOMIC_ACQUIRE);
	if (!j->exact && (j->open_budget || j->async_irq)) {
		j->async_irq = threaded || async_sig || j->keep_async_irq;
		j->open_budget = !j->async_irq;
	}
	bool fast_stores = !j->exact && (j->open_budget || j->async_irq || threaded);
	bool single_pic = !j->exact && j->async_irq && !threaded &&
					!(j->keep_async_irq && !(j->flags & C64_SINGLE_PIC));
	bool hi_va = !j->exact && __atomic_load_n(&e->vm->has_high_va, __ATOMIC_ACQUIRE);
	bool fp_fz = false, fast_fp = false;
	c64_jit_fp_modes(j, e->vm, e->context.fpcr, j->exact, &fast_fp, &fp_fz);
	if (j->desktop)
		e->vm->prefer_wide_aperture = true;
	if (!threaded)
		c64_direct_open(e->vm, j->va_mode);
	j->flags = C64_CHAIN | j->isa | e->vm->direct.flags | (j->open_budget ? C64_OPEN_BUDGET : 0u) |
				(j->async_irq ? C64_ASYNC_IRQ : 0u) | (single_pic ? C64_SINGLE_PIC : 0u) |
				(fast_stores ? C64_FAST_STORES : 0u) | (hi_va ? C64_HI_VA : 0u) |
				(fp_fz ? C64_FP_FZ : 0u) | (fast_fp ? C64_FAST_FP : 0u);
	j->mapping_epoch = e->vm->mapping_epoch;
	j->code_epoch = e->vm->code_epoch;
	j->exec_map_epoch = e->vm->exec_map_epoch;
	j->no_fault_sig = __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE);
	j->has_suspended = false;
	j->fork_cold_filter = false;
	j->exec_ready_time = 0;
	j->exec_dispatch_ns = 0;
}

void c64_jit_rebind(c64_engine *e, c64_jit *j) {
	j->stats = (c64_jit_stats){0};
	j->cache_stats = (c64_cache_stats){0};
	j->reactivated_blocks = 0;
	j->recompile_cold = 0;
	j->recompile_source = 0;
	j->recompile_epoch = 0;
	rebind(e, j);
}

void c64_jit_rebind_exec_preserved(c64_engine *e, c64_jit *j, bool cold_filter,
									const c64_exec_preserve *preserved) {
	if (!e || !j)
		return;
	j->use_memo = false;
	j->keep_async_irq = false;
	if (j->backend) {
		c64_bundle_close(&j->backend->bundle);
		j->backend->bundle = (c64_bundle){0};
	}
	if (preserved && !preserved->overflow && preserved->exec_count > 0 && !cold_filter &&
		!j->exact && j->rebind_epoch >= 2 && e->vm->direct.mapping) {
		bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
		bool async_sig = __atomic_load_n(&e->vm->async_signals, __ATOMIC_ACQUIRE);
		bool next_async_irq = j->async_irq, next_open_budget = j->open_budget;
		if (j->open_budget || j->async_irq) {
			next_async_irq = threaded || async_sig;
			next_open_budget = !next_async_irq;
		}
		bool fast_stores = next_open_budget || next_async_irq || threaded;
		bool single_pic = next_async_irq && !threaded;
		bool hi_va = __atomic_load_n(&e->vm->has_high_va, __ATOMIC_ACQUIRE);
		bool fp_fz = false, fast_fp = false;
		c64_jit_fp_modes(j, e->vm, e->context.fpcr, false, &fast_fp, &fp_fz);
		unsigned next_flags = C64_CHAIN | j->isa | e->vm->direct.flags |
							(next_open_budget ? C64_OPEN_BUDGET : 0u) |
							(next_async_irq ? C64_ASYNC_IRQ : 0u) |
							(single_pic ? C64_SINGLE_PIC : 0u) |
							(fast_stores ? C64_FAST_STORES : 0u) | (hi_va ? C64_HI_VA : 0u) |
							(fp_fz ? C64_FP_FZ : 0u) | (fast_fp ? C64_FAST_FP : 0u);
		if (!threaded && next_flags == j->flags &&
			j->no_fault_sig == __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE) &&
			(!j->shared || c64_shared_rx_reset_if_empty(j->shared))) {
			bind_address_space(e, j);
			j->async_irq = next_async_irq;
			j->open_budget = next_open_budget;
			if (j->shared) {
				j->shared_icache_epoch = 0;
				j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
			}
			if (e->vm->mapping_epoch <= j->mapping_epoch)
				e->vm->mapping_epoch = j->mapping_epoch + 1;
			c64_chain_suspend_unpreserved(j, preserved->exec_ranges, preserved->exec_count);
			clear_negative_slots(j);
			c64_hi_tlb_reset(j, UINT64_MAX, false);
			if (j->desktop)
				e->vm->prefer_wide_aperture = true;
			j->unguard_rebind_epoch = 0;
			j->mapping_epoch = e->vm->mapping_epoch;
			j->code_epoch = e->vm->code_epoch;
			j->exec_map_epoch = e->vm->exec_map_epoch;
			j->has_suspended = false;
			j->fork_cold_filter = false;
			j->exec_ready_time = 0;
			j->exec_dispatch_ns = 0;
			return;
		}
	}
	rebind(e, j);
	if (cold_filter && !j->exact) {
		j->fork_cold_filter = true;
		j->fork_repeats = 0;
		j->fork_cold_steps = 0;
		memset(j->fork_seen, 0, sizeof(j->fork_seen));
		memset(j->fork_hits, 0, sizeof(j->fork_hits));
	}
}

void c64_jit_rebind_exec(c64_engine *e, c64_jit *j, bool cold_filter) {
	c64_jit_rebind_exec_preserved(e, j, cold_filter, nullptr);
}

size_t c64_jit_memory_bytes(const c64_jit *j) {
	if (!j)
		return 0;
	size_t total = sizeof(*j) + c64_jit_arena_bytes(j);
	if (!j->is_worker && j->shared)
		total += c64_shared_rx_bytes(j->shared);
	size_t slots = (size_t)j->set_count * j->way_count;
	if (j->blocks)
		total += slots * sizeof(*j->blocks);
	if (j->set_next)
		total += (size_t)j->set_count * sizeof(*j->set_next);
	if (j->set_ref)
		total += (size_t)j->set_count * sizeof(*j->set_ref);
	if (j->set_tags)
		total += slots * sizeof(*j->set_tags);
	if (j->incoming)
		total += (size_t)j->set_count * C64_INCOMING_SCALE * sizeof(*j->incoming);
	if (j->arena_slots)
		total += (size_t)j->arena_slot_cap * sizeof(*j->arena_slots);
	if (j->pic_log)
		total += C64_PIC_LOG_CAP * sizeof(*j->pic_log);
	if (j->table)
		total += RV_CHAIN_TOTAL_BYTES;
	if (j->hi_tlb)
		total += C64_HI_TLB_SIZE * sizeof(*j->hi_tlb);
	for (size_t bi = 0; bi < j->bucket_count; ++bi)
		total += j->buckets[bi].capacity * sizeof(*j->buckets[bi].block_slots);
	total += j->bucket_cap * sizeof(*j->buckets);
	return total;
}
