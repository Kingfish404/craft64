#define _GNU_SOURCE
#include "runtime/jit/shared_rx_internal.h"
#include "core/host/linux/rx_mem.h"
#include <string.h>

bool c64_shared_rx_source(c64_shared_rx *srx, uint64_t pc, unsigned flags, c64_jit_block *out) {
#if C64_NATIVE
	if (!srx || !out)
		return false;
	c64_mutex_lock(&srx->lock);
	c64_shared_block *sb = c64_shared_find_pc_locked(srx, pc, flags, true);
	if (!sb)
		sb = c64_shared_find_pc_locked(srx, pc, flags, false);
	if (sb) {
		*out = (c64_jit_block){
			.key = sb->key,
			.rx = {.base = sb->rx.base,
					.cold_base = sb->rx.cold_base,
					.size = sb->rx.size,
					.cold_size = sb->rx.cold_size},
			.faults = sb->faults,
			.kills_flags = sb->kills_flags,
			.unguarded = sb->unguarded,
			.baseline = sb->baseline,
			.shared = true,
		};
		out->key.page2_delta = sb->page2_delta;
		c64_mutex_unlock(&srx->lock);
		return true;
	}
	c64_mutex_unlock(&srx->lock);
	return false;
#else
	(void)srx;
	(void)pc;
	(void)flags;
	(void)out;
	return false;
#endif
}

uint64_t c64_shared_rx_inval_epoch(const c64_shared_rx *srx) {
#if C64_NATIVE
	return srx ? __atomic_load_n(&srx->inval_epoch, __ATOMIC_ACQUIRE) : 0;
#else
	(void)srx;
	return 0;
#endif
}

#if C64_NATIVE
static bool shared_sync_verify_locked(c64_shared_rx *srx, c64_vm *vm, size_t na,
									bool *unpatched_any) C64_REQUIRES(srx->lock) {
	bool any_hit = false;
	c64_vm_rdlock(vm);
	for (size_t ai = 0; ai < na; ++ai) {
		c64_shared_arena *sa = srx->arenas[ai];
		if (!sa)
			continue;
		size_t nb = __atomic_load_n(&sa->block_count, __ATOMIC_RELAXED);
		for (size_t bi = 0; bi < nb; ++bi) {
			c64_shared_block *sb = sa->blocks[bi];
			if (!sb || (sb->dead && !sb->superseded))
				continue;
			uint64_t bpg = sb->key.pc.value / C64_PAGE_SIZE;
			const c64_page *p = c64_translate_page(vm, bpg);
			bool valid = p && p->static_code && !(p->permissions & C64_PERM_WRITE) &&
						__atomic_load_n(&p->translated, __ATOMIC_ACQUIRE) &&
						__atomic_load_n(&p->generation, __ATOMIC_ACQUIRE) == sb->key.generation;
			if (valid && sb->page2_delta) {
				uint64_t bpg2 = (uint64_t)((int64_t)bpg + sb->page2_delta);
				const c64_page *p2 = c64_translate_page(vm, bpg2);
				valid = p2 && p2->static_code && !(p2->permissions & C64_PERM_WRITE) &&
						__atomic_load_n(&p2->translated, __ATOMIC_ACQUIRE) && sb->page2_gen &&
						__atomic_load_n(&p2->generation, __ATOMIC_ACQUIRE) == sb->page2_gen;
			}
			if (!valid) {
				c64_shared_unlink_block_locked(srx, sb, unpatched_any);
				sb->superseded = false;
				any_hit = true;
			}
		}
	}
	c64_vm_rdunlock(vm);
	return any_hit;
}
#endif

void c64_shared_rx_sync(c64_shared_rx *srx, c64_vm *vm) {
#if C64_NATIVE
	if (!srx || !vm)
		return;
	uint64_t vm_code = __atomic_load_n(&vm->static_code_epoch, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&srx->code_epoch, __ATOMIC_ACQUIRE) >= vm_code)
		return;
	c64_mutex_lock(&srx->lock);
	vm_code = __atomic_load_n(&vm->static_code_epoch, __ATOMIC_ACQUIRE);
	if (srx->code_epoch >= vm_code) {
		c64_mutex_unlock(&srx->lock);
		return;
	}
	size_t na = __atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED);
	if (!srx->total_blocks || !na) {
		__atomic_store_n(&srx->code_epoch, vm_code, __ATOMIC_RELEASE);
		c64_mutex_unlock(&srx->lock);
		return;
	}
	bool surgical = vm_code > srx->code_epoch && vm_code - srx->code_epoch <= C64_STATIC_INVAL_SLOTS;
	uint64_t firsts[C64_STATIC_INVAL_SLOTS];
	uint64_t lasts[C64_STATIC_INVAL_SLOTS];
	unsigned nrange = 0;
	if (surgical) {
		uint64_t delta = vm_code - srx->code_epoch;
		for (uint64_t i = 0; i < delta; ++i) {
			uint64_t ep = srx->code_epoch + i + 1u;
			const c64_code_inval *s = &vm->static_code_inval[ep & (C64_STATIC_INVAL_SLOTS - 1u)];
			uint64_t before = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
			uint64_t f = __atomic_load_n(&s->first, __ATOMIC_RELAXED);
			uint64_t l = __atomic_load_n(&s->last, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			uint64_t after = __atomic_load_n(&s->epoch, __ATOMIC_RELAXED);
			if (before != ep || after != ep || l == UINT64_MAX || f > l) {
				surgical = false;
				break;
			}
			firsts[nrange] = f;
			lasts[nrange] = l;
			++nrange;
		}
	}
	bool any_hit = false, unpatched_any = false;
	if (!surgical) {
		any_hit = shared_sync_verify_locked(srx, vm, na, &unpatched_any);
	} else {
		for (size_t ai = 0; ai < na; ++ai) {
			c64_shared_arena *sa = srx->arenas[ai];
			if (!sa)
				continue;
			bool overlap = false;
			for (unsigned r = 0; r < nrange; ++r) {
				if (c64_shared_arena_maybe_has_range(sa, firsts[r], lasts[r])) {
					overlap = true;
					break;
				}
			}
			if (!overlap)
				continue;
			size_t nb = __atomic_load_n(&sa->block_count, __ATOMIC_RELAXED);
			for (size_t bi = 0; bi < nb; ++bi) {
				c64_shared_block *sb = sa->blocks[bi];
				if (!sb || (sb->dead && !sb->superseded))
					continue;
				bool hit = false;
				uint64_t bpg = sb->key.pc.value / C64_PAGE_SIZE;
				uint64_t bpg2 = sb->page2_delta ? (uint64_t)((int64_t)bpg + sb->page2_delta) : bpg;
				for (unsigned r = 0; r < nrange; ++r) {
					if ((bpg >= firsts[r] && bpg <= lasts[r]) ||
						(sb->page2_delta && bpg2 >= firsts[r] && bpg2 <= lasts[r])) {
						hit = true;
						break;
					}
				}
				if (hit) {
					c64_shared_unlink_block_locked(srx, sb, &unpatched_any);
					sb->superseded = false;
					any_hit = true;
				}
			}
		}
	}
	if (unpatched_any || srx->unpatch_dirty) {
		if (c64_icache_flush_global(nullptr, nullptr) == 0)
			srx->unpatch_dirty = false;
	}
	if (any_hit)
		__atomic_fetch_add(&srx->inval_epoch, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&srx->code_epoch, vm_code, __ATOMIC_RELEASE);
	c64_mutex_unlock(&srx->lock);
#else
	(void)srx;
	(void)vm;
#endif
}

void c64_shared_rx_invalidate_pc(c64_shared_rx *srx, uint64_t pc) {
#if C64_NATIVE
	if (!srx)
		return;
	c64_mutex_lock(&srx->lock);
	bool unpatched_any = false;
	/* Guard demotion replaces a still-sound guarded translation with an
		unguarded one at the same guest PC. Unlink shared callers so future
		links bind to the unguarded block, without bumping inval_epoch. */
	if (srx->pc_buckets) {
		for (c64_shared_block *sb = srx->pc_buckets[shared_pc_bucket(pc)]; sb; sb = sb->pc_next) {
			if (!sb->dead && !sb->unguarded && sb->key.pc.value == pc) {
				sb->superseded = true;
				c64_shared_unlink_block_locked(srx, sb, &unpatched_any);
			}
		}
	}
	if (unpatched_any)
		srx->unpatch_dirty = true;
	c64_mutex_unlock(&srx->lock);
#else
	(void)srx;
	(void)pc;
#endif
}

#if C64_NATIVE
bool c64_shared_rx_fill_pic(c64_shared_rx *srx, uint64_t source_pc, unsigned flags,
							uint64_t target_pc, bool finalize) {
	if (!srx || !source_pc || !target_pc || (target_pc & 3u))
		return true;
	bool done = false;
	c64_mutex_lock(&srx->lock);
	c64_shared_block *sb = c64_shared_find_pc_locked(srx, source_pc, flags, true);
	c64_shared_block *tb = c64_shared_find_pc_locked(srx, target_pc, flags, true);
	if (sb && tb && tb->epoch > srx->flushed_epoch)
		c64_shared_flush_pending_locked(srx);
	if (sb && tb && !sb->dead && !tb->dead && tb->epoch <= srx->flushed_epoch && srx->incoming) {
		/* Avoid duplicating an already-cached target across polymorphic slots. */
		bool already = false;
		for (unsigned i = 0; i < sb->rx.link_count; ++i) {
			c64_bound_link *l = &sb->rx.links[i];
			if ((l->meta & C64_LINK_IS_PIC) && l->pc == target_pc && l->entry == tb->rx.base) {
				already = true;
				done = true;
				break;
			}
		}
		if (!already) {
			for (unsigned i = 0; i < sb->rx.link_count; ++i) {
				c64_bound_link *l = &sb->rx.links[i];
				if (!(l->meta & C64_LINK_IS_PIC) || l->pc != 1u || l->arena_id == C64_LINK_NO_ARENA)
					continue;
				c64_shared_arena *sa = srx->arenas[l->arena_id];
				if (!sa)
					continue;
				__atomic_store_n(&l->entry, tb->rx.base, __ATOMIC_RELAXED);
				__atomic_thread_fence(__ATOMIC_RELEASE);
				__atomic_store_n(&l->pc, target_pc, __ATOMIC_RELAXED);
				uint32_t bi = (uint32_t)shared_inc_bucket(target_pc);
				uint32_t ref = shared_link_ref(sa, l);
				uint32_t old = srx->incoming[bi];
				l->prev_ref = C64_LINK_PREV_HEAD | bi;
				l->next_ref = old;
				if (old)
					shared_link_ptr(srx, old)->prev_ref = ref;
				srx->incoming[bi] = ref;
				done = true;
				break;
			}
		}
	} else if (finalize && sb && !sb->dead) {
		for (unsigned i = 0; i < sb->rx.link_count; ++i) {
			c64_bound_link *l = &sb->rx.links[i];
			if ((l->meta & C64_LINK_IS_PIC) && l->pc == 1u)
				__atomic_store_n(&l->pc, 0u, __ATOMIC_RELEASE);
		}
		done = true;
	} else if (!sb || sb->dead) {
		done = true;
	}
	c64_mutex_unlock(&srx->lock);
	return done;
}

void c64_shared_rx_flush_global(c64_shared_rx *srx) {
	if (!srx)
		return;
	c64_mutex_lock(&srx->lock);
	c64_shared_flush_pending_locked(srx);
	c64_mutex_unlock(&srx->lock);
}

bool c64_shared_rx_has_pending(const c64_shared_rx *srx) {
	return srx && __atomic_load_n(&srx->pending_count, __ATOMIC_ACQUIRE) != 0;
}

void c64_shared_rx_flush_pending(c64_shared_rx *srx) {
	if (!srx || __atomic_load_n(&srx->pending_count, __ATOMIC_ACQUIRE) == 0)
		return;
	static thread_local unsigned local_polls;
	if ((++local_polls & 63u) != 0u)
		return;
	if (__atomic_add_fetch(&srx->pending_polls, 64u, __ATOMIC_RELAXED) < C64_SHARED_PENDING_POLLS)
		return;
	c64_mutex_lock(&srx->lock);
	if (__atomic_load_n(&srx->pending_count, __ATOMIC_RELAXED) != 0 &&
		__atomic_load_n(&srx->pending_polls, __ATOMIC_RELAXED) >= C64_SHARED_PENDING_POLLS)
		c64_shared_flush_pending_locked(srx);
	c64_mutex_unlock(&srx->lock);
}

void c64_shared_rx_prefork(c64_shared_rx *srx) {
	if (!srx)
		return;
	c64_mutex_lock(&srx->lock);
	c64_shared_flush_pending_locked(srx);
	bool unpatched_any = false;
	size_t na = __atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED);
	for (size_t ai = 0; ai < na; ++ai) {
		c64_shared_arena *sa = srx->arenas[ai];
		if (!sa || !sa->rw)
			continue;
		size_t nb = __atomic_load_n(&sa->block_count, __ATOMIC_RELAXED);
		for (size_t bi = 0; bi < nb; ++bi) {
			c64_shared_block *sb = sa->blocks[bi];
			if (!sb)
				continue;
			for (unsigned k = 0; k < sb->rx.link_count; ++k) {
				c64_bound_link *l = &sb->rx.links[k];
				if ((l->meta & C64_LINK_PATCHED) && (l->meta & C64_LINK_HAS_RW)) {
					uint32_t *jump_rw = (uint32_t *)(void *)(sa->rw + l->jump_off);
					__atomic_store_n(jump_rw, l->orig_word, __ATOMIC_RELEASE);
					l->meta &= ~C64_LINK_PATCHED;
					unpatched_any = true;
				}
				l->meta &= ~C64_LINK_HAS_RW;
			}
		}
		c64_rx_mem_unmap(sa->rw, sa->code_bytes);
		sa->rw = nullptr;
	}
	if (unpatched_any || srx->unpatch_dirty) {
		if (c64_icache_flush_global(nullptr, nullptr) == 0)
			srx->unpatch_dirty = false;
	}
	srx->active_arena = nullptr;
	srx->hot_arena = nullptr;
	c64_mutex_unlock(&srx->lock);
}

void c64_shared_rx_fork_child_keep(c64_shared_rx *srx) {
	if (!srx)
		return;
	pthread_mutex_init(&srx->lock, nullptr);
	c64_mutex_sole_owner(&srx->lock);
	srx->active_arena = nullptr;
	srx->hot_arena = nullptr;
	srx->pending_count = 0;
	srx->unpatch_dirty = false;
}

bool c64_shared_rx_reset_if_empty(c64_shared_rx *srx) {
	if (!srx)
		return true;
	if (__atomic_load_n(&srx->refs, __ATOMIC_ACQUIRE) != 1u ||
		__atomic_load_n(&srx->arena_count, __ATOMIC_ACQUIRE) != 0)
		return false;
	c64_mutex_lock(&srx->lock);
	bool empty = __atomic_load_n(&srx->refs, __ATOMIC_RELAXED) == 1u &&
				__atomic_load_n(&srx->arena_count, __ATOMIC_RELAXED) == 0 &&
				srx->total_blocks == 0 && srx->pending_count == 0;
	if (empty) {
		srx->publish_epoch = 0;
		srx->flushed_epoch = 0;
		srx->unpatch_dirty = false;
		__atomic_store_n(&srx->full, false, __ATOMIC_RELAXED);
		__atomic_store_n(&srx->code_epoch, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&srx->inval_epoch, 0, __ATOMIC_RELEASE);
	}
	c64_mutex_unlock(&srx->lock);
	return empty;
}

size_t c64_shared_rx_bytes(const c64_shared_rx *srx) {
	return srx ? __atomic_load_n(&srx->total_bytes, __ATOMIC_RELAXED) : 0;
}
#else
bool c64_shared_rx_fill_pic(c64_shared_rx *srx, uint64_t s, unsigned f, uint64_t t, bool fin) {
	(void)srx;
	(void)s;
	(void)f;
	(void)t;
	(void)fin;
	return true;
}
void c64_shared_rx_flush_global(c64_shared_rx *srx) { (void)srx; }
bool c64_shared_rx_has_pending(const c64_shared_rx *srx) {
	(void)srx;
	return false;
}
void c64_shared_rx_flush_pending(c64_shared_rx *srx) { (void)srx; }
void c64_shared_rx_prefork(c64_shared_rx *srx) { (void)srx; }
void c64_shared_rx_fork_child_keep(c64_shared_rx *srx) { (void)srx; }
bool c64_shared_rx_reset_if_empty(c64_shared_rx *srx) {
	(void)srx;
	return true;
}
size_t c64_shared_rx_bytes(const c64_shared_rx *srx) {
	(void)srx;
	return 0;
}
#endif
