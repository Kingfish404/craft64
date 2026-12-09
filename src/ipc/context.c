#include "ipc/wire.h"
#include "base/endian.h"

bool c64_run_encode(c64_budget budget, const c64_guest_context *ctx, uint8_t *data) {
    c64_store_le64(data, budget.present);
    c64_store_le64(data + 8, budget.instructions);
    return c64_context_encode(ctx, data + 16, C64_CONTEXT_WIRE_SIZE) == C64_OK;
}
bool c64_run_decode(c64_byte_span bytes, c64_budget *budget, c64_guest_context *ctx) {
    if (bytes.size != 16 + C64_CONTEXT_WIRE_SIZE || c64_load_le64(bytes.data) > 1 ||
        c64_context_decode((c64_byte_span){bytes.data + 16, C64_CONTEXT_WIRE_SIZE}, ctx) != C64_OK)
        return false;
    *budget = (c64_budget){bytes.data[0] != 0, c64_load_le64(bytes.data + 8)};
    return true;
}
