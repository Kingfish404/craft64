#include "ipc/wire.h"
#include "base/endian.h"
#include <string.h>

bool c64_event_encode(c64_report_view v, const c64_guest_context *ctx, uint8_t *p) {
    memset(p, 0, C64_EVENT_BYTES);
    c64_store_le32(p, v.kind);
    c64_store_le32(p + 4, v.encoding);
    c64_store_le64(p + 8, v.pc.value);
    c64_store_le64(p + 16, v.origin_pc.value);
    c64_store_le64(p + 24, v.instructions);
    c64_store_le64(p + 32, v.fault.address.value);
    c64_store_le64(p + 40, v.fault.size.value);
    p[48] = (uint8_t)v.fault.access;
    p[49] = (uint8_t)v.fault.kind;
    p[50] = v.has_instruction;
    p[51] = v.process_status;
    c64_store_le16(p + 52, v.svc_immediate);
    return c64_context_encode(ctx, p + C64_EVENT_BYTES, C64_CONTEXT_WIRE_SIZE) == C64_OK;
}
bool c64_event_decode(c64_byte_span bytes, c64_report_view *v, c64_guest_context *ctx) {
    const uint8_t *p = bytes.data;
    if (bytes.size != C64_RUN_BYTES || c64_load_le32(p) > C64_EXIT_BREAKPOINT || p[48] > C64_ACCESS_WRITE ||
        p[49] > C64_FAULT_ALIGNMENT || p[50] > 1 || c64_load_le16(p + 54) || c64_load_le64(p + 56))
        return false;
    c64_guest_context next;
    if (c64_context_decode((c64_byte_span){p + C64_EVENT_BYTES, C64_CONTEXT_WIRE_SIZE}, &next) != C64_OK ||
        next.pc.value != c64_load_le64(p + 8))
        return false;
    *ctx = next;
    *v = (c64_report_view){.kind = c64_load_le32(p),
                           .encoding = c64_load_le32(p + 4),
                           .pc = next.pc,
                           .origin_pc = {c64_load_le64(p + 16)},
                           .instructions = c64_load_le64(p + 24),
                           .fault = {{c64_load_le64(p + 32)}, p[48], p[49], {c64_load_le64(p + 40)}},
                           .has_instruction = p[50] != 0,
                           .process_status = p[51],
                           .svc_immediate = c64_load_le16(p + 52)};
    return true;
}
