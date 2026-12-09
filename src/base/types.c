#include "craft64/types.h"
#include "base/checked.h"

const char *c64_status_string(c64_status status) {
    static const char *const names[] = {
        [C64_OK] = "ok", [C64_ERR_ARGUMENT] = "invalid_argument", [C64_ERR_OVERFLOW] = "overflow",
        [C64_ERR_CAPACITY] = "capacity", [C64_ERR_NOMEM] = "out_of_memory", [C64_ERR_UNSUPPORTED] = "unsupported",
        [C64_ERR_FORMAT] = "invalid_format", [C64_ERR_ALIGNMENT] = "misaligned", [C64_ERR_PERMISSION] = "permission_denied",
        [C64_ERR_NOT_FOUND] = "not_found", [C64_ERR_ENGINE_UNAVAILABLE] = "engine_unavailable",
        [C64_ERR_INTERNAL] = "internal_error", [C64_ERR_TIMEOUT] = "timeout", [C64_ERR_CANCELLED] = "cancelled"
    };
    return (unsigned)status < sizeof(names) / sizeof(names[0]) && names[status] ? names[status] : "unknown_status";
}

c64_status c64_range_make(c64_guest_address start, c64_byte_count size, c64_guest_range *out) {
    if (out == nullptr) return C64_ERR_ARGUMENT;
    uint64_t end;
    if (!c64_add_u64(start.value, size.value, &end)) return C64_ERR_OVERFLOW;
    *out = (c64_guest_range){ start, size };
    return C64_OK;
}
