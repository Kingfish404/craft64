#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#include "core/base/endian.h"
#ifdef __linux__
#include "runtime/jit/jit.h"
#include "core/base/arena.h"
#include "core/base/format.h"
#include "core/base/monotonic.h"
#include "compile/pool/compiler.h"
#include "runtime/executor/executor.h"
#include "core/host/linux/host.h"
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

static const char *crash_trace_target(void) {
	static int checked = 0;
	static const char *target = nullptr;
	if (!checked) {
		const char *v = getenv("CRAFT64_TRACE_CRASH");
		if (v && v[0] && v[0] != '0')
			target = v;
		checked = 1;
	}
	return target;
}

bool c64_desktop_trace_crash(void) {
	return crash_trace_target() != nullptr;
}

void c64_crash_log(const char *fmt, ...) {
	const char *target = crash_trace_target();
	if (!target)
		return;
	int fd = STDERR_FILENO;
	bool close_fd = false;
	if (target[0] == '/') {
		fd = open(target, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
		if (fd < 0)
			return;
		close_fd = true;
	}
	va_list ap;
	va_start(ap, fmt);
	(void)vdprintf(fd, fmt, ap);
	va_end(ap);
	if (close_fd)
		close(fd);
}

thread_local c64_thread *c64_current_thread;
static pthread_mutex_t signal_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned users;
static struct sigaction old_urgent;

/* SIGURG interrupts a blocking host call and ends a guest slice early: the
	handler shortens the native budget of the interrupted thread. */
static void interrupt_wait(int sig, siginfo_t *info, void *context) {
	(void)sig;
	(void)info;
	c64_signal_interrupt(context);
}

/* Guest slices are long. Exclusive holders, signals and exit interrupt them. */
enum { SLICE = 1u << 22 };

#if defined(__SANITIZE_THREAD__)
#define C64_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define C64_TSAN_ENABLED 1
#endif
#endif

void c64_gate_enter_shared(c64_process *p, c64_thread *t) {
	for (;;) {
#ifdef C64_TSAN_ENABLED
		__atomic_exchange_n(&t->in_gate, 1u, __ATOMIC_SEQ_CST);
#else
		__atomic_store_n(&t->in_gate, 1u, __ATOMIC_RELAXED);
		if (c64_host_membarrier_ready())
			__atomic_signal_fence(__ATOMIC_SEQ_CST);
		else
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
		if (__builtin_expect(__atomic_load_n(&p->gate_writers, __ATOMIC_ACQUIRE) == 0, 1)) {
			c64_vm_gate_held = true;
			return;
		}
		__atomic_store_n(&t->in_gate, 0u, __ATOMIC_RELEASE);
		__atomic_fetch_add(&p->gate_drain_seq, 1u, __ATOMIC_SEQ_CST);
		(void)syscall(SYS_futex, &p->gate_drain_seq, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
		pthread_mutex_lock(&p->gate_writer_lock);
		while (__atomic_load_n(&p->gate_writers, __ATOMIC_ACQUIRE) != 0)
			pthread_cond_wait(&p->gate_cond, &p->gate_writer_lock);
		pthread_mutex_unlock(&p->gate_writer_lock);
	}
}

void c64_gate_leave_shared(c64_thread *t) {
	c64_vm_gate_held = false;
	if (!t)
		return;
#ifdef C64_TSAN_ENABLED
	__atomic_exchange_n(&t->in_gate, 0u, __ATOMIC_SEQ_CST);
#else
	__atomic_store_n(&t->in_gate, 0u, __ATOMIC_RELEASE);
	if (c64_host_membarrier_ready())
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
	else
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
	c64_process *p = t->process;
	if (p && __builtin_expect(__atomic_load_n(&p->gate_writers, __ATOMIC_ACQUIRE) != 0, 0)) {
		__atomic_fetch_add(&p->gate_drain_seq, 1u, __ATOMIC_SEQ_CST);
		(void)syscall(SYS_futex, &p->gate_drain_seq, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
	}
}

void c64_gate_exclusive(c64_process *p) {
	pthread_mutex_lock(&p->gate_writer_lock);
	__atomic_fetch_add(&p->gate_writers, 1u, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE)) {
		c64_files_drain_retired(p);
		return;
	}
	pthread_mutex_lock(&p->thread_lock);
	bool only_self = !p->threads || (p->threads == c64_current_thread && !p->threads->next);
	pthread_mutex_unlock(&p->thread_lock);
	if (only_self) {
		c64_files_drain_retired(p);
		return;
	}
#ifndef C64_TSAN_ENABLED
	if (c64_host_membarrier_ready())
		c64_host_membarrier_private_expedited();
#endif
	/* Wait until every other thread has left the shared gate, interrupting any
		executing guest slices with SIGURG so long slices drain promptly. */
	unsigned spins = 0;
	for (;;) {
		uint32_t seq = __atomic_load_n(&p->gate_drain_seq, __ATOMIC_ACQUIRE);
		bool busy = false;
		pthread_mutex_lock(&p->thread_lock);
		for (c64_thread *t = p->threads; t; t = t->next) {
			if (t == c64_current_thread)
				continue;
			if (__atomic_load_n(&t->in_gate, __ATOMIC_SEQ_CST) != 0) {
				busy = true;
				if (__atomic_load_n(&t->executing, __ATOMIC_ACQUIRE) &&
					(spins == 0 || (spins & 3u) == 0))
					(void)pthread_kill(t->host, SIGURG);
			}
		}
		pthread_mutex_unlock(&p->thread_lock);
		if (!busy) {
			c64_files_drain_retired(p);
			return;
		}
		++spins;
		if (spins < 4) {
			sched_yield();
		} else {
			struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000};
			(void)syscall(SYS_futex, &p->gate_drain_seq, FUTEX_WAIT_PRIVATE, seq, &ts, nullptr, 0);
		}
	}
}

void c64_gate_release(c64_process *p) {
	__atomic_fetch_sub(&p->gate_writers, 1u, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&p->gate_cond);
	pthread_mutex_unlock(&p->gate_writer_lock);
}

static void wake_threads(c64_process *p) {
	for (c64_thread *t = p->threads; t; t = t->next)
		if (t != c64_current_thread)
			(void)pthread_kill(t->host, SIGURG);
}

static void wake_and_wait(c64_process *p) {
	wake_threads(p);
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_nsec += 10000000;
	if (until.tv_nsec >= 1000000000) {
		++until.tv_sec;
		until.tv_nsec -= 1000000000;
	}
	pthread_cond_timedwait(&p->thread_cond, &p->thread_lock, &until);
}

void c64_desktop_exit_group(c64_process *p, uint8_t code) {
	pthread_mutex_lock(&p->thread_lock);
	if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
		p->exit_status = code;
		__atomic_store_n(&p->exited, true, __ATOMIC_RELEASE);
	}
	wake_threads(p);
	pthread_cond_broadcast(&p->thread_cond);
	pthread_mutex_unlock(&p->thread_lock);
}

static void futex_thread_attach(c64_process *p, c64_thread *t) {
	if (!t)
		return;
	__atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELAXED);
	pthread_mutex_lock(&p->futex_wait_lock);
	t->futex_prev = nullptr;
	t->futex_next = p->futex_waiters;
	if (p->futex_waiters)
		p->futex_waiters->futex_prev = t;
	p->futex_waiters = t;
	pthread_mutex_unlock(&p->futex_wait_lock);
}

static void futex_thread_detach(c64_process *p, c64_thread *t) {
	if (!t)
		return;
	__atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELEASE);
	pthread_mutex_lock(&p->futex_wait_lock);
	if (t->futex_prev)
		t->futex_prev->futex_next = t->futex_next;
	else if (p->futex_waiters == t)
		p->futex_waiters = t->futex_next;
	if (t->futex_next)
		t->futex_next->futex_prev = t->futex_prev;
	t->futex_prev = nullptr;
	t->futex_next = nullptr;
	pthread_mutex_unlock(&p->futex_wait_lock);
}

/* Before replacing a direct mapping, wake siblings using its host futex keys
	and wait for them to leave the syscall while the VM is still locked. */
static void desktop_before_direct_unmap(void *ctx, uintptr_t start, uintptr_t end) {
	c64_process *p = ctx;
	c64_thread *self = c64_current_thread;
	unsigned total_woke = 0;
	for (;;) {
		uintptr_t addrs[64];
		pthread_t hosts[64];
		unsigned count = 0;
		pthread_mutex_lock(&p->futex_wait_lock);
		for (c64_thread *cur = p->futex_waiters; cur && count < 64u; cur = cur->futex_next) {
			if (cur == self)
				continue;
			uintptr_t u = __atomic_load_n(&cur->futex_host_addr, __ATOMIC_ACQUIRE);
			/* Zero means idle, even when an exact aperture starts at zero. */
			if (u && u >= start && u < end) {
				addrs[count] = u;
				hosts[count] = cur->host;
				++count;
			}
		}
		pthread_mutex_unlock(&p->futex_wait_lock);
		if (!count)
			break;
		total_woke += count;
		for (unsigned i = 0; i < count; ++i) {
			(void)syscall(SYS_futex, (void *)addrs[i], FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
			(void)syscall(SYS_futex, (void *)addrs[i], FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
			(void)pthread_kill(hosts[i], SIGURG);
		}
		sched_yield();
	}
	if (total_woke || crash_trace_target())
		c64_crash_log("craft64-crash: pid=%d direct_va_close woke_futex=%u\n", (int)getpid(),
						total_woke);
}

static c64_report_view run_thread(c64_thread *t, c64_budget budget) {
	c64_process *p = t->process;
	uint64_t total = 0;
	c64_report_view v = {.kind = C64_EXIT_PROCESS};
	bool allow_fast = !p->vm->remote && !p->trace && !p->services.clock;
	if (allow_fast) {
		t->engine->fast_syscall = c64_desktop_fast_syscall;
		t->engine->fast_syscall_opaque = t;
	}
	while (!t->exited && !__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
		if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) ||
			__atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE)) {
			c64_desktop_deliver(t);
			if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
				break;
		}
		c64_budget slice = budget;
		bool shared = __atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE);
		bool multi_live = __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1;
		bool async_slice = shared && multi_live && !budget.present && !p->vm->remote &&
							t->engine->jit && !t->engine->jit->exact;
		if (((shared && !async_slice) || p->fork_keep_slice) &&
			(!slice.present || slice.instructions > SLICE))
			slice = (c64_budget){true, SLICE};
		/* Guest threads run concurrently, each holding the gate shared. The
			address space cannot change while any of them executes. */
		c64_interrupt_clear();
		c64_gate_enter_shared(p, t);
		__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		bool valid = c64_rseq_resume(t);
		if (valid) {
			v = p->vm->remote ? c64_remote_run(p->vm->remote, t->engine, slice)
								: c64_engine_run(t->engine, slice);
			valid = c64_rseq_interrupt(t);
		}
		__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
		c64_gate_leave_shared(t);
		if (__atomic_load_n(&p->vm->gmalloc_grow_pending, __ATOMIC_ACQUIRE)) {
			const c64_thunk_hooks *th = __atomic_load_n(&p->vm->thunk_hooks, __ATOMIC_ACQUIRE);
			if (th && th->gmalloc_grow)
				th->gmalloc_grow(p->vm);
		}
		if (!valid) {
			if (c64_desktop_trace_crash())
				c64_crash_log("craft64-crash: pid=%d tid=%d rseq_invalid pc=0x%" PRIx64 "\n",
								(int)getpid(), t->tid, t->engine->context.pc.value);
			c64_desktop_exit_group(p, 139);
			v.kind = C64_EXIT_PROCESS;
			break;
		}
		total += v.instructions;
		if (budget.present)
			budget.instructions -= v.instructions;
		if (v.kind == C64_EXIT_LIMIT && (!budget.present || budget.instructions)) {
			v.kind = C64_EXIT_PROCESS;
			continue;
		}
		if (v.kind == C64_EXIT_BREAKPOINT) {
			if (c64_desktop_trace_crash())
				c64_crash_log(
					"craft64-crash: pid=%d tid=%d breakpoint pc=0x%" PRIx64 " lr=0x%" PRIx64
					" enc=0x%08" PRIx32 " x0=0x%" PRIx64 " x1=0x%" PRIx64 "\n",
					(int)getpid(), t->tid, t->engine->context.pc.value,
					t->engine->context.x[30], v.encoding, t->engine->context.x[0],
					t->engine->context.x[1]);
			c64_desktop_breakpoint(t);
			v.kind = C64_EXIT_PROCESS;
			continue;
		}
		if (v.kind == C64_EXIT_UNSUPPORTED || v.kind == C64_EXIT_EXCEPTION) {
			if (c64_desktop_trace_crash())
				c64_crash_log(
					"craft64-crash: pid=%d tid=%d sigill kind=%d pc=0x%" PRIx64
					" enc=0x%08" PRIx32 " lr=0x%" PRIx64 "\n",
					(int)getpid(), t->tid, (int)v.kind, t->engine->context.pc.value,
					v.encoding, t->engine->context.x[30]);
			if (c64_desktop_fault_signal(t, SIGILL, ILL_ILLOPC, t->engine->context.pc.value,
										C64_ACCESS_FETCH)) {
				v.kind = C64_EXIT_PROCESS;
				continue;
			}
		}
		if (v.kind == C64_EXIT_FAULT) {
			if (v.fault.kind == C64_FAULT_UNMAPPED || v.fault.kind == C64_FAULT_PROTECTION) {
				bool prot_fault = false, bus_fault = false;
				if (c64_sparse_demand_fault(p, v.fault.address.value, v.fault.access,
											&prot_fault, &bus_fault)) {
					v.kind = C64_EXIT_PROCESS;
					continue;
				}
				if (bus_fault)
					v.fault.kind = C64_FAULT_BUS;
				else if (prot_fault)
					v.fault.kind = C64_FAULT_PROTECTION;
			}
			unsigned sig = (v.fault.kind == C64_FAULT_ALIGNMENT || v.fault.kind == C64_FAULT_BUS)
								? SIGBUS
								: SIGSEGV;
			int code = v.fault.kind == C64_FAULT_ALIGNMENT    ? BUS_ADRALN
						: v.fault.kind == C64_FAULT_BUS       ? BUS_ADRERR
						: v.fault.kind == C64_FAULT_PROTECTION ? SEGV_ACCERR
																: SEGV_MAPERR;
			if (c64_desktop_fault_signal(t, sig, code, v.fault.address.value, v.fault.access)) {
				v.kind = C64_EXIT_PROCESS;
				continue;
			}
		}
		if (v.kind != C64_EXIT_SYSCALL) {
			if (c64_desktop_trace_crash())
				c64_crash_log(
					"craft64-crash: pid=%d tid=%d unhandled_exit kind=%d pc=0x%" PRIx64
					" enc=0x%08" PRIx32 " fault_kind=%d addr=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
					(int)getpid(), t->tid, (int)v.kind, t->engine->context.pc.value,
					v.encoding, (int)v.fault.kind, v.fault.address.value,
					t->engine->context.x[30]);
			break;
		}
		uint64_t *regs = t->engine->context.x;
		uint64_t orig_x0 = regs[0], sys_nr = regs[8];
		int64_t sys_rc = c64_syscall(p, v.svc_immediate, sys_nr, regs);
		if (sys_rc == -EINTR && !v.svc_immediate && c64_desktop_should_restart(t, sys_nr, regs)) {
			regs[0] = orig_x0;
			t->engine->context.pc.value -= 4u;
		} else {
			regs[0] = (uint64_t)sys_rc;
		}
		v.kind = C64_EXIT_PROCESS;
	}
	t->engine->fast_syscall = nullptr;
	t->engine->fast_syscall_opaque = nullptr;
	pthread_mutex_lock(&p->thread_lock);
	t->finished = true;
	pthread_cond_broadcast(&p->thread_cond);
	pthread_mutex_unlock(&p->thread_lock);
	v.instructions = total;
	return v;
}

static int store_tid(c64_process *p, uint64_t address, int tid, bool wake) {
	if (address % 4)
		return -EINVAL;
	c64_vm_rdlock(p->vm);
	void *ptr = c64_vm_host_ptr_locked(p->vm, address, 4, C64_ACCESS_WRITE);
	if (!ptr && p->sparse_count) {
		c64_vm_rdunlock(p->vm);
		if (c64_sparse_materialize_range(p, address, 4, C64_ACCESS_WRITE)) {
			c64_vm_rdlock(p->vm);
			ptr = c64_vm_host_ptr_locked(p->vm, address, 4, C64_ACCESS_WRITE);
		} else {
			return -EFAULT;
		}
	}
	if (ptr) {
		__atomic_store_n((int *)ptr, tid, __ATOMIC_RELEASE);
		if (wake)
			(void)syscall(SYS_futex, ptr, FUTEX_WAKE, 1, nullptr, nullptr, 0);
	}
	c64_vm_rdunlock(p->vm);
	return ptr ? 0 : -EFAULT;
}

static void handle_robust_entry(c64_process *p, uint64_t entry_addr, int64_t offset, bool pi, int tid) {
	if (!entry_addr)
		return;
	uint64_t faddr = (uint64_t)((int64_t)entry_addr + offset);
	if (faddr % 4)
		return;
	c64_vm_rdlock(p->vm);
	c64_page *pg = c64_futex_page(p->vm, faddr / C64_PAGE_SIZE, C64_PERM_WRITE);
	if (!pg) {
		c64_vm_rdunlock(p->vm);
		return;
	}
	uint32_t *u = (uint32_t *)(void *)(c64_page_data(p->vm, pg) + (faddr % C64_PAGE_SIZE));
	if (pi) {
		uint32_t cur = __atomic_load_n(u, __ATOMIC_ACQUIRE);
		if ((cur & FUTEX_TID_MASK) == (uint32_t)tid) {
			/* Linux FUTEX_UNLOCK_PI requires owner TID still set in the futex word. */
			if (syscall(SYS_futex, u, FUTEX_UNLOCK_PI, 0, nullptr, nullptr, 0) < 0) {
				uint32_t next = (cur & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
				if (__atomic_compare_exchange_n(u, &cur, next, false, __ATOMIC_ACQ_REL,
												__ATOMIC_ACQUIRE) &&
					(cur & FUTEX_WAITERS))
					(void)syscall(SYS_futex, u, FUTEX_WAKE, 1, nullptr, nullptr, 0);
			}
		}
	} else {
		uint32_t cur = __atomic_load_n(u, __ATOMIC_ACQUIRE);
		for (;;) {
			if ((cur & FUTEX_TID_MASK) != (uint32_t)tid)
				break;
			uint32_t next = (cur & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
			if (__atomic_compare_exchange_n(u, &cur, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				if (cur & FUTEX_WAITERS)
					(void)syscall(SYS_futex, u, FUTEX_WAKE, 1, nullptr, nullptr, 0);
				break;
			}
		}
	}
	c64_vm_rdunlock(p->vm);
}

static void exit_robust_list(c64_thread *t) {
	if (!t->robust_head || t->robust_head % 8)
		return;
	c64_process *p = t->process;
	struct {
		uint64_t list_next;
		int64_t futex_offset;
		uint64_t list_op_pending;
	} head;
	if (!c64_desktop_read(p, t->robust_head, &head, sizeof(head)))
		return;
	uint64_t pending = head.list_op_pending;
	bool pending_pi = (pending & 1u) != 0;
	pending &= ~UINT64_C(1);
	uint64_t entry = head.list_next;
	unsigned count = 0;
	while (entry && entry != t->robust_head && count < 2048u) {
		bool pi = (entry & 1u) != 0;
		uint64_t addr = entry & ~UINT64_C(1);
		uint64_t next = 0;
		if (!c64_desktop_read(p, addr, &next, sizeof(next)))
			break;
		if (addr != pending)
			handle_robust_entry(p, addr, head.futex_offset, pi, t->tid);
		entry = next;
		++count;
	}
	if (pending)
		handle_robust_entry(p, pending, head.futex_offset, pending_pi, t->tid);
	t->robust_head = 0;
}

static void clear_tid(c64_thread *t) {
	exit_robust_list(t);
	if (t->clear_child_tid)
		(void)store_tid(t->process, t->clear_child_tid, 0, true);
}

typedef struct {
	c64_thread *thread;
	uint64_t parent_tid, child_tid;
	int tid;
} startup;

static const uint64_t C64_IDLE_JIT_TTL_NS = UINT64_C(10) * 1000000000u;

static unsigned idle_jit_cap(void) {
	uint64_t avail = c64_host_memory_available();
	if (avail && avail < (UINT64_C(512) << 20))
		return 1;
	if (avail && avail < (UINT64_C(2) << 30))
		return 2;
	return 4;
}

static unsigned jit_pool_evict_stale(c64_process *p, uint64_t now_ns, c64_jit *reclaim[16],
									unsigned reclaim_n) {
	unsigned kept = 0;
	for (unsigned i = 0; i < p->jit_pool_count; ++i) {
		if (now_ns > p->jit_pool_idle_ns[i] &&
			now_ns - p->jit_pool_idle_ns[i] >= C64_IDLE_JIT_TTL_NS && reclaim_n < 16u) {
			reclaim[reclaim_n++] = p->jit_pool[i];
		} else {
			p->jit_pool[kept] = p->jit_pool[i];
			p->jit_pool_idle_ns[kept] = p->jit_pool_idle_ns[i];
			++kept;
		}
	}
	p->jit_pool_count = kept;
	return reclaim_n;
}

void c64_desktop_maybe_trim_idle(c64_process *p) {
	if (!p || !p->desktop || !p->locks_ready)
		return;
	static thread_local unsigned tls_trim_calls;
	if ((tls_trim_calls++ & 1023u) != 0u)
		return;
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) != 0)
		return;
	uint64_t now_ns = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
	static thread_local uint64_t tls_last_trim_ns;
	if (now_ns > tls_last_trim_ns && now_ns - tls_last_trim_ns >= UINT64_C(5) * 1000000000u) {
		tls_last_trim_ns = now_ns;
		c64_host_scratch_trim();
	}
	uint64_t prev = __atomic_load_n(&p->last_idle_trim_ns, __ATOMIC_RELAXED);
	if (now_ns <= prev || now_ns - prev < UINT64_C(10) * 1000000000u)
		return;
	if (!__atomic_compare_exchange_n(&p->last_idle_trim_ns, &prev, now_ns, false, __ATOMIC_ACQ_REL,
									__ATOMIC_RELAXED))
		return;
	if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
		return;
	c64_jit *reclaim[16];
	unsigned reclaim_n = 0;
	bool detached = false;
	pthread_mutex_lock(&p->thread_lock);
	if (p->fork_pool_stale) {
		detached = true;
		while (p->jit_pool_count && reclaim_n < 16u)
			reclaim[reclaim_n++] = p->jit_pool[--p->jit_pool_count];
		p->fork_pool_stale = false;
	} else if (!p->fork_child && p->jit_pool_count) {
		reclaim_n = jit_pool_evict_stale(p, c64_monotonic_ns(), reclaim, 0);
	}
	pthread_mutex_unlock(&p->thread_lock);
	for (unsigned ri = 0; ri < reclaim_n; ++ri) {
		if (detached)
			c64_jit_destroy_detached(reclaim[ri]);
		else
			c64_jit_destroy(reclaim[ri]);
	}
	(void)c64_arena_pool_trim(1);
#ifdef __GLIBC__
	(void)malloc_trim(0);
#endif
}

static void *worker(void *opaque) {
	startup *start = opaque;
	c64_thread *t = start->thread;
	c64_process *p = t->process;
	c64_current_thread = t;
	t->tid = (int)syscall(SYS_gettid);
	t->host = pthread_self();
	/* A pooled JIT can enter an existing chain without publishing a single
		new block. Fence on the receiving hart before its first native call. */
	if (t->engine->jit)
		t->engine->jit->icache_dirty = true;
	futex_thread_attach(p, t);
	if (start->parent_tid)
		(void)store_tid(p, start->parent_tid, t->tid, false);
	if (start->child_tid)
		(void)store_tid(p, start->child_tid, t->tid, false);
	pthread_mutex_lock(&p->thread_lock);
	t->next = p->threads;
	p->threads = t;
	start->tid = t->tid;
	pthread_cond_broadcast(&p->thread_cond);
	pthread_mutex_unlock(&p->thread_lock);
	c64_report_view v = run_thread(t, (c64_budget){0});
	if (v.kind != C64_EXIT_PROCESS) {
		pthread_mutex_lock(&p->thread_lock);
		if (!p->thread_failure.has_instruction && p->thread_failure.kind == C64_EXIT_BLOCK)
			p->thread_failure = v;
		pthread_mutex_unlock(&p->thread_lock);
		c64_desktop_exit_group(p, v.kind == C64_EXIT_FAULT ? 139 : 132);
	}
	clear_tid(t);
	pthread_mutex_lock(&p->thread_lock);
	if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
		bool running;
		do {
			running = false;
			for (c64_thread *other = p->threads; other; other = other->next)
				running |= !other->finished;
			if (running)
				wake_and_wait(p);
		} while (running);
	}
	pthread_mutex_unlock(&p->thread_lock);
	futex_thread_detach(p, t);
	pthread_mutex_lock(&p->thread_lock);
	/* Fork snapshots the surviving threads' caches under thread_lock. */
	if (t->engine && t->engine->jit)
		c64_jit_drain_gmalloc(t->engine->jit, p->vm);
	pthread_mutex_lock(&p->fd_lock);
	c64_thread **link = &p->threads;
	while (*link != t)
		link = &(*link)->next;
	*link = t->next;
	c64_fd_table_release(p, t->files);
	pthread_mutex_unlock(&p->fd_lock);
	bool had_jit = t->engine && t->engine->jit;
	/* Still under thread_lock. A pooled JIT keeps its code, never its counters. */
	if (had_jit) {
		c64_jit *wj = t->engine->jit;
		c64_jit_drain_counters(&p->worker_stats, wj);
		p->worker_reactivated += wj->reactivated_blocks;
		p->worker_cold += wj->recompile_cold;
		p->worker_source += wj->recompile_source;
		p->worker_epoch += wj->recompile_epoch;
		wj->reactivated_blocks = 0;
		wj->recompile_cold = 0;
		wj->recompile_source = 0;
		wj->recompile_epoch = 0;
	}
	unsigned pool_cap = idle_jit_cap();
	uint64_t now_ns = c64_monotonic_ns();
	c64_jit *reclaim[16];
	unsigned reclaim_n = 0;
	if (!p->fork_child && !p->fork_pool_stale)
		reclaim_n = jit_pool_evict_stale(p, now_ns, reclaim, reclaim_n);
	if (t->engine && t->engine->jit && !__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) &&
		!p->fork_pool_stale && !t->engine->jit->perf_map && !t->engine->jit->exact &&
		p->jit_pool_count < pool_cap) {
		t->engine->jit->engine = nullptr;
		p->jit_pool[p->jit_pool_count] = t->engine->jit;
		p->jit_pool_idle_ns[p->jit_pool_count] = now_ns;
		++p->jit_pool_count;
		t->engine->jit = nullptr;
	}
	if (!p->fork_child && !p->fork_pool_stale) {
		while (p->jit_pool_count > pool_cap && reclaim_n < 16u)
			reclaim[reclaim_n++] = p->jit_pool[--p->jit_pool_count];
	}
	c64_engine *dead_engine = t->engine;
	t->engine = nullptr;
	c64_desktop_clear_pending(t);
	free(t);
	c64_current_thread = nullptr;
	unsigned rem = __atomic_sub_fetch(&p->live_threads, 1, __ATOMIC_RELEASE);
	if (p->fork_child && !rem) {
		uint64_t compiles = p->worker_stats.jit.compile_requests;
		uint64_t hits = p->worker_stats.jit.pack_hits;
		uint64_t reactivated = p->worker_reactivated;
		uint64_t cold = p->worker_cold;
		uint64_t source = p->worker_source;
		uint64_t epoch = p->worker_epoch;
		pthread_mutex_unlock(&p->thread_lock);
		if (p->run.loader_timing && had_jit)
			c64_diagnostic("desktop_child=%d compile_requests=%" PRIu64 " pack_hits=%" PRIu64
							" reactivated=%" PRIu64 " cold=%" PRIu64 " source=%" PRIu64
							" epoch=%" PRIu64 " exec_dispatch_ns=0",
							(int)getpid(), compiles, hits, reactivated, cold, source, epoch);
		_exit(p->exit_status);
	}
	pthread_cond_broadcast(&p->thread_cond);
	pthread_mutex_unlock(&p->thread_lock);
	c64_engine_destroy(dead_engine);
	for (unsigned ri = 0; ri < reclaim_n; ++ri)
		c64_jit_destroy(reclaim[ri]);
	if (reclaim_n) {
		(void)c64_arena_pool_trim(2);
#ifdef __GLIBC__
		(void)malloc_trim(0);
#endif
	}
	return nullptr;
}

c64_report_view c64_desktop_run(c64_process *p, c64_budget budget) {
	c64_thread main = {.process = p,
						.engine = p->engine,
						.tid = (int)syscall(SYS_gettid),
						.host = pthread_self(),
						.altstack = {[8] = 2}};
	bool previous_counter = p->engine->wall_clock_counter;
	p->engine->wall_clock_counter = true;
	p->vm->wall_clock = !p->services.clock;
	p->vm->before_direct_unmap = desktop_before_direct_unmap;
	p->vm->before_direct_unmap_ctx = p;
	c64_thread *previous = c64_current_thread;
	c64_current_thread = &main;
	if (p->fd_table)
		p->fd_table->users = 1;
	main.files = p->fd_table;
	p->threads = &main;
	__atomic_store_n(&p->live_threads, 1, __ATOMIC_RELEASE);
	futex_thread_attach(p, &main);
	char saved_name[16] = {0};
	bool restore_name = false;
	if (p->exe_path && *p->exe_path) {
		restore_name = prctl(PR_GET_NAME, saved_name, 0, 0, 0) == 0;
		const char *slash = strrchr(p->exe_path, '/');
		const char *base = slash && slash[1] ? slash + 1 : p->exe_path;
		size_t n = strnlen(base, sizeof(p->name) - 1);
		memset(p->name, 0, sizeof(p->name));
		memcpy(p->name, base, n);
		(void)prctl(PR_SET_NAME, p->name, 0, 0, 0);
	}
	pthread_mutex_lock(&signal_lock);
	if (!users++) {
		struct sigaction action = {.sa_sigaction = interrupt_wait, .sa_flags = SA_SIGINFO};
		sigemptyset(&action.sa_mask);
		sigaction(SIGURG, &action, &old_urgent);
	}
	pthread_mutex_unlock(&signal_lock);
	sigset_t saved;
	pthread_sigmask(SIG_SETMASK, nullptr, &saved);
	memcpy(&main.sigmask, &saved, sizeof(main.sigmask));
	c64_desktop_init_signals(p);
	sigset_t interrupt;
	sigemptyset(&interrupt);
	sigaddset(&interrupt, SIGURG);
	sigaddset(&interrupt, SIGSEGV);
	sigaddset(&interrupt, SIGBUS);
	pthread_sigmask(SIG_UNBLOCK, &interrupt, nullptr);
	c64_report_view v = run_thread(&main, budget);
	if (v.kind != C64_EXIT_PROCESS)
		c64_desktop_exit_group(p, 125);
	clear_tid(&main);
	if (p->fork_child && !p->vfork_share_vm && p->vfork_pipe_fd < 0 && !p->run.loader_timing &&
		__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) <= 1)
		_exit(p->exit_status);
	pthread_mutex_lock(&p->fd_lock);
	if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) ||
		__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) <= 1)
		p->destroying_fds = true;
	c64_fd_table_release(p, main.files);
	main.files = nullptr;
	pthread_mutex_unlock(&p->fd_lock);
	pthread_mutex_lock(&p->thread_lock);
	while (__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1) {
		if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
			pthread_cond_wait(&p->thread_cond, &p->thread_lock);
		} else {
			wake_and_wait(p);
		}
	}
	if (p->thread_failure.kind != C64_EXIT_BLOCK)
		v = p->thread_failure;
	v.process_status = p->exit_status;
	if (p->fork_child) {
		bool had_jit = main.engine->jit != nullptr;
		uint64_t compiles = p->worker_stats.jit.compile_requests +
							(had_jit ? main.engine->jit->stats.compile_requests : 0);
		uint64_t hits = p->worker_stats.jit.pack_hits +
						(had_jit ? main.engine->jit->stats.pack_hits : 0);
		uint64_t reactivated = p->worker_reactivated +
								(had_jit ? main.engine->jit->reactivated_blocks : 0);
		uint64_t cold = p->worker_cold + (had_jit ? main.engine->jit->recompile_cold : 0);
		uint64_t source = p->worker_source + (had_jit ? main.engine->jit->recompile_source : 0);
		uint64_t epoch = p->worker_epoch + (had_jit ? main.engine->jit->recompile_epoch : 0);
		uint64_t dispatch_ns = had_jit ? main.engine->jit->exec_dispatch_ns : 0;
		pthread_mutex_unlock(&p->thread_lock);
		if (p->run.loader_timing && had_jit)
			c64_diagnostic("desktop_child=%d compile_requests=%" PRIu64 " pack_hits=%" PRIu64
							" reactivated=%" PRIu64 " cold=%" PRIu64 " source=%" PRIu64
							" epoch=%" PRIu64 " exec_dispatch_ns=%" PRIu64,
							(int)getpid(), compiles, hits, reactivated, cold, source, epoch,
							dispatch_ns);
		_exit(v.process_status);
	}
	bool report_memory = p->run.loader_timing;
	size_t active_jits = 0, active_jit_bytes = 0, idle_jits = 0, idle_jit_bytes = 0;
	if (report_memory) {
		if (main.engine && main.engine->jit) {
			active_jits = 1;
			active_jit_bytes = c64_jit_memory_bytes(main.engine->jit);
		}
		idle_jits = p->jit_pool_count;
		for (unsigned pi = 0; pi < p->jit_pool_count; ++pi)
			idle_jit_bytes += c64_jit_memory_bytes(p->jit_pool[pi]);
	}
	c64_desktop_clear_pending(&main);
	p->threads = nullptr;
	__atomic_store_n(&p->live_threads, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&p->thread_lock);
	if (report_memory) {
		size_t arena_pool = 0, arena_pool_bytes = 0, memo_entries = 0, memo_bytes = 0;
		c64_arena_pool_stats(&arena_pool, &arena_pool_bytes);
		c64_memo_stats(&memo_entries, &memo_bytes);
		c64_diagnostic("desktop_memory=%d active_jits=%zu active_jit_bytes=%zu "
						"idle_jits=%zu idle_jit_bytes=%zu arena_pool=%zu arena_pool_bytes=%zu "
						"memo_entries=%zu memo_bytes=%zu",
						(int)getpid(), active_jits, active_jit_bytes, idle_jits, idle_jit_bytes,
						arena_pool, arena_pool_bytes, memo_entries, memo_bytes);
	}
	futex_thread_detach(p, &main);
	pthread_sigmask(SIG_SETMASK, &saved, nullptr);
	pthread_mutex_lock(&signal_lock);
	if (!--users) {
		sigaction(SIGURG, &old_urgent, nullptr);
		c64_desktop_reset_host_signals(p, false);
	}
	pthread_mutex_unlock(&signal_lock);
	c64_current_thread = previous;
	p->vm->before_direct_unmap = nullptr;
	p->vm->before_direct_unmap_ctx = nullptr;
	p->engine->wall_clock_counter = previous_counter;
	if (restore_name && !p->fork_child)
		(void)prctl(PR_SET_NAME, saved_name, 0, 0, 0);
	return v;
}

int64_t c64_desktop_clone_task(c64_process *p, const struct clone_args *cl) {
	c64_thread *cur = c64_current_thread;
	uint64_t flags = cl->flags;
	const uint64_t ns_mask = 0x80u /* CLONE_NEWTIME */ | CLONE_NEWUSER | CLONE_NEWPID |
							CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWCGROUP;
	uint64_t ns_flags = flags & ns_mask;
	if (flags & (CLONE_PARENT | CLONE_PTRACE))
		return -EINVAL;
	if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND))
		return -EINVAL;
	if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))
		return -EINVAL;
	if ((flags & UINT64_C(0x100000000)) && (flags & CLONE_SIGHAND)) /* CLONE_CLEAR_SIGHAND */
		return -EINVAL;
#ifdef CLONE_PIDFD
	if ((flags & CLONE_PIDFD) && (flags & CLONE_THREAD))
		return -EINVAL;
#endif
	if (ns_flags && (flags & (CLONE_THREAD | CLONE_VM)))
		return -EINVAL;
	if (!(flags & CLONE_THREAD) && (flags & CLONE_FILES))
		return -EINVAL;
	if (!cur || p->vm->remote)
		return -ENOSYS;
	if ((flags & CLONE_CHILD_SETTID) &&
		c64_vm_probe(p->vm, cl->child_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
		(!c64_sparse_materialize_range(p, cl->child_tid, 4, C64_ACCESS_WRITE) ||
		c64_vm_probe(p->vm, cl->child_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
		return -EFAULT;
	if ((flags & CLONE_PARENT_SETTID) &&
		c64_vm_probe(p->vm, cl->parent_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
		(!c64_sparse_materialize_range(p, cl->parent_tid, 4, C64_ACCESS_WRITE) ||
		c64_vm_probe(p->vm, cl->parent_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
		return -EFAULT;
#ifdef CLONE_PIDFD
	if ((flags & CLONE_PIDFD) &&
		c64_vm_probe(p->vm, cl->pidfd, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
		(!c64_sparse_materialize_range(p, cl->pidfd, 4, C64_ACCESS_WRITE) ||
		c64_vm_probe(p->vm, cl->pidfd, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
		return -EFAULT;
#endif
	if (!(flags & CLONE_THREAD) && (!(flags & CLONE_VM) || (flags & CLONE_VFORK))) {
		bool wait_vfork = (flags & CLONE_VFORK) != 0;
		bool vfork_share_vm = wait_vfork && (flags & CLONE_VM) != 0;
		int vfork_fd[2] = {-1, -1};
		if (wait_vfork && pipe2(vfork_fd, O_CLOEXEC) != 0)
			return -errno;
		bool timing = p->run.loader_timing;
		uint64_t start = timing ? c64_monotonic_ns() : 0;
		c64_gate_exclusive(p);
		uint64_t gated = timing ? c64_monotonic_ns() : 0;
		pthread_mutex_lock(&p->thread_lock);
		c64_backend *backend = cur->engine->jit ? cur->engine->jit->backend : nullptr;
		bool pool_paused = backend && backend->pool && c64_pool_prefork(backend->pool);
		bool restart_pool = backend && backend->pool && !pool_paused;
		if (restart_pool) {
			c64_pool_close(backend->pool);
			backend->pool = nullptr;
		}
		c64_vm_wrlock(p->vm);
		pthread_mutex_lock(&p->fd_lock);
		/* Keep the parent's direct aperture memfd open across fork() so parent
			threads blocked in SYS_futex on private pages never lose their futex
			key. Snapshot and detach the shared memfd in the child before
			unblocking the parent via a close-on-exec sync pipe. */
		bool direct = p->vm->direct.mapping != nullptr;
		c64_va_mode va_mode = cur->engine->jit
								? cur->engine->jit->va_mode
								: (!c64_native_available() ? p->run.va_mode : C64_VA_PORTABLE);
		uint64_t vfork_base_mut = __atomic_load_n(&p->vm->mutation, __ATOMIC_ACQUIRE);
		if (direct && vfork_share_vm && !c64_direct_materialize_memfd(p->vm))
			c64_direct_close(p->vm, true);
		direct = p->vm->direct.mapping != nullptr;
		bool need_sync = direct && (vfork_share_vm || p->vm->direct_has_memfd);
		int sync_fd[2] = {-1, -1};
		bool keep_parent_direct = direct && (!need_sync || pipe2(sync_fd, O_CLOEXEC) == 0);
		if (direct && !keep_parent_direct)
			c64_direct_close(p->vm, true);
		if (cur->engine && cur->engine->jit)
			c64_jit_prefork(cur->engine->jit);
		c64_memo_prefork();
		c64_jit_pool_prefork();
		uint64_t prepared = timing ? c64_monotonic_ns() : 0;
		/* A separate address space can still share cwd, root and umask. */
		uint64_t host_flags = ns_flags | (flags & CLONE_FS);
		bool raw_clone = host_flags || (cl->exit_signal & 0xffu) != (uint64_t)SIGCHLD;
		pid_t pid;
		if (ns_flags & 0x80u) {
#ifdef SYS_clone3
			struct clone_args hcl = {.flags = host_flags, .exit_signal = cl->exit_signal & 0xffu};
			pid = (pid_t)syscall(SYS_clone3, &hcl, sizeof(hcl));
#else
			errno = EINVAL;
			pid = -1;
#endif
		} else if (raw_clone) {
			pid = (pid_t)syscall(SYS_clone, host_flags | (cl->exit_signal & 0xffu), 0,
								nullptr, nullptr, 0);
		} else {
			pid = fork();
		}
		int fork_error = errno;
		/* Neither raw clone syscall runs the pthread_atfork child handler. */
		if (pid == 0 && raw_clone)
			c64_host_scratch_fork_child();
		c64_jit_pool_postfork(pid == 0);
		if (pool_paused) {
			c64_pool_postfork(backend->pool, pid == 0);
			if (pid == 0)
				backend->pool = nullptr;
		}
		if (pid != 0)
			c64_memo_postfork_parent();
		if (pid == 0) {
			bool direct_kept = false;
			c64_fork_copy copy = {0};
			uint64_t child = timing ? c64_monotonic_ns() : 0;
			if (keep_parent_direct) {
				if (need_sync)
					close(sync_fd[0]);
				if (vfork_share_vm) {
					direct_kept = c64_direct_vfork_child(p->vm);
					if (!direct_kept)
						c64_direct_close(p->vm, true);
				} else {
					direct_kept = c64_direct_fork_child(p->vm, timing ? &copy : nullptr);
					if (!direct_kept)
						c64_direct_close(p->vm, true);
					++p->vm->mapping_epoch;
				}
				if (need_sync)
					close(sync_fd[1]);
			}
			uint64_t detached = timing ? c64_monotonic_ns() : 0;
			/* With the pool detached, the child translates its path to exec synchronously. */
			c64_memo_fork_child();
			pthread_mutex_unlock(&p->fd_lock);
			c64_vm_unlock(p->vm);
			pthread_mutex_unlock(&p->thread_lock);
			c64_gate_release(p);
			/* The child has one thread. Its VM returns to single-thread mode,
				which also lets its JIT reopen the aperture. */
			__atomic_store_n(&p->vm->threaded, false, __ATOMIC_RELEASE);
			c64_gate_init(p);
			cur->in_gate = 0;
			cur->executing = false;
			p->fd_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
			p->thread_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
			p->futex_wait_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
			cur->futex_host_addr = 0;
			cur->futex_prev = nullptr;
			cur->futex_next = nullptr;
			p->futex_waiters = cur;
			p->thread_cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
			p->vm->lock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
			signal_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
			if (!vfork_share_vm)
				c64_vm_apply_fork_advice(p);
			if (__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE) & 2u) /* PR_MDWE_NO_INHERIT */
				__atomic_store_n(&p->mdwe_flags, 0, __ATOMIC_RELEASE);
			if (wait_vfork) {
				close(vfork_fd[0]);
				if (p->vfork_pipe_fd >= 0)
					close(p->vfork_pipe_fd);
				p->vfork_pipe_fd = vfork_fd[1];
				p->vfork_share_vm = vfork_share_vm;
				p->vfork_base_mut = vfork_base_mut;
			} else {
				p->vfork_share_vm = false;
			}
			if (flags & UINT64_C(0x100000000)) { /* CLONE_CLEAR_SIGHAND */
				c64_desktop_reset_host_signals(p, true);
				for (unsigned s = 0; s < 64; ++s)
					if (c64_load_le64(p->actions[s]) > 1)
						memset(p->actions[s], 0, sizeof(p->actions[s]));
			}
			users = 1;
			p->fork_child = true;
			p->worker_stats = (c64_jit_totals){0};
			p->worker_reactivated = 0;
			p->worker_cold = 0;
			p->worker_source = 0;
			p->worker_epoch = 0;
			p->fork_keep_slice = false;
			__atomic_store_n(&p->live_threads, 1, __ATOMIC_RELEASE);
			if (cur->engine && cur->engine->jit) {
				cur->engine->jit->stats = (c64_jit_stats){0};
				cur->engine->jit->cache_stats = (c64_cache_stats){0};
				cur->engine->jit->reactivated_blocks = 0;
				cur->engine->jit->recompile_cold = 0;
				cur->engine->jit->recompile_source = 0;
				cur->engine->jit->recompile_epoch = 0;
				cur->engine->jit->exec_ready_time = 0;
				cur->engine->jit->exec_dispatch_ns = 0;
				if (!direct_kept || !c64_jit_fork_child_keep(cur->engine->jit, p->vm))
					c64_jit_fork_child(cur->engine->jit);
				else if (!(cur->engine->jit->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)))
					p->fork_keep_slice = true;
			}
			bool had_others = false;
			for (c64_thread *other = p->threads; other; other = other->next) {
				if (other == cur)
					continue;
				had_others = true;
				if (other->active_call) {
					c64_desktop_call *call = other->active_call;
					for (size_t i = 0; call->files && i < call->count; ++i)
						c64_file_release(p, call->files[i]);
					if (call->files && call->files != call->inline_files)
						free(call->files);
				}
				if (other->active_fast_file)
					c64_file_release(p, other->active_fast_file);
				if (other->files)
					c64_fd_table_release(p, other->files);
				if (other->engine && other->engine->jit) {
					if (other->engine->jit->backend)
						other->engine->jit->backend->pool = nullptr;
					/* A vfork child owns a copy of the cache heads, but the
						chunks and slab headers still belong to the live parent.
						Discard the copied heads without relinking any chunks. */
					if (vfork_share_vm)
						c64_jit_drain_gmalloc(other->engine->jit, nullptr);
					c64_jit_destroy(other->engine->jit);
					other->engine->jit = nullptr;
				}
			}
			if (p->jit_pool_count)
				p->fork_pool_stale = true;
#ifdef __GLIBC__
			if (had_others)
				(void)malloc_trim(0);
#else
			(void)had_others;
#endif
			c64_desktop_clear_pending(cur);
			/* Linux preserves rseq registration across ordinary fork (reset on CLONE_VM / exec). */
			if (vfork_share_vm) {
				cur->rseq_area = 0;
				cur->rseq_sig = 0;
			}
			cur->robust_head = 0;
			p->robust_head = 0;
			p->threads = cur;
			cur->next = nullptr;
			cur->host = pthread_self();
			cur->tid = (int)syscall(SYS_gettid);
			cur->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? cl->child_tid : 0;
			if (flags & CLONE_CHILD_SETTID)
				(void)store_tid(p, cl->child_tid, cur->tid, false);
			if (cl->stack)
				cur->engine->context.sp = cl->stack + cl->stack_size;
			if (flags & CLONE_SETTLS)
				cur->engine->context.tpidr_el0 = cl->tls;
			if (timing)
				c64_diagnostic("desktop_fork=%d gate_ns=%" PRIu64 " prepare_ns=%" PRIu64
								" fork_ns=%" PRIu64 " detach_ns=%" PRIu64 " copied_bytes=%" PRIu64
								" remaps=%" PRIu64 " direct_kept=%u child_ready_ns=%" PRIu64,
								cur->tid, gated - start, prepared - gated, child - prepared,
								detached - child, copy.bytes, copy.remaps, (unsigned)direct_kept,
								c64_monotonic_ns() - start);
		} else {
			if (keep_parent_direct) {
				if (need_sync) {
					close(sync_fd[1]);
					if (pid > 0) {
						char done;
						while (read(sync_fd[0], &done, 1) < 0 && errno == EINTR) {
						}
					}
					close(sync_fd[0]);
				}
			} else if (direct && __atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE)) {
				/* Fallback when pipe2 failed: reopen the aperture while other
					threads are stopped and make every JIT resynchronize. */
				c64_direct_open(p->vm, va_mode);
				++p->vm->mapping_epoch;
			}
			if (restart_pool)
				(void)c64_pool_open(&p->run, &backend->pool);
			pthread_mutex_unlock(&p->fd_lock);
			c64_vm_unlock(p->vm);
			pthread_mutex_unlock(&p->thread_lock);
			c64_gate_release(p);
			if (wait_vfork)
				close(vfork_fd[1]);
			if (pid < 0) {
				if (wait_vfork)
					close(vfork_fd[0]);
				return -fork_error;
			}
			if (flags & CLONE_PARENT_SETTID)
				(void)store_tid(p, cl->parent_tid, pid, false);
#if defined(CLONE_PIDFD) && defined(SYS_pidfd_open)
			if (flags & CLONE_PIDFD) {
				int pfd = (int)syscall(SYS_pidfd_open, pid, 0u);
				if (pfd >= 0) {
					int gpfd = c64_desktop_install(p, pfd, true, 0);
					if (gpfd >= 0)
						(void)store_tid(p, cl->pidfd, gpfd, false);
				}
			}
#endif
			if (wait_vfork)
				c64_vfork_wait_parent(p, vfork_fd[0], vfork_share_vm);
		}
		return pid;
	}
	if (!(flags & CLONE_THREAD) || !(flags & CLONE_VM))
		return -EINVAL;
	c64_thread *t = calloc(1, sizeof(*t));
	if (!t)
		return -ENOMEM;
	/* From now on the VM is shared by parallel guest threads. Each thread
		keeps the Direct-VA aperture and gets its own JIT. Pre-initialize
		gmalloc before publishing threaded=true so hot-path allocations
		observe gm without per-call acquire barriers. */
	const c64_thunk_hooks *th = __atomic_load_n(&p->vm->thunk_hooks, __ATOMIC_ACQUIRE);
	if (th && th->gmalloc_prepare)
		th->gmalloc_prepare(p->vm);
	__atomic_store_n(&p->vm->threaded, true, __ATOMIC_RELEASE);
	struct c64_jit *pooled = nullptr;
	pthread_mutex_lock(&p->thread_lock);
	if (p->fork_pool_stale) {
		for (unsigned pi = 0; pi < p->jit_pool_count; ++pi) {
			if (p->jit_pool[pi]->backend)
				p->jit_pool[pi]->backend->pool = nullptr;
			c64_jit_destroy(p->jit_pool[pi]);
			p->jit_pool[pi] = nullptr;
		}
		p->jit_pool_count = 0;
		p->fork_pool_stale = false;
	}
	c64_jit *stale[16];
	unsigned stale_n = 0;
	if (p->jit_pool_count) {
		if (!p->fork_child)
			stale_n = jit_pool_evict_stale(p, c64_monotonic_ns(), stale, 0);
		if (p->jit_pool_count)
			pooled = p->jit_pool[--p->jit_pool_count];
	}
	pthread_mutex_unlock(&p->thread_lock);
	for (unsigned si = 0; si < stale_n; ++si)
		c64_jit_destroy(stale[si]);
	if (stale_n)
		(void)c64_arena_pool_trim(4);
	if (c64_engine_create_thread_with_jit(cur->engine, pooled, &t->engine) != C64_OK) {
		if (pooled) {
			pthread_mutex_lock(&p->thread_lock);
			if (p->jit_pool_count < sizeof(p->jit_pool) / sizeof(p->jit_pool[0])) {
				p->jit_pool[p->jit_pool_count] = pooled;
				p->jit_pool_idle_ns[p->jit_pool_count] = c64_monotonic_ns();
				++p->jit_pool_count;
			} else {
				c64_jit_destroy(pooled);
			}
			pthread_mutex_unlock(&p->thread_lock);
		}
		free(t);
		return -ENOMEM;
	}
	t->process = p;
	t->sigmask = __atomic_load_n(&cur->sigmask, __ATOMIC_ACQUIRE);
	t->sve_vl_inherit = cur->sve_vl_inherit;
	t->sve_vl_onexec = cur->sve_vl_onexec;
	t->altstack[8] = 2;
	if (cl->stack)
		t->engine->context.sp = cl->stack + cl->stack_size;
	t->engine->context.x[0] = 0;
	if (flags & CLONE_SETTLS)
		t->engine->context.tpidr_el0 = cl->tls;
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_child_tid = cl->child_tid;
	startup start = {.thread = t,
					.parent_tid = flags & CLONE_PARENT_SETTID ? cl->parent_tid : 0,
					.child_tid = flags & CLONE_CHILD_SETTID ? cl->child_tid : 0};
	pthread_mutex_lock(&p->fd_lock);
	if (flags & CLONE_FILES) {
		t->files = cur->files;
		++t->files->users;
	} else
		t->files = c64_fd_table_copy(cur->files);
	pthread_mutex_unlock(&p->fd_lock);
	if (!t->files) {
		c64_engine_destroy(t->engine);
		free(t);
		return -ENOMEM;
	}
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	/* Wide RVV signal frames scale with 32 * vlenb (~67 KiB at VLEN=16384).
		Ensure host worker stacks have >=8x signal-frame headroom on small-stack libcs/ulimits. */
	c64_host_caps caps = c64_host_capabilities();
	if (caps.vlenb >= 128u) {
		size_t min_stack = (size_t)caps.vlenb * 32u * 8u + 131072u;
		size_t cur_stack = 0;
		if (pthread_attr_getstacksize(&attr, &cur_stack) == 0 && cur_stack < min_stack)
			(void)pthread_attr_setstacksize(&attr, min_stack);
	}
	pthread_mutex_lock(&p->thread_lock);
	pthread_t host;
	int err = pthread_create(&host, &attr, worker, &start);
	pthread_attr_destroy(&attr);
	if (!err) {
		__atomic_add_fetch(&p->live_threads, 1, __ATOMIC_RELEASE);
		while (!start.tid)
			pthread_cond_wait(&p->thread_cond, &p->thread_lock);
	}
	pthread_mutex_unlock(&p->thread_lock);
	if (err) {
		pthread_mutex_lock(&p->fd_lock);
		c64_fd_table_release(p, t->files);
		pthread_mutex_unlock(&p->fd_lock);
		c64_engine_destroy(t->engine);
		free(t);
	}
	return err ? -err : start.tid;
}

#endif
