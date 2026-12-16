/* shm.c and shm_codec.c. Two different keys collide in both indexes.
	A successful push into the source index precedes the PC push. The
	source reader must never depend on next_pc_off8 already being set. */
#include "stress.h"

enum { SOURCE, PC, INDEXES, CAPACITY = 2 };
typedef struct {
	atomic_uint next[INDEXES];
	unsigned key, req_count, built_count, word_count;
	uint32_t source, word;
} entry;

typedef struct {
	atomic_uint alloc_pos, head[INDEXES], entries;
	entry data[CAPACITY];
} region;

static region regions[ROUNDS];

/* Offsets here count fixed-size records. Zero is the empty head. */
static unsigned scan(region *r, unsigned index) {
	unsigned off = atomic_load_explicit(&r->head[index], memory_order_acquire);
	unsigned keys = 0;
	for (unsigned n = 0; off && n < CAPACITY; ++n) {
		assert(off <= CAPACITY);
		entry *e = &r->data[off - 1];
		assert(e->req_count == 1 && e->built_count == 1 && e->word_count == 1);
		assert(e->key < CAPACITY);
		assert(e->source == 0x91000400u + e->key);
		assert(e->word == 0x00150513u + (e->key << 7));
		assert(!(keys & (1u << e->key)));
		keys |= 1u << e->key;
		off = atomic_load_explicit(&e->next[index], memory_order_acquire);
	}
	assert(off == 0);
	return keys;
}

static void push(region *r, unsigned index, unsigned off) {
	atomic_uint *head = &r->head[index];
	unsigned prev = atomic_load_explicit(head, memory_order_acquire);
	/* With one competing insertion, at most one strong CAS can fail. */
	for (unsigned attempt = 0; attempt < CAPACITY; ++attempt) {
		atomic_store_explicit(&r->data[off - 1].next[index], prev, memory_order_relaxed);
		if (atomic_compare_exchange_strong_explicit(head, &prev, off, memory_order_release,
													memory_order_acquire))
			return;
	}
	assert(false);
}

static void step(unsigned round, unsigned actor) {
	region *r = &regions[round];
	if (actor == CAPACITY) {
		unsigned pc = scan(r, PC);
		unsigned source = scan(r, SOURCE);
		assert((pc & ~source) == 0);
		return;
	}
	/* Fixed-size successful shm_alloc reservations, no reclamation. */
	unsigned i = atomic_fetch_add_explicit(&r->alloc_pos, 1, memory_order_relaxed);
	assert(i < CAPACITY);
	entry *e = &r->data[i];
	e->key = actor;
	e->req_count = e->built_count = e->word_count = 1;
	e->source = 0x91000400u + actor;
	e->word = 0x00150513u + (actor << 7);
	push(r, SOURCE, i + 1);
	push(r, PC, i + 1);
	atomic_fetch_add_explicit(&r->entries, 1, memory_order_relaxed);
}

static void check_final(unsigned round) {
	region *r = &regions[round];
	assert(atomic_load_explicit(&r->entries, memory_order_relaxed) == CAPACITY);
	assert(scan(r, SOURCE) == 3);
	assert(scan(r, PC) == 3);
}

int main(void) {
	return exercise(3);
}
