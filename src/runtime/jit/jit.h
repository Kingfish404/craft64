#ifndef C64_JIT_FRONTEND_H
#define C64_JIT_FRONTEND_H
#include "core/abi/jit_layout.h"
#include "runtime/state/session.h"
#include "compile/pipeline/pipeline.h"
#include "core/abi/rv64_abi.h"
#include "runtime/jit/stats.h"

enum {
	C64_JIT_BATCH = 1,
	C64_THREAD_JIT_BATCH = 1,
	C64_CACHE_INIT_SETS = 512,
	C64_CACHE_SETS = 16384,
	C64_CACHE_WAYS = 8,
	C64_UNGUARD_SET_BITS = 9,
	C64_UNGUARD_WAYS = 8,
	C64_THREAD_CACHE_SETS = 1024,
	C64_THREAD_CACHE_WAYS = 8,
	C64_INCOMING_SCALE = 4,
	C64_ARENA_LIMIT = 1024,
	C64_THREAD_ARENA_LIMIT = 32
};
typedef struct {
	c64_guest_pc pc;
	uint64_t mapping_epoch, generation;
	uint64_t source_hash;
	uint32_t flags;
	uint16_t count;
	int16_t page2_delta;
} c64_block_meta;
static inline uint64_t c64_source_hash_words(const uint32_t *words, uint32_t count) {
	uint64_t h = UINT64_C(14695981039346656037);
	for (uint32_t i = 0; i < count; ++i) {
		h ^= words[i];
		h *= UINT64_C(1099511628211);
	}
	return h;
}
static inline c64_block_meta c64_block_meta_from_key(const c64_block_key *k) {
	return (c64_block_meta){
		.pc = k->pc,
		.mapping_epoch = k->mapping_epoch,
		.generation = k->generation,
		.source_hash = c64_source_hash_words(k->source, k->count),
		.flags = k->flags,
		.count = (uint16_t)k->count,
		.page2_delta = 0,
	};
}
typedef struct {
	c64_block_meta key;
	c64_executable rx;
	c64_fault_map faults;
	uint32_t incoming_epoch;
	uint16_t libc_thunk : 15;
	uint16_t baseline : 1;
	bool depends_on_plt_got; /* The target can change even if the stub bytes remain identical. */
	uint8_t guard_fails : 2;
	bool negative : 1;
	bool helper : 1;
	bool kills_flags : 1;
	bool unguarded : 1;
	bool published : 1;
	bool shared : 1;
} c64_jit_block;
static_assert(sizeof(c64_jit_block) == 112 || sizeof(void *) != 8);
#define C64_LINK_NEEDS_FLAGS (UINT32_C(1) << 26)
#define C64_LINK_PATCHED (UINT32_C(1) << 27)
#define C64_LINK_IS_PIC (UINT32_C(1) << 28)
#define C64_LINK_HAS_RW (UINT32_C(1) << 29)
#define C64_LINK_IS_CALL (UINT32_C(1) << 30)
#define C64_LINK_MODE_MASK ((UINT32_C(1) << 26) - UINT32_C(1))
#define C64_LINK_PREV_HEAD (UINT32_C(1) << 31)
#define C64_LINK_PREV_PIC UINT32_MAX
#define C64_LINK_NO_ARENA UINT16_MAX
static_assert(C64_ARENA_LIMIT + 16u <= 2047u);
static inline uint32_t c64_link_pack_mode(unsigned m) {
	return (m & 0x1ffu) | ((m >> 2) & 0x3e00u) | ((m >> 6) & 0x03ffc000u);
}
static inline unsigned c64_link_unpack_mode(uint32_t p) {
	return (p & 0x1ffu) | ((p & 0x3e00u) << 2) | ((p & 0x03ffc000u) << 6);
}
static_assert((((C64_MODE_MASK & 0x1ffu) | ((C64_MODE_MASK >> 2) & 0x3e00u) |
				((C64_MODE_MASK >> 6) & 0x03ffc000u)) <= C64_LINK_MODE_MASK) &&
				(((C64_MODE_MASK & 0x1ffu) | (((C64_MODE_MASK >> 2) & 0x3e00u) << 2) |
				(((C64_MODE_MASK >> 6) & 0x03ffc000u) << 6)) == C64_MODE_MASK));
static inline uint32_t c64_link_make_ref(uint16_t arena_id, uint32_t cell_idx) {
	return ((uint32_t)(arena_id + 1u) << 20) | (cell_idx & 0xfffffu);
}
static inline uint16_t c64_link_ref_arena(uint32_t ref) {
	return (uint16_t)((ref >> 20) - 1u);
}
static inline uint32_t c64_link_ref_cell(uint32_t ref) {
	return ref & 0xfffffu;
}
typedef struct c64_bound_link {
	alignas(64) uint64_t count;
	void *entry;
	uint64_t pc;
	void *fixed_entry, *miss;
	uint32_t jump_off;
	uint32_t orig_word;
	uint32_t next_ref;
	uint32_t prev_ref;
	uint16_t arena_id;
	int16_t admit_delta;
	uint32_t meta;
} c64_bound_link;
static_assert(offsetof(c64_bound_link, count) == 0 && offsetof(c64_bound_link, entry) == 8 &&
				offsetof(c64_bound_link, pc) == 16 &&
				offsetof(c64_bound_link, fixed_entry) == 24 &&
				offsetof(c64_bound_link, miss) == 32 &&
				offsetof(c64_bound_link, orig_word) == 44);
static_assert(sizeof(c64_bound_link) == 64 || sizeof(void *) != 8);
#define C64_BLOCK_SLOT_PREFIX UINT32_MAX
typedef struct {
	uintptr_t start, limit;
	uint64_t low_min_page, low_max_page;
	uint64_t hi_min_page, hi_max_page;
	uint64_t page_bloom[16];
	uint32_t *block_slots;
	size_t count, capacity;
} c64_host_bucket;
typedef struct c64_rx_slab c64_rx_slab;
typedef struct c64_rx_arena c64_rx_arena;
typedef struct c64_shared_rx c64_shared_rx;
typedef struct c64_jit {
	c64_bound_link **pic_log;
	uint64_t pic_log_len;
	c64_digest profile, image;
	bool exact;
	unsigned isa, flags;
	c64_va_mode va_mode;
	uint64_t mapping_epoch, code_epoch, exec_map_epoch, rebind_epoch, incoming_epoch;
	c64_hi_tlb_entry *hi_tlb;
	uint64_t hi_tlb_mapping_epoch, hi_tlb_dirty;
	bool hi_tlb_fast_stores;
	uint64_t last_ivau_page;
	void (*ic_ivau)(c64_native_frame *, uint64_t);
	uint64_t (*cntvct)(c64_native_frame *);
	void (*crypto)(c64_native_frame *, uint32_t, c64_helper_id);
	uint64_t (*fast_syscall)(c64_native_frame *);
	c64_engine *engine;
	c64_executable trampoline;
	size_t exit_offset, ras_offset, slow_offset;
	c64_chain_entry *table;
	uint64_t table_pages[RV_CHAIN_PAGE_WORDS];
	c64_jit_block prefix;
	unsigned set_count, max_sets, way_count;
	c64_host_bucket *buckets;
	size_t bucket_count, bucket_cap;
	size_t host_count;
	uint32_t *incoming;
	uint32_t pic_head;
	c64_rx_arena **arena_slots;
	unsigned arena_slot_cap, arena_slot_hint;
	c64_rx_arena *arena, *tier1_arena, *arena_head, *arena_tail, *gc_hand;
	unsigned arena_count, arena_limit, rw_arena_count;
	uint32_t gc_epoch;
	c64_rx_slab *building;
	struct c64_backend *backend;
	bool batching, open_budget, async_irq, keep_async_irq, desktop, icache_dirty,
		has_suspended, borrowed_trampoline, use_memo, use_shm, neg_overflow, set_overflowed,
		is_worker, fork_cold_filter, fast_syscall_declined, no_fault_sig;
	unsigned batch_cap, negative_count;
	uint8_t fork_repeats;
	uint16_t fork_cold_steps;
	uint32_t neg_slots[64];
	uint64_t fork_seen[128];
	uint8_t fork_hits[128];
	bool region_diagnostics, mesh_diagnostics, perf_map, perf_dump;
	int perf_fd;
	c64_rx_slab *profiled_slabs;
	c64_jit_stats stats;
	c64_cache_stats cache_stats;
	uint64_t exec_ready_time, exec_dispatch_ns;
	uint64_t reactivated_blocks, recompile_cold, recompile_source, recompile_epoch;
	uint8_t *set_next;
	uint8_t *set_ref;
	uint64_t *set_tags;
	c64_jit_block *blocks;
	c64_shared_rx *shared;
	uint64_t shared_icache_epoch;
	uint64_t shared_inval_epoch;
	c64_jit_block shared_scratch;
	uint64_t unguard_rebind_epoch;
	uint64_t instance_id;
#define C64_COLD_SLOTS 65536u
#define C64_COLD_MASK (C64_COLD_SLOTS - 1u)
#define C64_COLD_TABLE_BIT 0x80u
#define C64_COLD_COUNT_MASK 0x7fu
#define C64_TIER_SLOTS 2048u
#define C64_TIER_MASK (C64_TIER_SLOTS - 1u)
	uint8_t *cold_counts;
	int16_t *tier_counts;
	int16_t *tier_counts_mid;
	uint64_t *tier2_bits;
	uint32_t tier2_promotions;
	unsigned cold_threshold;
	bool cold_threshold_fixed;
	c64_gm_fast_cache gm_cache;
	void *gm_owner;
	uint64_t unguarded_pcs[1u << C64_UNGUARD_SET_BITS][C64_UNGUARD_WAYS];
} c64_jit;
static_assert(offsetof(c64_jit, pic_log) == offsetof(c64_jit_hot, pic_log) &&
				offsetof(c64_jit, pic_log_len) == offsetof(c64_jit_hot, pic_log_len) &&
				offsetof(c64_jit, code_epoch) == offsetof(c64_jit_hot, code_epoch) &&
				offsetof(c64_jit, last_ivau_page) == offsetof(c64_jit_hot, last_ivau_page) &&
				offsetof(c64_jit, ic_ivau) == offsetof(c64_jit_hot, ic_ivau) &&
				offsetof(c64_jit, cntvct) == offsetof(c64_jit_hot, cntvct) &&
				offsetof(c64_jit, crypto) == offsetof(c64_jit_hot, crypto) &&
				offsetof(c64_jit, fast_syscall) == offsetof(c64_jit_hot, fast_syscall));

static inline unsigned c64_jit_cold_slot(uint64_t pc) {
	return (unsigned)(((pc >> 2) ^ (pc >> 14) ^ (pc >> 22)) & C64_COLD_MASK);
}

static inline unsigned c64_jit_eff_cold_threshold(const c64_jit *j, bool threaded) {
	if (!j || !j->cold_threshold)
		return 0u;
	if (j->cold_threshold_fixed)
		return j->cold_threshold;
	uint64_t comp = j->stats.compile_requests;
	if (threaded)
		return comp < 2048u ? 8u : 0u;
	if (comp < 6144u)
		return 96u;
	if (comp < 12288u)
		return 16u;
	return 0u;
}

static inline bool c64_jit_cold_seen(const c64_jit *j, uint64_t pc) {
	if (!j->cold_counts)
		return false;
	return (j->cold_counts[c64_jit_cold_slot(pc)] & C64_COLD_COUNT_MASK) > 0;
}

static inline size_t c64_jit_cache_index(const c64_jit *j, uint64_t pc) {
	return ((pc >> 2) ^ (pc >> 12) ^ (pc >> 22)) & (j->set_count - 1u);
}

static inline void c64_jit_set_tag(c64_jit *j, const c64_jit_block *b) {
	if (j->set_tags && b >= j->blocks &&
		b < j->blocks + (size_t)j->set_count * j->way_count)
		j->set_tags[(size_t)(b - j->blocks)] = b->key.count ? (b->key.pc.value | UINT64_C(1)) : 0;
}

static inline void c64_jit_clear_slot(c64_jit *j, c64_jit_block *b) {
	*b = (c64_jit_block){0};
	if (j->set_tags && b >= j->blocks &&
		b < j->blocks + (size_t)j->set_count * j->way_count)
		j->set_tags[(size_t)(b - j->blocks)] = 0;
}

static inline c64_jit_block *c64_jit_bucket_block(const c64_jit *j, uint32_t slot) {
	return slot == C64_BLOCK_SLOT_PREFIX ? (c64_jit_block *)&j->prefix : &j->blocks[slot];
}

static inline uint32_t c64_jit_block_slot(const c64_jit *j, const c64_jit_block *b) {
	return b == &j->prefix ? C64_BLOCK_SLOT_PREFIX : (uint32_t)(b - j->blocks);
}

static inline size_t c64_jit_bucket_lower_bound(const c64_jit *j, uintptr_t start) {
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

static inline size_t c64_jit_bucket_index(const c64_jit *j, const c64_host_bucket *bk, uintptr_t base) {
	size_t lo = 0, hi = bk->count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if ((uintptr_t)c64_jit_bucket_block(j, bk->block_slots[mid])->rx.base < base)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static inline c64_jit_block *c64_jit_resident(c64_jit *j, uint64_t pc) {
	size_t index = c64_jit_cache_index(j, pc);
	size_t base = index * j->way_count;
	const uint64_t *tags = &j->set_tags[base];
	uint64_t want = pc | UINT64_C(1);
	for (unsigned i = 0; i < j->way_count; ++i) {
		if (tags[i] != want)
			continue;
		c64_jit_block *b = &j->blocks[base + i];
		if (!b->rx.base || b->key.pc.value != pc || !b->published ||
			b->key.mapping_epoch < j->rebind_epoch || b->key.mapping_epoch == 0 ||
			(b->shared && b->incoming_epoch != j->shared_inval_epoch))
			continue;
		unsigned mask =
			b->unguarded ? (C64_MODE_MASK & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD)) : C64_MODE_MASK;
		if ((b->key.flags & mask) != (j->flags & mask))
			continue;
		return b;
	}
	return nullptr;
}

static_assert(RV_CHAIN_TABLE_BYTES == (size_t)RV_CHAIN_PAGE_WORDS * 64u * 4096u);
static inline bool c64_jit_table_live(const c64_jit *j, size_t idx) {
	size_t pg = idx * sizeof(c64_chain_entry) >> 12;
	return (j->table_pages[pg >> 6] & (UINT64_C(1) << (pg & 63u))) != 0;
}

static inline const c64_chain_entry *c64_jit_table_find(const c64_jit *j, uint64_t pc) {
	return c64_jit_table_live(j, rv_chain_slot(pc)) ? rv_chain_find(j->table, pc) : nullptr;
}

/* Most recently published first. Keep the live prefix dense even after
	invalidation so an empty tag cannot hide a subsequent match at PC zero. */
static inline void c64_jit_table_insert(c64_jit *j, const c64_jit_block *b) {
	size_t idx = rv_chain_slot(b->key.pc.value);
	size_t pg = idx * sizeof(c64_chain_entry) >> 12;
	j->table_pages[pg >> 6] |= UINT64_C(1) << (pg & 63u);
	c64_chain_entry *set = j->table + idx;
	c64_chain_meta *meta = rv_chain_meta(j->table) + idx;
	unsigned w = 0;
	while (w + 1 < RV_CHAIN_WAYS && set[w].entry && set[w].pc != b->key.pc.value)
		++w;
	for (; w; --w) {
		set[w] = set[w - 1];
		meta[w] = meta[w - 1];
	}
	set[0] = (c64_chain_entry){b->key.pc.value, b->rx.base};
	meta[0] = (c64_chain_meta){(uint8_t)b->key.count, b->kills_flags};
	if (j->cold_counts)
		j->cold_counts[c64_jit_cold_slot(b->key.pc.value)] |= C64_COLD_TABLE_BIT;
}

static inline void c64_jit_table_remove(c64_jit *j, const c64_jit_block *b) {
	size_t idx = rv_chain_slot(b->key.pc.value);
	if (!c64_jit_table_live(j, idx))
		return;
	c64_chain_entry *set = j->table + idx;
	c64_chain_meta *meta = rv_chain_meta(j->table) + idx;
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w) {
		if (set[w].entry != b->rx.base || set[w].pc != b->key.pc.value)
			continue;
		for (; w + 1 < RV_CHAIN_WAYS; ++w) {
			set[w] = set[w + 1];
			meta[w] = meta[w + 1];
		}
		set[w] = (c64_chain_entry){0};
		meta[w] = (c64_chain_meta){0};
		break;
	}
}

const c64_fault_map *c64_chain_fault_map(const c64_jit *j, uintptr_t pc);
c64_chain_entry *c64_chain_table_create(void);
void c64_chain_table_reset(c64_chain_entry *table);
void c64_chain_table_clear_dirty(c64_chain_entry *table, uint64_t table_pages[RV_CHAIN_PAGE_WORDS]);
void c64_chain_table_destroy(c64_chain_entry *table);
c64_jit_block *c64_jit_blocks_alloc(size_t count);
void c64_jit_blocks_reset(c64_jit_block *blocks, size_t count);
void c64_jit_blocks_free(c64_jit_block *blocks, size_t count);
void c64_chain_publish(c64_engine *e, c64_jit_block *block);
size_t c64_chain_discard_slab(c64_jit *j, c64_jit_block *block);
size_t c64_chain_discard_slab_defer_pic(c64_jit *j, c64_jit_block *block,
										uintptr_t *out_start, uintptr_t *out_limit);
void c64_chain_clear_pics_batch(c64_jit *j, const uintptr_t *starts, const uintptr_t *limits,
								unsigned count);
void c64_chain_discard_range(c64_jit *j, uintptr_t start, uintptr_t limit);
void c64_chain_probation_range(c64_jit *j, uintptr_t start, uintptr_t limit);
void c64_chain_suspend_unpreserved(c64_jit *j, const c64_page_span *ranges, unsigned count);
void c64_chain_drop_rw_range(c64_jit *j, uintptr_t start, uintptr_t limit);
void c64_chain_destroy(c64_jit *j);
typedef enum { C64_REACT_OK, C64_REACT_SOURCE, C64_REACT_EPOCH } c64_reactivate_status;
void c64_chain_sync(c64_engine *e);
c64_reactivate_status c64_chain_reactivate(c64_engine *e, c64_jit_block *b);
size_t c64_jit_arena_bytes(const c64_jit *j);
size_t c64_jit_memory_bytes(const c64_jit *j);
void c64_arena_pool_stats(size_t *count, size_t *bytes);
size_t c64_arena_pool_trim(unsigned keep);
c64_jit_block *c64_chain_source(c64_jit *j, uint64_t pc);
c64_status c64_chain_prefix(c64_engine *e, c64_jit_block *block, unsigned count, c64_jit_block **out);
c64_status c64_seal_batch(c64_jit *j, c64_jit_block *blocks, unsigned count);
c64_status c64_publish_links(const c64_artifact *a, c64_jit *j, bool locally_compiled,
							c64_executable *out);
c64_status c64_publish_links_mapped(const c64_artifact *a, c64_jit *j, bool locally_compiled,
									c64_executable *out, uint16_t *off_map, bool *compressed);
void c64_link_patch(c64_jit *j, c64_bound_link *l, void *target);
uintptr_t c64_slab_base(const c64_rx_slab *slab);
bool c64_slab_is_single(const c64_rx_slab *slab);
bool c64_slab_arena_range(const c64_rx_slab *slab, uintptr_t *start, uintptr_t *limit);
void c64_slab_touch(c64_jit *j, const c64_rx_slab *slab);
void c64_jit_detach_arena(c64_jit *j);
void c64_jit_pool_prefork(void);
void c64_jit_pool_postfork(bool child);
void c64_jit_arena_prefork(c64_jit *j);
void c64_jit_prefork(c64_jit *j);
void c64_jit_fork_child(c64_jit *j);
bool c64_jit_fork_child_keep(c64_jit *j, const c64_vm *vm);
bool c64_signals_enable(void);
void c64_signal_frame(c64_native_frame *f);
/* Called from a SIGURG handler on the interrupted thread. Shortens the native
	budget so generated code returns to the dispatcher within one block. */
void c64_signal_interrupt(void *ucontext);
c64_status c64_jit_enable(c64_engine *e, const c64_run_config *run, const c64_digest *image);
c64_status c64_jit_enable_thread(c64_engine *e, const c64_jit *parent);
void c64_jit_rebind(c64_engine *e, c64_jit *j);
void c64_jit_rebind_exec(c64_engine *e, c64_jit *j, bool cold_filter);
void c64_jit_rebind_exec_preserved(c64_engine *e, c64_jit *j, bool cold_filter,
									const c64_exec_preserve *preserved);
void c64_jit_destroy(c64_jit *jit);
void c64_jit_destroy_detached(c64_jit *jit);
void c64_jit_drain_gmalloc(c64_jit *jit, c64_vm *vm);
enum { C64_CFG_LIMIT = 32 };
typedef struct c64_cfg_node {
	c64_guest_pc pc, successor[2], side_targets[14];
	uint8_t count, side_count, dead_edges;
	bool reads_flags, kills_flags, is_call, has_wflags;
} c64_cfg_node;
void c64_jit_discover(const c64_frozen *r, c64_cfg_node *node);
void c64_jit_discover_ex(const c64_frozen *r, c64_cfg_node *node, bool allow_mem);

static inline void c64_cfg_observe_flags(const c64_decoded *d, const c64_helper *h,
										bool allow_mem, c64_cfg_node *n, bool *observed) {
	unsigned fx = d->info->effects;
	if (fx & C64_EFFECT_WFLAGS)
		n->has_wflags = true;
	if (*observed)
		return;
	if (d->info->opcode == C64_OP_SIMD) {
		bool simd_mem = h->count != 0 ||
						((h->effects.read_state | h->effects.write_state) & C64_H_MEM) != 0;
		if ((h->effects.read_state & C64_H_NZCV) || (simd_mem && !allow_mem)) {
			n->reads_flags = true;
			*observed = true;
		} else if (h->effects.write_state & C64_H_NZCV) {
			n->kills_flags = true;
			*observed = true;
		}
		return;
	}
	if (((fx & C64_EFFECT_FLOW) && d->info->opcode != C64_OP_B) || (fx & C64_EFFECT_RFLAGS) ||
		(!allow_mem && (fx & (C64_EFFECT_READ | C64_EFFECT_WRITE)))) {
		n->reads_flags = true;
		*observed = true;
		return;
	}
	if (fx & C64_EFFECT_WFLAGS) {
		n->kills_flags = true;
		*observed = true;
	}
}
c64_status c64_jit_freeze(c64_engine *e, c64_guest_pc pc, c64_frozen *request);
c64_status c64_jit_freeze_discover(c64_engine *e, c64_guest_pc pc, c64_frozen *request,
									c64_cfg_node *node);
c64_status c64_jit_freeze_discover_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *request,
											c64_cfg_node *node, c64_decoded *predecoded);
c64_status c64_jit_freeze_baseline_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *request,
											c64_cfg_node *node, c64_decoded *predecoded,
											bool *used_single);
c64_status c64_jit_freeze_dyn_baseline_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *request,
												c64_cfg_node *node, c64_decoded *predecoded,
												bool *used_single);
c64_status c64_jit_freeze_flags(c64_engine *e, c64_guest_pc pc, unsigned flags, c64_frozen *request);
c64_status c64_jit_install(c64_engine *e, const c64_frozen *request, const c64_artifact *a,
							c64_jit_block *block);
c64_status c64_install_cached(c64_engine *e, const c64_frozen *r, const c64_artifact *a, c64_jit_block *b);
c64_status c64_install_result(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
								c64_jit_block *block, bool local);
c64_status c64_jit_compile_local(c64_engine *e, const c64_frozen *request, c64_artifact *a,
								c64_jit_block *block);
typedef enum { C64_MISS_COLD, C64_MISS_SOURCE, C64_MISS_EPOCH } c64_miss_reason;
uint64_t c64_jit_page_generation(c64_vm *vm, uint64_t address);
c64_jit_block *c64_jit_find(c64_engine *e, c64_guest_pc pc, c64_miss_reason *reason);
c64_jit_block *c64_jit_install_slot(c64_engine *e, c64_jit_block *fresh);
c64_jit_block *c64_jit_install_slot_defer_pic(c64_engine *e, c64_jit_block *fresh,
												uintptr_t *out_start, uintptr_t *out_limit);
c64_status c64_jit_compile_batch(c64_engine *e, c64_guest_pc pc, unsigned limit, bool seed,
									c64_miss_reason root_reason, c64_jit_block **out);
c64_status c64_jit_lookup(c64_engine *e, c64_guest_pc pc, bool seed, c64_jit_block **out);
unsigned c64_jit_pc_flags(const c64_engine *e, uint64_t pc);
void c64_jit_remember_unguarded(c64_engine *e, uint64_t pc);
bool c64_jit_unguard(c64_engine *e, uint64_t pc);
bool c64_jit_promote_tier2(c64_engine *e, uint64_t pc);
void c64_link_patch_pic_mega(c64_jit *j, c64_bound_link *l);
void c64_jit_patch_pic_mega(c64_engine *e, uint64_t source_pc);
static inline bool c64_jit_is_tier2(const c64_jit *j, uint64_t pc) {
	if (!j->tier2_bits)
		return false;
	unsigned bit = (unsigned)(((pc >> 2) ^ (pc >> 18)) & 65535u);
	return (j->tier2_bits[bit >> 6] & (UINT64_C(1) << (bit & 63u))) != 0;
}
static inline void c64_jit_mark_tier2(c64_jit *j, uint64_t pc) {
	if (!j->tier2_bits)
		return;
	unsigned bit = (unsigned)(((pc >> 2) ^ (pc >> 18)) & 65535u);
	j->tier2_bits[bit >> 6] |= UINT64_C(1) << (bit & 63u);
}
c64_status c64_jit_seed(c64_engine *e);
c64_report_view c64_jit_dispatch(c64_engine *e, uint64_t limit, bool open_budget);
void c64_jit_project(c64_guest_context *ctx, const c64_fault_map *map, const c64_fault_state *point,
					const uint64_t host[static 32]);
c64_report_view c64_jit_recover(c64_engine *e, const c64_jit_block *block, const c64_native_frame *f,
								uint64_t result);
void c64_jit_metrics(c64_jit_stats *stats, const c64_artifact *a);
c64_jit_stats c64_jit_collect_stats(const c64_jit *j);
void c64_jit_bind_exec_hooks(c64_exec_state *s, c64_engine *e);
void c64_jit_drain_counters(c64_jit_totals *sum, c64_jit *j);
void c64_profile_block(c64_jit *j, const c64_jit_block *block);
void c64_profile_close(c64_jit *j);
void c64_jit_reset_exec(c64_jit *j);
void c64_jit_fp_modes(const c64_jit *j, const c64_vm *vm, uint32_t fpcr, bool exact,
					bool *fast_fp_out, bool *fp_fz_out);
#endif
