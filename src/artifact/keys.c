#include "artifact/artifact.h"
#include "base/digest.h"
#include "base/endian.h"
#include <string.h>
#include "ir/ir.h"

c64_guest_pc c64_key_pc(const c64_block_key *k, uint32_t index) {
    c64_guest_pc p = k->pc;
    uint64_t lr = 0;
    for (uint32_t i = 0; i < index; ++i)
        p = c64_trace_step(p, k->source[i], &lr);
    return p;
}

c64_status c64_block_identity(const c64_block_key *k, c64_digest *out) {
    if (!k || !out || !k->count || k->count > C64_BLOCK_INSNS)
        return C64_ERR_ARGUMENT;
    uint8_t data[112 + 4 * C64_BLOCK_INSNS] = "C64REQ";
    c64_store_le32(data + 8, k->abi);
    c64_store_le32(data + 12, k->exact);
    c64_store_le64(data + 16, k->pc.value);
    c64_store_le64(data + 24, k->mapping_epoch);
    c64_store_le64(data + 32, k->generation);
    memcpy(data + 40, k->profile.bytes, 32);
    memcpy(data + 72, k->image.bytes, 32);
    c64_store_le32(data + 104, k->count);
    c64_store_le32(data + 108, k->flags);
    for (uint32_t i = 0; i < k->count; ++i)
        c64_store_le32(data + 112 + 4 * i, k->source[i]);
    return c64_identity("rv64.scalar.block", C64_NATIVE_ABI, (c64_byte_span){data, 112 + 4 * k->count},
                        out);
}

c64_status c64_artifact_seal(c64_artifact *a) {
    if (!a)
        return C64_ERR_ARGUMENT;
    c64_status st = c64_block_identity(&a->key, &a->identity);
    return st == C64_OK ? c64_artifact_digest(a, &a->digest) : st;
}
