#define _GNU_SOURCE
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include "core/host/linux/host.h"
#include "os/linux/desktop/internal.h"
#include "runtime/executor/executor.h"
#include "core/vm/vm.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#include <sys/resource.h>
#endif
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

static void sparse_replace_flags(c64_process *p, uint64_t start, uint64_t end, bool insert,
								uint8_t perm, uint8_t fork_flags, c64_sparse_file *file,
								uint64_t file_offset) {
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
		uint8_t left_ff = has_left ? p->sparse[i].fork_flags : 0;
		c64_sparse_file *left_file = has_left ? p->sparse[i].file : nullptr;
		uint64_t left_off = has_left ? p->sparse[i].file_offset : 0;
		bool has_right = i != j && p->sparse[j - 1].end > end;
		uint64_t right_end = has_right ? p->sparse[j - 1].end : 0;
		uint8_t right_perm = has_right ? p->sparse[j - 1].perm : 0;
		uint8_t right_ff = has_right ? p->sparse[j - 1].fork_flags : 0;
		c64_sparse_file *right_file = has_right ? p->sparse[j - 1].file : nullptr;
		uint64_t right_off =
			has_right && right_file ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
		if (!file) {
			if (has_left && !left_file && left_perm == perm && left_ff == fork_flags) {
				start = left_start;
				has_left = false;
			}
			if (has_right && !right_file && right_perm == perm && right_ff == fork_flags) {
				end = right_end;
				has_right = false;
			}
			if (!has_left && i && !p->sparse[i - 1].file && p->sparse[i - 1].end == start &&
				p->sparse[i - 1].perm == perm && p->sparse[i - 1].fork_flags == fork_flags)
				start = p->sparse[--i].start;
			if (!has_right && j < p->sparse_count && !p->sparse[j].file && p->sparse[j].start == end &&
				p->sparse[j].perm == perm && p->sparse[j].fork_flags == fork_flags)
				end = p->sparse[j++].end;
		}
		if (has_left)
			parts[count++] = (c64_sparse_extent){left_start, start, left_perm, left_ff,
												sparse_file_ref(left_file), left_off};
		parts[count++] = (c64_sparse_extent){start, end, perm, fork_flags, sparse_file_ref(file),
											file_offset};
		if (has_right)
			parts[count++] = (c64_sparse_extent){end, right_end, right_perm, right_ff,
												sparse_file_ref(right_file), right_off};
	} else if (i != j) {
		if (p->sparse[i].start < start)
			parts[count++] = (c64_sparse_extent){p->sparse[i].start, start, p->sparse[i].perm,
												p->sparse[i].fork_flags,
												sparse_file_ref(p->sparse[i].file),
												p->sparse[i].file_offset};
		if (p->sparse[j - 1].end > end) {
			c64_sparse_file *rf = p->sparse[j - 1].file;
			uint64_t roff = rf ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
			parts[count++] = (c64_sparse_extent){end, p->sparse[j - 1].end, p->sparse[j - 1].perm,
												p->sparse[j - 1].fork_flags, sparse_file_ref(rf), roff};
		}
	} else
		return;
	for (size_t k = i; k < j; ++k)
		sparse_file_unref(p->sparse[k].file);
	memmove(p->sparse + i + count, p->sparse + j, (p->sparse_count - j) * sizeof(*parts));
	memcpy(p->sparse + i, parts, count * sizeof(*parts));
	__atomic_store_n(&p->sparse_count, p->sparse_count - (j - i) + count, __ATOMIC_RELEASE);
}

void c64_sparse_edit(c64_process *p, uint64_t start, uint64_t end, bool insert) {
	sparse_replace_flags(p, start, end, insert, 0, 0, nullptr, 0);
}

void c64_sparse_set(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
	sparse_replace_flags(p, start, end, true, perm, 0, nullptr, 0);
}

bool c64_sparse_set_fork_flags(c64_process *p, uint64_t start, uint64_t end, uint8_t set_mask,
								uint8_t clear_mask) {
	for (uint64_t cur = start; cur < end;) {
		size_t i = c64_sparse_next(p, cur);
		if (i >= p->sparse_count || p->sparse[i].start >= end)
			break;
		if (p->sparse[i].start > cur)
			cur = p->sparse[i].start;
		c64_sparse_extent ext = p->sparse[i];
		uint64_t part_end = ext.end < end ? ext.end : end;
		if ((set_mask & C64_FORK_WIPEONFORK) && ext.file)
			return false;
		uint8_t nf = (uint8_t)((ext.fork_flags & ~clear_mask) | set_mask);
		if (nf != ext.fork_flags) {
			if (!c64_sparse_room(p))
				return false;
			uint64_t foff = ext.file ? ext.file_offset + (cur - ext.start) : 0;
			c64_sparse_file *sf = sparse_file_ref(ext.file);
			sparse_replace_flags(p, cur, part_end, true, ext.perm, nf, sf, foff);
			sparse_file_unref(sf);
		}
		cur = part_end;
	}
	return true;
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
	sparse_replace_flags(p, start, end, true, perm, 0, f, file_offset);
	sparse_file_unref(f);
	return true;
}

void c64_vm_apply_fork_advice(c64_process *p) {
	if (!p || !p->vm || !p->vm->has_fork_advice)
		return;
	/* Remove MADV_DONTFORK sparse extents first. */
	for (size_t i = 0; i < p->sparse_count;) {
		if (p->sparse[i].fork_flags & C64_FORK_DONTFORK) {
			uint64_t s = p->sparse[i].start, e = p->sparse[i].end;
			c64_sparse_edit(p, s, e, false);
		} else {
			++i;
		}
	}
	/* Unmap MADV_DONTFORK mapped pages in contiguous runs. */
	c64_vm *vm = p->vm;
	for (size_t i = 0; i < vm->count;) {
		if (!vm->pages[i]->dont_fork) {
			++i;
			continue;
		}
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->dont_fork &&
				vm->pages[j]->number == vm->pages[i]->number + (j - i))
			++j;
		uint64_t start = vm->pages[i]->number * C64_PAGE_SIZE;
		uint64_t len = (j - i) * C64_PAGE_SIZE;
		(void)c64_vm_unmap(vm, (c64_guest_range){{start}, {len}});
		c64_vm_unregister_libc_range(vm, start, len);
	}
	/* Zero MADV_WIPEONFORK anonymous pages. */
	uint64_t ap = c64_vm_aperture(vm);
	bool any_wiped = false;
	for (size_t i = 0; i < vm->count; ++i) {
		c64_page *pg = vm->pages[i];
		if (!pg->wipe_on_fork || c64_page_shared(pg))
			continue;
		uint64_t va = pg->number * C64_PAGE_SIZE;
		if (vm->direct.mapping && va < ap)
			c64_direct_zero(vm, (c64_guest_range){{va}, {C64_PAGE_SIZE}});
#ifdef __linux__
		if (pg->anon_mmap && pg->shared_host) {
			if (madvise(pg->shared_host, C64_PAGE_SIZE, MADV_DONTNEED) != 0)
				memset(pg->shared_host, 0, C64_PAGE_SIZE);
		} else
#endif
		if ((!vm->direct.alias || !c64_vm_in_aperture(vm, pg->number)) &&
			(!pg->direct_only || pg->shared_host)) {
			memset(c64_page_data(vm, pg), 0, C64_PAGE_SIZE);
			pg->zero_clean = false;
		}
		any_wiped = true;
	}
	if (any_wiped) {
		c64_vm_mutated(vm);
		for (size_t i = 0; i < vm->count; ++i) {
			c64_page *pg = vm->pages[i];
			if (!pg->wipe_on_fork || c64_page_shared(pg))
				continue;
			pg->generation = vm->mutation;
			if (vm->direct.generations && c64_vm_in_aperture(vm, pg->number))
				vm->direct.generations[pg->number] = vm->mutation;
		}
	}
	c64_vma_apply_fork(p);
}

void c64_sparse_destroy(c64_process *p) {
	for (size_t i = 0; i < p->sparse_count; ++i)
		sparse_file_unref(p->sparse[i].file);
	free(p->sparse);
	p->sparse = nullptr;
	__atomic_store_n(&p->sparse_count, 0u, __ATOMIC_RELEASE);
	p->sparse_capacity = 0;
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
		if (ext->fork_flags) {
			size_t pos = c64_page_position(p->vm, chunk_start / C64_PAGE_SIZE);
			for (size_t k = 0; k < len / C64_PAGE_SIZE; ++k)
				p->vm->pages[pos + k]->dont_fork = (ext->fork_flags & C64_FORK_DONTFORK) != 0;
		}
		c64_sparse_edit(p, chunk_start, chunk_end, false);
		return true;
	}
	if (!c64_backing_fits(p->vm, len, 0) ||
		c64_exec_map(p->vm, (c64_guest_range){{chunk_start}, {len}}, ext->perm) != C64_OK)
		return false;
	const c64_vma *vma = c64_vma_at(p, chunk_start);
	uint64_t mid = vma && vma->mapping_id ? vma->mapping_id : p->vm->mapping_epoch;
	size_t pos = c64_page_position(p->vm, chunk_start / C64_PAGE_SIZE);
	for (size_t k = 0; k < len / C64_PAGE_SIZE; ++k) {
		c64_page *pg = p->vm->pages[pos + k];
		pg->anon_id = mid;
		pg->dont_fork = (ext->fork_flags & C64_FORK_DONTFORK) != 0;
		pg->wipe_on_fork = (ext->fork_flags & C64_FORK_WIPEONFORK) != 0;
	}
	c64_sparse_edit(p, chunk_start, chunk_end, false);
	return true;
}

static bool grow_stack_down(c64_process *p, uint64_t page, c64_access access, bool *prot_fault) {
	if (!p->vma_count)
		return false;
	size_t vi = c64_vma_find(p, page);
	if (vi >= p->vma_count)
		return false;
	c64_vma *v = &p->vmas[vi];
	if (!(v->fork_flags & C64_VMA_GROWSDOWN) || page >= v->start)
		return false;
	uint64_t max_stack = UINT64_C(8) << 20;
#ifdef __linux__
	struct rlimit rl;
	if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0) {
		uint64_t lim = (uint64_t)rl.rlim_cur & ~UINT64_C(4095);
		if (lim > UINT64_C(64) << 20)
			lim = UINT64_C(64) << 20;
		if (lim >= C64_PAGE_SIZE)
			max_stack = lim;
	}
#endif
	if (v->end - page > max_stack)
		return false;
	uint64_t floor = C64_PAGE_SIZE;
	if (vi > 0 && p->vmas[vi - 1].end <= UINT64_MAX - C64_PAGE_SIZE) {
		uint64_t prev_guard = p->vmas[vi - 1].end + C64_PAGE_SIZE;
		if (prev_guard > floor)
			floor = prev_guard;
	}
	if (page < floor)
		return false;
	if (!access_permitted(v->perm, access)) {
		if (prot_fault)
			*prot_fault = true;
		return false;
	}
	uint64_t min_start = v->end > max_stack ? v->end - max_stack : floor;
	if (min_start < floor)
		min_start = floor;
	uint64_t grow_start = page & ~(UINT64_C(0x10000) - 1u);
	if (grow_start < min_start)
		grow_start = min_start;
	if (grow_start > page)
		grow_start = page;
	uint64_t grow_len = v->start - grow_start;
	if (!grow_len || !c64_backing_fits(p->vm, grow_len, 0))
		return false;
	if (c64_exec_map(p->vm, (c64_guest_range){{grow_start}, {grow_len}}, v->perm) != C64_OK)
		return false;
	uint64_t mid = v->mapping_id ? v->mapping_id : p->vm->mapping_epoch;
	size_t pos = c64_page_position(p->vm, grow_start / C64_PAGE_SIZE);
	for (size_t k = 0; k < grow_len / C64_PAGE_SIZE; ++k) {
		c64_page *pg = p->vm->pages[pos + k];
		pg->anon_id = mid;
		pg->dont_fork = (v->fork_flags & C64_FORK_DONTFORK) != 0;
		pg->wipe_on_fork = (v->fork_flags & C64_FORK_WIPEONFORK) != 0;
	}
	v->start = grow_start;
	p->vma_total_bytes += grow_len;
	return true;
}

bool c64_sparse_demand_fault(c64_process *p, uint64_t addr, c64_access access, bool *prot_fault,
							bool *bus_fault) {
	if (prot_fault)
		*prot_fault = false;
	if (bus_fault)
		*bus_fault = false;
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
				if (ext.file) {
					struct stat sb;
					uint64_t file_end = 0;
					if (fstat(ext.file->fd, &sb) == 0 && sb.st_size > 0)
						file_end = ((uint64_t)sb.st_size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
					uint64_t fault_off = ext.file_offset + (page - ext.start);
					if (fault_off >= file_end) {
						if (bus_fault)
							*bus_fault = true;
						c64_gate_release(p);
						return false;
					}
				}
				uint64_t avail = c64_host_memory_available();
				uint64_t base_sz =
					(ext.end - ext.start >= UINT64_C(0x40000) && avail >= (UINT64_C(1) << 30))
						? UINT64_C(0x40000)
						: UINT64_C(0x10000);
				uint64_t chunk_sz = base_sz;
				if (base_sz == UINT64_C(0x40000) && avail >= (UINT64_C(2) << 30)) {
					if (p->sparse_last_end && page >= p->sparse_last_end &&
						page - p->sparse_last_end < (UINT64_C(1) << 21)) {
						if (p->sparse_seq_shift < 3u)
							++p->sparse_seq_shift;
					} else {
						p->sparse_seq_shift = 0;
					}
					chunk_sz = base_sz << p->sparse_seq_shift;
				}
				uint64_t chunk_start = page & ~(chunk_sz - 1u);
				if (chunk_start < ext.start)
					chunk_start = ext.start;
				uint64_t chunk_end = chunk_start + chunk_sz;
				if (chunk_end > ext.end)
					chunk_end = ext.end;
				ok = materialize_extent_slice(p, &ext, chunk_start, chunk_end);
				if (ok)
					p->sparse_last_end = chunk_end;
			} else if (prot_fault) {
				*prot_fault = true;
			}
		}
	}
	if (!ok && (!prot_fault || !*prot_fault))
		ok = grow_stack_down(p, page, access, prot_fault);
	c64_gate_release(p);
	return ok;
}

bool c64_sparse_materialize_range(c64_process *p, uint64_t addr, size_t size, c64_access access) {
	if (!p || !p->desktop || !size)
		return false;
	uint64_t start = addr & ~UINT64_C(4095);
	uint64_t end = (addr + size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
	if (end <= start)
		return false;
#ifdef __linux__
	c64_thread *t = c64_current_thread;
	bool had_shared = t && t->process == p && c64_vm_gate_held;
	if (had_shared)
		c64_gate_leave_shared(t);
#endif
	c64_gate_exclusive(p);
	bool any = false;
	if (p->sparse_count) {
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
	}
	if (!any && grow_stack_down(p, start, access, nullptr))
		any = true;
	c64_gate_release(p);
#ifdef __linux__
	if (had_shared)
		c64_gate_enter_shared(p, t);
#endif
	return any;
}

uint64_t c64_desktop_gmalloc_alloc(void *ctx, uint64_t hint, uint64_t limit, size_t size) {
	c64_process *p = ctx;
	if (!p || !p->desktop)
		return c64_linux_gmalloc_alloc_unlocked(ctx, hint, limit, size);
	c64_gate_exclusive(p);
	uint64_t addr = c64_linux_gmalloc_alloc_unlocked(ctx, hint, limit, size);
	c64_gate_release(p);
	return addr;
}

void c64_desktop_gmalloc_free(void *ctx, uint64_t addr, size_t size) {
	c64_process *p = ctx;
	if (!p || !p->desktop) {
		c64_linux_gmalloc_free_unlocked(ctx, addr, size);
		return;
	}
	c64_gate_exclusive(p);
	c64_linux_gmalloc_free_unlocked(ctx, addr, size);
	c64_gate_release(p);
}
