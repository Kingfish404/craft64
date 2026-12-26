#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include "runtime/jit/jit.h"
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void ensure_futex_mapped(c64_process *p, uint64_t addr, unsigned perm) {
	if (!p->desktop || !p->sparse_count)
		return;
	c64_access acc = (perm & C64_PERM_WRITE) ? C64_ACCESS_WRITE : C64_ACCESS_READ;
	(void)c64_sparse_materialize_range(p, addr, 4, acc);
}

/* Futex paths conditionally drop and regain either the gate or the VM lock. */
static int64_t futex_call(c64_process *p, const uint64_t a[6]) C64_NO_THREAD_SAFETY_ANALYSIS {
	int cmd = (int)a[1] & FUTEX_CMD_MASK;
	if (a[0] % 4)
		return -EINVAL;
	bool second = cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE || cmd == FUTEX_WAKE_OP ||
					cmd == FUTEX_WAIT_REQUEUE_PI || cmd == FUTEX_CMP_REQUEUE_PI;
	if (second && a[4] % 4)
		return -EINVAL;
	uintptr_t fourth = a[3];
	struct timespec timeout;
	c64_thread *t = c64_current_thread;
	bool gated = t && !c64_vm_gate_held;
	if (gated)
		c64_gate_enter_shared(p, t);
	if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI || cmd == FUTEX_LOCK_PI2 ||
		cmd == FUTEX_WAIT_REQUEUE_PI) {
		if (a[3] && !c64_desktop_read(p, a[3], &timeout, sizeof(timeout))) {
			if (gated)
				c64_gate_leave_shared(t);
			return -EFAULT;
		}
		fourth = (uintptr_t)(a[3] ? &timeout : nullptr);
	}
	bool blocking = cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI ||
					cmd == FUTEX_LOCK_PI2 || cmd == FUTEX_WAIT_REQUEUE_PI;
	struct timespec deadline = {0};
	bool has_rel_timeout = false;
	if (blocking && a[3] && cmd == FUTEX_WAIT) {
		struct timespec now;
		if (timeout.tv_sec >= 0 && timeout.tv_nsec >= 0 && timeout.tv_nsec < 1000000000L &&
			clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
			deadline.tv_sec =
				now.tv_sec + timeout.tv_sec + (now.tv_nsec + timeout.tv_nsec) / 1000000000L;
			deadline.tv_nsec = (now.tv_nsec + timeout.tv_nsec) % 1000000000L;
			has_rel_timeout = true;
		}
	}
	bool pi = cmd == FUTEX_LOCK_PI || cmd == FUTEX_LOCK_PI2 || cmd == FUTEX_TRYLOCK_PI ||
				cmd == FUTEX_UNLOCK_PI;
	bool writes_second = cmd == FUTEX_WAKE_OP || cmd == FUTEX_WAIT_REQUEUE_PI ||
						cmd == FUTEX_CMP_REQUEUE_PI;
	unsigned uperm = pi ? C64_PERM_WRITE : C64_PERM_READ;
	unsigned vperm = writes_second ? C64_PERM_WRITE : C64_PERM_READ;
	unsigned mat_attempts = 0, mat_limit = second ? 2u : 1u;
	int64_t result = 0;
	for (;;) {
		if (!gated)
			c64_vm_rdlock(p->vm);
		bool had_direct = p->vm->direct.mapping != nullptr;
		c64_page *first_page = c64_futex_page(p->vm, a[0] / C64_PAGE_SIZE, uperm);
		c64_page *second_page = nullptr;
		void *u = nullptr, *v = nullptr;
		bool missing_second = false;
		if (first_page) {
			u = c64_page_data(p->vm, first_page) + (a[0] % C64_PAGE_SIZE);
			if (second) {
				second_page = c64_futex_page(p->vm, a[4] / C64_PAGE_SIZE, vperm);
				if (second_page)
					v = c64_page_data(p->vm, second_page) + (a[4] % C64_PAGE_SIZE);
				else {
					first_page = nullptr;
					missing_second = true;
				}
			}
			if (first_page) {
				__atomic_add_fetch(&first_page->refs, 1, __ATOMIC_RELAXED);
				if (second_page)
					__atomic_add_fetch(&second_page->refs, 1, __ATOMIC_RELAXED);
				/* FUTEX_LOCK_PI/PI2 do not respond to FUTEX_WAKE or SIGURG; never register
					them in the Direct-VA drain list so c64_direct_close cannot deadlock. */
				if (blocking && !pi && had_direct)
					c64_desktop_futex_wait_register(p, t, (uintptr_t)u);
			}
		}
		if (gated && t)
			c64_gate_leave_shared(t);
		else
			c64_vm_rdunlock(p->vm);
		if (!first_page) {
			if (mat_attempts < mat_limit &&
				__atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE)) {
				++mat_attempts;
				ensure_futex_mapped(p, missing_second ? a[4] : a[0],
									missing_second ? vperm : uperm);
				if (gated && t)
					c64_gate_enter_shared(p, t);
				continue;
			}
			return -EFAULT;
		}
		result = c64_host_result(syscall(SYS_futex, u, a[1], a[2], fourth, v, a[5]));
		if (blocking && !pi && had_direct)
			c64_desktop_futex_wait_unregister(p, t);
		c64_page_free(first_page);
		c64_page_free(second_page);
		/* Never retry FUTEX_LOCK_PI/PI2 on result == 0 (lock already acquired). */
		if (pi || !(blocking && had_direct && (result == 0 || result == -EINTR || result == -EFAULT)))
			return result;
		if (gated && t)
			c64_gate_enter_shared(p, t);
		else
			c64_vm_rdlock(p->vm);
		bool direct_closed = p->vm->direct.mapping == nullptr;
		if (!direct_closed) {
			if (gated && t)
				c64_gate_leave_shared(t);
			else
				c64_vm_rdunlock(p->vm);
			return result;
		}
		if (c64_interrupt_requested(p)) {
			if (gated && t)
				c64_gate_leave_shared(t);
			else
				c64_vm_rdunlock(p->vm);
			return -EINTR;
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
					if (gated && t)
						c64_gate_leave_shared(t);
					else
						c64_vm_rdunlock(p->vm);
					return -ETIMEDOUT;
				}
				timeout.tv_sec = (time_t)ds;
				timeout.tv_nsec = (long)dn;
			}
		}
		if (!(gated && t))
			c64_vm_rdunlock(p->vm);
	}
}

int64_t c64_desktop_task(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled)
		C64_NO_THREAD_SAFETY_ANALYSIS {
	c64_process *p = c->p;
	c64_thread *t = c64_current_thread;
	switch (nr) {
	case 92: {
		uint32_t old = p->personality;
		if ((uint32_t)a[0] != UINT32_MAX)
			p->personality = (uint32_t)a[0];
		return (int64_t)old;
	}
	case 93:
	case 94:
		if (!t)
			return -ESRCH;
		c64_vfork_flush_exit(p);
		if (nr == 94) {
			if ((uint8_t)a[0] && c64_desktop_trace_crash())
				c64_crash_log(
					"craft64-crash: pid=%d tid=%d exit_group=%u pc=0x%" PRIx64
					" lr=0x%" PRIx64 " x19=0x%" PRIx64 " exe=%s\n",
					(int)getpid(), t->tid, (unsigned)(uint8_t)a[0],
					t->engine->context.pc.value, t->engine->context.x[30],
					t->engine->context.x[19], p->exe_path ? p->exe_path : "?");
			c64_desktop_exit_group(p, (uint8_t)a[0]);
		} else {
			pthread_mutex_lock(&p->thread_lock);
			if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
				p->exit_status = (uint8_t)a[0];
			pthread_mutex_unlock(&p->thread_lock);
		}
		t->exited = true;
		c64_engine_process_exit(t->engine, (uint8_t)a[0]);
		return 0;
	case 293:
		return c64_rseq_register(t, a);
	case 96:
		if (!t)
			return -ESRCH;
		t->clear_child_tid = a[0];
		return t->tid;
	case 98:
		return futex_call(p, a);
	case 99:
		if (!t || a[1] != 24)
			return -EINVAL;
		t->robust_head = a[0];
		return 0;
	case 100: {
		int pid = (int)a[0];
		uint64_t head = 0;
		bool found = false;
		if (!pid) {
			if (!t)
				return -ESRCH;
			head = t->robust_head;
			found = true;
		} else {
			pthread_mutex_lock(&p->thread_lock);
			for (c64_thread *cur = p->threads; cur; cur = cur->next)
				if (cur->tid == pid) {
					head = cur->robust_head;
					found = true;
					break;
				}
			pthread_mutex_unlock(&p->thread_lock);
		}
		if (!found)
			return -ESRCH;
		if (!a[1] || !a[2])
			return -EFAULT;
		uint64_t len = 24;
		if (c64_copyout(p, a[1], &head, sizeof(head)) || c64_copyout(p, a[2], &len, sizeof(len)))
			return -EFAULT;
		return 0;
	}
	case 132:
		if (!t)
			return -ESRCH;
		return c64_altstack_buf(p, t->altstack, a, t->engine ? t->engine->context.sp : 0);
	case 135: {
		uint64_t mask = 0, old = 0;
		if (a[3] != 8)
			return -EINVAL;
		if (t)
			old = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
		else if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, nullptr, &old, 8) < 0)
			return -errno;
		if (a[1]) {
			if (!c64_desktop_read(p, a[1], &mask, sizeof(mask)))
				return -EFAULT;
			uint64_t next = old;
			if (a[0] == SIG_BLOCK)
				next |= mask;
			else if (a[0] == SIG_UNBLOCK)
				next &= ~mask;
			else if (a[0] == SIG_SETMASK)
				next = mask;
			else
				return -EINVAL;
			next &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
			if (t && ((old & ~next) >> 33))
				c64_desktop_drain_unblocked_rt(t, old & ~next);
			uint64_t hmask = next & ~((UINT64_C(1) << (SIGURG - 1)) |
										(UINT64_C(1) << (SIGSEGV - 1)) |
										(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
			if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &hmask, nullptr, 8) < 0)
				return -errno;
			if (t) {
				t->host_sigmask = hmask;
				t->host_sigmask_valid = true;
				__atomic_store_n(&t->sigmask, next, __ATOMIC_RELEASE);
			}
		}
		return a[2] ? c64_copyout(p, a[2], &old, sizeof(old)) : 0;
	}
	case 220:
	case 435: {
		struct clone_args cl = {0};
		if (nr == 220) {
			cl.flags = a[0] & ~UINT64_C(0xff);
			cl.exit_signal = a[0] & 0xffu;
			cl.stack = a[1];
			cl.parent_tid = a[2];
			cl.tls = a[3];
			cl.child_tid = a[4];
#ifdef CLONE_PIDFD
			if (cl.flags & CLONE_PIDFD) {
				if (cl.flags & CLONE_PARENT_SETTID)
					return -EINVAL;
				cl.pidfd = a[2];
				cl.parent_tid = 0;
			}
#endif
		} else {
			if (a[1] < CLONE_ARGS_SIZE_VER0 || a[1] > C64_PAGE_SIZE)
				return -EINVAL;
			size_t copy = a[1] < sizeof(cl) ? (size_t)a[1] : sizeof(cl);
			if (!c64_desktop_read(p, a[0], &cl, copy))
				return -EFAULT;
			if (a[1] > sizeof(cl)) {
				uint8_t tail[256];
				size_t rem = (size_t)a[1] - sizeof(cl), off = sizeof(cl);
				while (rem) {
					size_t step = rem > sizeof(tail) ? sizeof(tail) : rem;
					if (!c64_desktop_read(p, a[0] + off, tail, step))
						return -EFAULT;
					for (size_t k = 0; k < step; ++k)
						if (tail[k])
							return -E2BIG;
					off += step;
					rem -= step;
				}
			}
			if ((cl.flags & (UINT64_C(0x7f) | UINT64_C(0x00400000))) || cl.exit_signal > 64u ||
				((cl.flags & CLONE_THREAD) && cl.exit_signal) ||
				((cl.stack != 0) != (cl.stack_size != 0)) ||
				cl.stack > UINT64_MAX - cl.stack_size)
				return -EINVAL;
		}
		return c64_desktop_clone_task(p, &cl);
	}
	case 270: /* process_vm_readv */
	case 271: { /* process_vm_writev */
		if (a[5] != 0 || a[2] > 1024 || a[4] > 1024)
			return -EINVAL;
		pid_t target_pid = (pid_t)a[0];
		bool is_self = target_pid == getpid();
		if (!is_self) {
			pthread_mutex_lock(&p->thread_lock);
			for (c64_thread *cur = p->threads; cur; cur = cur->next)
				if (cur->tid == target_pid) {
					is_self = true;
					break;
				}
			pthread_mutex_unlock(&p->thread_lock);
		}
		if (!is_self)
			return c64_desktop_peer_vm_rw(p, target_pid, a[1], a[2], a[3], a[4], nr == 271);
		typedef struct {
			uint64_t base, len;
		} vm_iov;
		size_t lcnt = (size_t)a[2], rcnt = (size_t)a[4];
		if (!lcnt || !rcnt)
			return 0;
		vm_iov *liov = malloc(lcnt * sizeof(*liov));
		vm_iov *riov = malloc(rcnt * sizeof(*riov));
		if (!liov || !riov) {
			free(liov);
			free(riov);
			return -ENOMEM;
		}
		int64_t rc = 0;
		if (!c64_desktop_read(p, a[1], liov, lcnt * sizeof(*liov)) ||
			!c64_desktop_read(p, a[3], riov, rcnt * sizeof(*riov))) {
			rc = -EFAULT;
		} else {
			size_t li = 0, ri = 0;
			uint64_t loff = 0, roff = 0;
			uint8_t tmp[4096];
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
				uint64_t lrem = liov[li].len - loff;
				uint64_t rrem = riov[ri].len - roff;
				size_t step = sizeof(tmp);
				if (lrem < step)
					step = (size_t)lrem;
				if (rrem < step)
					step = (size_t)rrem;
				uint64_t src = nr == 270 ? riov[ri].base + roff : liov[li].base + loff;
				uint64_t dst = nr == 270 ? liov[li].base + loff : riov[ri].base + roff;
				if (!c64_desktop_read(p, src, tmp, step) || c64_copyout(p, dst, tmp, step)) {
					if (rc == 0)
						rc = -EFAULT;
					break;
				}
				rc += (int64_t)step;
				loff += step;
				roff += step;
			}
		}
		free(liov);
		free(riov);
		return rc;
	}
	case 440: { /* process_madvise(pidfd, iovec, vlen, advice, flags) */
		if (a[4] != 0 || a[2] > 1024)
			return -EINVAL;
		int pfd = c64_desktop_fd(c, a[0]);
		if (pfd < 0)
			return -EBADF;
		typedef struct {
			uint64_t base, len;
		} madv_iov;
		size_t vlen = (size_t)a[2];
		if (!vlen)
			return 0;
		madv_iov *iov = malloc(vlen * sizeof(*iov));
		if (!iov)
			return -ENOMEM;
		if (!c64_desktop_read(p, a[1], iov, vlen * sizeof(*iov))) {
			free(iov);
			return -EFAULT;
		}
		/* Verify pidfd liveness/permissions via zero-signal probe without exposing host VA. */
#ifdef SYS_pidfd_send_signal
		if (syscall(SYS_pidfd_send_signal, pfd, 0, nullptr, 0) < 0) {
			int err = errno;
			free(iov);
			return -err;
		}
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
		int advice = (int)a[3];
		if (advice != MADV_COLD && advice != MADV_PAGEOUT && advice != MADV_WILLNEED &&
			advice != MADV_COLLAPSE && advice != MADV_DONTNEED && advice != 8 /* MADV_FREE */ &&
			advice != 22 /* MADV_POPULATE_READ */ && advice != 23 /* MADV_POPULATE_WRITE */ &&
			advice != 24 /* MADV_DONTNEED_LOCKED */) {
			free(iov);
			return -EINVAL;
		}
		int64_t total = 0;
		c64_gate_exclusive(p);
		for (size_t i = 0; i < vlen; ++i) {
			if (iov[i].base % C64_PAGE_SIZE) {
				c64_gate_release(p);
				free(iov);
				return total ? total : -EINVAL;
			}
			uint64_t ma[6] = {iov[i].base, iov[i].len, (uint64_t)(unsigned)advice, 0, 0, 0};
			int64_t rc = c64_madvise(p, ma);
			if (rc < 0) {
				c64_gate_release(p);
				free(iov);
				return total ? total : rc;
			}
			if (iov[i].len > (uint64_t)INT64_MAX - (uint64_t)total)
				break;
			total += (int64_t)iov[i].len;
		}
		c64_gate_release(p);
		free(iov);
		return total;
	}
	case 448: { /* process_mrelease(pidfd, flags) */
#ifdef SYS_process_mrelease
		int pfd = c64_desktop_fd(c, a[0]);
		if (pfd < 0)
			return -EBADF;
		return c64_host_result(syscall(SYS_process_mrelease, pfd, (unsigned)a[1]));
#else
		return -ENOSYS;
#endif
	}
	case 449: { /* futex_waitv slow-path fallback (non-Direct-VA / sparse pages) */
#ifdef SYS_futex_waitv
		typedef struct {
			uint64_t val;
			uint64_t uaddr;
			uint32_t flags;
			uint32_t reserved;
		} slow_futex_waitv;
		static_assert(sizeof(slow_futex_waitv) == 24);
		if (!a[1] || a[1] > 128 || a[2])
			return -EINVAL;
		size_t cnt = (size_t)a[1];
		slow_futex_waitv gwv[128], wv[128];
		if (!c64_desktop_read(p, a[0], gwv, cnt * sizeof(slow_futex_waitv)))
			return -EFAULT;
		struct timespec ts;
		if (a[3] && !c64_desktop_read(p, a[3], &ts, sizeof(ts)))
			return -EFAULT;
		bool gated = t && !c64_vm_gate_held;
		size_t mat_attempts = 0;
		for (;;) {
			memcpy(wv, gwv, cnt * sizeof(slow_futex_waitv));
			c64_page *held[128] = {0};
			if (gated)
				c64_gate_enter_shared(p, t);
			else
				c64_vm_rdlock(p->vm);
			bool had_direct = p->vm->direct.mapping != nullptr;
			uintptr_t reg_addr = 0;
			int64_t err = 0;
			size_t pinned = 0;
			uint64_t miss_addr = 0;
			for (size_t i = 0; i < cnt; ++i) {
				uint64_t align_mask = (UINT64_C(1) << (wv[i].flags & 3u)) - 1u;
				if (wv[i].uaddr & align_mask) {
					err = -EINVAL;
					break;
				}
				c64_page *pg = c64_futex_page(p->vm, wv[i].uaddr / C64_PAGE_SIZE, C64_PERM_READ);
				if (!pg) {
					miss_addr = wv[i].uaddr;
					err = -EFAULT;
					break;
				}
				__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
				held[pinned++] = pg;
				wv[i].uaddr =
					(uint64_t)(uintptr_t)(c64_page_data(p->vm, pg) + (wv[i].uaddr % C64_PAGE_SIZE));
				if (had_direct && c64_vm_in_aperture(p->vm, pg->number) &&
					(__atomic_load_n(&pg->direct_borrowed, __ATOMIC_ACQUIRE) ||
					(!reg_addr && !__atomic_load_n(&pg->shared_host, __ATOMIC_ACQUIRE))))
					reg_addr = (uintptr_t)wv[i].uaddr;
			}
			if (!err && reg_addr)
				c64_desktop_futex_wait_register(p, t, reg_addr);
			if (gated && t)
				c64_gate_leave_shared(t);
			else
				c64_vm_rdunlock(p->vm);
			if (err) {
				for (size_t k = 0; k < pinned; ++k)
					c64_page_free(held[k]);
				if (err == -EFAULT && mat_attempts < cnt &&
					__atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE)) {
					++mat_attempts;
					ensure_futex_mapped(p, miss_addr, C64_PERM_READ);
					continue;
				}
				return err;
			}
			int64_t rc = c64_host_result(
				syscall(SYS_futex_waitv, wv, (unsigned)cnt, (unsigned)a[2], a[3] ? &ts : nullptr,
						(clockid_t)a[4]));
			if (reg_addr)
				c64_desktop_futex_wait_unregister(p, t);
			for (size_t i = 0; i < pinned; ++i)
				c64_page_free(held[i]);
			if (!(reg_addr && !p->vm->direct.mapping && (rc >= 0 || rc == -EINTR || rc == -EFAULT)))
				return rc;
			if (c64_interrupt_requested(p))
				return -EINTR;
		}
#else
		return -ENOSYS;
#endif
	}
	case 454: /* futex_wake(uaddr, mask, nr, flags) */
	case 455: { /* futex_wait(uaddr, val, mask, flags, timeout, clockid) */
#if defined(SYS_futex_wake) && defined(SYS_futex_wait)
		unsigned flags = (unsigned)a[3];
		unsigned align = 1u << (flags & 3u);
		if ((a[0] & (align - 1u)) != 0)
			return -EINVAL;
		struct timespec ts = {0};
		if (nr == 455 && a[4] && !c64_desktop_read(p, a[4], &ts, sizeof(ts)))
			return -EFAULT;
		bool gated = t && !c64_vm_gate_held;
		bool materialized = false;
		for (;;) {
			if (gated)
				c64_gate_enter_shared(p, t);
			else
				c64_vm_rdlock(p->vm);
			bool had_direct = p->vm->direct.mapping != nullptr;
			c64_page *pg = c64_futex_page(p->vm, a[0] / C64_PAGE_SIZE, C64_PERM_READ);
			void *u = nullptr;
			uintptr_t reg_addr = 0;
			if (pg) {
				__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
				u = c64_page_data(p->vm, pg) + (a[0] % C64_PAGE_SIZE);
				if (nr == 455 && had_direct && c64_vm_in_aperture(p->vm, pg->number) &&
					(!__atomic_load_n(&pg->shared_host, __ATOMIC_ACQUIRE) ||
					__atomic_load_n(&pg->direct_borrowed, __ATOMIC_ACQUIRE))) {
					reg_addr = (uintptr_t)u;
					c64_desktop_futex_wait_register(p, t, reg_addr);
				}
			}
			if (gated && t)
				c64_gate_leave_shared(t);
			else
				c64_vm_rdunlock(p->vm);
			if (!pg) {
				if (!materialized && __atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE)) {
					materialized = true;
					ensure_futex_mapped(p, a[0], C64_PERM_READ);
					continue;
				}
				return -EFAULT;
			}
			int64_t rc = nr == 454
							? c64_host_result(syscall(SYS_futex_wake, u, a[1], (int)a[2], flags))
							: c64_host_result(syscall(SYS_futex_wait, u, a[1], a[2], flags,
														a[4] ? &ts : nullptr, (clockid_t)a[5]));
			if (reg_addr)
				c64_desktop_futex_wait_unregister(p, t);
			c64_page_free(pg);
			if (!(reg_addr && !p->vm->direct.mapping && (rc == 0 || rc == -EINTR || rc == -EFAULT)))
				return rc;
			if (c64_interrupt_requested(p))
				return -EINTR;
		}
#else
		return -ENOSYS;
#endif
	}
	case 456: { /* futex_requeue(waiters, flags, nr_wake, nr_requeue) */
#ifdef SYS_futex_requeue
		typedef struct {
			uint64_t val;
			uint64_t uaddr;
			uint32_t flags;
			uint32_t reserved;
		} req_futex_waitv;
		static_assert(sizeof(req_futex_waitv) == 24);
		req_futex_waitv gwv[2], wv[2];
		if (!c64_desktop_read(p, a[0], gwv, sizeof(gwv)))
			return -EFAULT;
		bool gated = t && !c64_vm_gate_held;
		unsigned mat_attempts = 0;
		for (;;) {
			memcpy(wv, gwv, sizeof(wv));
			c64_page *held[2] = {nullptr, nullptr};
			if (gated)
				c64_gate_enter_shared(p, t);
			else
				c64_vm_rdlock(p->vm);
			int64_t err = 0;
			uint64_t miss_addr = 0;
			for (size_t i = 0; i < 2; ++i) {
				unsigned align = 1u << (wv[i].flags & 3u);
				if ((wv[i].uaddr & (align - 1u)) != 0) {
					err = -EINVAL;
					break;
				}
				c64_page *pg = c64_futex_page(p->vm, wv[i].uaddr / C64_PAGE_SIZE, C64_PERM_READ);
				if (!pg) {
					miss_addr = wv[i].uaddr;
					err = -EFAULT;
					break;
				}
				__atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
				held[i] = pg;
				wv[i].uaddr =
					(uint64_t)(uintptr_t)(c64_page_data(p->vm, pg) + (wv[i].uaddr % C64_PAGE_SIZE));
			}
			if (gated && t)
				c64_gate_leave_shared(t);
			else
				c64_vm_rdunlock(p->vm);
			if (err) {
				for (size_t i = 0; i < 2; ++i)
					if (held[i])
						c64_page_free(held[i]);
				if (err == -EFAULT && mat_attempts < 2u &&
					__atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE)) {
					++mat_attempts;
					ensure_futex_mapped(p, miss_addr, C64_PERM_READ);
					continue;
				}
				return err;
			}
			int64_t rc = c64_host_result(
				syscall(SYS_futex_requeue, wv, (unsigned)a[1], (int)a[2], (int)a[3]));
			for (size_t i = 0; i < 2; ++i)
				c64_page_free(held[i]);
			return rc;
		}
#else
		return -ENOSYS;
#endif
	}
	default:
		*handled = false;
		return 0;
	}
}
#endif
