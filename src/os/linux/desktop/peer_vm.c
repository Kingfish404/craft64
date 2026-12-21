#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#define C64_PEER_VM_MAGIC UINT64_C(0x4336345045455231) /* "C64PEER1" */
#define C64_PEER_VM_MARKER "/memfd:c64-vm-meta"

typedef struct {
	uint64_t magic;
	uint64_t vm_slot_addr;
	uint64_t vm_struct_size;
	uint64_t page_struct_size;
} c64_peer_vm_meta;

typedef struct {
	uint64_t base, len;
} c64_guest_vm_iov;

typedef struct {
	pid_t pid;
	uint64_t meta_va;
	uint64_t vm_slot_addr;
	uint64_t vm_va;
	uint64_t mapping_epoch;
	uint64_t ap_pages;
	uint64_t direct_bias;
	uint64_t direct_perms;
	uint64_t direct_alias;
	uint64_t pages_ptr;
	size_t pages_count;
	bool has_direct;
} c64_peer_vm_entry;

typedef struct {
	pid_t pid;
	uint64_t vm_va;
	uint64_t mapping_epoch;
	uint64_t gpage;
	uint64_t host_page;
	uint8_t perm;
	bool zero_page;
} c64_peer_tlb_entry;

enum { C64_PEER_CACHE_SIZE = 16, C64_PEER_TLB_SIZE = 128 };
static thread_local c64_peer_vm_entry peer_cache[C64_PEER_CACHE_SIZE];
static thread_local unsigned peer_cache_next;
static thread_local c64_peer_tlb_entry peer_tlb[C64_PEER_TLB_SIZE];

void c64_peer_vm_publish(c64_process *p) {
	if (!p || !p->desktop || p->vm_meta)
		return;
	int fd = memfd_create("c64-vm-meta", MFD_CLOEXEC);
	if (fd < 0)
		return;
	if (ftruncate(fd, (off_t)C64_PAGE_SIZE) != 0) {
		close(fd);
		return;
	}
	void *mem = mmap(nullptr, C64_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	close(fd);
	if (mem == MAP_FAILED)
		return;
	c64_peer_vm_meta *meta = mem;
	meta->vm_slot_addr = (uintptr_t)&p->vm;
	meta->vm_struct_size = sizeof(c64_vm);
	meta->page_struct_size = sizeof(c64_page);
	__atomic_store_n(&meta->magic, C64_PEER_VM_MAGIC, __ATOMIC_RELEASE);
	p->vm_meta = mem;
}

void c64_peer_vm_destroy(c64_process *p) {
	if (!p || !p->vm_meta)
		return;
	c64_peer_vm_meta *meta = p->vm_meta;
	__atomic_store_n(&meta->magic, 0u, __ATOMIC_RELEASE);
	(void)munmap(p->vm_meta, C64_PAGE_SIZE);
	p->vm_meta = nullptr;
}

static bool host_peer_read(pid_t pid, uint64_t remote_va, void *dst, size_t len, int *err_out) {
	struct iovec local = {.iov_base = dst, .iov_len = len};
	struct iovec remote = {.iov_base = (void *)(uintptr_t)remote_va, .iov_len = len};
	ssize_t n = process_vm_readv(pid, &local, 1, &remote, 1, 0);
	if (n == (ssize_t)len)
		return true;
	if (err_out)
		*err_out = n < 0 ? errno : EFAULT;
	return false;
}

static bool host_peer_write(pid_t pid, uint64_t remote_va, const void *src, size_t len,
							int *err_out) {
	struct iovec local = {.iov_base = (void *)(uintptr_t)src, .iov_len = len};
	struct iovec remote = {.iov_base = (void *)(uintptr_t)remote_va, .iov_len = len};
	ssize_t n = process_vm_writev(pid, &local, 1, &remote, 1, 0);
	if (n == (ssize_t)len)
		return true;
	if (err_out)
		*err_out = n < 0 ? errno : EFAULT;
	return false;
}

static c64_peer_vm_entry *peer_cache_find(pid_t pid) {
	for (unsigned i = 0; i < C64_PEER_CACHE_SIZE; ++i) {
		if (peer_cache[i].pid == pid)
			return &peer_cache[i];
	}
	return nullptr;
}

static c64_peer_vm_entry *peer_cache_alloc(pid_t pid) {
	c64_peer_vm_entry *e = peer_cache_find(pid);
	if (e)
		return e;
	e = &peer_cache[peer_cache_next % C64_PEER_CACHE_SIZE];
	++peer_cache_next;
	memset(e, 0, sizeof(*e));
	e->pid = pid;
	return e;
}

static void peer_cache_drop(pid_t pid) {
	for (unsigned i = 0; i < C64_PEER_CACHE_SIZE; ++i) {
		if (peer_cache[i].pid == pid)
			memset(&peer_cache[i], 0, sizeof(peer_cache[i]));
	}
}

static int find_peer_meta_va(pid_t pid, uint64_t *out_va) {
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
	FILE *f = fopen(path, "r");
	if (!f) {
		if (errno == ENOENT)
			return -ESRCH;
		if (errno == EACCES || errno == EPERM)
			return -EPERM;
		return -errno;
	}
	char line[512];
	uint64_t found = 0;
	while (fgets(line, (int)sizeof(line), f)) {
		if (!strstr(line, C64_PEER_VM_MARKER))
			continue;
		char *end = nullptr;
		unsigned long long start = strtoull(line, &end, 16);
		if (end && *end == '-' && start != 0) {
			found = (uint64_t)start;
			break;
		}
	}
	fclose(f);
	if (!found)
		return -ENOSYS;
	*out_va = found;
	return 0;
}

static void populate_entry_from_vm(c64_peer_vm_entry *e, uint64_t vm_va, const c64_vm *rvm) {
	e->vm_va = vm_va;
	e->mapping_epoch = rvm->mapping_epoch;
	e->ap_pages = c64_aperture_from_flags(rvm->direct.flags) / C64_PAGE_SIZE;
	e->direct_bias = (uint64_t)rvm->direct.bias;
	e->direct_perms = (uintptr_t)rvm->direct.permissions;
	e->direct_alias = (uintptr_t)rvm->direct.alias;
	e->has_direct = rvm->direct.mapping && rvm->direct.permissions;
	e->pages_ptr = (uintptr_t)rvm->pages;
	e->pages_count = rvm->count;
}

static int acquire_peer_vm(pid_t pid, bool force_refresh, c64_peer_vm_entry *out) {
	c64_peer_vm_entry *cached = peer_cache_find(pid);
	if (cached && cached->vm_va && cached->vm_slot_addr && !force_refresh) {
		uint64_t cur_vm_va = 0, cur_epoch = 0;
		struct iovec liov[2] = {
			{.iov_base = &cur_vm_va, .iov_len = sizeof(cur_vm_va)},
			{.iov_base = &cur_epoch, .iov_len = sizeof(cur_epoch)},
		};
		struct iovec riov[2] = {
			{.iov_base = (void *)(uintptr_t)cached->vm_slot_addr, .iov_len = sizeof(cur_vm_va)},
			{.iov_base = (void *)(uintptr_t)(cached->vm_va + offsetof(c64_vm, mapping_epoch)),
				.iov_len = sizeof(cur_epoch)},
		};
		ssize_t n = process_vm_readv(pid, liov, 2, riov, 2, 0);
		if (n == (ssize_t)(sizeof(cur_vm_va) + sizeof(cur_epoch)) &&
			cur_vm_va == cached->vm_va) {
			if (cur_epoch == cached->mapping_epoch) {
				*out = *cached;
				return 0;
			}
			c64_vm rvm = {0};
			int err = 0;
			if (host_peer_read(pid, cur_vm_va, &rvm, sizeof(rvm), &err)) {
				populate_entry_from_vm(cached, cur_vm_va, &rvm);
				*out = *cached;
				return 0;
			}
			if (err == ESRCH || err == EPERM) {
				peer_cache_drop(pid);
				return -err;
			}
		} else if (n < 0 && (errno == ESRCH || errno == EPERM)) {
			int err = errno;
			peer_cache_drop(pid);
			return -err;
		}
	}

	uint64_t meta_va = cached ? cached->meta_va : 0;
	for (unsigned attempt = 0; attempt < 2u; ++attempt) {
		if (!meta_va) {
			int rc = find_peer_meta_va(pid, &meta_va);
			if (rc < 0)
				return rc;
		}
		c64_peer_vm_meta meta = {0};
		int err = 0;
		if (!host_peer_read(pid, meta_va, &meta, sizeof(meta), &err)) {
			peer_cache_drop(pid);
			if (err == ESRCH || err == EPERM)
				return -err;
			meta_va = 0;
			continue;
		}
		if (meta.magic != C64_PEER_VM_MAGIC || meta.vm_struct_size != sizeof(c64_vm) ||
			meta.page_struct_size != sizeof(c64_page) || !meta.vm_slot_addr) {
			peer_cache_drop(pid);
			meta_va = 0;
			continue;
		}
		uint64_t vm_va = 0;
		if (!host_peer_read(pid, meta.vm_slot_addr, &vm_va, sizeof(vm_va), &err)) {
			if (err == ESRCH || err == EPERM)
				return -err;
			return -EFAULT;
		}
		if (!vm_va)
			return -EFAULT;
		c64_vm rvm = {0};
		if (!host_peer_read(pid, vm_va, &rvm, sizeof(rvm), &err)) {
			if (err == ESRCH || err == EPERM)
				return -err;
			return -EFAULT;
		}
		c64_peer_vm_entry *e = peer_cache_alloc(pid);
		e->meta_va = meta_va;
		e->vm_slot_addr = meta.vm_slot_addr;
		populate_entry_from_vm(e, vm_va, &rvm);
		*out = *e;
		return 0;
	}
	return -ENOSYS;
}

static unsigned peer_tlb_slot(pid_t pid, uint64_t gpage) {
	uint32_t h = ((uint32_t)pid * UINT32_C(2654435761)) ^ (uint32_t)gpage ^
				(uint32_t)(gpage >> 16);
	return h & (C64_PEER_TLB_SIZE - 1u);
}

/* Resolve a single guest page in a remote craft64 VM to its host address (or
	zero_page_out = true for a readable unmaterialized zero page). */
static int resolve_peer_page(pid_t pid, const c64_peer_vm_entry *ve, uint64_t gpage, bool is_write,
							uint64_t *host_page_out, bool *zero_page_out) {
	*host_page_out = 0;
	*zero_page_out = false;
	uint8_t want = (uint8_t)(is_write ? C64_PERM_WRITE : C64_PERM_READ);

	unsigned slot = peer_tlb_slot(pid, gpage);
	const c64_peer_tlb_entry *te = &peer_tlb[slot];
	if (te->pid == pid && te->vm_va == ve->vm_va && te->mapping_epoch == ve->mapping_epoch &&
		te->gpage == gpage) {
		if ((te->perm & want) == want && !(te->zero_page && is_write)) {
			*host_page_out = te->host_page;
			*zero_page_out = te->zero_page;
			return 0;
		}
	}

	if (ve->has_direct && gpage < ve->ap_pages) {
		uint8_t dperm = 0;
		int err = 0;
		if (host_peer_read(pid, ve->direct_perms + gpage, &dperm, 1, &err)) {
			if ((dperm & want) == want) {
				uint64_t hpage = ve->direct_bias + gpage * C64_PAGE_SIZE;
				peer_tlb[slot] = (c64_peer_tlb_entry){
					.pid = pid,
					.vm_va = ve->vm_va,
					.mapping_epoch = ve->mapping_epoch,
					.gpage = gpage,
					.host_page = hpage,
					.perm = (uint8_t)(dperm & (C64_PERM_READ | C64_PERM_WRITE)),
					.zero_page = false,
				};
				*host_page_out = hpage;
				return 0;
			}
		} else if (err == ESRCH || err == EPERM) {
			return -err;
		}
	}

	if (!ve->pages_ptr || !ve->pages_count)
		return -EFAULT;
	size_t lo = 0, hi = ve->pages_count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2u;
		uint64_t pptr = 0;
		int err = 0;
		if (!host_peer_read(pid, ve->pages_ptr + mid * sizeof(c64_page *), &pptr, sizeof(pptr),
							&err))
			return (err == ESRCH || err == EPERM) ? -err : -EFAULT;
		if (!pptr)
			return -EFAULT;
		uint64_t pnum = 0;
		if (!host_peer_read(pid, pptr + offsetof(c64_page, number), &pnum, sizeof(pnum), &err))
			return (err == ESRCH || err == EPERM) ? -err : -EFAULT;
		if (pnum < gpage) {
			lo = mid + 1u;
		} else if (pnum > gpage) {
			hi = mid;
		} else {
			c64_page hdr = {0};
			if (!host_peer_read(pid, pptr, &hdr, sizeof(hdr), &err))
				return (err == ESRCH || err == EPERM) ? -err : -EFAULT;
			if ((hdr.permissions & want) != want)
				return -EFAULT;
			uint64_t hpage = 0;
			bool zpage = false;
			if (hdr.shared_host) {
				hpage = (uintptr_t)hdr.shared_host;
			} else if (hdr.direct_only) {
				if (ve->direct_alias && gpage < ve->ap_pages) {
					hpage = ve->direct_alias + gpage * C64_PAGE_SIZE;
				} else if (!is_write) {
					zpage = true;
				} else {
					return -EFAULT;
				}
			} else if (ve->direct_alias && gpage < ve->ap_pages) {
				hpage = ve->direct_alias + gpage * C64_PAGE_SIZE;
			} else {
				hpage = pptr + offsetof(c64_page, data);
			}
			peer_tlb[slot] = (c64_peer_tlb_entry){
				.pid = pid,
				.vm_va = ve->vm_va,
				.mapping_epoch = ve->mapping_epoch,
				.gpage = gpage,
				.host_page = hpage,
				.perm = (uint8_t)(hdr.permissions & (C64_PERM_READ | C64_PERM_WRITE)),
				.zero_page = zpage,
			};
			*host_page_out = hpage;
			*zero_page_out = zpage;
			return 0;
		}
	}
	return -EFAULT;
}

int64_t c64_desktop_peer_vm_rw(c64_process *p, pid_t target_pid, uint64_t liov_va,
								uint64_t liov_cnt, uint64_t riov_va, uint64_t riov_cnt,
								bool is_write) {
	if (liov_cnt == 0 || riov_cnt == 0)
		return 0;
	c64_peer_vm_entry ve = {0};
	int rc_meta = acquire_peer_vm(target_pid, false, &ve);
	if (rc_meta < 0)
		return rc_meta;

	size_t lcnt = (size_t)liov_cnt, rcnt = (size_t)riov_cnt;
	c64_guest_vm_iov *liov = malloc(lcnt * sizeof(*liov));
	c64_guest_vm_iov *riov = malloc(rcnt * sizeof(*riov));
	if (!liov || !riov) {
		free(liov);
		free(riov);
		return -ENOMEM;
	}
	int64_t total = 0;
	if (!c64_desktop_read(p, liov_va, liov, lcnt * sizeof(*liov)) ||
		!c64_desktop_read(p, riov_va, riov, rcnt * sizeof(*riov))) {
		total = -EFAULT;
		goto done;
	}

	size_t li = 0, ri = 0;
	uint64_t loff = 0, roff = 0;
	uint8_t tmp[C64_PAGE_SIZE];
	uint64_t cached_gpage = UINT64_MAX;
	uint64_t cached_hpage = 0;
	bool cached_zero = false;

	while (li < lcnt && ri < rcnt) {
		if (loff >= liov[li].len) {
			++li;
			loff = 0;
			continue;
		}
		if (roff >= riov[ri].len) {
			++ri;
			roff = 0;
			continue;
		}
		uint64_t raddr = c64_vm_untag(riov[ri].base + roff);
		uint64_t laddr = c64_vm_untag(liov[li].base + loff);
		uint64_t gpage = raddr >> 12;
		uint64_t pgoff = raddr & (C64_PAGE_SIZE - 1u);
		uint64_t step = C64_PAGE_SIZE - pgoff;
		uint64_t lrem = liov[li].len - loff;
		uint64_t rrem = riov[ri].len - roff;
		if (lrem < step)
			step = lrem;
		if (rrem < step)
			step = rrem;

		if (gpage != cached_gpage) {
			int rrc = resolve_peer_page(target_pid, &ve, gpage, is_write, &cached_hpage,
										&cached_zero);
			if (rrc == -EFAULT && acquire_peer_vm(target_pid, true, &ve) == 0) {
				rrc = resolve_peer_page(target_pid, &ve, gpage, is_write, &cached_hpage,
										&cached_zero);
			}
			if (rrc < 0) {
				if (total == 0)
					total = rrc;
				break;
			}
			cached_gpage = gpage;
		}

		if (is_write) {
			if (!c64_desktop_read(p, laddr, tmp, (size_t)step)) {
				if (total == 0)
					total = -EFAULT;
				break;
			}
			int err = 0;
			if (!host_peer_write(target_pid, cached_hpage + pgoff, tmp, (size_t)step, &err)) {
				if (total == 0)
					total = -err;
				break;
			}
		} else {
			if (cached_zero) {
				memset(tmp, 0, (size_t)step);
			} else {
				int err = 0;
				if (!host_peer_read(target_pid, cached_hpage + pgoff, tmp, (size_t)step, &err)) {
					if (total == 0)
						total = -err;
					break;
				}
			}
			if (c64_copyout(p, laddr, tmp, (size_t)step)) {
				if (total == 0)
					total = -EFAULT;
				break;
			}
		}
		total += (int64_t)step;
		loff += step;
		roff += step;
	}

done:
	free(liov);
	free(riov);
	return total;
}
#endif
