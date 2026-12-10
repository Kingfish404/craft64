#include "vm/vm.h"
#include "base/checked.h"
#include "base/endian.h"
#include <string.h>

static size_t chunk(uint64_t addr, size_t left) {
    size_t available = C64_PAGE_SIZE - (size_t)(addr % C64_PAGE_SIZE);
    return left < available ? left : available;
}

static c64_status probe_unlocked(c64_vm *vm, uint64_t address, size_t size, c64_access access,
                                 unsigned alignment, c64_fault *fault) {
    static const unsigned permissions[] = {C64_PERM_EXEC, C64_PERM_READ, C64_PERM_WRITE};
    if (!vm || (unsigned)access > C64_ACCESS_WRITE || !c64_is_power_of_two(alignment))
        return C64_ERR_ARGUMENT;
    uint64_t addr = address;
    c64_fault_kind kind = C64_FAULT_ALIGNMENT;
    if (addr % alignment == 0) {
        for (size_t left = size; left;) {
            c64_page *page = c64_translate_page(vm, addr / C64_PAGE_SIZE);
            if (!page) {
                kind = C64_FAULT_UNMAPPED;
                goto faulted;
            }
            if (!(page->permissions & permissions[access])) {
                kind = C64_FAULT_PROTECTION;
                goto faulted;
            }
            size_t n = chunk(addr, left);
            addr += n;
            left -= n;
        }
        return C64_OK;
    }
faulted:
    if (fault)
        *fault = (c64_fault){{addr}, access, kind, {size}};
    if (kind == C64_FAULT_UNMAPPED)
        return C64_ERR_NOT_FOUND;
    return kind == C64_FAULT_PROTECTION ? C64_ERR_PERMISSION : C64_ERR_ALIGNMENT;
}

c64_status c64_vm_probe_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access,
                               unsigned alignment, c64_fault *fault) {
    return probe_unlocked(vm, address, size, access, alignment, fault);
}

c64_status c64_vm_probe(c64_vm *vm, uint64_t address, size_t size, c64_access access,
                        unsigned alignment, c64_fault *fault) {
    if (!vm)
        return C64_ERR_ARGUMENT;
    c64_vm_rdlock(vm);
    c64_status st = probe_unlocked(vm, address, size, access, alignment, fault);
    c64_vm_rdunlock(vm);
    return st;
}

uint8_t *c64_vm_host_ptr_locked(c64_vm *vm, uint64_t address, size_t size, c64_access access) {
    if (!size || size > C64_PAGE_SIZE - address % C64_PAGE_SIZE ||
        probe_unlocked(vm, address, size, access, 1, nullptr) != C64_OK)
        return nullptr;
    c64_page *p = c64_translate_page(vm, address / C64_PAGE_SIZE);
    if (access == C64_ACCESS_WRITE) {
        if (!c64_page_materialize(vm, p))
            return nullptr;
        if (p->zero_clean)
            p->zero_clean = false;
    }
    return c64_page_data(vm, p) + address % C64_PAGE_SIZE;
}

uint8_t *c64_vm_host_ptr(c64_vm *vm, uint64_t address, size_t size, c64_access access) {
    if (!vm) return nullptr;
    c64_vm_rdlock(vm);
    uint8_t *ptr = c64_vm_host_ptr_locked(vm, address, size, access);
    c64_vm_rdunlock(vm);
    return ptr;
}

static c64_status read_bytes(c64_vm *vm, uint64_t address, void *out, size_t size, c64_access access,
                             unsigned alignment, c64_fault *fault) {
    if (!vm || (size && !out))
        return C64_ERR_ARGUMENT;
    c64_vm_rdlock(vm);
    if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
        (unsigned)access <= C64_ACCESS_READ && c64_is_power_of_two(alignment) &&
        address % alignment == 0 && address < C64_APERTURE && size <= C64_APERTURE - address) {
        const uint8_t *perm = vm->direct.permissions;
        uint8_t mask = (uint8_t)(access == C64_ACCESS_FETCH ? (C64_PERM_EXEC | C64_PERM_READ)
                                                            : C64_PERM_READ);
        uint64_t first = address >> 12, last = (address + size - 1) >> 12;
        bool ok = true;
        for (uint64_t pg = first; pg <= last; ++pg) {
            if ((perm[pg] & mask) != mask) {
                ok = false;
                break;
            }
        }
        if (ok) {
            memcpy(out, (const void *)(vm->direct.bias + address), size);
            c64_vm_rdunlock(vm);
            return C64_OK;
        }
    }
    c64_status st = probe_unlocked(vm, address, size, access, alignment, fault);
    if (st != C64_OK) {
        c64_vm_rdunlock(vm);
        return st;
    }
    uint8_t *dst = out;
    while (size) {
        size_t n = chunk(address, size);
        c64_page *p = c64_translate_page(vm, address / C64_PAGE_SIZE);
        memcpy(dst, c64_page_data(vm, p) + address % C64_PAGE_SIZE, n);
        dst += n;
        address += n;
        size -= n;
    }
    c64_vm_rdunlock(vm);
    return C64_OK;
}

c64_status c64_vm_read(c64_vm *vm, uint64_t address, void *out, size_t size, c64_fault *fault) {
    return read_bytes(vm, address, out, size, C64_ACCESS_READ, 1, fault);
}

c64_status c64_vm_write(c64_vm *vm, uint64_t address, const void *data, size_t size, c64_fault *fault) {
    if (!vm || (size && !data))
        return C64_ERR_ARGUMENT;
    /* A data write does not change the page array. Concurrent writers to the
       same bytes are a guest data race. Versions are published atomically. */
    c64_vm_rdlock(vm);
    if (!vm->remote && vm->direct.mapping && vm->direct.permissions && size &&
        address < C64_APERTURE && size <= C64_APERTURE - address) {
        const uint8_t *perm = vm->direct.permissions;
        uint64_t first = address >> 12, last = (address + size - 1) >> 12;
        bool ok = true;
        for (uint64_t pg = first; pg <= last; ++pg) {
            if ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE) {
                ok = false;
                break;
            }
        }
        if (ok && vm->has_aliased) {
            size_t pos = c64_page_position(vm, first);
            for (uint64_t pg = first; pg <= last; ++pg, ++pos) {
                if (pos >= vm->count || vm->pages[pos]->number != pg ||
                    c64_page_aliased(vm->pages[pos])) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
                c64_vm_rdunlock(vm);
                return C64_ERR_OVERFLOW;
            }
            c64_vm_mutated(vm);
            uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
            memcpy((void *)(vm->direct.bias + address), data, size);
            if (vm->direct.generations) {
                for (uint64_t pg = first; pg <= last; ++pg)
                    __atomic_store_n(&vm->direct.generations[pg], mut, __ATOMIC_RELEASE);
            }
            c64_vm_rdunlock(vm);
            return C64_OK;
        }
    }
    c64_status st = probe_unlocked(vm, address, size, C64_ACCESS_WRITE, 1, fault);
    if (st != C64_OK || !size) {
        c64_vm_rdunlock(vm);
        return st;
    }
    if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
        c64_vm_rdunlock(vm);
        return C64_ERR_OVERFLOW;
    }
    c64_vm_mutated(vm);
    uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
    const uint8_t *src = data;
    while (size) {
        c64_page *p = c64_translate_page(vm, address / C64_PAGE_SIZE);
        size_t n = chunk(address, size);
        if (!c64_page_materialize(vm, p)) {
            c64_vm_rdunlock(vm);
            return C64_ERR_NOMEM;
        }
        if (p->zero_clean)
            p->zero_clean = false;
        memcpy(c64_page_data(vm, p) + address % C64_PAGE_SIZE, src, n);
        c64_vm_publish_write(vm, p, mut);
        src += n;
        address += n;
        size -= n;
    }
    c64_vm_rdunlock(vm);
    return C64_OK;
}

c64_status c64_vm_fetch(c64_vm *vm, uint64_t address, uint32_t *word, c64_fault *fault) {
    if (!word)
        return C64_ERR_ARGUMENT;
    uint8_t bytes[4];
    c64_status st = read_bytes(vm, address, bytes, sizeof(bytes), C64_ACCESS_FETCH, 4, fault);
    if (st == C64_OK)
        *word = c64_load_le32(bytes);
    return st;
}
