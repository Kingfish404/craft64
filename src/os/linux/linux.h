#ifndef C64_LINUX_H
#define C64_LINUX_H

/* Clang preincludes these declarations only for the desktop lock checks.
	The desktop sources define _GNU_SOURCE before their first system header. */
#if defined(__clang__) && defined(__linux__)
#define _GNU_SOURCE
#include "core/base/lock_annot.h"
#include "os/linux/desktop.h"

/* Use the original pthread objects as capabilities. These casts appear
	only in attributes and preserve each process's distinct lock identity. */
#define C64_LINUX_MUTEX(m) (*(c64_mutex *)&(m))
int pthread_mutex_lock(pthread_mutex_t *m) C64_ACQUIRE(*(c64_mutex *)m);
int pthread_mutex_unlock(pthread_mutex_t *m) C64_RELEASE(*(c64_mutex *)m);
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *m) C64_REQUIRES(*(c64_mutex *)m);
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *m, const struct timespec *timeout)
		C64_REQUIRES(*(c64_mutex *)m);

/* Desktop table users, slots and open-file references. The sandbox and
	the lock-free fast path have different ownership rules. */
c64_fd_slot *c64_fd_slots(c64_process *p) C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
c64_file *c64_fd_get(c64_process *p, uint64_t guest) C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
int c64_fd_install(c64_process *p, c64_file *file, unsigned minimum, bool cloexec)
		C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
int64_t c64_fd_close(c64_process *p, uint64_t guest) C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
void c64_fd_table_release(c64_process *p, c64_fd_table *table)
		C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
int c64_desktop_install_locked(c64_process *p, int fd, bool cloexec, unsigned minimum)
		C64_REQUIRES(C64_LINUX_MUTEX(p->fd_lock));
int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum)
		C64_EXCLUDES(C64_LINUX_MUTEX(p->fd_lock));
int c64_desktop_fd(c64_desktop_call *call, uint64_t guest)
		C64_EXCLUDES(C64_LINUX_MUTEX(call->p->fd_lock));

#ifdef C64_LINUX_THREAD_ANNOTATIONS
#include <signal.h>

/* Tentative declarations of the file-local SIGURG registration state in
	desktop/thread.c. The definitions and initializers remain in that file. */
static c64_mutex signal_lock;
static unsigned users C64_GUARDED_BY(signal_lock);
static struct sigaction old_urgent C64_GUARDED_BY(signal_lock);

/* Traversal of p->threads and eviction from the idle JIT pool. */
static void wake_threads(c64_process *p) C64_REQUIRES(C64_LINUX_MUTEX(p->thread_lock));
static void wake_and_wait(c64_process *p) C64_REQUIRES(C64_LINUX_MUTEX(p->thread_lock));
static unsigned jit_pool_evict_stale(c64_process *p, uint64_t now_ns, struct c64_jit *reclaim[16],
									unsigned reclaim_n) C64_REQUIRES(C64_LINUX_MUTEX(p->thread_lock));

/* The shared path publishes a thread-local flag. The exclusive path
	holds the writer mutex until c64_gate_release. */
void c64_gate_enter_shared(c64_process *p, c64_thread *t)
		C64_EXCLUDES(C64_LINUX_MUTEX(p->gate_writer_lock), C64_LINUX_MUTEX(p->fd_lock),
					C64_LINUX_MUTEX(p->thread_lock))
		C64_ACQUIRE_SHARED(c64_vm_gate_held) C64_NO_THREAD_SAFETY_ANALYSIS;
void c64_gate_leave_shared(c64_thread *t)
		C64_RELEASE_SHARED(c64_vm_gate_held) C64_NO_THREAD_SAFETY_ANALYSIS;
void c64_gate_exclusive(c64_process *p)
		C64_EXCLUDES(c64_vm_gate_held, C64_LINUX_MUTEX(p->thread_lock), C64_LINUX_MUTEX(p->fd_lock))
		C64_ACQUIRE(C64_LINUX_MUTEX(p->gate_writer_lock));
void c64_gate_release(c64_process *p) C64_RELEASE(C64_LINUX_MUTEX(p->gate_writer_lock));
bool c64_rseq_resume(c64_thread *t) C64_REQUIRES_SHARED(c64_vm_gate_held);
bool c64_rseq_interrupt(c64_thread *t) C64_REQUIRES_SHARED(c64_vm_gate_held);
static c64_report_view run_thread(c64_thread *t, c64_budget budget) C64_REQUIRES(!&c64_vm_gate_held);
static void *worker(void *opaque) C64_REQUIRES(!&c64_vm_gate_held);
c64_report_view c64_desktop_run(c64_process *p, c64_budget budget)
		C64_REQUIRES(!&signal_lock, !&c64_vm_gate_held);

/* This TU reinitializes the gate only in the sole surviving fork child,
	which owns the inherited descriptor table and signal state exclusively. */
void c64_gate_init(c64_process *p) C64_ASSERT_EXCLUSIVE(C64_LINUX_MUTEX(p->fd_lock), signal_lock);
#endif

#undef C64_LINUX_MUTEX
#endif
#endif
