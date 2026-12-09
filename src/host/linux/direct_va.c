#define _GNU_SOURCE
#include "artifact/artifact.h"
#include "vm/vm.h"
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

enum { HEAD = 65536 };
static bool low_hole(void) {
    unsigned long minimum = 0;
    FILE *f = fopen("/proc/sys/vm/mmap_min_addr", "r");
    if (!f)
        return false;
    int n = fscanf(f, "%lu", &minimum);
    fclose(f);
    if (n != 1 || minimum < HEAD)
        return false;
    for (uintptr_t p = 0; p < HEAD; p += C64_PAGE_SIZE) {
        unsigned char vec;
        if (mincore((void *)p, C64_PAGE_SIZE, &vec) == 0 || errno != ENOMEM)
            return false;
    }
    return true;
}

static bool reserve(c64_direct_va *d, bool exact, uint64_t tail) {
    size_t head = exact || tail ? HEAD : 0;
    size_t length = C64_APERTURE + tail + (exact ? 0 : head) - (exact ? head : 0);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    void *hint = exact ? (void *)(uintptr_t)HEAD : nullptr;
    void *p = mmap(hint, length, PROT_NONE, flags | (exact ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (p == MAP_FAILED)
        return false;
    if (exact && p != hint) {
        munmap(p, length);
        return false;
    }
    d->mapping = p;
    d->length = length;
    d->bias = exact ? 0 : (uintptr_t)p + head;
    d->flags = C64_DIRECT_VA | (exact ? 0u : C64_BIASED);
    d->fd = -1;
    if (tail) {
        d->flags |= C64_GUARD;
        if (tail > HEAD)
            d->flags |= C64_INDEX_GUARD;
    }
    return true;
}

void c64_direct_close(c64_vm *vm, bool preserve) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping)
        return;
    if (d->alias) {
        if (preserve)
            for (size_t i = 0; i < vm->count && c64_in_aperture(vm->pages[i]->number); ++i) {
                c64_page *p = vm->pages[i];
                p->generation = c64_page_version(vm, p);
                if (!p->shared_host) {
                    if (p->direct_only) {
                        c64_page *full = malloc(C64_PAGE_FULL_SIZE);
                        if (full) {
                            *full = *p;
                            full->direct_only = false;
                            full->refs = 1;
                            memcpy(full->data, d->alias + p->number * C64_PAGE_SIZE, C64_PAGE_SIZE);
                            vm->pages[i] = full;
                            c64_page_free(p);
                        }
                    } else {
                        memcpy(p->data, c64_page_data(vm, p), C64_PAGE_SIZE);
                    }
                }
            }
        munmap(d->alias, C64_APERTURE);
    }
    if (d->fd >= 0)
        close(d->fd);
    munmap(d->mapping, d->length);
    if (d->generations)
        munmap(d->generations, (C64_APERTURE / C64_PAGE_SIZE) * sizeof(*d->generations));
    if (d->permissions)
        munmap(d->permissions, C64_APERTURE / C64_PAGE_SIZE);
    *d = (c64_direct_va){0};
    ++vm->mapping_epoch;
}

static int host_protection(unsigned permissions) {
    int prot = permissions ? PROT_READ : PROT_NONE;
    if ((permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE)
        prot |= PROT_WRITE;
    return prot;
}

void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || range.start.value >= C64_APERTURE)
        return;
    if (range.size.value > C64_APERTURE - range.start.value ||
        (permissions && !(permissions & C64_PERM_READ)) ||
        mprotect((void *)(d->bias + range.start.value), range.size.value, host_protection(permissions)))
        c64_direct_close(vm, true);
}

static void direct_map_impl(c64_vm *vm, c64_guest_range range, unsigned permissions, bool zero) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || range.start.value >= C64_APERTURE)
        return;
    if (d->fd < 0 || range.size.value > C64_APERTURE - range.start.value ||
        (!(d->flags & C64_BIASED) && range.start.value < HEAD) ||
        (permissions && !(permissions & C64_PERM_READ))) {
        c64_direct_close(vm, true);
        return;
    }
    if (zero &&
        fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
                  (off_t)range.size.value) != 0)
        memset(d->alias + range.start.value, 0, range.size.value);
    if (mmap((void *)(d->bias + range.start.value), range.size.value, host_protection(permissions),
             MAP_SHARED | MAP_FIXED, d->fd, (off_t)range.start.value) == MAP_FAILED)
        c64_direct_close(vm, true);
}

void c64_direct_map(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    direct_map_impl(vm, range, permissions, true);
}

void c64_direct_map_nozero(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    direct_map_impl(vm, range, permissions, false);
}

void c64_direct_zero(c64_vm *vm, c64_guest_range range) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || d->fd < 0 || range.start.value >= C64_APERTURE)
        return;
    uint64_t len = range.size.value;
    if (len > C64_APERTURE - range.start.value)
        len = C64_APERTURE - range.start.value;
    if (fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
                  (off_t)len) != 0 &&
        d->alias)
        memset(d->alias + range.start.value, 0, len);
}

void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
                           uint64_t offset) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || range.start.value >= C64_APERTURE)
        return;
    if (fd < 0 || range.size.value > C64_APERTURE - range.start.value ||
        (!(d->flags & C64_BIASED) && range.start.value < HEAD) ||
        (permissions && !(permissions & C64_PERM_READ))) {
        c64_direct_close(vm, true);
        return;
    }
    int prot = host_protection(permissions);
    if (mmap((void *)(d->bias + range.start.value), range.size.value, prot,
             MAP_SHARED | MAP_FIXED, fd, (off_t)offset) == MAP_FAILED)
        c64_direct_close(vm, true);
}

void c64_direct_map_private(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
                            uint64_t offset) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || range.start.value >= C64_APERTURE)
        return;
    if (fd < 0 || range.size.value > C64_APERTURE - range.start.value ||
        (!(d->flags & C64_BIASED) && range.start.value < HEAD) ||
        (permissions && !(permissions & C64_PERM_READ))) {
        c64_direct_close(vm, true);
        return;
    }
    int prot = host_protection(permissions);
    if (mmap((void *)(d->bias + range.start.value), range.size.value, prot,
             MAP_PRIVATE | MAP_FIXED, fd, (off_t)offset) == MAP_FAILED)
        c64_direct_close(vm, true);
}

static bool pwrite_all(int fd, const uint8_t *buf, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, buf + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (!n)
            return false;
        done += (size_t)n;
    }
    return true;
}

bool c64_direct_fork_child(c64_vm *vm) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || d->fd < 0 || !d->alias)
        return false;
    int new_fd = memfd_create("craft64-data", MFD_CLOEXEC);
    if (new_fd < 0)
        return false;
    if (ftruncate(new_fd, (off_t)C64_APERTURE) != 0) {
        close(new_fd);
        return false;
    }
    /* Copy only anonymous memfd-backed pages into the child's private memfd via
       pwrite so peak host VA never maps two C64_APERTURE aliases at once (critical
       on 256 GiB sv39 hosts). Demand-paged MAP_PRIVATE file pages and MAP_SHARED
       pages stay mapped in d->bias untouched without faulting unread pages. */
    for (size_t i = 0; i < vm->count && c64_in_aperture(vm->pages[i]->number);) {
        c64_page *p = vm->pages[i];
        if (p->shared_host) {
            ++i;
            continue;
        }
        size_t j = i + 1;
        while (j < vm->count && c64_in_aperture(vm->pages[j]->number) &&
               !vm->pages[j]->shared_host && vm->pages[j]->number == p->number + (j - i) &&
               vm->pages[j]->permissions == p->permissions)
            ++j;
        uint64_t addr = p->number * C64_PAGE_SIZE;
        size_t run_bytes = (j - i) * C64_PAGE_SIZE;
        uint64_t run_end = addr + run_bytes;
        uint64_t pos = addr;
        while (pos < run_end) {
            off_t d_start = lseek(d->fd, (off_t)pos, SEEK_DATA);
            if (d_start < 0) {
                if (errno == ENXIO)
                    break;
                if (!pwrite_all(new_fd, d->alias + pos, (size_t)(run_end - pos), pos)) {
                    close(new_fd);
                    return false;
                }
                break;
            }
            if ((uint64_t)d_start >= run_end)
                break;
            off_t d_end = lseek(d->fd, d_start, SEEK_HOLE);
            uint64_t chunk_end =
                (d_end < 0 || (uint64_t)d_end > run_end) ? run_end : (uint64_t)d_end;
            if (!pwrite_all(new_fd, d->alias + (uint64_t)d_start,
                            (size_t)(chunk_end - (uint64_t)d_start), (uint64_t)d_start)) {
                close(new_fd);
                return false;
            }
            pos = chunk_end;
        }
        if (mmap((void *)(d->bias + addr), run_bytes, host_protection(p->permissions),
                 MAP_SHARED | MAP_FIXED, new_fd, (off_t)addr) == MAP_FAILED) {
            close(new_fd);
            return false;
        }
        i = j;
    }
    void *old_alias = d->alias;
    munmap(old_alias, C64_APERTURE);
    void *new_alias =
        mmap(old_alias, C64_APERTURE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, new_fd, 0);
    if (new_alias == MAP_FAILED)
        new_alias =
            mmap(nullptr, C64_APERTURE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, new_fd, 0);
    if (new_alias == MAP_FAILED) {
        d->alias = nullptr;
        close(new_fd);
        return false;
    }
    close(d->fd);
    d->alias = new_alias;
    d->fd = new_fd;
    ++vm->mapping_epoch;
    return true;
}

void c64_direct_unmap(c64_vm *vm, c64_guest_range range) {
    c64_direct_va *d = &vm->direct;
    if (!d->mapping || range.start.value >= C64_APERTURE)
        return;
    if (range.size.value > C64_APERTURE - range.start.value) {
        c64_direct_close(vm, true);
        return;
    }
    if (mmap((void *)(d->bias + range.start.value), range.size.value, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
        c64_direct_close(vm, true);
        return;
    }
    if (d->fd >= 0) {
        (void)mmap(d->alias + range.start.value, range.size.value, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, d->fd, (off_t)range.start.value);
        (void)fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
                        (off_t)range.size.value);
    }
}

void c64_direct_open(c64_vm *vm, c64_va_mode mode) {
    if (mode == C64_VA_AUTO) {
        const char *value = secure_getenv("CRAFT64_TEST_VA");
        static const char *const names[] = {"auto", "exact", "biased", "no-guard", "portable"};
        for (unsigned i = 1; value && i < sizeof(names) / sizeof(*names); ++i)
            if (!strcmp(value, names[i]))
                mode = (c64_va_mode)i;
    }
    if (vm->direct.mapping || mode == C64_VA_PORTABLE || sysconf(_SC_PAGESIZE) != C64_PAGE_SIZE)
        return;
    for (size_t i = 0; i < vm->count && c64_in_aperture(vm->pages[i]->number); ++i) {
        c64_page *p = vm->pages[i];
        if ((p->shared_host && !p->private_file) || (p->permissions && !(p->permissions & C64_PERM_READ)))
            return;
    }
    c64_direct_va *d = &vm->direct;
    const uint64_t tails[] = {(UINT64_C(1) << 35) + HEAD, HEAD, 0};
    for (unsigned biased = 0; biased < 2 && !d->mapping; ++biased) {
        if ((!biased && (mode == C64_VA_BIASED || mode == C64_VA_NO_GUARD ||
                         (vm->count && vm->pages[0]->number < HEAD / C64_PAGE_SIZE) || !low_hole())) ||
            (biased && mode == C64_VA_EXACT))
            continue;
        for (unsigned i = mode == C64_VA_NO_GUARD ? 2u : 0u; i < 3; ++i)
            if (reserve(d, !biased, tails[i]))
                break;
    }
    if (!d->mapping)
        return;
    int fd = memfd_create("craft64-data", MFD_CLOEXEC);
    if (fd < 0)
        goto fail;
    if (ftruncate(fd, (off_t)C64_APERTURE))
        goto fail;
    void *alias =
        mmap(nullptr, C64_APERTURE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (alias == MAP_FAILED)
        goto fail;
    d->alias = alias;
    void *gens = mmap(nullptr, (C64_APERTURE / C64_PAGE_SIZE) * sizeof(*d->generations),
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (gens == MAP_FAILED)
        goto fail;
    d->generations = gens;
    /* Vector memory checks permissions densely. Allocating the map with the
       aperture keeps it a structural change, made only under the VM lock. */
    void *perms = mmap(nullptr, C64_APERTURE / C64_PAGE_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (perms != MAP_FAILED)
        d->permissions = perms;
    /* Install consecutive equally protected pages with a single mapping. The
       persistent writable alias lets checked stores update guest code safely. */
    for (size_t i = 0; i < vm->count && c64_in_aperture(vm->pages[i]->number);) {
        c64_page *p = vm->pages[i];
        size_t j = i;
        do {
            c64_page *q = vm->pages[j];
            d->generations[q->number] = q->generation;
            if (d->permissions)
                d->permissions[q->number] = (uint8_t)q->permissions;
            memcpy(d->alias + q->number * C64_PAGE_SIZE, q->shared_host ? q->shared_host : q->data,
                   C64_PAGE_SIZE);
            ++j;
        } while (j < vm->count && c64_in_aperture(vm->pages[j]->number) &&
                 vm->pages[j]->number == p->number + j - i &&
                 vm->pages[j]->permissions == p->permissions);
        uint64_t addr = p->number * C64_PAGE_SIZE;
        if (mmap((void *)(d->bias + addr), (j - i) * C64_PAGE_SIZE, host_protection(p->permissions), MAP_SHARED | MAP_FIXED, fd,
                 (off_t)addr) == MAP_FAILED)
            goto fail;
        i = j;
    }
    d->fd = fd;
    size_t shrunk = 0;
    for (size_t i = 0; i < vm->count && c64_in_aperture(vm->pages[i]->number); ++i) {
        c64_page *p = vm->pages[i];
        if (!p->shared_host && !p->direct_only && p->refs == 1 && !p->alias_next) {
            c64_page *slim = malloc(sizeof(*slim));
            if (slim) {
                *slim = *p;
                slim->direct_only = true;
                vm->pages[i] = slim;
                free(p);
                ++shrunk;
            }
        }
    }
#ifdef __GLIBC__
    if (shrunk >= 256)
        (void)malloc_trim(0);
#else
    (void)shrunk;
#endif
    return;
fail:
    if (fd >= 0)
        close(fd);
    c64_direct_close(vm, false);
}
#else
void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    (void)vm;
    (void)range;
    (void)permissions;
}
void c64_direct_map(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    (void)vm;
    (void)range;
    (void)permissions;
}
void c64_direct_map_nozero(c64_vm *vm, c64_guest_range range, unsigned permissions) {
    (void)vm;
    (void)range;
    (void)permissions;
}
void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
                           uint64_t offset) {
    (void)vm; (void)range; (void)permissions; (void)fd; (void)offset;
}
void c64_direct_map_private(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
                            uint64_t offset) {
    (void)vm; (void)range; (void)permissions; (void)fd; (void)offset;
}
void c64_direct_zero(c64_vm *vm, c64_guest_range range) {
    (void)vm; (void)range;
}
bool c64_direct_fork_child(c64_vm *vm) {
    (void)vm;
    return false;
}
void c64_direct_unmap(c64_vm *vm, c64_guest_range range) {
    (void)vm;
    (void)range;
}
void c64_direct_open(c64_vm *vm, c64_va_mode mode) {
    (void)vm;
    (void)mode;
}
void c64_direct_close(c64_vm *vm, bool preserve) {
    (void)vm;
    (void)preserve;
}
#endif
