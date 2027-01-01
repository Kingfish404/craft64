#define _GNU_SOURCE
#include "core/vm/vm.h"
#include "core/base/checked.h"
#include "core/host/linux/fault.h"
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

static c64_status map_range_impl(c64_vm *vm, c64_guest_range range, unsigned perm, bool slim_zero,
								void *external_anon_host) {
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
	if (external_anon_host && c64_vm_in_aperture(vm, r.number)) {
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
	bool anon_direct = false;
	if (vm->direct.mapping && c64_vm_in_aperture(vm, r.number + r.pages - 1)) {
		if (c64_direct_map_anon_try(vm, range, perm))
			anon_direct = true;
		else
			c64_direct_map(vm, range, perm);
	}
	uint8_t *hi_win_host = nullptr;
	if (!anon_direct && vm->direct.mapping && !c64_vm_in_aperture(vm, r.number)) {
		if (external_anon_host) {
			if (c64_hi_win_adopt_anon_try(vm, range, perm, external_anon_host, &hi_win_host))
				external_anon_host = nullptr;
			else
				c64_hi_win_unmap(vm, range);
		} else if (!c64_hi_win_map_anon_try(vm, range, perm, &hi_win_host)) {
			c64_hi_win_unmap(vm, range);
		}
	}
	bool direct_backed = vm->direct.mapping && (anon_direct || vm->direct.alias) &&
						c64_vm_in_aperture(vm, r.number + r.pages - 1);
	void *anon_host = external_anon_host;
	bool own_anon_host = false;
#ifdef __linux__
	if (!anon_host && !hi_win_host && slim_zero && !c64_vm_in_aperture(vm, r.number) && perm != 0 &&
		r.pages >= 16 && range.size.value <= (UINT64_C(64) << 20)) {
		void *h = mmap(nullptr, range.size.value, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (h != MAP_FAILED) {
#ifdef MADV_HUGEPAGE
			if (range.size.value >= (UINT64_C(2) << 20))
				(void)madvise(h, range.size.value, MADV_HUGEPAGE);
#endif
			anon_host = h;
			own_anon_host = true;
		}
	}
#endif
	bool slim = direct_backed || hi_win_host != nullptr || slim_zero;
	size_t pbytes = (slim || anon_host) ? sizeof(c64_page) : C64_PAGE_FULL_SIZE;
	bool use_slab = (slim || anon_host) && r.pages >= 8u &&
					r.pages <= (SIZE_MAX - sizeof(c64_page_slab)) / sizeof(c64_page);
	c64_page_slab *slab = nullptr;
	if (use_slab) {
		slab = calloc(1, sizeof(c64_page_slab) + r.pages * sizeof(c64_page));
		if (!slab) {
			free(added);
#ifdef __linux__
			if (own_anon_host && anon_host)
				munmap(anon_host, range.size.value);
#endif
			if (direct_backed)
				c64_direct_unmap(vm, range);
			if (hi_win_host)
				c64_hi_win_unmap(vm, range);
			c64_vm_unlock(vm);
			return C64_ERR_NOMEM;
		}
		slab->live = r.pages;
	}
	for (size_t i = 0; i < r.pages; ++i) {
		c64_page *p = slab ? (c64_page *)(void *)(slab->storage + i * sizeof(c64_page))
							: calloc(1, pbytes);
		if (!p) {
			while (i)
				free(added[--i]);
			free(added);
#ifdef __linux__
			if (own_anon_host && anon_host)
				munmap(anon_host, range.size.value);
#endif
			if (direct_backed)
				c64_direct_unmap(vm, range);
			if (hi_win_host)
				c64_hi_win_unmap(vm, range);
			c64_vm_unlock(vm);
			return C64_ERR_NOMEM;
		}
		p->refs = 1;
		p->number = r.number + i;
		p->permissions = perm;
		if (slab) {
			p->slab_owned = true;
			p->slab = slab;
		}
		if (anon_direct) {
			p->shared_host = (uint8_t *)(vm->direct.bias + p->number * C64_PAGE_SIZE);
			p->anon_mmap = true;
			p->direct_borrowed = true;
			p->direct_only = false;
			p->zero_clean = false;
		} else if (hi_win_host) {
			p->shared_host = hi_win_host + i * C64_PAGE_SIZE;
			p->anon_mmap = true;
			p->direct_borrowed = true;
			p->direct_only = false;
			p->zero_clean = false;
		} else if (anon_host) {
			p->shared_host = (uint8_t *)anon_host + i * C64_PAGE_SIZE;
			p->anon_mmap = true;
			p->direct_only = false;
			p->zero_clean = false;
		} else {
			p->direct_only = slim;
			p->zero_clean = !vm->direct.mapping && !direct_backed;
		}
		p->generation = vm->mutation + 1;
		added[i] = p;
	}
	if (vm->count > r.end)
		memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
				(vm->count - r.end) * sizeof(*vm->pages));
	memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
	free(added);
	vm->count = total;
	c64_vm_note_page_num(vm, r.number + r.pages - 1);
	++vm->mapping_epoch;
	if (r.first < r.end && !c64_vm_in_aperture(vm, r.number + r.pages - 1))
		++vm->hi_tlb_epoch;
	if (perm & C64_PERM_EXEC)
		++vm->exec_map_epoch;
	c64_vm_mutated(vm);
	for (size_t i = 0; i < r.pages; ++i) {
		uint64_t n = r.number + i;
		if (!c64_vm_in_aperture(vm, n))
			break;
		if (vm->direct.generations)
			vm->direct.generations[n] = vm->mutation;
		if (vm->direct.permissions)
			vm->direct.permissions[n] = c64_direct_perm_bits(perm, false, false);
	}
	c64_vm_unlock(vm);
	return C64_OK;
}

c64_status c64_vm_map(c64_vm *vm, c64_guest_range range, unsigned perm) {
	return map_range_impl(vm, range, perm, false, nullptr);
}

c64_status c64_vm_map_zero_slim(c64_vm *vm, c64_guest_range range, unsigned perm) {
	return map_range_impl(vm, range, perm, true, nullptr);
}

c64_status c64_vm_map_anon_host(c64_vm *vm, c64_guest_range range, unsigned perm, void *anon_host) {
	if (!anon_host)
		return C64_ERR_ARGUMENT;
	return map_range_impl(vm, range, perm, true, anon_host);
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
	int seals = fcntl(fd, F_GET_SEALS);
	bool shrink_sealed = seals > 0 && (seals & F_SEAL_SHRINK) != 0;
	uint64_t file_size = sb.st_size > 0 ? (uint64_t)sb.st_size : 0;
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
	if (!ensure_pages_cap(vm, total) || !c64_vm_shared_index_ensure(vm, r.pages)) {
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
		uint64_t page_off = offset + i * C64_PAGE_SIZE;
		p->may_bus = !S_ISCHR(sb.st_mode) && !(shrink_sealed && page_off < file_size);
		p->shared_host = (uint8_t *)host + i * C64_PAGE_SIZE;
		added[i] = p;
	}
	if (r.first < r.end && !c64_direct_evacuate_borrowed(vm, r.first, r.end, true))
		c64_direct_close(vm, true);
	c64_direct_map_shared(vm, range, perm, fd, offset);
	if (!c64_vm_in_aperture(vm, r.number + r.pages - 1)) {
		if (!c64_hi_win_map_shared_try(vm, range, perm, fd, offset))
			c64_hi_win_unmap(vm, range);
	}
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	for (size_t i = r.first; i < r.end; ++i) {
		if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
			exec_changed = true;
			if (vm->pages[i]->static_code)
				static_changed = true;
			if (vm->pages[i]->number < exec_first)
				exec_first = vm->pages[i]->number;
			if (vm->pages[i]->number > exec_last)
				exec_last = vm->pages[i]->number;
		}
		c64_page_unlink(vm, vm->pages[i]);
	}
	if (r.first < r.end)
		++vm->page_free_epoch;
	c64_pages_free(vm->pages + r.first, r.end - r.first);
	/* Link each mapped file page into its (device, inode, file_page) alias
		ring in O(1) via vm->shared_index, avoiding an O(vm->count) page scan. */
	for (size_t i = 0; i < r.pages; ++i)
		c64_vm_shared_index_link(vm, added[i]);
	/* Generated code must not write an aliased page directly: the checked
		path publishes each write to every guest mapping of the file page. */
	bool hi_aliased = false;
	for (size_t i = 0; i < r.pages; ++i) {
		c64_page *p = added[i];
		if (!c64_page_aliased(p))
			continue;
		c64_page *q = p;
		do {
			if (!c64_vm_in_aperture(vm, q->number))
				hi_aliased = true;
			if (vm->direct.mapping && (q->permissions & C64_PERM_WRITE)) {
				c64_direct_protect(vm, (c64_guest_range){{q->number * C64_PAGE_SIZE}, {C64_PAGE_SIZE}},
									q->permissions & ~(unsigned)C64_PERM_WRITE);
				if (vm->direct.permissions && c64_vm_in_aperture(vm, q->number))
					vm->direct.permissions[q->number] =
						c64_direct_perm_bits(q->permissions, true, q->may_bus);
			}
			q = q->alias_next;
		} while (q != p);
	}
	if (vm->count > r.end)
		memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
				(vm->count - r.end) * sizeof(*vm->pages));
	memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
	free(added);
	vm->count = total;
	c64_vm_note_page_num(vm, r.number + r.pages - 1);
	++vm->mapping_epoch;
	if (hi_aliased || (r.first < r.end && !c64_vm_in_aperture(vm, r.number + r.pages - 1)))
		++vm->hi_tlb_epoch;
	if (perm & C64_PERM_EXEC)
		++vm->exec_map_epoch;
	c64_vm_mutated(vm);
	for (size_t i = 0; i < r.pages; ++i) {
		uint64_t n = r.number + i;
		if (!c64_vm_in_aperture(vm, n))
			break;
		if (vm->direct.generations)
			vm->direct.generations[n] = vm->mutation;
		if (vm->direct.permissions)
			vm->direct.permissions[n] = c64_direct_perm_bits(
				perm, c64_page_aliased(vm->pages[r.first + i]), vm->pages[r.first + i]->may_bus);
	}
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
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
	if (!vm || fd < 0)
		return C64_ERR_UNSUPPORTED;
	struct stat sb;
	if (fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode))
		return C64_ERR_UNSUPPORTED;
	uint64_t file_end = sb.st_size > 0
							? (((uint64_t)sb.st_size + C64_PAGE_SIZE - 1) & ~UINT64_C(4095))
							: 0;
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
	size_t existing = r.end - r.first;
	size_t total;
	if (!c64_add_size(vm->count - existing, r.pages, &total)) {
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
	uint64_t stamp = (uint64_t)sb.st_size * UINT64_C(0x9e3779b97f4a7c15);
	stamp ^= (uint64_t)sb.st_mtim.tv_sec * UINT64_C(0xbf58476d1ce4e5b9);
	stamp ^= (uint64_t)sb.st_mtim.tv_nsec * UINT64_C(0x94d049bb133111eb);
	stamp ^= (uint64_t)sb.st_ctim.tv_sec * UINT64_C(0xd6e8feb86659fd93);
	stamp ^= (uint64_t)sb.st_ctim.tv_nsec;
	stamp ^= stamp >> 30;
	bool use_slab = r.pages >= 8u &&
					r.pages <= (SIZE_MAX - sizeof(c64_page_slab)) / sizeof(c64_page);
	c64_page_slab *slab = nullptr;
	if (use_slab) {
		slab = calloc(1, sizeof(c64_page_slab) + r.pages * sizeof(c64_page));
		if (!slab) {
			free(added);
			c64_vm_unlock(vm);
			return C64_ERR_NOMEM;
		}
		slab->live = r.pages;
	}
	for (size_t i = 0; i < r.pages; ++i) {
		c64_page *p = slab ? (c64_page *)(void *)(slab->storage + i * sizeof(c64_page))
							: calloc(1, sizeof(*p));
		if (!p) {
			while (i)
				free(added[--i]);
			free(added);
			c64_vm_unlock(vm);
			return C64_ERR_NOMEM;
		}
		p->refs = 1;
		p->number = r.number + i;
		p->permissions = perm;
		p->generation = vm->mutation + 1;
		p->private_file = true;
		p->smc_tainted = false;
		p->cow_dirty = (perm & C64_PERM_WRITE) != 0;
		if (slab) {
			p->slab_owned = true;
			p->slab = slab;
		}
		p->device = (uint64_t)sb.st_dev;
		p->inode = (uint64_t)sb.st_ino;
		p->file_page = offset / C64_PAGE_SIZE + i;
		p->file_stamp = stamp;
		p->static_code = (perm & C64_PERM_EXEC) && !(perm & C64_PERM_WRITE);
		uint64_t page_off = offset + i * C64_PAGE_SIZE;
		p->may_bus = page_off >= file_end;
		added[i] = p;
	}
	if (r.first < r.end && !c64_direct_evacuate_borrowed(vm, r.first, r.end, true))
		c64_direct_close(vm, true);
	/* Single-authority host MAP_PRIVATE VMA: borrow d->bias directly for ordinary
		R/RX/RW mappings inside Direct-VA, hi_win for high-VA slots on Sv39, or hold
		one out-of-line RW VMA otherwise. */
	bool borrowed = c64_direct_map_private_try(vm, range, perm, fd, offset);
	bool hi_win_borrowed = false;
	uint8_t *hi_win_host = nullptr;
	if (borrowed) {
		for (size_t i = 0; i < r.pages; ++i) {
			added[i]->direct_borrowed = true;
			added[i]->shared_host = (uint8_t *)(vm->direct.bias + (r.number + i) * C64_PAGE_SIZE);
		}
	} else if (!c64_vm_in_aperture(vm, r.number + r.pages - 1) &&
				c64_hi_win_map_private_try(vm, range, perm, fd, offset, &hi_win_host)) {
		hi_win_borrowed = true;
		for (size_t i = 0; i < r.pages; ++i) {
			added[i]->direct_borrowed = true;
			added[i]->shared_host = hi_win_host + i * C64_PAGE_SIZE;
		}
	} else {
		if (!c64_vm_in_aperture(vm, r.number + r.pages - 1))
			c64_hi_win_unmap(vm, range);
		void *host = mmap(nullptr, range.size.value, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd,
							(off_t)offset);
		if (host == MAP_FAILED) {
			if (slab) {
				free(slab);
			} else {
				for (size_t i = 0; i < r.pages; ++i)
					free(added[i]);
			}
			free(added);
			c64_vm_unlock(vm);
			return C64_ERR_UNSUPPORTED;
		}
		for (size_t i = 0; i < r.pages; ++i)
			added[i]->shared_host = (uint8_t *)host + i * C64_PAGE_SIZE;
		if (vm->direct.mapping && range.start.value < c64_vm_aperture(vm))
			c64_direct_unmap(vm, range);
	}
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	for (size_t i = r.first; i < r.end; ++i) {
		if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
			exec_changed = true;
			if (vm->pages[i]->static_code)
				static_changed = true;
			if (vm->pages[i]->number < exec_first)
				exec_first = vm->pages[i]->number;
			if (vm->pages[i]->number > exec_last)
				exec_last = vm->pages[i]->number;
		}
		c64_page_unlink(vm, vm->pages[i]);
	}
	if (r.first < r.end)
		++vm->page_free_epoch;
	c64_pages_free(vm->pages + r.first, r.end - r.first);
	if (vm->count > r.end)
		memmove(vm->pages + r.first + r.pages, vm->pages + r.end,
				(vm->count - r.end) * sizeof(*vm->pages));
	memcpy(vm->pages + r.first, added, r.pages * sizeof(*added));
	free(added);
	vm->count = total;
	++vm->mapping_epoch;
	if (r.first < r.end && !c64_vm_in_aperture(vm, r.number + r.pages - 1))
		++vm->hi_tlb_epoch;
	if (perm & C64_PERM_EXEC)
		++vm->exec_map_epoch;
	c64_vm_mutated(vm);
	c64_vm_note_page_num(vm, r.number + r.pages - 1);
	if (hi_win_borrowed) {
		for (size_t i = 0; i < r.pages; ++i) {
			if (vm->pages[r.first + i]->may_bus)
				c64_hi_win_set_perm(vm, r.number + i, c64_direct_perm_bits(perm, false, true));
		}
	}
	for (size_t i = 0; i < r.pages; ++i) {
		uint64_t n = r.number + i;
		if (!c64_vm_in_aperture(vm, n))
			break;
		if (vm->direct.generations)
			vm->direct.generations[n] = vm->mutation;
		if (vm->direct.permissions)
			vm->direct.permissions[n] =
				borrowed ? c64_direct_perm_bits(perm, false, vm->pages[r.first + i]->may_bus) : 0;
	}
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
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
		if (c64_page_shared(vm->pages[i]) && !vm->pages[i]->shared_writable) {
			c64_vm_unlock(vm);
			return C64_ERR_PERMISSION;
		}
	}
	bool borrow_perm = (perm & C64_PERM_READ) != 0 &&
						(perm & (C64_PERM_WRITE | C64_PERM_EXEC)) != (C64_PERM_WRITE | C64_PERM_EXEC);
	if (!borrow_perm && !c64_direct_evacuate_borrowed(vm, r.first, r.end, false))
		c64_direct_close(vm, true);
	if (vm->direct.mapping) {
		for (size_t i = r.first; i < r.end;) {
			c64_page *p = vm->pages[i];
			bool in_ap = c64_vm_in_aperture(vm, p->number);
			if (in_ap) {
				if ((p->private_file || p->anon_mmap) && !p->direct_borrowed) {
					++i;
					continue;
				}
				size_t j = i + 1;
				while (j < r.end && c64_vm_in_aperture(vm, vm->pages[j]->number) &&
						!((vm->pages[j]->private_file || vm->pages[j]->anon_mmap) &&
						!vm->pages[j]->direct_borrowed))
					++j;
				c64_guest_range part = {{p->number * C64_PAGE_SIZE}, {(j - i) * C64_PAGE_SIZE}};
				c64_direct_protect(vm, part, perm);
				i = j;
			} else if (p->direct_borrowed) {
				size_t j = i + 1;
				while (j < r.end && !c64_vm_in_aperture(vm, vm->pages[j]->number) &&
						vm->pages[j]->direct_borrowed)
					++j;
				c64_guest_range part = {{p->number * C64_PAGE_SIZE}, {(j - i) * C64_PAGE_SIZE}};
				c64_hi_win_protect(vm, part, perm);
				i = j;
			} else if (borrow_perm && (p->anon_mmap || p->private_file) && p->shared_host &&
						!c64_page_aliased(p) && !p->may_bus &&
						__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) == 1u) {
				size_t j = i + 1;
				while (j < r.end && !c64_vm_in_aperture(vm, vm->pages[j]->number) &&
						!vm->pages[j]->direct_borrowed &&
						vm->pages[j]->anon_mmap == p->anon_mmap &&
						vm->pages[j]->private_file == p->private_file &&
						vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE &&
						!c64_page_aliased(vm->pages[j]) && !vm->pages[j]->may_bus &&
						__atomic_load_n(&vm->pages[j]->refs, __ATOMIC_ACQUIRE) == 1u)
					++j;
				c64_guest_range part = {{p->number * C64_PAGE_SIZE}, {(j - i) * C64_PAGE_SIZE}};
				uint8_t *hw = nullptr;
				if (c64_hi_win_adopt_anon_try(vm, part, perm, p->shared_host, &hw)) {
					for (size_t k = i; k < j; ++k) {
						vm->pages[k]->shared_host = hw + (k - i) * C64_PAGE_SIZE;
						vm->pages[k]->direct_borrowed = true;
					}
				}
				i = j;
			} else {
				++i;
			}
		}
	}
#ifdef __linux__
	if ((perm & (C64_PERM_READ | C64_PERM_WRITE)) && !c64_vm_in_aperture(vm, r.number)) {
		bool all_virgin = true;
		for (size_t i = r.first; i < r.end; ++i) {
			c64_page *p = vm->pages[i];
			if (!p->direct_only || p->shared_host || p->permissions != 0 ||
				__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) != 1) {
				all_virgin = false;
				break;
			}
		}
		if (all_virgin) {
			uint8_t *hw = nullptr;
			if (c64_hi_win_map_anon_try(vm, range, perm, &hw)) {
				for (size_t i = 0; i < r.pages; ++i) {
					c64_page *p = vm->pages[r.first + i];
					p->shared_host = hw + i * C64_PAGE_SIZE;
					p->anon_mmap = true;
					p->direct_borrowed = true;
					p->direct_only = false;
					p->zero_clean = false;
				}
			} else if (r.pages >= 16 && range.size.value <= (UINT64_C(64) << 20)) {
				void *h = mmap(nullptr, range.size.value, PROT_READ | PROT_WRITE,
								MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (h != MAP_FAILED) {
#ifdef MADV_HUGEPAGE
					if (range.size.value >= (UINT64_C(2) << 20))
						(void)madvise(h, range.size.value, MADV_HUGEPAGE);
#endif
					for (size_t i = 0; i < r.pages; ++i) {
						c64_page *p = vm->pages[r.first + i];
						p->shared_host = (uint8_t *)h + i * C64_PAGE_SIZE;
						p->anon_mmap = true;
						p->direct_only = false;
						p->zero_clean = false;
					}
				}
			} else if ((perm & C64_PERM_WRITE) && r.pages < 16) {
				for (size_t i = r.first; i < r.end; ++i) {
					c64_page *p = vm->pages[i];
					if (p->direct_only && !p->shared_host)
						(void)c64_page_materialize(vm, p);
				}
			}
		} else if ((perm & C64_PERM_WRITE) && r.pages < 16) {
			for (size_t i = r.first; i < r.end; ++i) {
				c64_page *p = vm->pages[i];
				if (p->direct_only && !p->shared_host)
					(void)c64_page_materialize(vm, p);
			}
		}
	}
#endif
	if (vm->direct.mapping && (perm & C64_PERM_WRITE))
		for (size_t i = r.first; i < r.end; ++i)
			if (c64_page_aliased(vm->pages[i]))
				c64_direct_protect(vm, (c64_guest_range){{vm->pages[i]->number * C64_PAGE_SIZE},
														{C64_PAGE_SIZE}}, perm & ~(unsigned)C64_PERM_WRITE);
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	for (size_t i = r.first; i < r.end; ++i) {
		c64_page *p = vm->pages[i];
		bool may_stale = !(perm & C64_PERM_EXEC) || ((perm | p->permissions) & C64_PERM_WRITE);
		if (may_stale && (p->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&p->translated, false, __ATOMIC_SEQ_CST)) {
			exec_changed = true;
			if (p->static_code)
				static_changed = true;
			if (p->number < exec_first)
				exec_first = p->number;
			if (p->number > exec_last)
				exec_last = p->number;
		}
	}
	++vm->mapping_epoch;
	if (!c64_vm_in_aperture(vm, r.number + r.pages - 1))
		++vm->hi_tlb_epoch;
	if (perm & C64_PERM_EXEC)
		++vm->exec_map_epoch;
	c64_vm_mutated(vm);
	for (size_t i = r.first; i < r.end; ++i) {
		c64_page *p = vm->pages[i];
		bool was_exec = (p->permissions & C64_PERM_EXEC) != 0 || p->static_code;
		p->permissions = perm;
		if (perm & C64_PERM_WRITE) {
			if (was_exec)
				p->smc_tainted = true;
			if (p->private_file)
				p->cow_dirty = true;
			p->static_code = false;
		} else if ((perm & C64_PERM_EXEC) && p->private_file && !p->smc_tainted) {
			p->static_code = true;
		}
		p->generation = vm->mutation;
		if (c64_vm_in_aperture(vm, p->number)) {
			if (vm->direct.generations)
				vm->direct.generations[p->number] = vm->mutation;
			if (vm->direct.permissions)
				vm->direct.permissions[p->number] =
					((p->private_file || p->anon_mmap) && !p->direct_borrowed)
						? 0
						: c64_direct_perm_bits(perm, c64_page_aliased(p), p->may_bus);
		} else if (p->direct_borrowed) {
			c64_hi_win_set_perm(vm, p->number,
								c64_direct_perm_bits(perm, c64_page_aliased(p), p->may_bus));
		}
	}
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
	c64_vm_unlock(vm);
	return C64_OK;
}

#ifdef __linux__
static void reclaim_direct_span(c64_vm *vm, void *base, size_t entry_bytes,
								uint64_t first_page, uint64_t end_page) {
	if (!base || first_page >= end_page)
		return;
	uint64_t per_host_page = C64_PAGE_SIZE / entry_bytes;
	uint64_t c0 = first_page / per_host_page;
	uint64_t c1 = (end_page - 1u) / per_host_page + 1u;
	uint64_t run_start = UINT64_MAX;
	for (uint64_t c = c0; c < c1; ++c) {
		uint64_t lo = c * per_host_page;
		uint64_t hi = lo + per_host_page;
		bool empty = c64_page_position(vm, lo) == c64_page_position(vm, hi);
		if (empty) {
			if (run_start == UINT64_MAX)
				run_start = c;
		} else if (run_start != UINT64_MAX) {
			(void)madvise((uint8_t *)base + run_start * C64_PAGE_SIZE,
						(size_t)(c - run_start) * C64_PAGE_SIZE, MADV_DONTNEED);
			run_start = UINT64_MAX;
		}
	}
	if (run_start != UINT64_MAX)
		(void)madvise((uint8_t *)base + run_start * C64_PAGE_SIZE,
					(size_t)(c1 - run_start) * C64_PAGE_SIZE, MADV_DONTNEED);
}
#endif

c64_status c64_vm_unmap(c64_vm *vm, c64_guest_range range) {
	if (!vm) return C64_ERR_ARGUMENT;
	c64_vm_wrlock(vm);
	page_range r;
	c64_status st = locate(vm, range, 0, &r);
	if (st != C64_OK || r.first == r.end) {
		c64_vm_unlock(vm);
		return st;
	}
	if (!c64_direct_evacuate_borrowed(vm, r.first, r.end, true))
		c64_direct_close(vm, true);
	c64_direct_unmap(vm, range);
	if (!c64_vm_in_aperture(vm, r.number + r.pages - 1))
		c64_hi_win_unmap(vm, range);
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	for (size_t i = r.first; i < r.end; ++i)
		if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
			exec_changed = true;
			if (vm->pages[i]->static_code)
				static_changed = true;
			if (vm->pages[i]->number < exec_first)
				exec_first = vm->pages[i]->number;
			if (vm->pages[i]->number > exec_last)
				exec_last = vm->pages[i]->number;
		}
	++vm->mapping_epoch;
	++vm->page_free_epoch;
	if (!c64_vm_in_aperture(vm, r.number + r.pages - 1))
		++vm->hi_tlb_epoch;
	c64_vm_mutated(vm);
	for (size_t i = r.first; i < r.end; ++i) {
		c64_page *p = vm->pages[i];
		uint64_t n = p->number;
		if (c64_vm_in_aperture(vm, n)) {
			if (vm->direct.generations)
				vm->direct.generations[n] = 0;
			if (vm->direct.permissions)
				vm->direct.permissions[n] = 0;
		}
		c64_page_unlink(vm, p);
	}
	c64_pages_free(vm->pages + r.first, r.end - r.first);
	memmove(vm->pages + r.first, vm->pages + r.end, (vm->count - r.end) * sizeof(*vm->pages));
	vm->count -= r.end - r.first;
#ifdef __linux__
	const uint64_t ap_pages = c64_vm_aperture_pages(vm);
	if (r.number < ap_pages && (vm->direct.generations || vm->direct.permissions)) {
		uint64_t end_page = r.number + r.pages;
		if (end_page > ap_pages)
			end_page = ap_pages;
		reclaim_direct_span(vm, vm->direct.generations, sizeof(*vm->direct.generations),
							r.number, end_page);
		reclaim_direct_span(vm, vm->direct.permissions, sizeof(*vm->direct.permissions),
							r.number, end_page);
	}
#endif
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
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
		if (!c64_vm_in_aperture(vm, p->number))
			break;
		if (!c64_page_can_promote(p))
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
		if (!c64_vm_in_aperture(vm, p->number))
			break;
		size_t j = i + 1;
		while (j < staged->count && c64_vm_in_aperture(vm, staged->pages[j]->number) &&
				staged->pages[j]->number == p->number + (j - i) &&
				staged->pages[j]->permissions == p->permissions &&
				staged->pages[j]->zero_clean == p->zero_clean)
			++j;
		if (replace) {
			size_t e0 = c64_page_position(vm, p->number);
			size_t e1 = c64_page_position(vm, p->number + (j - i));
			if (e0 < e1 && !c64_direct_evacuate_borrowed(vm, e0, e1, true)) {
				c64_direct_close(vm, true);
				break;
			}
		}
		c64_guest_range run = {{p->number * C64_PAGE_SIZE},
								{(uint64_t)(j - i) * C64_PAGE_SIZE}};
		if (p->zero_clean)
			c64_direct_map(vm, run, p->permissions);
		else
			c64_direct_map_nozero(vm, run, p->permissions);
		i = j;
	}
	if (vm->hi_win_index) {
		for (size_t i = 0; i < staged->count;) {
			c64_page *p = staged->pages[i];
			if (c64_vm_in_aperture(vm, p->number)) {
				++i;
				continue;
			}
			size_t j = i + 1;
			while (j < staged->count && staged->pages[j]->number == p->number + (j - i))
				++j;
			if (replace) {
				size_t e0 = c64_page_position(vm, p->number);
				size_t e1 = c64_page_position(vm, p->number + (j - i));
				if (e0 < e1 && !c64_hi_win_evacuate_borrowed(vm, e0, e1, true)) {
					c64_hi_win_close(vm, true);
					break;
				}
			}
			c64_guest_range run = {{p->number * C64_PAGE_SIZE},
									{(uint64_t)(j - i) * C64_PAGE_SIZE}};
			c64_hi_win_unmap(vm, run);
			i = j;
		}
	}
	live_direct = live_direct && vm->direct.mapping;
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	if (contiguous) {
		for (size_t i = cfirst; i < cend; ++i) {
			if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
				__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
				exec_changed = true;
				if (vm->pages[i]->static_code)
					static_changed = true;
				if (vm->pages[i]->number < exec_first)
					exec_first = vm->pages[i]->number;
				if (vm->pages[i]->number > exec_last)
					exec_last = vm->pages[i]->number;
			}
			c64_page_unlink(vm, vm->pages[i]);
		}
		if (cfirst < cend)
			++vm->page_free_epoch;
		c64_pages_free(vm->pages + cfirst, cend - cfirst);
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
					if (vm->pages[old]->static_code)
						static_changed = true;
					if (vm->pages[old]->number < exec_first)
						exec_first = vm->pages[old]->number;
					if (vm->pages[old]->number > exec_last)
						exec_last = vm->pages[old]->number;
				}
				c64_page_unlink(vm, vm->pages[old]);
				++vm->page_free_epoch;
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
	if (staged->count && !c64_vm_in_aperture(vm, last_num))
		++vm->hi_tlb_epoch;
	c64_vm_note_page_num(vm, last_num);
	c64_vm_mutated(vm);
	bool any_exec = false;
	for (size_t i = 0; i < staged->count; ++i) {
		c64_page *p = staged->pages[i];
		p->generation = vm->mutation;
		if (live_direct && !c64_vm_in_aperture(vm, p->number))
			p->zero_clean = false;
		if (p->permissions & C64_PERM_EXEC)
			any_exec = true;
	}
	if (any_exec)
		++vm->exec_map_epoch;
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
	size_t shrunk = 0;
	for (size_t i = 0; live_direct && i < staged->count; ++i) {
		c64_page *p = staged->pages[i];
		staged->pages[i] = nullptr;
		if (!c64_vm_in_aperture(vm, p->number))
			break;
		if (p->zero_clean)
			p->zero_clean = false;
		else
			memcpy(vm->direct.alias + p->number * C64_PAGE_SIZE,
					p->shared_host ? p->shared_host : (p->direct_only ? c64_zero_page : p->data),
					C64_PAGE_SIZE);
		if (p->heap_data) {
			free(p->shared_host);
			p->shared_host = nullptr;
			p->heap_data = false;
		}
		vm->direct.generations[p->number] = vm->mutation;
		if (vm->direct.permissions)
			vm->direct.permissions[p->number] =
				c64_direct_perm_bits(p->permissions, c64_page_aliased(p), p->may_bus);
		if (vm->direct.alias && !p->shared_host && !p->direct_only && p->refs == 1 &&
			!p->slab_owned && !p->alias_next) {
			c64_page *slim = malloc(sizeof(*slim));
			if (slim) {
				*slim = *p;
				slim->direct_only = true;
				size_t pos = contiguous ? cfirst + i : c64_page_position(vm, p->number);
				vm->pages[pos] = slim;
				staged->pages[i] = p;
				++shrunk;
			}
		}
	}
	if (shrunk) {
		for (size_t i = 0; i < staged->count; ++i)
			free(staged->pages[i]);
	}
	staged->count = 0;
	++staged->mapping_epoch;
	c64_vm_mutated(staged);
	c64_vm_unlock(vm);
#if defined(__linux__) && defined(__GLIBC__)
	if (shrunk >= 64)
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
	bool all_shared = true;
	bool all_private_ro = true;
	for (size_t i = r.first; i < r.end; ++i) {
		if (!c64_page_shared(vm->pages[i]))
			all_shared = false;
		if (!vm->pages[i]->private_file)
			all_private_ro = false;
	}
	/* Linux MADV_DONTNEED on MAP_SHARED / shmat preserves backing contents. */
	if (all_shared) {
		c64_vm_unlock(vm);
		return C64_OK;
	}
	if (all_private_ro) {
		bool exec_changed = false, static_changed = false;
		uint64_t exec_first = UINT64_MAX, exec_last = 0;
		for (size_t i = r.first; i < r.end; ++i) {
			if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
				__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
				exec_changed = true;
				if (vm->pages[i]->static_code)
					static_changed = true;
				if (vm->pages[i]->number < exec_first)
					exec_first = vm->pages[i]->number;
				if (vm->pages[i]->number > exec_last)
					exec_last = vm->pages[i]->number;
			}
		}
#ifdef __linux__
		for (size_t i = r.first; i < r.end;) {
			c64_page *p = vm->pages[i];
			if (!p->shared_host) {
				++i;
				continue;
			}
			uint8_t *base = p->shared_host;
			size_t j = i + 1;
			while (j < r.end && vm->pages[j]->shared_host == base + (j - i) * C64_PAGE_SIZE)
				++j;
			(void)madvise(base, (j - i) * C64_PAGE_SIZE, MADV_DONTNEED);
			i = j;
		}
#endif
		c64_vm_mutated(vm);
		for (size_t i = r.first; i < r.end; ++i) {
			c64_page *p = vm->pages[i];
			p->generation = vm->mutation;
			if (vm->direct.generations && c64_vm_in_aperture(vm, p->number))
				vm->direct.generations[p->number] = vm->mutation;
		}
		if (exec_changed)
			c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
		c64_vm_unlock(vm);
		return C64_OK;
	}
	for (size_t i = r.first; i < r.end; ++i)
		if (!id || vm->pages[i]->anon_id != id || vm->pages[i]->permissions != perm ||
			(vm->pages[i]->shared_host && !vm->pages[i]->heap_data && !vm->pages[i]->anon_mmap)) {
			c64_vm_unlock(vm);
			return C64_ERR_ARGUMENT;
		}
	bool exec_changed = false, static_changed = false;
	uint64_t exec_first = UINT64_MAX, exec_last = 0;
	for (size_t i = r.first; i < r.end; ++i)
		if ((vm->pages[i]->permissions & C64_PERM_EXEC) &&
			__atomic_exchange_n(&vm->pages[i]->translated, false, __ATOMIC_SEQ_CST)) {
			exec_changed = true;
			if (vm->pages[i]->static_code)
				static_changed = true;
			if (vm->pages[i]->number < exec_first)
				exec_first = vm->pages[i]->number;
			if (vm->pages[i]->number > exec_last)
				exec_last = vm->pages[i]->number;
		}
	uint64_t ap = c64_vm_aperture(vm);
	if (vm->direct.mapping && range.start.value < ap) {
		uint64_t ap_end = range.start.value + range.size.value;
		if (ap_end > ap)
			ap_end = ap;
		c64_direct_zero(vm, (c64_guest_range){{range.start.value}, {ap_end - range.start.value}});
	}
	for (size_t i = r.first; i < r.end;) {
		c64_page *p = vm->pages[i];
#ifdef __linux__
		if (p->anon_mmap && p->shared_host) {
			uint8_t *base = p->shared_host;
			size_t j = i + 1;
			while (j < r.end && vm->pages[j]->anon_mmap &&
					vm->pages[j]->shared_host == base + (j - i) * C64_PAGE_SIZE)
				++j;
			size_t bytes = (j - i) * C64_PAGE_SIZE;
			if (madvise(base, bytes, MADV_DONTNEED) != 0)
				memset(base, 0, bytes);
			i = j;
			continue;
		}
#endif
		if ((!vm->direct.alias || !c64_vm_in_aperture(vm, p->number)) && (!p->direct_only || p->shared_host)) {
			memset(c64_page_data(vm, p), 0, C64_PAGE_SIZE);
			p->zero_clean = false;
		}
		++i;
	}
	c64_vm_mutated(vm);
	for (size_t i = r.first; i < r.end; ++i) {
		c64_page *p = vm->pages[i];
		p->generation = vm->mutation;
		if (vm->direct.generations && c64_vm_in_aperture(vm, p->number))
			vm->direct.generations[p->number] = vm->mutation;
	}
	if (exec_changed)
		c64_vm_bump_code_epoch_kind(vm, exec_first, exec_last, static_changed);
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
	uint64_t ap = c64_vm_aperture(vm);
	bool in_ap = range.start.value < ap && range.size.value <= ap - range.start.value;
	if (!advisory_only && (!vm->direct.mapping || (!in_ap && !vm->hi_win_index))) {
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
	bool all_anon = true, all_memfd = in_ap;
	for (size_t i = 0; i < pages; ++i) {
		c64_page *pg = vm->pages[pos + i];
		if (!pg->anon_id || (pg->permissions & C64_PERM_EXEC)) {
			c64_vm_rdunlock(vm);
			return C64_ERR_UNSUPPORTED;
		}
		if (!(pg->anon_mmap && pg->direct_borrowed && pg->shared_host))
			all_anon = false;
		if (pg->shared_host || !pg->direct_only)
			all_memfd = false;
	}
	if (all_anon) {
#ifdef __linux__
		bool ok = in_ap
					? (madvise((void *)(vm->direct.bias + range.start.value), range.size.value,
								MADV_DONTNEED) == 0)
					: c64_hi_win_madvise_dontneed(vm, range);
		if (!ok) {
			c64_vm_rdunlock(vm);
			return C64_ERR_UNSUPPORTED;
		}
#else
		c64_vm_rdunlock(vm);
		return C64_ERR_UNSUPPORTED;
#endif
	} else if (all_memfd && vm->direct.alias && vm->direct.fd >= 0) {
		c64_direct_zero(vm, range);
	} else {
		c64_vm_rdunlock(vm);
		return C64_ERR_UNSUPPORTED;
	}
	c64_vm_mutated(vm);
	uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
	for (size_t i = 0; i < pages; ++i) {
		c64_page *pg = vm->pages[pos + i];
		__atomic_store_n(&pg->generation, mut, __ATOMIC_RELEASE);
		if (vm->direct.generations && c64_vm_in_aperture(vm, pg->number))
			__atomic_store_n(&vm->direct.generations[pg->number], mut, __ATOMIC_RELEASE);
	}
	c64_vm_rdunlock(vm);
	return C64_OK;
}

#if defined(__SANITIZE_THREAD__)
#define C64_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define C64_TSAN_ENABLED 1
#endif
#endif

c64_status c64_vm_protect_fast(c64_vm *vm, c64_guest_range range, unsigned perm) {
#ifdef C64_TSAN_ENABLED
	(void)vm;
	(void)range;
	(void)perm;
	return C64_ERR_UNSUPPORTED;
#else
	if (!vm || vm->remote || (perm & ~(unsigned)7u) || (perm & C64_PERM_EXEC) ||
		range.start.value % C64_PAGE_SIZE || range.size.value % C64_PAGE_SIZE)
		return C64_ERR_UNSUPPORTED;
	if (range.start.value >= vm->limit || range.size.value > vm->limit - range.start.value)
		return C64_ERR_UNSUPPORTED;
	if (!range.size.value)
		return C64_OK;
	c64_vm_wrlock(vm);
	uint64_t ap = c64_vm_aperture(vm);
	if (!vm->direct.mapping || range.start.value >= ap ||
		range.size.value > ap - range.start.value) {
		c64_vm_unlock(vm);
		return C64_ERR_UNSUPPORTED;
	}
	uint64_t first = range.start.value / C64_PAGE_SIZE;
	size_t pages = (size_t)(range.size.value / C64_PAGE_SIZE);
	size_t pos = c64_page_position(vm, first);
	if (pages > vm->count - pos || vm->pages[pos + pages - 1]->number != first + pages - 1) {
		c64_vm_unlock(vm);
		return C64_ERR_UNSUPPORTED;
	}
	for (size_t i = 0; i < pages; ++i) {
		c64_page *pg = vm->pages[pos + i];
		if (!pg->direct_only || pg->private_file || pg->may_bus || c64_page_aliased(pg) ||
			(pg->permissions & C64_PERM_EXEC) ||
			((perm & C64_PERM_WRITE) && c64_page_shared(pg) && !pg->shared_writable)) {
			c64_vm_unlock(vm);
			return C64_ERR_UNSUPPORTED;
		}
	}
	if (!c64_direct_protect_try(vm, range, perm)) {
		c64_vm_unlock(vm);
		return C64_ERR_UNSUPPORTED;
	}
	++vm->mapping_epoch;
	c64_vm_mutated(vm);
	uint64_t mut = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
	uint8_t dbits = c64_direct_perm_bits(perm, false, false);
	for (size_t i = 0; i < pages; ++i) {
		c64_page *pg = vm->pages[pos + i];
		pg->permissions = perm;
		pg->static_code = false;
		__atomic_store_n(&pg->generation, mut, __ATOMIC_RELEASE);
		if (vm->direct.generations)
			__atomic_store_n(&vm->direct.generations[pg->number], mut, __ATOMIC_RELEASE);
		if (vm->direct.permissions)
			__atomic_store_n(&vm->direct.permissions[pg->number], dbits, __ATOMIC_RELEASE);
	}
	c64_vm_unlock(vm);
	return C64_OK;
#endif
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
	uint64_t ap = c64_vm_aperture(vm);
	uint64_t search_base = ap >= UINT64_C(0x2000000000) ? ap : UINT64_C(0x2000000000);
	if (search_base >= vm->limit || map_bytes > vm->limit - search_base) {
		search_base = ap;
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
	c64_vm_note_page_num(vm, cand + pages - 1);
	++vm->mapping_epoch;
	c64_vm_mutated(vm);
	c64_vm_unlock(vm);
	*guest_va_out = cand * C64_PAGE_SIZE + page_off;
	*mapped_size_out = map_bytes;
	return C64_OK;
}
