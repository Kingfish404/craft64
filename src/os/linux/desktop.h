#ifndef C64_DESKTOP_H
#define C64_DESKTOP_H
#include "os/linux/calls.h"
#include "core/vm/vm.h"
#include <errno.h>

typedef struct c64_thread {
	struct c64_thread *next;
	c64_process *process;
	c64_engine *engine;
	c64_fd_table *files;
	struct c64_desktop_call *active_call;
	c64_file *active_fast_file;
	uint64_t futex_cache_epoch[4], futex_cache_pg[4];
	c64_page *futex_cache_page[4];
	uintptr_t futex_host_addr;
	struct c64_thread *futex_prev, *futex_next;
	pthread_t host;
	int tid;
	uint64_t rseq_area;
	uint32_t rseq_sig, rseq_cpu, rseq_node, rseq_tick;
	uint64_t clear_child_tid, robust_head, sigmask, host_sigmask;
	bool host_sigmask_valid;
	bool sve_vl_inherit, sve_vl_onexec;
	uint8_t altstack[24];
	uint64_t pending, host_pending, wait_mask;
	uint8_t host_info[64][128];
	uint8_t host_rt_info[64][128];
	uint32_t host_rt_head, host_rt_tail;
	struct c64_queued_signal *signals;
	bool exited, finished;
	uint8_t gate_pad0[64];
	uint32_t in_gate; /* Thread-private shared gate count (0 or 1); isolated cacheline. */
	bool executing;   /* Runs guest code while in_gate == 1 (target for SIGURG). */
	uint8_t gate_pad1[56];
} c64_thread;
extern thread_local c64_thread *c64_current_thread;

/* A syscall retains each open file description until the host operation returns.
	Guest close/dup can proceed while another thread sleeps in poll or read. */
typedef struct c64_desktop_call {
	c64_process *p;
	c64_file **files;
	c64_file *inline_files[16];
	size_t count, cap;
	int scratch_fd; /* Host descriptor closed when the syscall finishes, or -1. */
	uint8_t proc_maps_kind;
	pid_t proc_maps_pid;
	uint64_t proc_maps_epoch;
} c64_desktop_call;
void c64_desktop_call_release(c64_desktop_call *call);
c64_fd_table *c64_fd_table_copy(c64_fd_table *source);
void c64_fd_table_release(c64_process *p, c64_fd_table *table);
int64_t c64_host_result(long result);
static inline bool c64_interrupt_requested(c64_process *p) {
	if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
		return true;
	c64_thread *t = c64_current_thread;
	if (!t)
		return false;
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	uint64_t pend = __atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) |
					__atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE);
	return (pend & ~mask) != 0;
}
/* Retry host I/O interrupted by craft64's internal SIGURG gate signal when no
	guest exit or deliverable guest signal is pending. */
#define C64_RETRY_INTR(out, proc, expr)                                                            \
	do {                                                                                           \
		(out) = c64_host_result(expr);                                                             \
	} while ((out) == -EINTR && !c64_interrupt_requested(proc))
int c64_desktop_fd(c64_desktop_call *call, uint64_t guest);
c64_file *c64_desktop_make_file(int fd);
int c64_desktop_install_locked(c64_process *p, int fd, bool cloexec, unsigned minimum);
int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum);
int c64_desktop_path(c64_desktop_call *c, uint64_t dir, uint64_t address, bool follow, char path[C64_PATH_LIMIT]);
int c64_desktop_dir(c64_desktop_call *call, uint64_t guest, const char *path);
int c64_open_flags(unsigned flags);
unsigned c64_guest_flags(int flags);
bool c64_desktop_read(c64_process *p, uint64_t address, void *out, size_t size);
int64_t c64_desktop_syscall(c64_process *p, uint64_t number, const uint64_t a[6], bool *handled);
typedef int64_t c64_desktop_handler(c64_desktop_call *, uint64_t, const uint64_t[6], bool *);
c64_desktop_handler c64_desktop_vfs, c64_desktop_ipc, c64_desktop_task, c64_desktop_exec;
void c64_desktop_exit_group(c64_process *p, uint8_t code);
void c64_desktop_deliver(c64_thread *t);
int64_t c64_rseq_register(c64_thread *t, const uint64_t a[6]);
bool c64_rseq_resume(c64_thread *t);
bool c64_rseq_interrupt(c64_thread *t);
void c64_desktop_clear_pending(c64_thread *t);
void c64_desktop_drain_unblocked_rt(c64_thread *t, uint64_t unblocked);
void c64_desktop_init_signals(c64_process *p);
void c64_desktop_reset_host_signals(c64_process *p, bool exec_reset);
bool c64_desktop_temp_mask_enter(c64_thread *t, uint64_t temp_mask, uint64_t *saved_guest,
								uint64_t *saved_host, uint64_t *host_temp);
int64_t c64_desktop_temp_mask_leave(c64_thread *t, uint64_t temp_mask, uint64_t saved_guest,
									uint64_t saved_host, int64_t rc);
void c64_desktop_breakpoint(c64_thread *t);
bool c64_desktop_fault_signal(c64_thread *t, unsigned sig, int code, uint64_t addr, c64_access access);
bool c64_desktop_should_restart(c64_thread *t, uint64_t nr, const uint64_t a[6]);
c64_desktop_handler c64_desktop_signal, c64_desktop_shm;
c64_report_view c64_desktop_run(c64_process *p, c64_budget budget);
void c64_gate_init(c64_process *p);
/* Enter/leave the execution gate shared with zero shared cacheline writes on
	the fast path. Caller must not hold gate_writer_lock, fd_lock or thread_lock. */
void c64_gate_enter_shared(c64_process *p, c64_thread *t);
void c64_gate_leave_shared(c64_thread *t);
/* Stop all guest execution in the process. Returns with the gate held
	exclusively. The caller must not hold the gate or thread_lock. */
void c64_gate_exclusive(c64_process *p);
void c64_gate_release(c64_process *p);
void c64_crash_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
