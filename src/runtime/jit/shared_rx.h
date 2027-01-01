#ifndef C64_JIT_SHARED_RX_H
#define C64_JIT_SHARED_RX_H

#include "runtime/jit/jit.h"

typedef struct c64_shared_rx c64_shared_rx;

c64_shared_rx *c64_shared_rx_create(void);
c64_shared_rx *c64_shared_rx_retain(c64_shared_rx *srx);
void c64_shared_rx_release(c64_shared_rx *srx);

/* Lock-free async-signal-safe lookup for SIGSEGV/SIGBUS/SIGURG handlers. */
const c64_fault_map *c64_shared_rx_fault_map(const c64_shared_rx *srx, uintptr_t pc);
bool c64_shared_rx_contains(const c64_shared_rx *srx, uintptr_t pc);

/* Eligibility check for publishing a compiled artifact into the shared RX pool. */
bool c64_shared_rx_eligible(const c64_engine *e, const c64_frozen *r, const c64_artifact *a);

/* Look up or publish a shared read-only static block. On hit/publish, fills *out
	with a lightweight thread-local handle (out->shared = true) and marks
	e->jit->icache_dirty if this thread has not fenced past the block's publish epoch. */
bool c64_shared_rx_lookup(c64_engine *e, c64_guest_pc pc, uint64_t generation, unsigned flags,
						c64_jit_block *out);
c64_status c64_shared_rx_publish(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
								bool locally_compiled, bool check_source, c64_jit_block *out);

/* Fallback source lookup for c64_chain_source() when a thread exits from a
	shared block reached via a shared direct link without a local L1 entry. */
bool c64_shared_rx_source(c64_shared_rx *srx, uint64_t pc, unsigned flags, c64_jit_block *out);

/* Populate a write-once lock-free monomorphic shared PIC cell after its first miss.
	Returns true once populated or finalized; when finalize is true and target is not
	a live shared block, seals the cell to 0 so future misses use the hash table. */
bool c64_shared_rx_fill_pic(c64_shared_rx *srx, uint64_t source_pc, unsigned flags,
							uint64_t target_pc, bool finalize);

/* Synchronize VM code_epoch invalidations and handle unguard/flush/fork/stats. */
uint64_t c64_shared_rx_inval_epoch(const c64_shared_rx *srx);
void c64_shared_rx_sync(c64_shared_rx *srx, c64_vm *vm);
void c64_shared_rx_invalidate_pc(c64_shared_rx *srx, uint64_t pc);
void c64_shared_rx_flush_global(c64_shared_rx *srx);
bool c64_shared_rx_has_pending(const c64_shared_rx *srx);
void c64_shared_rx_flush_pending(c64_shared_rx *srx);
void c64_shared_rx_prefork(c64_shared_rx *srx);
void c64_shared_rx_fork_child_keep(c64_shared_rx *srx);
bool c64_shared_rx_reset_if_empty(c64_shared_rx *srx);
size_t c64_shared_rx_bytes(const c64_shared_rx *srx);

#endif
