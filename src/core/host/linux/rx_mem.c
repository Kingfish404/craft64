#define _GNU_SOURCE
#include "core/host/linux/rx_mem.h"
#include <string.h>

#if C64_NATIVE
#include <errno.h>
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

static _Atomic bool icache_syscall_blocked;
static pthread_once_t icache_ctx_once = PTHREAD_ONCE_INIT;
static _Atomic int icache_sw_fencei;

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

int c64_icache_flush_global(void *start, void *end) {
	if (!__atomic_load_n(&icache_syscall_blocked, __ATOMIC_RELAXED)) {
		if (__riscv_flush_icache(start, end, 0) == 0)
			return 0;
		if (errno != EPERM && errno != ENOSYS)
			return -1;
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

bool c64_rx_mem_dual_alloc(size_t link_bytes, size_t code_bytes, uint8_t **out_base,
						uint8_t **out_rx, uint8_t **out_rw) {
	size_t total_bytes = link_bytes + code_bytes;
	int fd = memfd_create("craft64-rx", MFD_CLOEXEC);
	if (fd < 0)
		return false;
	if (ftruncate(fd, (off_t)code_bytes) != 0) {
		close(fd);
		return false;
	}
	uint8_t *base = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (base == MAP_FAILED) {
		close(fd);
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
	if (code_bytes >= (2u << 20))
		(void)madvise(base + link_bytes, code_bytes, MADV_HUGEPAGE);
#endif
	*out_base = base;
	*out_rx = base + link_bytes;
	*out_rw = rw;
	return true;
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

bool c64_icache_syscall_blocked(void) {
	return true;
}

int c64_icache_flush_global(void *start, void *end) {
	(void)start;
	(void)end;
	return -1;
}

int c64_icache_flush_thread(void) {
	return -1;
}

bool c64_rx_mem_dual_alloc(size_t link_bytes, size_t code_bytes, uint8_t **out_base,
						uint8_t **out_rx, uint8_t **out_rw) {
	(void)link_bytes;
	(void)code_bytes;
	(void)out_base;
	(void)out_rx;
	(void)out_rw;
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
