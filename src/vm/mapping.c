#define _GNU_SOURCE
#include "vm/vm.h"
#include "base/checked.h"
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#endif

typedef struct {
    size_t first, end, pages;
    uint64_t number;
} page_range;

static c64_status locate(c64_vm *vm, c64_guest_range r, unsigned perm, page_range *out) {
    if (!vm || !r.size.value || perm > 7)
        return C64_ERR_ARGUMENT;
    if (vm->mapping_epoch == UINT64_MAX || vm->mutation == UINT64_MAX)
        return C64_ERR_OVERFLOW;
    if ((r.start.value | r.size.value) % C64_PAGE_SIZE)
        return C64_ERR_ALIGNMENT;
    if (r.start.value >= vm->limit || r.size.value > vm->limit - r.start.value ||
        r.size.value / C64_PAGE_SIZE > SIZE_MAX)
        return C64_ERR_OVERFLOW;
    uint64_t n = r.start.value / C64_PAGE_SIZE, count = r.size.value / C64_PAGE_SIZE;
    *out = (page_range){c64_page_position(vm, n), c64_page_position(vm, n + count), (size_t)count, n};
    return C64_OK;
}

static bool ensure_pages_cap(c64_vm *vm, size_t need) {
    if (need <= vm->capacity)
        return true;
    size_t cap = vm->capacity ? vm->capacity : 1024;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    c64_page **grown = realloc(vm->pages, cap * sizeof(*grown));
    if (!grown)
        return false;
    vm->pages = grown;
    vm->capacity = cap;
    return true;
}

static c64_status map_range_impl(c64_vm *vm, c64_guest_range range, unsigned perm, bool slim_zero) {
    if (!vm) return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, perm, &r);
    if (st != C64_OK) {
        c64_vm_unlock(vm);
        return st;
    }
    if (r.first != r.end) {
        c64_vm_unlock(vm);
        return C64_ERR_ARGUMENT;
    }
    size_t total;
    if (!c64_add_size(vm->count, r.pages, &total)) {
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    if (!ensure_pages_cap(vm, total)) {
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    c64_page **added = malloc(r.pages * sizeof(*added));
    if (!added) {
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    c64_direct_map(vm, range, perm);
    bool direct_backed = vm->direct.mapping && vm->direct.alias &&
                         c64_in_aperture(r.number + r.pages - 1);
    bool slim = direct_backed || slim_zero;
    size_t pbytes = slim ? sizeof(c64_page) : C64_PAGE_FULL_SIZE;
    for (size_t i = 0; i < r.pages; ++i) {
        c64_page *p = calloc(1, pbytes);
        if (!p) {
            while (i)
                free(added[--i]);
            free(added);
            if (direct_backed)
                c64_direct_unmap(vm, range);
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
        p->refs = 1;
        p->number = r.number + i;
        p->permissions = perm;
        p->direct_only = slim;
        p->zero_clean = !vm->direct.mapping && !direct_backed;
        p->generation = vm->mutation + 1;
        added[i] = p;
    }
    if (vm->count > r.end)
        memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
                (vm->count - r.end) * sizeof(*vm->pages));
    memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
    free(added);
    vm->count = total;
    ++vm->mapping_epoch;
    if (perm & C64_PERM_EXEC)
        ++vm->exec_map_epoch;
    c64_vm_mutated(vm);
    for (size_t i = 0; i < r.pages; ++i) {
        uint64_t n = r.number + i;
        if (!c64_in_aperture(n))
            break;
        if (vm->direct.generations)
            vm->direct.generations[n] = vm->mutation;
        if (vm->direct.permissions)
            vm->direct.permissions[n] = c64_direct_perm_bits(perm, false);
    }
    c64_vm_unlock(vm);
    return C64_OK;
}

c64_status c64_vm_map(c64_vm *vm, c64_guest_range range, unsigned perm) {
    return map_range_impl(vm, range, perm, false);
}

c64_status c64_vm_map_zero_slim(c64_vm *vm, c64_guest_range range, unsigned perm) {
    return map_range_impl(vm, range, perm, true);
}

c64_status c64_vm_map_shared(c64_vm *vm, c64_guest_range range, unsigned perm, int fd,
                             uint64_t offset, bool replace) {
#ifdef __linux__
    if (!vm || fd < 0)
        return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, perm, &r);
    if (st != C64_OK) {
        c64_vm_unlock(vm);
        return st;
    }
    if (!replace && r.first != r.end) {
        c64_vm_unlock(vm);
        return C64_ERR_ARGUMENT;
    }
    struct stat sb;
    if (fstat(fd, &sb) < 0) {
        c64_vm_unlock(vm);
        return C64_ERR_ARGUMENT;
    }
    bool writable = (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR;
    if ((perm & C64_PERM_WRITE) && !writable) {
        c64_vm_unlock(vm);
        return C64_ERR_PERMISSION;
    }
    int hprot = PROT_READ | (writable ? PROT_WRITE : 0);
    void *host = mmap(nullptr, range.size.value, hprot, MAP_SHARED, fd, (off_t)offset);
    if (host == MAP_FAILED && writable && !(perm & C64_PERM_WRITE) &&
        (errno == EPERM || errno == EACCES)) {
        /* A sealed memfd may have an O_RDWR descriptor but permit only
           read-only shared mappings. Retain that restriction for mprotect. */
        writable = false;
        host = mmap(nullptr, range.size.value, PROT_READ, MAP_SHARED, fd, (off_t)offset);
    }
    if (host == MAP_FAILED) {
        st = errno == EPERM || errno == EACCES ? C64_ERR_PERMISSION : C64_ERR_NOMEM;
        c64_vm_unlock(vm);
        return st;
    }
    size_t existing = r.end - r.first;
    size_t total;
    if (!c64_add_size(vm->count - existing, r.pages, &total)) {
        munmap(host, range.size.value);
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    if (!ensure_pages_cap(vm, total)) {
        munmap(host, range.size.value);
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    c64_page **added = malloc(r.pages * sizeof(*added));
    if (!added) {
        munmap(host, range.size.value);
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    for (size_t i = 0; i < r.pages; ++i) {
        c64_page *p = calloc(1, sizeof(*p));
        if (!p) {
            while (i)
                free(added[--i]);
            free(added);
            munmap(host, range.size.value);
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
        p->refs = 1;
        p->number = r.number + i;
        p->permissions = perm;
        p->generation = vm->mutation + 1;
        p->device = (uint64_t)sb.st_dev;
        p->inode = (uint64_t)sb.st_ino;
        p->file_page = offset / C64_PAGE_SIZE + i;
        p->shared_writable = writable;
        p->shared_host = (uint8_t *)host + i * C64_PAGE_SIZE;
        added[i] = p;
    }
    c64_direct_map_shared(vm, range, perm, fd, offset);
    bool exec_changed = false;
    uint64_t exec_first = UINT64_MAX, exec_last = 0;
    for (size_t i = r.first; i < r.end; ++i) {
        if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
            __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
            exec_changed = true;
            if (vm->pages[i]->number < exec_first)
                exec_first = vm->pages[i]->number;
            if (vm->pages[i]->number > exec_last)
                exec_last = vm->pages[i]->number;
        }
        c64_page_unlink(vm->pages[i]);
        c64_page_free(vm->pages[i]);
    }
    /* One scan of the old mappings joins all overlapping file offsets. Skip the
       scan in O(1) when the monotonic 64 KiB-chunk (device, inode, chunk) bloom
       filter proves no existing mapping overlaps this file offset range. */
    uint64_t file_first_pg = offset / C64_PAGE_SIZE;
    uint64_t chunk_first = file_first_pg >> 4;
    uint64_t chunk_last = (file_first_pg + r.pages - 1) >> 4;
    uint64_t dev_ino = (uint64_t)sb.st_ino * UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)sb.st_dev;
    unsigned wb1 = (unsigned)(dev_ino & 1023u), wb2 = (unsigned)((dev_ino >> 16) & 1023u);
    uint64_t wm1 = UINT64_C(1) << (wb1 & 63u), wm2 = UINT64_C(1) << (wb2 & 63u);
    bool maybe_aliased =
        (vm->shared_wide_bloom[wb1 >> 6] & wm1) && (vm->shared_wide_bloom[wb2 >> 6] & wm2);
    if (chunk_last - chunk_first >= 256) {
        maybe_aliased = true;
        vm->shared_wide_bloom[wb1 >> 6] |= wm1;
        vm->shared_wide_bloom[wb2 >> 6] |= wm2;
    } else {
        for (uint64_t ch = chunk_first; ch <= chunk_last; ++ch) {
            uint64_t h = dev_ino ^ (ch * UINT64_C(0xbf58476d1ce4e5b9));
            unsigned b1 = (unsigned)(h & 2047u), b2 = (unsigned)((h >> 16) & 2047u);
            uint64_t m1 = UINT64_C(1) << (b1 & 63u), m2 = UINT64_C(1) << (b2 & 63u);
            if ((vm->shared_bloom[b1 >> 6] & m1) && (vm->shared_bloom[b2 >> 6] & m2))
                maybe_aliased = true;
            vm->shared_bloom[b1 >> 6] |= m1;
            vm->shared_bloom[b2 >> 6] |= m2;
        }
    }
    for (size_t i = 0; maybe_aliased && i < vm->count; ++i) {
        if (i >= r.first && i < r.end)
            continue;
        c64_page *old = vm->pages[i];
        uint64_t index = old->file_page - offset / C64_PAGE_SIZE;
        if (!old->alias_next || old->device != (uint64_t)sb.st_dev ||
            old->inode != (uint64_t)sb.st_ino || index >= r.pages)
            continue;
        c64_page *p = added[index];
        if (!p->alias_next) {
            p->alias_next = old->alias_next;
            old->alias_next = p;
            vm->has_aliased = true;
        }
    }
    for (size_t i = 0; i < r.pages; ++i) {
        c64_page *p = added[i];
        if (!p->alias_next)
            p->alias_next = p;
    }
    /* Generated code must not write an aliased page directly: the checked
       path publishes each write to every guest mapping of the file page. */
    for (size_t i = 0; vm->direct.mapping && i < r.pages; ++i) {
        c64_page *p = added[i];
        if (!c64_page_aliased(p))
            continue;
        c64_page *q = p;
        do {
            if (q->permissions & C64_PERM_WRITE) {
                c64_direct_protect(vm, (c64_guest_range){{q->number * C64_PAGE_SIZE}, {C64_PAGE_SIZE}},
                                   q->permissions & ~(unsigned)C64_PERM_WRITE);
                if (vm->direct.permissions && c64_in_aperture(q->number))
                    vm->direct.permissions[q->number] = c64_direct_perm_bits(q->permissions, true);
            }
            q = q->alias_next;
        } while (q != p && vm->direct.mapping);
    }
    if (vm->count > r.end)
        memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
                (vm->count - r.end) * sizeof(*vm->pages));
    memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
    free(added);
    vm->count = total;
    ++vm->mapping_epoch;
    if (perm & C64_PERM_EXEC)
        ++vm->exec_map_epoch;
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, exec_first, exec_last);
    c64_vm_mutated(vm);
    for (size_t i = 0; i < r.pages; ++i) {
        uint64_t n = r.number + i;
        if (!c64_in_aperture(n))
            break;
        if (vm->direct.generations)
            vm->direct.generations[n] = vm->mutation;
        if (vm->direct.permissions)
            vm->direct.permissions[n] =
                c64_direct_perm_bits(perm, c64_page_aliased(vm->pages[r.first + i]));
    }
    c64_vm_unlock(vm);
    return C64_OK;
#else
    (void)vm; (void)range; (void)perm; (void)fd; (void)offset; (void)replace;
    return C64_ERR_UNSUPPORTED;
#endif
}

c64_status c64_vm_map_private_file(c64_vm *vm, c64_guest_range range, unsigned perm, int fd,
                                   uint64_t offset, bool replace) {
#ifdef __linux__
    if (!vm || fd < 0 || (perm & C64_PERM_WRITE) || !(perm & C64_PERM_READ))
        return C64_ERR_UNSUPPORTED;
    struct stat sb;
    if (fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0)
        return C64_ERR_UNSUPPORTED;
    uint64_t file_end = ((uint64_t)sb.st_size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
    if (offset >= file_end)
        return C64_ERR_UNSUPPORTED;
    uint64_t file_bytes = range.size.value;
    if (file_bytes > file_end - offset)
        file_bytes = file_end - offset;
    uint64_t tail_bytes = range.size.value - file_bytes;
    size_t file_pages = (size_t)(file_bytes / C64_PAGE_SIZE);
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, perm, &r);
    if (st != C64_OK) {
        c64_vm_unlock(vm);
        return st;
    }
    if (!replace && r.first != r.end) {
        c64_vm_unlock(vm);
        return C64_ERR_ARGUMENT;
    }
    void *host = mmap(nullptr, file_bytes, PROT_READ, MAP_PRIVATE, fd, (off_t)offset);
    if (host == MAP_FAILED) {
        c64_vm_unlock(vm);
        return C64_ERR_UNSUPPORTED;
    }
    size_t existing = r.end - r.first;
    size_t total;
    if (!c64_add_size(vm->count - existing, r.pages, &total)) {
        munmap(host, file_bytes);
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    if (!ensure_pages_cap(vm, total)) {
        munmap(host, file_bytes);
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    c64_page **added = malloc(r.pages * sizeof(*added));
    if (!added) {
        munmap(host, file_bytes);
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    bool tail_direct = tail_bytes && vm->direct.mapping && vm->direct.alias &&
                       c64_in_aperture(r.number + r.pages - 1);
    size_t tail_pbytes = tail_direct ? sizeof(c64_page) : C64_PAGE_FULL_SIZE;
    for (size_t i = 0; i < r.pages; ++i) {
        c64_page *p = calloc(1, i < file_pages ? sizeof(*p) : tail_pbytes);
        if (!p) {
            while (i)
                free(added[--i]);
            free(added);
            munmap(host, file_bytes);
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
        p->refs = 1;
        p->number = r.number + i;
        p->permissions = perm;
        p->generation = vm->mutation + 1;
        if (i < file_pages) {
            p->private_file = true;
            p->static_code = (perm & C64_PERM_EXEC) && !(perm & C64_PERM_WRITE);
            p->shared_host = (uint8_t *)host + i * C64_PAGE_SIZE;
        } else {
            p->direct_only = tail_direct;
        }
        added[i] = p;
    }
    c64_direct_map_private(vm, (c64_guest_range){range.start, {file_bytes}}, perm, fd, offset);
    if (tail_bytes)
        c64_direct_map(vm, (c64_guest_range){{range.start.value + file_bytes}, {tail_bytes}}, perm);
    if (tail_direct && !vm->direct.mapping) {
        for (size_t i = file_pages; i < r.pages; ++i) {
            c64_page *full = calloc(1, C64_PAGE_FULL_SIZE);
            if (full) {
                *full = *added[i];
                full->direct_only = false;
                free(added[i]);
                added[i] = full;
            }
        }
    }
    bool exec_changed = false;
    uint64_t exec_first = UINT64_MAX, exec_last = 0;
    for (size_t i = r.first; i < r.end; ++i) {
        if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
            __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
            exec_changed = true;
            if (vm->pages[i]->number < exec_first)
                exec_first = vm->pages[i]->number;
            if (vm->pages[i]->number > exec_last)
                exec_last = vm->pages[i]->number;
        }
        c64_page_unlink(vm->pages[i]);
        c64_page_free(vm->pages[i]);
    }
    if (vm->count > r.end)
        memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
                (vm->count - r.end) * sizeof(*vm->pages));
    memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
    free(added);
    vm->count = total;
    ++vm->mapping_epoch;
    if (perm & C64_PERM_EXEC)
        ++vm->exec_map_epoch;
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, exec_first, exec_last);
    c64_vm_mutated(vm);
    for (size_t i = 0; i < r.pages; ++i) {
        uint64_t n = r.number + i;
        if (!c64_in_aperture(n))
            break;
        if (vm->direct.generations)
            vm->direct.generations[n] = vm->mutation;
        if (vm->direct.permissions)
            vm->direct.permissions[n] = c64_direct_perm_bits(perm, false);
    }
    c64_vm_unlock(vm);
    return C64_OK;
#else
    (void)vm; (void)range; (void)perm; (void)fd; (void)offset; (void)replace;
    return C64_ERR_UNSUPPORTED;
#endif
}

c64_status c64_vm_protect(c64_vm *vm, c64_guest_range range, unsigned perm) {
    if (!vm) return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, perm, &r);
    if (st != C64_OK) {
        c64_vm_unlock(vm);
        return st;
    }
    if (r.end - r.first != r.pages) {
        c64_vm_unlock(vm);
        return C64_ERR_NOT_FOUND;
    }
    for (size_t i = r.first; (perm & C64_PERM_WRITE) && i < r.end; ++i) {
        if (vm->pages[i]->shared_host && !vm->pages[i]->shared_writable &&
            !vm->pages[i]->private_file) {
            c64_vm_unlock(vm);
            return C64_ERR_PERMISSION;
        }
    }
    if (perm & C64_PERM_WRITE) {
        for (size_t i = r.first; i < r.end; ++i) {
            c64_page *old = vm->pages[i];
            if (!old->private_file)
                continue;
            bool direct_only =
                vm->direct.mapping && vm->direct.alias && c64_in_aperture(old->number);
            c64_page *np = calloc(1, direct_only ? sizeof(*np) : C64_PAGE_FULL_SIZE);
            if (!np) {
                c64_vm_unlock(vm);
                return C64_ERR_NOMEM;
            }
            np->refs = 1;
            np->number = old->number;
            np->permissions = old->permissions;
            np->generation = old->generation;
            np->direct_only = direct_only;
            if (direct_only) {
                c64_guest_range pg = {{old->number * C64_PAGE_SIZE}, {C64_PAGE_SIZE}};
                c64_direct_map_nozero(vm, pg, perm);
                if (vm->direct.alias) {
                    memcpy(vm->direct.alias + old->number * C64_PAGE_SIZE, old->shared_host,
                           C64_PAGE_SIZE);
                } else {
                    c64_page *full = calloc(1, C64_PAGE_FULL_SIZE);
                    if (!full) {
                        free(np);
                        c64_vm_unlock(vm);
                        return C64_ERR_NOMEM;
                    }
                    *full = *np;
                    full->direct_only = false;
                    memcpy(full->data, old->shared_host, C64_PAGE_SIZE);
                    free(np);
                    np = full;
                }
            } else {
                memcpy(np->data, old->shared_host, C64_PAGE_SIZE);
                if (vm->direct.mapping && c64_in_aperture(old->number)) {
                    c64_guest_range pg = {{old->number * C64_PAGE_SIZE}, {C64_PAGE_SIZE}};
                    c64_direct_map_nozero(vm, pg, perm);
                    if (vm->direct.alias)
                        memcpy(vm->direct.alias + old->number * C64_PAGE_SIZE, np->data,
                               C64_PAGE_SIZE);
                }
            }
            vm->pages[i] = np;
            c64_page_free(old);
        }
    }
    c64_direct_protect(vm, range, perm);
    if (vm->direct.mapping && (perm & C64_PERM_WRITE))
        for (size_t i = r.first; i < r.end; ++i)
            if (c64_page_aliased(vm->pages[i]))
                c64_direct_protect(vm, (c64_guest_range){{vm->pages[i]->number * C64_PAGE_SIZE},
                                                         {C64_PAGE_SIZE}}, perm & ~(unsigned)C64_PERM_WRITE);
    bool exec_changed = false;
    for (size_t i = r.first; i < r.end; ++i)
        if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
            __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST))
            exec_changed = true;
    ++vm->mapping_epoch;
    if (perm & C64_PERM_EXEC)
        ++vm->exec_map_epoch;
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, r.number, r.number + r.pages - 1);
    c64_vm_mutated(vm);
    for (size_t i = r.first; i < r.end; ++i) {
        c64_page *p = vm->pages[i];
        p->permissions = perm;
        if (perm & C64_PERM_WRITE)
            p->static_code = false;
        else if ((perm & C64_PERM_EXEC) && p->private_file)
            p->static_code = true;
        p->generation = vm->mutation;
        if (c64_in_aperture(p->number)) {
            if (vm->direct.generations)
                vm->direct.generations[p->number] = vm->mutation;
            if (vm->direct.permissions)
                vm->direct.permissions[p->number] =
                    c64_direct_perm_bits(perm, c64_page_aliased(p));
        }
    }
    c64_vm_unlock(vm);
    return C64_OK;
}

c64_status c64_vm_unmap(c64_vm *vm, c64_guest_range range) {
    if (!vm) return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, 0, &r);
    if (st != C64_OK || r.first == r.end) {
        c64_vm_unlock(vm);
        return st;
    }
    c64_direct_unmap(vm, range);
    bool exec_changed = false;
    for (size_t i = r.first; i < r.end; ++i)
        if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
            __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST))
            exec_changed = true;
    ++vm->mapping_epoch;
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, r.number, r.number + r.pages - 1);
    c64_vm_mutated(vm);
#ifdef __linux__
    uint8_t *unmap_base = nullptr;
    size_t unmap_len = 0;
#endif
    for (size_t i = r.first; i < r.end; ++i) {
        c64_page *p = vm->pages[i];
        uint64_t n = p->number;
        if (c64_in_aperture(n)) {
            if (vm->direct.generations)
                vm->direct.generations[n] = 0;
            if (vm->direct.permissions)
                vm->direct.permissions[n] = 0;
        }
        c64_page_unlink(p);
#ifdef __linux__
        if (__atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) == 0) {
            if (p->shared_host && !p->external_host) {
                if (unmap_base && p->shared_host == unmap_base + unmap_len) {
                    unmap_len += C64_PAGE_SIZE;
                } else {
                    if (unmap_base)
                        munmap(unmap_base, unmap_len);
                    unmap_base = p->shared_host;
                    unmap_len = C64_PAGE_SIZE;
                }
            }
            free(p);
        }
#else
        c64_page_free(p);
#endif
    }
#ifdef __linux__
    if (unmap_base)
        munmap(unmap_base, unmap_len);
#endif
    memmove(vm->pages + r.first, vm->pages + r.end, (vm->count - r.end) * sizeof(*vm->pages));
    vm->count -= r.end - r.first;
    c64_vm_unlock(vm);
    return C64_OK;
}

c64_status c64_vm_install(c64_vm *vm, c64_vm *staged, bool replace) {
    if (!vm || !staged || vm == staged) return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    if (!staged->count) {
        c64_vm_unlock(vm);
        return C64_OK;
    }
    if (staged->pages[staged->count - 1]->number >= vm->limit / C64_PAGE_SIZE ||
        vm->mapping_epoch == UINT64_MAX || vm->mutation == UINT64_MAX ||
        staged->mapping_epoch == UINT64_MAX || staged->mutation == UINT64_MAX) {
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    size_t capacity;
    if (!c64_add_size(vm->count, staged->count, &capacity)) {
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    uint64_t first_num = staged->pages[0]->number;
    uint64_t last_num = staged->pages[staged->count - 1]->number;
    bool contiguous = (last_num - first_num + 1 == staged->count);
    size_t cfirst = 0, cend = 0;
    c64_page **merged = nullptr;
    if (contiguous) {
        cfirst = c64_page_position(vm, first_num);
        cend = c64_page_position(vm, last_num + 1);
        if (!replace && cfirst != cend) {
            c64_vm_unlock(vm);
            return C64_ERR_ARGUMENT;
        }
        size_t total = vm->count - (cend - cfirst) + staged->count;
        if (!ensure_pages_cap(vm, total)) {
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
    } else {
        merged = calloc(capacity, sizeof(*merged));
        if (!merged) {
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
        if (!replace && (vm->direct.mapping || staged->direct.mapping)) {
            for (size_t i = 0; i < staged->count; ++i) {
                uint64_t number = staged->pages[i]->number;
                size_t pos = c64_page_position(vm, number);
                if (pos < vm->count && vm->pages[pos]->number == number) {
                    free(merged);
                    c64_vm_unlock(vm);
                    return C64_ERR_ARGUMENT;
                }
            }
        }
    }
    bool live_direct = vm->direct.mapping != nullptr;
    for (size_t i = 0; live_direct && i < staged->count; ++i) {
        c64_page *p = staged->pages[i];
        if (!c64_in_aperture(p->number))
            break;
        if (p->shared_host)
            live_direct = false;
    }
    if (!live_direct)
        c64_direct_close(vm, true);
    c64_direct_close(staged, true);
    /* Map contiguous equally-protected runs into the aperture while the page
       array still holds only the old pages. Skip punch-hole zeroing because
       every installed page is copied into the alias immediately after merge. */
    for (size_t i = 0; live_direct && i < staged->count && vm->direct.mapping;) {
        c64_page *p = staged->pages[i];
        if (!c64_in_aperture(p->number))
            break;
        size_t j = i + 1;
        while (j < staged->count && c64_in_aperture(staged->pages[j]->number) &&
               staged->pages[j]->number == p->number + (j - i) &&
               staged->pages[j]->permissions == p->permissions &&
               staged->pages[j]->zero_clean == p->zero_clean)
            ++j;
        c64_guest_range run = {{p->number * C64_PAGE_SIZE},
                               {(uint64_t)(j - i) * C64_PAGE_SIZE}};
        if (p->zero_clean)
            c64_direct_map(vm, run, p->permissions);
        else
            c64_direct_map_nozero(vm, run, p->permissions);
        i = j;
    }
    live_direct = live_direct && vm->direct.mapping;
    bool exec_changed = false;
    uint64_t exec_first = UINT64_MAX, exec_last = 0;
    if (contiguous) {
        for (size_t i = cfirst; i < cend; ++i) {
            if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
                __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
                exec_changed = true;
                if (vm->pages[i]->number < exec_first)
                    exec_first = vm->pages[i]->number;
                if (vm->pages[i]->number > exec_last)
                    exec_last = vm->pages[i]->number;
            }
            c64_page_unlink(vm->pages[i]);
            c64_page_free(vm->pages[i]);
        }
        size_t total = vm->count - (cend - cfirst) + staged->count;
        if (vm->count > cend)
            memmove(vm->pages + cfirst + staged->count, vm->pages + cend,
                    (vm->count - cend) * sizeof(*vm->pages));
        memcpy(vm->pages + cfirst, staged->pages, staged->count * sizeof(*staged->pages));
        vm->count = total;
    } else {
        size_t old = 0, added = 0, n = 0;
        while (added < staged->count) {
            c64_page *p = staged->pages[added++];
            while (old < vm->count && vm->pages[old]->number < p->number)
                merged[n++] = vm->pages[old++];
            if (old < vm->count && vm->pages[old]->number == p->number) {
                if (!replace) {
                    free(merged);
                    c64_vm_unlock(vm);
                    return C64_ERR_ARGUMENT;
                }
                if ((vm->pages[old]->permissions & C64_PERM_EXEC) &&
                    __atomic_exchange_n(&vm->pages[old]->translated, false, __ATOMIC_SEQ_CST)) {
                    exec_changed = true;
                    if (vm->pages[old]->number < exec_first)
                        exec_first = vm->pages[old]->number;
                    if (vm->pages[old]->number > exec_last)
                        exec_last = vm->pages[old]->number;
                }
                c64_page_unlink(vm->pages[old]);
                c64_page_free(vm->pages[old++]); /* With replacement, no fallible work remains. */
            }
            merged[n++] = p;
        }
        while (old < vm->count) merged[n++] = vm->pages[old++];
        free(vm->pages);
        vm->pages = merged;
        vm->count = n;
        vm->capacity = capacity;
    }
    ++vm->mapping_epoch;
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, exec_first, exec_last);
    c64_vm_mutated(vm);
    bool any_exec = false;
    for (size_t i = 0; i < staged->count; ++i) {
        c64_page *p = staged->pages[i];
        p->generation = vm->mutation;
        if (live_direct && !c64_in_aperture(p->number))
            p->zero_clean = false;
        if (p->permissions & C64_PERM_EXEC)
            any_exec = true;
    }
    if (any_exec)
        ++vm->exec_map_epoch;
    size_t shrunk = 0;
    for (size_t i = 0; live_direct && i < staged->count; ++i) {
        c64_page *p = staged->pages[i];
        if (!c64_in_aperture(p->number))
            break;
        if (p->zero_clean)
            p->zero_clean = false;
        else
            memcpy(vm->direct.alias + p->number * C64_PAGE_SIZE,
                   p->shared_host ? p->shared_host : p->data, C64_PAGE_SIZE);
        if (p->heap_data) {
            free(p->shared_host);
            p->shared_host = nullptr;
            p->heap_data = false;
        }
        vm->direct.generations[p->number] = vm->mutation;
        if (vm->direct.permissions)
            vm->direct.permissions[p->number] =
                c64_direct_perm_bits(p->permissions, c64_page_aliased(p));
        if (vm->direct.alias && !p->shared_host && !p->direct_only && p->refs == 1 &&
            !p->alias_next) {
            c64_page *slim = malloc(sizeof(*slim));
            if (slim) {
                *slim = *p;
                slim->direct_only = true;
                size_t pos = contiguous ? cfirst + i : c64_page_position(vm, p->number);
                vm->pages[pos] = slim;
                free(p);
                ++shrunk;
            }
        }
    }
    staged->count = 0;
    ++staged->mapping_epoch;
    c64_vm_mutated(staged);
    c64_vm_unlock(vm);
#if defined(__linux__) && defined(__GLIBC__)
    if (shrunk >= 256)
        (void)malloc_trim(0);
#else
    (void)shrunk;
#endif
    return C64_OK;
}

c64_status c64_vm_zero_anonymous(c64_vm *vm, c64_guest_range range) {
    if (!vm) return C64_ERR_ARGUMENT;
    c64_vm_wrlock(vm);
    page_range r;
    c64_status st = locate(vm, range, 0, &r);
    if (st != C64_OK) {
        c64_vm_unlock(vm);
        return st;
    }
    if (r.end - r.first != r.pages) {
        c64_vm_unlock(vm);
        return C64_ERR_NOT_FOUND;
    }
    if (!r.pages) {
        c64_vm_unlock(vm);
        return C64_OK;
    }
    uint64_t id = vm->pages[r.first]->anon_id;
    unsigned perm = vm->pages[r.first]->permissions;
    for (size_t i = r.first; i < r.end; ++i)
        if (!id || vm->pages[i]->anon_id != id || vm->pages[i]->permissions != perm ||
            vm->pages[i]->shared_host) {
            c64_vm_unlock(vm);
            return C64_ERR_ARGUMENT;
        }
    bool exec_changed = false;
    for (size_t i = r.first; i < r.end; ++i)
        if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
            __atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST))
            exec_changed = true;
    if (vm->direct.mapping && range.start.value < C64_APERTURE) {
        uint64_t ap_end = range.start.value + range.size.value;
        if (ap_end > C64_APERTURE)
            ap_end = C64_APERTURE;
        c64_direct_zero(vm, (c64_guest_range){{range.start.value}, {ap_end - range.start.value}});
    }
    for (size_t i = r.first; i < r.end; ++i) {
        c64_page *p = vm->pages[i];
        if ((!vm->direct.alias || !c64_in_aperture(p->number)) && (!p->direct_only || p->shared_host)) {
            memset(c64_page_data(vm, p), 0, C64_PAGE_SIZE);
            p->zero_clean = false;
        }
    }
    if (exec_changed)
        c64_vm_bump_code_epoch(vm, r.number, r.number + r.pages - 1);
    c64_vm_mutated(vm);
    for (size_t i = r.first; i < r.end; ++i) {
        c64_page *p = vm->pages[i];
        p->generation = vm->mutation;
        if (vm->direct.generations && c64_in_aperture(p->number))
            vm->direct.generations[p->number] = vm->mutation;
    }
    c64_vm_unlock(vm);
    return C64_OK;
}

c64_status c64_vm_madvise_fast(c64_vm *vm, c64_guest_range range, bool advisory_only) {
    if (!vm || vm->remote || range.start.value % C64_PAGE_SIZE || range.size.value % C64_PAGE_SIZE)
        return C64_ERR_UNSUPPORTED;
    if (range.start.value >= vm->limit || range.size.value > vm->limit - range.start.value)
        return C64_ERR_UNSUPPORTED;
    if (!range.size.value)
        return C64_OK;
    c64_vm_rdlock(vm);
    if (!advisory_only &&
        (!vm->direct.mapping || !vm->direct.alias || vm->direct.fd < 0 ||
         range.start.value >= C64_APERTURE || range.size.value > C64_APERTURE - range.start.value)) {
        c64_vm_rdunlock(vm);
        return C64_ERR_UNSUPPORTED;
    }
    uint64_t first = range.start.value / C64_PAGE_SIZE;
    size_t pages = (size_t)(range.size.value / C64_PAGE_SIZE);
    size_t pos = c64_page_position(vm, first);
    if (pages > vm->count - pos || vm->pages[pos + pages - 1]->number != first + pages - 1) {
        c64_vm_rdunlock(vm);
        return C64_ERR_UNSUPPORTED;
    }
    if (advisory_only) {
        c64_vm_rdunlock(vm);
        return C64_OK;
    }
    for (size_t i = 0; i < pages; ++i) {
        c64_page *pg = vm->pages[pos + i];
        if (!pg->anon_id || pg->shared_host || !pg->direct_only ||
            (pg->permissions & C64_PERM_EXEC)) {
            c64_vm_rdunlock(vm);
            return C64_ERR_UNSUPPORTED;
        }
    }
    c64_direct_zero(vm, range);
    c64_vm_mutated(vm);
    uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
    for (size_t i = 0; i < pages; ++i) {
        c64_page *pg = vm->pages[pos + i];
        __atomic_store_n(&pg->generation, mut, __ATOMIC_RELEASE);
        if (vm->direct.generations && c64_in_aperture(pg->number))
            __atomic_store_n(&vm->direct.generations[pg->number], mut, __ATOMIC_RELEASE);
    }
    c64_vm_rdunlock(vm);
    return C64_OK;
}

/* Map an externally owned host buffer (e.g. PowerVR/GLES glMapBufferRange
   DMA-BUF mapping) into an unused high-VA guest address range above Direct-VA.
   Pages use shared_host with external_host=true so c64_page_free never munmaps
   driver memory. Caller must hold exec_gate exclusively when vm->threaded. */
c64_status c64_vm_map_host_buffer(c64_vm *vm, void *host_ptr, size_t size, unsigned permissions,
                                  uint64_t *guest_va_out, size_t *mapped_size_out) {
    if (!vm || !host_ptr || !size || !guest_va_out || !mapped_size_out)
        return C64_ERR_ARGUMENT;
    if ((permissions & ~(unsigned)(C64_PERM_READ | C64_PERM_WRITE)) != 0 ||
        !(permissions & C64_PERM_READ))
        return C64_ERR_ARGUMENT;
    uintptr_t raw = (uintptr_t)host_ptr;
    uintptr_t hpage = raw & ~(uintptr_t)(C64_PAGE_SIZE - 1);
    size_t page_off = (size_t)(raw - hpage);
    if (size > SIZE_MAX - page_off - C64_PAGE_SIZE)
        return C64_ERR_OVERFLOW;
    size_t map_bytes = (page_off + size + C64_PAGE_SIZE - 1) & ~(size_t)(C64_PAGE_SIZE - 1);
    size_t pages = map_bytes / C64_PAGE_SIZE;

    c64_vm_wrlock(vm);
    if (vm->mapping_epoch == UINT64_MAX || vm->mutation == UINT64_MAX) {
        c64_vm_unlock(vm);
        return C64_ERR_OVERFLOW;
    }
    uint64_t search_base = UINT64_C(0x2000000000); /* 128 GiB: safely above Direct-VA aperture. */
    if (search_base >= vm->limit || map_bytes > vm->limit - search_base) {
        search_base = C64_APERTURE;
        if (search_base >= vm->limit || map_bytes > vm->limit - search_base) {
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
    }
    uint64_t cand = search_base / C64_PAGE_SIZE;
    uint64_t limit_pg = vm->limit / C64_PAGE_SIZE;
    size_t pos = c64_page_position(vm, cand);
    while (cand <= limit_pg && (uint64_t)pages <= limit_pg - cand) {
        if (pos >= vm->count || vm->pages[pos]->number >= cand + pages)
            break;
        cand = vm->pages[pos]->number + 1;
        while (pos < vm->count && vm->pages[pos]->number < cand)
            ++pos;
    }
    if (cand > limit_pg || (uint64_t)pages > limit_pg - cand) {
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    size_t total;
    if (!c64_add_size(vm->count, pages, &total) || !ensure_pages_cap(vm, total)) {
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    c64_page **added = malloc(pages * sizeof(*added));
    if (!added) {
        c64_vm_unlock(vm);
        return C64_ERR_NOMEM;
    }
    for (size_t i = 0; i < pages; ++i) {
        c64_page *p = calloc(1, sizeof(*p));
        if (!p) {
            while (i)
                free(added[--i]);
            free(added);
            c64_vm_unlock(vm);
            return C64_ERR_NOMEM;
        }
        p->refs = 1;
        p->number = cand + i;
        p->permissions = permissions;
        p->generation = vm->mutation + 1;
        p->shared_host = (uint8_t *)hpage + i * C64_PAGE_SIZE;
        p->shared_writable = (permissions & C64_PERM_WRITE) != 0;
        p->external_host = true;
        added[i] = p;
    }
    if (vm->count > pos)
        memmove(vm->pages + pos + pages, vm->pages + pos, (vm->count - pos) * sizeof(*vm->pages));
    memcpy(vm->pages + pos, added, pages * sizeof(*added));
    free(added);
    vm->count = total;
    ++vm->mapping_epoch;
    c64_vm_mutated(vm);
    c64_vm_unlock(vm);
    *guest_va_out = cand * C64_PAGE_SIZE + page_off;
    *mapped_size_out = map_bytes;
    return C64_OK;
}
