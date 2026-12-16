/* shared_rx.c and chain.c. The signal reader may only inspect immutable
	fields. A peer can retain a guarded entry even after it is unlinked. */
#include "stress.h"

typedef struct {
	unsigned pc, size;
	uint8_t code[2];
	bool dead, superseded;
} block;

typedef struct {
	block guarded;
	_Atomic(block *) slot;
	atomic_uint block_count;
	atomic_uint vm_code, code_epoch, inval_epoch;
} pool;

static pool pools[ROUNDS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void fault_lookup(pool *p) {
	if (!atomic_load_explicit(&p->block_count, memory_order_acquire))
		return;
	block *b = atomic_load_explicit(&p->slot, memory_order_acquire);
	assert(b == &p->guarded);
	assert(b->pc == 0x1000 && b->size == 2);
	assert(b->code[0] == 1 && b->code[1] == 0x45);
}

/* Epoch 1 touches an unrelated page. Epoch 2 hits the old guarded PC.
	Both the publishing thread and a peer may be first to synchronize. */
static void sync_pool(pool *p) {
	unsigned vm = atomic_load_explicit(&p->vm_code, memory_order_acquire);
	if (atomic_load_explicit(&p->code_epoch, memory_order_acquire) == vm)
		return;
	assert(pthread_mutex_lock(&lock) == 0);
	unsigned old = atomic_load_explicit(&p->code_epoch, memory_order_relaxed);
	if (old != vm) {
		block *b = &p->guarded;
		if ((!b->dead || b->superseded) && (vm == 2 || vm < old)) {
			b->dead = true;
			b->superseded = false;
			atomic_fetch_add_explicit(&p->inval_epoch, 1, memory_order_release);
		}
		atomic_store_explicit(&p->code_epoch, vm, memory_order_release);
	}
	assert(pthread_mutex_unlock(&lock) == 0);
}

static void step(unsigned round, unsigned actor) {
	pool *p = &pools[round];
	if (actor == 0) {
		block *b = &p->guarded;
		b->pc = 0x1000;
		b->size = 2;
		b->code[0] = 1;
		b->code[1] = 0x45;
		atomic_thread_fence(memory_order_release);
		atomic_store_explicit(&p->slot, b, memory_order_release);
		atomic_store_explicit(&p->block_count, 1, memory_order_release);

		assert(pthread_mutex_lock(&lock) == 0);
		b->superseded = true;
		b->dead = true;
		assert(pthread_mutex_unlock(&lock) == 0);
		atomic_store_explicit(&p->vm_code, 1, memory_order_release);
		sync_pool(p);
		assert(atomic_load_explicit(&p->inval_epoch, memory_order_acquire) == 0);
		atomic_store_explicit(&p->vm_code, 2, memory_order_release);
		sync_pool(p);
	} else {
		fault_lookup(p);
		/* c64_chain_sync starts with a cached code and inval epoch of
			zero. It must re-read inval_epoch after the shared sync. */
		unsigned vm = atomic_load_explicit(&p->vm_code, memory_order_acquire);
		unsigned inval = atomic_load_explicit(&p->inval_epoch, memory_order_acquire);
		if (vm != 0) {
			sync_pool(p);
			inval = atomic_load_explicit(&p->inval_epoch, memory_order_acquire);
		}
		if (vm == 2)
			assert(inval == 1);
	}
}

static void check_final(unsigned round) {
	pool *p = &pools[round];
	assert(atomic_load_explicit(&p->block_count, memory_order_acquire) == 1);
	fault_lookup(p);
	assert(p->guarded.dead && !p->guarded.superseded);
	assert(atomic_load_explicit(&p->inval_epoch, memory_order_acquire) == 1);
}

int main(void) {
	return exercise(2);
}
