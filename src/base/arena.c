#include "base/arena.h"
#include "base/checked.h"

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
