#ifndef C64_ARENA_H
#define C64_ARENA_H

#include "craft64/types.h"

/* A worker borrows a fixed byte buffer. Reset/rewind invalidate allocations
	beyond the new cursor. Alignment is relative to the actual buffer address. */
typedef struct {
	uint8_t *base;
	size_t capacity;
	size_t used;
} c64_arena;

[[nodiscard]] c64_status c64_arena_init(c64_arena *arena, void *storage, size_t capacity);
[[nodiscard]] void *c64_arena_alloc(c64_arena *arena, size_t count, size_t size, size_t alignment);
[[nodiscard]] bool c64_arena_rewind(c64_arena *arena, size_t mark);

static inline size_t c64_arena_mark(const c64_arena *arena) { return arena->used; }
static inline void c64_arena_reset(c64_arena *arena) { arena->used = 0; }

void *c64_host_scratch_push(size_t bytes, size_t *mark);
void c64_host_scratch_pop(void *ptr, size_t mark);
void c64_host_scratch_trim(void);
#ifdef __linux__
/* Raw process clones must invalidate MADV_DONTFORK storage just like fork(). */
void c64_host_scratch_fork_child(void);
#endif

#endif
