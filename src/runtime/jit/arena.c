#define _GNU_SOURCE
#include "core/host/linux/host.h"
#include "runtime/jit/arena.h"
#include "runtime/jit/shared_rx.h"
#include <stdlib.h>
#include <string.h>
#if C64_NATIVE
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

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

static const c64_fault_map *lookup_fault_in_bucket(const c64_jit *j, const c64_host_bucket *bk,
													uintptr_t pc) {
	size_t i = c64_jit_bucket_index(j, bk, pc + 1);
	if (!i)
		return nullptr;
	const c64_jit_block *b = c64_jit_bucket_block(j, bk->block_slots[i - 1]);
	return pc - (uintptr_t)b->rx.base < b->rx.size ? &b->faults : nullptr;
}

const c64_fault_map *c64_chain_fault_map(const c64_jit *j, uintptr_t pc) {
	if (pc == UINTPTR_MAX)
		return nullptr;
	size_t bi = find_arena_bucket(j, pc);
	if (bi != SIZE_MAX) {
		const c64_fault_map *m = lookup_fault_in_bucket(j, &j->buckets[bi], pc);
		if (m)
			return m;
	}
	if (j->bucket_count && j->buckets[0].start == 0) {
		const c64_fault_map *m = lookup_fault_in_bucket(j, &j->buckets[0], pc);
		if (m)
			return m;
	}
	return c64_shared_rx_fault_map(j->shared, pc);
}

void c64_chain_drop_rw_range(c64_jit *j, uintptr_t start, uintptr_t limit) {
	size_t bi = c64_jit_bucket_lower_bound(j, start);
	if (bi >= j->bucket_count)
		return;
	c64_host_bucket *bk = &j->buckets[bi];
	if (bk->start != start || bk->limit != limit)
		return;
	for (size_t i = 0; i < bk->count; ++i) {
		c64_executable *rx = &c64_jit_bucket_block(j, bk->block_slots[i])->rx;
		for (unsigned k = 0; k < rx->link_count; ++k) {
			c64_bound_link *l = &rx->links[k];
			if (!(l->meta & C64_LINK_HAS_RW))
				continue;
			if (l->meta & C64_LINK_PATCHED)
				c64_link_patch(j, l, nullptr);
			l->meta &= ~C64_LINK_HAS_RW;
		}
	}
}

c64_chain_entry *c64_chain_table_create(void) {
#if C64_NATIVE
	void *p = mmap(nullptr, RV_CHAIN_TOTAL_BYTES, PROT_READ | PROT_WRITE,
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
	if (madvise(table, RV_CHAIN_TOTAL_BYTES, MADV_DONTNEED) != 0)
		memset(table, 0, RV_CHAIN_TOTAL_BYTES);
#else
	memset(table, 0, RV_CHAIN_TOTAL_BYTES);
#endif
}
void c64_chain_table_clear_dirty(c64_chain_entry *table, uint64_t table_pages[RV_CHAIN_PAGE_WORDS]) {
	if (!table) {
		memset(table_pages, 0, RV_CHAIN_PAGE_WORDS * sizeof(*table_pages));
		return;
	}
	unsigned dirty = 0;
	for (unsigned w = 0; w < RV_CHAIN_PAGE_WORDS; ++w)
		dirty += (unsigned)__builtin_popcountll(table_pages[w]);
	if (!dirty)
		return;
	if (dirty > 384u) {
		/* Clear in-place via memset instead of MADV_DONTNEED so live threads
			avoid unmap_page_range + SMP TLB shootdowns + hundreds of immediate
			minor page faults when repopulating the active chain table. */
		memset(table, 0, RV_CHAIN_TOTAL_BYTES);
		memset(table_pages, 0, RV_CHAIN_PAGE_WORDS * sizeof(*table_pages));
		return;
	}
	uint8_t *tbytes = (uint8_t *)(void *)table;
	uint8_t *mbytes = (uint8_t *)(void *)rv_chain_meta(table);
	for (unsigned w = 0; w < RV_CHAIN_PAGE_WORDS; ++w) {
		uint64_t bits = table_pages[w];
		table_pages[w] = 0;
		while (bits) {
			unsigned b = (unsigned)__builtin_ctzll(bits);
			bits &= bits - 1u;
			size_t pg = (size_t)w * 64u + b;
			memset(tbytes + pg * 4096u, 0, 4096u);
			memset(mbytes + pg * 512u, 0, 512u);
		}
	}
}
void c64_chain_table_destroy(c64_chain_entry *table) {
#if C64_NATIVE
	if (table)
		munmap(table, RV_CHAIN_TOTAL_BYTES);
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
static pthread_mutex_t arena_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static c64_rx_arena *arena_pool[C64_ARENA_POOL_CAP];
static unsigned arena_pool_count;
static uint64_t arena_fork_generation;
static pthread_once_t arena_pool_exit_once = PTHREAD_ONCE_INIT;

static void arena_free_unmap(c64_rx_arena *a) {
	if (a->rw)
		munmap(a->rw, a->code_bytes);
	munmap(a->base, a->link_bytes + a->code_bytes);
	free(a);
}

static void arena_pool_drain(void) {
	(void)c64_arena_pool_trim(0);
}

static void arena_pool_register_exit(void) {
	(void)atexit(arena_pool_drain);
}

static bool arena_pool_push(c64_rx_arena *a) {
	/* Recycle intact dual-mapped memfd arenas on kernels with fast userspace
		I-cache ctx-switch support (Linux 6.10+) to avoid memfd munmap/mmap VA
		churn; skip on QEMU user-mode where munmap invalidates TCG TBs. */
	if (!a->rw || a->fork_generation != arena_fork_generation || !c64_icache_fast() ||
		c64_icache_syscall_blocked() || !c64_icache_patch_coherent())
		return false;
	if (__atomic_load_n(&arena_pool_count, __ATOMIC_RELAXED) >= C64_ARENA_POOL_CAP)
		return false;
	pthread_once(&arena_pool_exit_once, arena_pool_register_exit);
	unsigned dirty_cells = a->cells;
	a->owner = nullptr;
	a->prev = a->next = nullptr;
	a->used = a->cold_used = a->cold_hi_used = a->live_bytes = 0;
	a->cells = 0;
	a->references = 0;
	a->last_seen_epoch = 0;
	a->state = C64_ARENA_ACTIVE;
	a->huge_state = 0;
#ifdef MADV_REMOVE
	/* Drop physical shmem pages from idle pooled arenas in place while keeping
		the dual VA mapping intact to preserve stale-TLB immunity without holding
		up to C64_ARENA_POOL_CAP * 2.8 MiB of dead RSS. */
	(void)madvise(a->rw, a->code_bytes, MADV_REMOVE);
#endif
	if (dirty_cells) {
		size_t dirty_bytes = (size_t)dirty_cells * sizeof(c64_bound_link);
		if (dirty_bytes < 65536u || madvise(a->base, a->link_bytes, MADV_DONTNEED) != 0)
			memset(a->base, 0, dirty_bytes);
	}
	pthread_mutex_lock(&arena_pool_lock);
	unsigned count = __atomic_load_n(&arena_pool_count, __ATOMIC_RELAXED);
	bool stored = count < C64_ARENA_POOL_CAP;
	if (stored) {
		arena_pool[count] = a;
		__atomic_store_n(&arena_pool_count, count + 1u, __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&arena_pool_lock);
	return stored;
}

static c64_rx_arena *arena_pool_pop(size_t link_bytes, size_t code_bytes) {
	c64_rx_arena *a = nullptr;
	pthread_mutex_lock(&arena_pool_lock);
	unsigned count = __atomic_load_n(&arena_pool_count, __ATOMIC_RELAXED);
	for (unsigned i = count; i > 0; --i) {
		c64_rx_arena *cand = arena_pool[i - 1];
		if (cand->link_bytes == link_bytes && cand->code_bytes == code_bytes) {
			a = cand;
			--count;
			arena_pool[i - 1] = arena_pool[count];
			__atomic_store_n(&arena_pool_count, count, __ATOMIC_RELAXED);
			break;
		}
	}
	pthread_mutex_unlock(&arena_pool_lock);
	if (a)
		a->recycled = true;
	return a;
}

static void release_arena(c64_rx_arena *a) {
	if (!a || --a->references)
		return;
	c64_jit *j = a->owner;
	if (j) {
		if (a->id != C64_LINK_NO_ARENA && a->id < j->arena_slot_cap &&
			j->arena_slots && j->arena_slots[a->id] == a) {
			j->arena_slots[a->id] = nullptr;
			j->arena_slot_hint = a->id;
		}
		a->id = C64_LINK_NO_ARENA;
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
		if (a->rw && j->rw_arena_count)
			--j->rw_arena_count;
	}
	if (arena_pool_push(a))
		return;
	arena_free_unmap(a);
}

static bool arena_pinned(const c64_jit *j, const c64_rx_arena *a) {
	return a == j->arena || a == j->tier1_arena || (j->building && a == j->building->arena);
}

/* Zero-overhead Epoch + Probation-CLOCK Arena GC:
	1. Reclaim C64_ARENA_PROBATION arenas untouched for >= 2 epochs (proven cold).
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
	bool is_worker = j->is_worker;
	uint64_t avail = c64_host_memory_available();
	unsigned soft_min = is_worker ? 4u : 16u;
	unsigned soft_cap, hard_limit;
	if (is_worker) {
		if (avail >= (UINT64_C(8) << 30)) {
			soft_cap = 64u;
			hard_limit = 128u;
		} else if (avail >= (UINT64_C(4) << 30)) {
			soft_cap = 48u;
			hard_limit = 96u;
		} else if (avail >= (UINT64_C(2) << 30)) {
			soft_cap = 32u;
			hard_limit = 64u;
		} else {
			soft_cap = 12u;
			hard_limit = 24u;
		}
	} else {
		if (avail >= (UINT64_C(8) << 30)) {
			soft_cap = 384u;
			hard_limit = 512u;
		} else if (avail >= (UINT64_C(4) << 30)) {
			soft_cap = 256u;
			hard_limit = 384u;
		} else if (avail >= (UINT64_C(2) << 30)) {
			soft_cap = 192u;
			hard_limit = 256u;
		} else {
			soft_cap = 128u;
			hard_limit = 192u;
		}
	}
	if (hard_limit > j->arena_limit)
		hard_limit = j->arena_limit;
	if (soft_cap > hard_limit)
		soft_cap = hard_limit;

	/* Pass 1: reclaim proven-cold probation arenas. */
	for (c64_rx_arena *cur = j->arena_head; cur && j->arena_count > soft_min;) {
		c64_rx_arena *next = cur->next;
		if (!arena_pinned(j, cur) && cur->state == C64_ARENA_PROBATION &&
			(uint32_t)(epoch - cur->last_seen_epoch) >= 8u)
			c64_chain_discard_range(j, (uintptr_t)cur->rx, (uintptr_t)(cur->rx + cur->code_bytes));
		cur = next;
	}

	/* Pass 2: reclaim genuinely fragmented arenas (<25% of actual used bytes). */
	for (c64_rx_arena *cur = j->arena_head; cur && j->arena_count > soft_min;) {
		c64_rx_arena *next = cur->next;
		size_t alloc_bytes = cur->used + cur->cold_used + cur->cold_hi_used;
		if (!arena_pinned(j, cur) && alloc_bytes > 0 && cur->live_bytes * 4u < alloc_bytes)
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
			if (!arena_pinned(j, cur) && cur->state == C64_ARENA_SEALED &&
				(uint32_t)(epoch - cur->last_seen_epoch) >= 4u) {
				cur->state = C64_ARENA_PROBATION;
				cur->last_seen_epoch = epoch;
				c64_chain_probation_range(j, (uintptr_t)cur->rx,
											(uintptr_t)(cur->rx + cur->code_bytes));
				++demoted;
			}
		}
	}

	/* Pass 4: hard-cap fallback preferring probation, then oldest/sparsest. */
	while (j->arena_count >= hard_limit) {
		c64_rx_arena *victim = nullptr;
		uint64_t best_score = UINT64_MAX;
		for (c64_rx_arena *cur = j->arena_head; cur; cur = cur->next) {
			if (arena_pinned(j, cur))
				continue;
			uint32_t age = epoch - cur->last_seen_epoch;
			uint64_t score = (uint64_t)cur->live_bytes / (uint64_t)(1u + age);
			if (cur->state == C64_ARENA_PROBATION)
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
	/* Release writable code aliases in batches on older sealed arenas (keeping
		the 4 most recent arenas writable for +/-1 MiB direct jump patching) to
		enforce stricter W^X while avoiding per-arena multi-core TLB shootdowns
		and preserving arena-pool recyclability for short-lived worker threads. */
	if (j->rw_arena_count > C64_ARENA_RW_BATCH_LIMIT) {
		unsigned keep = 0;
		c64_rx_arena *cutoff = j->arena_tail;
		while (cutoff && keep < C64_ARENA_RW_KEEP) {
			cutoff = cutoff->prev;
			++keep;
		}
		bool drop_rw = false;
		for (c64_rx_arena *cur = cutoff; cur; cur = cur->prev) {
			if (arena_pinned(j, cur) || !cur->rw)
				continue;
			c64_chain_drop_rw_range(j, (uintptr_t)cur->rx,
									(uintptr_t)(cur->rx + cur->code_bytes));
			drop_rw = true;
		}
		if (drop_rw) {
			if (j->icache_dirty && !c64_icache_flush_thread())
				j->icache_dirty = false;
			for (c64_rx_arena *cur = cutoff; cur; cur = cur->prev) {
				if (!arena_pinned(j, cur) && cur->rw) {
					munmap(cur->rw, cur->code_bytes);
					cur->rw = nullptr;
					if (j->rw_arena_count)
						--j->rw_arena_count;
				}
			}
		}
	}
}

static uint16_t alloc_arena_slot(c64_jit *j, c64_rx_arena *a) {
	if (!j || !j->arena_slots || !j->arena_slot_cap)
		return C64_LINK_NO_ARENA;
	unsigned cap = j->arena_slot_cap;
	unsigned start = j->arena_slot_hint < cap ? j->arena_slot_hint : 0;
	for (unsigned k = 0; k < cap; ++k) {
		unsigned idx = (start + k) % cap;
		if (!j->arena_slots[idx]) {
			j->arena_slots[idx] = a;
			j->arena_slot_hint = (idx + 1u) % cap;
			return (uint16_t)idx;
		}
	}
	return C64_LINK_NO_ARENA;
}

static c64_rx_arena *new_arena(c64_jit *j) {
	evict_arenas(j);
	if (j && j->arena_slots && j->arena_count >= j->arena_slot_cap)
		return nullptr;
	bool is_worker = j && j->is_worker;
	bool large_worker = is_worker && j->arena_count >= 2u;
	size_t link_bytes = is_worker ? (large_worker ? C64_THREAD_ARENA_LARGE_LINK_BYTES : C64_THREAD_ARENA_LINK_BYTES)
								: C64_ARENA_LINK_BYTES;
	size_t code_bytes = is_worker ? (large_worker ? C64_THREAD_ARENA_LARGE_CODE_BYTES : C64_THREAD_ARENA_CODE_BYTES)
								: C64_ARENA_CODE_BYTES;
	c64_rx_arena *a = arena_pool_pop(link_bytes, code_bytes);
	if (!a) {
		uint8_t *base = nullptr, *rx = nullptr, *rw = nullptr;
		if (!c64_rx_mem_dual_alloc(link_bytes, code_bytes, &base, &rx, &rw))
			return nullptr;
		a = calloc(1, sizeof(*a));
		if (!a) {
			c64_rx_mem_unmap(rw, code_bytes);
			c64_rx_mem_unmap(base, link_bytes + code_bytes);
			return nullptr;
		}
		a->fork_generation = arena_fork_generation;
		a->base = base;
		a->rx = rx;
		a->rw = rw;
		a->link_bytes = link_bytes;
		a->code_bytes = code_bytes;
		if (code_bytes > (1024u << 10)) {
			static _Atomic unsigned color_seq;
			unsigned color = __atomic_fetch_add(&color_seq, 1u, __ATOMIC_RELAXED) & 7u;
			a->hot_off = (512u << 10) + ((size_t)color << 12);
			a->hot_limit = 1536u << 10;
		} else {
			a->hot_off = 0;
			a->hot_limit = 0;
		}
		a->max_cells = (unsigned)(link_bytes / sizeof(c64_bound_link));
	}
	a->id = C64_LINK_NO_ARENA;
	if (j) {
		a->id = alloc_arena_slot(j, a);
		if (a->id == C64_LINK_NO_ARENA) {
			if (!arena_pool_push(a))
				arena_free_unmap(a);
			return nullptr;
		}
	}
	a->owner = j;
	a->prev = a->next = nullptr;
	a->references = 1;
	a->last_seen_epoch = j ? j->gc_epoch : 0;
	a->state = C64_ARENA_ACTIVE;
	if (j) {
		a->prev = j->arena_tail;
		if (j->arena_tail)
			j->arena_tail->next = a;
		else
			j->arena_head = a;
		j->arena_tail = a;
		++j->arena_count;
		++j->rw_arena_count;
	}
	return a;
}

c64_rx_slab *c64_arena_new_slab(c64_jit *j, size_t need_code, unsigned need_links, bool tier1) {
	c64_rx_arena **slot = tier1 ? &j->tier1_arena : &j->arena;
	c64_rx_arena *a = *slot;
	size_t huge_thresh = j->arena_count >= 2u ? (32u << 10) : (128u << 10);
	if (a && (c64_arena_hot_avail(a) < need_code ||
				(a->hot_off && c64_arena_cold_avail(a) < 16384u) ||
				a->max_cells - a->cells < need_links)) {
		if (a->huge_state < 2u && a->code_bytes >= (2u << 20) &&
			(a->used + a->cold_used) >= huge_thresh) {
			a->huge_state = 2u;
			if (c64_rx_mem_collapse_huge(a->rx, a->code_bytes))
				j->icache_dirty = true;
		}
		a->state = C64_ARENA_SEALED;
		a->last_seen_epoch = j->gc_epoch;
		release_arena(a);
		*slot = a = nullptr;
	}
	if (!a) {
		a = new_arena(j);
		if (!a)
			return nullptr;
		*slot = a;
	} else if (a->huge_state == 0 && a->code_bytes >= (2u << 20) &&
				(a->used + a->cold_used) >= huge_thresh) {
		if (c64_rx_mem_collapse_huge(a->rx, a->code_bytes)) {
			a->huge_state = 2u;
			j->icache_dirty = true;
		} else {
			a->huge_state = 1u;
		}
	}
	c64_rx_slab *s = calloc(1, sizeof(*s));
	if (!s)
		return nullptr;
	s->arena = a;
	++a->references;
	s->start_off = a->hot_off + a->used;
	s->code_start = (uintptr_t)(a->rx + s->start_off);
	s->references = 1;
	return s;
}

c64_rx_slab *c64_slab_alloc_single(bool batch, unsigned batch_cap, size_t bytes) {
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

void c64_slab_release(c64_rx_slab *s) {
	if (--s->references)
		return;
	while (s->faults) {
		c64_fault_chunk *chunk = s->faults;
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


#endif

c64_fault_table *c64_slab_fault_table(c64_rx_slab *slab, unsigned count) {
#if C64_NATIVE
	if (!slab || count > C64_FAULTS)
		return nullptr;
	size_t need = sizeof(c64_fault_table) + (size_t)count * sizeof(c64_fault_state);
	c64_fault_chunk *chunk = slab->faults;
	if (!chunk || chunk->capacity - chunk->used < need) {
		size_t min_cap = slab->batched
							? (sizeof(c64_fault_table) +
								(size_t)C64_FAULT_BATCH_MIN * sizeof(c64_fault_state))
							: need;
		size_t cap = need > min_cap ? need : min_cap;
		chunk = malloc(sizeof(*chunk) + cap);
		if (!chunk)
			return nullptr;
		chunk->used = 0;
		chunk->capacity = cap;
		chunk->next = slab->faults;
		slab->faults = chunk;
	}
	c64_fault_table *table = (c64_fault_table *)(void *)(chunk->data + chunk->used);
	chunk->used += need;
	return table;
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

bool c64_slab_is_single(const c64_rx_slab *slab) {
#if C64_NATIVE
	return !slab || slab->references <= 1;
#else
	(void)slab;
	return true;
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
	if (a->state == C64_ARENA_PROBATION)
		a->state = C64_ARENA_SEALED;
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
		if (j->tier1_arena) {
			release_arena(j->tier1_arena);
			j->tier1_arena = nullptr;
		}
	}
#else
	(void)j;
#endif
}

void c64_jit_pool_prefork(void) {
#if C64_NATIVE
	pthread_mutex_lock(&arena_pool_lock);
#endif
}

void c64_jit_pool_postfork(bool child) {
#if C64_NATIVE
	pthread_mutex_unlock(&arena_pool_lock);
	if (child) {
		/* Other threads' arenas and free pool entries still alias the
			parent's memfds. Never recycle either for child translations. */
		++arena_fork_generation;
		arena_pool_drain();
	}
#else
	(void)child;
#endif
}

void c64_arena_pool_stats(size_t *count, size_t *bytes) {
#if C64_NATIVE
	size_t n = 0, total = 0;
	pthread_mutex_lock(&arena_pool_lock);
	unsigned n_pool = __atomic_load_n(&arena_pool_count, __ATOMIC_RELAXED);
	n = n_pool;
	for (unsigned i = 0; i < n_pool; ++i)
		total += arena_pool[i]->link_bytes + arena_pool[i]->code_bytes;
	pthread_mutex_unlock(&arena_pool_lock);
	if (count)
		*count = n;
	if (bytes)
		*bytes = total;
#else
	if (count)
		*count = 0;
	if (bytes)
		*bytes = 0;
#endif
}

size_t c64_arena_pool_trim(unsigned keep) {
#if C64_NATIVE
	c64_rx_arena *local[C64_ARENA_POOL_CAP];
	unsigned n = 0;
	pthread_mutex_lock(&arena_pool_lock);
	unsigned count = __atomic_load_n(&arena_pool_count, __ATOMIC_RELAXED);
	while (count > keep)
		local[n++] = arena_pool[--count];
	__atomic_store_n(&arena_pool_count, count, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&arena_pool_lock);
	size_t freed = 0;
	for (unsigned i = 0; i < n; ++i) {
		freed += local[i]->link_bytes + local[i]->code_bytes;
		arena_free_unmap(local[i]);
	}
	return freed;
#else
	(void)keep;
	return 0;
#endif
}

size_t c64_jit_arena_bytes(const c64_jit *j) {
#if C64_NATIVE
	if (!j)
		return 0;
	size_t total = 0;
	for (const c64_rx_arena *a = j->arena_head; a; a = a->next)
		total += a->link_bytes + a->code_bytes;
	return total;
#else
	(void)j;
	return 0;
#endif
}

/* Seal and make all existing RX arenas read-only before fork() so the child
	can safely retain inherited CoW block/chain tables and RX mappings without
	either process ever writing to a shared arena memfd. */
void c64_jit_arena_prefork(c64_jit *j) {
#if C64_NATIVE
	if (!j)
		return;
	bool has_rw = j->arena != nullptr || j->tier1_arena != nullptr;
	for (c64_rx_arena *a = j->arena_head; !has_rw && a; a = a->next)
		if (a->rw)
			has_rw = true;
	if (!has_rw)
		return;
	for (size_t bi = 0; bi < j->bucket_count; ++bi) {
		c64_host_bucket *bk = &j->buckets[bi];
		for (size_t i = 0; i < bk->count; ++i) {
			c64_executable *rx = &c64_jit_bucket_block(j, bk->block_slots[i])->rx;
			for (unsigned k = 0; k < rx->link_count; ++k) {
				c64_bound_link *l = &rx->links[k];
				if (!(l->meta & C64_LINK_HAS_RW))
					continue;
				if (l->meta & C64_LINK_PATCHED)
					c64_link_patch(j, l, nullptr);
				l->meta &= ~C64_LINK_HAS_RW;
			}
		}
	}
	for (c64_rx_arena *a = j->arena_head; a; a = a->next)
		if (a->rw)
			(void)c64_icache_flush_global(a->rx, a->rx + a->code_bytes);
	j->icache_dirty = false;
	if (j->arena) {
		j->arena->state = C64_ARENA_SEALED;
		j->arena->last_seen_epoch = j->gc_epoch;
		release_arena(j->arena);
		j->arena = nullptr;
	}
	if (j->tier1_arena) {
		j->tier1_arena->state = C64_ARENA_SEALED;
		j->tier1_arena->last_seen_epoch = j->gc_epoch;
		release_arena(j->tier1_arena);
		j->tier1_arena = nullptr;
	}
	for (c64_rx_arena *a = j->arena_head; a; a = a->next) {
		if (a->rw) {
			munmap(a->rw, a->code_bytes);
			a->rw = nullptr;
			if (j->rw_arena_count)
				--j->rw_arena_count;
		}
	}
#else
	(void)j;
#endif
}

