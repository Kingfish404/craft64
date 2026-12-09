#include "executor/executor.h"
#include "base/endian.h"

c64_status c64_remote_map(c64_remote *r, unsigned op, c64_guest_range range, unsigned perm,
                          uint64_t epoch) {
    uint8_t data[C64_MAP_BYTES] = {0};
    c64_store_le64(data, epoch);
    c64_store_le64(data + 8, range.start.value);
    c64_store_le64(data + 16, range.size.value);
    c64_store_le32(data + 24, perm);
    size_t n;
    return c64_exchange(r, C64_MAP, op, (c64_byte_span){data, sizeof(data)}, nullptr, 0, &n);
}
bool c64_serve_map(c64_engine *e, c64_vm **stage, unsigned op, c64_byte_span req, c64_status *st) {
    if (req.size != C64_MAP_BYTES || c64_load_le64(req.data) != e->vm->mapping_epoch ||
        c64_load_le32(req.data + 28))
        return false;
    c64_guest_range range = {{c64_load_le64(req.data + 8)}, {c64_load_le64(req.data + 16)}};
    unsigned perm = c64_load_le32(req.data + 24);
    if (perm > 7 || (*stage && op != C64_MAP_COMMIT && op != C64_MAP_ABORT))
        return false;
    switch (op) {
    case C64_MAP_NEW:
        *st = c64_vm_map(e->vm, range, perm);
        break;
    case C64_MAP_PROTECT:
        *st = c64_vm_protect(e->vm, range, perm);
        break;
    case C64_MAP_REMOVE:
        if (perm)
            return false;
        *st = c64_vm_unmap(e->vm, range);
        break;
    case C64_MAP_STAGE:
        *st = c64_vm_create(e->profile.va_bits, stage);
        if (*st == C64_OK)
            *st = c64_vm_map(*stage, range, perm);
        if (*st != C64_OK) {
            c64_vm_destroy(*stage);
            *stage = nullptr;
        }
        break;
    case C64_MAP_COMMIT:
    case C64_MAP_ABORT:
        if (!*stage || range.size.value || range.start.value || perm > (unsigned)(op == C64_MAP_COMMIT))
            return false;
        if (op == C64_MAP_COMMIT)
            *st = c64_vm_install(e->vm, *stage, perm != 0);
        c64_vm_destroy(*stage);
        *stage = nullptr;
        break;
    default:
        return false;
    }
    return true;
}
