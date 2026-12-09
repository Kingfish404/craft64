#include "craft64/context.h"
#include "base/endian.h"

#include <string.h>

/* The wire record is independent of native padding and alignment. */
enum {
    wire_x = 16, wire_sp = 264, wire_pc = 272, wire_nzcv = 280, wire_v = 288,
    wire_fpcr = 800, wire_fpsr = 804, wire_tls = 808, wire_control = 816
};
static const uint8_t magic[8] = "C64VCTX";
static_assert(wire_control + 4 * 8 == C64_CONTEXT_WIRE_SIZE);

c64_status c64_context_init(c64_guest_context *context, c64_guest_pc pc) {
    if (context == nullptr) return C64_ERR_ARGUMENT;
    if ((pc.value & 3) != 0) return C64_ERR_ALIGNMENT;
    *context = (c64_guest_context){ .pc = pc };
    return C64_OK;
}

c64_status c64_context_validate(const c64_guest_context *context) {
    if (context == nullptr) return C64_ERR_ARGUMENT;
    if ((context->pc.value & 3) != 0) return C64_ERR_ALIGNMENT;
    if ((context->nzcv & UINT32_C(0x0fffffff)) != 0) return C64_ERR_FORMAT;
    return C64_OK;
}

c64_status c64_context_encode(const c64_guest_context *context, uint8_t *out, size_t capacity) {
    const c64_status status = c64_context_validate(context);
    if (status != C64_OK) return status;
    if (out == nullptr) return C64_ERR_ARGUMENT;
    if (capacity < C64_CONTEXT_WIRE_SIZE) return C64_ERR_CAPACITY;
    uint8_t record[C64_CONTEXT_WIRE_SIZE] = {0};
    memcpy(record, magic, sizeof(magic));
    c64_store_le16(record + 8, C64_CONTEXT_VERSION);
    for (size_t i = 0; i < 31; ++i) c64_store_le64(record + wire_x + 8 * i, context->x[i]);
    c64_store_le64(record + wire_sp, context->sp);
    c64_store_le64(record + wire_pc, context->pc.value);
    record[wire_nzcv] = (uint8_t)(context->nzcv >> 28);
    for (size_t i = 0; i < 32; ++i) {
        c64_store_le64(record + wire_v + 16 * i, context->v[i].lo);
        c64_store_le64(record + wire_v + 16 * i + 8, context->v[i].hi);
    }
    c64_store_le32(record + wire_fpcr, context->fpcr);
    c64_store_le32(record + wire_fpsr, context->fpsr);
    c64_store_le64(record + wire_tls, context->tpidr_el0);
    c64_store_le64(record + wire_control, context->pending_signals);
    c64_store_le64(record + wire_control + 8, context->exclusive_address);
    c64_store_le64(record + wire_control + 16, context->fp_mode_epoch);
    c64_store_le64(record + wire_control + 24, context->invalidation_epoch);
    memcpy(out, record, sizeof(record));
    return C64_OK;
}

c64_status c64_context_decode(c64_byte_span record, c64_guest_context *out) {
    const uint8_t *p = record.data;
    if (out == nullptr || p == nullptr) return C64_ERR_ARGUMENT;
    if (record.size != C64_CONTEXT_WIRE_SIZE || memcmp(p, magic, sizeof(magic)) != 0)
        return C64_ERR_FORMAT;
    if (c64_load_le16(p + 8) != C64_CONTEXT_VERSION) return C64_ERR_UNSUPPORTED;
    for (size_t i = 10; i < wire_x; ++i)
        if (p[i] != 0) return C64_ERR_FORMAT;
    if (c64_load_le64(p + wire_nzcv) > 15) return C64_ERR_FORMAT;

    c64_guest_context value = { .pc = { c64_load_le64(p + wire_pc) } };
    for (size_t i = 0; i < 31; ++i) value.x[i] = c64_load_le64(p + wire_x + 8 * i);
    value.sp = c64_load_le64(p + wire_sp);
    value.nzcv = (uint32_t)p[wire_nzcv] << 28;
    for (size_t i = 0; i < 32; ++i) {
        value.v[i].lo = c64_load_le64(p + wire_v + 16 * i);
        value.v[i].hi = c64_load_le64(p + wire_v + 16 * i + 8);
    }
    value.fpcr = c64_load_le32(p + wire_fpcr);
    value.fpsr = c64_load_le32(p + wire_fpsr);
    value.tpidr_el0 = c64_load_le64(p + wire_tls);
    value.pending_signals = c64_load_le64(p + wire_control);
    value.exclusive_address = c64_load_le64(p + wire_control + 8);
    value.fp_mode_epoch = c64_load_le64(p + wire_control + 16);
    value.invalidation_epoch = c64_load_le64(p + wire_control + 24);
    const c64_status status = c64_context_validate(&value);
    if (status == C64_OK) *out = value;
    return status;
}
