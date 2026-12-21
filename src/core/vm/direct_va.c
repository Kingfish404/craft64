#define _GNU_SOURCE
#include "core/abi/isa.h"
#include "core/abi/va.h"
#include "core/host/linux/fault.h"
#include "core/vm/vm.h"
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#if defined(__riscv) && __has_include(<asm/hwprobe.h>)
#include <asm/hwprobe.h>
#include <sys/syscall.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
#endif

enum { HEAD = C64_APERTURE_HEAD };
static pthread_once_t low_hole_once = PTHREAD_ONCE_INIT;
static bool low_hole_cached;
static pthread_once_t wide_va_once = PTHREAD_ONCE_INIT;
static bool wide_va_supported_cached;
#if defined(__riscv) && defined(SYS_riscv_hwprobe) && defined(RISCV_HWPROBE_KEY_CPUPERF_0)
static pthread_once_t misalign_once = PTHREAD_ONCE_INIT;
static bool misalign_traps_cached;

static void probe_misalign_traps(void) {
	struct riscv_hwprobe p[2] = {
		{.key = RISCV_HWPROBE_KEY_CPUPERF_0},
		{.key = 10 /* RISCV_HWPROBE_KEY_MISALIGNED_VECTOR_PERF */},
	};
	if (syscall(SYS_riscv_hwprobe, p, 2u, 0u, nullptr, 0u) == 0) {
		if (p[0].key >= 0) {
			uint64_t mode = p[0].value & RISCV_HWPROBE_MISALIGNED_MASK;
			misalign_traps_cached = mode == RISCV_HWPROBE_MISALIGNED_EMULATED ||
									mode == RISCV_HWPROBE_MISALIGNED_SLOW ||
									mode == RISCV_HWPROBE_MISALIGNED_UNSUPPORTED;
		}
		if (p[1].key >= 0 && p[1].value != 3u /* RISCV_HWPROBE_MISALIGNED_VECTOR_FAST */)
			misalign_traps_cached = true;
	}
}

static bool host_traps_misaligned(void) {
	pthread_once(&misalign_once, probe_misalign_traps);
	return misalign_traps_cached;
}
#else
static bool host_traps_misaligned(void) {
	return false;
}
#endif

static void probe_low_hole(void) {
	unsigned long minimum = 0;
	FILE *f = fopen("/proc/sys/vm/mmap_min_addr", "r");
	if (!f)
		return;
	int n = fscanf(f, "%lu", &minimum);
	fclose(f);
	if (n != 1 || minimum < HEAD)
		return;
	for (uintptr_t p = 0; p < HEAD; p += C64_PAGE_SIZE) {
		unsigned char vec;
		if (mincore((void *)p, C64_PAGE_SIZE, &vec) == 0 || errno != ENOMEM)
			return;
	}
	low_hole_cached = true;
}

static bool low_hole(void) {
	pthread_once(&low_hole_once, probe_low_hole);
	return low_hole_cached;
}

static void probe_wide_va(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	wide_va_supported_cached = false;
#else
	/* Probe whether user VA reaches at least 47-bit (sv48 / x86_64) without
		relying on /proc/cpuinfo. On sv39 (256 GiB user VA), hints at 16-32 TiB
		are clamped below 256 GiB. */
	static const uintptr_t probes[] = {(uintptr_t)(UINT64_C(1) << 45),
										(uintptr_t)(UINT64_C(1) << 44)};
	for (unsigned i = 0; i < sizeof(probes) / sizeof(*probes); ++i) {
		void *p = mmap((void *)probes[i], C64_PAGE_SIZE, PROT_NONE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p != MAP_FAILED) {
			bool ok = (uintptr_t)p >= probes[i];
			munmap(p, C64_PAGE_SIZE);
			if (ok) {
				wide_va_supported_cached = true;
				return;
			}
		}
	}
#endif
}

static bool host_supports_wide_va(void) {
	pthread_once(&wide_va_once, probe_wide_va);
	return wide_va_supported_cached;
}

enum { C64_AP_STD = 0, C64_AP_MID = 1, C64_AP_WIDE = 2 };

static bool want_wide_aperture(const c64_vm *vm) {
	const char *env = secure_getenv("CRAFT64_TEST_WIDE_VA");
	if (env && env[0]) {
		if (env[0] == '0' || !strcmp(env, "off") || !strcmp(env, "false") ||
			!strcmp(env, "36") || !strcmp(env, "64g"))
			return false;
		if (env[0] == '1' || !strcmp(env, "on") || !strcmp(env, "true") || !strcmp(env, "42"))
			return host_supports_wide_va();
	}
	return vm && vm->prefer_wide_aperture && host_supports_wide_va();
}

static bool want_mid_aperture(const c64_vm *vm) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	(void)vm;
	return false;
#else
	const char *test_env = secure_getenv("CRAFT64_TEST_WIDE_VA");
	if (test_env && (!strcmp(test_env, "36") || !strcmp(test_env, "64g")))
		return true;
	if (test_env && (test_env[0] == '0' || !strcmp(test_env, "off") || !strcmp(test_env, "false")))
		return false;
	const char *env64 = secure_getenv("CRAFT64_APERTURE_64G");
	if (env64 && env64[0]) {
		if (env64[0] == '0' || !strcmp(env64, "off") || !strcmp(env64, "false"))
			return false;
		if (env64[0] == '1' || !strcmp(env64, "on") || !strcmp(env64, "true"))
			return true;
	}
	return vm && vm->prefer_64g_aperture && !host_supports_wide_va();
#endif
}

static unsigned desired_aperture_tier(const c64_vm *vm) {
	if (want_wide_aperture(vm))
		return C64_AP_WIDE;
	if (want_mid_aperture(vm))
		return C64_AP_MID;
	return C64_AP_STD;
}

static unsigned current_aperture_tier(const c64_direct_va *d) {
	if (!(d->flags & C64_WIDE_APERTURE))
		return C64_AP_STD;
	return (d->flags & C64_BIASED) ? C64_AP_MID : C64_AP_WIDE;
}

static bool reserve(c64_direct_va *d, bool exact, uint64_t aperture, uint64_t tail,
					unsigned extra_flags) {
	size_t head = exact || tail ? HEAD : 0;
	size_t length = (size_t)aperture + (size_t)tail + (exact ? 0 : head) - (exact ? head : 0);
	int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
	void *p = nullptr;
	if (exact) {
		/* Reserve in 128 GiB chunks to stay within Linux 6.6 sv48's 256 GiB
			single-mmap non-zero hint cap while strictly verifying placement. */
		const size_t chunk = (size_t)128u << 30;
		size_t done = 0;
		while (done < length) {
			size_t step = length - done > chunk ? chunk : length - done;
			void *want = (void *)((uintptr_t)HEAD + done);
			void *q = mmap(want, step, PROT_NONE, flags | MAP_FIXED_NOREPLACE, -1, 0);
			if (q == MAP_FAILED || q != want) {
				if (q != MAP_FAILED)
					munmap(q, step);
				if (done)
					munmap((void *)(uintptr_t)HEAD, done);
				return false;
			}
			done += step;
		}
		p = (void *)(uintptr_t)HEAD;
	} else {
		p = mmap(nullptr, length, PROT_NONE, flags, -1, 0);
		if (p == MAP_FAILED)
			return false;
	}
	d->mapping = p;
	d->length = length;
	d->bias = exact ? 0 : (uintptr_t)p + head;
	d->flags = (unsigned)C64_DIRECT_VA | extra_flags | (exact ? 0u : (unsigned)C64_BIASED);
	d->fd = -1;
	if (tail) {
		d->flags |= C64_GUARD;
		if (tail > HEAD && !(extra_flags & (unsigned)C64_WIDE_APERTURE))
			d->flags |= C64_INDEX_GUARD;
	}
	return true;
}

static bool perm_borrow_ok(unsigned permissions) {
	return (permissions & C64_PERM_READ) != 0 &&
			(permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != (C64_PERM_WRITE | C64_PERM_EXEC);
}

static int host_protection(unsigned permissions);

/* Move an existing VMA from old_base to a fresh address outside d->mapping.
	mremap with old_size == new_size and only MREMAP_MAYMOVE is a no-op on Linux,
	so reserve a fresh target slot and move into it with MREMAP_FIXED. */
static void *move_vma_out(void *old_base, size_t run_bytes) {
	void *dst = mmap(nullptr, run_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (dst == MAP_FAILED)
		return MAP_FAILED;
	void *moved = mremap(old_base, run_bytes, run_bytes, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
	if (moved == MAP_FAILED) {
		munmap(dst, run_bytes);
		return MAP_FAILED;
	}
	return moved;
}

/* Move all direct_borrowed private_file VMAs out of d->mapping before closing or
	rolling back an aperture. Falls back to anonymous copy if mremap fails so
	shared_host can never dangle after munmap(d->mapping). */
static void evacuate_all_borrowed_for_close(c64_vm *vm) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping)
		return;
	const uint64_t ap = c64_vm_aperture(vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	bool woke = false;
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (!p->direct_borrowed || !p->shared_host) {
			++i;
			continue;
		}
		if (!woke && vm->before_direct_unmap) {
			vm->before_direct_unmap(vm->before_direct_unmap_ctx, (uintptr_t)d->bias,
									(uintptr_t)d->bias + (uintptr_t)ap);
			woke = true;
		}
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number < ap_pages && vm->pages[j]->direct_borrowed &&
				vm->pages[j]->number == p->number + (j - i) &&
				vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE)
			++j;
		size_t pages = j - i;
		size_t run_bytes = pages * C64_PAGE_SIZE;
		uint8_t *old_base = p->shared_host;
		void *moved = move_vma_out(old_base, run_bytes);
		if (moved != MAP_FAILED) {
			(void)mprotect(moved, run_bytes, PROT_READ | PROT_WRITE);
			for (size_t k = 0; k < pages; ++k) {
				vm->pages[i + k]->shared_host = (uint8_t *)moved + k * C64_PAGE_SIZE;
				vm->pages[i + k]->direct_borrowed = false;
			}
		} else {
			void *anon = mmap(nullptr, run_bytes, PROT_READ | PROT_WRITE,
							MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			for (size_t k = 0; k < pages; ++k) {
				c64_page *q = vm->pages[i + k];
				if (anon != MAP_FAILED) {
					uint8_t *dst = (uint8_t *)anon + k * C64_PAGE_SIZE;
					if (!c64_host_bus_copy(dst, q->shared_host, C64_PAGE_SIZE, q->shared_host,
											C64_PAGE_SIZE, false, false))
						memset(dst, 0, C64_PAGE_SIZE);
					q->shared_host = dst;
					q->private_file = false;
					q->anon_mmap = true;
				} else {
					q->shared_host = nullptr;
					q->private_file = false;
				}
				q->direct_borrowed = false;
			}
		}
		i = j;
	}
}

bool c64_direct_evacuate_borrowed(c64_vm *vm, size_t first, size_t end, bool only_pinned) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping || first >= end || end > vm->count)
		return true;
	const uint64_t ap_pages = c64_vm_aperture_pages(vm);
	for (size_t i = first; i < end && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (!p->direct_borrowed || !p->shared_host ||
			(only_pinned && __atomic_load_n(&p->refs, __ATOMIC_ACQUIRE) <= 1)) {
			++i;
			continue;
		}
		size_t j = i + 1;
		while (j < end && vm->pages[j]->number < ap_pages && vm->pages[j]->direct_borrowed &&
				vm->pages[j]->number == p->number + (j - i) &&
				vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE &&
				(!only_pinned || __atomic_load_n(&vm->pages[j]->refs, __ATOMIC_ACQUIRE) > 1))
			++j;
		size_t pages = j - i;
		size_t run_bytes = pages * C64_PAGE_SIZE;
		uint8_t *old_base = p->shared_host;
		if (vm->before_direct_unmap)
			vm->before_direct_unmap(vm->before_direct_unmap_ctx, (uintptr_t)old_base,
									(uintptr_t)old_base + run_bytes);
		void *moved = move_vma_out(old_base, run_bytes);
		if (moved == MAP_FAILED)
			return false;
		if (mprotect(moved, run_bytes, PROT_READ | PROT_WRITE) != 0) {
			/* Keep moved VMA out of d->mapping; restore guard below. */
		}
		if (mmap(old_base, run_bytes, PROT_NONE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
			for (size_t k = 0; k < pages; ++k) {
				__atomic_store_n(&vm->pages[i + k]->shared_host,
								(uint8_t *)moved + k * C64_PAGE_SIZE, __ATOMIC_RELEASE);
				__atomic_store_n(&vm->pages[i + k]->direct_borrowed, false, __ATOMIC_RELEASE);
			}
			return false;
		}
		for (size_t k = 0; k < pages; ++k) {
			c64_page *q = vm->pages[i + k];
			__atomic_store_n(&q->shared_host, (uint8_t *)moved + k * C64_PAGE_SIZE,
							__ATOMIC_RELEASE);
			__atomic_store_n(&q->direct_borrowed, false, __ATOMIC_RELEASE);
			if (d->permissions)
				d->permissions[q->number] = 0;
		}
		i = j;
	}
	return true;
}

void c64_direct_close(c64_vm *vm, bool preserve) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping)
		return;
	const uint64_t ap = c64_vm_aperture(vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	if (preserve)
		evacuate_all_borrowed_for_close(vm);
	if (d->alias) {
		if (preserve)
			for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages; ++i) {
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
		/* Wake and drain any sibling threads sleeping in SYS_futex on d->alias
			before unmapping it; otherwise their futex keys become permanently
			orphaned once pages migrate to heap-backed p->data. */
		if (preserve && vm->before_direct_unmap)
			vm->before_direct_unmap(vm->before_direct_unmap_ctx, (uintptr_t)d->alias,
									(uintptr_t)d->alias + (uintptr_t)ap);
		munmap(d->alias, (size_t)ap);
	}
	if (d->fd >= 0)
		close(d->fd);
	munmap(d->mapping, d->length);
	if (d->generations)
		munmap(d->generations, (size_t)ap_pages * sizeof(*d->generations));
	if (d->permissions)
		munmap(d->permissions, (size_t)ap_pages);
	*d = (c64_direct_va){0};
	++vm->mapping_epoch;
}

static int host_protection(unsigned permissions) {
	if (!(permissions & C64_PERM_READ))
		return PROT_NONE;
	int prot = PROT_READ;
	if ((permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE)
		prot |= PROT_WRITE;
	return prot;
}

bool c64_direct_protect_try(c64_vm *vm, c64_guest_range range, unsigned permissions) {
	c64_direct_va *d = &vm->direct;
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || range.start.value >= ap)
		return true;
	uint64_t len = range.size.value > ap - range.start.value ? ap - range.start.value : range.size.value;
	return mprotect((void *)(d->bias + range.start.value), len, host_protection(permissions)) == 0;
}

void c64_direct_protect(c64_vm *vm, c64_guest_range range, unsigned permissions) {
	if (!c64_direct_protect_try(vm, range, permissions))
		c64_direct_close(vm, true);
}

static void direct_map_impl(c64_vm *vm, c64_guest_range range, unsigned permissions, bool zero) {
	c64_direct_va *d = &vm->direct;
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || range.start.value >= ap)
		return;
	if (d->fd < 0 || (!(d->flags & C64_BIASED) && range.start.value < HEAD)) {
		c64_direct_close(vm, true);
		return;
	}
	uint64_t len = range.size.value > ap - range.start.value ? ap - range.start.value : range.size.value;
	if (zero &&
		fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
					(off_t)len) != 0)
		memset(d->alias + range.start.value, 0, len);
	if (mmap((void *)(d->bias + range.start.value), len, host_protection(permissions),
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
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || d->fd < 0 || range.start.value >= ap)
		return;
	uint64_t len = range.size.value;
	if (len > ap - range.start.value)
		len = ap - range.start.value;
	if (fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
					(off_t)len) != 0 &&
		d->alias)
		memset(d->alias + range.start.value, 0, len);
}

void c64_direct_map_shared(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
							uint64_t offset) {
	c64_direct_va *d = &vm->direct;
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || range.start.value >= ap)
		return;
	if (fd < 0 || (!(d->flags & C64_BIASED) && range.start.value < HEAD)) {
		c64_direct_close(vm, true);
		return;
	}
	uint64_t len = range.size.value > ap - range.start.value ? ap - range.start.value : range.size.value;
	int prot = host_protection(permissions);
	if (mmap((void *)(d->bias + range.start.value), len, prot,
			MAP_SHARED | MAP_FIXED, fd, (off_t)offset) == MAP_FAILED)
		c64_direct_close(vm, true);
}

bool c64_direct_map_private_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset) {
	c64_direct_va *d = &vm->direct;
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || fd < 0 || !range.size.value || !perm_borrow_ok(permissions))
		return false;
	if (range.start.value >= ap || range.size.value > ap - range.start.value)
		return false;
	if (!(d->flags & C64_BIASED) && range.start.value < HEAD)
		return false;
	return mmap((void *)(d->bias + range.start.value), range.size.value, host_protection(permissions),
				MAP_PRIVATE | MAP_FIXED, fd, (off_t)offset) != MAP_FAILED;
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

bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy) {
	c64_direct_va *d = &vm->direct;
	if (!d->mapping || d->fd < 0 || !d->alias)
		return false;
	const uint64_t ap = c64_vm_aperture(vm);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	int new_fd = memfd_create("craft64-data", MFD_CLOEXEC);
	if (new_fd < 0)
		return false;
	if (ftruncate(new_fd, (off_t)ap) != 0) {
		close(new_fd);
		return false;
	}
	/* Copy only anonymous memfd-backed pages into the child's private memfd via
		pwrite so peak host VA never maps two aperture aliases at once (critical
		on 256 GiB sv39 hosts). Demand-paged MAP_PRIVATE file pages and MAP_SHARED
		pages stay mapped in d->bias untouched without faulting unread pages. */
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (p->shared_host) {
			++i;
			continue;
		}
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number < ap_pages &&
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
				if (copy)
					copy->bytes += run_end - pos;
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
			if (copy)
				copy->bytes += chunk_end - (uint64_t)d_start;
			pos = chunk_end;
		}
		if (mmap((void *)(d->bias + addr), run_bytes, host_protection(p->permissions),
				MAP_SHARED | MAP_FIXED, new_fd, (off_t)addr) == MAP_FAILED) {
			close(new_fd);
			return false;
		}
		if (copy)
			++copy->remaps;
		i = j;
	}
	/* Replace d->alias atomically in place so failure never leaves d->alias
		unmapped before c64_direct_close(vm, true) can preserve backing. */
	void *new_alias = mmap(d->alias, (size_t)ap, PROT_READ | PROT_WRITE,
							MAP_SHARED | MAP_NORESERVE | MAP_FIXED, new_fd, 0);
	if (new_alias == MAP_FAILED) {
		close(new_fd);
		return false;
	}
#ifdef MADV_DONTDUMP
	(void)madvise(new_alias, (size_t)ap, MADV_DONTDUMP);
#endif
	close(d->fd);
	d->alias = new_alias;
	d->fd = new_fd;
	++vm->mapping_epoch;
	return true;
}

void c64_direct_unmap(c64_vm *vm, c64_guest_range range) {
	c64_direct_va *d = &vm->direct;
	uint64_t ap = c64_vm_aperture(vm);
	if (!d->mapping || range.start.value >= ap)
		return;
	uint64_t len = range.size.value > ap - range.start.value ? ap - range.start.value : range.size.value;
	if (mmap((void *)(d->bias + range.start.value), len, PROT_NONE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
		c64_direct_close(vm, true);
		return;
	}
	if (d->fd >= 0) {
		(void)mmap(d->alias + range.start.value, len, PROT_READ | PROT_WRITE,
					MAP_SHARED | MAP_FIXED, d->fd, (off_t)range.start.value);
		(void)fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)range.start.value,
						(off_t)len);
	}
}

static void shrink_direct_pages(c64_vm *vm) {
	size_t count = 0;
	for (size_t i = 0; i < vm->count && c64_vm_in_aperture(vm, vm->pages[i]->number);) {
		c64_page *p = vm->pages[i];
		p->zero_clean = false;
		if (p->anon_mmap && p->shared_host) {
			uint8_t *base = p->shared_host;
			size_t j = i + 1;
			while (j < vm->count && c64_vm_in_aperture(vm, vm->pages[j]->number) &&
					vm->pages[j]->anon_mmap &&
					vm->pages[j]->shared_host == base + (j - i) * C64_PAGE_SIZE)
				++j;
			munmap(base, (j - i) * C64_PAGE_SIZE);
			for (size_t k = i; k < j; ++k) {
				vm->pages[k]->shared_host = nullptr;
				vm->pages[k]->anon_mmap = false;
				vm->pages[k]->direct_only = true;
				vm->pages[k]->zero_clean = false;
			}
			i = j;
			continue;
		}
		if (p->heap_data) {
			free(p->shared_host);
			p->shared_host = nullptr;
			p->heap_data = false;
		}
		if (!p->shared_host && !p->direct_only && p->refs == 1 && !p->alias_next)
			++count;
		++i;
	}
	if (!count)
		return;
	/* Two-pass shrink: allocate all compact headers before freeing any 4 KiB
		page buffers so glibc does not interleave small headers into freed page
		holes, allowing malloc_trim(0) to return the contiguous ELF load heap. */
	size_t map_bytes = count * sizeof(c64_page *);
	c64_page **old = count >= 64
						? mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE,
								MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
						: MAP_FAILED;
	if (old != MAP_FAILED) {
		size_t n = 0;
		for (size_t i = 0; i < vm->count && c64_vm_in_aperture(vm, vm->pages[i]->number); ++i) {
			c64_page *p = vm->pages[i];
			if (!p->shared_host && !p->direct_only && p->refs == 1 && !p->alias_next) {
				c64_page *slim = malloc(sizeof(*slim));
				if (slim) {
					*slim = *p;
					slim->direct_only = true;
					vm->pages[i] = slim;
					old[n++] = p;
				}
			}
		}
		for (size_t k = 0; k < n; ++k)
			free(old[k]);
		munmap(old, map_bytes);
#ifdef __GLIBC__
		if (n >= 64)
			(void)malloc_trim(0);
#endif
		return;
	}
	for (size_t i = 0; i < vm->count && c64_vm_in_aperture(vm, vm->pages[i]->number); ++i) {
		c64_page *p = vm->pages[i];
		if (!p->shared_host && !p->direct_only && p->refs == 1 && !p->alias_next) {
			c64_page *slim = malloc(sizeof(*slim));
			if (slim) {
				*slim = *p;
				slim->direct_only = true;
				vm->pages[i] = slim;
				free(p);
			}
		}
	}
}

/* Move a contiguous run of out-of-line private_file pages directly into d->bias
	so the aperture and software paths share one authoritative host MAP_PRIVATE VMA.
	On failure or non-borrowable permissions, leaves the out-of-line VMA intact,
	d->bias as PROT_NONE, and d->permissions[] as 0. */
static void install_private_run(c64_vm *vm, size_t first, size_t end) {
	c64_direct_va *d = &vm->direct;
	c64_page *p = vm->pages[first];
	uint64_t addr = p->number * C64_PAGE_SIZE;
	size_t pages = end - first;
	size_t run_bytes = pages * C64_PAGE_SIZE;
	bool can_borrow = perm_borrow_ok(p->permissions) && ((d->flags & C64_BIASED) || addr >= HEAD);
	bool borrowed = false;
	if (can_borrow) {
		void *dst = (void *)(d->bias + addr);
		void *moved = mremap(p->shared_host, run_bytes, run_bytes, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
		if (moved != MAP_FAILED) {
			if (mprotect(dst, run_bytes, host_protection(p->permissions)) == 0) {
				borrowed = true;
			} else {
				void *back = mremap(dst, run_bytes, run_bytes, MREMAP_MAYMOVE);
				if (back != MAP_FAILED) {
					(void)mprotect(back, run_bytes, PROT_READ | PROT_WRITE);
					for (size_t k = 0; k < pages; ++k)
						vm->pages[first + k]->shared_host = (uint8_t *)back + k * C64_PAGE_SIZE;
				}
				(void)mmap(dst, run_bytes, PROT_NONE,
							MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
			}
		}
	}
	for (size_t k = 0; k < pages; ++k) {
		c64_page *q = vm->pages[first + k];
		d->generations[q->number] = q->generation;
		if (borrowed) {
			q->shared_host = (uint8_t *)(d->bias + q->number * C64_PAGE_SIZE);
			q->direct_borrowed = true;
			if (d->permissions)
				d->permissions[q->number] = c64_direct_perm_bits(q->permissions, false, q->may_bus);
		} else {
			q->direct_borrowed = false;
			if (d->permissions)
				d->permissions[q->number] = 0;
		}
	}
}

static bool direct_strict_align(void) {
	const char *env = secure_getenv("CRAFT64_TEST_STRICT_ALIGN");
	if (env && env[0])
		return env[0] == '1' || !strcmp(env, "on") || !strcmp(env, "true");
	return host_traps_misaligned();
}

static bool open_aperture(c64_vm *vm, c64_va_mode mode, unsigned tier) {
	const uint64_t ap = tier == C64_AP_WIDE ? C64_WIDE_APERTURE_SIZE
											: (tier == C64_AP_MID ? C64_MID_APERTURE_SIZE : C64_APERTURE);
	const uint64_t ap_pages = ap / C64_PAGE_SIZE;
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages; ++i) {
		c64_page *p = vm->pages[i];
		if (!p->private_file && !c64_page_can_promote(p))
			return false;
	}
	c64_direct_va *d = &vm->direct;
	uint64_t saved_epoch = vm->mapping_epoch;
	if (tier == C64_AP_WIDE) {
		if (mode == C64_VA_BIASED || mode == C64_VA_NO_GUARD ||
			(vm->count && vm->pages[0]->number < HEAD / C64_PAGE_SIZE) || !low_hole())
			return false;
		/* Wide 42-bit aperture intentionally omits C64_INDEX_GUARD (only keeps
			C64_GUARD HEAD tail) so indexed pointer proofs remain sound. */
		const uint64_t wide_tails[] = {HEAD, 0};
		for (unsigned i = 0; i < 2; ++i)
			if (reserve(d, true, ap, wide_tails[i], (unsigned)C64_WIDE_APERTURE))
				break;
	} else if (tier == C64_AP_MID) {
		if (mode == C64_VA_EXACT)
			return false;
		/* Biased 36-bit (64 GiB) Sv39 aperture omits C64_INDEX_GUARD so 64 GiB
			mapping + 64 GiB alias fit comfortably in 256 GiB Sv39 user VA while
			covering Darwin's commpage and main stack below 64 GiB. */
		const uint64_t mid_tails[] = {HEAD, 0};
		for (unsigned i = mode == C64_VA_NO_GUARD ? 1u : 0u; i < 2; ++i)
			if (reserve(d, false, ap, mid_tails[i], (unsigned)C64_WIDE_APERTURE))
				break;
	} else {
		const uint64_t tails[] = {(UINT64_C(1) << 35) + HEAD, HEAD, 0};
		for (unsigned biased = 0; biased < 2 && !d->mapping; ++biased) {
			if ((!biased && (mode == C64_VA_BIASED || mode == C64_VA_NO_GUARD ||
							(vm->count && vm->pages[0]->number < HEAD / C64_PAGE_SIZE) ||
							!low_hole())) ||
				(biased && mode == C64_VA_EXACT))
				continue;
			for (unsigned i = mode == C64_VA_NO_GUARD ? 2u : 0u; i < 3; ++i)
				if (reserve(d, !biased, ap, tails[i], 0u))
					break;
		}
	}
	if (!d->mapping)
		return false;
	if (direct_strict_align())
		d->flags |= C64_STRICT_ALIGN;
	int fd = memfd_create("craft64-data", MFD_CLOEXEC);
	if (fd < 0)
		goto fail;
	if (ftruncate(fd, (off_t)ap))
		goto fail;
	void *alias =
		mmap(nullptr, (size_t)ap, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
	if (alias == MAP_FAILED)
		goto fail;
	d->alias = alias;
	void *gens = mmap(nullptr, (size_t)ap_pages * sizeof(*d->generations),
						PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (gens == MAP_FAILED)
		goto fail;
	d->generations = gens;
	/* Vector memory checks permissions densely. Allocating the map with the
		aperture keeps it a structural change, made only under the VM lock. */
	void *perms = mmap(nullptr, (size_t)ap_pages, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (perms != MAP_FAILED)
		d->permissions = perms;
#ifdef MADV_NOHUGEPAGE
	/* Prevent THP=[always] hosts (e.g. UR-CP100) from inflating sparse metadata
		pages by 512x or triggering 2 MiB STLB regressions on metadata lookups. */
	(void)madvise(gens, (size_t)ap_pages * sizeof(*d->generations), MADV_NOHUGEPAGE);
	if (perms != MAP_FAILED)
		(void)madvise(perms, (size_t)ap_pages, MADV_NOHUGEPAGE);
#endif
#ifdef MADV_DONTDUMP
	(void)madvise(alias, (size_t)ap, MADV_DONTDUMP);
	(void)madvise(gens, (size_t)ap_pages * sizeof(*d->generations), MADV_DONTDUMP);
	if (perms != MAP_FAILED)
		(void)madvise(perms, (size_t)ap_pages, MADV_DONTDUMP);
#endif
	/* Install consecutive equally protected pages with a single mapping. Private
		file-backed segments move their single host MAP_PRIVATE VMA straight into
		d->bias via mremap, preserving kernel page cache and any COW dirty pages. */
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages;) {
		c64_page *p = vm->pages[i];
		if (p->private_file && !p->direct_borrowed && p->shared_host) {
			size_t j = i + 1;
			while (j < vm->count && vm->pages[j]->number < ap_pages &&
					vm->pages[j]->private_file && !vm->pages[j]->direct_borrowed &&
					vm->pages[j]->number == p->number + (j - i) &&
					vm->pages[j]->permissions == p->permissions &&
					vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE)
				++j;
			install_private_run(vm, i, j);
			i = j;
			continue;
		}
		size_t j = i;
		do {
			c64_page *q = vm->pages[j];
			d->generations[q->number] = q->generation;
			if (d->permissions)
				d->permissions[q->number] =
					c64_direct_perm_bits(q->permissions, c64_page_aliased(q), q->may_bus);
			if (!q->zero_clean && !(q->direct_only && !q->shared_host)) {
				const uint8_t *src = q->shared_host ? q->shared_host : q->data;
				uint8_t *dst = d->alias + q->number * C64_PAGE_SIZE;
				if (q->may_bus) {
					if (!c64_host_bus_copy(dst, src, C64_PAGE_SIZE, src, C64_PAGE_SIZE, false, false))
						memset(dst, 0, C64_PAGE_SIZE);
				} else {
					memcpy(dst, src, C64_PAGE_SIZE);
				}
			}
			++j;
			if (j >= vm->count || vm->pages[j]->number >= ap_pages ||
				vm->pages[j]->number != p->number + j - i ||
				vm->pages[j]->permissions != p->permissions ||
				(vm->pages[j]->private_file && !vm->pages[j]->direct_borrowed &&
				vm->pages[j]->shared_host))
				break;
		} while (true);
		uint64_t addr = p->number * C64_PAGE_SIZE;
		if (mmap((void *)(d->bias + addr), (j - i) * C64_PAGE_SIZE, host_protection(p->permissions),
				MAP_SHARED | MAP_FIXED, fd, (off_t)addr) == MAP_FAILED)
			goto fail;
		i = j;
	}
	d->fd = fd;
	shrink_direct_pages(vm);
	__atomic_store_n(&vm->has_high_va,
					vm->count > 0 && !c64_vm_in_aperture(vm, vm->pages[vm->count - 1]->number),
					__ATOMIC_RELEASE);
	return true;
fail:
	evacuate_all_borrowed_for_close(vm);
	if (fd >= 0)
		close(fd);
	c64_direct_close(vm, false);
	vm->mapping_epoch = saved_epoch;
	return false;
}

static bool can_upgrade_to_mid(const c64_vm *vm) {
	const uint64_t ap_pages = C64_MID_APERTURE_SIZE / C64_PAGE_SIZE;
	for (size_t i = 0; i < vm->count && vm->pages[i]->number < ap_pages; ++i) {
		c64_page *p = vm->pages[i];
		if (!p->private_file && !c64_page_can_promote(p))
			return false;
	}
	return true;
}

void c64_direct_open(c64_vm *vm, c64_va_mode mode) {
	if (mode == C64_VA_AUTO) {
		const char *value = secure_getenv("CRAFT64_TEST_VA");
		static const char *const names[] = {"auto", "exact", "biased", "no-guard", "portable"};
		for (unsigned i = 1; value && i < sizeof(names) / sizeof(*names); ++i)
			if (!strcmp(value, names[i]))
				mode = (c64_va_mode)i;
	}
	if (mode == C64_VA_PORTABLE || sysconf(_SC_PAGESIZE) != C64_PAGE_SIZE)
		return;
	if (vm->direct.mapping) {
		if (current_aperture_tier(&vm->direct) == C64_AP_STD && !vm->mid_aperture_tried &&
			desired_aperture_tier(vm) == C64_AP_MID) {
			vm->mid_aperture_tried = true;
			if (can_upgrade_to_mid(vm)) {
				c64_direct_close(vm, true);
				if (!open_aperture(vm, mode, C64_AP_MID))
					(void)open_aperture(vm, mode, C64_AP_STD);
			}
		}
		return;
	}
	unsigned tier = desired_aperture_tier(vm);
	if (tier == C64_AP_WIDE && open_aperture(vm, mode, C64_AP_WIDE))
		return;
	if (tier == C64_AP_MID) {
		vm->mid_aperture_tried = true;
		if (open_aperture(vm, mode, C64_AP_MID))
			return;
	}
	(void)open_aperture(vm, mode, C64_AP_STD);
}

/* Reuse old_vm's Direct-VA aperture, memfd, alias, generations and permissions
	in new_vm across in-process execve(), avoiding 64 GiB/32 GiB munmap+mmap
	and memfd_create churn on every exec. */
static bool page_reusable(const c64_page *old_p, const c64_page *new_p) {
	return old_p && new_p && !new_p->zero_clean && !old_p->shared_host && !c64_page_aliased(old_p) &&
			!new_p->shared_host && !c64_page_aliased(new_p);
}

/* Transfer an existing direct-VA aperture to a freshly mapped VM during
	in-place execve, avoiding full 64 GiB munmap/mmap and memfd_create churn
	and skipping hole-punch / remapping for overlapping ELF/loader pages. */
bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm) {
	if (!old_vm || !new_vm || !old_vm->direct.mapping || old_vm->direct.fd < 0 ||
		!old_vm->direct.alias || !old_vm->direct.generations || !old_vm->direct.permissions ||
		new_vm->direct.mapping)
		return false;
	if (current_aperture_tier(&old_vm->direct) != desired_aperture_tier(new_vm))
		return false;
	if (!(old_vm->direct.flags & C64_BIASED) && new_vm->count &&
		new_vm->pages[0]->number < HEAD / C64_PAGE_SIZE)
		return false;
	const uint64_t ap_pages = c64_vm_aperture_pages(old_vm);
	for (size_t i = 0; i < new_vm->count && new_vm->pages[i]->number < ap_pages; ++i) {
		c64_page *p = new_vm->pages[i];
		if (!p->private_file && !c64_page_can_promote(p))
			return false;
	}
	c64_direct_va *d = &old_vm->direct;
	size_t ni = 0;
	for (size_t i = 0; i < old_vm->count && old_vm->pages[i]->number < ap_pages;) {
		c64_page *p = old_vm->pages[i];
		while (ni < new_vm->count && new_vm->pages[ni]->number < p->number)
			++ni;
		if (ni < new_vm->count && new_vm->pages[ni]->number == p->number &&
			page_reusable(p, new_vm->pages[ni])) {
			++i;
			continue;
		}
		size_t j = i + 1;
		while (j < old_vm->count && old_vm->pages[j]->number < ap_pages &&
				old_vm->pages[j]->number == p->number + (j - i)) {
			while (ni < new_vm->count && new_vm->pages[ni]->number < old_vm->pages[j]->number)
				++ni;
			if (ni < new_vm->count && new_vm->pages[ni]->number == old_vm->pages[j]->number &&
				page_reusable(old_vm->pages[j], new_vm->pages[ni]))
				break;
			++j;
		}
		uint64_t addr = p->number * C64_PAGE_SIZE;
		size_t pages = j - i;
		size_t bytes = pages * C64_PAGE_SIZE;
		if (mmap((void *)(d->bias + addr), bytes, PROT_NONE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
			return false;
		if (fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)addr,
						(off_t)bytes) != 0)
			memset(d->alias + addr, 0, bytes);
		memset(d->generations + p->number, 0, pages * sizeof(*d->generations));
		memset(d->permissions + p->number, 0, pages);
		i = j;
	}
	new_vm->direct = *d;
	*d = (c64_direct_va){0};
	c64_direct_va *nd = &new_vm->direct;
	for (size_t i = 0; i < new_vm->count && new_vm->pages[i]->number < ap_pages;) {
		c64_page *p = new_vm->pages[i];
		if (p->private_file && !p->direct_borrowed && p->shared_host) {
			size_t j = i + 1;
			while (j < new_vm->count && new_vm->pages[j]->number < ap_pages &&
					new_vm->pages[j]->private_file && !new_vm->pages[j]->direct_borrowed &&
					new_vm->pages[j]->number == p->number + (j - i) &&
					new_vm->pages[j]->permissions == p->permissions &&
					new_vm->pages[j]->shared_host == p->shared_host + (j - i) * C64_PAGE_SIZE)
				++j;
			install_private_run(new_vm, i, j);
			i = j;
			continue;
		}
		int want_prot = host_protection(p->permissions);
		uint8_t prev0 = nd->permissions[p->number];
		bool need_mmap = !prev0 || (prev0 & C64_PERM_MAY_BUS) || host_protection(prev0) != want_prot;
		size_t j = i;
		do {
			c64_page *q = new_vm->pages[j];
			uint8_t prev = nd->permissions[q->number];
			nd->generations[q->number] = q->generation;
			nd->permissions[q->number] =
				c64_direct_perm_bits(q->permissions, c64_page_aliased(q), q->may_bus);
			if (!q->zero_clean) {
				const uint8_t *src =
					q->shared_host ? q->shared_host : (q->direct_only ? c64_zero_page : q->data);
				uint8_t *dst = nd->alias + q->number * C64_PAGE_SIZE;
				if (!(prev && !(prev & (C64_PERM_WRITE | C64_PERM_MAY_BUS)) &&
					!(q->permissions & C64_PERM_WRITE) && !q->may_bus &&
					memcmp(dst, src, C64_PAGE_SIZE) == 0))
					memcpy(dst, src, C64_PAGE_SIZE);
			}
			++j;
			if (j >= new_vm->count || new_vm->pages[j]->number >= ap_pages ||
				new_vm->pages[j]->number != p->number + j - i ||
				host_protection(new_vm->pages[j]->permissions) != want_prot ||
				(new_vm->pages[j]->private_file && !new_vm->pages[j]->direct_borrowed &&
				new_vm->pages[j]->shared_host))
				break;
			uint8_t next_prev = nd->permissions[new_vm->pages[j]->number];
			bool next_need = !next_prev || (next_prev & C64_PERM_MAY_BUS) ||
							host_protection(next_prev) != want_prot;
			if (next_need != need_mmap)
				break;
		} while (true);
		if (need_mmap) {
			uint64_t addr = p->number * C64_PAGE_SIZE;
			if (mmap((void *)(nd->bias + addr), (j - i) * C64_PAGE_SIZE, want_prot,
					MAP_SHARED | MAP_FIXED, nd->fd, (off_t)addr) == MAP_FAILED) {
				evacuate_all_borrowed_for_close(new_vm);
				c64_direct_close(new_vm, false);
				return false;
			}
		}
		i = j;
	}
	shrink_direct_pages(new_vm);
	return true;
}
#else
bool c64_direct_protect_try(c64_vm *vm, c64_guest_range range, unsigned permissions) {
	(void)vm;
	(void)range;
	(void)permissions;
	return true;
}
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
bool c64_direct_map_private_try(c64_vm *vm, c64_guest_range range, unsigned permissions, int fd,
								uint64_t offset) {
	(void)vm; (void)range; (void)permissions; (void)fd; (void)offset;
	return false;
}
bool c64_direct_evacuate_borrowed(c64_vm *vm, size_t first, size_t end, bool only_pinned) {
	(void)vm; (void)first; (void)end; (void)only_pinned;
	return true;
}
void c64_direct_zero(c64_vm *vm, c64_guest_range range) {
	(void)vm; (void)range;
}
bool c64_direct_fork_child(c64_vm *vm, c64_fork_copy *copy) {
	(void)copy;
	(void)vm;
	return false;
}
bool c64_direct_transfer_exec(c64_vm *old_vm, c64_vm *new_vm) {
	(void)old_vm;
	(void)new_vm;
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
