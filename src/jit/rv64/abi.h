#ifndef C64_RV64_ABI_H
#define C64_RV64_ABI_H
#include "artifact/artifact.h"

/* Shared layout between the executor, generated code and host helpers. */
enum {
	RV_FLAGS_PACKED = -1, RV_FLAGS_SUB_X = -2, RV_FLAGS_ADD_W = -3, RV_FLAGS_ADD_X = -4,
	RV_FLAGS_LOGIC_W = -5, RV_FLAGS_LOGIC_X = -6,
	C64_GUARD_EXIT = 128,
	RV_CHAIN_BITS = 16,
	RV_CHAIN_SIZE = 1u << RV_CHAIN_BITS,
	RV_SHADOW_DEPTH = 128,
	C64_HI_TLB_BITS = 12,
	C64_HI_TLB_SIZE = 1u << C64_HI_TLB_BITS,
	C64_PIC_LOG_CAP = 1024
};
static inline size_t rv_chain_slot(uint64_t pc) {
	return (size_t)(((pc >> 2) ^ (pc >> (2 + RV_CHAIN_BITS))) & (RV_CHAIN_SIZE - 1));
}
typedef struct {
	uint64_t tag;   /* (vpn << 2) | flags (bit0=READ, bit1=FAST_WRITE); zero grants no access */
	uintptr_t host; /* (uintptr_t)host_page - (vpn << 12) */
} c64_hi_tlb_entry;
static_assert(sizeof(c64_hi_tlb_entry) == 16 || sizeof(void *) != 8);
typedef struct {
	alignas(32) uint64_t pc;
	uint64_t count;
	void *entry;
	uint64_t kills_flags;
} c64_chain_entry;
static_assert(sizeof(c64_chain_entry) == 32 || sizeof(void *) != 8);
typedef struct c64_native_frame c64_native_frame;
typedef uint64_t (*c64_memory_fn)(c64_native_frame *, uint64_t, uint64_t, uint64_t);
typedef void (*c64_libm_fn)(void);
struct c64_native_frame {
	alignas(8) c64_guest_context *ctx;
	alignas(8) c64_vm *vm;
	alignas(8) c64_memory_fn slow;
	alignas(8) uint64_t hits, misses;
	c64_status status;
	c64_fault fault;
	struct c64_jit *jit;
	void *entry, *exit;
	c64_chain_entry *table;
	uintptr_t anchor, floor, bias;
	uint64_t *generations;
	const uint8_t *permissions;
	uint64_t remaining, source_pc, stop, exact;
	uint64_t blocks, chain_hits, chain_misses, direct_loads, direct_stores, direct_faults, direct_slow;
	uint64_t ras_hits, ras_mismatches, ras_overflows, ras_underflows;
	uint64_t body_words, measured_words, spill_reads, spill_writes, metric_scratch;
	void (*resolve_flags)(c64_native_frame *);
	uint64_t flag_kind, flag_left, flag_right, mutation;
	uint8_t *(*vector_address)(c64_native_frame *, uint64_t, unsigned);
	void *reservation;
	c64_hi_tlb_entry *hi_tlb;
	uint64_t (*libc_thunk)(c64_native_frame *, uint64_t, uint64_t, uint64_t, uint64_t);
	const c64_libm_fn *libm_table;
	uint64_t thunk_ret;
	uint64_t saved[13], slots[192];
	void *ras_exit, *memory_slow;
};
static_assert(offsetof(c64_native_frame, memory_slow) < 2048);
/* LP64D block entry receives the call frame in a0 and budget in a1.
	Guest memory and helper pointers are bound separately for every call. */
static_assert(offsetof(c64_native_frame, ctx) == 0 && offsetof(c64_native_frame, vm) == 8 &&
				offsetof(c64_native_frame, slow) == 16 && offsetof(c64_native_frame, hits) == 24 &&
				offsetof(c64_native_frame, status) == 40 && sizeof(c64_status) == 4);
typedef uint64_t (*c64_native_fn)(c64_native_frame *, uint64_t);

extern const uint8_t rv_core[32];
enum { RV_FLOAT_CALLEE = 12, RV_FLOAT_SCRATCH = 21 };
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

uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t address, unsigned desc);
uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind);
const c64_libm_fn *c64_native_libm_table(void);
void c64_native_resolve_flags(c64_native_frame *f);
c64_status rv_trampoline(c64_executable *rx, size_t *exit_offset, size_t *ras_offset,
						size_t *slow_offset);
c64_status c64_publish_words(const uint32_t *words, size_t count, c64_executable *out);
void c64_native_commit_stores(c64_native_frame *f);
uint64_t c64_native_memory(c64_native_frame *f, uint64_t address, uint64_t value, uint64_t desc);
uint64_t c64_native_call(const c64_executable *rx, c64_native_frame *f, uint64_t limit);
#endif
