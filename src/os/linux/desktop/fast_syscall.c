#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include "runtime/jit/jit.h"
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#if defined(__riscv) && defined(__has_include)
#if __has_include(<sys/rseq.h>)
#include <sys/rseq.h>
#define C64_HOST_RSEQ 1
#endif
#endif
#endif

#if defined(__riscv) && __riscv_xlen == 64
static inline int64_t raw_syscall0(long nr) {
	register long x_a0 __asm__("a0");
	register long x_a7 __asm__("a7") = nr;
	__asm__ volatile("ecall" : "=r"(x_a0) : "r"(x_a7) : "memory");
	return (int64_t)x_a0;
}

static inline int64_t raw_syscall3(long nr, long a0, long a1, long a2) {
	register long x_a0 __asm__("a0") = a0;
	register long x_a1 __asm__("a1") = a1;
	register long x_a2 __asm__("a2") = a2;
	register long x_a7 __asm__("a7") = nr;
	__asm__ volatile("ecall" : "+r"(x_a0) : "r"(x_a1), "r"(x_a2), "r"(x_a7) : "memory");
	return (int64_t)x_a0;
}
static inline int64_t raw_syscall6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
	register long x_a0 __asm__("a0") = a0;
	register long x_a1 __asm__("a1") = a1;
	register long x_a2 __asm__("a2") = a2;
	register long x_a3 __asm__("a3") = a3;
	register long x_a4 __asm__("a4") = a4;
	register long x_a5 __asm__("a5") = a5;
	register long x_a7 __asm__("a7") = nr;
	__asm__ volatile("ecall"
					: "+r"(x_a0)
					: "r"(x_a1), "r"(x_a2), "r"(x_a3), "r"(x_a4), "r"(x_a5), "r"(x_a7)
					: "memory");
	return (int64_t)x_a0;
}
#endif

static inline int64_t fast_sys_futex(void *u, uint64_t op, uint64_t val, uintptr_t arg3,
									uintptr_t arg4, uint64_t arg5) {
#if defined(__riscv) && __riscv_xlen == 64
	return raw_syscall6(SYS_futex, (long)(uintptr_t)u, (long)op, (long)val, (long)arg3, (long)arg4,
						(long)arg5);
#else
	return c64_host_result(syscall(SYS_futex, u, op, val, arg3, arg4, arg5));
#endif
}

static inline c64_page *fast_futex_page(c64_thread *t, c64_vm *vm, uint64_t addr) {
	uint64_t pgno = addr >> 12;
	unsigned slot = (unsigned)(pgno & 3u);
	if (t->futex_cache_epoch[slot] == vm->mapping_epoch && t->futex_cache_pg[slot] == pgno)
		return t->futex_cache_page[slot];
	c64_page *pg = c64_futex_page(vm, pgno, C64_PERM_READ);
	if (pg) {
		t->futex_cache_epoch[slot] = vm->mapping_epoch;
		t->futex_cache_pg[slot] = pgno;
		t->futex_cache_page[slot] = pg;
		return pg;
	}
	return nullptr;
}

static inline bool fast_rseq_check(c64_thread *t) {
	if (!t->rseq_area)
		return true;
#ifdef C64_HOST_RSEQ
	if (__rseq_size >= 8u) {
		const volatile uint32_t *cp =
			(const volatile uint32_t *)(const void *)((const char *)__builtin_thread_pointer() +
														__rseq_offset +
														offsetof(struct rseq, cpu_id));
		uint32_t id = *cp;
		if (id == t->rseq_cpu)
			return true;
		return c64_rseq_resume(t);
	}
	if ((++t->rseq_tick & 63u) != 0)
		return true;
#endif
	return c64_rseq_resume(t);
}

static inline bool fast_signal_pending(c64_thread *t) {
	uint64_t pend = __atomic_load_n(&t->pending, __ATOMIC_RELAXED) |
					__atomic_load_n(&t->host_pending, __ATOMIC_RELAXED);
	if (!pend)
		return false;
	pend = __atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) |
			__atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE);
	return (pend & ~__atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE)) != 0;
}

void c64_fast_yield_check(c64_process *p, c64_thread *t, c64_engine *e) {
	if (!fast_rseq_check(t) || fast_signal_pending(t) ||
		__atomic_load_n(&p->exited, __ATOMIC_RELAXED))
		e->fast_syscall_yield = true;
}


/* Handle high-frequency non-blocking and blocking syscalls directly inside
	c64_jit_dispatch, avoiding run_thread exit, c64_desktop_syscall dispatch,
	rseq refresh, and redundant gate/VM lock acquisitions. */
static bool fast_syscall_body(c64_thread *t, c64_process *p, c64_engine *e, uint64_t *a, uint64_t nr) {
	c64_vm *vm = p->vm;
	switch (nr) {
	case 113: /* clock_gettime */
	case 114: /* clock_getres */ {
		if (p->services.clock || (int32_t)a[0] < 0)
			return false;
		struct timespec ts;
		int rc = nr == 113 ? clock_gettime((clockid_t)a[0], &ts) : clock_getres((clockid_t)a[0], &ts);
		if (rc < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		if (nr == 114 && !a[1]) {
			a[0] = 0;
			return true;
		}
		void *dst = c64_fast_direct_ptr(vm, a[1], sizeof(ts), true);
		if (!dst)
			return false;
		memcpy(dst, &ts, sizeof(ts));
		a[0] = 0;
		return true;
	}
	case 169: /* gettimeofday */ {
		if (a[1] || p->services.clock)
			return false;
		struct timeval tv;
		if (gettimeofday(&tv, nullptr) < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		if (a[0]) {
			void *dst = c64_fast_direct_ptr(vm, a[0], sizeof(tv), true);
			if (!dst)
				return false;
			memcpy(dst, &tv, sizeof(tv));
		}
		a[0] = 0;
		return true;
	}
	case 178: /* gettid */
		a[0] = (uint64_t)(int64_t)t->tid;
		return true;
	case 172: /* getpid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_getpid);
#else
		a[0] = (uint64_t)(int64_t)getpid();
#endif
		return true;
	case 173: /* getppid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_getppid);
#else
		a[0] = (uint64_t)(int64_t)getppid();
#endif
		return true;
	case 174: /* getuid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_getuid);
#else
		a[0] = (uint64_t)getuid();
#endif
		return true;
	case 175: /* geteuid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_geteuid);
#else
		a[0] = (uint64_t)geteuid();
#endif
		return true;
	case 176: /* getgid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_getgid);
#else
		a[0] = (uint64_t)getgid();
#endif
		return true;
	case 177: /* getegid */
#if defined(__riscv) && __riscv_xlen == 64
		a[0] = (uint64_t)raw_syscall0(SYS_getegid);
#else
		a[0] = (uint64_t)getegid();
#endif
		return true;
	case 124: /* sched_yield */
		a[0] = (uint64_t)c64_host_result(sched_yield());
		return true;
	case 98: /* futex (O(1) wake/requeue/wake_op/EAGAIN + in-dispatch blocking wait) */ {
		int cmd = (int)a[1] & FUTEX_CMD_MASK;
		if (a[0] & 3u)
			return false;
		if (cmd != FUTEX_WAKE && cmd != FUTEX_WAKE_BITSET &&
			cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET &&
			cmd != FUTEX_CMP_REQUEUE && cmd != FUTEX_WAKE_OP)
			return false;
		if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
			if (vm->direct.mapping && vm->direct.permissions && a[0] < c64_vm_aperture(vm) &&
				(vm->direct.permissions[a[0] >> 12] & C64_PERM_READ)) {
				const uint32_t *du = (const uint32_t *)(vm->direct.bias + a[0]);
				if (__atomic_load_n(du, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
					a[0] = (uint64_t)(int64_t)-EAGAIN;
					return true;
				}
			} else {
				uint64_t hslot = a[0] >> C64_HI_WIN_SHIFT;
				uint8_t *whost = nullptr;
				const uint8_t *wperm = nullptr;
				if (c64_hi_win_lookup_slot(vm, hslot, &whost, &wperm)) {
					uint64_t hoff = a[0] - (hslot << C64_HI_WIN_SHIFT);
					if ((wperm[hoff >> 12] & C64_PERM_READ) &&
						__atomic_load_n((const uint32_t *)(const void *)(whost + hoff),
										__ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
						a[0] = (uint64_t)(int64_t)-EAGAIN;
						return true;
					}
				}
			}
		}
		c64_page *pg = fast_futex_page(t, vm, a[0]);
		if (!pg)
			return false;
		void *u = c64_page_data(vm, pg) + (a[0] % C64_PAGE_SIZE);
		if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
			a[0] = (uint64_t)fast_sys_futex(u, a[1], a[2], (uintptr_t)a[3], 0, a[5]);
			return true;
		}
		if (cmd == FUTEX_CMP_REQUEUE || cmd == FUTEX_WAKE_OP) {
			if (a[4] & 3u)
				return false;
			unsigned perm = cmd == FUTEX_WAKE_OP ? C64_PERM_WRITE : C64_PERM_READ;
			c64_page *pg2 = c64_futex_page(vm, a[4] >> 12, perm);
			if (!pg2)
				return false;
			void *u2 = c64_page_data(vm, pg2) + (a[4] % C64_PAGE_SIZE);
			a[0] = (uint64_t)fast_sys_futex(u, a[1], a[2], (uintptr_t)a[3], (uintptr_t)u2, a[5]);
			return true;
		}
		if (__atomic_load_n((const uint32_t *)u, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
			a[0] = (uint64_t)(int64_t)-EAGAIN;
			return true;
		}
		struct timespec ts, deadline = {0};
		bool has_rel_timeout = false;
		if (a[3]) {
			void *tptr = c64_fast_direct_ptr(vm, a[3], sizeof(ts), false);
			if (!tptr)
				return false;
			memcpy(&ts, tptr, sizeof(ts));
			if (cmd == FUTEX_WAIT) {
				if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
					a[0] = (uint64_t)(int64_t)-EINVAL;
					return true;
				}
				struct timespec now;
				if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
					deadline.tv_sec = now.tv_sec + ts.tv_sec + (now.tv_nsec + ts.tv_nsec) / 1000000000L;
					deadline.tv_nsec = (now.tv_nsec + ts.tv_nsec) % 1000000000L;
					has_rel_timeout = true;
				}
			}
		}
		int64_t rc = 0;
		for (;;) {
			bool had_direct = vm->direct.mapping != nullptr;
			bool was_borrowed = __atomic_load_n(&pg->direct_borrowed, __ATOMIC_ACQUIRE);
			bool pin_page = !had_direct || pg->shared_host != nullptr ||
							!c64_vm_in_aperture(vm, pg->number);
			if (pin_page)
				__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
			if (had_direct)
				c64_desktop_futex_wait_register(p, t, (uintptr_t)u);
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
			if (!a[3] || ts.tv_sec > 0 || ts.tv_nsec >= 200000000L)
				c64_desktop_maybe_trim_idle(p);
			rc = fast_sys_futex(u, a[1], a[2], a[3] ? (uintptr_t)&ts : 0, 0, a[5]);
			if (had_direct)
				c64_desktop_futex_wait_unregister(p, t);
			bool evacuated = was_borrowed &&
							!__atomic_load_n(&pg->direct_borrowed, __ATOMIC_ACQUIRE);
			if (pin_page)
				c64_page_free(pg);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
			if (!(had_direct && (!vm->direct.mapping || evacuated) &&
				(rc == 0 || rc == -EINTR || rc == -EFAULT)))
				break;
			pg = fast_futex_page(t, vm, a[0]);
			if (!pg) {
				rc = -EFAULT;
				break;
			}
			u = c64_page_data(vm, pg) + (a[0] % C64_PAGE_SIZE);
			if (__atomic_load_n((const uint32_t *)u, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
				rc = -EAGAIN;
				break;
			}
			if (c64_interrupt_requested(p)) {
				rc = -EINTR;
				break;
			}
			if (has_rel_timeout) {
				struct timespec now;
				if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
					int64_t ds = (int64_t)deadline.tv_sec - (int64_t)now.tv_sec;
					int64_t dn = (int64_t)deadline.tv_nsec - (int64_t)now.tv_nsec;
					if (dn < 0) {
						--ds;
						dn += 1000000000L;
					}
					if (ds < 0 || (ds == 0 && dn == 0)) {
						rc = -ETIMEDOUT;
						break;
					}
					ts.tv_sec = (time_t)ds;
					ts.tv_nsec = (long)dn;
				}
			}
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 73: /* ppoll (multi-fd <= 64 !sigmask fast path: GLib/Qt/X11/Wayland/Mojo) */ {
		if (a[1] > 64 || a[3])
			return false;
		size_t nfds = (size_t)a[1];
		size_t bytes = nfds * sizeof(struct pollfd);
		void *pptr = nfds ? c64_fast_direct_ptr(vm, a[0], bytes, true) : nullptr;
		if (nfds && !pptr)
			return false;
		struct timespec ts;
		if (a[2]) {
			void *tptr = c64_fast_direct_ptr(vm, a[2], sizeof(ts), false);
			if (!tptr)
				return false;
			memcpy(&ts, tptr, sizeof(ts));
		}
		struct pollfd gpfd[64], hpfd[64];
		c64_file *pinned[64];
		size_t npinned = 0;
		if (nfds) {
			memcpy(gpfd, pptr, bytes);
			bool any_pos = false;
			for (size_t i = 0; i < nfds; ++i) {
				hpfd[i] = gpfd[i];
				hpfd[i].revents = 0;
				if (gpfd[i].fd >= 0)
					any_pos = true;
			}
			bool any_invalid = false;
			if (any_pos) {
				for (size_t i = 0; i < nfds; ++i) {
					if (gpfd[i].fd < 0)
						continue;
					c64_file *pf = nullptr;
					int hfd = c64_fast_pin_fd(p, nullptr, (uint64_t)(unsigned)gpfd[i].fd, &pf);
					if (hfd >= 0) {
						hpfd[i].fd = hfd;
						if (pf)
							pinned[npinned++] = pf;
					} else {
						hpfd[i].fd = -1;
						hpfd[i].revents = POLLNVAL;
						any_invalid = true;
					}
				}
			}
			if (any_invalid) {
				if (nfds == 1 && gpfd[0].fd >= 0) {
					gpfd[0].revents = POLLNVAL;
					memcpy(pptr, gpfd, sizeof(gpfd[0]));
					c64_fast_clear_reservation(vm);
					a[0] = 1;
					return true;
				}
				for (size_t i = 0; i < npinned; ++i)
					c64_file_release(p, pinned[i]);
				return false;
			}
		}
		bool nonblock = a[2] && ts.tv_sec == 0 && ts.tv_nsec == 0;
		bool release = !nonblock && __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1;
		if (release) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		if (!a[2] || ts.tv_sec > 0 || ts.tv_nsec >= 200000000L)
			c64_desktop_maybe_trim_idle(p);
		int64_t rc = c64_host_result(
			syscall(SYS_ppoll, nfds ? hpfd : nullptr, nfds, a[2] ? &ts : nullptr, nullptr, a[4]));
		for (size_t i = 0; i < npinned; ++i)
			c64_file_release(p, pinned[i]);
		if (release) {
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (a[2] && (rc >= 0 || rc == -EINTR) && !(p->personality & 0x04000000u)) {
			void *tw = c64_fast_direct_ptr(vm, a[2], sizeof(ts), true);
			if (tw)
				memcpy(tw, &ts, sizeof(ts));
		}
		if (rc >= 0 && nfds) {
			for (size_t i = 0; i < nfds; ++i)
				gpfd[i].revents = hpfd[i].revents;
			void *wptr = c64_fast_direct_ptr(vm, a[0], bytes, true);
			if (wptr) {
				memcpy(wptr, gpfd, bytes);
				c64_fast_clear_reservation(vm);
			} else if (c64_copyout(p, a[0], gpfd, bytes)) {
				rc = -EFAULT;
			}
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 21: /* epoll_ctl */ {
		struct epoll_event ev = {0};
		if (a[1] != EPOLL_CTL_DEL) {
			typedef struct {
				uint32_t events, pad;
				uint64_t data;
			} fast_epoll_event;
			void *eptr = c64_fast_direct_ptr(vm, a[3], sizeof(fast_epoll_event), false);
			if (!eptr)
				return false;
			fast_epoll_event g;
			memcpy(&g, eptr, sizeof(g));
			ev.events = g.events;
			ev.data.u64 = g.data;
		}
		c64_file *ef = nullptr, *tf = nullptr;
		int efd = c64_fast_pin_fd(p, nullptr, a[0], &ef);
		int tfd = efd >= 0 ? c64_fast_pin_fd(p, nullptr, a[2], &tf) : -1;
		if (efd < 0 || tfd < 0) {
			if (ef)
				c64_file_release(p, ef);
			if (tf)
				c64_file_release(p, tf);
			return false;
		}
		c64_file *owner_f = tf ? tf : c64_fd_slots(p)[a[2]].file;
		if (a[1] == EPOLL_CTL_ADD && owner_f &&
			__atomic_load_n(&owner_f->refs, __ATOMIC_ACQUIRE) > (tf ? 2u : 1u)) {
			if (ef)
				c64_file_release(p, ef);
			if (tf)
				c64_file_release(p, tf);
			return false;
		}
		int64_t rc = c64_host_result(epoll_ctl(efd, (int)a[1], tfd, &ev));
		if (a[1] == EPOLL_CTL_ADD && rc == -EEXIST && owner_f) {
			uint32_t owner = __atomic_load_n(&owner_f->epoll_gfd_plus1, __ATOMIC_ACQUIRE);
			if (owner != 0 && owner != (uint32_t)a[2] + 1u) {
				if (ef)
					c64_file_release(p, ef);
				if (tf)
					c64_file_release(p, tf);
				return false;
			}
		} else if (a[1] == EPOLL_CTL_ADD && rc == 0 && owner_f) {
			uint32_t zero = 0;
			(void)__atomic_compare_exchange_n(&owner_f->epoll_gfd_plus1, &zero,
											(uint32_t)a[2] + 1u, false, __ATOMIC_RELEASE,
											__ATOMIC_RELAXED);
		} else if (a[1] == EPOLL_CTL_DEL && rc == 0 && owner_f) {
			uint32_t expect = (uint32_t)a[2] + 1u;
			(void)__atomic_compare_exchange_n(&owner_f->epoll_gfd_plus1, &expect, 0u, false,
											__ATOMIC_RELEASE, __ATOMIC_RELAXED);
		}
		if (ef)
			c64_file_release(p, ef);
		if (tf)
			c64_file_release(p, tf);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 22:  /* epoll_pwait (common !sigmask, maxevents <= 64 path) */
	case 441: /* epoll_pwait2 (common !sigmask, maxevents <= 64 path) */ {
#ifndef SYS_epoll_pwait2
		if (nr == 441)
			return false;
#endif
		if ((int)a[2] <= 0 || a[2] > 64 || a[4])
			return false;
		struct timespec ts;
		if (nr == 441 && a[3]) {
			void *tptr = c64_fast_direct_ptr(vm, a[3], sizeof(ts), false);
			if (!tptr)
				return false;
			memcpy(&ts, tptr, sizeof(ts));
		}
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		struct epoll_event evs[64];
		bool threaded = f != nullptr;
		bool nonblock = (nr == 22 && (int)a[3] == 0) ||
						(nr == 441 && a[3] && ts.tv_sec == 0 && ts.tv_nsec == 0);
		bool release = threaded && !nonblock;
		void *direct_dst = nullptr;
		if (!release && sizeof(struct epoll_event) == 16 &&
			offsetof(struct epoll_event, events) == 0 && offsetof(struct epoll_event, data) == 8)
			direct_dst = c64_fast_direct_ptr(vm, a[1], (size_t)a[2] * 16u, true);
		if (release) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		if ((nr == 22 && ((int)a[3] < 0 || (int)a[3] >= 200)) ||
			(nr == 441 && (!a[3] || ts.tv_sec > 0 || ts.tv_nsec >= 200000000L)))
			c64_desktop_maybe_trim_idle(p);
		int64_t rc = c64_host_result(
#ifdef SYS_epoll_pwait2
			nr == 441 ? syscall(SYS_epoll_pwait2, host, direct_dst ? direct_dst : (void *)evs,
								(int)a[2], a[3] ? (uintptr_t)&ts : 0, nullptr, a[5])
						:
#endif
						syscall(SYS_epoll_pwait, host, direct_dst ? direct_dst : (void *)evs,
								(int)a[2], (long)(int)a[3], nullptr, a[5]));
		c64_fast_unpin_fd(p, t, f);
		if (release) {
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (rc > 0 && direct_dst) {
			c64_fast_clear_reservation(vm);
		} else if (rc > 0) {
			typedef struct {
				uint32_t events, pad;
				uint64_t data;
			} fast_epoll_event;
			fast_epoll_event g[64];
			for (int i = 0; i < rc; ++i)
				g[i] = (fast_epoll_event){.events = evs[i].events, .data = evs[i].data.u64};
			size_t bytes = (size_t)rc * sizeof(*g);
			void *dst = c64_fast_direct_ptr(vm, a[1], bytes, true);
			if (dst) {
				memcpy(dst, g, bytes);
				c64_fast_clear_reservation(vm);
			} else if (c64_copyout(p, a[1], g, bytes)) {
				rc = -EFAULT;
			}
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 101: /* nanosleep */
	case 115: /* clock_nanosleep */ {
		unsigned idx = nr == 101 ? 0 : 2;
		void *rptr = c64_fast_direct_ptr(vm, a[idx], sizeof(struct timespec), false);
		if (!rptr)
			return false;
		struct timespec req, rem = {0};
		memcpy(&req, rptr, sizeof(req));
		__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
		c64_gate_leave_shared(t);
		clockid_t clk = nr == 101 ? CLOCK_MONOTONIC : (clockid_t)a[0];
		int cflags = nr == 101 ? 0 : (int)a[1];
		int64_t rc;
		for (;;) {
			rc = c64_host_result(syscall(SYS_clock_nanosleep, clk, cflags, &req, &rem));
			if (rc != -EINTR || c64_interrupt_requested(p))
				break;
			if (!(cflags & TIMER_ABSTIME))
				req = rem;
		}
		c64_gate_enter_shared(p, t);
		__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		if (rc == -EINTR && a[idx + 1] && (nr == 101 || !(a[1] & TIMER_ABSTIME))) {
			void *wptr = c64_fast_direct_ptr(vm, a[idx + 1], sizeof(rem), true);
			if (wptr) {
				memcpy(wptr, &rem, sizeof(rem));
				c64_fast_clear_reservation(vm);
			} else if (c64_copyout(p, a[idx + 1], &rem, sizeof(rem))) {
				rc = -EFAULT;
			}
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 278: /* getrandom */ {
#ifdef SYS_getrandom
		if (p->services.entropy || p->services.replay_entropy || !a[1] || a[1] > 4096)
			return false;
		void *dst = c64_fast_direct_ptr(vm, a[0], (size_t)a[1], true);
		if (!dst)
			return false;
		int64_t rc;
		C64_RETRY_INTR(rc, p, syscall(SYS_getrandom, dst, (size_t)a[1], (unsigned)a[2]));
		if (rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		return true;
#else
		return false;
#endif
	}
	case 123: /* sched_getaffinity */ {
		if (!a[1] || a[1] > 4096)
			return false;
		void *dst = c64_fast_direct_ptr(vm, a[2], (size_t)a[1], true);
		if (!dst)
			return false;
		int64_t rc = c64_host_result(syscall(SYS_sched_getaffinity, a[0], (size_t)a[1], dst));
		if (rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 153: /* times */ {
		void *dst = a[0] ? c64_fast_direct_ptr(vm, a[0], sizeof(struct tms), true) : nullptr;
		if (a[0] && !dst)
			return false;
		struct tms tm = {0};
		clock_t rc = times(&tm);
		if (rc == (clock_t)-1) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		if (dst) {
			memcpy(dst, &tm, sizeof(tm));
			c64_fast_clear_reservation(vm);
		}
		a[0] = (uint64_t)(int64_t)rc;
		return true;
	}
	case 165: /* getrusage */ {
		void *dst = c64_fast_direct_ptr(vm, a[1], sizeof(struct rusage), true);
		if (!dst)
			return false;
		struct rusage ru = {0};
		if (getrusage((int)a[0], &ru) < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		memcpy(dst, &ru, sizeof(ru));
		c64_fast_clear_reservation(vm);
		a[0] = 0;
		return true;
	}
	case 168: /* getcpu */ {
		void *d0 = a[0] ? c64_fast_direct_ptr(vm, a[0], sizeof(unsigned), true) : nullptr;
		void *d1 = a[1] ? c64_fast_direct_ptr(vm, a[1], sizeof(unsigned), true) : nullptr;
		if ((a[0] && !d0) || (a[1] && !d1))
			return false;
		unsigned cpu = 0, node = 0;
		if (syscall(SYS_getcpu, d0 ? &cpu : nullptr, d1 ? &node : nullptr, nullptr) < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		if (d0)
			memcpy(d0, &cpu, sizeof(cpu));
		if (d1)
			memcpy(d1, &node, sizeof(node));
		if (d0 || d1)
			c64_fast_clear_reservation(vm);
		a[0] = 0;
		return true;
	}
	case 283: /* membarrier */ {
#ifdef SYS_membarrier
		a[0] = (uint64_t)c64_host_result(
			syscall(SYS_membarrier, (int)a[0], (unsigned)a[1], (int)a[2]));
		return true;
#else
		return false;
#endif
	}
	case 120: /* sched_getscheduler */
		a[0] = (uint64_t)c64_host_result(syscall(SYS_sched_getscheduler, (pid_t)a[0]));
		return true;
	case 141: /* getpriority */
		a[0] = (uint64_t)c64_host_result(syscall(SYS_getpriority, a[0], a[1]));
		return true;
	case 160: /* uname */ {
		void *dst = c64_fast_direct_ptr(vm, a[0], sizeof(struct utsname), true);
		if (!dst)
			return false;
		struct utsname uts;
		if (uname(&uts) < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		memset(uts.machine, 0, sizeof(uts.machine));
		memcpy(uts.machine, "aarch64", sizeof("aarch64"));
		memcpy(dst, &uts, sizeof(uts));
		c64_fast_clear_reservation(vm);
		a[0] = 0;
		return true;
	}
	case 166: /* umask */
		a[0] = (uint64_t)umask((mode_t)a[0]);
		return true;
	case 179: /* sysinfo */ {
		void *dst = c64_fast_direct_ptr(vm, a[0], sizeof(struct sysinfo), true);
		if (!dst)
			return false;
		struct sysinfo info = {0};
		if (sysinfo(&info) < 0) {
			a[0] = (uint64_t)(int64_t)-errno;
			return true;
		}
		memcpy(dst, &info, sizeof(info));
		c64_fast_clear_reservation(vm);
		a[0] = 0;
		return true;
	}
	case 449: /* futex_waitv (Linux 5.16+, Steam/Wine/Proton/FEX) */ {
#ifdef SYS_futex_waitv
		typedef struct {
			uint64_t val;
			uint64_t uaddr;
			uint32_t flags;
			uint32_t reserved;
		} fast_futex_waitv;
		static_assert(sizeof(fast_futex_waitv) == 24);
		if (!a[1] || a[1] > 128 || a[2])
			return false;
		size_t cnt = (size_t)a[1];
		void *wptr = c64_fast_direct_ptr(vm, a[0], cnt * sizeof(fast_futex_waitv), false);
		if (!wptr)
			return false;
		fast_futex_waitv wv[128];
		memcpy(wv, wptr, cnt * sizeof(fast_futex_waitv));
		struct timespec ts;
		if (a[3]) {
			void *tptr = c64_fast_direct_ptr(vm, a[3], sizeof(ts), false);
			if (!tptr)
				return false;
			memcpy(&ts, tptr, sizeof(ts));
		}
		int64_t rc = 0;
		for (;;) {
			c64_page *held[128];
			size_t pinned = 0;
			uintptr_t reg_addr = 0;
			bool any_borrowed = false;
			/* Alias waiters participate in the aperture drain. Keep every
				other backing alive while the execution gate is dropped. */
			for (size_t i = 0; i < cnt; ++i) {
				uint64_t align_mask = (UINT64_C(1) << (wv[i].flags & 3u)) - 1u;
				if (wv[i].uaddr & align_mask) {
					c64_pages_free(held, pinned);
					a[0] = (uint64_t)(int64_t)-EINVAL;
					return true;
				}
				c64_page *pg = fast_futex_page(t, vm, wv[i].uaddr);
				if (!pg) {
					c64_pages_free(held, pinned);
					return false; /* Let slow path materialize sparse pages if present. */
				}
				wv[i].uaddr = (uint64_t)(uintptr_t)(c64_page_data(vm, pg) + (wv[i].uaddr & 4095u));
				bool borrowed = __atomic_load_n(&pg->direct_borrowed, __ATOMIC_ACQUIRE);
				bool direct = vm->direct.mapping && c64_vm_in_aperture(vm, pg->number);
				bool alias = direct && !__atomic_load_n(&pg->shared_host, __ATOMIC_ACQUIRE);
				if (!alias) {
					__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
					held[pinned++] = pg;
				}
				if (borrowed)
					any_borrowed = true;
				/* A vfork may move borrowed pages while retaining the alias.
					Prefer an aperture key if the vector contains both. */
				if ((direct && borrowed) || (!reg_addr && alias))
					reg_addr = (uintptr_t)wv[i].uaddr;
			}
			if (reg_addr)
				c64_desktop_futex_wait_register(p, t, reg_addr);
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
			rc = c64_host_result(
				syscall(SYS_futex_waitv, wv, (unsigned)cnt, (unsigned)a[2], a[3] ? &ts : nullptr,
						(clockid_t)a[4]));
			if (reg_addr)
				c64_desktop_futex_wait_unregister(p, t);
			bool evacuated = false;
			for (size_t i = 0; any_borrowed && i < pinned; ++i)
				if ((held[i]->private_file || held[i]->anon_mmap) &&
					!__atomic_load_n(&held[i]->direct_borrowed, __ATOMIC_ACQUIRE))
					evacuated = true;
			c64_pages_free(held, pinned);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
			if (!(reg_addr && (!vm->direct.mapping || evacuated) &&
				(rc >= 0 || rc == -EINTR || rc == -EFAULT)))
				break;
			if (c64_interrupt_requested(p)) {
				rc = -EINTR;
				break;
			}
			/* Re-translate all waitv entries after Direct-VA closed. */
			if (!c64_desktop_read(p, a[0], wv, cnt * sizeof(fast_futex_waitv))) {
				rc = -EFAULT;
				break;
			}
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
#else
		return false;
#endif
	}
	case 135: /* rt_sigprocmask */ {
		if (a[3] != 8)
			return false;
		void *dptr = a[2] ? c64_fast_direct_ptr(vm, a[2], sizeof(uint64_t), true) : nullptr;
		if (a[2] && !dptr)
			return false;
		uint64_t old = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
		if (a[1]) {
			void *sptr = c64_fast_direct_ptr(vm, a[1], sizeof(uint64_t), false);
			if (!sptr)
				return false;
			uint64_t mask;
			memcpy(&mask, sptr, sizeof(mask));
			uint64_t next = old;
			if (a[0] == SIG_BLOCK)
				next |= mask;
			else if (a[0] == SIG_UNBLOCK)
				next &= ~mask;
			else if (a[0] == SIG_SETMASK)
				next = mask;
			else {
				a[0] = (uint64_t)(int64_t)-EINVAL;
				return true;
			}
			next &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
			if ((old & ~next) >> 33)
				return false;
			uint64_t hmask = next & ~((UINT64_C(1) << (SIGURG - 1)) |
										(UINT64_C(1) << (SIGSEGV - 1)) |
										(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
			if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &hmask, nullptr, 8) < 0) {
				a[0] = (uint64_t)(int64_t)-errno;
				return true;
			}
			t->host_sigmask = hmask;
			t->host_sigmask_valid = true;
			__atomic_store_n(&t->sigmask, next, __ATOMIC_RELEASE);
		}
		if (dptr) {
			memcpy(dptr, &old, sizeof(old));
			c64_fast_clear_reservation(vm);
		}
		a[0] = 0;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 233: /* madvise (stop-the-world-free Direct-VA fast path) */ {
		if ((a[0] % C64_PAGE_SIZE) || a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
			return false;
		bool advisory = a[2] <= 3 || a[2] == 8 || (a[2] >= 12 && a[2] <= 17) ||
						(a[2] >= 20 && a[2] <= 23) || a[2] == 25;
		/* Route mutating advice through slow path so VMA seals and private-file reload apply. */
		if (!advisory)
			return false;
		uint64_t msize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
		if (c64_vm_madvise_fast(vm, (c64_guest_range){{a[0]}, {msize}}, true) != C64_OK)
			return false;
		a[0] = 0;
		return true;
	}
	case 167: /* prctl (hot lightweight queries/annotations) */ {
		switch (a[0]) {
		case PR_GET_NAME: {
			void *dst = c64_fast_direct_ptr(vm, a[1], 16, true);
			if (!dst)
				return false;
			char name[16] = {0};
			if (prctl(PR_GET_NAME, name, 0, 0, 0) < 0) {
				a[0] = (uint64_t)(int64_t)-errno;
				return true;
			}
			memcpy(dst, name, sizeof(name));
			c64_fast_clear_reservation(vm);
			a[0] = 0;
			return true;
		}
		case PR_GET_DUMPABLE:
		case PR_GET_NO_NEW_PRIVS:
		case PR_GET_TIMERSLACK:
		case PR_SET_TIMERSLACK:
			a[0] = (uint64_t)c64_host_result(prctl((int)a[0], a[1], a[2], a[3], a[4]));
			return true;
		case PR_GET_SECCOMP:
			a[0] = 0;
			return true;
		case 51: /* PR_SVE_GET_VL */
			a[0] = 16u | (t->sve_vl_inherit ? 0x20000u : 0u);
			return true;
		default:
			return false;
		}
	}
	default:
		return c64_desktop_fast_io(p, t, e, nr);
	}
}

bool c64_desktop_fast_syscall(void *opaque, c64_engine *e, uint16_t svc) {
	(void)svc;
	c64_thread *t = opaque;
	c64_process *p = t->process;
	if (fast_signal_pending(t) || __atomic_load_n(&p->exited, __ATOMIC_RELAXED))
		return false;
	uint64_t *a = e->context.x;
	uint64_t orig_x0 = a[0], nr = a[8];
	if ((nr == 63u || nr == 64u) &&
		__atomic_load_n(&p->live_threads, __ATOMIC_RELAXED) <= 1) {
		uint64_t fd = a[0], addr = a[1], len = a[2];
		if (fd < C64_FD_LIMIT && len && len <= C64_IO_LIMIT) {
			c64_file *f = c64_fd_slots(p)[fd].file;
			if (f && !f->fanotify_fd && f->host >= 0) {
				c64_vm *vm = p->vm;
				bool is_read = nr == 63u;
				uint64_t ap = c64_vm_aperture(vm);
				const uint8_t *perm = vm->direct.permissions;
				void *buf = nullptr;
				if (addr && perm && vm->direct.mapping && addr < ap && len <= ap - addr) {
					uint64_t first = addr >> 12, last = (addr + len - 1u) >> 12;
					if (first == last) {
						uint8_t pgp = perm[first];
						bool ok = is_read
									? ((pgp & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) ==
										(C64_PERM_READ | C64_PERM_WRITE))
									: ((pgp & C64_PERM_READ) != 0);
						if (ok)
							buf = (void *)(vm->direct.bias + addr);
					} else {
						buf = c64_fast_direct_ptr(vm, addr, (size_t)len, is_read);
					}
				}
				if (buf) {
					int64_t rc;
#if defined(__riscv) && __riscv_xlen == 64
					long sys = is_read ? SYS_read : SYS_write;
					do {
						rc = raw_syscall3(sys, f->host, (long)(uintptr_t)buf, (long)len);
					} while (rc == -EINTR && !c64_interrupt_requested(p));
#else
					if (is_read)
						C64_RETRY_INTR(rc, p, read(f->host, buf, (size_t)len));
					else
						C64_RETRY_INTR(rc, p, write(f->host, buf, (size_t)len));
#endif
					if (is_read && rc > 0 && vm->monitor && vm->monitor->size)
						c64_reservation_clear(vm->monitor);
					a[0] = (uint64_t)rc;
					if ((t->rseq_area && !fast_rseq_check(t)) || fast_signal_pending(t) ||
						__atomic_load_n(&p->exited, __ATOMIC_RELAXED))
						e->fast_syscall_yield = true;
					if (rc == -EINTR &&
						c64_desktop_should_restart(
							t, nr, (uint64_t[6]){orig_x0, a[1], a[2], a[3], a[4], a[5]})) {
						a[0] = orig_x0;
						e->context.pc.value -= 4u;
						e->fast_syscall_yield = true;
					}
					return true;
				}
			}
		}
	} else if (nr == 62u && __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED) <= 1) {
		if (a[0] < C64_FD_LIMIT) {
			c64_file *f = c64_fd_slots(p)[a[0]].file;
			if (f && f->host >= 0 && !f->proc_maps_kind) {
#if defined(__riscv) && __riscv_xlen == 64
				a[0] = (uint64_t)raw_syscall3(SYS_lseek, f->host, (long)a[1], (long)a[2]);
#else
				a[0] = (uint64_t)c64_host_result(lseek(f->host, (off_t)a[1], (int)a[2]));
#endif
				return true;
			}
		}
	}
	if (!fast_syscall_body(t, p, e, a, nr))
		return false;
	if ((int64_t)a[0] == -EINTR &&
		c64_desktop_should_restart(t, nr, (uint64_t[6]){orig_x0, a[1], a[2], a[3], a[4], a[5]})) {
		a[0] = orig_x0;
		e->context.pc.value -= 4u;
		e->fast_syscall_yield = true;
	}
	return true;
}
#endif
