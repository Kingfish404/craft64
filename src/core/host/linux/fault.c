#define _GNU_SOURCE
#include "core/host/linux/fault.h"
#include <errno.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <threads.h>

#ifdef __linux__

/* ThreadSanitizer's signal wrapper does not preserve SA_NODEFER across
	siglongjmp without savemask=1; production builds use savemask=0 + SA_NODEFER
	so c64_host_bus_* stays syscall-free on the hot path. */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define C64_BUS_SAVEMASK 1
#endif
#endif
#ifndef C64_BUS_SAVEMASK
#ifdef __SANITIZE_THREAD__
#define C64_BUS_SAVEMASK 1
#else
#define C64_BUS_SAVEMASK 0
#endif
#endif

typedef struct c64_bus_guard {
	sigjmp_buf env;
	uintptr_t lo, hi;
	uintptr_t lo2, hi2;
	struct c64_bus_guard *prev;
} c64_bus_guard;

static once_flag bus_once = ONCE_FLAG_INIT;
static struct sigaction previous_bus;
static _Atomic bool bus_installed;
static _Atomic(c64_host_bus_hook) bus_hook;
static thread_local c64_bus_guard *volatile active_guard;

static void bus_handler(int sig, siginfo_t *info, void *opaque) {
	int saved_errno = errno;
	c64_bus_guard *g = active_guard;
	if (g && sig == SIGBUS && info && info->si_code == BUS_ADRERR) {
		uintptr_t addr = (uintptr_t)info->si_addr;
		if ((addr >= g->lo && addr < g->hi) || (addr >= g->lo2 && addr < g->hi2)) {
			active_guard = g->prev;
			errno = saved_errno;
			siglongjmp(g->env, 1);
		}
	}
	c64_host_bus_hook hook = atomic_load_explicit(&bus_hook, memory_order_acquire);
	if (hook && hook(sig, info, opaque)) {
		errno = saved_errno;
		return;
	}
	const struct sigaction *old = &previous_bus;
	if (old->sa_handler == SIG_IGN) {
		errno = saved_errno;
		return;
	}
	if (old->sa_handler == SIG_DFL) {
		sigaction(SIGBUS, old, nullptr);
		errno = saved_errno;
		raise(SIGBUS);
		return;
	}
	if (old->sa_flags & SA_SIGINFO)
		old->sa_sigaction(sig, info, opaque);
	else
		old->sa_handler(sig);
	errno = saved_errno;
}

static void install_bus_handler(void) {
	struct sigaction a = {.sa_sigaction = bus_handler, .sa_flags = SA_SIGINFO | SA_NODEFER};
	sigemptyset(&a.sa_mask);
	if (sigaction(SIGBUS, &a, &previous_bus) == 0)
		atomic_store_explicit(&bus_installed, true, memory_order_release);
}

bool c64_host_bus_enable(void) {
	if (atomic_load_explicit(&bus_installed, memory_order_acquire))
		return true;
	call_once(&bus_once, install_bus_handler);
	return atomic_load_explicit(&bus_installed, memory_order_acquire);
}

bool c64_host_bus_register(c64_host_bus_hook hook) {
	if (!c64_host_bus_enable())
		return false;
	atomic_store_explicit(&bus_hook, hook, memory_order_release);
	return true;
}

static void do_guarded_copy(void *dst, const void *src, size_t size, bool atomic_scalar,
							bool write_hazard) {
	if (atomic_scalar && (size == 1 || size == 2 || size == 4 || size == 8)) {
		if (!write_hazard && (((uintptr_t)src & (size - 1u)) == 0)) {
			if (size == 1) {
				uint8_t v = __atomic_load_n((const uint8_t *)src, __ATOMIC_RELAXED);
				memcpy(dst, &v, 1);
			} else if (size == 2) {
				uint16_t v = __atomic_load_n((const uint16_t *)src, __ATOMIC_RELAXED);
				memcpy(dst, &v, 2);
			} else if (size == 4) {
				uint32_t v = __atomic_load_n((const uint32_t *)src, __ATOMIC_RELAXED);
				memcpy(dst, &v, 4);
			} else {
				uint64_t v = __atomic_load_n((const uint64_t *)src, __ATOMIC_RELAXED);
				memcpy(dst, &v, 8);
			}
			return;
		}
		if (write_hazard && (((uintptr_t)dst & (size - 1u)) == 0)) {
			if (size == 1) {
				uint8_t v;
				memcpy(&v, src, 1);
				__atomic_store_n((uint8_t *)dst, v, __ATOMIC_RELAXED);
			} else if (size == 2) {
				uint16_t v;
				memcpy(&v, src, 2);
				__atomic_store_n((uint16_t *)dst, v, __ATOMIC_RELAXED);
			} else if (size == 4) {
				uint32_t v;
				memcpy(&v, src, 4);
				__atomic_store_n((uint32_t *)dst, v, __ATOMIC_RELAXED);
			} else {
				uint64_t v;
				memcpy(&v, src, 8);
				__atomic_store_n((uint64_t *)dst, v, __ATOMIC_RELAXED);
			}
			return;
		}
	}
	memcpy(dst, src, size);
}

bool c64_host_bus_copy(void *dst, const void *src, size_t size, const void *hazard,
						size_t hazard_size, bool atomic_scalar, bool write_hazard) {
	if (!size)
		return true;
	(void)c64_host_bus_enable();
	c64_bus_guard guard;
	guard.lo = (uintptr_t)hazard;
	guard.hi = guard.lo + hazard_size;
	guard.lo2 = 0;
	guard.hi2 = 0;
	guard.prev = active_guard;
	if (sigsetjmp(guard.env, C64_BUS_SAVEMASK) != 0)
		return false;
	active_guard = &guard;
	atomic_signal_fence(memory_order_seq_cst);
	do_guarded_copy(dst, src, size, atomic_scalar, write_hazard);
	atomic_signal_fence(memory_order_seq_cst);
	active_guard = guard.prev;
	return true;
}

bool c64_host_bus_memmove(void *dst, const void *src, size_t size, bool overlap) {
	if (!size)
		return true;
	(void)c64_host_bus_enable();
	c64_bus_guard guard;
	guard.lo = (uintptr_t)dst;
	guard.hi = guard.lo + size;
	guard.lo2 = (uintptr_t)src;
	guard.hi2 = guard.lo2 + size;
	guard.prev = active_guard;
	if (sigsetjmp(guard.env, C64_BUS_SAVEMASK) != 0)
		return false;
	active_guard = &guard;
	atomic_signal_fence(memory_order_seq_cst);
	if (overlap)
		memmove(dst, src, size);
	else
		memcpy(dst, src, size);
	atomic_signal_fence(memory_order_seq_cst);
	active_guard = guard.prev;
	return true;
}

bool c64_host_bus_memset(void *dst, int byte, size_t size) {
	if (!size)
		return true;
	(void)c64_host_bus_enable();
	c64_bus_guard guard;
	guard.lo = (uintptr_t)dst;
	guard.hi = guard.lo + size;
	guard.lo2 = 0;
	guard.hi2 = 0;
	guard.prev = active_guard;
	if (sigsetjmp(guard.env, C64_BUS_SAVEMASK) != 0)
		return false;
	active_guard = &guard;
	atomic_signal_fence(memory_order_seq_cst);
	memset(dst, byte, size);
	atomic_signal_fence(memory_order_seq_cst);
	active_guard = guard.prev;
	return true;
}

bool c64_host_bus_memcmp(const void *a, const void *b, size_t size, int *out) {
	if (!size) {
		*out = 0;
		return true;
	}
	(void)c64_host_bus_enable();
	c64_bus_guard guard;
	guard.lo = (uintptr_t)a;
	guard.hi = guard.lo + size;
	guard.lo2 = (uintptr_t)b;
	guard.hi2 = guard.lo2 + size;
	guard.prev = active_guard;
	if (sigsetjmp(guard.env, C64_BUS_SAVEMASK) != 0)
		return false;
	active_guard = &guard;
	atomic_signal_fence(memory_order_seq_cst);
	int r = memcmp(a, b, size);
	atomic_signal_fence(memory_order_seq_cst);
	active_guard = guard.prev;
	*out = r;
	return true;
}

bool c64_host_bus_probe(const void *hazard) {
	uint8_t tmp = 0;
	return c64_host_bus_copy(&tmp, hazard, 1, hazard, 1, false, false);
}

#else

bool c64_host_bus_enable(void) {
	return false;
}

bool c64_host_bus_register(c64_host_bus_hook hook) {
	(void)hook;
	return false;
}

bool c64_host_bus_copy(void *dst, const void *src, size_t size, const void *hazard,
						size_t hazard_size, bool atomic_scalar, bool write_hazard) {
	(void)hazard;
	(void)hazard_size;
	(void)atomic_scalar;
	(void)write_hazard;
	if (size)
		memcpy(dst, src, size);
	return true;
}

bool c64_host_bus_memmove(void *dst, const void *src, size_t size, bool overlap) {
	if (size) {
		if (overlap)
			memmove(dst, src, size);
		else
			memcpy(dst, src, size);
	}
	return true;
}

bool c64_host_bus_memset(void *dst, int byte, size_t size) {
	if (size)
		memset(dst, byte, size);
	return true;
}

bool c64_host_bus_memcmp(const void *a, const void *b, size_t size, int *out) {
	*out = size ? memcmp(a, b, size) : 0;
	return true;
}

bool c64_host_bus_probe(const void *hazard) {
	(void)hazard;
	return true;
}

#endif
