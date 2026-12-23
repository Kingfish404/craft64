#ifndef C64_JIT_ARENA_H
#define C64_JIT_ARENA_H

#include "core/host/linux/rx_mem.h"
#include "runtime/jit/jit.h"

#if C64_NATIVE
enum {
	C64_FAULT_BATCH_MIN = 24,
	C64_ARENA_POOL_CAP = 32,
	C64_ARENA_LINK_BYTES = 1024u << 10,
	C64_ARENA_CODE_BYTES = 2048u << 10,
	C64_THREAD_ARENA_LINK_BYTES = 64u << 10,
	C64_THREAD_ARENA_CODE_BYTES = 256u << 10,
	C64_THREAD_ARENA_LARGE_LINK_BYTES = 256u << 10,
	C64_THREAD_ARENA_LARGE_CODE_BYTES = 1024u << 10,
	C64_ARENA_RW_KEEP = 64,
	C64_ARENA_RW_BATCH_LIMIT = 96,
	C64_ARENA_ACTIVE = 0,
	C64_ARENA_SEALED = 1,
	C64_ARENA_PROBATION = 2
};

typedef struct c64_fault_chunk {
	struct c64_fault_chunk *next;
	size_t used, capacity;
	alignas(uintptr_t) uint8_t data[];
} c64_fault_chunk;

struct c64_rx_arena {
	c64_jit *owner;
	struct c64_rx_arena *prev, *next;
	uint8_t *base;
	uint8_t *rx;
	uint8_t *rw;
	size_t link_bytes, code_bytes, hot_off, hot_limit;
	size_t used, cold_used, cold_hi_used, live_bytes;
	unsigned cells, max_cells, references;
	uint32_t last_seen_epoch;
	uint64_t fork_generation;
	uint16_t id;
	uint8_t state;
	bool recycled;
	uint8_t huge_state;
};

struct c64_rx_slab {
	c64_rx_arena *arena;
	c64_fault_chunk *faults;
	uintptr_t code_start;
	size_t start_off;
	size_t length, header, used;
	unsigned references, cells, max_cells;
	bool profiled, batched;
	struct c64_rx_slab *profile_next;
	c64_bound_link links[];
};

static inline size_t c64_arena_hot_avail(const c64_rx_arena *a) {
	return a->hot_off ? (a->hot_limit - a->hot_off - a->used)
						: (a->code_bytes - a->used - a->cold_used);
}

static inline size_t c64_arena_cold_avail(const c64_rx_arena *a) {
	if (!a->hot_off)
		return a->code_bytes - a->used - a->cold_used;
	size_t h = a->hot_off + a->used;
	size_t lo_pos = a->hot_off - a->cold_used;
	size_t lo_floor = h > 1048570u ? h - 1048570u : 0;
	size_t lo_max = lo_pos > lo_floor ? lo_pos - lo_floor : 0;
	size_t hi_pos = a->hot_limit + a->cold_hi_used;
	size_t hi_lim = h + 1048570u;
	if (hi_lim > a->code_bytes)
		hi_lim = a->code_bytes;
	size_t hi_max = hi_pos < hi_lim ? hi_lim - hi_pos : 0;
	return lo_max > hi_max ? lo_max : hi_max;
}

static inline uint32_t *c64_slab_rw_word(const c64_rx_slab *s, uint32_t *rx_p) {
	if (!s->arena)
		return rx_p;
	return (uint32_t *)(void *)(s->arena->rw + ((uintptr_t)rx_p - (uintptr_t)s->arena->rx));
}

static inline uint32_t *c64_slab_link_rx(const c64_rx_slab *s, const c64_bound_link *l) {
	uint8_t *base = s->arena ? s->arena->rx : (uint8_t *)(void *)s + s->header;
	return (uint32_t *)(void *)(base + l->jump_off);
}

static inline c64_bound_link *c64_jit_link_ptr(const c64_jit *j, uint32_t ref) {
	c64_rx_arena *a = j->arena_slots[c64_link_ref_arena(ref)];
	return (c64_bound_link *)(void *)a->base + c64_link_ref_cell(ref);
}

static inline uint32_t c64_jit_link_ref(const c64_jit *j, const c64_bound_link *l) {
	const c64_rx_arena *a = j->arena_slots[l->arena_id];
	uint32_t idx = (uint32_t)(l - (const c64_bound_link *)(const void *)a->base);
	return c64_link_make_ref(l->arena_id, idx);
}

/* Pre-fault RX PTEs for newly written dual-mapped JIT code so instruction fetch
	never takes a minor page fault mid-block across a 4 KiB page boundary. */
static inline void c64_rx_prefault_range(const uint8_t *rx, size_t len) {
	if (!rx || !len)
		return;
	size_t off = 0;
	for (;;) {
		volatile uint8_t byte = rx[off];
		(void)byte;
		if (len - 1u - off < C64_PAGE_SIZE) {
			if (((uintptr_t)(rx + off) ^ (uintptr_t)(rx + len - 1u)) >= C64_PAGE_SIZE) {
				volatile uint8_t tail = rx[len - 1u];
				(void)tail;
			}
			break;
		}
		off += C64_PAGE_SIZE;
	}
}

c64_rx_slab *c64_arena_new_slab(c64_jit *j, size_t need_code, unsigned need_links, bool tier1);
c64_rx_slab *c64_slab_alloc_single(bool batch, unsigned batch_cap, size_t bytes);
void c64_slab_release(c64_rx_slab *s);
uint32_t c64_rvc_plan_artifact(const c64_artifact *a, bool patchable_links,
							uint16_t *comp_out, uint16_t *off_map);
#else
static inline c64_bound_link *c64_jit_link_ptr(const c64_jit *j, uint32_t ref) {
	(void)j;
	(void)ref;
	return nullptr;
}
static inline uint32_t c64_jit_link_ref(const c64_jit *j, const c64_bound_link *l) {
	(void)j;
	(void)l;
	return 0;
}
#endif

#endif
