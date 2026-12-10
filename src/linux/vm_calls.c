#define _POSIX_C_SOURCE 200809L
#include "linux/calls.h"
#include "linux/desktop_memory.h"
#include "executor/executor.h"
#include "base/checked.h"
#include "vm/vm.h"
#include "host/linux/host.h"
#include <errno.h>
#include <string.h>
#include <unistd.h>

enum {
    MAP_SHARED_GUEST = 1,
    MAP_PRIVATE_GUEST = 2,
    MAP_FIXED_GUEST = 0x10,
    MAP_ANON_GUEST = 0x20,
    MAP_GROWSDOWN_GUEST = 0x100,
    MAP_DENYWRITE_GUEST = 0x800,
    MAP_LOCKED_GUEST = 0x2000,
    MAP_NORESERVE_GUEST = 0x4000,
    MAP_POPULATE_GUEST = 0x8000,
    MAP_NONBLOCK_GUEST = 0x10000,
    MAP_STACK_GUEST = 0x20000,
    MAP_FIXED_NOREPLACE_GUEST = 0x100000,
    PROT_BTI_GUEST = 0x10
};

static bool round_page(uint64_t value, uint64_t *rounded) {
    if (!c64_add_u64(value, C64_PAGE_SIZE - 1, rounded))
        return false;
    *rounded &= ~UINT64_C(4095);
    return true;
}

bool c64_backing_fits(const c64_vm *vm, uint64_t size, size_t replaced) {
    uint64_t pages = size / C64_PAGE_SIZE;
    if (pages > C64_VM_LIMIT_PAGES || vm->count - replaced > C64_VM_LIMIT_PAGES - pages)
        return false;
    uint64_t bytes;
    return c64_mul_u64(size / C64_PAGE_SIZE, C64_PAGE_FULL_SIZE + sizeof(c64_page *), &bytes) &&
           c64_host_memory_fits(bytes);
}

int64_t c64_brk(c64_process *p, uint64_t requested) {
    uint64_t old_end, end;
    if (!requested || requested < p->heap_floor || requested > p->vm->limit ||
        !round_page(requested, &end) || !round_page(p->brk, &old_end))
        return (int64_t)p->brk;
    c64_status st = C64_OK;
    if (end > old_end) {
        size_t i = c64_sparse_next(p, old_end);
        if ((i < p->sparse_count && p->sparse[i].start < end) || !c64_backing_fits(p->vm, end - old_end, 0))
            return (int64_t)p->brk;
        st = c64_exec_map(p->vm, (c64_guest_range){{old_end}, {end - old_end}},
                        C64_PERM_READ | C64_PERM_WRITE);
    } else if (end < old_end) {
        st = c64_exec_unmap(p->vm, (c64_guest_range){{end}, {old_end - end}});
    }
    if (st == C64_OK)
        p->brk = requested;
    return (int64_t)p->brk;
}

static bool free_pages(const c64_vm *vm, uint64_t start, uint64_t size, uint64_t *out) {
    if (start > vm->limit || size > vm->limit - start)
        return false;
    uint64_t start_pg = start / C64_PAGE_SIZE;
    uint64_t need = size / C64_PAGE_SIZE;
    uint64_t limit_pg = vm->limit / C64_PAGE_SIZE;
    while (start_pg <= limit_pg && need <= limit_pg - start_pg) {
        size_t j = c64_page_position(vm, start_pg + need);
        if (!j || vm->pages[j - 1]->number < start_pg) {
            *out = start_pg * C64_PAGE_SIZE;
            return true;
        }
        /* vm->pages[j - 1] occupies a page in [start_pg, start_pg + need).
           Gallop past any contiguous occupied run in O(log N) instead of
           scanning hundreds of thousands of 4 KiB pages linearly. */
        size_t cur = j - 1;
        uint64_t base = vm->pages[cur]->number;
        size_t step = 1;
        while (cur + step < vm->count && vm->pages[cur + step]->number - base == step) {
            cur += step;
            base = vm->pages[cur]->number;
            step <<= 1;
        }
        size_t lo = cur, hi = cur + step < vm->count ? cur + step : vm->count - 1;
        while (lo < hi) {
            size_t mid = lo + (hi - lo + 1) / 2;
            if (vm->pages[mid]->number - vm->pages[cur]->number == mid - cur)
                lo = mid;
            else
                hi = mid - 1;
        }
        start_pg = vm->pages[lo]->number + 1;
    }
    return false;
}

bool c64_free_range(const c64_process *p, uint64_t start, uint64_t size, uint64_t *out) {
    while (free_pages(p->vm, start, size, &start)) {
        size_t i = c64_sparse_next(p, start);
        if (i == p->sparse_count || p->sparse[i].start >= start + size) {
            *out = start;
            return true;
        }
        start = p->sparse[i].end;
    }
    return false;
}

static bool free_range_aligned(const c64_process *p, uint64_t start, uint64_t size,
                               uint64_t align, uint64_t *out) {
    uint64_t mask = align - 1;
    if (start > UINT64_MAX - mask)
        return false;
    start = (start + mask) & ~mask;
    while (c64_free_range(p, start, size, &start)) {
        uint64_t aligned = (start + mask) & ~mask;
        if (aligned == start) {
            *out = start;
            return true;
        }
        if (aligned < start)
            return false;
        start = aligned;
    }
    return false;
}

static int fill(c64_vm *staged, c64_guest_range range, int fd, uint64_t offset) {
    uint8_t buf[65536];
    uint64_t pos = 0;
    bool direct_pages = !staged->remote && !staged->direct.alias &&
                        staged->count == range.size.value / C64_PAGE_SIZE;
    while (pos < range.size.value) {
        uint64_t left = range.size.value - pos;
        size_t size = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
        ssize_t n = pread(fd, buf, size, (off_t)(offset + pos));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return c64_guest_errno(errno);
        if (!n)
            break;
        if (direct_pages) {
            size_t done = 0;
            while (done < (size_t)n) {
                uint64_t cur = pos + done;
                size_t pg = (size_t)(cur / C64_PAGE_SIZE);
                size_t off = (size_t)(cur % C64_PAGE_SIZE);
                size_t chunk = C64_PAGE_SIZE - off;
                if (chunk > (size_t)n - done)
                    chunk = (size_t)n - done;
                memcpy(staged->pages[pg]->data + off, buf + done, chunk);
                staged->pages[pg]->zero_clean = false;
                done += chunk;
            }
        } else if (c64_exec_write(staged, range.start.value + pos, buf, (size_t)n, nullptr) != C64_OK)
            return C64_ENOMEM;
        pos += (uint64_t)n;
    }
    return 0;
}

int64_t c64_mmap(c64_process *p, const uint64_t a[6]) {
    uint64_t flags = a[3], size, addr = a[0];
    bool fixed_noreplace = (flags & MAP_FIXED_NOREPLACE_GUEST) != 0;
    bool fixed = ((flags & MAP_FIXED_GUEST) != 0) || fixed_noreplace;
    bool anon = (flags & MAP_ANON_GUEST) != 0;
    bool shared_ro = (flags & MAP_SHARED_GUEST) && !(flags & MAP_PRIVATE_GUEST) && !anon &&
                     (p->desktop || a[2] == C64_PERM_READ);
    const uint64_t allowed = MAP_SHARED_GUEST | MAP_PRIVATE_GUEST | MAP_FIXED_GUEST |
                             MAP_FIXED_NOREPLACE_GUEST | MAP_ANON_GUEST | MAP_GROWSDOWN_GUEST |
                             MAP_DENYWRITE_GUEST | MAP_LOCKED_GUEST | MAP_NORESERVE_GUEST |
                             MAP_POPULATE_GUEST | MAP_NONBLOCK_GUEST | MAP_STACK_GUEST;
    if (!a[1] || (!(flags & MAP_PRIVATE_GUEST) && !shared_ro) ||
        ((flags & MAP_PRIVATE_GUEST) && (flags & MAP_SHARED_GUEST)) || (flags & ~allowed) ||
        a[2] > 7 || (fixed && addr % C64_PAGE_SIZE) || a[5] % C64_PAGE_SIZE)
        return -C64_EINVAL;
    if (!round_page(a[1], &size) || size > p->vm->limit)
        return -C64_ENOMEM;
    if (fixed_noreplace) {
        if (!addr || addr > p->vm->limit || size > p->vm->limit - addr)
            return -C64_ENOMEM;
        if (c64_page_position(p->vm, (addr + size) / C64_PAGE_SIZE) >
            c64_page_position(p->vm, addr / C64_PAGE_SIZE))
            return -C64_EEXIST;
        size_t si = c64_sparse_next(p, addr);
        if (si < p->sparse_count && p->sparse[si].start < addr + size)
            return -C64_EEXIST;
    }
    c64_file *file = nullptr;
    if (anon) {
        if (!p->desktop && (uint32_t)a[4] != UINT32_MAX)
            return -C64_EINVAL;
    } else {
        file = c64_fd_get(p, a[4]);
        if (!file)
            return -C64_EBADF;
        if (file->host < 0 || (file->flags & 3) == 1)
            return -C64_EACCES;
        if (a[5] > INT64_MAX || size - 1 > INT64_MAX - a[5])
            return -C64_EOVERFLOW;
    }
    bool reserve = p->desktop && anon && !a[2];
    bool high_shared = p->desktop && shared_ro && !a[0] && size > (UINT64_C(1) << 28);
    bool placed = false;
    if (!fixed) {
        /* Advisory non-MAP_FIXED hints above C64_APERTURE (e.g. Chromium V8 and
           PartitionAlloc random 40-bit hints) should still land inside Direct-VA
           whenever they fit, eliminating memory_slow trampolines on heap/DOM/Skia.
           For large power-of-2 PROT_NONE reservations (such as PartitionAlloc's
           32 GiB aligned GigaCage or V8's 4 GiB pointer-compression cage), honor
           natural size alignment inside [0, C64_APERTURE) on the first try so the
           allocator does not reject an unaligned slot and spill above 64 GiB. */
        if (p->desktop && reserve && size >= (UINT64_C(1) << 20) &&
            (size & (size - 1)) == 0 && size <= (C64_APERTURE >> 1)) {
            uint64_t aligned_addr;
            if (free_range_aligned(p, UINT64_C(0x80000000), size, size, &aligned_addr) &&
                aligned_addr <= C64_APERTURE - size) {
                addr = aligned_addr;
                placed = true;
            }
        }
        if (!placed) {
            if (p->desktop && addr >= C64_APERTURE && !high_shared && size <= C64_APERTURE)
                addr = 0;
            if ((high_shared || (reserve && !addr && size > C64_APERTURE))) {
                if (!c64_free_range(p, C64_APERTURE, size, &addr))
                    return -C64_ENOMEM;
            } else if (!addr || !round_page(addr, &addr) || !c64_free_range(p, addr, size, &addr)) {
                uint64_t start = p->mmap_cursor;
                if (!c64_free_range(p, start, size, &addr))
                    return -C64_ENOMEM;
                /* Keep desktop mappings (including V8/PartitionAlloc cages up to 32 GiB
                   and shared compositor/Mojo buffers) inside the Direct-VA aperture by
                   reclaiming freed gaps in [2 GiB, C64_APERTURE) before spilling above it. */
                if (p->desktop && size < C64_APERTURE && addr >= C64_APERTURE) {
                    uint64_t low;
                    if (c64_free_range(p, UINT64_C(0x80000000), size, &low) &&
                        low <= C64_APERTURE - size)
                        addr = low;
                }
            }
        }
    }
    if (addr > p->vm->limit || size > p->vm->limit - addr)
        return -C64_ENOMEM;
    size_t replaced = fixed ? c64_page_position(p->vm, (addr + size) / C64_PAGE_SIZE) -
                                  c64_page_position(p->vm, addr / C64_PAGE_SIZE) : 0;
    bool sparse_shared = p->desktop && shared_ro &&
                         (size >= (UINT64_C(1) << 26) || size / C64_PAGE_SIZE > C64_VM_LIMIT_PAGES);
    if (!reserve && p->desktop && anon && size >= (UINT64_C(1) << 22) &&
        (addr >= C64_APERTURE || !c64_backing_fits(p->vm, size, replaced)))
        reserve = true;
    if ((reserve || sparse_shared || (fixed && p->sparse_count)) && !c64_sparse_room(p))
        return -C64_ENOMEM;
    bool private_ro_file = !p->vm->remote && !anon && (flags & MAP_PRIVATE_GUEST) &&
                           !((unsigned)a[2] & C64_PERM_WRITE) && ((unsigned)a[2] & C64_PERM_READ);
    if (!reserve && !sparse_shared && !private_ro_file && !shared_ro &&
        !c64_backing_fits(p->vm, size, replaced))
        return -C64_ENOMEM;
    if ((private_ro_file || (shared_ro && !sparse_shared)) &&
        (size / C64_PAGE_SIZE > C64_VM_LIMIT_PAGES ||
         p->vm->count - replaced > C64_VM_LIMIT_PAGES - size / C64_PAGE_SIZE))
        return -C64_ENOMEM;
    c64_guest_range range = {{addr}, {size}};
    unsigned perm = (unsigned)a[2];
    int error = 0;
    if (reserve) {
        if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
            return -C64_ENOMEM;
        c64_sparse_set(p, addr, addr + size, (uint8_t)perm);
    } else if (sparse_shared) {
        if ((perm & C64_PERM_WRITE) && (file->flags & 3) != 2)
            return -C64_EACCES;
        if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
            return -C64_ENOMEM;
        if (!c64_sparse_set_shared_file(p, addr, addr + size, (uint8_t)perm, file->host, a[5]))
            return -C64_ENOMEM;
    } else if (p->desktop && shared_ro) {
        if ((perm & C64_PERM_WRITE) && (file->flags & 3) != 2)
            return -C64_EACCES;
        c64_status st = c64_vm_map_shared(p->vm, range, perm, file->host, a[5], fixed);
        if (st != C64_OK)
            return st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
    } else if (anon && !fixed) {
        if (c64_exec_map(p->vm, range, perm) != C64_OK)
            return -C64_ENOMEM;
    } else if (anon && fixed && !p->vm->remote) {
        if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
            return -C64_ENOMEM;
        if (c64_exec_map(p->vm, range, perm) != C64_OK)
            return -C64_ENOMEM;
    } else {
        c64_status pf_st = private_ro_file
                               ? c64_vm_map_private_file(p->vm, range, perm, file->host, a[5], fixed)
                               : C64_ERR_UNSUPPORTED;
        if (pf_st == C64_ERR_UNSUPPORTED) {
            if (!c64_backing_fits(p->vm, size, replaced))
                return -C64_ENOMEM;
            c64_vm *staged = nullptr;
            c64_status st = c64_vm_create(48, &staged);
            if (st == C64_OK)
                st = c64_exec_map(staged, range, file ? C64_PERM_WRITE : perm);
            if (st == C64_OK && file) {
                error = fill(staged, range, file->host, a[5]);
                if (!error)
                    st = c64_exec_protect(staged, range, perm);
            }
            if (!error && st == C64_OK)
                st = c64_exec_install(p->vm, staged, fixed);
            c64_vm_destroy(staged);
            if (error)
                return -error;
            if (st != C64_OK)
                return -C64_ENOMEM;
        } else if (pf_st != C64_OK) {
            return -C64_ENOMEM;
        }
    }
    if (fixed && !reserve && !sparse_shared)
        c64_sparse_edit(p, addr, addr + size, false);
    if (anon && !reserve) {
        size_t pos = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
        for (size_t i = 0; i < size / C64_PAGE_SIZE; ++i)
            p->vm->pages[pos + i]->anon_id = p->vm->mapping_epoch;
    }
    if (fixed && replaced)
        c64_vm_unregister_libc_range(p->vm, addr, size);
    if (file && (perm & C64_PERM_EXEC) && !reserve)
        c64_vm_register_libc_elf(p->vm, file->host, addr, a[5], size);
    if (!fixed && !placed && (!p->desktop || !a[0]) && addr + size > p->mmap_cursor &&
        (!p->desktop || addr + size <= C64_APERTURE))
        p->mmap_cursor = addr + size;
    return (int64_t)addr;
}

int64_t c64_page_call(c64_process *p, const uint64_t a[6], bool protect) {
    uint64_t size;
    if (a[0] % C64_PAGE_SIZE || !round_page(a[1], &size) || (!size && !protect) ||
        (protect && (a[2] & ~(UINT64_C(7) | PROT_BTI_GUEST))))
        return -C64_EINVAL;
    if (a[0] >= p->vm->limit || size > p->vm->limit - a[0])
        return protect ? -C64_ENOMEM : -C64_EINVAL;
    if (!size)
        return 0;
    c64_guest_range range = {{a[0]}, {size}};
    size_t i = c64_sparse_next(p, a[0]);
    uint64_t end = a[0] + size;
    bool sparse = i < p->sparse_count && p->sparse[i].start < end;
    if (sparse && !c64_sparse_room(p))
        return -C64_ENOMEM;
    if (!protect) {
        if (c64_exec_unmap(p->vm, range) != C64_OK)
            return -C64_EINVAL;
        c64_vm_unregister_libc_range(p->vm, a[0], size);
        if (sparse)
            c64_sparse_edit(p, a[0], end, false);
        return 0;
    }
    unsigned perm = (unsigned)(a[2] & 7);
    if (!(perm & C64_PERM_EXEC))
        c64_vm_unregister_libc_range(p->vm, a[0], size);
    for (uint64_t addr = a[0]; addr < end;) {
        i = c64_sparse_next(p, addr);
        uint64_t next = end;
        bool lazy = false;
        if (i < p->sparse_count) {
            lazy = p->sparse[i].start <= addr;
            uint64_t edge = lazy ? p->sparse[i].end : p->sparse[i].start;
            if (edge < next)
                next = edge;
        }
        c64_guest_range part = {{addr}, {next - addr}};
        if (lazy) {
            if (p->sparse[i].file) {
                if (!c64_sparse_room(p))
                    return -C64_ENOMEM;
                int ffd = p->sparse[i].file->fd;
                uint64_t foff = p->sparse[i].file_offset + (addr - p->sparse[i].start);
                if (!c64_sparse_set_shared_file(p, addr, next, (uint8_t)perm, ffd, foff))
                    return -C64_ENOMEM;
            } else if (!perm || (p->desktop && next - addr >= (UINT64_C(1) << 20) &&
                                 (addr >= C64_APERTURE || !c64_backing_fits(p->vm, next - addr, 0)))) {
                if (!c64_sparse_room(p))
                    return -C64_ENOMEM;
                c64_sparse_set(p, addr, next, (uint8_t)perm);
            } else {
                if (!c64_backing_fits(p->vm, next - addr, 0) ||
                    c64_exec_map(p->vm, part, perm) != C64_OK)
                    return -C64_ENOMEM;
                size_t pos = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
                for (size_t j = 0; j < (next - addr) / C64_PAGE_SIZE; ++j)
                    p->vm->pages[pos + j]->anon_id = p->vm->mapping_epoch;
                c64_sparse_edit(p, addr, next, false);
            }
        } else {
            c64_status st = c64_exec_protect(p->vm, part, perm);
            if (st != C64_OK)
                return p->desktop && st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
        }
        addr = next;
    }
    return 0;
}

static bool mapped(c64_vm *vm, uint64_t addr, uint64_t size, size_t *pos) {
    if (addr >= vm->limit || size > vm->limit - addr)
        return false;
    *pos = c64_page_position(vm, addr / C64_PAGE_SIZE);
    size_t pages = (size_t)(size / C64_PAGE_SIZE);
    return pages <= vm->count - *pos &&
           (!pages || vm->pages[*pos + pages - 1]->number == (addr + size) / C64_PAGE_SIZE - 1);
}

int64_t c64_mremap(c64_process *p, const uint64_t a[6]) {
    uint64_t addr = a[0], old, size;
    bool fixed = (a[3] & 2) != 0;
    if (addr % C64_PAGE_SIZE || !a[1] || !a[2] || a[3] > 3 ||
        (fixed && (a[3] != 3 || a[4] % C64_PAGE_SIZE)))
        return -C64_EINVAL;
    if (!round_page(a[1], &old) || !round_page(a[2], &size) || size > p->vm->limit)
        return -C64_ENOMEM;
    size_t ext = c64_sparse_next(p, addr);
    if (ext < p->sparse_count && !p->sparse[ext].file && p->sparse[ext].start <= addr &&
        old <= p->sparse[ext].end - addr) {
        uint8_t sperm = p->sparse[ext].perm;
        if (!c64_sparse_room(p))
            return -C64_ENOMEM;
        uint64_t dst;
        if (fixed) {
            dst = a[4];
            if (dst > p->vm->limit - size || (dst < addr + old && addr < dst + size))
                return -C64_EINVAL;
            if (c64_exec_unmap(p->vm, (c64_guest_range){{dst}, {size}}) != C64_OK)
                return -C64_ENOMEM;
        } else if (size <= old) {
            if (size < old)
                c64_sparse_edit(p, addr + size, addr + old, false);
            return (int64_t)addr;
        } else if (c64_free_range(p, addr + old, size - old, &dst) && dst == addr + old) {
            c64_sparse_set(p, dst, addr + size, sperm);
            return (int64_t)addr;
        } else if (!a[3] || !c64_free_range(p, p->mmap_cursor, size, &dst))
            return -C64_ENOMEM;
        c64_sparse_edit(p, addr, addr + old, false);
        c64_sparse_set(p, dst, dst + size, sperm);
        if (!fixed)
            p->mmap_cursor = dst + size;
        return (int64_t)dst;
    }
    size_t pos;
    if (!mapped(p->vm, addr, old, &pos))
        return -C64_EFAULT;
    uint64_t id = p->vm->pages[pos]->anon_id;
    unsigned perm = p->vm->pages[pos]->permissions;
    for (size_t i = 0; i < old / C64_PAGE_SIZE; ++i)
        if (!id || p->vm->pages[pos + i]->anon_id != id || p->vm->pages[pos + i]->permissions != perm)
            return -C64_EFAULT;

    uint64_t dst = a[4];
    size_t replaced = (size_t)(old / C64_PAGE_SIZE);
    if (fixed) {
        if (dst > p->vm->limit - size || (dst < addr + old && addr < dst + size))
            return -C64_EINVAL;
        if (p->sparse_count && !c64_sparse_room(p))
            return -C64_ENOMEM;
        replaced += c64_page_position(p->vm, (dst + size) / C64_PAGE_SIZE) -
                    c64_page_position(p->vm, dst / C64_PAGE_SIZE);
    } else if (size <= old) {
        if (size < old && c64_exec_unmap(p->vm, (c64_guest_range){{addr + size}, {old - size}}) != C64_OK)
            return -C64_ENOMEM;
        return (int64_t)addr;
    }

    if (!c64_backing_fits(p->vm, size, replaced))
        return -C64_ENOMEM;
    if (!fixed) {
        uint64_t extra = size - old;
        if (c64_free_range(p, addr + old, extra, &dst) && dst == addr + old) {
            if (c64_exec_map(p->vm, (c64_guest_range){{dst}, {extra}}, perm) != C64_OK)
                return -C64_ENOMEM;
            pos = c64_page_position(p->vm, dst / C64_PAGE_SIZE);
            for (size_t i = 0; i < extra / C64_PAGE_SIZE; ++i)
                p->vm->pages[pos + i]->anon_id = id;
            return (int64_t)addr;
        }
        if (!a[3] || !c64_free_range(p, p->mmap_cursor, size, &dst))
            return -C64_ENOMEM;
    }
    if (!(perm & C64_PERM_READ))
        return -C64_EACCES;
    if (p->vm->mapping_epoch >= UINT64_MAX - 1 || p->vm->mutation >= UINT64_MAX - 1)
        return -C64_ENOMEM;
    c64_vm *stage = nullptr;
    c64_status st = c64_vm_create(48, &stage);
    if (st == C64_OK)
        st = c64_vm_map(stage, (c64_guest_range){{dst}, {size}}, perm);
    for (size_t i = 0; st == C64_OK && i < stage->count; ++i) {
        stage->pages[i]->anon_id = id;
        if (i < old / C64_PAGE_SIZE) {
            stage->pages[i]->zero_clean = false;
            st = c64_exec_read(p->vm, addr + i * C64_PAGE_SIZE, stage->pages[i]->data, C64_PAGE_SIZE, nullptr);
        }
    }
    if (st == C64_OK)
        st = c64_exec_install(p->vm, stage, fixed);
    c64_vm_destroy(stage);
    if (st != C64_OK)
        return -C64_ENOMEM;
    if (c64_exec_unmap(p->vm, (c64_guest_range){{addr}, {old}}) != C64_OK)
        return -C64_EFAULT;
    if (fixed)
        c64_sparse_edit(p, dst, dst + size, false);
    else
        p->mmap_cursor = dst + size;
    return (int64_t)dst;
}

static int64_t advise_pages(c64_process *p, uint64_t addr, uint64_t size, uint64_t advice) {
    size_t pos;
    if (!mapped(p->vm, addr, size, &pos))
        return -C64_ENOMEM;
    /* Access-pattern, huge-page and core-dump hints do not change guest bytes. */
    if (advice <= 3 || advice == 8 || advice == 14 || advice == 15 || advice == 16 || advice == 17 ||
        advice == 20 || advice == 21)
        return 0;
    if (advice != 4)
        return -C64_EINVAL;
    if (!size)
        return 0;
    if (!p->vm->remote) {
        c64_status st = c64_vm_zero_anonymous(p->vm, (c64_guest_range){{addr}, {size}});
        return st == C64_OK ? 0 : st == C64_ERR_NOT_FOUND ? -C64_ENOMEM : -C64_EINVAL;
    }
    uint64_t id = p->vm->pages[pos]->anon_id;
    unsigned perm = p->vm->pages[pos]->permissions;
    for (size_t i = 0; i < size / C64_PAGE_SIZE; ++i)
        if (!id || p->vm->pages[pos + i]->anon_id != id || p->vm->pages[pos + i]->permissions != perm)
            return -C64_EINVAL;
    c64_vm *stage = nullptr;
    c64_status st = c64_vm_create(48, &stage);
    if (st == C64_OK)
        st = c64_vm_map(stage, (c64_guest_range){{addr}, {size}}, perm);
    if (st == C64_OK) {
        for (size_t i = 0; i < stage->count; ++i)
            stage->pages[i]->anon_id = id;
        st = c64_exec_install(p->vm, stage, true);
    }
    c64_vm_destroy(stage);
    return st == C64_OK ? 0 : -C64_ENOMEM;
}

int64_t c64_madvise(c64_process *p, const uint64_t a[6]) {
    uint64_t addr = a[0], size;
    if (addr % C64_PAGE_SIZE || !round_page(a[1], &size))
        return -C64_EINVAL;
    if (!p->desktop)
        return advise_pages(p, addr, size, a[2]);
    if (addr >= p->vm->limit || size > p->vm->limit - addr)
        return -C64_ENOMEM;
    if (a[2] > 4 && a[2] != 8 && (a[2] < 14 || a[2] > 17) && a[2] != 20 && a[2] != 21)
        return -C64_EINVAL;
    uint64_t end = addr + size;
    size_t i = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
    while (addr < end) {
        size_t ext = c64_sparse_next(p, addr);
        if (ext < p->sparse_count && p->sparse[ext].start <= addr) {
            addr = p->sparse[ext].end;
            continue;
        }
        if (i == p->vm->count || p->vm->pages[i]->number != addr / C64_PAGE_SIZE)
            return -C64_ENOMEM;
        uint64_t start = addr;
        c64_page *first = p->vm->pages[i];
        do {
            addr += C64_PAGE_SIZE;
            ++i;
        } while (addr < end && i < p->vm->count && p->vm->pages[i]->number == addr / C64_PAGE_SIZE &&
                 p->vm->pages[i]->anon_id == first->anon_id && p->vm->pages[i]->permissions == first->permissions);
        int64_t ret = advise_pages(p, start, addr - start, a[2]);
        if (ret)
            return ret;
    }
    return 0;
}
