#include "executor/executor.h"

c64_status c64_exec_read(c64_vm *vm, uint64_t addr, void *data, size_t size, c64_fault *fault) {
    return vm->remote
               ? c64_remote_buffer(vm->remote, C64_BUF_READ, addr, data, size, C64_ACCESS_READ, 1, fault)
               : c64_vm_read(vm, addr, data, size, fault);
}
c64_status c64_exec_write(c64_vm *vm, uint64_t addr, const void *data, size_t size, c64_fault *fault) {
    return vm->remote ? c64_remote_buffer(vm->remote, C64_BUF_WRITE, addr, (void *)data, size,
                                          C64_ACCESS_WRITE, 1, fault)
                      : c64_vm_write(vm, addr, data, size, fault);
}
c64_status c64_exec_probe(c64_vm *vm, uint64_t addr, size_t size, c64_access access, unsigned alignment,
                          c64_fault *fault) {
    return vm->remote
               ? c64_remote_buffer(vm->remote, C64_BUF_PROBE, addr, nullptr, size, access, alignment, fault)
               : c64_vm_probe(vm, addr, size, access, alignment, fault);
}
static c64_status map(c64_vm *vm, unsigned op, c64_guest_range range, unsigned perm) {
    if (vm->remote) {
        c64_status st = c64_remote_map(vm->remote, op, range, perm, vm->mapping_epoch);
        if (st != C64_OK)
            return st;
    }
    c64_status st = op == C64_MAP_NEW      ? c64_vm_map(vm, range, perm)
                    : op == C64_MAP_REMOVE ? c64_vm_unmap(vm, range)
                                           : c64_vm_protect(vm, range, perm);
    return vm->remote && st != C64_OK ? c64_remote_poison(vm->remote) : st;
}
c64_status c64_exec_map(c64_vm *vm, c64_guest_range r, unsigned perm) {
    return map(vm, C64_MAP_NEW, r, perm);
}
c64_status c64_exec_protect(c64_vm *vm, c64_guest_range r, unsigned perm) {
    return map(vm, C64_MAP_PROTECT, r, perm);
}
c64_status c64_exec_unmap(c64_vm *vm, c64_guest_range r) {
    return map(vm, C64_MAP_REMOVE, r, 0);
}
c64_status c64_exec_install(c64_vm *vm, c64_vm *staged, bool replace) {
    if (!vm->remote || !staged->count)
        return c64_vm_install(vm, staged, replace);
    c64_guest_range range = {{staged->pages[0]->number * C64_PAGE_SIZE}, {staged->count * C64_PAGE_SIZE}};
    c64_status st =
        c64_remote_map(vm->remote, C64_MAP_STAGE, range, staged->pages[0]->permissions, vm->mapping_epoch);
    if (st != C64_OK)
        return st;
    for (size_t i = 0; i < staged->count && st == C64_OK; ++i) {
        c64_page *p = staged->pages[i];
        if (p->number != staged->pages[0]->number + i || p->permissions != staged->pages[0]->permissions)
            st = C64_ERR_FORMAT;
        else
            st = c64_remote_buffer(vm->remote, C64_BUF_STAGE, p->number * C64_PAGE_SIZE, p->data,
                                   C64_PAGE_SIZE, C64_ACCESS_WRITE, 1, nullptr);
    }
    c64_status commit = c64_remote_map(vm->remote, st == C64_OK ? C64_MAP_COMMIT : C64_MAP_ABORT,
                                       (c64_guest_range){0}, st == C64_OK && replace, vm->mapping_epoch);
    if (st != C64_OK || commit != C64_OK)
        return st != C64_OK ? st : commit;
    st = c64_vm_install(vm, staged, replace);
    return st == C64_OK ? st : c64_remote_poison(vm->remote);
}
