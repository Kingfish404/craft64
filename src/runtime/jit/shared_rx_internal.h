#ifndef C64_JIT_SHARED_RX_INTERNAL_H
#define C64_JIT_SHARED_RX_INTERNAL_H

#include "core/base/lock_annot.h"
#include "core/host/linux/rx_mem.h"
#include "runtime/jit/arena.h"
#include "runtime/jit/shared_rx.h"

#if C64_NATIVE
enum {
	C64_SHARED_ARENA_MAX = 512,
	C64_SHARED_ARENA_MAX_BLOCKS = 16384,
	C64_SHARED_PC_BITS = 18,
	C64_SHARED_PC_BUCKETS = 1u << C64_SHARED_PC_BITS,
	C64_SHARED_INC_BITS = 17,
	C64_SHARED_INC_BUCKETS = 1u << C64_SHARED_INC_BITS,
	C64_SHARED_PENDING_FLUSH = 512,
	C64_SHARED_PENDING_POLLS = 2048,
	C64_SHARED_BLOCK_CHUNK = 512,
	C64_SHARED_LINK_BYTES = 512u << 10,
	C64_SHARED_CODE_BYTES = 2048u << 10,
	C64_SHARED_ISLAND_CACHE = 64,
	C64_SHARED_DEFER_CAP = 128,
	C64_SHARED_ARENA_HASH_BITS = 12,
	C64_SHARED_ARENA_HASH_SIZE = 1u << C64_SHARED_ARENA_HASH_BITS,
	C64_SHARED_ARENA_HASH_MASK = C64_SHARED_ARENA_HASH_SIZE - 1u,
	C64_SHARED_ARENA_HASH_PROBES = 32
};

typedef struct c64_shared_block {
	c64_block_meta key;
	c64_executable rx;
	c64_fault_map faults;
	uint64_t epoch;
	uint64_t page2_gen;
	struct c64_shared_block *pc_next;
	uint32_t link_mode;
	int16_t page2_delta;
	bool kills_flags;
	bool unguarded;
	bool baseline;
	bool dead;
	bool superseded;
} c64_shared_block;

typedef struct c64_sblock_chunk {
	struct c64_sblock_chunk *next;
	unsigned used;
	c64_shared_block items[C64_SHARED_BLOCK_CHUNK];
} c64_sblock_chunk;

typedef struct c64_shared_arena {
	uint8_t *base;
	uint8_t *rx;
	uint8_t *rw;
	uintptr_t rx_start, rx_limit;
	size_t link_bytes, code_bytes, hot_off, hot_limit;
	size_t used, cold_used, cold_hi_used;
	uint32_t island_lo_used, island_hi_used;
	unsigned cells, max_cells;
	uint16_t arena_id;
	uint8_t huge_state;
	bool is_hot;
	c64_fault_chunk *faults;
	c64_shared_block **blocks;
	size_t block_count;
	uint64_t low_min_page, low_max_page;
	uint64_t hi_min_page, hi_max_page;
	uint64_t page_bloom[16];
	uintptr_t island_target[C64_SHARED_ISLAND_CACHE];
	uint32_t island_off[C64_SHARED_ISLAND_CACHE];
} c64_shared_arena;

struct c64_shared_rx {
	c64_mutex lock;
	/* References, epochs and counts observed by lock-free readers use atomic
		access. Guard the mutable publisher state and the two link indexes. */
	unsigned refs;
	uint64_t publish_epoch C64_MEMBER_GUARDED_BY(lock);
	uint64_t flushed_epoch C64_MEMBER_GUARDED_BY(lock);
	uint64_t code_epoch;
	uint64_t inval_epoch;
	size_t arena_count;
	c64_shared_arena *arenas[C64_SHARED_ARENA_MAX];
	uint64_t arena_hash[C64_SHARED_ARENA_HASH_SIZE];
	bool arena_hash_overflow;
	c64_shared_arena *active_arena C64_MEMBER_GUARDED_BY(lock);
	c64_shared_arena *hot_arena C64_MEMBER_GUARDED_BY(lock);
	c64_shared_block **pc_buckets C64_MEMBER_PT_GUARDED_BY(lock);
	uint32_t *incoming C64_MEMBER_PT_GUARDED_BY(lock);
	c64_shared_block *pending[C64_SHARED_PENDING_FLUSH] C64_MEMBER_GUARDED_BY(lock);
	unsigned pending_count;
	unsigned pending_polls;
	bool full;
	bool unpatch_dirty C64_MEMBER_GUARDED_BY(lock);
	size_t total_blocks C64_MEMBER_GUARDED_BY(lock);
	size_t total_bytes;
	c64_sblock_chunk *block_chunks C64_MEMBER_GUARDED_BY(lock);
};

static inline size_t shared_pc_bucket(uint64_t pc) {
	return (size_t)(((pc >> 2) * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - C64_SHARED_PC_BITS));
}

static inline size_t shared_inc_bucket(uint64_t pc) {
	return (size_t)(((pc >> 2) * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - C64_SHARED_INC_BITS));
}

static inline c64_bound_link *shared_link_ptr(const c64_shared_rx *srx, uint32_t ref)
	C64_REQUIRES(srx->lock) {
	c64_shared_arena *sa = srx->arenas[ref >> 16];
	return (c64_bound_link *)(void *)sa->base + (ref & 0xffffu);
}

static inline uint32_t shared_link_ref(const c64_shared_arena *sa, const c64_bound_link *l) {
	uint32_t cell = (uint32_t)(l - (const c64_bound_link *)(const void *)sa->base);
	return ((uint32_t)sa->arena_id << 16) | cell;
}

bool c64_shared_arena_maybe_has_range(const c64_shared_arena *sa, uint64_t first, uint64_t last);
c64_shared_block *c64_shared_find_pc_locked(const c64_shared_rx *srx, uint64_t pc, unsigned flags,
											bool match_guard) C64_REQUIRES(srx->lock);
void c64_shared_flush_pending_locked(c64_shared_rx *srx) C64_REQUIRES(srx->lock);
void c64_shared_unlink_block_locked(c64_shared_rx *srx, c64_shared_block *sb, bool *unpatched_any)
	C64_REQUIRES(srx->lock);
#endif

#endif
