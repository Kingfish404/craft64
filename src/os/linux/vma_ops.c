#define _GNU_SOURCE
#include "os/linux/vma.h"
#include "os/linux/desktop_memory.h"
#include "runtime/executor/executor.h"
#include "core/vm/vm.h"
#include "core/host/linux/fault.h"
#include <errno.h>
#include <string.h>
#ifdef __linux__
#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static bool check_rlimit_as(const c64_process *p, uint64_t removed_bytes, uint64_t added_bytes) {
	if (!__atomic_load_n(&p->rlimit_as_set, __ATOMIC_ACQUIRE))
		return true;
	uint64_t limit = __atomic_load_n(&p->rlimit_as_cur, __ATOMIC_ACQUIRE);
	if (limit == UINT64_MAX)
		return true;
	uint64_t base = p->vma_total_bytes > removed_bytes ? p->vma_total_bytes - removed_bytes : 0;
	return added_bytes <= limit && base <= limit - added_bytes;
}

static uint64_t place_dest(c64_process *p, uint64_t size) {
	uint64_t dst = 0;
	if (!c64_free_range(p, p->mmap_cursor, size, &dst))
		return 0;
	if (p->desktop) {
		const uint64_t ap = c64_vm_aperture(p->vm);
		if (size < ap && dst > ap - size) {
			uint64_t low;
			if (c64_free_range(p, p->mmap_floor, size, &low) && low <= ap - size)
				dst = low;
			else if (dst < ap && !c64_free_range(p, ap, size, &dst))
				return 0;
		}
	}
	return dst;
}

int64_t c64_vma_madvise_remove(c64_process *p, uint64_t start, uint64_t end) {
#ifdef __linux__
	if (!c64_vma_range_covered(p, start, end))
		return -C64_ENOMEM;
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		const c64_vma *v = &p->vmas[i];
		if (!v->backing || !v->backing->shared || v->backing->fd < 0)
			return -C64_EINVAL;
		if (!v->backing->writable)
			return -C64_EACCES;
	}
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		const c64_vma *v = &p->vmas[i];
		uint64_t lo = v->start > start ? v->start : start;
		uint64_t hi = v->end < end ? v->end : end;
		uint64_t off = v->file_offset + (lo - v->start);
		uint64_t len = hi - lo;
		if (fallocate(v->backing->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off,
						(off_t)len) < 0) {
			int err = errno;
			if (err == EOPNOTSUPP || err == ENOSYS)
				return -C64_EOPNOTSUPP;
			return -c64_guest_errno(err);
		}
		bool exec_changed = false, static_changed = false;
		uint64_t exec_first = UINT64_MAX, exec_last = 0;
		c64_vm_rdlock(p->vm);
		for (uint64_t va = lo; va < hi; va += C64_PAGE_SIZE) {
			c64_page *pg = c64_translate_page(p->vm, va / C64_PAGE_SIZE);
			if (pg && (pg->permissions & C64_PERM_EXEC) &&
				__atomic_exchange_n(&pg->translated, false, __ATOMIC_SEQ_CST)) {
				exec_changed = true;
				if (pg->static_code)
					static_changed = true;
				if (pg->number < exec_first)
					exec_first = pg->number;
				if (pg->number > exec_last)
					exec_last = pg->number;
			}
		}
		c64_vm_rdunlock(p->vm);
		if (exec_changed)
			c64_vm_bump_code_epoch_kind(p->vm, exec_first, exec_last, static_changed);
	}
	c64_vm_mutated(p->vm);
	return 0;
#else
	(void)p; (void)start; (void)end;
	return -C64_EINVAL;
#endif
}

int64_t c64_vma_madvise_reload_private_file(c64_process *p, uint64_t start, uint64_t end) {
#ifdef __linux__
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		const c64_vma *v = &p->vmas[i];
		if (!v->backing || v->backing->shared || !v->backing->is_file || v->backing->fd < 0)
			continue;
		uint64_t lo = v->start > start ? v->start : start;
		uint64_t hi = v->end < end ? v->end : end;
		uint8_t page_buf[C64_PAGE_SIZE];
		for (uint64_t va = lo; va < hi; va += C64_PAGE_SIZE) {
			c64_page *pg = c64_translate_page(p->vm, va / C64_PAGE_SIZE);
			if (!pg)
				continue;
			if (pg->private_file) {
				uint64_t run_end = va + C64_PAGE_SIZE;
				while (run_end < hi) {
					c64_page *nx = c64_translate_page(p->vm, run_end / C64_PAGE_SIZE);
					if (!nx || !nx->private_file)
						break;
					run_end += C64_PAGE_SIZE;
				}
				c64_status zst = c64_vm_zero_anonymous(
					p->vm, (c64_guest_range){{va}, {run_end - va}});
				if (zst != C64_OK)
					return zst == C64_ERR_NOT_FOUND ? -C64_ENOMEM : -C64_EINVAL;
				va = run_end - C64_PAGE_SIZE;
				continue;
			}
			uint64_t off = v->file_offset + (va - v->start);
			memset(page_buf, 0, sizeof(page_buf));
			size_t got = 0;
			while (got < sizeof(page_buf)) {
				ssize_t n = pread(v->backing->fd, page_buf + got, sizeof(page_buf) - got,
									(off_t)(off + got));
				if (n < 0) {
					if (errno == EINTR)
						continue;
					return -c64_guest_errno(errno);
				}
				if (n == 0)
					break;
				got += (size_t)n;
			}
			unsigned saved_perm = pg->permissions;
			c64_guest_range r = {{va}, {C64_PAGE_SIZE}};
			if (!(saved_perm & C64_PERM_WRITE)) {
				if (c64_exec_protect(p->vm, r, saved_perm | C64_PERM_WRITE) != C64_OK)
					return -C64_ENOMEM;
			}
			c64_status wst = c64_exec_write(p->vm, va, page_buf, sizeof(page_buf), nullptr);
			if (!(saved_perm & C64_PERM_WRITE))
				(void)c64_exec_protect(p->vm, r, saved_perm);
			if (wst != C64_OK)
				return -C64_ENOMEM;
		}
	}
	return 0;
#else
	(void)p; (void)start; (void)end;
	return 0;
#endif
}

int64_t c64_vma_mremap_special(c64_process *p, const uint64_t a[6], uint64_t old_size,
								uint64_t new_size, bool *handled) {
	*handled = false;
#ifdef __linux__
	uint64_t addr = a[0];
	bool maymove = (a[3] & 1u) != 0;
	bool fixed = (a[3] & 2u) != 0;
	bool dontunmap = (a[3] & 4u) != 0;
	const c64_vma *src_vma = c64_vma_at(p, addr);
	if (!src_vma)
		return 0;
	bool is_zero_old = old_size == 0;
	bool is_backed = src_vma->backing != nullptr;
	if (!is_zero_old && !is_backed)
		return 0;
	*handled = true;
	if (is_zero_old) {
		if (!maymove || dontunmap || !src_vma->backing || !src_vma->backing->shared ||
			src_vma->backing->fd < 0)
			return -C64_EINVAL;
	} else {
		if (dontunmap)
			return -C64_EINVAL;
		if (addr + old_size > src_vma->end)
			return -C64_EFAULT;
	}
	c64_vma_backing *backing = c64_vma_backing_retain(src_vma->backing);
	uint64_t file_off = src_vma->file_offset + (addr - src_vma->start);
	uint8_t perm = src_vma->perm;
	uint8_t max_perm = src_vma->max_perm;
	uint8_t ff = src_vma->fork_flags;
	uint64_t mid = is_zero_old ? c64_vma_alloc_id(p) : src_vma->mapping_id;
	bool sealed = src_vma->sealed;
	if (!is_zero_old && sealed) {
		c64_vma_backing_release(backing);
		return -C64_EPERM;
	}
	if (!fixed && !is_zero_old && new_size <= old_size) {
		if (new_size < old_size) {
			uint64_t tail = addr + new_size, tail_len = old_size - new_size;
			if (c64_exec_unmap(p->vm, (c64_guest_range){{tail}, {tail_len}}) != C64_OK) {
				c64_vma_backing_release(backing);
				return -C64_ENOMEM;
			}
			c64_vm_unregister_libc_range(p->vm, tail, tail_len);
			c64_sparse_edit(p, tail, tail + tail_len, false);
			(void)c64_vma_remove(p, tail, tail + tail_len);
		}
		c64_vma_backing_release(backing);
		return (int64_t)addr;
	}
	uint64_t dst = a[4];
	if (fixed) {
		if (dst > p->vm->limit - new_size ||
			(!is_zero_old && dst < addr + old_size && addr < dst + new_size)) {
			c64_vma_backing_release(backing);
			return -C64_EINVAL;
		}
		if (c64_vma_range_sealed(p, dst, dst + new_size)) {
			c64_vma_backing_release(backing);
			return -C64_EPERM;
		}
	} else {
		if (!maymove) {
			c64_vma_backing_release(backing);
			return -C64_ENOMEM;
		}
		dst = place_dest(p, new_size);
		if (!dst) {
			c64_vma_backing_release(backing);
			return -C64_ENOMEM;
		}
	}
	uint64_t removed_va = (is_zero_old ? 0 : old_size) +
						(fixed ? c64_vma_overlap_bytes(p, dst, dst + new_size) : 0);
	if (!check_rlimit_as(p, removed_va, new_size)) {
		c64_vma_backing_release(backing);
		return -C64_ENOMEM;
	}
	if (backing->shared) {
		bool sparse = p->desktop &&
					(new_size >= (UINT64_C(1) << 26) || new_size / C64_PAGE_SIZE > C64_VM_LIMIT_PAGES);
		if (sparse) {
			if (!c64_sparse_room(p) ||
				(fixed && c64_exec_unmap(p->vm, (c64_guest_range){{dst}, {new_size}}) != C64_OK) ||
				!c64_sparse_set_shared_file(p, dst, dst + new_size, perm, backing->fd, file_off)) {
				c64_vma_backing_release(backing);
				return -C64_ENOMEM;
			}
			if (ff)
				(void)c64_sparse_set_fork_flags(p, dst, dst + new_size, ff, 0);
		} else {
			c64_status st = c64_vm_map_shared(p->vm, (c64_guest_range){{dst}, {new_size}}, perm,
											backing->fd, file_off, fixed);
			if (st != C64_OK) {
				c64_vma_backing_release(backing);
				return st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
			}
			if (fixed)
				c64_sparse_edit(p, dst, dst + new_size, false);
			if (ff) {
				size_t pos = c64_page_position(p->vm, dst / C64_PAGE_SIZE);
				for (size_t i = 0; i < new_size / C64_PAGE_SIZE; ++i)
					p->vm->pages[pos + i]->dont_fork = (ff & C64_FORK_DONTFORK) != 0;
			}
		}
	} else {
		/* Private file-backed mremap: copy existing pages into staged VM and fill growth from file. */
		c64_vm *stage = nullptr;
		c64_status st = c64_vm_create(48, &stage);
		if (st == C64_OK)
			st = c64_exec_map(stage, (c64_guest_range){{dst}, {new_size}}, perm);
		for (size_t i = 0; st == C64_OK && i < new_size / C64_PAGE_SIZE; ++i) {
			uint64_t pg_off = (uint64_t)i * C64_PAGE_SIZE;
			stage->pages[i]->dont_fork = (ff & C64_FORK_DONTFORK) != 0;
			stage->pages[i]->zero_clean = false;
			if (pg_off < old_size) {
				c64_page *old_pg = c64_translate_page(p->vm, (addr + pg_off) / C64_PAGE_SIZE);
				if (old_pg && !p->vm->remote) {
					const void *src = c64_page_data(p->vm, old_pg);
					if (old_pg->may_bus || old_pg->private_file) {
						if (!c64_host_bus_copy(stage->pages[i]->data, src, C64_PAGE_SIZE, src,
												C64_PAGE_SIZE, p->vm->threaded, false))
							memset(stage->pages[i]->data, 0, C64_PAGE_SIZE);
					} else {
						memcpy(stage->pages[i]->data, src, C64_PAGE_SIZE);
					}
				} else {
					st = c64_exec_read(p->vm, addr + pg_off, stage->pages[i]->data, C64_PAGE_SIZE,
										nullptr);
				}
			} else if (backing->fd >= 0) {
				ssize_t n = pread(backing->fd, stage->pages[i]->data, C64_PAGE_SIZE,
									(off_t)(file_off + pg_off));
				(void)n;
			}
		}
		if (st == C64_OK)
			st = c64_exec_install(p->vm, stage, fixed);
		c64_vm_destroy(stage);
		if (st != C64_OK) {
			c64_vma_backing_release(backing);
			return -C64_ENOMEM;
		}
		if (fixed)
			c64_sparse_edit(p, dst, dst + new_size, false);
	}
	if (fixed)
		c64_vm_unregister_libc_range(p->vm, dst, new_size);
	if (!is_zero_old) {
		(void)c64_exec_unmap(p->vm, (c64_guest_range){{addr}, {old_size}});
		c64_vm_unregister_libc_range(p->vm, addr, old_size);
		c64_sparse_edit(p, addr, addr + old_size, false);
		(void)c64_vma_remove(p, addr, addr + old_size);
	}
	(void)c64_vma_insert(p, dst, dst + new_size, perm, max_perm, ff, mid, backing, file_off,
						nullptr, false);
	if ((perm & C64_PERM_EXEC) && backing && backing->is_file && backing->fd >= 0)
		c64_vm_register_libc_elf(p->vm, backing->fd, dst, file_off, new_size);
	c64_vma_backing_release(backing);
	if (!fixed && (!p->desktop || dst + new_size <= c64_vm_aperture(p->vm)))
		p->mmap_cursor = dst + new_size;
	return (int64_t)dst;
#else
	(void)p; (void)a; (void)old_size; (void)new_size;
	return 0;
#endif
}
