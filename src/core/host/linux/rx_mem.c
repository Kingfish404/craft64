#define _GNU_SOURCE
#include "core/host/linux/rx_mem.h"
#include <string.h>

#if C64_NATIVE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/cachectl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#ifndef PR_RISCV_SET_ICACHE_FLUSH_CTX
#define PR_RISCV_SET_ICACHE_FLUSH_CTX 71
#endif
#ifndef PR_RISCV_CTX_SW_FENCEI_ON
#define PR_RISCV_CTX_SW_FENCEI_ON 0
#endif
#ifndef PR_RISCV_SCOPE_PER_PROCESS
#define PR_RISCV_SCOPE_PER_PROCESS 0
#endif
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef MFD_HUGETLB
#define MFD_HUGETLB 0x0004u
#endif

static _Atomic bool icache_syscall_blocked;
static _Atomic int icache_syscall_errno;
static int huge_collapse_state;
static unsigned huge_collapse_backoff;
static _Atomic bool hugetlb_blocked;
static pthread_once_t icache_ctx_once = PTHREAD_ONCE_INIT;
static _Atomic int icache_sw_fencei;
static pthread_once_t icache_patch_once = PTHREAD_ONCE_INIT;
static _Atomic int icache_patch_state;

static void rv_icache_ctx_init(void) {
	/* Linux 6.10+ guarantees fence.i on hart switches for tasks with
		PR_RISCV_CTX_SW_FENCEI_ON, allowing thread-private JIT arenas to flush
		via bare userspace fence.i without global SBI IPI shootdowns. */
	int state = prctl(PR_RISCV_SET_ICACHE_FLUSH_CTX, PR_RISCV_CTX_SW_FENCEI_ON,
					PR_RISCV_SCOPE_PER_PROCESS, 0, 0) == 0
					? 1
					: -1;
	__atomic_store_n(&icache_sw_fencei, state, __ATOMIC_RELEASE);
}

static inline void rv_local_icache_barrier(void) {
	/* Drain prior stores and serialize instruction fetch with back-to-back
		fence.i. On some RV64 OoO cores under SMP coherency traffic, a single
		userspace fence.i followed closely by an indirect jump can still fetch
		a stale L1I line; the second fence.i ensures the first completes before
		entering newly published JIT code. */
	__asm__ volatile("fence rw, rw\n\tfence.i\n\tfence.i" ::: "memory");
}

bool c64_icache_syscall_blocked(void) {
	return __atomic_load_n(&icache_syscall_blocked, __ATOMIC_ACQUIRE);
}

int c64_icache_syscall_errno(void) {
	return __atomic_load_n(&icache_syscall_errno, __ATOMIC_ACQUIRE);
}

int c64_icache_flush_global(void *start, void *end) {
	if (!__atomic_load_n(&icache_syscall_blocked, __ATOMIC_RELAXED)) {
		errno = 0;
		int rc = __riscv_flush_icache(start, end, 0);
		if (rc == 0)
			return 0;
		/* glibc's __riscv_flush_icache dispatches to __vdso_flush_icache when
			present, which returns -errno directly without updating errno. */
		int err = errno ? errno : (rc < 0 ? -rc : EPERM);
		if (err != EPERM && err != ENOSYS)
			return -1;
		int expected = 0;
		__atomic_compare_exchange_n(&icache_syscall_errno, &expected, err, false,
									__ATOMIC_RELEASE, __ATOMIC_RELAXED);
		__atomic_store_n(&icache_syscall_blocked, true, __ATOMIC_RELEASE);
	}
	rv_local_icache_barrier();
	return 0;
}

int c64_icache_flush_thread(void) {
	int state = __atomic_load_n(&icache_sw_fencei, __ATOMIC_ACQUIRE);
	if (state == 0) {
		pthread_once(&icache_ctx_once, rv_icache_ctx_init);
		state = __atomic_load_n(&icache_sw_fencei, __ATOMIC_ACQUIRE);
	}
	if (state > 0) {
		rv_local_icache_barrier();
		return 0;
	}
	return c64_icache_flush_global(nullptr, nullptr);
}

bool c64_icache_fast(void) {
	int state = __atomic_load_n(&icache_sw_fencei, __ATOMIC_ACQUIRE);
	if (state == 0) {
		pthread_once(&icache_ctx_once, rv_icache_ctx_init);
		state = __atomic_load_n(&icache_sw_fencei, __ATOMIC_ACQUIRE);
	}
	return state > 0;
}

static void rv_icache_patch_init(void) {
	/* Empirically verify that modifying an already-executed instruction through
		a dual-mapped memfd RW alias becomes visible on the RX alias after both
		thread-local and global icache flushes. Real RV64 hardware always passes;
		user-mode emulators whose sys_riscv_flush_icache / fence.i do not flush
		cached translations across dual-mapped aliases return the stale value and
		must stay on indirect link cells rather than in-place jump patching. */
	int ok = -1;
	long page = sysconf(_SC_PAGESIZE);
	if (page > 0) {
		size_t len = (size_t)page;
		int fd = memfd_create("craft64-icache-probe", MFD_CLOEXEC);
		if (fd >= 0) {
			uint32_t *rx = MAP_FAILED;
			uint32_t *rw = MAP_FAILED;
			if (ftruncate(fd, (off_t)len) == 0) {
				rx = mmap(nullptr, len, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
				if (rx != MAP_FAILED)
					rw = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			}
			close(fd);
			if (rx != MAP_FAILED && rw != MAP_FAILED) {
				typedef uint64_t (*probe_fn)(void);
				probe_fn fn;
				static_assert(sizeof(fn) == sizeof(rx));
				memcpy(&fn, &rx, sizeof(fn));
				/* addi a0, zero, 1; ret */
				__atomic_store_n(&rw[0], UINT32_C(0x00100513), __ATOMIC_RELAXED);
				__atomic_store_n(&rw[1], UINT32_C(0x00008067), __ATOMIC_RELEASE);
				if (c64_icache_flush_global(rx, rx + 2) == 0 &&
					!c64_icache_syscall_blocked() && fn() == 1u) {
					__atomic_store_n(&rw[0], UINT32_C(0x00200513), __ATOMIC_RELEASE);
					if (c64_icache_flush_thread() == 0 && fn() == 2u) {
						__atomic_store_n(&rw[0], UINT32_C(0x00300513), __ATOMIC_RELEASE);
						if (c64_icache_flush_global(nullptr, nullptr) == 0 && fn() == 3u)
							ok = 1;
					}
				}
			}
			if (rw != MAP_FAILED)
				munmap(rw, len);
			if (rx != MAP_FAILED)
				munmap(rx, len);
		}
	}
	__atomic_store_n(&icache_patch_state, ok, __ATOMIC_RELEASE);
}

bool c64_icache_patch_coherent(void) {
	int state = __atomic_load_n(&icache_patch_state, __ATOMIC_ACQUIRE);
	if (state == 0) {
		pthread_once(&icache_patch_once, rv_icache_patch_init);
		state = __atomic_load_n(&icache_patch_state, __ATOMIC_ACQUIRE);
	}
	return state > 0;
}

bool c64_rx_mem_dual_alloc_ex(size_t link_bytes, size_t code_bytes, bool prefer_huge,
							uint8_t **out_base, uint8_t **out_rx, uint8_t **out_rw) {
	const size_t huge_align = 2u << 20;
	size_t total_bytes = link_bytes + code_bytes;
	uint8_t *base = nullptr;
	if (prefer_huge && code_bytes >= huge_align && c64_icache_fast()) {
		size_t alloc_bytes = total_bytes + huge_align;
		uint8_t *raw = mmap(nullptr, alloc_bytes, PROT_READ | PROT_WRITE,
							MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (raw != MAP_FAILED) {
			uintptr_t rx_addr =
				((uintptr_t)(raw + link_bytes) + huge_align - 1u) & ~(huge_align - 1u);
			base = (uint8_t *)(rx_addr - link_bytes);
			size_t head = (size_t)(base - raw);
			size_t tail = (size_t)((raw + alloc_bytes) - (base + total_bytes));
			if (head)
				munmap(raw, head);
			if (tail)
				munmap(base + total_bytes, tail);
		}
	}
	if (!base) {
		base = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (base == MAP_FAILED)
			return false;
	}
	if (prefer_huge && code_bytes >= huge_align && (code_bytes & (huge_align - 1u)) == 0 &&
		((uintptr_t)(base + link_bytes) & (huge_align - 1u)) == 0 && c64_icache_fast() &&
		!__atomic_load_n(&hugetlb_blocked, __ATOMIC_RELAXED)) {
		int hfd = memfd_create("craft64-rx", MFD_CLOEXEC | MFD_HUGETLB);
		if (hfd >= 0) {
			uint8_t *rw = MAP_FAILED;
			if (ftruncate(hfd, (off_t)code_bytes) == 0)
				rw = mmap(nullptr, code_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, hfd, 0);
			if (rw != MAP_FAILED) {
				if (mmap(base + link_bytes, code_bytes, PROT_READ | PROT_EXEC,
						MAP_SHARED | MAP_FIXED, hfd, 0) != MAP_FAILED) {
					close(hfd);
					*out_base = base;
					*out_rx = base + link_bytes;
					*out_rw = rw;
					return true;
				}
				munmap(rw, code_bytes);
			}
			close(hfd);
		} else if (errno == EINVAL || errno == ENOSYS || errno == EPERM) {
			__atomic_store_n(&hugetlb_blocked, true, __ATOMIC_RELAXED);
		}
	}
	int fd = memfd_create("craft64-rx", MFD_CLOEXEC);
	if (fd < 0) {
		munmap(base, total_bytes);
		return false;
	}
	if (ftruncate(fd, (off_t)code_bytes) != 0) {
		close(fd);
		munmap(base, total_bytes);
		return false;
	}
	if (mmap(base + link_bytes, code_bytes, PROT_READ | PROT_EXEC,
			MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
		munmap(base, total_bytes);
		close(fd);
		return false;
	}
	uint8_t *rw = mmap(nullptr, code_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (rw == MAP_FAILED) {
		munmap(base, total_bytes);
		return false;
	}
#ifdef MADV_HUGEPAGE
	if (prefer_huge && code_bytes >= huge_align)
		(void)madvise(base + link_bytes, code_bytes, MADV_HUGEPAGE);
#endif
	*out_base = base;
	*out_rx = base + link_bytes;
	*out_rw = rw;
	return true;
}

bool c64_rx_mem_dual_alloc(size_t link_bytes, size_t code_bytes, uint8_t **out_base,
						uint8_t **out_rx, uint8_t **out_rw) {
	return c64_rx_mem_dual_alloc_ex(link_bytes, code_bytes, true, out_base, out_rx, out_rw);
}

static bool rx_mem_available_for_huge(void) {
	/* Check buddy allocator order-9/order-10 (2 MiB / 4 MiB) free blocks first
		so MADV_COLLAPSE never triggers synchronous direct memory compaction
		stalls when contiguous 2 MiB frames are exhausted. */
	int bfd = open("/proc/buddyinfo", O_RDONLY | O_CLOEXEC);
	if (bfd >= 0) {
		char bbuf[2048];
		ssize_t bn = read(bfd, bbuf, sizeof(bbuf) - 1u);
		close(bfd);
		if (bn > 0) {
			bbuf[bn] = '\0';
			uint64_t huge_blocks = 0;
			const char *line = bbuf;
			while (*line) {
				const char *eol = strchr(line, '\n');
				const char *end = eol ? eol : line + strlen(line);
				const char *z = strstr(line, "zone");
				if (z && z < end) {
					z += 4;
					while (z < end && (*z == ' ' || *z == '\t'))
						++z;
					while (z < end && *z != ' ' && *z != '\t')
						++z;
					unsigned order = 0;
					while (z < end) {
						while (z < end && (*z == ' ' || *z == '\t'))
							++z;
						if (z >= end || *z < '0' || *z > '9')
							break;
						uint64_t val = 0;
						while (z < end && *z >= '0' && *z <= '9')
							val = val * 10u + (uint64_t)(*z++ - '0');
						if (order == 9u)
							huge_blocks += val;
						else if (order >= 10u)
							huge_blocks += val << (order - 9u);
						++order;
					}
				}
				line = eol ? eol + 1 : end;
			}
			if (huge_blocks < 32u)
				return false;
		}
	}
	int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return true;
	char buf[1024];
	ssize_t n = read(fd, buf, sizeof(buf) - 1u);
	close(fd);
	if (n <= 0)
		return true;
	buf[n] = '\0';
	const char *p = strstr(buf, "MemAvailable:");
	if (!p)
		return true;
	p += 13;
	while (*p == ' ' || *p == '\t')
		++p;
	uint64_t avail_kb = 0;
	while (*p >= '0' && *p <= '9')
		avail_kb = avail_kb * 10u + (uint64_t)(*p++ - '0');
	return avail_kb >= (UINT64_C(1024) << 10);
}

bool c64_rx_mem_collapse_huge(void *rx, size_t code_bytes) {
	const size_t huge_align = 2u << 20;
	if (!rx || code_bytes < huge_align || ((uintptr_t)rx & (huge_align - 1u)) != 0 ||
		!c64_icache_fast() || c64_icache_syscall_blocked())
		return false;
	unsigned bo = __atomic_load_n(&huge_collapse_backoff, __ATOMIC_RELAXED);
	if (bo) {
		__atomic_compare_exchange_n(&huge_collapse_backoff, &bo, bo - 1u, true,
									__ATOMIC_RELAXED, __ATOMIC_RELAXED);
		return false;
	}
	int state = __atomic_load_n(&huge_collapse_state, __ATOMIC_RELAXED);
	if (state < 0)
		return false;
	if (state == 0) {
		/* Zero-length madvise(NULL, 0, MADV_COLLAPSE) validates advice support
			without touching any VMA (returns 0 on Linux 6.1+, -EINVAL on older
			kernels). Distinguish unsupported kernels from transient per-VMA
			EINVAL rejections (e.g. SCAN_EXCEED_SHARED_PTE / SCAN_FAIL). */
		if (madvise(nullptr, 0, MADV_COLLAPSE) == 0) {
			state = 1;
		} else {
			int perr = errno;
			state = (perr == EINVAL || perr == ENOSYS || perr == EPERM) ? -1 : 1;
		}
		__atomic_store_n(&huge_collapse_state, state, __ATOMIC_RELAXED);
		if (state < 0)
			return false;
	}
	if (!rx_mem_available_for_huge()) {
		__atomic_store_n(&huge_collapse_backoff, 8u, __ATOMIC_RELAXED);
		return false;
	}
	size_t len = code_bytes & ~(huge_align - 1u);
	if (madvise(rx, len, MADV_COLLAPSE) == 0)
		return true;
	int err = errno;
	if (err == ENOSYS || err == EPERM)
		__atomic_store_n(&huge_collapse_state, -1, __ATOMIC_RELAXED);
	else if (err == ENOMEM || err == EAGAIN || err == EBUSY)
		__atomic_store_n(&huge_collapse_backoff, 16u, __ATOMIC_RELAXED);
	return false;
}

void *c64_rx_mem_map_rw(size_t bytes, bool noreserve) {
	int flags = MAP_PRIVATE | MAP_ANONYMOUS | (noreserve ? MAP_NORESERVE : 0);
	void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, flags, -1, 0);
	return p == MAP_FAILED ? nullptr : p;
}

void c64_rx_mem_unmap(void *p, size_t bytes) {
	if (p)
		munmap(p, bytes);
}

bool c64_rx_mem_protect_rx(void *p, size_t bytes) {
	return mprotect(p, bytes, PROT_READ | PROT_EXEC) == 0;
}

void c64_rx_mem_dontneed(void *p, size_t bytes) {
	if (madvise(p, bytes, MADV_DONTNEED) != 0)
		memset(p, 0, bytes);
}
#else
bool c64_icache_fast(void) {
	return true;
}

bool c64_icache_patch_coherent(void) {
	return false;
}

bool c64_icache_syscall_blocked(void) {
	return true;
}

int c64_icache_syscall_errno(void) {
	return 0;
}

int c64_icache_flush_global(void *start, void *end) {
	(void)start;
	(void)end;
	return -1;
}

int c64_icache_flush_thread(void) {
	return -1;
}

bool c64_rx_mem_dual_alloc_ex(size_t link_bytes, size_t code_bytes, bool prefer_huge,
							uint8_t **out_base, uint8_t **out_rx, uint8_t **out_rw) {
	(void)link_bytes;
	(void)code_bytes;
	(void)prefer_huge;
	(void)out_base;
	(void)out_rx;
	(void)out_rw;
	return false;
}

bool c64_rx_mem_dual_alloc(size_t link_bytes, size_t code_bytes, uint8_t **out_base,
						uint8_t **out_rx, uint8_t **out_rw) {
	return c64_rx_mem_dual_alloc_ex(link_bytes, code_bytes, true, out_base, out_rx, out_rw);
}

bool c64_rx_mem_collapse_huge(void *rx, size_t code_bytes) {
	(void)rx;
	(void)code_bytes;
	return false;
}

void *c64_rx_mem_map_rw(size_t bytes, bool noreserve) {
	(void)bytes;
	(void)noreserve;
	return nullptr;
}

void c64_rx_mem_unmap(void *p, size_t bytes) {
	(void)p;
	(void)bytes;
}

bool c64_rx_mem_protect_rx(void *p, size_t bytes) {
	(void)p;
	(void)bytes;
	return false;
}

void c64_rx_mem_dontneed(void *p, size_t bytes) {
	if (p && bytes)
		memset(p, 0, bytes);
}
#endif
