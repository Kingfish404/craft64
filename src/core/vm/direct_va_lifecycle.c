#define _GNU_SOURCE
#include "core/vm/direct_va_internal.h"
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

enum { HEAD = C64_APERTURE_HEAD };

static bool copy_fd_range(int src_fd, int dst_fd, uint64_t off, size_t len) {
	size_t done = 0;
	bool use_cfr = true;
	while (done < len) {
		if (use_cfr) {
			off_t in_off = (off_t)(off + done);
			off_t out_off = (off_t)(off + done);
			ssize_t n = copy_file_range(src_fd, &in_off, dst_fd, &out_off, len - done, 0);
			if (n > 0) {
				done += (size_t)n;
				continue;
			}
			if (n < 0 && errno == EINTR)
				continue;
			use_cfr = false;
		}
		uint8_t buf[16384];
		size_t chunk = len - done;
		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		ssize_t nr = pread(src_fd, buf, chunk, (off_t)(off + done));
		if (nr < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (!nr)
			return false;
		size_t wdone = 0;
		while (wdone < (size_t)nr) {
			ssize_t nw = pwrite(dst_fd, buf + wdone, (size_t)nr - wdone, (off_t)(off + done + wdone));
			if (nw < 0) {
				if (errno == EINTR)
					continue;
				return false;
			}
			if (!nw)
				return false;
			wdone += (size_t)nw;
		}
		done += (size_t)nr;
	}
	return true;
}

static void restore_parent_alias(c64_direct_va *d, uint64_t ap) {
	d->alias = nullptr;
	if (d->fd < 0)
		return;
	void *p = mmap(nullptr, (size_t)ap, PROT_READ | PROT_WRITE,
					MAP_SHARED | MAP_NORESERVE, d->fd, 0);
	if (p != MAP_FAILED) {
#ifdef MADV_DONTDUMP
		(void)madvise(p, (size_t)ap, MADV_DONTDUMP);
#endif
#ifdef MADV_DONTFORK
		(void)madvise(p, (size_t)ap, MADV_DONTFORK);
#endif
		d->alias = p;
	}
}

bool c64_direct_materialize_memfd(c64_vm *vm) {
	c64_direct_va *d = &vm->direct;
	c64_hi_win_close(vm, true);
	if (!d->mapping)
		return true;
	if (!c64_direct_ensure_memfd(vm))
		return false;
	const uint64_t ap = c64_vm_aperture(vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	bool woke = false;
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (!p->anon_mmap || !p->direct_borrowed || !p->shared_host) {
			++i;
			continue;
		}
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number < ap_pages &&
				vm->pages[j]->anon_mmap && vm->pages[j]->direct_borrowed &&
				vm->pages[j]->number == p->number + (j - i) &&
				vm->pages[j]->permissions == p->permissions)
			++j;
		size_t pages = j - i;
		uint64_t addr = p->number * C64_PAGE_SIZE;
		size_t run_bytes = pages * C64_PAGE_SIZE;
		/* Borrowed pages use the aperture itself for futex waits. Future
			wakes use the memfd alias. Drain once under the execution gate. */
		if (!woke && vm->before_direct_unmap) {
			vm->before_direct_unmap(vm->before_direct_unmap_ctx, d->bias, d->bias + ap);
			woke = true;
		}
		unsigned char vec_stack[256];
		unsigned char *vec = pages <= sizeof(vec_stack) ? vec_stack : malloc(pages);
		bool have_mc = vec && mincore((void *)(d->bias + addr), run_bytes, vec) == 0;
		for (size_t k = 0; k < pages; ++k) {
			if (!have_mc || (vec[k] & 1u)) {
				uint64_t off = addr + k * C64_PAGE_SIZE;
				memcpy(d->alias + off, (const void *)(d->bias + off), C64_PAGE_SIZE);
			}
		}
		if (vec && vec != vec_stack)
			free(vec);
		if (mmap((void *)(d->bias + addr), run_bytes, c64_direct_host_protection(p->permissions),
				MAP_SHARED | MAP_FIXED, d->fd, (off_t)addr) == MAP_FAILED)
			return false;
		for (size_t k = 0; k < pages; ++k) {
			c64_page *q = vm->pages[i + k];
			q->shared_host = nullptr;
			q->anon_mmap = false;
			__atomic_store_n(&q->direct_borrowed, false, __ATOMIC_RELEASE);
			q->direct_only = true;
		}
		vm->direct_has_memfd = true;
		i = j;
	}
	return true;
}

bool c64_direct_vfork_child(c64_vm *vm) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping || d->fd < 0 || !d->alias) {
		d->alias = nullptr;
		return false;
	}
	const uint64_t ap = c64_vm_aperture(vm);
	/* d->alias was MADV_DONTFORK in the parent, so the kernel unmapped that
		range across fork() and post-fork handlers (e.g. TSan BackgroundThread)
		may place new VMAs inside it. Map at a fresh address without MAP_FIXED. */
	d->alias = nullptr;
	void *p = mmap(nullptr, (size_t)ap, PROT_READ | PROT_WRITE,
					MAP_SHARED | MAP_NORESERVE, d->fd, 0);
	if (p == MAP_FAILED)
		return false;
#ifdef MADV_DONTDUMP
	(void)madvise(p, (size_t)ap, MADV_DONTDUMP);
#endif
#ifdef MADV_DONTFORK
	(void)madvise(p, (size_t)ap, MADV_DONTFORK);
#endif
	d->alias = p;
	return true;
}

bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping)
		return false;
	if (!vm->direct_has_memfd) {
		if (d->fd >= 0) {
			close(d->fd);
			d->fd = -1;
		}
		d->alias = nullptr;
		++vm->mapping_epoch;
		++vm->hi_tlb_epoch;
		return true;
	}
	if (d->fd < 0 || !d->alias) {
		d->alias = nullptr;
		return false;
	}
	const uint64_t ap = c64_vm_aperture(vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	/* d->alias was MADV_DONTFORK in the parent; clear the stale pointer before
		any failure path and allocate the child alias without MAP_FIXED so we
		never clobber VMAs created by post-fork runtime handlers. */
	d->alias = nullptr;
	int new_fd = memfd_create("craft64-data", MFD_CLOEXEC);
	if (new_fd < 0) {
		restore_parent_alias(d, ap);
		return false;
	}
	if (ftruncate(new_fd, (off_t)ap) != 0) {
		close(new_fd);
		restore_parent_alias(d, ap);
		return false;
	}
	void *new_alias = mmap(nullptr, (size_t)ap, PROT_READ | PROT_WRITE,
							MAP_SHARED | MAP_NORESERVE, new_fd, 0);
	if (new_alias == MAP_FAILED) {
		close(new_fd);
		restore_parent_alias(d, ap);
		return false;
	}
#ifdef MADV_DONTDUMP
	(void)madvise(new_alias, (size_t)ap, MADV_DONTDUMP);
#endif
#ifdef MADV_DONTFORK
	(void)madvise(new_alias, (size_t)ap, MADV_DONTFORK);
#endif
	/* Copy only anonymous memfd-backed pages into the child's private memfd.
		The parent is blocked on the fork sync pipe, so readable runs in d->bias
		can be copied directly into new_alias without copy_file_range syscalls. */
	uint64_t data_pos = 0, data_end = 0;
	bool seek_done = false, seek_fallback = false;
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (p->shared_host) {
			++i;
			continue;
		}
		int prot = c64_direct_host_protection(p->permissions);
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number < ap_pages &&
				!vm->pages[j]->shared_host && vm->pages[j]->number == p->number + (j - i) &&
				c64_direct_host_protection(vm->pages[j]->permissions) == prot)
			++j;
		bool can_direct_read = (prot & PROT_READ) != 0;
		uint64_t addr = p->number * C64_PAGE_SIZE;
		size_t run_bytes = (j - i) * C64_PAGE_SIZE;
		uint64_t run_end = addr + run_bytes;
		uint64_t pos = addr;
		while (pos < run_end && !seek_done) {
			if (seek_fallback) {
				if (can_direct_read) {
					memcpy((uint8_t *)new_alias + pos, (const void *)(d->bias + pos),
							(size_t)(run_end - pos));
				} else if (!copy_fd_range(d->fd, new_fd, pos, (size_t)(run_end - pos))) {
					munmap(new_alias, (size_t)ap);
					close(new_fd);
					restore_parent_alias(d, ap);
					return false;
				}
				if (copy)
					copy->bytes += run_end - pos;
				break;
			}
			if (pos >= data_end) {
				off_t d_start = lseek(d->fd, (off_t)pos, SEEK_DATA);
				if (d_start < 0) {
					if (errno == ENXIO) {
						seek_done = true;
						break;
					}
					seek_fallback = true;
					continue;
				}
				off_t d_end = lseek(d->fd, d_start, SEEK_HOLE);
				data_pos = (uint64_t)d_start;
				data_end = (d_end < 0 || (uint64_t)d_end > ap) ? ap : (uint64_t)d_end;
			}
			if (data_pos >= run_end)
				break;
			uint64_t chunk_start = pos > data_pos ? pos : data_pos;
			uint64_t chunk_end = data_end < run_end ? data_end : run_end;
			if (chunk_end > chunk_start) {
				size_t clen = (size_t)(chunk_end - chunk_start);
				if (can_direct_read) {
					memcpy((uint8_t *)new_alias + chunk_start,
							(const void *)(d->bias + chunk_start), clen);
				} else if (!copy_fd_range(d->fd, new_fd, chunk_start, clen)) {
					munmap(new_alias, (size_t)ap);
					close(new_fd);
					restore_parent_alias(d, ap);
					return false;
				}
				if (copy)
					copy->bytes += chunk_end - chunk_start;
			}
			pos = chunk_end;
		}
		if (mmap((void *)(d->bias + addr), run_bytes, prot, MAP_SHARED | MAP_FIXED, new_fd,
				(off_t)addr) == MAP_FAILED) {
			munmap(new_alias, (size_t)ap);
			close(new_fd);
			restore_parent_alias(d, ap);
			return false;
		}
		if (copy)
			++copy->remaps;
		i = j;
	}
	close(d->fd);
	d->alias = new_alias;
	d->fd = new_fd;
	++vm->mapping_epoch;
	++vm->hi_tlb_epoch;
	return true;
}

/* Reuse old_vm's Direct-VA aperture, memfd, alias, generations and permissions
	in new_vm across in-process execve(), avoiding 64 GiB/32 GiB munmap+mmap
	and memfd_create churn on every exec. */
static bool page_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && !new_p->zero_clean && !old_p->shared_host && !c64_page_aliased(old_p) &&
			!new_p->shared_host && !c64_page_aliased(new_p);
}

static bool zero_memfd_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && new_p->zero_clean && !old_p->shared_host && !c64_page_aliased(old_p) &&
			!new_p->shared_host && !c64_page_aliased(new_p) && !old_p->may_bus && !new_p->may_bus &&
			old_p->permissions != 0 &&
			c64_direct_host_protection(old_p->permissions) ==
				c64_direct_host_protection(new_p->permissions);
}

static bool private_file_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && old_p->private_file && old_p->direct_borrowed && old_p->shared_host &&
			new_p->private_file && !new_p->direct_borrowed && new_p->shared_host &&
			!old_p->cow_dirty && !old_p->smc_tainted && !old_p->may_bus && !new_p->may_bus &&
			!(old_p->permissions & C64_PERM_WRITE) && !(new_p->permissions & C64_PERM_WRITE) &&
			old_p->permissions == new_p->permissions && old_p->device == new_p->device &&
			old_p->inode == new_p->inode && old_p->file_page == new_p->file_page &&
			old_p->file_stamp == new_p->file_stamp;
}

static bool anon_zero_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && old_p->anon_mmap && old_p->direct_borrowed && old_p->shared_host &&
			!new_p->private_file && !new_p->shared_host && new_p->zero_clean &&
			!c64_page_aliased(new_p) && !new_p->may_bus &&
			c64_direct_host_protection(old_p->permissions) ==
				c64_direct_host_protection(new_p->permissions) &&
			c64_direct_perm_borrow_ok(new_p->permissions);
}

static bool anon_ro_reusable(const c64_page *old_p, const c64_page *new_p) {
	if (!old_p || !new_p || !old_p->anon_mmap || !old_p->direct_borrowed || !old_p->shared_host ||
		new_p->private_file || new_p->zero_clean || c64_page_aliased(new_p) || new_p->may_bus ||
		(old_p->permissions & C64_PERM_WRITE) || (new_p->permissions & C64_PERM_WRITE) ||
		old_p->permissions != new_p->permissions || !c64_direct_perm_borrow_ok(new_p->permissions))
		return false;
	const uint8_t *src =
		new_p->shared_host ? new_p->shared_host : (new_p->direct_only ? c64_zero_page : new_p->data);
	return memcmp(old_p->shared_host, src, C64_PAGE_SIZE) == 0;
}

static bool anon_rw_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && old_p->anon_mmap && old_p->direct_borrowed && old_p->shared_host &&
			!new_p->private_file && !new_p->zero_clean && !c64_page_aliased(new_p) &&
			!new_p->may_bus && (old_p->permissions & C64_PERM_WRITE) &&
			(new_p->permissions & C64_PERM_WRITE) &&
			c64_direct_host_protection(old_p->permissions) ==
				c64_direct_host_protection(new_p->permissions) &&
			c64_direct_perm_borrow_ok(new_p->permissions);
}

static void record_preserved_exec(c64_exec_preserve *out, uint64_t first, uint64_t last) {
	if (!out || first > last)
		return;
	if (out->exec_count && out->exec_ranges[out->exec_count - 1].last + 1u == first) {
		out->exec_ranges[out->exec_count - 1].last = last;
		return;
	}
	if (out->exec_count < C64_EXEC_PRESERVE_MAX) {
		out->exec_ranges[out->exec_count++] = (c64_page_span){first, last};
		return;
	}
	out->overflow = true;
}

static void zero_memfd_run_inplace(c64_direct_va *d, uint64_t ap, uint64_t addr, size_t bytes) {
	uint64_t run_end = addr + bytes;
	uint64_t pos = addr;
	while (pos < run_end) {
		off_t ds = lseek(d->fd, (off_t)pos, SEEK_DATA);
		if (ds < 0) {
			if (errno == ENXIO)
				return;
			memset(d->alias + pos, 0, (size_t)(run_end - pos));
			return;
		}
		if ((uint64_t)ds >= run_end)
			return;
		off_t de = lseek(d->fd, ds, SEEK_HOLE);
		uint64_t chunk_end = (de < 0 || (uint64_t)de > ap) ? ap : (uint64_t)de;
		if (chunk_end > run_end)
			chunk_end = run_end;
		size_t chunk_len = (size_t)(chunk_end - (uint64_t)ds);
		if (chunk_len <= 65536u ||
			fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, ds, (off_t)chunk_len) != 0)
			memset(d->alias + (uint64_t)ds, 0, chunk_len);
		pos = chunk_end;
	}
}

/* Transfer an existing direct-VA aperture to a freshly mapped VM during
	in-place execve, avoiding full 64 GiB munmap/mmap and memfd_create churn,
	preserving clean RO private_file VMAs & PTEs, and reusing anon/memfd runs. */
bool c64_direct_transfer_exec_ex(c64_vm *old_vm, c64_vm *new_vm, c64_exec_preserve *preserved) {
	if (preserved)
		*preserved = (c64_exec_preserve){0};
	if (!old_vm || !new_vm || !old_vm->direct.mapping ||
		!old_vm->direct.generations || !old_vm->direct.permissions || new_vm->direct.mapping)
		return false;
	if (c64_direct_current_tier(&old_vm->direct) != c64_direct_desired_tier(new_vm))
		return false;
	if (!(old_vm->direct.flags & C64_BIASED) && new_vm->count &&
		new_vm->pages[0]->number < HEAD / C64_PAGE_SIZE)
		return false;
	const uint64_t ap = c64_vm_aperture(old_vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	for (size_t i = 0; i < new_vm->count && new_vm->pages[i]->number < ap_pages; ++i) {
		c64_page *p = new_vm->pages[i];
		if (!p->private_file && !c64_page_can_promote(p))
			return false;
	}
	c64_direct_va *d = &old_vm->direct;
	bool kept_memfd = false;
	size_t ni = 0;
	for (size_t i = 0; i < old_vm->count && old_vm->pages[i]->number < ap_pages;) {
		c64_page *p = old_vm->pages[i];
		while (ni < new_vm->count && new_vm->pages[ni]->number < p->number)
			++ni;
		if (ni < new_vm->count && new_vm->pages[ni]->number == p->number) {
			c64_page *np = new_vm->pages[ni];
			if (anon_zero_reusable(p, np)) {
				size_t j = i + 1;
				size_t nj = ni + 1;
				while (j < old_vm->count && nj < new_vm->count &&
						old_vm->pages[j]->number < ap_pages &&
						old_vm->pages[j]->number == p->number + (j - i) &&
						new_vm->pages[nj]->number == p->number + (j - i) &&
						anon_zero_reusable(old_vm->pages[j], new_vm->pages[nj])) {
					++j;
					++nj;
				}
				uint64_t addr = p->number * C64_PAGE_SIZE;
				size_t bytes = (j - i) * C64_PAGE_SIZE;
				if (madvise((void *)(d->bias + addr), bytes, MADV_DONTNEED) != 0 &&
					(c64_direct_host_protection(p->permissions) & PROT_WRITE))
					memset((void *)(d->bias + addr), 0, bytes);
				for (size_t k = 0; k < j - i; ++k) {
					c64_page *o = old_vm->pages[i + k];
					c64_page *n = new_vm->pages[ni + k];
					n->shared_host = (uint8_t *)(d->bias + n->number * C64_PAGE_SIZE);
					n->anon_mmap = true;
					n->direct_borrowed = true;
					n->direct_only = false;
					n->zero_clean = false;
					d->generations[n->number] = n->generation;
					d->permissions[n->number] = c64_direct_perm_bits(n->permissions, false, false);
					o->shared_host = nullptr;
					o->direct_borrowed = false;
				}
				i = j;
				ni = nj;
				continue;
			}
			if (private_file_reusable(p, np) || anon_ro_reusable(p, np) ||
				anon_rw_reusable(p, np)) {
				++i;
				continue;
			}
			if (page_reusable(p, np)) {
				kept_memfd = true;
				++i;
				continue;
			}
			if (d->fd >= 0 && d->alias && zero_memfd_reusable(p, np)) {
				size_t j = i + 1;
				size_t nj = ni + 1;
				while (j < old_vm->count && nj < new_vm->count &&
						old_vm->pages[j]->number < ap_pages &&
						old_vm->pages[j]->number == p->number + (j - i) &&
						new_vm->pages[nj]->number == p->number + (j - i) &&
						zero_memfd_reusable(old_vm->pages[j], new_vm->pages[nj])) {
					++j;
					++nj;
				}
				zero_memfd_run_inplace(d, ap, p->number * C64_PAGE_SIZE, (j - i) * C64_PAGE_SIZE);
				kept_memfd = true;
				i = j;
				ni = nj;
				continue;
			}
		}
		bool has_memfd = !p->private_file && !p->shared_host;
		size_t j = i + 1;
		while (j < old_vm->count && old_vm->pages[j]->number < ap_pages &&
				old_vm->pages[j]->number == p->number + (j - i)) {
			while (ni < new_vm->count && new_vm->pages[ni]->number < old_vm->pages[j]->number)
				++ni;
			if (ni < new_vm->count && new_vm->pages[ni]->number == old_vm->pages[j]->number) {
				c64_page *op = old_vm->pages[j], *np = new_vm->pages[ni];
				if (anon_zero_reusable(op, np) || private_file_reusable(op, np) ||
					anon_ro_reusable(op, np) || anon_rw_reusable(op, np) ||
					page_reusable(op, np) ||
					(d->fd >= 0 && d->alias && zero_memfd_reusable(op, np)))
					break;
			}
			if (!old_vm->pages[j]->private_file && !old_vm->pages[j]->shared_host)
				has_memfd = true;
			++j;
		}
		uint64_t addr = p->number * C64_PAGE_SIZE;
		size_t pages = j - i;
		size_t bytes = pages * C64_PAGE_SIZE;
		if (mmap((void *)(d->bias + addr), bytes, PROT_NONE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
			return false;
		if (has_memfd && d->fd >= 0 && d->alias &&
			fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)addr,
					(off_t)bytes) != 0)
			memset(d->alias + addr, 0, bytes);
		memset(d->generations + p->number, 0, pages * sizeof(*d->generations));
		memset(d->permissions + p->number, 0, pages);
		i = j;
	}
	new_vm->direct = *d;
	new_vm->direct_has_memfd = kept_memfd;
	*d = (c64_direct_va){.fd = -1};
	old_vm->direct_has_memfd = false;
	c64_direct_va *nd = &new_vm->direct;
	if (new_vm->mutation <= old_vm->mutation)
		new_vm->mutation = old_vm->mutation + 1u;
	/* Adopt preserved RO private_file and RO/RX anon_direct VMAs in place
		(zero PTE teardown) and release new_vm's redundant fresh mappings. */
	ni = 0;
	for (size_t i = 0; i < old_vm->count && old_vm->pages[i]->number < ap_pages;) {
		c64_page *op = old_vm->pages[i];
		while (ni < new_vm->count && new_vm->pages[ni]->number < op->number)
			++ni;
		if (ni >= new_vm->count || new_vm->pages[ni]->number != op->number) {
			++i;
			continue;
		}
		if (anon_rw_reusable(op, new_vm->pages[ni])) {
			c64_page *n = new_vm->pages[ni];
			uint8_t *dst = (uint8_t *)(nd->bias + n->number * C64_PAGE_SIZE);
			const uint8_t *src =
				n->shared_host ? n->shared_host : (n->direct_only ? c64_zero_page : n->data);
			memcpy(dst, src, C64_PAGE_SIZE);
			if (n->heap_data) {
				free(n->shared_host);
				n->heap_data = false;
			} else if (n->anon_mmap && !n->direct_borrowed && n->shared_host) {
				munmap(n->shared_host, C64_PAGE_SIZE);
			}
			n->shared_host = dst;
			n->anon_mmap = true;
			n->direct_borrowed = true;
			n->direct_only = false;
			n->zero_clean = false;
			nd->generations[n->number] = n->generation;
			nd->permissions[n->number] = c64_direct_perm_bits(n->permissions, false, false);
			op->shared_host = nullptr;
			op->direct_borrowed = false;
			++i;
			++ni;
			continue;
		}
		if (anon_ro_reusable(op, new_vm->pages[ni])) {
			c64_page *n = new_vm->pages[ni];
			uint64_t gen = nd->generations[op->number];
			if (!gen)
				gen = op->generation;
			if (n->heap_data) {
				free(n->shared_host);
				n->heap_data = false;
			} else if (n->anon_mmap && !n->direct_borrowed && n->shared_host) {
				munmap(n->shared_host, C64_PAGE_SIZE);
			}
			n->shared_host = (uint8_t *)(nd->bias + n->number * C64_PAGE_SIZE);
			n->anon_mmap = true;
			n->direct_borrowed = true;
			n->direct_only = false;
			n->zero_clean = false;
			n->generation = gen;
			n->translated = op->translated;
			op->shared_host = nullptr;
			op->direct_borrowed = false;
			if ((n->permissions & C64_PERM_EXEC) && n->static_code && op->static_code)
				record_preserved_exec(preserved, n->number, n->number);
			++i;
			++ni;
			continue;
		}
		if (!private_file_reusable(op, new_vm->pages[ni])) {
			++i;
			continue;
		}
		c64_page *np0 = new_vm->pages[ni];
		uint8_t *drop_base = np0->shared_host;
		size_t j = i + 1, nj = ni + 1;
		while (j < old_vm->count && nj < new_vm->count &&
				old_vm->pages[j]->number < ap_pages &&
				old_vm->pages[j]->number == op->number + (j - i) &&
				new_vm->pages[nj]->number == op->number + (j - i) &&
				private_file_reusable(old_vm->pages[j], new_vm->pages[nj]) &&
				new_vm->pages[nj]->shared_host == drop_base + (j - i) * C64_PAGE_SIZE) {
			++j;
			++nj;
		}
		size_t pages = j - i;
		munmap(drop_base, pages * C64_PAGE_SIZE);
		bool is_exec = (np0->permissions & C64_PERM_EXEC) != 0 && np0->static_code;
		for (size_t k = 0; k < pages; ++k) {
			c64_page *o = old_vm->pages[i + k];
			c64_page *n = new_vm->pages[ni + k];
			uint64_t gen = nd->generations[o->number];
			if (!gen)
				gen = o->generation;
			n->shared_host = (uint8_t *)(nd->bias + n->number * C64_PAGE_SIZE);
			n->direct_borrowed = true;
			n->generation = gen;
			n->translated = o->translated;
			o->shared_host = nullptr;
			o->direct_borrowed = false;
			if (!((n->permissions & C64_PERM_EXEC) && n->static_code))
				is_exec = false;
		}
		if (is_exec)
			record_preserved_exec(preserved, np0->number, np0->number + pages - 1u);
		i = j;
		ni = nj;
	}
	size_t oi = 0;
	for (size_t i = 0; i < new_vm->count && new_vm->pages[i]->number < ap_pages;) {
		c64_page *p = new_vm->pages[i];
		if (p->direct_borrowed) {
			++i;
			continue;
		}
		if (p->private_file && !p->direct_borrowed && p->shared_host) {
			size_t j = i + 1;
			while (j < new_vm->count && new_vm->pages[j]->number < ap_pages &&
					new_vm->pages[j]->private_file && !new_vm->pages[j]->direct_borrowed &&
					new_vm->pages[j]->number == p->number + (j - i) &&
					new_vm->pages[j]->permissions == p->permissions &&
					new_vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE)
				++j;
			c64_direct_install_private_run(new_vm, i, j);
			i = j;
			continue;
		}
		uint64_t addr0 = p->number * C64_PAGE_SIZE;
		bool can_anon = !p->private_file && !c64_page_aliased(p) && !p->may_bus &&
						c64_direct_perm_borrow_ok(p->permissions) && !nd->permissions[p->number] &&
						((nd->flags & C64_BIASED) || addr0 >= HEAD);
		if (can_anon) {
			int want_prot = c64_direct_host_protection(p->permissions);
			size_t j = i + 1;
			while (j < new_vm->count && new_vm->pages[j]->number < ap_pages &&
					!new_vm->pages[j]->direct_borrowed && !new_vm->pages[j]->private_file &&
					!c64_page_aliased(new_vm->pages[j]) && !new_vm->pages[j]->may_bus &&
					!nd->permissions[new_vm->pages[j]->number] &&
					new_vm->pages[j]->number == p->number + (j - i) &&
					c64_direct_host_protection(new_vm->pages[j]->permissions) == want_prot &&
					c64_direct_perm_borrow_ok(new_vm->pages[j]->permissions))
				++j;
			size_t run_bytes = (j - i) * C64_PAGE_SIZE;
			bool has_data = false;
			for (size_t k = i; k < j; ++k)
				if (!new_vm->pages[k]->zero_clean) {
					has_data = true;
					break;
				}
			if (mmap((void *)(nd->bias + addr0), run_bytes,
					has_data ? (PROT_READ | PROT_WRITE) : want_prot,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
				c64_direct_evacuate_all_borrowed(new_vm);
				c64_direct_close(new_vm, false);
				return false;
			}
			for (size_t k = i; k < j; ++k) {
				c64_page *q = new_vm->pages[k];
				uint8_t *dst = (uint8_t *)(nd->bias + q->number * C64_PAGE_SIZE);
				if (!q->zero_clean) {
					const uint8_t *src =
						q->shared_host ? q->shared_host : (q->direct_only ? c64_zero_page : q->data);
					memcpy(dst, src, C64_PAGE_SIZE);
				}
				if (q->heap_data) {
					free(q->shared_host);
					q->heap_data = false;
				} else if (q->anon_mmap && !q->direct_borrowed && q->shared_host) {
					munmap(q->shared_host, C64_PAGE_SIZE);
				}
				q->shared_host = dst;
				q->anon_mmap = true;
				q->direct_borrowed = true;
				q->direct_only = false;
				q->zero_clean = false;
				nd->generations[q->number] = q->generation;
				nd->permissions[q->number] = c64_direct_perm_bits(q->permissions, false, false);
			}
			if (has_data && want_prot != (PROT_READ | PROT_WRITE))
				(void)mprotect((void *)(nd->bias + addr0), run_bytes, want_prot);
			i = j;
			continue;
		}
		if (!c64_direct_ensure_memfd(new_vm)) {
			c64_direct_evacuate_all_borrowed(new_vm);
			c64_direct_close(new_vm, false);
			return false;
		}
		int want_prot = c64_direct_host_protection(p->permissions);
		uint8_t prev0 = nd->permissions[p->number];
		bool need_mmap =
			!prev0 || (prev0 & C64_PERM_MAY_BUS) || c64_direct_host_protection(prev0) != want_prot;
		size_t j = i;
		do {
			c64_page *q = new_vm->pages[j];
			uint8_t prev = nd->permissions[q->number];
			uint64_t prev_gen = nd->generations[q->number];
			bool kept_ro = false;
			if (!q->zero_clean) {
				const uint8_t *src =
					q->shared_host ? q->shared_host : (q->direct_only ? c64_zero_page : q->data);
				uint8_t *dst = nd->alias + q->number * C64_PAGE_SIZE;
				if (prev && !(prev & (C64_PERM_WRITE | C64_PERM_MAY_BUS)) &&
					!(q->permissions & C64_PERM_WRITE) && !q->may_bus &&
					memcmp(dst, src, C64_PAGE_SIZE) == 0) {
					kept_ro = true;
				} else {
					memcpy(dst, src, C64_PAGE_SIZE);
				}
			}
			if (kept_ro && prev_gen && (q->permissions & C64_PERM_EXEC) && q->static_code) {
				while (oi < old_vm->count && old_vm->pages[oi]->number < q->number)
					++oi;
				if (oi < old_vm->count && old_vm->pages[oi]->number == q->number &&
					old_vm->pages[oi]->permissions == q->permissions &&
					old_vm->pages[oi]->static_code) {
					q->generation = prev_gen;
					q->translated = old_vm->pages[oi]->translated;
					record_preserved_exec(preserved, q->number, q->number);
				} else {
					nd->generations[q->number] = q->generation;
				}
			} else {
				nd->generations[q->number] = q->generation;
			}
			nd->permissions[q->number] =
				c64_direct_perm_bits(q->permissions, c64_page_aliased(q), q->may_bus);
			++j;
			if (j >= new_vm->count || new_vm->pages[j]->number >= ap_pages ||
				new_vm->pages[j]->number != p->number + j - i ||
				c64_direct_host_protection(new_vm->pages[j]->permissions) != want_prot ||
				new_vm->pages[j]->private_file || new_vm->pages[j]->direct_borrowed)
				break;
			uint8_t next_prev = nd->permissions[new_vm->pages[j]->number];
			bool next_need = !next_prev || (next_prev & C64_PERM_MAY_BUS) ||
							c64_direct_host_protection(next_prev) != want_prot;
			if (next_need != need_mmap)
				break;
		} while (true);
		if (need_mmap) {
			uint64_t addr = p->number * C64_PAGE_SIZE;
			if (mmap((void *)(nd->bias + addr), (j - i) * C64_PAGE_SIZE, want_prot,
					MAP_SHARED | MAP_FIXED, nd->fd, (off_t)addr) == MAP_FAILED) {
				c64_direct_evacuate_all_borrowed(new_vm);
				c64_direct_close(new_vm, false);
				return false;
			}
		}
		new_vm->direct_has_memfd = true;
		i = j;
	}
	c64_direct_shrink_pages(new_vm);
	return true;
}

bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm) {
	return c64_direct_transfer_exec_ex(old_vm, new_vm, nullptr);
}
#else
bool c64_direct_materialize_memfd(c64_vm *vm) {
	(void)vm;
	return false;
}
bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy) {
	(void)copy;
	(void)vm;
	return false;
}
bool c64_direct_vfork_child(c64_vm *vm) {
	(void)vm;
	return false;
}
bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm) {
	(void)old_vm;
	(void)new_vm;
	return false;
}
bool c64_direct_transfer_exec_ex(c64_vm *old_vm, c64_vm *new_vm, c64_exec_preserve *preserved) {
	(void)old_vm;
	(void)new_vm;
	if (preserved)
		*preserved = (c64_exec_preserve){0};
	return false;
}
#endif
