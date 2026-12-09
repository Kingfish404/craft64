#define _GNU_SOURCE
#include "linux/desktop_memory.h"
#include "linux/desktop.h"
#include "executor/executor.h"
#include "vm/vm.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static c64_sparse_file *sparse_file_ref(c64_sparse_file *f) {
    if (f)
        ++f->refs;
    return f;
}

static void sparse_file_unref(c64_sparse_file *f) {
    if (!f || --f->refs)
        return;
    if (f->fd >= 0)
        close(f->fd);
    free(f);
}

/* Sorted, disjoint half-open extents of untouched anonymous memory (PROT_NONE
   reservations and large high-VA demand-zero mappings). The desktop VM syscall
   lock serializes edits. Committed pages live in the normal page table and
   retain their contents when protected again. */
size_t c64_sparse_next(const c64_process *p, uint64_t addr) {
    size_t lo = 0, hi = p->sparse_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (p->sparse[mid].end <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

bool c64_sparse_room(c64_process *p) {
    /* Inserting a sub-extent with different permissions can split one extent into three. */
    if (p->sparse_capacity - p->sparse_count >= 3)
        return true;
    size_t cap = p->sparse_capacity ? p->sparse_capacity * 2 : 16;
    if (cap < p->sparse_capacity || cap > SIZE_MAX / sizeof(*p->sparse))
        return false;
    c64_sparse_extent *v = realloc(p->sparse, cap * sizeof(*v));
    if (!v)
        return false;
    p->sparse = v;
    p->sparse_capacity = cap;
    return true;
}

static void sparse_replace(c64_process *p, uint64_t start, uint64_t end, bool insert, uint8_t perm,
                           c64_sparse_file *file, uint64_t file_offset) {
    if (start >= end)
        return;
    size_t i = c64_sparse_next(p, start);
    size_t j = i;
    while (j < p->sparse_count && p->sparse[j].start < end)
        ++j;
    c64_sparse_extent parts[3];
    size_t count = 0;
    if (insert) {
        bool has_left = i != j && p->sparse[i].start < start;
        uint64_t left_start = has_left ? p->sparse[i].start : 0;
        uint8_t left_perm = has_left ? p->sparse[i].perm : 0;
        c64_sparse_file *left_file = has_left ? p->sparse[i].file : nullptr;
        uint64_t left_off = has_left ? p->sparse[i].file_offset : 0;
        bool has_right = i != j && p->sparse[j - 1].end > end;
        uint64_t right_end = has_right ? p->sparse[j - 1].end : 0;
        uint8_t right_perm = has_right ? p->sparse[j - 1].perm : 0;
        c64_sparse_file *right_file = has_right ? p->sparse[j - 1].file : nullptr;
        uint64_t right_off =
            has_right && right_file ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
        if (!file) {
            if (has_left && !left_file && left_perm == perm) {
                start = left_start;
                has_left = false;
            }
            if (has_right && !right_file && right_perm == perm) {
                end = right_end;
                has_right = false;
            }
            if (!has_left && i && !p->sparse[i - 1].file && p->sparse[i - 1].end == start &&
                p->sparse[i - 1].perm == perm)
                start = p->sparse[--i].start;
            if (!has_right && j < p->sparse_count && !p->sparse[j].file && p->sparse[j].start == end &&
                p->sparse[j].perm == perm)
                end = p->sparse[j++].end;
        }
        if (has_left)
            parts[count++] = (c64_sparse_extent){left_start, start, left_perm,
                                                 sparse_file_ref(left_file), left_off};
        parts[count++] = (c64_sparse_extent){start, end, perm, sparse_file_ref(file), file_offset};
        if (has_right)
            parts[count++] = (c64_sparse_extent){end, right_end, right_perm,
                                                 sparse_file_ref(right_file), right_off};
    } else if (i != j) {
        if (p->sparse[i].start < start)
            parts[count++] = (c64_sparse_extent){p->sparse[i].start, start, p->sparse[i].perm,
                                                 sparse_file_ref(p->sparse[i].file),
                                                 p->sparse[i].file_offset};
        if (p->sparse[j - 1].end > end) {
            c64_sparse_file *rf = p->sparse[j - 1].file;
            uint64_t roff = rf ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
            parts[count++] = (c64_sparse_extent){end, p->sparse[j - 1].end, p->sparse[j - 1].perm,
                                                 sparse_file_ref(rf), roff};
        }
    } else
        return;
    for (size_t k = i; k < j; ++k)
        sparse_file_unref(p->sparse[k].file);
    memmove(p->sparse + i + count, p->sparse + j, (p->sparse_count - j) * sizeof(*parts));
    memcpy(p->sparse + i, parts, count * sizeof(*parts));
    p->sparse_count = p->sparse_count - (j - i) + count;
}

void c64_sparse_edit(c64_process *p, uint64_t start, uint64_t end, bool insert) {
    sparse_replace(p, start, end, insert, 0, nullptr, 0);
}

void c64_sparse_set(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
    sparse_replace(p, start, end, true, perm, nullptr, 0);
}

bool c64_sparse_set_shared_file(c64_process *p, uint64_t start, uint64_t end, uint8_t perm,
                                int host_fd, uint64_t file_offset) {
    int dup_fd = fcntl(host_fd, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0)
        return false;
    c64_sparse_file *f = malloc(sizeof(*f));
    if (!f) {
        close(dup_fd);
        return false;
    }
    *f = (c64_sparse_file){.fd = dup_fd, .refs = 1};
    sparse_replace(p, start, end, true, perm, f, file_offset);
    sparse_file_unref(f);
    return true;
}

void c64_sparse_destroy(c64_process *p) {
    for (size_t i = 0; i < p->sparse_count; ++i)
        sparse_file_unref(p->sparse[i].file);
    free(p->sparse);
    p->sparse = nullptr;
    p->sparse_count = p->sparse_capacity = 0;
}

static bool access_permitted(uint8_t perm, c64_access access) {
    if (!perm)
        return false;
    if (access == C64_ACCESS_WRITE)
        return (perm & C64_PERM_WRITE) != 0;
    if (access == C64_ACCESS_FETCH)
        return (perm & C64_PERM_EXEC) != 0;
    return (perm & C64_PERM_READ) != 0;
}

static bool materialize_extent_slice(c64_process *p, const c64_sparse_extent *ext,
                                     uint64_t chunk_start, uint64_t chunk_end) {
    uint64_t len = chunk_end - chunk_start;
    if (!c64_sparse_room(p))
        return false;
    if (ext->file) {
        struct stat sb;
        if (fstat(ext->file->fd, &sb) < 0 || sb.st_size <= 0)
            return false;
        uint64_t file_end = ((uint64_t)sb.st_size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
        uint64_t off = ext->file_offset + (chunk_start - ext->start);
        if (off >= file_end)
            return false;
        if (len > file_end - off) {
            len = file_end - off;
            chunk_end = chunk_start + len;
        }
        if (c64_vm_map_shared(p->vm, (c64_guest_range){{chunk_start}, {len}}, ext->perm,
                              ext->file->fd, off, true) != C64_OK)
            return false;
        c64_sparse_edit(p, chunk_start, chunk_end, false);
        return true;
    }
    if (!c64_backing_fits(p->vm, len, 0) ||
        c64_exec_map(p->vm, (c64_guest_range){{chunk_start}, {len}}, ext->perm) != C64_OK)
        return false;
    size_t pos = c64_page_position(p->vm, chunk_start / C64_PAGE_SIZE);
    for (size_t k = 0; k < len / C64_PAGE_SIZE; ++k)
        p->vm->pages[pos + k]->anon_id = p->vm->mapping_epoch;
    c64_sparse_edit(p, chunk_start, chunk_end, false);
    return true;
}

bool c64_sparse_demand_fault(c64_process *p, uint64_t addr, c64_access access, bool *prot_fault) {
    if (prot_fault)
        *prot_fault = false;
    if (!p || !p->desktop)
        return false;
    uint64_t page = addr & ~UINT64_C(4095);
    c64_gate_exclusive(p);
    bool ok = false;
    if (c64_vm_probe(p->vm, addr, 1, access, 1, nullptr) == C64_OK) {
        ok = true;
    } else if (p->sparse_count) {
        size_t i = c64_sparse_next(p, page);
        if (i < p->sparse_count && p->sparse[i].start <= page) {
            if (access_permitted(p->sparse[i].perm, access)) {
                c64_sparse_extent ext = p->sparse[i];
                uint64_t chunk_start = page & ~UINT64_C(0xffff); /* 64 KiB demand chunk */
                if (chunk_start < ext.start)
                    chunk_start = ext.start;
                uint64_t chunk_end = chunk_start + UINT64_C(0x10000);
                if (chunk_end > ext.end)
                    chunk_end = ext.end;
                ok = materialize_extent_slice(p, &ext, chunk_start, chunk_end);
            } else if (prot_fault) {
                *prot_fault = true;
            }
        }
    }
    c64_gate_release(p);
    return ok;
}

bool c64_sparse_materialize_range(c64_process *p, uint64_t addr, size_t size, c64_access access) {
    if (!p || !p->desktop || !p->sparse_count || !size)
        return false;
    uint64_t start = addr & ~UINT64_C(4095);
    uint64_t end = (addr + size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
    if (end <= start)
        return false;
    c64_gate_exclusive(p);
    bool any = false;
    for (uint64_t cur = start; cur < end;) {
        size_t i = c64_sparse_next(p, cur);
        if (i >= p->sparse_count || p->sparse[i].start >= end)
            break;
        if (p->sparse[i].start > cur)
            cur = p->sparse[i].start;
        c64_sparse_extent ext = p->sparse[i];
        uint64_t part_end = ext.end < end ? ext.end : end;
        if (!access_permitted(ext.perm, access) ||
            !materialize_extent_slice(p, &ext, cur, part_end)) {
            any = false;
            break;
        }
        any = true;
        cur = part_end;
    }
    c64_gate_release(p);
    return any;
}
