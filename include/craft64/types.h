#ifndef C64_TYPES_H
#define C64_TYPES_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

static_assert(CHAR_BIT == 8);

#define C64_PAGE_SIZE UINT32_C(4096)
#define C64_VERSION "0.1.0"

typedef struct { uint64_t value; } c64_guest_address;
typedef struct { uint64_t value; } c64_guest_pc;
typedef struct { uint64_t value; } c64_byte_count;
typedef struct { uint64_t value; } c64_page_number;
typedef struct { uint32_t value; } c64_slot;
typedef struct { uint32_t value; } c64_code_offset;

typedef struct {
    c64_guest_address start;
    c64_byte_count size;
} c64_guest_range;

/* A span borrows its storage. An empty span may have a null data pointer. */
typedef struct {
    const uint8_t *data;
    size_t size;
} c64_byte_span;

typedef struct { uint8_t bytes[32]; } c64_digest;

typedef enum {
    C64_OK,
    C64_ERR_ARGUMENT,
    C64_ERR_OVERFLOW,
    C64_ERR_CAPACITY,
    C64_ERR_NOMEM,
    C64_ERR_UNSUPPORTED,
    C64_ERR_FORMAT,
    C64_ERR_ALIGNMENT,
    C64_ERR_PERMISSION,
    C64_ERR_NOT_FOUND,
    C64_ERR_ENGINE_UNAVAILABLE,
    C64_ERR_INTERNAL, C64_ERR_TIMEOUT, C64_ERR_CANCELLED
} c64_status;

[[nodiscard]] const char *c64_status_string(c64_status status);
[[nodiscard]] c64_status c64_range_make(c64_guest_address start, c64_byte_count size,
                                         c64_guest_range *out);

[[nodiscard]] static inline c64_page_number c64_page_of(c64_guest_address address) {
    return (c64_page_number){ address.value / C64_PAGE_SIZE };
}

#endif
