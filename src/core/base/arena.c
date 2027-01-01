#define _GNU_SOURCE
#include "core/base/arena.h"
#include "core/base/checked.h"
#include <stdlib.h>
#ifdef __linux__
#include <pthread.h>
#include <sys/mman.h>
#endif

c64_status c64_arena_init(c64_arena *arena, void *storage, size_t capacity) {
	if (arena == nullptr || (capacity != 0 && storage == nullptr)) return C64_ERR_ARGUMENT;
	*arena = (c64_arena){ .base = storage, .capacity = capacity };
	return C64_OK;
}

void *c64_arena_alloc(c64_arena *arena, size_t count, size_t size, size_t alignment) {
	size_t bytes;
	if (arena == nullptr || !c64_is_power_of_two(alignment) ||
		!c64_mul_size(count, size, &bytes) || bytes == 0 || bytes > arena->capacity - arena->used)
		return nullptr;

	uint8_t *cursor = arena->base + arena->used;
	const size_t padding = (0u - (uintptr_t)cursor) & (alignment - 1);
	if (padding > arena->capacity - arena->used - bytes) return nullptr;
	arena->used += padding + bytes;
	return cursor + padding;
}

bool c64_arena_rewind(c64_arena *arena, size_t mark) {
	if (arena == nullptr || mark > arena->used) return false;
	arena->used = mark;
	return true;
}

#ifdef __linux__
enum { C64_HOST_SCRATCH_CAP = 1u << 20 };

typedef struct {
	uint8_t *base;
	size_t cap;
	size_t used;
	uint64_t epoch;
	bool dirty;
} c64_tls_scratch;

static uint64_t scratch_fork_epoch = 1;
static pthread_once_t scratch_once = PTHREAD_ONCE_INIT;
static pthread_key_t scratch_key;
static bool scratch_key_ready;
static thread_local c64_tls_scratch tls_scratch;

void c64_host_scratch_fork_child(void) {
	__atomic_fetch_add(&scratch_fork_epoch, 1u, __ATOMIC_RELEASE);
}

static void scratch_thread_exit(void *arg) {
	c64_tls_scratch *s = arg;
	if (!s || !s->base)
		return;
	if (s->epoch == __atomic_load_n(&scratch_fork_epoch, __ATOMIC_ACQUIRE))
		munmap(s->base, s->cap);
	s->base = nullptr;
	s->cap = 0;
	s->used = 0;
}

static void scratch_init_once(void) {
	if (pthread_key_create(&scratch_key, scratch_thread_exit) == 0)
		scratch_key_ready = true;
	(void)pthread_atfork(nullptr, nullptr, c64_host_scratch_fork_child);
}

/* Thread-local MADV_DONTFORK bump arena for large transient compile structs
	(rv_emitter, c64_ir storage, c64_artifact). Keeps the host C stack compact
	so fork() and exit_mmap() do not duplicate or tear down hundreds of KiB of
	dead stack pages. */
void *c64_host_scratch_push(size_t bytes, size_t *mark) {
	size_t need = (bytes + 63u) & ~(size_t)63u;
	if (!need)
		need = 64u;
	uint64_t cur = __atomic_load_n(&scratch_fork_epoch, __ATOMIC_ACQUIRE);
	if (tls_scratch.epoch != cur) {
		tls_scratch.base = nullptr;
		tls_scratch.cap = 0;
		tls_scratch.used = 0;
		tls_scratch.epoch = cur;
	}
	if (!tls_scratch.base && need <= C64_HOST_SCRATCH_CAP) {
		pthread_once(&scratch_once, scratch_init_once);
		void *p = mmap(nullptr, C64_HOST_SCRATCH_CAP, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p != MAP_FAILED) {
#ifdef MADV_DONTFORK
			(void)madvise(p, C64_HOST_SCRATCH_CAP, MADV_DONTFORK);
#endif
			tls_scratch.base = p;
			tls_scratch.cap = C64_HOST_SCRATCH_CAP;
			tls_scratch.used = 0;
			tls_scratch.epoch = cur;
			if (scratch_key_ready)
				(void)pthread_setspecific(scratch_key, &tls_scratch);
		}
	}
	if (tls_scratch.base && need <= tls_scratch.cap - tls_scratch.used) {
		*mark = tls_scratch.used;
		void *out = tls_scratch.base + tls_scratch.used;
		tls_scratch.used += need;
		tls_scratch.dirty = true;
		return out;
	}
	*mark = SIZE_MAX;
	return malloc(need);
}

void c64_host_scratch_pop(void *ptr, size_t mark) {
	if (mark == SIZE_MAX) {
		free(ptr);
		return;
	}
	uint64_t cur = __atomic_load_n(&scratch_fork_epoch, __ATOMIC_ACQUIRE);
	if (tls_scratch.epoch == cur && mark <= tls_scratch.used)
		tls_scratch.used = mark;
}

void c64_host_scratch_trim(void) {
	uint64_t cur = __atomic_load_n(&scratch_fork_epoch, __ATOMIC_ACQUIRE);
	if (tls_scratch.epoch == cur && tls_scratch.base && tls_scratch.used == 0 &&
		tls_scratch.dirty) {
		(void)madvise(tls_scratch.base, tls_scratch.cap, MADV_DONTNEED);
		tls_scratch.dirty = false;
	}
}
#else
void *c64_host_scratch_push(size_t bytes, size_t *mark) {
	*mark = SIZE_MAX;
	return malloc(bytes ? bytes : 1u);
}

void c64_host_scratch_pop(void *ptr, size_t mark) {
	(void)mark;
	free(ptr);
}

void c64_host_scratch_trim(void) {
}
#endif
