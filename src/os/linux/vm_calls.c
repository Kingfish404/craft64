#define _GNU_SOURCE
#include "os/linux/calls.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include "os/format/elf/elf.h"
#include "runtime/executor/executor.h"
#include "core/base/checked.h"
#include "core/vm/vm.h"
#include "core/host/linux/host.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

enum {
	MAP_SHARED_GUEST = 1,
	MAP_PRIVATE_GUEST = 2,
	MAP_SHARED_VALIDATE_GUEST = 3,
	MAP_DROPPABLE_GUEST = 8,
	MAP_TYPE_MASK_GUEST = 0x0f,
	MAP_FIXED_GUEST = 0x10,
	MAP_ANON_GUEST = 0x20,
	MAP_GROWSDOWN_GUEST = 0x100,
	MAP_DENYWRITE_GUEST = 0x800,
	MAP_EXECUTABLE_GUEST = 0x1000,
	MAP_LOCKED_GUEST = 0x2000,
	MAP_NORESERVE_GUEST = 0x4000,
	MAP_POPULATE_GUEST = 0x8000,
	MAP_NONBLOCK_GUEST = 0x10000,
	MAP_STACK_GUEST = 0x20000,
	MAP_HUGETLB_GUEST = 0x40000,
	MAP_SYNC_GUEST = 0x80000,
	MAP_FIXED_NOREPLACE_GUEST = 0x100000,
	MAP_UNINITIALIZED_GUEST = 0x4000000,
	PROT_SEM_GUEST = 0x08,
	PROT_BTI_GUEST = 0x10,
	MREMAP_MAYMOVE_GUEST = 1,
	MREMAP_FIXED_GUEST = 2,
	MREMAP_DONTUNMAP_GUEST = 4
};

#define MAP_HUGE_MASK_GUEST UINT64_C(0xfc000000)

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

static bool rlimit_as_fits(const c64_process *p, uint64_t removed_bytes, uint64_t added_bytes) {
	if (!__atomic_load_n(&p->rlimit_as_set, __ATOMIC_ACQUIRE))
		return true;
	uint64_t limit = __atomic_load_n(&p->rlimit_as_cur, __ATOMIC_ACQUIRE);
	if (limit == UINT64_MAX)
		return true;
	uint64_t base = p->vma_total_bytes > removed_bytes ? p->vma_total_bytes - removed_bytes : 0;
	return added_bytes <= limit && base <= limit - added_bytes;
}

int64_t c64_brk(c64_process *p, uint64_t requested) {
	uint64_t old_end, end;
	if (!requested || requested < p->heap_floor || requested > p->vm->limit ||
		!round_page(requested, &end) || !round_page(p->brk, &old_end))
		return (int64_t)p->brk;
	c64_status st = C64_OK;
	if (end > old_end) {
		size_t i = c64_sparse_next(p, old_end);
		if ((i < p->sparse_count && p->sparse[i].start < end) ||
			!rlimit_as_fits(p, 0, end - old_end) || !c64_backing_fits(p->vm, end - old_end, 0))
			return (int64_t)p->brk;
		st = c64_exec_map(p->vm, (c64_guest_range){{old_end}, {end - old_end}},
						C64_PERM_READ | C64_PERM_WRITE);
		if (st == C64_OK) {
			if (!p->brk_anon_id)
				p->brk_anon_id = c64_vma_alloc_id(p);
			size_t pos = c64_page_position(p->vm, old_end / C64_PAGE_SIZE);
			for (size_t k = 0; k < (end - old_end) / C64_PAGE_SIZE; ++k)
				p->vm->pages[pos + k]->anon_id = p->brk_anon_id;
			(void)c64_vma_insert(p, old_end, end, C64_PERM_READ | C64_PERM_WRITE, 7, 0,
								p->brk_anon_id, nullptr, 0, nullptr, false);
		}
	} else if (end < old_end) {
		if (c64_vma_range_sealed(p, end, old_end))
			return (int64_t)p->brk;
		st = c64_exec_unmap(p->vm, (c64_guest_range){{end}, {old_end - end}});
		if (st == C64_OK) {
			c64_vm_unregister_libc_range(p->vm, end, old_end - end);
			if (p->sparse_count)
				c64_sparse_edit(p, end, old_end, false);
			(void)c64_vma_remove(p, end, old_end);
		}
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
		/* No mapping of this size can fit between these sorted, disjoint
			extents. Check resident pages again at the next usable gap. */
		do {
			start = p->sparse[i++].end;
		} while (i < p->sparse_count && p->sparse[i].start - start < size);
	}
	return false;
}

static uint64_t top_used_below(const c64_process *p, uint64_t floor, uint64_t limit) {
	uint64_t top = floor;
	size_t pi = c64_page_position(p->vm, limit / C64_PAGE_SIZE);
	if (pi) {
		uint64_t end = (p->vm->pages[pi - 1]->number + 1) * C64_PAGE_SIZE;
		if (end > top)
			top = end;
	}
	size_t lo = 0, hi = p->sparse_count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (p->sparse[mid].start < limit)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo && p->sparse[lo - 1].end > top)
		top = p->sparse[lo - 1].end;
	return top > limit ? limit : top;
}

static bool free_range_top(const c64_process *p, uint64_t floor, uint64_t limit, uint64_t size,
						uint64_t *out) {
	if (limit < floor || size > limit - floor)
		return false;
	const c64_vm *vm = p->vm;
	uint64_t hi_end = limit;
	while (hi_end >= floor && hi_end - floor >= size) {
		size_t pi = c64_page_position(vm, hi_end / C64_PAGE_SIZE);
		uint64_t pg_end = floor;
		if (pi) {
			uint64_t e = (vm->pages[pi - 1]->number + 1) * C64_PAGE_SIZE;
			if (e > pg_end)
				pg_end = e;
		}
		size_t slo = 0, shi = p->sparse_count;
		while (slo < shi) {
			size_t mid = slo + (shi - slo) / 2;
			if (p->sparse[mid].start < hi_end)
				slo = mid + 1;
			else
				shi = mid;
		}
		uint64_t sp_end =
			(slo && p->sparse[slo - 1].end > floor) ? p->sparse[slo - 1].end : floor;
		uint64_t gap_lo = pg_end > sp_end ? pg_end : sp_end;
		if (gap_lo <= hi_end && hi_end - gap_lo >= size) {
			*out = gap_lo;
			return true;
		}
		if (sp_end >= pg_end && slo) {
			uint64_t next_hi = p->sparse[slo - 1].start;
			if (next_hi >= hi_end)
				return false;
			hi_end = next_hi;
		} else if (pi) {
			size_t cur = pi - 1;
			uint64_t base = vm->pages[cur]->number;
			size_t step = 1;
			while (cur >= step && base - vm->pages[cur - step]->number == step) {
				cur -= step;
				base = vm->pages[cur]->number;
				step <<= 1;
			}
			size_t lo = cur >= step ? cur - step : 0, hi = cur;
			while (lo < hi) {
				size_t mid = lo + (hi - lo) / 2;
				if (vm->pages[cur]->number - vm->pages[mid]->number == cur - mid)
					hi = mid;
				else
					lo = mid + 1;
			}
			uint64_t next_hi = vm->pages[lo]->number * C64_PAGE_SIZE;
			if (next_hi >= hi_end)
				return false;
			hi_end = next_hi;
		} else {
			return false;
		}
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
	bool direct_pages = !staged->remote && !staged->direct.mapping &&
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

static uint64_t parse_va_limit_env(const char *s, bool *use_aperture) {
	if (!s || !*s || !strcmp(s, "0") || !strcmp(s, "off"))
		return 0;
	if (!strcmp(s, "aperture") || !strcmp(s, "ap")) {
		*use_aperture = true;
		return 0;
	}
	char *end = nullptr;
	unsigned long long v = strtoull(s, &end, 0);
	if (!end || end == s || v == 0)
		return 0;
	unsigned shift = 0;
	if (*end) {
		char c = *end;
		if ((c == 'k' || c == 'K') && !end[1])
			shift = 10;
		else if ((c == 'm' || c == 'M') && !end[1])
			shift = 20;
		else if ((c == 'g' || c == 'G') && !end[1])
			shift = 30;
		else if ((c == 't' || c == 'T') && !end[1])
			shift = 40;
		else
			return 0;
	}
	if (shift && (uint64_t)v > (UINT64_MAX >> shift))
		return 0;
	uint64_t lim = ((uint64_t)v << shift) & ~UINT64_C(4095);
	uint64_t floor = C64_STACK_TOP + C64_PAGE_SIZE;
	return lim < floor ? floor : lim;
}

static uint64_t mmap_va_limit(const c64_process *p) {
	if (!p->desktop)
		return p->vm->limit;
	static int cached = -1;
	static uint64_t cached_limit;
	int mode = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (mode < 0) {
		bool use_ap = false;
		const char *ap_env = getenv("CRAFT64_APERTURE_LIMIT");
		if (ap_env && ap_env[0] == '1' && !ap_env[1])
			use_ap = true;
		uint64_t custom = parse_va_limit_env(getenv("CRAFT64_VA_LIMIT"), &use_ap);
		__atomic_store_n(&cached_limit, custom, __ATOMIC_RELAXED);
		mode = (use_ap ? 1 : 0) | (custom ? 2 : 0);
		__atomic_store_n(&cached, mode, __ATOMIC_RELEASE);
	}
	uint64_t lim = p->vm->limit;
	if (mode & 1) {
		uint64_t ap = c64_vm_aperture(p->vm);
		if (ap && ap < lim)
			lim = ap;
	}
	if (mode & 2) {
		uint64_t custom = __atomic_load_n(&cached_limit, __ATOMIC_RELAXED);
		if (custom && custom < lim)
			lim = custom;
	}
	return lim;
}

int64_t c64_mmap_pinned(c64_process *p, const uint64_t a[6], c64_file *pinned_file) {
	uint64_t flags = a[3], size, addr = a[0];
	uint64_t map_type = flags & MAP_TYPE_MASK_GUEST;
	bool fixed_noreplace = (flags & MAP_FIXED_NOREPLACE_GUEST) != 0;
	bool fixed = ((flags & MAP_FIXED_GUEST) != 0) || fixed_noreplace;
	bool anon = (flags & MAP_ANON_GUEST) != 0;
	bool is_shared = map_type == MAP_SHARED_GUEST || (p->desktop && map_type == MAP_SHARED_VALIDATE_GUEST);
	bool is_droppable = p->desktop && map_type == MAP_DROPPABLE_GUEST && anon;
	bool is_private = map_type == MAP_PRIVATE_GUEST || is_droppable;
	const uint64_t desktop_known = MAP_TYPE_MASK_GUEST | MAP_FIXED_GUEST | MAP_FIXED_NOREPLACE_GUEST |
									MAP_ANON_GUEST | MAP_GROWSDOWN_GUEST | MAP_DENYWRITE_GUEST |
									MAP_EXECUTABLE_GUEST | MAP_LOCKED_GUEST | MAP_NORESERVE_GUEST |
									MAP_POPULATE_GUEST | MAP_NONBLOCK_GUEST | MAP_STACK_GUEST |
									MAP_HUGETLB_GUEST | MAP_SYNC_GUEST | MAP_UNINITIALIZED_GUEST |
									MAP_HUGE_MASK_GUEST;
	const uint64_t sandbox_allowed = MAP_SHARED_GUEST | MAP_PRIVATE_GUEST | MAP_FIXED_GUEST |
									MAP_FIXED_NOREPLACE_GUEST | MAP_ANON_GUEST | MAP_GROWSDOWN_GUEST |
									MAP_DENYWRITE_GUEST | MAP_LOCKED_GUEST | MAP_NORESERVE_GUEST |
									MAP_POPULATE_GUEST | MAP_NONBLOCK_GUEST | MAP_STACK_GUEST;
	if (!a[1] || (!is_private && !is_shared))
		return -C64_EINVAL;
	if (p->desktop) {
		/* Linux rejects anonymous MAP_SHARED_VALIDATE with EINVAL, and rejects
			unknown flags or unsupported MAP_SYNC under MAP_SHARED_VALIDATE with EOPNOTSUPP. */
		if (map_type == MAP_SHARED_VALIDATE_GUEST) {
			if (anon)
				return -C64_EINVAL;
			if ((flags & ~desktop_known) || (flags & MAP_SYNC_GUEST))
				return -C64_EOPNOTSUPP;
		}
		if (a[2] & ~(UINT64_C(7) | PROT_SEM_GUEST | PROT_BTI_GUEST))
			return -C64_EINVAL;
		if (flags & MAP_HUGETLB_GUEST)
			return -C64_ENOMEM;
		if ((__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE) & 1u) &&
			(a[2] & C64_PERM_EXEC) && (a[2] & C64_PERM_WRITE))
			return -C64_EACCES;
	} else {
		if ((flags & ~sandbox_allowed) || a[2] > 7)
			return -C64_EINVAL;
	}
	bool shared_ro = is_shared && !anon && (p->desktop || a[2] == C64_PERM_READ);
#ifdef __linux__
	bool shared_anon = p->desktop && is_shared && anon;
#else
	bool shared_anon = false;
#endif
	if ((!is_private && !shared_ro && !shared_anon && !(is_shared && anon && !p->desktop)) ||
		(fixed && addr % C64_PAGE_SIZE) || (!anon && a[5] % C64_PAGE_SIZE))
		return -C64_EINVAL;
	const uint64_t va_lim = mmap_va_limit(p);
	if (!round_page(a[1], &size) || size > va_lim)
		return -C64_ENOMEM;
	if (__atomic_load_n(&p->rlimit_as_set, __ATOMIC_ACQUIRE)) {
		uint64_t rlim_as = __atomic_load_n(&p->rlimit_as_cur, __ATOMIC_ACQUIRE);
		if (rlim_as != UINT64_MAX && size > rlim_as)
			return -C64_ENOMEM;
	}
	if (fixed_noreplace) {
		if (!addr || addr > va_lim || size > va_lim - addr)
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
		file = pinned_file ? pinned_file : c64_fd_get(p, a[4]);
		if (!file)
			return -C64_EBADF;
		if (file->host < 0 || (file->flags & 3) == 1)
			return -C64_EACCES;
		if (a[5] > INT64_MAX || size - 1 > INT64_MAX - a[5])
			return -C64_EOVERFLOW;
	}
	bool reserve = p->desktop && anon && !shared_anon && !a[2];
	bool high_shared = p->desktop && (shared_ro || shared_anon) && !a[0] && size > (UINT64_C(1) << 28);
	bool placed = false, wrapped = false;
	const uint64_t ap = c64_vm_aperture(p->vm);
	if (!fixed) {
		/* Advisory non-MAP_FIXED hints above the Direct-VA aperture (e.g. Chromium
			V8 and PartitionAlloc random 40-bit hints) should still land inside
			Direct-VA whenever they fit, eliminating memory_slow trampolines on
			heap/DOM/Skia. For large power-of-2 PROT_NONE reservations (such as
			PartitionAlloc's 32 GiB aligned GigaCage or V8's 4 GiB/1 TiB cages),
			honor natural size alignment inside [0, ap) on the first try so the
			allocator does not reject an unaligned slot and spill above it. */
		if (p->desktop && reserve && size >= (UINT64_C(1) << 20) &&
			(size & (size - 1)) == 0 && size <= (ap >> 1)) {
			uint64_t aligned_addr;
			uint64_t top = top_used_below(p, p->mmap_floor, ap);
			if (free_range_aligned(p, p->mmap_cursor, size, size, &aligned_addr) &&
				aligned_addr <= ap - size) {
				addr = aligned_addr;
				placed = true;
			} else if (top < p->mmap_cursor &&
						free_range_aligned(p, top, size, size, &aligned_addr) &&
						aligned_addr <= ap - size) {
				addr = aligned_addr;
				placed = true;
				wrapped = true;
			} else if (free_range_aligned(p, p->mmap_floor, size, size, &aligned_addr) &&
						aligned_addr <= ap - size) {
				addr = aligned_addr;
				placed = true;
			}
		}
		if (!placed) {
			if (p->desktop && addr >= ap && !high_shared && size <= ap)
				addr = 0;
			if ((high_shared || (reserve && !addr && size > ap))) {
				if (!c64_free_range(p, ap, size, &addr))
					return -C64_ENOMEM;
			} else {
				if (!addr || !round_page(addr, &addr) || !c64_free_range(p, addr, size, &addr)) {
					uint64_t start = p->mmap_cursor;
					/* The dynamic linker reserves space for aligned load segments
						before mapping them with MAP_FIXED. Try earlier gaps so a
						concurrent stack allocation need not shift every later DSO. */
					if (reserve && !a[0] &&
						flags == (MAP_PRIVATE_GUEST | MAP_ANON_GUEST | MAP_DENYWRITE_GUEST))
						start = p->mmap_floor;
					if (!c64_free_range(p, start, size, &addr))
						return -C64_ENOMEM;
				}
				/* Keep desktop mappings (including V8/PartitionAlloc cages and shared
					compositor/Mojo buffers) inside the Direct-VA aperture by reclaiming
					freed gaps in [mmap_floor, ap) before spilling above it, and never
					let a non-fixed mapping straddle the aperture boundary. */
				if (p->desktop && size < ap && addr > ap - size) {
					uint64_t low;
					if (free_range_top(p, p->mmap_floor, ap, size, &low)) {
						addr = low;
						wrapped = true;
					} else if (addr < ap && !c64_free_range(p, ap, size, &addr))
						return -C64_ENOMEM;
				}
			}
		}
	}
	if (addr > va_lim || size > va_lim - addr)
		return -C64_ENOMEM;
	if (fixed && c64_vma_range_sealed(p, addr, addr + size))
		return -C64_EPERM;
	uint64_t replaced_va = fixed ? c64_vma_overlap_bytes(p, addr, addr + size) : 0;
	if (!rlimit_as_fits(p, replaced_va, size))
		return -C64_ENOMEM;
	size_t replaced = fixed ? c64_page_position(p->vm, (addr + size) / C64_PAGE_SIZE) -
									c64_page_position(p->vm, addr / C64_PAGE_SIZE) : 0;
	bool sparse_shared = p->desktop && (shared_ro || shared_anon) &&
						(size >= (UINT64_C(1) << 26) || size / C64_PAGE_SIZE > C64_VM_LIMIT_PAGES);
	/* Device offsets are driver cookies. V4L2 needs the entire buffer mapped
		in one call, including when st_size is zero or the buffer exceeds 64 MiB. */
	if (sparse_shared && file) {
		struct stat sb;
		if (fstat(file->host, &sb) == 0 && S_ISCHR(sb.st_mode))
			sparse_shared = false;
	}
	if (!reserve && p->desktop && anon && !shared_anon && size >= (UINT64_C(1) << 22) &&
		(addr >= ap || !c64_backing_fits(p->vm, size, replaced)))
		reserve = true;
	if ((reserve || sparse_shared || (fixed && p->sparse_count)) && !c64_sparse_room(p))
		return -C64_ENOMEM;
	bool private_file = !p->vm->remote && !anon && is_private && !is_droppable;
	if (!reserve && !sparse_shared && !private_file && !shared_ro && !shared_anon &&
		!c64_backing_fits(p->vm, size, replaced))
		return -C64_ENOMEM;
	if ((private_file || ((shared_ro || shared_anon) && !sparse_shared)) &&
		(size / C64_PAGE_SIZE > C64_VM_LIMIT_PAGES ||
		p->vm->count - replaced > C64_VM_LIMIT_PAGES - size / C64_PAGE_SIZE))
		return -C64_ENOMEM;
	c64_guest_range range = {{addr}, {size}};
	unsigned perm = (unsigned)(a[2] & 7u);
#ifdef __linux__
	if (p->desktop && file && (perm & C64_PERM_EXEC)) {
		int seals = fcntl(file->host, F_GET_SEALS);
		if (seals > 0 && (seals & 0x0020 /* F_SEAL_EXEC */)) {
			struct stat sb;
			if (fstat(file->host, &sb) == 0 && !(sb.st_mode & 0111u))
				return -C64_EACCES;
		}
	}
#endif
	int error = 0;
	c64_vma_backing *vma_back = nullptr;
	uint64_t vma_off = 0;
	if (reserve) {
		if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
			return -C64_ENOMEM;
		c64_sparse_set(p, addr, addr + size, (uint8_t)perm);
		if (is_droppable)
			(void)c64_sparse_set_fork_flags(p, addr, addr + size, C64_FORK_WIPEONFORK, 0);
	} else if (shared_anon) {
#ifdef __linux__
		if (size > INT64_MAX)
			return -C64_ENOMEM;
		int mfd = memfd_create("c64-anon-shared", MFD_CLOEXEC | MFD_ALLOW_SEALING);
		if (mfd < 0)
			mfd = memfd_create("c64-anon-shared", MFD_CLOEXEC);
		if (mfd < 0)
			return -C64_ENOMEM;
		if (ftruncate(mfd, (off_t)size) != 0) {
			close(mfd);
			return -C64_ENOMEM;
		}
		(void)fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
		vma_back = c64_vma_backing_create(mfd, true, false, true, "/dev/zero (deleted)");
		if (sparse_shared) {
			if (replaced && c64_exec_unmap(p->vm, range) != C64_OK) {
				c64_vma_backing_release(vma_back);
				close(mfd);
				return -C64_ENOMEM;
			}
			bool ok = c64_sparse_set_shared_file(p, addr, addr + size, (uint8_t)perm, mfd, 0);
			close(mfd);
			if (!ok) {
				c64_vma_backing_release(vma_back);
				return -C64_ENOMEM;
			}
		} else {
			c64_status st = c64_vm_map_shared(p->vm, range, perm, mfd, 0, fixed);
			close(mfd);
			if (st != C64_OK) {
				c64_vma_backing_release(vma_back);
				return st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
			}
		}
#else
		return -C64_EINVAL;
#endif
	} else if (sparse_shared) {
		if ((perm & C64_PERM_WRITE) && (file->flags & 3) != 2)
			return -C64_EACCES;
		if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
			return -C64_ENOMEM;
		if (!c64_sparse_set_shared_file(p, addr, addr + size, (uint8_t)perm, file->host, a[5]))
			return -C64_ENOMEM;
		vma_back = c64_vma_backing_create(file->host, true, true, (file->flags & 3) == 2, nullptr);
		vma_off = a[5];
	} else if (p->desktop && shared_ro) {
		if ((perm & C64_PERM_WRITE) && (file->flags & 3) != 2)
			return -C64_EACCES;
		c64_status st = c64_vm_map_shared(p->vm, range, perm, file->host, a[5], fixed);
		if (st != C64_OK)
			return st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
		vma_back = c64_vma_backing_create(file->host, true, true, (file->flags & 3) == 2, nullptr);
		vma_off = a[5];
	} else if (anon && !fixed) {
		if (c64_exec_map(p->vm, range, perm) != C64_OK)
			return -C64_ENOMEM;
	} else if (anon && fixed && !p->vm->remote) {
		if (replaced && c64_exec_unmap(p->vm, range) != C64_OK)
			return -C64_ENOMEM;
		if (c64_exec_map(p->vm, range, perm) != C64_OK)
			return -C64_ENOMEM;
	} else {
		c64_status pf_st = private_file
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
		if (file && p->desktop) {
			vma_back = c64_vma_backing_create(file->host, is_shared, true,
											(file->flags & 3) == 2, nullptr);
			vma_off = a[5];
		}
	}
	if (fixed && !reserve && !sparse_shared)
		c64_sparse_edit(p, addr, addr + size, false);
	uint64_t mid = c64_vma_alloc_id(p);
	if (anon && !reserve && !shared_anon) {
		size_t pos = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
		if (is_droppable)
			p->vm->has_fork_advice = true;
		for (size_t i = 0; i < size / C64_PAGE_SIZE; ++i) {
			p->vm->pages[pos + i]->anon_id = mid;
			if (is_droppable)
				p->vm->pages[pos + i]->wipe_on_fork = true;
		}
	}
	uint8_t vma_ff = (uint8_t)((is_droppable ? C64_FORK_WIPEONFORK : 0u) |
								((flags & MAP_GROWSDOWN_GUEST) && anon && !is_shared && !reserve
									? C64_VMA_GROWSDOWN
									: 0u));
	(void)c64_vma_insert(p, addr, addr + size, (uint8_t)perm, 7, vma_ff, mid, vma_back, vma_off,
						nullptr, false);
	c64_vma_backing_release(vma_back);
	if (fixed && replaced)
		c64_vm_unregister_libc_range(p->vm, addr, size);
	if (file && (perm & C64_PERM_EXEC) && !reserve)
		c64_vm_register_libc_elf(p->vm, file->host, addr, a[5], size);
	if (p->desktop && !reserve && addr >= C64_APERTURE && addr < C64_MID_APERTURE_SIZE)
		p->vm->prefer_64g_aperture = true;
	if (!fixed && (!placed || size <= (UINT64_C(1) << 28)) && (!p->desktop || !a[0]) &&
		(wrapped || addr + size > p->mmap_cursor) &&
		(!p->desktop || addr + size <= ap))
		p->mmap_cursor = addr + size;
	return (int64_t)addr;
}

int64_t c64_mmap(c64_process *p, const uint64_t a[6]) {
	return c64_mmap_pinned(p, a, nullptr);
}

int64_t c64_page_call(c64_process *p, const uint64_t a[6], bool protect) {
	uint64_t size;
	uint64_t prot_mask = UINT64_C(7) | PROT_BTI_GUEST | (p->desktop ? PROT_SEM_GUEST : 0u);
	if (a[0] % C64_PAGE_SIZE || !round_page(a[1], &size) || (!size && !protect) ||
		(protect && (a[2] & ~prot_mask)))
		return -C64_EINVAL;
	if (a[0] >= p->vm->limit || size > p->vm->limit - a[0])
		return protect ? -C64_ENOMEM : -C64_EINVAL;
	if (!size)
		return 0;
	c64_guest_range range = {{a[0]}, {size}};
	size_t i = c64_sparse_next(p, a[0]);
	uint64_t end = a[0] + size;
	if (c64_vma_range_sealed(p, a[0], end))
		return -C64_EPERM;
	bool sparse = i < p->sparse_count && p->sparse[i].start < end;
	if (sparse && !c64_sparse_room(p))
		return -C64_ENOMEM;
	if (!protect) {
		if (c64_exec_unmap(p->vm, range) != C64_OK)
			return -C64_EINVAL;
		c64_vm_unregister_libc_range(p->vm, a[0], size);
		if (sparse)
			c64_sparse_edit(p, a[0], end, false);
		(void)c64_vma_remove(p, a[0], end);
		const uint64_t ap = c64_vm_aperture(p->vm);
		if (a[0] < ap && end >= p->mmap_cursor)
			p->mmap_cursor = top_used_below(p, p->mmap_floor, ap);
		return 0;
	}
	unsigned perm = (unsigned)(a[2] & 7);
	if (p->desktop && (__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE) & 1u) &&
		(perm & C64_PERM_EXEC)) {
		if (perm & C64_PERM_WRITE)
			return -C64_EACCES;
		for (uint64_t va = a[0]; va < end; va += C64_PAGE_SIZE) {
			c64_page *pg = c64_translate_page(p->vm, va / C64_PAGE_SIZE);
			if (pg) {
				if (!(pg->permissions & C64_PERM_EXEC))
					return -C64_EACCES;
			} else {
				size_t si = c64_sparse_next(p, va);
				if (si < p->sparse_count && p->sparse[si].start <= va &&
					!(p->sparse[si].perm & C64_PERM_EXEC))
					return -C64_EACCES;
			}
		}
	}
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
			uint8_t ff = p->sparse[i].fork_flags;
			if (p->sparse[i].file) {
				int ffd = p->sparse[i].file->fd;
				if ((perm & C64_PERM_WRITE) && (fcntl(ffd, F_GETFL) & O_ACCMODE) != O_RDWR)
					return -C64_EACCES;
				if (!c64_sparse_room(p))
					return -C64_ENOMEM;
				uint64_t foff = p->sparse[i].file_offset + (addr - p->sparse[i].start);
				if (!c64_sparse_set_shared_file(p, addr, next, (uint8_t)perm, ffd, foff))
					return -C64_ENOMEM;
				if (ff)
					(void)c64_sparse_set_fork_flags(p, addr, next, ff, 0);
			} else if (!perm || (p->desktop && next - addr >= (UINT64_C(1) << 20) &&
								(addr >= c64_vm_aperture(p->vm) ||
								!c64_backing_fits(p->vm, next - addr, 0)))) {
				if (!c64_sparse_room(p))
					return -C64_ENOMEM;
				c64_sparse_protect(p, addr, next, (uint8_t)perm);
			} else if (p->sparse[i].anon_host) {
				if (!c64_sparse_materialize_slice(p, addr, next, (uint8_t)perm))
					return -C64_ENOMEM;
			} else {
				if (!c64_backing_fits(p->vm, next - addr, 0) ||
					c64_exec_map(p->vm, part, perm) != C64_OK)
					return -C64_ENOMEM;
				size_t pos = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
				for (size_t j = 0; j < (next - addr) / C64_PAGE_SIZE; ++j) {
					c64_page *pg = p->vm->pages[pos + j];
					pg->anon_id = p->vm->mapping_epoch;
					pg->dont_fork = (ff & C64_FORK_DONTFORK) != 0;
					pg->wipe_on_fork = (ff & C64_FORK_WIPEONFORK) != 0;
				}
				uint64_t edit_end = next;
				/* Pre-map up to 32 MiB ahead as zero-RAM PROT_NONE slim pages when
					growing a PROT_NONE anonymous sparse extent (e.g. glibc 64 MiB
					thread arenas) inside Direct-VA so subsequent 128 KiB mprotect
					chunks update permissions in place without memmove(vm->pages[]). */
				const uint64_t ap = c64_vm_aperture(p->vm);
				if (p->desktop && !p->vm->remote && p->vm->direct.mapping &&
					p->sparse[i].perm == 0 && next < p->sparse[i].end && next < ap) {
					uint64_t tail = next + (UINT64_C(32) << 20);
					if (tail > p->sparse[i].end)
						tail = p->sparse[i].end;
					if (tail > ap)
						tail = ap;
					uint64_t tpages = (tail - next) / C64_PAGE_SIZE;
					if (tpages && p->vm->count + tpages <= C64_VM_LIMIT_PAGES / 2u &&
						c64_backing_fits(p->vm, tail - next, 0) &&
						c64_exec_map(p->vm, (c64_guest_range){{next}, {tail - next}}, 0) == C64_OK) {
						size_t tpos = c64_page_position(p->vm, next / C64_PAGE_SIZE);
						for (size_t j = 0; j < tpages; ++j) {
							c64_page *pg = p->vm->pages[tpos + j];
							pg->anon_id = p->vm->mapping_epoch;
							pg->dont_fork = (ff & C64_FORK_DONTFORK) != 0;
							pg->wipe_on_fork = (ff & C64_FORK_WIPEONFORK) != 0;
						}
						edit_end = tail;
					}
				}
				c64_sparse_edit(p, addr, edit_end, false);
			}
		} else {
			c64_status st = c64_exec_protect(p->vm, part, perm);
			if (st != C64_OK)
				return p->desktop && st == C64_ERR_PERMISSION ? -C64_EACCES : -C64_ENOMEM;
		}
		addr = next;
	}
	(void)c64_vma_set_perm(p, a[0], end, (uint8_t)perm);
	if (!(perm & C64_PERM_EXEC)) {
		c64_vm_unregister_libc_range(p->vm, a[0], size);
	} else {
		for (size_t vi = c64_vma_find(p, a[0]); vi < p->vma_count && p->vmas[vi].start < end; ++vi) {
			const c64_vma *v = &p->vmas[vi];
			if (!v->backing || !v->backing->is_file || v->backing->fd < 0)
				continue;
			uint64_t lo = v->start > a[0] ? v->start : a[0];
			uint64_t hi = v->end < end ? v->end : end;
			if (lo < hi)
				c64_vm_register_libc_elf(p->vm, v->backing->fd, lo,
										v->file_offset + (lo - v->start), hi - lo);
		}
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
	uint64_t addr = a[0], old = 0, size;
	bool maymove = (a[3] & MREMAP_MAYMOVE_GUEST) != 0;
	bool fixed = (a[3] & MREMAP_FIXED_GUEST) != 0;
	bool dontunmap = (a[3] & MREMAP_DONTUNMAP_GUEST) != 0;
	if (addr % C64_PAGE_SIZE || !a[2] || (a[3] & ~UINT64_C(7)) ||
		(fixed && (!maymove || a[4] % C64_PAGE_SIZE)) || (dontunmap && !maymove))
		return -C64_EINVAL;
	const uint64_t va_lim = mmap_va_limit(p);
	if ((a[1] && !round_page(a[1], &old)) || !round_page(a[2], &size) || size > va_lim)
		return -C64_ENOMEM;
	if (p->desktop) {
		bool special_handled = false;
		int64_t sret = c64_vma_mremap_special(p, a, old, size, &special_handled);
		if (special_handled)
			return sret;
	}
	if (!a[1])
		return -C64_EINVAL;
	if (dontunmap && old != size)
		return -C64_EINVAL;
	if (c64_vma_range_sealed(p, addr, addr + old))
		return -C64_EPERM;
	if (fixed && c64_vma_range_sealed(p, a[4], a[4] + size))
		return -C64_EPERM;
	uint64_t removed_va = (dontunmap ? 0 : old) + (fixed ? c64_vma_overlap_bytes(p, a[4], a[4] + size) : 0);
	if (!rlimit_as_fits(p, removed_va, size))
		return -C64_ENOMEM;
	size_t ext = c64_sparse_next(p, addr);
	if (ext < p->sparse_count && !p->sparse[ext].file && p->sparse[ext].start <= addr &&
		old <= p->sparse[ext].end - addr) {
		uint8_t sperm = p->sparse[ext].perm;
		uint8_t sff = p->sparse[ext].fork_flags;
		if (!c64_sparse_room(p))
			return -C64_ENOMEM;
		uint64_t dst;
		if (fixed) {
			dst = a[4];
			if (dst > va_lim - size || (dst < addr + old && addr < dst + size))
				return -C64_EINVAL;
			if (c64_exec_unmap(p->vm, (c64_guest_range){{dst}, {size}}) != C64_OK)
				return -C64_ENOMEM;
			c64_vm_unregister_libc_range(p->vm, dst, size);
		} else if (!dontunmap && size <= old) {
			if (size < old) {
				c64_sparse_edit(p, addr + size, addr + old, false);
				(void)c64_vma_remove(p, addr + size, addr + old);
			}
			return (int64_t)addr;
		} else if (!dontunmap && size <= va_lim - addr &&
					c64_free_range(p, addr + old, size - old, &dst) && dst == addr + old) {
			c64_sparse_set(p, dst, addr + size, sperm);
			if (sff)
				(void)c64_sparse_set_fork_flags(p, dst, addr + size, sff, 0);
			const c64_vma *sv = c64_vma_at(p, addr);
			(void)c64_vma_insert(p, dst, addr + size, sperm, 7, sff,
								sv ? sv->mapping_id : c64_vma_alloc_id(p), nullptr, 0,
								sv ? sv->anon_name : nullptr, false);
			return (int64_t)addr;
		} else if (!maymove || !c64_free_range(p, p->mmap_cursor, size, &dst)) {
			return -C64_ENOMEM;
		} else if (p->desktop) {
			const uint64_t ap = c64_vm_aperture(p->vm);
			if (size < ap && dst > ap - size) {
				uint64_t low;
				if (free_range_top(p, p->mmap_floor, ap, size, &low))
					dst = low;
				else if (dst < ap && !c64_free_range(p, ap, size, &dst))
					return -C64_ENOMEM;
			}
		}
		if (dst > va_lim - size)
			return -C64_ENOMEM;
		const c64_vma *sv = c64_vma_at(p, addr);
		uint64_t sv_id = sv ? sv->mapping_id : c64_vma_alloc_id(p);
		if (!c64_sparse_move(p, addr, old, dst, size, sperm, sff, dontunmap))
			return -C64_ENOMEM;
		if (!dontunmap)
			(void)c64_vma_remove(p, addr, addr + old);
		(void)c64_vma_insert(p, dst, dst + size, sperm, 7, sff, sv_id, nullptr, 0, nullptr, false);
		if (!fixed && (!p->desktop || dst + size <= c64_vm_aperture(p->vm)))
			p->mmap_cursor = dst + size;
		return (int64_t)dst;
	}
	size_t pos;
	if (!mapped(p->vm, addr, old, &pos))
		return -C64_EFAULT;
	uint64_t id = p->vm->pages[pos]->anon_id;
	unsigned perm = p->vm->pages[pos]->permissions;
	bool wof = p->vm->pages[pos]->wipe_on_fork;
	bool df = p->vm->pages[pos]->dont_fork;
	for (size_t i = 0; i < old / C64_PAGE_SIZE; ++i)
		if (!id || p->vm->pages[pos + i]->anon_id != id || p->vm->pages[pos + i]->permissions != perm)
			return -C64_EFAULT;

	uint64_t dst = a[4];
	size_t replaced = dontunmap ? 0 : (size_t)(old / C64_PAGE_SIZE);
	if (fixed) {
		if (dst > va_lim - size || (dst < addr + old && addr < dst + size))
			return -C64_EINVAL;
		if (p->sparse_count && !c64_sparse_room(p))
			return -C64_ENOMEM;
		replaced += c64_page_position(p->vm, (dst + size) / C64_PAGE_SIZE) -
					c64_page_position(p->vm, dst / C64_PAGE_SIZE);
	} else if (!dontunmap && size <= old) {
		if (size < old) {
			if (c64_exec_unmap(p->vm, (c64_guest_range){{addr + size}, {old - size}}) != C64_OK)
				return -C64_ENOMEM;
			c64_vm_unregister_libc_range(p->vm, addr + size, old - size);
			(void)c64_vma_remove(p, addr + size, addr + old);
		}
		return (int64_t)addr;
	}

	if (!c64_backing_fits(p->vm, size, replaced))
		return -C64_ENOMEM;
	if (!fixed) {
		uint64_t extra = size - old;
		if (!dontunmap && size <= va_lim - addr &&
			c64_free_range(p, addr + old, extra, &dst) && dst == addr + old) {
			if (c64_exec_map(p->vm, (c64_guest_range){{dst}, {extra}}, perm) != C64_OK)
				return -C64_ENOMEM;
			pos = c64_page_position(p->vm, dst / C64_PAGE_SIZE);
			for (size_t i = 0; i < extra / C64_PAGE_SIZE; ++i) {
				p->vm->pages[pos + i]->anon_id = id;
				p->vm->pages[pos + i]->wipe_on_fork = wof;
				p->vm->pages[pos + i]->dont_fork = df;
			}
			uint8_t ext_ff =
				(uint8_t)((df ? C64_FORK_DONTFORK : 0u) | (wof ? C64_FORK_WIPEONFORK : 0u));
			(void)c64_vma_insert(p, dst, dst + extra, (uint8_t)perm, 7, ext_ff, id, nullptr, 0,
								nullptr, false);
			return (int64_t)addr;
		}
		if (!maymove || !c64_free_range(p, p->mmap_cursor, size, &dst))
			return -C64_ENOMEM;
		if (p->desktop) {
			const uint64_t ap = c64_vm_aperture(p->vm);
			if (size < ap && dst > ap - size) {
				uint64_t low;
				if (free_range_top(p, p->mmap_floor, ap, size, &low))
					dst = low;
				else if (dst < ap && !c64_free_range(p, ap, size, &dst))
					return -C64_ENOMEM;
			}
		}
		if (dst > va_lim - size)
			return -C64_ENOMEM;
	}
	if (p->vm->remote && !(perm & C64_PERM_READ))
		return -C64_EACCES;
	if (p->vm->mapping_epoch >= UINT64_MAX - 1 || p->vm->mutation >= UINT64_MAX - 1)
		return -C64_ENOMEM;
	c64_vm *stage = nullptr;
	c64_status st = c64_vm_create(48, &stage);
	if (st == C64_OK)
		st = c64_vm_map(stage, (c64_guest_range){{dst}, {size}}, perm);
	for (size_t i = 0; st == C64_OK && i < stage->count; ++i) {
		stage->pages[i]->anon_id = id;
		stage->pages[i]->wipe_on_fork = wof;
		stage->pages[i]->dont_fork = df;
		if (i < old / C64_PAGE_SIZE) {
			c64_page *src_pg = p->vm->pages[pos + i];
			stage->pages[i]->wipe_on_fork = src_pg->wipe_on_fork;
			stage->pages[i]->dont_fork = src_pg->dont_fork;
			stage->pages[i]->zero_clean = false;
			if (!p->vm->remote) {
				memcpy(stage->pages[i]->data, c64_page_data(p->vm, src_pg), C64_PAGE_SIZE);
			} else {
				st = c64_exec_read(p->vm, addr + i * C64_PAGE_SIZE, stage->pages[i]->data,
									C64_PAGE_SIZE, nullptr);
			}
		}
	}
	if (st == C64_OK)
		st = c64_exec_install(p->vm, stage, fixed);
	c64_vm_destroy(stage);
	if (st != C64_OK)
		return -C64_ENOMEM;
	if (fixed)
		c64_vm_unregister_libc_range(p->vm, dst, size);
	if (dontunmap) {
		if (!p->vm->remote) {
			if (c64_vm_zero_anonymous(p->vm, (c64_guest_range){{addr}, {old}}) != C64_OK)
				return -C64_ENOMEM;
		} else {
			c64_vm *zstage = nullptr;
			c64_status zst = c64_vm_create(48, &zstage);
			if (zst == C64_OK)
				zst = c64_vm_map(zstage, (c64_guest_range){{addr}, {old}}, perm);
			for (size_t i = 0; zst == C64_OK && i < zstage->count; ++i) {
				zstage->pages[i]->anon_id = id;
				zstage->pages[i]->wipe_on_fork = wof;
				zstage->pages[i]->dont_fork = df;
			}
			if (zst == C64_OK)
				zst = c64_exec_install(p->vm, zstage, true);
			c64_vm_destroy(zstage);
			if (zst != C64_OK)
				return -C64_ENOMEM;
		}
	} else {
		if (c64_exec_unmap(p->vm, (c64_guest_range){{addr}, {old}}) != C64_OK)
			return -C64_EFAULT;
		c64_vm_unregister_libc_range(p->vm, addr, old);
		(void)c64_vma_remove(p, addr, addr + old);
	}
	uint8_t dst_ff = (uint8_t)((df ? C64_FORK_DONTFORK : 0u) | (wof ? C64_FORK_WIPEONFORK : 0u));
	(void)c64_vma_insert(p, dst, dst + size, (uint8_t)perm, 7, dst_ff, id, nullptr, 0, nullptr,
						false);
	if (fixed)
		c64_sparse_edit(p, dst, dst + size, false);
	else if (!p->desktop || dst + size <= c64_vm_aperture(p->vm))
		p->mmap_cursor = dst + size;
	return (int64_t)dst;
}

static bool advisory_madvise(uint64_t advice) {
	return advice <= 3 || advice == 8 || (advice >= 12 && advice <= 17) ||
			(advice >= 20 && advice <= 23) || advice == 25;
}

static bool fork_madvise(uint64_t advice) {
	return advice == 10 || advice == 11 || advice == 18 || advice == 19;
}

static int64_t advise_pages(c64_process *p, uint64_t addr, uint64_t size, uint64_t advice) {
	if (advice == 100 || advice == 101)
		return -C64_EPERM;
	size_t pos;
	if (!mapped(p->vm, addr, size, &pos))
		return -C64_ENOMEM;
	if (advisory_madvise(advice))
		return 0;
	if (fork_madvise(advice)) {
		size_t pages = (size_t)(size / C64_PAGE_SIZE);
		if (advice == 18) {
			for (size_t i = 0; i < pages; ++i)
				if (c64_page_shared(p->vm->pages[pos + i]) || p->vm->pages[pos + i]->private_file)
					return -C64_EINVAL;
		}
		if (advice == 10 || advice == 18)
			p->vm->has_fork_advice = true;
		for (size_t i = 0; i < pages; ++i) {
			c64_page *pg = p->vm->pages[pos + i];
			if (advice == 10)
				pg->dont_fork = true;
			else if (advice == 11)
				pg->dont_fork = false;
			else if (advice == 18)
				pg->wipe_on_fork = true;
			else if (advice == 19)
				pg->wipe_on_fork = false;
		}
		return 0;
	}
	if (advice == 9) { /* MADV_REMOVE */
		size_t pages = (size_t)(size / C64_PAGE_SIZE);
		for (size_t i = 0; i < pages; ++i)
			if (!c64_page_shared(p->vm->pages[pos + i]) || !p->vm->pages[pos + i]->shared_writable)
				return -C64_EINVAL;
		for (size_t i = 0; i < pages; ++i) {
			c64_page *pg = p->vm->pages[pos + i];
			memset(c64_page_data(p->vm, pg), 0, C64_PAGE_SIZE);
		}
		c64_vm_mutated(p->vm);
		return 0;
	}
	if (advice != 4 && advice != 24)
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
	if (a[2] == 100 || a[2] == 101)
		return -C64_EPERM;
	if (!p->desktop)
		return advise_pages(p, addr, size, a[2]);
	if (addr >= p->vm->limit || size > p->vm->limit - addr)
		return -C64_ENOMEM;
	if (!advisory_madvise(a[2]) && !fork_madvise(a[2]) && a[2] != 4 && a[2] != 24 && a[2] != 9)
		return -C64_EINVAL;
	uint64_t orig_addr = addr;
	uint64_t end = addr + size;
	bool destructive = a[2] == 4 || a[2] == 24 || a[2] == 8 || a[2] == 9 || a[2] == 10 || a[2] == 18;
	if (destructive && c64_vma_range_sealed(p, orig_addr, end))
		return -C64_EPERM;
	if (a[2] == 9) /* MADV_REMOVE */
		return c64_vma_madvise_remove(p, orig_addr, end);
	if (a[2] == 18 && c64_vma_range_has_file_or_shared(p, orig_addr, end))
		return -C64_EINVAL;
	size_t i = c64_page_position(p->vm, addr / C64_PAGE_SIZE);
	while (addr < end) {
		size_t ext = c64_sparse_next(p, addr);
		if (ext < p->sparse_count && p->sparse[ext].start <= addr) {
			uint64_t next = p->sparse[ext].end < end ? p->sparse[ext].end : end;
			if (fork_madvise(a[2])) {
				uint8_t set_m = a[2] == 10 ? C64_FORK_DONTFORK : a[2] == 18 ? C64_FORK_WIPEONFORK : 0;
				uint8_t clr_m = a[2] == 11 ? C64_FORK_DONTFORK : a[2] == 19 ? C64_FORK_WIPEONFORK : 0;
				if (!c64_sparse_set_fork_flags(p, addr, next, set_m, clr_m))
					return -C64_EINVAL;
				if (set_m)
					p->vm->has_fork_advice = true;
			} else if (a[2] == 4 || a[2] == 8) {
				c64_sparse_madvise_dontneed(p, addr, next);
			}
			addr = next;
			continue;
		}
		if (i == p->vm->count || p->vm->pages[i]->number != addr / C64_PAGE_SIZE)
			return -C64_ENOMEM;
		uint64_t start = addr;
		c64_page *first = p->vm->pages[i];
		const c64_vma *vma = c64_vma_at(p, start);
		uint64_t vma_lim = vma && vma->end < end ? vma->end : end;
		do {
			addr += C64_PAGE_SIZE;
			++i;
		} while (addr < vma_lim && i < p->vm->count && p->vm->pages[i]->number == addr / C64_PAGE_SIZE &&
				p->vm->pages[i]->anon_id == first->anon_id && p->vm->pages[i]->permissions == first->permissions &&
				c64_page_shared(p->vm->pages[i]) == c64_page_shared(first));
		int64_t ret;
		if ((a[2] == 4 || a[2] == 24) && vma && vma->backing && !vma->backing->shared &&
			vma->backing->is_file)
			ret = c64_vma_madvise_reload_private_file(p, start, addr);
		else
			ret = advise_pages(p, start, addr - start, a[2]);
		if (ret)
			return ret;
	}
	if (fork_madvise(a[2])) {
		uint8_t set_m = a[2] == 10 ? C64_FORK_DONTFORK : a[2] == 18 ? C64_FORK_WIPEONFORK : 0;
		uint8_t clr_m = a[2] == 11 ? C64_FORK_DONTFORK : a[2] == 19 ? C64_FORK_WIPEONFORK : 0;
		(void)c64_vma_set_fork_flags(p, orig_addr, end, set_m, clr_m);
	}
	return 0;
}

uint64_t c64_linux_gmalloc_alloc_unlocked(void *ctx, uint64_t hint, uint64_t limit, size_t size) {
	c64_process *p = ctx;
	if (!p || !p->vm || !size || (size & 0xffffu))
		return 0;
	uint64_t cur = (hint + 0xffffu) & ~UINT64_C(0xffff);
	while (cur + size <= limit) {
		if (!c64_vma_overlap_bytes(p, cur, cur + size)) {
			size_t pos = c64_page_position(p->vm, cur / C64_PAGE_SIZE);
			uint64_t last_pg = (cur + size - 1u) / C64_PAGE_SIZE;
			if (pos >= p->vm->count || p->vm->pages[pos]->number > last_pg) {
				if (c64_vm_map(p->vm, (c64_guest_range){{cur}, {size}},
								C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
					return 0;
				uint64_t mid = c64_vma_alloc_id(p);
				pos = c64_page_position(p->vm, cur / C64_PAGE_SIZE);
				for (size_t i = 0; i < size / C64_PAGE_SIZE; ++i)
					p->vm->pages[pos + i]->anon_id = mid;
				(void)c64_vma_insert(p, cur, cur + size, C64_PERM_READ | C64_PERM_WRITE, 7, 0,
									mid, nullptr, 0, nullptr, false);
				return cur;
			}
		}
		cur += 0x10000u;
	}
	return 0;
}

void c64_linux_gmalloc_free_unlocked(void *ctx, uint64_t addr, size_t size) {
	c64_process *p = ctx;
	if (!p || !p->vm || !size || (addr & 0xfffu) || (size & 0xfffu))
		return;
	(void)c64_vm_unmap(p->vm, (c64_guest_range){{addr}, {size}});
	(void)c64_vma_remove(p, addr, addr + size);
}
