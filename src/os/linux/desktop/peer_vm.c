#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "os/linux/vma.h"
#include "os/format/elf/elf.h"
#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <unistd.h>

#define C64_PEER_VM_MAGIC UINT64_C(0x4336345045455233) /* "C64PEER3" */
#define C64_PEER_VM_MARKER "/memfd:c64-vm-meta"

typedef struct {
	uint64_t magic;
	uint64_t vm_slot_addr;
	uint64_t process_addr;
	uint64_t vm_struct_size;
	uint64_t page_struct_size;
	uint64_t process_struct_size;
	uint64_t vma_struct_size;
	uint64_t backing_struct_size;
	uint64_t sparse_struct_size;
} c64_peer_vm_meta;

typedef struct {
	uint64_t base, len;
} c64_guest_vm_iov;

typedef struct {
	pid_t pid;
	uint64_t meta_va;
	uint64_t vm_slot_addr;
	uint64_t process_addr;
	uint64_t vm_va;
	uint64_t mapping_epoch;
	uint64_t sparse_epoch;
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
	uint64_t sparse_epoch;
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
	meta->process_addr = (uintptr_t)p;
	meta->vm_struct_size = sizeof(c64_vm);
	meta->page_struct_size = sizeof(c64_page);
	meta->process_struct_size = sizeof(c64_process);
	meta->vma_struct_size = sizeof(c64_vma);
	meta->backing_struct_size = sizeof(c64_vma_backing);
	meta->sparse_struct_size = sizeof(c64_sparse_extent);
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
	if (cached && cached->vm_va && cached->vm_slot_addr && cached->process_addr && !force_refresh) {
		uint64_t cur_vm_va = 0, cur_epoch = 0, cur_sparse_epoch = 0;
		struct iovec liov[3] = {
			{.iov_base = &cur_vm_va, .iov_len = sizeof(cur_vm_va)},
			{.iov_base = &cur_epoch, .iov_len = sizeof(cur_epoch)},
			{.iov_base = &cur_sparse_epoch, .iov_len = sizeof(cur_sparse_epoch)},
		};
		struct iovec riov[3] = {
			{.iov_base = (void *)(uintptr_t)cached->vm_slot_addr, .iov_len = sizeof(cur_vm_va)},
			{.iov_base = (void *)(uintptr_t)(cached->vm_va + offsetof(c64_vm, mapping_epoch)),
				.iov_len = sizeof(cur_epoch)},
			{.iov_base = (void *)(uintptr_t)(cached->process_addr +
											offsetof(c64_process, sparse_epoch)),
				.iov_len = sizeof(cur_sparse_epoch)},
		};
		size_t expect = sizeof(cur_vm_va) + sizeof(cur_epoch) + sizeof(cur_sparse_epoch);
		ssize_t n = process_vm_readv(pid, liov, 3, riov, 3, 0);
		if (n == (ssize_t)expect && cur_vm_va == cached->vm_va) {
			cached->sparse_epoch = cur_sparse_epoch;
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
			meta.page_struct_size != sizeof(c64_page) ||
			meta.process_struct_size != sizeof(c64_process) ||
			meta.vma_struct_size != sizeof(c64_vma) ||
			meta.backing_struct_size != sizeof(c64_vma_backing) ||
			meta.sparse_struct_size != sizeof(c64_sparse_extent) || !meta.vm_slot_addr ||
			!meta.process_addr) {
			peer_cache_drop(pid);
			meta_va = 0;
			continue;
		}
		uint64_t vm_va = 0, sparse_ep = 0;
		struct iovec liov[2] = {
			{.iov_base = &vm_va, .iov_len = sizeof(vm_va)},
			{.iov_base = &sparse_ep, .iov_len = sizeof(sparse_ep)},
		};
		struct iovec riov[2] = {
			{.iov_base = (void *)(uintptr_t)meta.vm_slot_addr, .iov_len = sizeof(vm_va)},
			{.iov_base = (void *)(uintptr_t)(meta.process_addr +
											offsetof(c64_process, sparse_epoch)),
				.iov_len = sizeof(sparse_ep)},
		};
		ssize_t rn = process_vm_readv(pid, liov, 2, riov, 2, 0);
		if (rn != (ssize_t)(sizeof(vm_va) + sizeof(sparse_ep))) {
			err = rn < 0 ? errno : EFAULT;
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
		e->process_addr = meta.process_addr;
		e->sparse_epoch = sparse_ep;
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

static int resolve_peer_sparse_page(pid_t pid, c64_peer_vm_entry *ve, uint64_t gpage,
									bool is_write, uint64_t *host_page_out, bool *zero_page_out) {
	if (!ve->process_addr)
		return -EFAULT;
	uint8_t want = (uint8_t)(is_write ? C64_PERM_WRITE : C64_PERM_READ);
	uint64_t gaddr = gpage * C64_PAGE_SIZE;
	for (unsigned attempt = 0; attempt < 6u; ++attempt) {
		uint64_t e1 = 0, e2 = 0, sparse_va = 0;
		size_t cnt = 0;
		struct iovec liov[3] = {
			{.iov_base = &e1, .iov_len = sizeof(e1)},
			{.iov_base = &sparse_va, .iov_len = sizeof(sparse_va)},
			{.iov_base = &cnt, .iov_len = sizeof(cnt)},
		};
		struct iovec riov[3] = {
			{.iov_base = (void *)(uintptr_t)(ve->process_addr +
											offsetof(c64_process, sparse_epoch)),
				.iov_len = sizeof(e1)},
			{.iov_base = (void *)(uintptr_t)(ve->process_addr + offsetof(c64_process, sparse)),
				.iov_len = sizeof(sparse_va)},
			{.iov_base = (void *)(uintptr_t)(ve->process_addr +
											offsetof(c64_process, sparse_count)),
				.iov_len = sizeof(cnt)},
		};
		size_t expect = sizeof(e1) + sizeof(sparse_va) + sizeof(cnt);
		ssize_t n = process_vm_readv(pid, liov, 3, riov, 3, 0);
		if (n != (ssize_t)expect) {
			int err = n < 0 ? errno : EFAULT;
			return (err == ESRCH || err == EPERM) ? -err : -EFAULT;
		}
		if ((e1 & 1u) != 0) {
			sched_yield();
			continue;
		}
		if (!cnt || !sparse_va || cnt > (1u << 20))
			return -EFAULT;
		c64_sparse_extent found = {0};
		bool hit = false;
		if (cnt <= 64u) {
			c64_sparse_extent exts[64];
			int err = 0;
			if (!host_peer_read(pid, sparse_va, exts, cnt * sizeof(*exts), &err)) {
				if (err == ESRCH || err == EPERM)
					return -err;
				sched_yield();
				continue;
			}
			size_t lo = 0, hi = cnt;
			while (lo < hi) {
				size_t mid = lo + (hi - lo) / 2u;
				if (exts[mid].end <= gaddr)
					lo = mid + 1u;
				else
					hi = mid;
			}
			if (lo < cnt && exts[lo].start <= gaddr && gaddr < exts[lo].end) {
				found = exts[lo];
				hit = true;
			}
		} else {
			size_t lo = 0, hi = cnt;
			bool io_retry = false;
			while (lo < hi) {
				size_t mid = lo + (hi - lo) / 2u;
				c64_sparse_extent cur = {0};
				int err = 0;
				if (!host_peer_read(pid, sparse_va + mid * sizeof(cur), &cur, sizeof(cur), &err)) {
					if (err == ESRCH || err == EPERM)
						return -err;
					io_retry = true;
					break;
				}
				if (cur.end <= gaddr) {
					lo = mid + 1u;
				} else if (cur.start > gaddr) {
					hi = mid;
				} else {
					found = cur;
					hit = true;
					break;
				}
			}
			if (io_retry) {
				sched_yield();
				continue;
			}
		}
		int err = 0;
		if (!host_peer_read(pid, ve->process_addr + offsetof(c64_process, sparse_epoch), &e2,
							sizeof(e2), &err))
			return (err == ESRCH || err == EPERM) ? -err : -EFAULT;
		if (e1 != e2) {
			sched_yield();
			continue;
		}
		ve->sparse_epoch = e1;
		if (!hit || found.file || (found.perm & want) != want)
			return -EFAULT;
		uint64_t hpage = 0;
		bool zpage = false;
		if (found.anon_host) {
			hpage = (uintptr_t)found.anon_host + (gaddr - found.start);
		} else if (!is_write) {
			zpage = true;
		} else {
			return -EFAULT;
		}
		unsigned slot = peer_tlb_slot(pid, gpage);
		peer_tlb[slot] = (c64_peer_tlb_entry){
			.pid = pid,
			.vm_va = ve->vm_va,
			.mapping_epoch = ve->mapping_epoch,
			.sparse_epoch = e1,
			.gpage = gpage,
			.host_page = hpage,
			.perm = (uint8_t)(found.perm & (C64_PERM_READ | C64_PERM_WRITE)),
			.zero_page = zpage,
		};
		*host_page_out = hpage;
		*zero_page_out = zpage;
		return 0;
	}
	return -EFAULT;
}

/* Resolve a single guest page in a remote craft64 VM to its host address (or
	zero_page_out = true for a readable unmaterialized zero page). */
static int resolve_peer_page(pid_t pid, c64_peer_vm_entry *ve, uint64_t gpage, bool is_write,
							uint64_t *host_page_out, bool *zero_page_out) {
	*host_page_out = 0;
	*zero_page_out = false;
	uint8_t want = (uint8_t)(is_write ? C64_PERM_WRITE : C64_PERM_READ);

	unsigned slot = peer_tlb_slot(pid, gpage);
	const c64_peer_tlb_entry *te = &peer_tlb[slot];
	if (te->pid == pid && te->vm_va == ve->vm_va && te->mapping_epoch == ve->mapping_epoch &&
		te->sparse_epoch == ve->sparse_epoch && te->gpage == gpage) {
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
					.sparse_epoch = ve->sparse_epoch,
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

	if (ve->pages_ptr && ve->pages_count) {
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
					.sparse_epoch = ve->sparse_epoch,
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
	}
	return resolve_peer_sparse_page(pid, ve, gpage, is_write, host_page_out, zero_page_out);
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

typedef struct {
	uint64_t remote_ptr;
	uint64_t dev, ino;
	bool shared, is_file;
	char path[C64_PATH_LIMIT];
} c64_peer_backing_cache;

static bool host_peer_read_cstr(pid_t pid, uint64_t remote_va, char out[C64_PATH_LIMIT]) {
	out[0] = 0;
	if (!remote_va)
		return false;
	size_t off = 0;
	while (off + 1 < C64_PATH_LIMIT) {
		uint64_t va = remote_va + off;
		size_t pg_rem = C64_PAGE_SIZE - (size_t)(va & (C64_PAGE_SIZE - 1u));
		size_t want = C64_PATH_LIMIT - 1u - off;
		if (pg_rem < want)
			want = pg_rem;
		if (!host_peer_read(pid, va, out + off, want, nullptr)) {
			out[off] = 0;
			return off > 0;
		}
		void *nul = memchr(out + off, 0, want);
		if (nul)
			return true;
		off += want;
	}
	out[C64_PATH_LIMIT - 1u] = 0;
	return true;
}

static const c64_peer_backing_cache *peer_backing_lookup(pid_t pid, uint64_t remote_ptr,
														c64_peer_backing_cache *cache,
														size_t *cache_len, size_t cache_cap) {
	if (!remote_ptr)
		return nullptr;
	for (size_t i = 0; i < *cache_len; ++i) {
		if (cache[i].remote_ptr == remote_ptr)
			return &cache[i];
	}
	c64_vma_backing rb = {0};
	if (!host_peer_read(pid, remote_ptr, &rb, sizeof(rb), nullptr))
		return nullptr;
	size_t slot = *cache_len < cache_cap ? (*cache_len)++ : (cache_cap - 1u);
	c64_peer_backing_cache *dst = &cache[slot];
	memset(dst, 0, sizeof(*dst));
	dst->remote_ptr = remote_ptr;
	dst->dev = rb.dev;
	dst->ino = rb.ino;
	dst->shared = rb.shared;
	dst->is_file = rb.is_file;
	if (rb.path)
		(void)host_peer_read_cstr(pid, (uintptr_t)rb.path, dst->path);
	return dst;
}

static uint64_t peer_vma_resident_kb(pid_t pid, const c64_peer_vm_entry *ve, const c64_vma *v) {
	if (!v->perm || v->end <= v->start)
		return 0;
	uint64_t first_pg = v->start / C64_PAGE_SIZE;
	uint64_t end_pg = v->end / C64_PAGE_SIZE;
	if (!ve->has_direct || !ve->direct_perms || first_pg >= ve->ap_pages)
		return (end_pg - first_pg) * (C64_PAGE_SIZE / 1024u);
	uint64_t direct_end = end_pg < ve->ap_pages ? end_pg : ve->ap_pages;
	uint64_t pages = end_pg > direct_end ? (end_pg - direct_end) : 0;
	uint8_t buf[C64_PAGE_SIZE];
	bool writable = (v->perm & C64_PERM_WRITE) != 0;
	for (uint64_t pg = first_pg; pg < direct_end;) {
		uint64_t chunk = direct_end - pg;
		if (chunk > sizeof(buf))
			chunk = sizeof(buf);
		if (!host_peer_read(pid, ve->direct_perms + pg, buf, (size_t)chunk, nullptr))
			break;
		for (uint64_t k = 0; k < chunk; ++k) {
			uint8_t dp = buf[k];
			if (writable ? ((dp & C64_PERM_WRITE) != 0) : (dp != 0))
				++pages;
		}
		pg += chunk;
	}
	return pages * (C64_PAGE_SIZE / 1024u);
}

bool c64_peer_vma_epoch_matches(pid_t pid, uint64_t expected_epoch) {
	c64_peer_vm_entry *cached = peer_cache_find(pid);
	if (!cached || !cached->process_addr)
		return false;
	uint64_t cur = 0;
	if (!host_peer_read(pid, cached->process_addr + offsetof(c64_process, vma_epoch), &cur,
						sizeof(cur), nullptr))
		return false;
	return (cur & 1u) == 0 && cur == expected_epoch;
}

int c64_peer_maps_fill_fd(pid_t pid, uint8_t kind, int fd, uint64_t *epoch_out) {
	c64_peer_vm_entry ve = {0};
	int rc = acquire_peer_vm(pid, false, &ve);
	if (rc < 0)
		return rc;
	if (!ve.process_addr)
		return -ENOSYS;

	c64_vma *vmas = nullptr;
	size_t vma_count = 0;
	uint64_t brk_val = 0, heap_floor = 0, snap_epoch = 0;
	bool got_snap = false;

	for (unsigned attempt = 0; attempt < 6u; ++attempt) {
		uint64_t e1 = 0, e2 = 0, vmas_va = 0;
		size_t cnt = 0;
		uint64_t p_brk = 0, p_floor = 0;
		struct iovec liov[5] = {
			{.iov_base = &e1, .iov_len = sizeof(e1)},
			{.iov_base = &vmas_va, .iov_len = sizeof(vmas_va)},
			{.iov_base = &cnt, .iov_len = sizeof(cnt)},
			{.iov_base = &p_brk, .iov_len = sizeof(p_brk)},
			{.iov_base = &p_floor, .iov_len = sizeof(p_floor)},
		};
		struct iovec riov[5] = {
			{.iov_base = (void *)(uintptr_t)(ve.process_addr + offsetof(c64_process, vma_epoch)),
				.iov_len = sizeof(e1)},
			{.iov_base = (void *)(uintptr_t)(ve.process_addr + offsetof(c64_process, vmas)),
				.iov_len = sizeof(vmas_va)},
			{.iov_base = (void *)(uintptr_t)(ve.process_addr + offsetof(c64_process, vma_count)),
				.iov_len = sizeof(cnt)},
			{.iov_base = (void *)(uintptr_t)(ve.process_addr + offsetof(c64_process, brk)),
				.iov_len = sizeof(p_brk)},
			{.iov_base = (void *)(uintptr_t)(ve.process_addr + offsetof(c64_process, heap_floor)),
				.iov_len = sizeof(p_floor)},
		};
		size_t expect = sizeof(e1) + sizeof(vmas_va) + sizeof(cnt) + sizeof(p_brk) + sizeof(p_floor);
		ssize_t n = process_vm_readv(pid, liov, 5, riov, 5, 0);
		if (n != (ssize_t)expect) {
			int err = n < 0 ? errno : EFAULT;
			if (err == ESRCH || err == EPERM) {
				peer_cache_drop(pid);
				return -err;
			}
			if (attempt == 0 && acquire_peer_vm(pid, true, &ve) == 0 && ve.process_addr)
				continue;
			return -EFAULT;
		}
		if ((e1 & 1u) != 0) {
			sched_yield();
			continue;
		}
		if (cnt > (1u << 20))
			return -EIO;
		c64_vma *buf = nullptr;
		if (cnt > 0) {
			if (!vmas_va) {
				sched_yield();
				continue;
			}
			buf = malloc(cnt * sizeof(*buf));
			if (!buf)
				return -ENOMEM;
			int err = 0;
			if (!host_peer_read(pid, vmas_va, buf, cnt * sizeof(*buf), &err)) {
				free(buf);
				if (err == ESRCH || err == EPERM) {
					peer_cache_drop(pid);
					return -err;
				}
				sched_yield();
				continue;
			}
		}
		int err = 0;
		if (!host_peer_read(pid, ve.process_addr + offsetof(c64_process, vma_epoch), &e2,
							sizeof(e2), &err)) {
			free(buf);
			if (err == ESRCH || err == EPERM) {
				peer_cache_drop(pid);
				return -err;
			}
			return -EFAULT;
		}
		if (e1 != e2) {
			free(buf);
			sched_yield();
			continue;
		}
		vmas = buf;
		vma_count = cnt;
		brk_val = p_brk;
		heap_floor = p_floor;
		snap_epoch = e1;
		got_snap = true;
		break;
	}
	if (!got_snap)
		return -EAGAIN;

	int dup_fd = dup(fd);
	if (dup_fd < 0) {
		free(vmas);
		return -errno;
	}
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		free(vmas);
		return -ENOMEM;
	}

	enum { C64_PEER_BACKING_CACHE = 64 };
	c64_peer_backing_cache *bcache = calloc(C64_PEER_BACKING_CACHE, sizeof(*bcache));
	size_t bcache_len = 0;
	bool is_smaps = kind == C64_PROC_SMAPS;
	bool is_rollup = kind == C64_PROC_SMAPS_ROLLUP;
	uint64_t total_rss = 0, total_anon = 0, total_shared = 0, total_priv = 0;
	uint64_t lo_addr = vma_count ? vmas[0].start : 0;
	uint64_t hi_addr = vma_count ? vmas[vma_count - 1].end : 0;
	char name[C64_PATH_LIMIT];
	char anon_buf[C64_PATH_LIMIT];

	for (size_t i = 0; i < vma_count; ++i) {
		const c64_vma *v = &vmas[i];
		const c64_peer_backing_cache *b =
			bcache ? peer_backing_lookup(pid, (uintptr_t)v->backing, bcache, &bcache_len,
										C64_PEER_BACKING_CACHE)
				: nullptr;
		bool shared = b && b->shared;
		uint64_t off = b ? v->file_offset : 0;
		unsigned maj = b ? major(b->dev) : 0;
		unsigned min = b ? minor(b->dev) : 0;
		uint64_t ino = b ? b->ino : 0;
		name[0] = 0;
		if (b && b->path[0]) {
			snprintf(name, sizeof(name), "%s", b->path);
		} else if (v->anon_name && host_peer_read_cstr(pid, (uintptr_t)v->anon_name, anon_buf) &&
				anon_buf[0]) {
			if (anon_buf[0] == '[')
				snprintf(name, sizeof(name), "%s", anon_buf);
			else
				snprintf(name, sizeof(name), "[anon:%.4080s]", anon_buf);
		} else if (v->start < brk_val && v->end > heap_floor && v->start >= heap_floor) {
			strcpy(name, "[heap]");
		} else if (v->end == C64_STACK_TOP) {
			strcpy(name, "[stack]");
		} else if (v->start == C64_VDSO_BASE && v->end == C64_VDSO_BASE + C64_PAGE_SIZE) {
			strcpy(name, "[vdso]");
		}

		if (is_smaps || is_rollup) {
			uint64_t size_kb = (v->end - v->start) / 1024u;
			uint64_t rss_kb = peer_vma_resident_kb(pid, &ve, v);
			uint64_t anon_kb = (!b || !b->is_file) && !shared ? rss_kb : 0;
			uint64_t sh_kb = shared ? rss_kb : 0;
			uint64_t pr_kb = shared ? 0 : rss_kb;
			total_rss += rss_kb;
			total_anon += anon_kb;
			total_shared += sh_kb;
			total_priv += pr_kb;
			if (is_rollup)
				continue;
			fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c %08" PRIx64 " %02x:%02x %" PRIu64,
					v->start, v->end, v->perm & C64_PERM_READ ? 'r' : '-',
					v->perm & C64_PERM_WRITE ? 'w' : '-', v->perm & C64_PERM_EXEC ? 'x' : '-',
					shared ? 's' : 'p', off, maj, min, ino);
			if (name[0])
				fprintf(f, "%*s%s\n", 8, "", name);
			else
				fputc('\n', f);
			fprintf(f,
					"Size:           %8" PRIu64 " kB\n"
					"KernelPageSize:        4 kB\n"
					"MMUPageSize:           4 kB\n"
					"Rss:            %8" PRIu64 " kB\n"
					"Pss:            %8" PRIu64 " kB\n"
					"Shared_Clean:   %8" PRIu64 " kB\n"
					"Shared_Dirty:          0 kB\n"
					"Private_Clean:         0 kB\n"
					"Private_Dirty:  %8" PRIu64 " kB\n"
					"Referenced:     %8" PRIu64 " kB\n"
					"Anonymous:      %8" PRIu64 " kB\n"
					"VmFlags:%s%s%s%s%s\n",
					size_kb, rss_kb, rss_kb, sh_kb, pr_kb, rss_kb, anon_kb,
					v->perm & C64_PERM_READ ? " rd" : "", v->perm & C64_PERM_WRITE ? " wr" : "",
					v->perm & C64_PERM_EXEC ? " ex" : "", shared ? " sh" : "",
					v->sealed ? " sl" : "");
		} else {
			fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c %08" PRIx64 " %02x:%02x %" PRIu64,
					v->start, v->end, v->perm & C64_PERM_READ ? 'r' : '-',
					v->perm & C64_PERM_WRITE ? 'w' : '-', v->perm & C64_PERM_EXEC ? 'x' : '-',
					shared ? 's' : 'p', off, maj, min, ino);
			if (name[0])
				fprintf(f, "%*s%s\n", 8, "", name);
			else
				fputc('\n', f);
		}
	}
	if (is_rollup) {
		fprintf(f,
				"%08" PRIx64 "-%08" PRIx64 " ---p 00000000 00:00 0          [rollup]\n"
				"Rss:            %8" PRIu64 " kB\n"
				"Pss:            %8" PRIu64 " kB\n"
				"Pss_Anon:       %8" PRIu64 " kB\n"
				"Pss_File:       %8" PRIu64 " kB\n"
				"Pss_Shmem:      %8" PRIu64 " kB\n"
				"Shared_Clean:   %8" PRIu64 " kB\n"
				"Shared_Dirty:          0 kB\n"
				"Private_Clean:         0 kB\n"
				"Private_Dirty:  %8" PRIu64 " kB\n"
				"Referenced:     %8" PRIu64 " kB\n"
				"Anonymous:      %8" PRIu64 " kB\n",
				lo_addr, hi_addr, total_rss, total_rss, total_anon,
				total_rss >= total_anon + total_shared ? total_rss - total_anon - total_shared : 0,
				total_shared, total_shared, total_priv, total_rss, total_anon);
	}
	free(bcache);
	free(vmas);
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok)
		return -EIO;
	(void)lseek(fd, 0, SEEK_SET);
	if (epoch_out)
		*epoch_out = snap_epoch;
	return 0;
}

int c64_peer_maps_fd(pid_t pid, uint8_t kind, uint64_t *epoch_out) {
	const char *label = kind == C64_PROC_SMAPS_ROLLUP ? "smaps_rollup"
						: kind == C64_PROC_SMAPS      ? "smaps"
													: "maps";
	int fd = memfd_create(label, MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int rc = c64_peer_maps_fill_fd(pid, kind, fd, epoch_out);
	if (rc < 0) {
		close(fd);
		return rc;
	}
	return fd;
}
#endif
