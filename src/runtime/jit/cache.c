#include "core/host/linux/rx_mem.h"
#include "runtime/jit/arena.h"
#include "runtime/jit/hi_tlb.h"
#include "runtime/jit/shared_rx.h"
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include "compile/pool/compiler.h"

void c64_jit_destroy(c64_jit *j) {
	if (!j)
		return;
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
	j->gc_hand = nullptr;
	j->has_suspended = false;
	j->keep_async_irq = false;
	j->rebind_epoch = 0;
	j->incoming_epoch = 0;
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
	c64_jit_arena_prefork(j);
	c64_shared_rx_prefork(j->shared);
}

void c64_jit_fork_child(c64_jit *j) {
	jit_reset_common(j, true);
	if (j) {
		c64_shared_rx_release(j->shared);
		j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
		j->shared_icache_epoch = 0;
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
	}
}

bool c64_jit_fork_child_keep(c64_jit *j, const c64_vm *vm) {
	if (!j || !vm || !vm->direct.mapping)
		return false;
	if ((j->flags & (C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_INDEX_GUARD)) !=
		vm->direct.flags)
		return false;
	c64_shared_rx_fork_child_keep(j->shared);
	j->mapping_epoch = vm->mapping_epoch;
	j->use_memo = false;
	j->keep_async_irq = (j->flags & C64_ASYNC_IRQ) != 0;
	c64_hi_tlb_reset(j, UINT64_MAX, false);
	return true;
}

void c64_jit_reset_exec(c64_jit *j) {
	if (!j)
		return;
	jit_reset_common(j, false);
	c64_shared_rx_release(j->shared);
	j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
	j->shared_icache_epoch = 0;
	j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
	if (j->backend) {
		c64_bundle_close(&j->backend->bundle);
		j->backend->bundle = (c64_bundle){0};
	}
	j->mapping_epoch = 0;
	j->code_epoch = 0;
	j->exec_map_epoch = 0;
	j->flags &= ~(unsigned)(C64_DIRECT_VA | C64_BIASED | C64_GUARD | C64_INDEX_GUARD);
}

static bool can_import(const c64_frozen *r) {
	return r->static_code && !r->libc_thunk;
}

/* A hit can bind a shorter prefix. Restore the request on rejection so the
	next lookup (or the outstanding ticket) still sees its original key.
	Only a successful install or exhausted executable space ends the search. */
static c64_status install_or_shared(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
									c64_jit_block *block, bool local, bool check_source) {
	if (c64_shared_rx_eligible(e, r, a)) {
		c64_status st = c64_shared_rx_publish(e, r, a, local, check_source, block);
		if (st != C64_ERR_CAPACITY)
			return st;
	}
	return check_source && local ? c64_install_cached(e, r, a, block)
								: c64_install_result(e, r, a, block, local);
}

static bool try_translation(c64_engine *e, c64_frozen *r, c64_artifact *a, c64_jit_block *block,
							c64_cache_source source, c64_status *st, c64_pack_probe *probe) {
	c64_jit *j = e->jit;
	c64_backend *be = j->backend;
	uint32_t count = r->key.count, flags = r->key.flags;
	c64_cache_lookup lookup;
	switch (source) {
	case C64_SHM:
		lookup = c64_shm_lookup(r, a);
		break;
	case C64_MEMO:
		lookup = c64_memo_get(r, a) ? C64_CACHE_HIT : C64_CACHE_MISS;
		break;
	case C64_BUNDLE:
		lookup = c64_bundle_get(&be->bundle, &be->disk, r, a);
		break;
	case C64_PACK:
		lookup = c64_pack_get_fast(&be->disk, r, a, probe);
		break;
	default:
		return false;
	}
	c64_cache_counts *counts = &j->cache_stats.source[source];
	++counts->lookups;
	if (lookup != C64_CACHE_HIT) {
		counts->rejects += lookup == C64_CACHE_REJECT;
		return false;
	}
	*st = source == C64_SHM || source == C64_MEMO
			? install_or_shared(e, r, a, block, true, false)
			: install_or_shared(e, r, a, block, true, true);
	if (*st == C64_ERR_CAPACITY)
		return true;
	if (*st != C64_OK) {
		counts->rejects += *st == C64_ERR_FORMAT;
		r->key.count = count;
		r->key.flags = flags;
		return false;
	}
	++counts->installs;
	if (source == C64_BUNDLE)
		++j->stats.aot_installs;
	else
		++j->stats.pack_hits;
	return true;
}

static void store_translation(c64_engine *e, const c64_frozen *r, const c64_artifact *a, bool use_shm) {
	if (r->libc_thunk)
		return;
	if (use_shm && c64_shm_put(&r->key, a))
		return;
	if (e->jit->use_memo && (r->static_code || __atomic_load_n(&e->vm->jit_multi, __ATOMIC_ACQUIRE)))
		c64_memo_put(&r->key, a);
}

static c64_status compile_frozen(c64_engine *e, const c64_frozen *r, c64_status st, bool seed,
								c64_jit_block *fresh, c64_ticket *ticket, bool *shm_hit) {
	if (shm_hit)
		*shm_hit = false;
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
	if (e->jit->is_worker && !__atomic_load_n(&e->vm->jit_multi, __ATOMIC_RELAXED))
		__atomic_store_n(&e->vm->jit_multi, true, __ATOMIC_RELEASE);
	c64_jit *j = e->jit;
	c64_backend *backend = j->backend;
	bool local = r->libc_thunk || (!backend->pool && !backend->demand_worker.path);
	bool use_disk = can_import(r) && backend->disk.dir >= 0;
	bool use_bundle = can_import(r) && backend->bundle.count;
	bool use_shm = can_import(r) && j->use_shm && c64_shm_active();
	c64_artifact art;
	const c64_artifact *result = &art;
	c64_frozen candidate = *r;
	for (;;) {
		if (use_shm && try_translation(e, &candidate, &art, fresh, C64_SHM, &st, nullptr)) {
			if (shm_hit)
				*shm_hit = st == C64_OK;
			break;
		}
		if (j->use_memo && !r->libc_thunk &&
			try_translation(e, &candidate, &art, fresh, C64_MEMO, &st, nullptr))
			break;
		c64_pack_probe probe = {.known = false};
		if (!ticket &&
			((use_bundle && try_translation(e, &candidate, &art, fresh, C64_BUNDLE, &st, nullptr)) ||
			(use_disk && try_translation(e, &candidate, &art, fresh, C64_PACK, &st, &probe)))) {
			if (st == C64_OK)
				store_translation(e, r, &art, use_shm);
			break;
		}
		uint32_t count = candidate.key.count, flags = candidate.key.flags;
		if (!ticket && !candidate.libc_thunk)
			++j->stats.compile_requests;
		if (local) {
			c64_guest_pc successors[2];
			unsigned n;
			st = c64_jit_lower(&candidate, &art, successors, &n, use_disk);
		} else if (backend->demand_worker.path) {
			st = c64_worker_compile_retry(&backend->demand_worker, &candidate, &art);
		} else {
			if (!ticket)
				st = c64_submit(backend->pool, &candidate, C64_P0, &ticket);
			if (ticket)
				st = c64_ticket_wait(ticket, -1, &result);
		}
		if (st == C64_OK) {
			/* Keep the ticket alive through publication, write-back and metrics.
				Its immutable artifact can be used directly without a full copy. */
			st = install_or_shared(e, &candidate, result, fresh, local || !backend->process,
									!(local || !backend->process));
			if (st == C64_OK || st == C64_ERR_CAPACITY) {
				bool same = probe.known && count == r->key.count && flags == r->key.flags;
				if (use_disk && c64_pack_put_id(&backend->disk, &r->key, result, same ? &probe.id : nullptr))
					++j->stats.pack_writes;
				store_translation(e, r, result, use_shm);
			}
			break;
		}
		if (st != C64_ERR_CAPACITY || count == 1)
			break;
		c64_ticket_release(ticket);
		ticket = nullptr;
		result = &art;
		candidate.key.count = (count + 1) / 2;
		candidate.key.flags &= C64_MODE_MASK;
	}
	if (st == C64_OK) {
		fresh->unguarded = r->unguarded;
		if (j->exact) {
			c64_jit_metrics(&j->stats, result);
			if (seed)
				++j->stats.pretranslated_blocks;
		}
	}
	if (ticket)
		c64_ticket_release(ticket);
	return st;
}

static size_t cache_index(const c64_jit *j, uint64_t pc) {
	return ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) & (j->set_count - 1u);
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
		if (vm->direct.generations && vm->direct.permissions && c64_in_aperture(num) &&
			vm->direct.permissions[num])
			return __atomic_load_n(&vm->direct.generations[num], __ATOMIC_ACQUIRE);
		c64_page *p = c64_translate_page(vm, num);
		return p ? __atomic_load_n(&p->generation, __ATOMIC_ACQUIRE) : 0;
	}
	return c64_vm_page_generation(vm, address);
}
typedef enum { C64_MISS_COLD, C64_MISS_SOURCE, C64_MISS_EPOCH } c64_miss_reason;

static void record_recompile_reason(c64_jit *j, c64_miss_reason reason, uint64_t n) {
	if (!n)
		return;
	if (reason == C64_MISS_SOURCE)
		j->recompile_source += n;
	else if (reason == C64_MISS_EPOCH)
		j->recompile_epoch += n;
	else
		j->recompile_cold += n;
}

static c64_jit_block *find_miss(c64_engine *e, c64_guest_pc pc, c64_miss_reason *reason) {
	if (reason)
		*reason = C64_MISS_COLD;
	c64_jit *j = e->jit;
	size_t idx = cache_index(j, pc.value);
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

static c64_jit_block *find(c64_engine *e, c64_guest_pc pc) {
	return find_miss(e, pc, nullptr);
}
static c64_jit_block *install_slot(c64_engine *e, c64_jit_block *fresh) {
	size_t idx = cache_index(e->jit, fresh->key.pc.value);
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
	c64_chain_discard_slab(e->jit, victim);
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

void c64_jit_discover(const c64_frozen *r, c64_cfg_node *n) {
	c64_decoded d;
	if (!r->key.count)
		return;
	bool observed = false;
	c64_guest_pc pc = r->key.pc;
	uint64_t lr = 0;
	for (uint32_t i = 0; i < r->key.count; ++i) {
		c64_helper h;
		if (!c64_jit_decode_tier(pc, r->key.source[i], &r->profile, r->key.flags, &d, &h))
			return;
		if (i + 1 < r->key.count &&
			(d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
			d.info->form == C64_FORM_COND19) &&
			n->side_count < 14)
			n->side_targets[n->side_count++] = (c64_guest_pc){c64_pc_target(&d).value};
		pc = c64_trace_step(pc, r->key.source[i], &lr);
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
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, pc.value, &is_ifunc))
		return false;
	c64_page *page = c64_translate_page(e->vm, pc.value / C64_PAGE_SIZE);
	if (!page || !(page->permissions & C64_PERM_EXEC))
		return false;
	uint64_t pnum = pc.value / C64_PAGE_SIZE;
	for (unsigned step = 0; step < 16; ++step) {
		if (pc.value / C64_PAGE_SIZE != pnum) {
			pnum = pc.value / C64_PAGE_SIZE;
			page = c64_translate_page(e->vm, pnum);
			if (!page || !(page->permissions & C64_PERM_EXEC))
				return false;
		}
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

static uint32_t compute_dead_flags(c64_engine *e, c64_cfg_node *node, const c64_frozen *req,
									const c64_cfg_node *nodes, unsigned count) {
	bool need_dead = e->jit->mesh_diagnostics || (node->has_wflags && !node->is_call);
	if (!need_dead)
		return 0;
	for (unsigned s = 0; s < node->count; ++s) {
		bool found = false;
		for (unsigned t = 0; t < count; ++t)
			if (nodes[t].pc.value == node->successor[s].value) {
				if (nodes[t].kills_flags)
					node->dead_edges |= (uint8_t)(1u << s);
				found = true;
				break;
			}
		if (!found && peek_kills_flags(e, node->successor[s]))
			node->dead_edges |= (uint8_t)(1u << s);
	}
	uint32_t dead_side = 0;
	if (node->has_wflags && !node->is_call && node->side_count) {
		c64_guest_pc spc = node->pc;
		uint64_t slr = 0;
		uint64_t pcs[C64_BLOCK_INSNS];
		for (uint32_t k = 0; k < req->key.count; ++k) {
			pcs[k] = spc.value;
			spc = c64_trace_step(spc, req->key.source[k], &slr);
		}
		unsigned ext_idx = 0;
		bool any_int = false, all_int_dead = true;
		for (unsigned s = 0; s < node->side_count; ++s) {
			uint64_t tgt = node->side_targets[s].value;
			bool internal = false;
			for (uint32_t k = 0; k < req->key.count; ++k)
				if (pcs[k] == tgt) {
					internal = true;
					break;
				}
			bool kills = false, found = false;
			for (unsigned t = 0; t < count; ++t)
				if (nodes[t].pc.value == tgt) {
					kills = nodes[t].kills_flags;
					found = true;
					break;
				}
			if (!found)
				kills = peek_kills_flags(e, (c64_guest_pc){tgt});
			if (internal) {
				any_int = true;
				if (!kills)
					all_int_dead = false;
				continue;
			}
			if (ext_idx < 10 && kills)
				dead_side |= UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + ext_idx);
			++ext_idx;
		}
		if (any_int && all_int_dead)
			dead_side |= C64_DEAD_INT_SIDES;
	}
	return dead_side;
}

/* Opportunistically pull same-page successors that are already cached in /dev/shm
	into the open slab before sealing. Zero speculative compilation; resolves direct
	intra-slab jumps and amortizes icache flushes on kernels without sw-fence.i. */
static void shm_extend_batch(c64_engine *e, c64_cfg_node *nodes, c64_jit_block *fresh,
							unsigned *countp, unsigned max_nodes) {
	unsigned count = *countp;
	uint64_t root_page = nodes[0].pc.value >> 12;
	c64_artifact art;
	for (unsigned cur = 0; cur < count && count < max_nodes; ++cur) {
		unsigned total_succ = (unsigned)nodes[cur].count + (unsigned)nodes[cur].side_count;
		for (unsigned s = 0; s < total_succ && count < max_nodes; ++s) {
			if (nodes[cur].is_call && s == 0)
				continue;
			c64_guest_pc target = s < nodes[cur].count
									? nodes[cur].successor[s]
									: nodes[cur].side_targets[s - nodes[cur].count];
			if ((target.value >> 12) != root_page)
				continue;
			bool dup = false;
			for (unsigned k = 0; k < count; ++k)
				if (nodes[k].pc.value == target.value) {
					dup = true;
					break;
				}
			if (dup)
				continue;
			bool is_ifunc = false;
			if (__atomic_load_n(&e->vm->pending_ifuncs, __ATOMIC_ACQUIRE) &&
				c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target.value, &is_ifunc) && is_ifunc)
				continue;
			size_t set = cache_index(e->jit, target.value);
			unsigned in_set = 0;
			for (unsigned m = 0; m < count; ++m)
				in_set += cache_index(e->jit, nodes[m].pc.value) == set;
			if (in_set >= e->jit->way_count || find(e, target))
				continue;
			c64_cfg_node nd = {.pc = target};
			c64_frozen req;
			if (c64_jit_freeze_discover(e, target, &req, &nd) != C64_OK ||
				!req.static_code || req.libc_thunk)
				continue;
			uint32_t ds = compute_dead_flags(e, &nd, &req, &nd, 1);
			req.key.flags |= (unsigned)nd.dead_edges * C64_DEAD_TAKEN | ds;
			fresh[count] = (c64_jit_block){0};
			c64_status ist;
			if (!try_translation(e, &req, &art, &fresh[count], C64_SHM, &ist, nullptr))
				continue;
			if (ist == C64_ERR_CAPACITY)
				goto done;
			fresh[count].unguarded = req.unguarded;
			nodes[count] = nd;
			++count;
		}
	}
done:
	*countp = count;
}

/* Lay out the frozen batch in guest-PC order and resolve its internal edges
	while writable. Publish cache entries only after the whole slab is RX. */
static c64_status batch(c64_engine *e, c64_guest_pc pc, unsigned limit, bool seed,
						c64_miss_reason root_reason, c64_jit_block **out) {
	if (limit > C64_CFG_LIMIT)
		limit = C64_CFG_LIMIT;
	c64_cfg_node nodes[C64_CFG_LIMIT];
	nodes[0] = (c64_cfg_node){.pc = pc};
	c64_frozen requests[C64_CFG_LIMIT];
	c64_status status[C64_CFG_LIMIT];
	c64_miss_reason reasons[C64_CFG_LIMIT];
	reasons[0] = root_reason;
	bool cached[C64_CFG_LIMIT];
	cached[0] = false;
	unsigned count = 1;
	for (unsigned i = 0; i < count; ++i) {
		c64_cfg_node *node = &nodes[i];
		/* The demand path has already missed this root in c64_jit_lookup. */
		c64_jit_block *existing = (i || seed) ? find_miss(e, node->pc, &reasons[i]) : nullptr;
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
				c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target.value, &is_ifunc) && is_ifunc)
				continue;
			unsigned k = 0;
			while (k < count && nodes[k].pc.value != target.value)
				++k;
			if (k == count) {
				size_t set = cache_index(e->jit, target.value);
				unsigned in_set = 0;
				for (unsigned m = 0; m < count; ++m)
					in_set += cache_index(e->jit, nodes[m].pc.value) == set;
				if (in_set < e->jit->way_count) {
					nodes[count] = (c64_cfg_node){.pc = target};
					cached[count] = false;
					++count;
				}
			}
		}
	}
	/* Only an immediate, installed successor can authorize dropping a
		recipe. A later edge can still miss or encounter a budget boundary. */
	uint32_t dead_sides[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		dead_sides[i] = 0;
		if (cached[i])
			continue;
		dead_sides[i] = compute_dead_flags(e, &nodes[i], &requests[i], nodes, count);
	}
	c64_jit_block fresh[C64_CFG_LIMIT];
	memset(fresh, 0, count * sizeof(fresh[0]));
	c64_status root_status = C64_OK;
	unsigned new_blocks = 0;
	for (unsigned i = 0; i < count; ++i)
		if (status[i] == C64_OK && !cached[i])
			++new_blocks;
	/* With userspace fence.i, a demand fill is cheap. Avoid installing
		untaken successors into private RX caches on short-lived or worker runs. */
	unsigned shm_cap = (!seed && limit == 1 && !e->jit->exact && !e->jit->region_diagnostics &&
						!e->jit->mesh_diagnostics && e->jit->use_shm && c64_shm_active() &&
						count == 1 && status[0] == C64_OK && !cached[0] &&
						requests[0].static_code && !requests[0].libc_thunk)
							? (c64_icache_fast() ? 1u : 8u)
							: 0u;
	e->jit->batching = true;
	e->jit->batch_cap = shm_cap ? shm_cap : (new_blocks ? new_blocks : 1u);
	unsigned order[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		unsigned pos = i;
		while (pos && nodes[order[pos - 1]].pc.value > nodes[i].pc.value) {
			order[pos] = order[pos - 1];
			--pos;
		}
		order[pos] = i;
	}
	c64_ticket *tickets[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		tickets[i] = nullptr;
		if (status[i] != C64_OK || cached[i])
			continue;
		c64_backend *be = e->jit->backend;
		bool in_bundle = can_import(&requests[i]) && c64_bundle_find(&be->bundle, nodes[i].pc.value).size;
		if (!in_bundle)
			requests[i].key.flags |=
				(unsigned)nodes[i].dead_edges * C64_DEAD_TAKEN | dead_sides[i];
		bool use_shm = requests[i].static_code && e->jit->use_shm && c64_shm_active();
		bool shared = e->jit->use_memo;
		if (!be->pool || requests[i].libc_thunk || in_bundle ||
			(requests[i].static_code && c64_pack_exists(&be->disk, &requests[i].key)) ||
			(use_shm && c64_shm_exists(&requests[i].key)) ||
			(shared && c64_memo_exists(&requests[i].key)))
			continue;
		++e->jit->stats.compile_requests;
		record_recompile_reason(e->jit, reasons[i], 1);
		status[i] = c64_submit(be->pool, &requests[i], i ? C64_P2 : C64_P0, &tickets[i]);
		if (!i && status[i] != C64_OK)
			root_status = status[i];
	}
	bool root_shm_hit = false;
	for (unsigned k = 0; k < count; ++k) {
		unsigned i = order[k];
		if (status[i] != C64_OK && (status[i] != C64_ERR_UNSUPPORTED || (!seed && i)))
			continue;
		if (cached[i])
			continue;
		bool hit = false;
		uint64_t before = e->jit->stats.compile_requests;
		c64_status st = compile_frozen(e, &requests[i], status[i], seed, &fresh[i], tickets[i],
										!i ? &hit : nullptr);
		record_recompile_reason(e->jit, reasons[i], e->jit->stats.compile_requests - before);
		if (!i) {
			root_status = st;
			root_shm_hit = hit;
		}
	}
	if (shm_cap > 1 && root_shm_hit && root_status == C64_OK && fresh[0].rx.base)
		shm_extend_batch(e, nodes, fresh, &count, shm_cap);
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
			if (!fresh[i].shared) {
				c64_fault_map_destroy(&fresh[i].faults);
				c64_unpublish(&fresh[i].rx);
			}
		} else if (fresh[i].rx.base || fresh[i].negative) {
			c64_jit_block *b = install_slot(e, &fresh[i]);
			if (!i && out)
				*out = b;
		} else if (!i && out)
			*out = find(e, pc);
	}
	if (st == C64_OK && root_status == C64_ERR_CAPACITY && limit > 1)
		return batch(e, pc, 1, seed, root_reason, out);
	return st == C64_OK ? root_status : st;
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

static bool try_shm_fast_pc(c64_engine *e, c64_guest_pc pc, c64_jit_block **out) {
	if (e->jit->exact || e->jit->region_diagnostics || e->jit->mesh_diagnostics ||
		!e->jit->use_shm || !c64_shm_active() || !c64_icache_fast() || (pc.value & 3u) != 0)
		return false;
	bool is_ifunc = false;
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, pc.value, &is_ifunc))
		return false;
	unsigned flags = e->jit->no_guard
						? (e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
						: e->jit->flags;
	c64_artifact art;
	uint64_t gen = 0;
	c64_cache_lookup lk = C64_CACHE_MISS;
	c64_vm_rdlock(e->vm);
	c64_page *p = c64_translate_page(e->vm, pc.value >> 12);
	if (p && p->static_code &&
		(p->permissions & (C64_PERM_READ | C64_PERM_EXEC | C64_PERM_WRITE)) ==
			(C64_PERM_READ | C64_PERM_EXEC)) {
		if (!__atomic_load_n(&p->translated, __ATOMIC_ACQUIRE))
			__atomic_store_n(&p->translated, true, __ATOMIC_SEQ_CST);
		const uint8_t *page_data = c64_page_data(e->vm, p);
		gen = c64_page_version(e->vm, p);
		lk = c64_shm_lookup_pc(pc.value, flags, C64_NATIVE_ABI, e->jit->exact, &e->jit->profile,
								page_data, &art);
	}
	c64_vm_rdunlock(e->vm);
	if (lk != C64_CACHE_HIT)
		return false;
	c64_frozen req;
	req.key.pc = pc;
	req.key.abi = C64_NATIVE_ABI;
	req.key.profile = e->jit->profile;
	req.key.image = e->jit->image;
	req.key.exact = e->jit->exact;
	req.key.count = art.key.count;
	req.key.flags = art.key.flags;
	memcpy(req.key.source, art.key.source, (size_t)art.key.count * sizeof(uint32_t));
	req.key.mapping_epoch = e->vm->mapping_epoch;
	req.key.generation = gen;
	req.static_code = true;
	req.unguarded = e->jit->no_guard;
	req.libc_thunk = 0;
	req.libc_thunk_mops = false;
	c64_jit_block fresh = {0};
	if (c64_shared_rx_eligible(e, &req, &art)) {
		c64_status sst = c64_shared_rx_publish(e, &req, &art, true, false, &fresh);
		if (sst == C64_OK) {
			c64_jit_block *installed = install_slot(e, &fresh);
			if (out)
				*out = installed;
			return true;
		}
		if (sst != C64_ERR_CAPACITY)
			return false;
	}
	e->jit->batching = true;
	e->jit->batch_cap = 1u;
	c64_status st = c64_install_result(e, &req, &art, &fresh, true);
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
	c64_jit_block *installed = install_slot(e, &fresh);
	if (out)
		*out = installed;
	return true;
}

c64_status c64_jit_lookup(c64_engine *e, c64_guest_pc pc, bool seed, c64_jit_block **out) {
	if (should_grow_cache(e->jit))
		grow_cache(e->jit);
	c64_chain_sync(e);
	c64_miss_reason reason = C64_MISS_COLD;
	c64_jit_block *b = find_miss(e, pc, &reason);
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
		c64_jit_block shared_blk = {0};
		if (gen && c64_shared_rx_lookup(e, pc, gen, e->jit->flags, &shared_blk)) {
			c64_jit_block *installed = install_slot(e, &shared_blk);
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
	c64_status st = batch(e, pc, limit, seed, reason, out);
	for (unsigned retry = 0; st == C64_ERR_FORMAT && retry < 2; ++retry) {
		c64_chain_sync(e);
		c64_miss_reason retry_reason = C64_MISS_COLD;
		c64_jit_block *b2 = find_miss(e, pc, &retry_reason);
		if (b2) {
			c64_chain_publish(e, b2);
			*out = b2;
			return C64_OK;
		}
		st = batch(e, pc, 1, seed, retry_reason, out);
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
	if (e->jit->shared)
		c64_shared_rx_invalidate_pc(e->jit->shared, pc);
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
	uint64_t before = e->jit->stats.compile_requests;
	c64_status cst = compile_frozen(e, &r, C64_OK, false, &fresh, nullptr, nullptr);
	record_recompile_reason(e->jit, C64_MISS_EPOCH, e->jit->stats.compile_requests - before);
	if (cst != C64_OK)
		return;
	fresh.unguarded = true;
	install_slot(e, &fresh);
}
c64_status c64_jit_seed(c64_engine *e) {
	return batch(e, e->context.pc, C64_CFG_LIMIT, true, C64_MISS_COLD, nullptr);
}

/* A new VM can reuse numeric page generations from an unrelated previous
	mutation, and dynamic libraries are not mapped until the guest loader runs.
	Advance rebind_epoch and incoming_epoch in O(1) without writing to j->blocks
	(avoiding thousands of CoW page faults after fork+execve); c64_chain_reactivate
	verifies each slab lazily on first execution in the new address space. */
static void rebind(c64_engine *e, c64_jit *j) {
	e->jit = j;
	if (j->shared) {
		c64_shared_rx_release(j->shared);
		j->shared = !j->exact ? c64_shared_rx_create() : nullptr;
		j->shared_icache_epoch = 0;
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
	}
	if (e->vm->mapping_epoch <= j->mapping_epoch)
		e->vm->mapping_epoch = j->mapping_epoch + 1;
	if (e->vm->mapping_epoch <= j->rebind_epoch)
		e->vm->mapping_epoch = j->rebind_epoch + 1;
	j->rebind_epoch = e->vm->mapping_epoch;
	++j->incoming_epoch;
	if (j->incoming)
		memset(j->incoming, 0, (size_t)j->set_count * C64_INCOMING_SCALE * sizeof(*j->incoming));
	j->pic_head = 0;
	j->pic_log_len = 0;
	if (j->table) {
		c64_chain_table_reset(j->table);
		memset(j->table_pages, 0, sizeof(j->table_pages));
	}
	if (j->negative_count || j->neg_overflow) {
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
	c64_hi_tlb_reset(j, UINT64_MAX, false);
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	bool async_sig = __atomic_load_n(&e->vm->async_signals, __ATOMIC_ACQUIRE);
	if (!j->exact && (j->open_budget || j->async_irq)) {
		j->async_irq = threaded || async_sig || j->keep_async_irq;
		j->open_budget = !j->async_irq;
	}
	bool fast_stores = !j->exact && (j->open_budget || j->async_irq || threaded);
	bool hi_va = !j->exact && __atomic_load_n(&e->vm->has_high_va, __ATOMIC_ACQUIRE);
	if (!threaded)
		c64_direct_open(e->vm, j->va_mode);
	j->flags = C64_CHAIN | j->isa | e->vm->direct.flags | (j->open_budget ? C64_OPEN_BUDGET : 0u) |
				(j->async_irq ? C64_ASYNC_IRQ : 0u) | (fast_stores ? C64_FAST_STORES : 0u) |
				(hi_va ? C64_HI_VA : 0u);
	j->mapping_epoch = e->vm->mapping_epoch;
	j->code_epoch = e->vm->code_epoch;
	j->exec_map_epoch = e->vm->exec_map_epoch;
	j->has_suspended = false;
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

void c64_jit_rebind_exec(c64_engine *e, c64_jit *j) {
	if (!e || !j)
		return;
	j->use_memo = false;
	j->keep_async_irq = false;
	if (j->backend) {
		c64_bundle_close(&j->backend->bundle);
		j->backend->bundle = (c64_bundle){0};
	}
	rebind(e, j);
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
