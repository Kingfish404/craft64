#include "compiler/compiler.h"
#include "base/endian.h"
#include <string.h>

size_t c64_freeze_encode(const c64_frozen *r, uint8_t out[static C64_FROZEN_MAX]) {
    const c64_block_key *k = &r->key;
    if (!k->count || k->count > C64_BLOCK_INSNS)
        return 0;
    memset(out, 0, 144);
    memcpy(out, "C64REQ", 6);
    c64_store_le32(out + 8, 1);
    c64_store_le32(out + 12, k->abi);
    c64_store_le32(out + 16, k->exact);
    c64_store_le32(out + 20, k->flags);
    c64_store_le32(out + 24, k->count);
    c64_store_le64(out + 32, k->pc.value);
    c64_store_le64(out + 40, k->mapping_epoch);
    c64_store_le64(out + 48, k->generation);
    memcpy(out + 56, k->profile.bytes, 32);
    memcpy(out + 88, k->image.bytes, 32);
    c64_store_le32(out + 120, r->profile.schema);
    c64_store_le32(out + 124, r->profile.arch);
    c64_store_le32(out + 128, r->profile.byte_order);
    c64_store_le32(out + 132, r->profile.features);
    c64_store_le32(out + 136, r->profile.page_size);
    out[140] = r->profile.va_bits;
    for (unsigned i = 0; i < k->count; ++i)
        c64_store_le32(out + 144 + 4 * i, k->source[i]);
    return 144 + 4 * k->count;
}

bool c64_freeze_decode(c64_byte_span wire, c64_frozen *out) {
    const uint8_t *p = wire.data;
    if (wire.size < 144 || memcmp(p, "C64REQ\0", 8) || c64_load_le32(p + 8) != 1 || c64_load_le32(p + 28) ||
        c64_load_le32(p + 140) > 255)
        return false;
    c64_frozen r = {.profile = {c64_load_le32(p + 120), c64_load_le32(p + 124), c64_load_le32(p + 128),
                                c64_load_le32(p + 132), c64_load_le32(p + 136), p[140]}};
    c64_block_key *k = &r.key;
    k->count = c64_load_le32(p + 24);
    k->abi = c64_load_le32(p + 12);
    k->exact = c64_load_le32(p + 16);
    k->flags = c64_load_le32(p + 20);
    k->pc.value = c64_load_le64(p + 32);
    k->mapping_epoch = c64_load_le64(p + 40);
    k->generation = c64_load_le64(p + 48);
    memcpy(k->image.bytes, p + 88, 32);
    memcpy(k->profile.bytes, p + 56, 32);
    c64_digest id;
    if (!k->count || k->count > C64_BLOCK_INSNS || wire.size != 144 + 4 * k->count ||
        k->abi != C64_NATIVE_ABI || k->exact > 1 || k->pc.value % 4 || !k->mapping_epoch ||
        !k->generation ||
        (k->flags & ~(unsigned)(C64_MODE_MASK | C64_DEAD_TAKEN | C64_DEAD_NEXT | C64_DEAD_SIDE_MASK)) ||
        c64_profile_identity(&r.profile, &id) != C64_OK || memcmp(id.bytes, k->profile.bytes, 32))
        return false;
    for (unsigned i = 0; i < k->count; ++i)
        k->source[i] = c64_load_le32(p + 144 + 4 * i);
    *out = r;
    return true;
}
