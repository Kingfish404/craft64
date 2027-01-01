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

static const uint64_t C64_SPARSE_ANON_MAX = UINT64_C(256) << 20;

static uint64_t sparse_seq_begin(c64_process *p) {
	uint64_t ep = __atomic_load_n(&p->sparse_epoch, __ATOMIC_RELAXED);
	__atomic_store_n(&p->sparse_epoch, ep + 1u, __ATOMIC_RELEASE);
	return ep;
}

static void sparse_seq_end(c64_process *p, uint64_t ep) {
	__atomic_store_n(&p->sparse_epoch, ep + 2u, __ATOMIC_RELEASE);
}

static uint8_t *sparse_alloc_anon(const c64_process *p, uint64_t start, uint64_t end,
								uint8_t perm) {
#ifdef __linux__
	if (!p || !p->desktop || !p->vm || p->vm->remote || !(perm & C64_PERM_WRITE))
		return nullptr;
	if (end <= start || start < c64_vm_aperture(p->vm) || end - start > C64_SPARSE_ANON_MAX)
		return nullptr;
	if (c64_hi_win_covers_range(p->vm, start, end))
		return nullptr;
	void *h = mmap(nullptr, (size_t)(end - start), PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return h == MAP_FAILED ? nullptr : (uint8_t *)h;
#else
	(void)p;
	(void)start;
	(void)end;
	(void)perm;
	return nullptr;
#endif
}

static void sparse_unmap_anon(uint8_t *base, uint64_t len) {
#ifdef __linux__
	if (base && len)
		(void)munmap(base, (size_t)len);
#else
	(void)base;
	(void)len;
#endif
}

bool c64_sparse_room(c64_process *p) {
	/* Inserting a sub-extent with different permissions can split one extent into three. */
	if (p->sparse_capacity - p->sparse_count >= 3)
		return true;
	size_t cap = p->sparse_capacity ? p->sparse_capacity * 2 : 16;
	if (cap < p->sparse_capacity || cap > SIZE_MAX / sizeof(*p->sparse))
		return false;
	c64_sparse_extent *v = malloc(cap * sizeof(*v));
	if (!v)
		return false;
	if (p->sparse_count)
		memcpy(v, p->sparse, p->sparse_count * sizeof(*v));
	uint64_t ep = sparse_seq_begin(p);
	c64_sparse_extent *old = p->sparse;
	__atomic_store_n(&p->sparse, v, __ATOMIC_RELEASE);
	p->sparse_capacity = cap;
	sparse_seq_end(p, ep);
	free(old);
	return true;
}

static void sparse_replace_flags(c64_process *p, uint64_t start, uint64_t end, bool insert,
								uint8_t perm, uint8_t fork_flags, c64_sparse_file *file,
								uint64_t file_offset, uint8_t *anon_host, bool transfer_anon) {
	if (start >= end)
		return;
	uint64_t orig_start = start, orig_end = end;
	size_t i = c64_sparse_next(p, start);
	size_t j = i;
	while (j < p->sparse_count && p->sparse[j].start < end)
		++j;
	size_t orig_i = i, orig_j = j;
	c64_sparse_extent parts[3];
	size_t count = 0;
	if (insert) {
		bool has_left = i != j && p->sparse[i].start < start;
		uint64_t left_start = has_left ? p->sparse[i].start : 0;
		uint8_t left_perm = has_left ? p->sparse[i].perm : 0;
		uint8_t left_ff = has_left ? p->sparse[i].fork_flags : 0;
		c64_sparse_file *left_file = has_left ? p->sparse[i].file : nullptr;
		uint64_t left_off = has_left ? p->sparse[i].file_offset : 0;
		uint8_t *left_anon = has_left ? p->sparse[i].anon_host : nullptr;
		bool has_right = i != j && p->sparse[j - 1].end > end;
		uint64_t right_end = has_right ? p->sparse[j - 1].end : 0;
		uint8_t right_perm = has_right ? p->sparse[j - 1].perm : 0;
		uint8_t right_ff = has_right ? p->sparse[j - 1].fork_flags : 0;
		c64_sparse_file *right_file = has_right ? p->sparse[j - 1].file : nullptr;
		uint64_t right_off =
			has_right && right_file ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
		uint8_t *right_anon =
			has_right && p->sparse[j - 1].anon_host
				? p->sparse[j - 1].anon_host + (end - p->sparse[j - 1].start)
				: nullptr;
		if (!file) {
			if (has_left && !left_file && left_perm == perm && left_ff == fork_flags &&
				((!left_anon && !anon_host) ||
				(left_anon && anon_host && left_anon + (start - left_start) == anon_host))) {
				anon_host = left_anon;
				start = left_start;
				has_left = false;
			}
			if (has_right && !right_file && right_perm == perm && right_ff == fork_flags &&
				((!anon_host && !right_anon) ||
				(anon_host && right_anon && anon_host + (end - start) == right_anon))) {
				end = right_end;
				has_right = false;
			}
			if (!has_left && i && !p->sparse[i - 1].file && p->sparse[i - 1].end == start &&
				p->sparse[i - 1].perm == perm && p->sparse[i - 1].fork_flags == fork_flags &&
				((!p->sparse[i - 1].anon_host && !anon_host) ||
				(p->sparse[i - 1].anon_host && anon_host &&
				p->sparse[i - 1].anon_host + (start - p->sparse[i - 1].start) == anon_host))) {
				anon_host = p->sparse[--i].anon_host;
				start = p->sparse[i].start;
			}
			if (!has_right && j < p->sparse_count && !p->sparse[j].file && p->sparse[j].start == end &&
				p->sparse[j].perm == perm && p->sparse[j].fork_flags == fork_flags &&
				((!anon_host && !p->sparse[j].anon_host) ||
				(anon_host && p->sparse[j].anon_host &&
				anon_host + (end - start) == p->sparse[j].anon_host)))
				end = p->sparse[j++].end;
		}
		if (has_left)
			parts[count++] = (c64_sparse_extent){left_start, start, left_perm, left_ff,
												sparse_file_ref(left_file), left_off, left_anon};
		parts[count++] = (c64_sparse_extent){start, end, perm, fork_flags, sparse_file_ref(file),
											file_offset, anon_host};
		if (has_right)
			parts[count++] = (c64_sparse_extent){end, right_end, right_perm, right_ff,
												sparse_file_ref(right_file), right_off, right_anon};
	} else if (i != j) {
		if (p->sparse[i].start < start)
			parts[count++] = (c64_sparse_extent){p->sparse[i].start, start, p->sparse[i].perm,
												p->sparse[i].fork_flags,
												sparse_file_ref(p->sparse[i].file),
												p->sparse[i].file_offset, p->sparse[i].anon_host};
		if (p->sparse[j - 1].end > end) {
			c64_sparse_file *rf = p->sparse[j - 1].file;
			uint64_t roff = rf ? p->sparse[j - 1].file_offset + (end - p->sparse[j - 1].start) : 0;
			uint8_t *ra = p->sparse[j - 1].anon_host
								? p->sparse[j - 1].anon_host + (end - p->sparse[j - 1].start)
								: nullptr;
			parts[count++] = (c64_sparse_extent){end, p->sparse[j - 1].end, p->sparse[j - 1].perm,
												p->sparse[j - 1].fork_flags, sparse_file_ref(rf),
												roff, ra};
		}
	} else
		return;
	uint64_t ep = sparse_seq_begin(p);
	for (size_t k = orig_i; k < orig_j; ++k) {
		if (!transfer_anon && p->sparse[k].anon_host) {
			uint64_t ov_s = p->sparse[k].start > orig_start ? p->sparse[k].start : orig_start;
			uint64_t ov_e = p->sparse[k].end < orig_end ? p->sparse[k].end : orig_end;
			if (ov_e > ov_s)
				sparse_unmap_anon(p->sparse[k].anon_host + (ov_s - p->sparse[k].start),
								ov_e - ov_s);
		}
		sparse_file_unref(p->sparse[k].file);
	}
	memmove(p->sparse + i + count, p->sparse + j, (p->sparse_count - j) * sizeof(*parts));
	memcpy(p->sparse + i, parts, count * sizeof(*parts));
	__atomic_store_n(&p->sparse_count, p->sparse_count - (j - i) + count, __ATOMIC_RELEASE);
	sparse_seq_end(p, ep);
}

void c64_sparse_edit(c64_process *p, uint64_t start, uint64_t end, bool insert) {
	sparse_replace_flags(p, start, end, insert, 0, 0, nullptr, 0, nullptr, false);
}

void c64_sparse_set(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
	uint8_t *ah = sparse_alloc_anon(p, start, end, perm);
	sparse_replace_flags(p, start, end, true, perm, 0, nullptr, 0, ah, false);
}

void c64_sparse_protect(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
	for (uint64_t cur = start; cur < end;) {
		size_t i = c64_sparse_next(p, cur);
		if (i >= p->sparse_count || p->sparse[i].start >= end)
			break;
		if (p->sparse[i].start > cur)
			cur = p->sparse[i].start;
		c64_sparse_extent ext = p->sparse[i];
		uint64_t part_end = ext.end < end ? ext.end : end;
		if (!ext.file && c64_sparse_room(p)) {
			uint8_t *ah = ext.anon_host ? ext.anon_host + (cur - ext.start)
										: sparse_alloc_anon(p, cur, part_end, perm);
			sparse_replace_flags(p, cur, part_end, true, perm, ext.fork_flags, nullptr, 0, ah,
								ext.anon_host != nullptr);
		}
		cur = part_end;
	}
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
			uint8_t *ah = ext.anon_host ? ext.anon_host + (cur - ext.start) : nullptr;
			c64_sparse_file *sf = sparse_file_ref(ext.file);
			sparse_replace_flags(p, cur, part_end, true, ext.perm, nf, sf, foff, ah,
								ext.anon_host != nullptr);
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
	sparse_replace_flags(p, start, end, true, perm, 0, f, file_offset, nullptr, false);
	sparse_file_unref(f);
	return true;
}

void c64_sparse_madvise_dontneed(c64_process *p, uint64_t start, uint64_t end) {
#ifdef __linux__
	for (uint64_t cur = start; cur < end;) {
		size_t i = c64_sparse_next(p, cur);
		if (i >= p->sparse_count || p->sparse[i].start >= end)
			break;
		if (p->sparse[i].start > cur)
			cur = p->sparse[i].start;
		c64_sparse_extent ext = p->sparse[i];
		uint64_t part_end = ext.end < end ? ext.end : end;
		if (ext.anon_host)
			(void)madvise(ext.anon_host + (cur - ext.start), (size_t)(part_end - cur),
						MADV_DONTNEED);
		cur = part_end;
	}
#else
	(void)p;
	(void)start;
	(void)end;
#endif
}

void c64_vm_apply_fork_advice(c64_process *p) {
	if (!p || !p->vm || !p->vm->has_fork_advice)
		return;
	/* Remove MADV_DONTFORK sparse extents and wipe MADV_WIPEONFORK backed extents. */
	for (size_t i = 0; i < p->sparse_count;) {
		if (p->sparse[i].fork_flags & C64_FORK_DONTFORK) {
			uint64_t s = p->sparse[i].start, e = p->sparse[i].end;
			c64_sparse_edit(p, s, e, false);
		} else {
#ifdef __linux__
			if ((p->sparse[i].fork_flags & C64_FORK_WIPEONFORK) && p->sparse[i].anon_host)
				(void)madvise(p->sparse[i].anon_host, (size_t)(p->sparse[i].end - p->sparse[i].start),
							MADV_DONTNEED);
#endif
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
	uint64_t ep = sparse_seq_begin(p);
	c64_sparse_extent *old = p->sparse;
	size_t old_count = p->sparse_count;
	__atomic_store_n(&p->sparse, nullptr, __ATOMIC_RELEASE);
	__atomic_store_n(&p->sparse_count, 0u, __ATOMIC_RELEASE);
	p->sparse_capacity = 0;
	sparse_seq_end(p, ep);
	for (size_t i = 0; i < old_count; ++i) {
		if (old[i].anon_host)
			sparse_unmap_anon(old[i].anon_host, old[i].end - old[i].start);
		sparse_file_unref(old[i].file);
	}
	free(old);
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

static bool materialize_extent_slice_perm(c64_process *p, const c64_sparse_extent *ext,
										uint64_t chunk_start, uint64_t chunk_end, uint8_t perm) {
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
		if (c64_vm_map_shared(p->vm, (c64_guest_range){{chunk_start}, {len}}, perm,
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
	bool transferred = false;
	if (ext->anon_host && !p->vm->remote && chunk_start >= c64_vm_aperture(p->vm)) {
		uint8_t *chunk_host = ext->anon_host + (chunk_start - ext->start);
		if (!c64_backing_fits(p->vm, len, 0) ||
			c64_vm_map_anon_host(p->vm, (c64_guest_range){{chunk_start}, {len}}, perm,
								chunk_host) != C64_OK)
			return false;
		transferred = true;
	} else if (!c64_backing_fits(p->vm, len, 0) ||
				c64_exec_map(p->vm, (c64_guest_range){{chunk_start}, {len}}, perm) != C64_OK) {
		return false;
	}
	const c64_vma *vma = c64_vma_at(p, chunk_start);
	uint64_t mid = vma && vma->mapping_id ? vma->mapping_id : p->vm->mapping_epoch;
	size_t pos = c64_page_position(p->vm, chunk_start / C64_PAGE_SIZE);
	for (size_t k = 0; k < len / C64_PAGE_SIZE; ++k) {
		c64_page *pg = p->vm->pages[pos + k];
		pg->anon_id = mid;
		pg->dont_fork = (ext->fork_flags & C64_FORK_DONTFORK) != 0;
		pg->wipe_on_fork = (ext->fork_flags & C64_FORK_WIPEONFORK) != 0;
	}
	sparse_replace_flags(p, chunk_start, chunk_end, false, 0, 0, nullptr, 0, nullptr, transferred);
	return true;
}

static bool materialize_extent_slice(c64_process *p, const c64_sparse_extent *ext,
									uint64_t chunk_start, uint64_t chunk_end) {
	return materialize_extent_slice_perm(p, ext, chunk_start, chunk_end, ext->perm);
}

bool c64_sparse_materialize_slice(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
	size_t i = c64_sparse_next(p, start);
	if (i >= p->sparse_count || p->sparse[i].start > start || p->sparse[i].end < end)
		return false;
	c64_sparse_extent ext = p->sparse[i];
	return materialize_extent_slice_perm(p, &ext, start, end, perm);
}

bool c64_sparse_move(c64_process *p, uint64_t old_addr, uint64_t old_size, uint64_t dst,
					uint64_t new_size, uint8_t perm, uint8_t fork_flags, bool dontunmap) {
	size_t i = c64_sparse_next(p, old_addr);
	if (i >= p->sparse_count || p->sparse[i].file || p->sparse[i].start > old_addr ||
		old_size > p->sparse[i].end - old_addr)
		return false;
	c64_sparse_extent ext = p->sparse[i];
	if (!ext.anon_host) {
		if (!dontunmap)
			c64_sparse_edit(p, old_addr, old_addr + old_size, false);
		c64_sparse_set(p, dst, dst + new_size, perm);
		if (fork_flags)
			(void)c64_sparse_set_fork_flags(p, dst, dst + new_size, fork_flags, 0);
		return true;
	}
#ifdef __linux__
	uint64_t copy_len = old_size < new_size ? old_size : new_size;
	uint8_t *src_host = ext.anon_host + (old_addr - ext.start);
	uint64_t ap = c64_vm_aperture(p->vm);
	if (dst >= ap) {
		if (!c64_sparse_room(p))
			return false;
		if (!dontunmap) {
			if (old_size > copy_len)
				sparse_unmap_anon(src_host + copy_len, old_size - copy_len);
			sparse_replace_flags(p, old_addr, old_addr + old_size, false, 0, 0, nullptr, 0,
								nullptr, true);
		} else {
			uint8_t *fresh = sparse_alloc_anon(p, old_addr, old_addr + old_size, perm);
			sparse_replace_flags(p, old_addr, old_addr + old_size, true, perm, fork_flags, nullptr,
								0, fresh, true);
		}
		if (!c64_sparse_room(p)) {
			sparse_unmap_anon(src_host, copy_len);
			return false;
		}
		sparse_replace_flags(p, dst, dst + copy_len, true, perm, fork_flags, nullptr, 0, src_host,
							false);
		if (new_size > copy_len) {
			if (!c64_sparse_room(p))
				return false;
			c64_sparse_set(p, dst + copy_len, dst + new_size, perm);
			if (fork_flags)
				(void)c64_sparse_set_fork_flags(p, dst + copy_len, dst + new_size, fork_flags, 0);
		}
		return true;
	}
	c64_sparse_set(p, dst, dst + new_size, perm);
	if (fork_flags)
		(void)c64_sparse_set_fork_flags(p, dst, dst + new_size, fork_flags, 0);
	unsigned char vec[4096];
	for (uint64_t off = 0; off < copy_len;) {
		uint64_t chunk_pages = (copy_len - off) / C64_PAGE_SIZE;
		if (chunk_pages > sizeof(vec))
			chunk_pages = sizeof(vec);
		if (mincore(src_host + off, (size_t)(chunk_pages * C64_PAGE_SIZE), vec) != 0)
			memset(vec, 1, (size_t)chunk_pages);
		for (uint64_t k = 0; k < chunk_pages; ++k) {
			if (!(vec[k] & 1u))
				continue;
			uint64_t gva = dst + off + k * C64_PAGE_SIZE;
			if (!c64_sparse_materialize_slice(p, gva, gva + C64_PAGE_SIZE,
											C64_PERM_READ | C64_PERM_WRITE))
				return false;
			c64_page *pg = c64_translate_page(p->vm, gva / C64_PAGE_SIZE);
			if (pg)
				memcpy(c64_page_data(p->vm, pg), src_host + off + k * C64_PAGE_SIZE, C64_PAGE_SIZE);
			if (perm != (C64_PERM_READ | C64_PERM_WRITE))
				(void)c64_exec_protect(p->vm, (c64_guest_range){{gva}, {C64_PAGE_SIZE}}, perm);
		}
		off += chunk_pages * C64_PAGE_SIZE;
	}
	if (!dontunmap)
		c64_sparse_edit(p, old_addr, old_addr + old_size, false);
	else
		(void)madvise(src_host, (size_t)old_size, MADV_DONTNEED);
	return true;
#else
	return false;
#endif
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
