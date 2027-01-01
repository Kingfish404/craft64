#ifndef C64_ABI_NATIVE_FRAME_H
#define C64_ABI_NATIVE_FRAME_H

#include "craft64/engine.h"

/* Shared layout between the executor, generated code and host helpers. */
enum {
	RV_FLAGS_PACKED = -1, RV_FLAGS_SUB_X = -2, RV_FLAGS_ADD_W = -3, RV_FLAGS_ADD_X = -4,
	RV_FLAGS_LOGIC_W = -5, RV_FLAGS_LOGIC_X = -6,
	/* Both retry the current instruction. Only a guard miss trains the memory tier. */
	C64_GUARD_EXIT = 128,
	C64_REPLAY_EXIT = 129,
	C64_TIER_UP_EXIT = 130,
	C64_PIC_MEGA_EXIT = 131,
	C64_GMALLOC_GROW_EXIT = 132,
	RV_CHAIN_BITS = 17,
	RV_CHAIN_SIZE = 1u << RV_CHAIN_BITS,
	RV_CHAIN_WAY_SHIFT = 2,
	RV_CHAIN_WAYS = 1u << RV_CHAIN_WAY_SHIFT,
	RV_CHAIN_SET_BITS = RV_CHAIN_BITS - RV_CHAIN_WAY_SHIFT,
	RV_CHAIN_SET_SHIFT = 4 + RV_CHAIN_WAY_SHIFT,
	RV_CHAIN_TABLE_BYTES = RV_CHAIN_SIZE * 16u,
	RV_CHAIN_META_BYTES = RV_CHAIN_SIZE * 2u,
	RV_CHAIN_TOTAL_BYTES = RV_CHAIN_TABLE_BYTES + RV_CHAIN_META_BYTES,
	RV_CHAIN_PAGE_WORDS = (RV_CHAIN_TABLE_BYTES / 4096u) / 64u,
	/* Fixed JAL slots relative to ras_exit in the uncompressed trampoline.
		Use x5 as the alternate link so x1 remains the guest prediction. */
	RV_CHAIN_PROBE = -4,
	RV_CHAIN_REFILL = -8,
	RV_SHADOW_COMPACT = -12,
	RV_CHAIN_BOUNDED = -16,
	RV_FAST_SYSCALL = -20,
	RV_PIC_CALL_EMPTY = -24,
	RV_RESOLVE_FLAGS = -28,
	RV_CHAIN_LOOKUP = -32,
	RV_SHADOW_DEPTH = 128,
	C64_HI_TLB_BITS = 13,
	C64_HI_TLB_SIZE = 1u << C64_HI_TLB_BITS,
	C64_HI_READ = 1,
	C64_HI_FAST_WRITE = 2,
	C64_HI_BUS_READ = 4,
	C64_HI_BUS_WRITE = 8,
	C64_HI_TAG_SHIFT = 4,
	C64_PIC_LOG_CAP = 16384
};

/* Fold adjacent groups of instruction address bits, independent of associativity. */
static inline size_t rv_chain_slot(uint64_t pc) {
	return (size_t)((((pc >> 2) ^ (pc >> (2 + RV_CHAIN_SET_BITS))) &
					((RV_CHAIN_SIZE / RV_CHAIN_WAYS) - 1u)) << RV_CHAIN_WAY_SHIFT);
}

typedef struct {
	uint64_t tag;   /* (vpn << 4) | flags (READ/FAST_WRITE/BUS_READ/BUS_WRITE); zero grants no access */
	uintptr_t host; /* (uintptr_t)host_page - (vpn << 12) */
} c64_hi_tlb_entry;
static_assert(sizeof(c64_hi_tlb_entry) == 16 || sizeof(void *) != 8);

typedef struct {
	alignas(16) uint64_t pc;
	void *entry;
} c64_chain_entry;
static_assert(sizeof(c64_chain_entry) == 16 || sizeof(void *) != 8);
static_assert(RV_CHAIN_WAYS * sizeof(c64_chain_entry) == 64);

typedef struct {
	uint8_t count;
	uint8_t kills_flags;
} c64_chain_meta;
static_assert(sizeof(c64_chain_meta) == 2);

static inline c64_chain_meta *rv_chain_meta(c64_chain_entry *table) {
	return (c64_chain_meta *)(void *)(table + RV_CHAIN_SIZE);
}
static inline const c64_chain_meta *rv_chain_meta_const(const c64_chain_entry *table) {
	return (const c64_chain_meta *)(const void *)(table + RV_CHAIN_SIZE);
}

static inline const c64_chain_entry *rv_chain_find(const c64_chain_entry *table, uint64_t pc) {
	size_t idx = rv_chain_slot(pc);
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w) {
		const c64_chain_entry *ce = &table[idx + w];
		if (ce->entry && ce->pc == pc)
			return ce;
	}
	return nullptr;
}

struct c64_rx_slab;
struct c64_bound_link;
typedef struct {
	void *base;
	void *cold_base;
	struct c64_rx_slab *slab;
	struct c64_bound_link *links;
	uint32_t size;
	uint32_t cold_size;
	uint32_t link_count;
} c64_executable;

typedef struct c64_native_frame c64_native_frame;
typedef uint64_t (*c64_memory_fn)(c64_native_frame *, uint64_t, uint64_t, uint64_t);
typedef void (*c64_libm_fn)(void);
struct c64_jit;
struct c64_native_frame {
	alignas(8) c64_guest_context *ctx;
	alignas(8) c64_vm *vm;
	alignas(8) c64_memory_fn slow;
	alignas(8) uint64_t hits, misses;
	c64_status status;
	uint32_t replay_exit;
	c64_fault fault;
	struct c64_jit *jit;
	void *entry, *exit;
	c64_chain_entry *table;
	uintptr_t anchor, floor, bias;
	uint64_t *generations;
	const uint8_t *permissions;
	uint64_t remaining, source_pc, stop, exact;
	/* Keep hot JIT-accessed frame fields inside 0..248 for 16-bit RVC c.ld/c.sd off R_FRAME (s0). */
	uint64_t flag_kind, flag_left, flag_right;
	uintptr_t hi_win_bias;
	void *ras_exit, *memory_slow;
	c64_hi_tlb_entry *hi_tlb;
	uint64_t (*libc_thunk)(c64_native_frame *, uint64_t, uint64_t, uint64_t, uint64_t);
	uint64_t thunk_ret;
	uint64_t mutation;
	void (*resolve_flags)(c64_native_frame *);
	uint8_t *(*vector_address)(c64_native_frame *, uint64_t, unsigned);
	void *reservation;
	const c64_libm_fn *libm_table;
	uint64_t blocks, chain_hits, chain_misses, direct_loads, direct_stores;
	uint64_t ras_hits, ras_mismatches, ras_overflows, ras_underflows;
	uint64_t body_words, measured_words, spill_reads, spill_writes, metric_scratch;
	uint64_t saved[13], slots[192];
	uint64_t direct_faults, direct_slow;
};
static_assert(offsetof(c64_native_frame, flag_kind) <= 248 &&
				offsetof(c64_native_frame, mutation) <= 248);
static_assert(offsetof(c64_native_frame, slots) + 192u * sizeof(uint64_t) <= 2048);
/* The common vector cold stub returns the guard token for both memory and
	register-only operations. The latter supply their precise exit in the frame. */
static inline uint64_t c64_native_result(const c64_native_frame *f, uint64_t token) {
	return token == C64_GUARD_EXIT && f->replay_exit == C64_REPLAY_EXIT ? C64_REPLAY_EXIT : token;
}

/* LP64D block entry receives the call frame in a0 and budget in a1.
	Guest memory and helper pointers are bound separately for every call. */
static_assert(offsetof(c64_native_frame, ctx) == 0 && offsetof(c64_native_frame, vm) == 8 &&
				offsetof(c64_native_frame, slow) == 16 && offsetof(c64_native_frame, hits) == 24 &&
				offsetof(c64_native_frame, status) == 40 && sizeof(c64_status) == 4 &&
				offsetof(c64_native_frame, fault) == 48);
typedef uint64_t (*c64_native_fn)(c64_native_frame *, uint64_t);

enum { RV_FLOAT_CALLEE = 12, RV_FLOAT_SCRATCH = 21 };
/* Frame slots[0..11] are unused by regalloc because fs0..fs11 live on the host
	stack; reserve slots[0..1] (16 bytes) for scalarized NEON scratch staging,
	slot 2 for Tier-2 loop flag scratch, slot 3 for Tier-1 tier_counts_mid,
	and slot 4 for single-thread inline gmalloc fast cache pointer. */
enum {
	RV_NEON_SCRATCH_FIRST = 0,
	RV_NEON_SCRATCH_SLOTS = 2,
	RV_TIER_COUNTS_SLOT = 3,
	RV_GM_FAST_SLOT = 4,
	RV_A7_INIT_SLOT = 5,
};
#define RV_NEON_SCRATCH_OFF \
	(offsetof(c64_native_frame, slots) + (size_t)RV_NEON_SCRATCH_FIRST * sizeof(uint64_t))
#define RV_TIER_COUNTS_OFF \
	((int)(offsetof(c64_native_frame, slots) + (size_t)RV_TIER_COUNTS_SLOT * sizeof(uint64_t)))
#define RV_GM_FAST_OFF \
	((int)(offsetof(c64_native_frame, slots) + (size_t)RV_GM_FAST_SLOT * sizeof(uint64_t)))
#define RV_A7_INIT_OFF \
	((int)(offsetof(c64_native_frame, slots) + (size_t)RV_A7_INIT_SLOT * sizeof(uint64_t)))
#define RV_HI_WIN_OFF ((int)offsetof(c64_native_frame, hi_win_bias))
static_assert(RV_NEON_SCRATCH_FIRST + RV_NEON_SCRATCH_SLOTS <= RV_FLOAT_CALLEE);
static_assert((unsigned)RV_TIER_COUNTS_SLOT < (unsigned)RV_FLOAT_CALLEE);
static_assert((unsigned)RV_GM_FAST_SLOT < (unsigned)RV_FLOAT_CALLEE);
static_assert((unsigned)RV_A7_INIT_SLOT < (unsigned)RV_FLOAT_CALLEE);
static_assert(RV_NEON_SCRATCH_OFF + (size_t)RV_NEON_SCRATCH_SLOTS * sizeof(uint64_t) <= 2048);
static_assert(RV_TIER_COUNTS_OFF < 2048);
static_assert(RV_GM_FAST_OFF < 2048);
static_assert(RV_A7_INIT_OFF < 2048);
static_assert(RV_HI_WIN_OFF <= 248);

/* Shared fixed layout of the inline per-thread gmalloc fast cache (and offset 0 prototype of c64_gmalloc). */
enum {
	C64_GM_FAST_CLASSES = 16u, /* 16..128 (step 16), 160..256 (step 32), 320..512 (step 64) */
	C64_GM_FAST_MAX = 512u,
	C64_GM_FAST_CAP = 1024u,
	C64_GM_BASE_HI32 = 6u,     /* C64_GM_BASE == 0x600000000 (4 GiB window) */
	C64_GM_SLAB_MAGIC_OFF = 0u,
	C64_GM_SLAB_CLASS_OFF = 40u,
};
typedef struct c64_gm_fast_cache {
	uint64_t head[C64_GM_FAST_CLASSES];
	uint16_t count[C64_GM_FAST_CLASSES];
	uint64_t magic;
	const uint64_t *slab_bits;
} c64_gm_fast_cache;
static_assert(offsetof(c64_gm_fast_cache, head) == 0);
static_assert(offsetof(c64_gm_fast_cache, count) == 128);
static_assert(offsetof(c64_gm_fast_cache, magic) == 160);
static_assert(offsetof(c64_gm_fast_cache, slab_bits) == 168);
/* LP64D callee-saved fs0..fs11 (0..11) and caller-saved ft0..ft8 (12..20)
	keep raw 64-bit SSA values without touching L1D slots. */
static inline unsigned rv_float_scratch(unsigned slot) {
	if (slot < 2)
		return 8u + slot;
	if (slot < RV_FLOAT_CALLEE)
		return 16u + slot;
	slot -= RV_FLOAT_CALLEE;
	return slot < 8 ? slot : slot + 20;
}

#endif
