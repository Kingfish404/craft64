#include "executor/executor.h"
#include "base/checked.h"
#include "base/endian.h"
#include <string.h>

static c64_status transfer(c64_remote *r, unsigned op, uint64_t addr, void *data, size_t size,
                           c64_access access, unsigned alignment, c64_fault *fault) {
    uint8_t packet[C64_PACKET_MAX];
    c64_store_le64(packet, addr);
    c64_store_le64(packet + 8, size);
    c64_store_le32(packet + 16, access);
    c64_store_le32(packet + 20, alignment);
    size_t payload = 0, n;
    if (op == C64_BUF_WRITE || op == C64_BUF_STAGE) {
        payload = size;
        memcpy(packet + C64_BUF_HEADER, data, size);
    }
    c64_status st = c64_exchange(r, C64_BUFFER, op, (c64_byte_span){packet, C64_BUF_HEADER + payload},
                                 packet, sizeof(packet), &n);
    if (r->poisoned)
        return st;
    if (st != C64_OK) {
        if (n != 16 || c64_load_le32(packet + 8) > C64_FAULT_ALIGNMENT || c64_load_le32(packet + 12))
            return c64_remote_poison(r);
        if (fault)
            *fault = (c64_fault){{c64_load_le64(packet)}, access, c64_load_le32(packet + 8), {size}};
    } else if (n != (op == C64_BUF_READ || op == C64_BUF_FETCH ? size : 0))
        return c64_remote_poison(r);
    else if (n)
        memcpy(data, packet, n);
    return st;
}
c64_status c64_remote_buffer(c64_remote *r, unsigned op, uint64_t addr, void *data, size_t size,
                             c64_access access, unsigned alignment, c64_fault *fault) {
    if (size > 16u * 1024 * 1024 || size > UINT64_MAX - addr)
        return C64_ERR_CAPACITY;
    if (size <= C64_BUF_CHUNK || op == C64_BUF_PROBE)
        return transfer(r, op, addr, data, size, access, alignment, fault);
    c64_status st = transfer(r, C64_BUF_PROBE, addr, nullptr, size, access, alignment, fault);
    for (size_t pos = 0; st == C64_OK && pos < size;) {
        size_t chunk = size - pos > C64_BUF_CHUNK ? C64_BUF_CHUNK : size - pos;
        st = transfer(r, op, addr + pos, (uint8_t *)data + pos, chunk, access, alignment, fault);
        pos += chunk;
    }
    return st;
}
bool c64_serve_buffer(c64_vm *vm, c64_vm *stage, unsigned op, c64_byte_span req, uint8_t *reply, size_t *n,
                      c64_status *st) {
    if (req.size < C64_BUF_HEADER || ((op == C64_BUF_STAGE) != (stage != nullptr)))
        return false;
    uint64_t addr = c64_load_le64(req.data), size = c64_load_le64(req.data + 8);
    unsigned access = c64_load_le32(req.data + 16), alignment = c64_load_le32(req.data + 20);
    if (size > 16u * 1024 * 1024 || (op != C64_BUF_PROBE && size > C64_BUF_CHUNK) ||
        size > UINT64_MAX - addr || access > C64_ACCESS_WRITE || !c64_is_power_of_two(alignment) ||
        (op != C64_BUF_PROBE && alignment != 1) ||
        req.size - C64_BUF_HEADER != (op == C64_BUF_WRITE || op == C64_BUF_STAGE ? size : 0))
        return false;
    c64_fault fault = {0};
    switch (op) {
    case C64_BUF_READ:
        if (access != C64_ACCESS_READ)
            return false;
        *st = c64_vm_read(vm, addr, reply, (size_t)size, &fault);
        *n = (size_t)size;
        break;
    case C64_BUF_FETCH: {
        uint32_t word;
        if (size != 4 || access != C64_ACCESS_FETCH)
            return false;
        *st = c64_vm_fetch(vm, addr, &word, &fault);
        if (*st == C64_OK)
            c64_store_le32(reply, word);
        *n = 4;
        break;
    }
    case C64_BUF_WRITE:
        if (access != C64_ACCESS_WRITE)
            return false;
        *st = c64_vm_write(vm, addr, req.data + C64_BUF_HEADER, (size_t)size, &fault);
        break;
    case C64_BUF_STAGE: {
        c64_page *page = c64_translate_page(stage, addr / C64_PAGE_SIZE);
        if (access != C64_ACCESS_WRITE || !page || (addr % C64_PAGE_SIZE) || size != C64_PAGE_SIZE)
            return false;
        if (!c64_page_materialize(stage, page))
            return false;
        page->zero_clean = false;
        memcpy(c64_page_data(stage, page), req.data + C64_BUF_HEADER, C64_PAGE_SIZE);
        break;
    }
    case C64_BUF_PROBE:
        *st = c64_vm_probe(vm, addr, (size_t)size, access, alignment, &fault);
        break;
    default:
        return false;
    }
    if (*st != C64_OK) {
        c64_store_le64(reply, fault.address.value);
        c64_store_le64(reply + 8, fault.kind);
        *n = 16;
    }
    return true;
}
