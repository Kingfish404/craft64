/* Two slots suffice to race a snapshot of epoch 1 with its reuse at 3.
	Keep the zero marker and both payload orders exactly as in pages.c. */
#include "stress.h"

enum { SLOTS = 2 };
typedef struct {
	_Atomic uint64_t epoch, first, last;
} slot;

typedef struct {
	_Atomic uint64_t code_epoch;
	slot slots[SLOTS];
} ring;

static ring rings[ROUNDS];

static void publish(ring *r) {
	uint64_t ep = atomic_load_explicit(&r->code_epoch, memory_order_relaxed) + 1;
	slot *s = &r->slots[ep & (SLOTS - 1)];
	atomic_store_explicit(&s->epoch, 0, memory_order_relaxed);
	atomic_thread_fence(memory_order_release);
	atomic_store_explicit(&s->first, 10 * ep, memory_order_relaxed);
	/* Narrower replacements make even one stale bound lose pages. */
	atomic_store_explicit(&s->last, 100 - 10 * ep, memory_order_relaxed);
	atomic_store_explicit(&s->epoch, ep, memory_order_release);
	atomic_store_explicit(&r->code_epoch, ep, memory_order_release);
}

/* As in invalidate_ranges, reject the entire interval on any bad slot.
	Only check the snapshot if the caller would actually consume it. */
static bool snapshot(ring *r, uint64_t from, uint64_t to) {
	uint64_t first[SLOTS], last[SLOTS];
	if (to <= from || to - from > SLOTS)
		return false;
	for (uint64_t i = 0; i < to - from; ++i) {
		uint64_t ep = from + i + 1;
		slot *s = &r->slots[ep & (SLOTS - 1)];
		uint64_t before = atomic_load_explicit(&s->epoch, memory_order_acquire);
		first[i] = atomic_load_explicit(&s->first, memory_order_relaxed);
		last[i] = atomic_load_explicit(&s->last, memory_order_relaxed);
		atomic_thread_fence(memory_order_acquire);
		uint64_t after = atomic_load_explicit(&s->epoch, memory_order_relaxed);
		if (before != ep || after != ep || last[i] == UINT64_MAX || first[i] > last[i])
			return false;
	}
	for (uint64_t i = 0; i < to - from; ++i) {
		uint64_t ep = from + i + 1;
		assert(first[i] == 10 * ep && last[i] == 100 - 10 * ep);
	}
	return true;
}

static void step(unsigned round, unsigned actor) {
	ring *r = &rings[round];
	if (actor == 0) {
		for (unsigned i = 0; i < SLOTS + 1; ++i)
			publish(r);
	} else {
		uint64_t to = atomic_load_explicit(&r->code_epoch, memory_order_acquire);
		if (snapshot(r, 0, to))
			assert(to <= SLOTS);
	}
}

static void check_final(unsigned round) {
	ring *r = &rings[round];
	uint64_t to = atomic_load_explicit(&r->code_epoch, memory_order_acquire);
	assert(to == 3);
	assert(!snapshot(r, 0, to)); /* lag exceeds ring capacity */
	assert(!snapshot(r, 0, 1)); /* stale snapshot, slot overwritten */
	assert(snapshot(r, 1, to)); /* exactly one complete ring */
}

int main(void) {
	return exercise(2);
}
