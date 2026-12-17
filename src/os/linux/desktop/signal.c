#define _GNU_SOURCE
#include "os/linux/desktop.h"
#ifdef __linux__
#include "core/base/endian.h"
#include "runtime/state/session.h"
#include "runtime/jit/jit.h"
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static bool trace_crash(void) {
	static int enabled = -1;
	if (enabled < 0) {
		const char *v = getenv("CRAFT64_TRACE_CRASH");
		enabled = v && v[0] && v[0] != '0';
	}
	return enabled != 0;
}

/* AArch64 rt_sigframe: siginfo, ucontext and its aligned sigcontext records. */
enum {
	uc = 128,
	mask_at = uc + 40,
	machine = uc + 176,
	regs_at = machine + 8,
	fp_at = machine + 288,
	used_frame_bytes = fp_at + 536,
	frame_bytes = fp_at + 4096
};

static inline uint8_t *sig_direct_ptr(c64_vm *vm, uint64_t addr, size_t len, bool write) {
	uint64_t ap = c64_vm_aperture(vm);
	if (!addr || !vm->direct.mapping || !vm->direct.permissions ||
		addr >= ap || len > ap - addr)
		return nullptr;
	const uint8_t *perm = vm->direct.permissions;
	uint64_t first = addr >> 12, last = (addr + len - 1) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg) {
		if (write ? ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE)
					: !(perm[pg] & C64_PERM_READ))
			return nullptr;
	}
	return (uint8_t *)(vm->direct.bias + addr);
}

static void set_mask(c64_thread *t, uint64_t mask) {
	mask &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
	__atomic_store_n(&t->sigmask, mask, __ATOMIC_RELEASE);
	uint64_t host_mask =
		mask & ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
				(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
	if (!t->host_sigmask_valid || t->host_sigmask != host_mask) {
		(void)syscall(SYS_rt_sigprocmask, SIG_SETMASK, &host_mask, nullptr, sizeof(host_mask));
		t->host_sigmask = host_mask;
		t->host_sigmask_valid = true;
	}
}

static int trampoline(c64_process *p) {
	c64_gate_exclusive(p);
	int64_t addr = (int64_t)p->sigreturn_pc;
	if (!addr) {
		const uint32_t code[] = {0xd2801168, 0xd4000001}; /* mov x8, #139; svc #0 */
		addr = c64_mmap(p, (uint64_t[6]){0, C64_PAGE_SIZE, 3, 0x22, UINT64_MAX, 0});
		if (addr >= 0) {
			uint64_t page = (uint64_t)addr;
			int64_t err = c64_copyout(p, page, code, sizeof(code));
			if (!err)
				err = c64_page_call(p, (uint64_t[6]){page, C64_PAGE_SIZE, 5}, true);
			if (err) {
				(void)c64_page_call(p, (uint64_t[6]){page, C64_PAGE_SIZE}, false);
				addr = err;
			} else
				p->sigreturn_pc = page;
		}
	}
	c64_gate_release(p);
	return addr < 0 ? (int)addr : 0;
}

/* The pending bitset is the lock-free run-loop hint. The payloads of queued
	signals and updates to the bitset are serialized by thread_lock. */
typedef struct c64_queued_signal {
	struct c64_queued_signal *next;
	siginfo_t info;
} queued_signal;
static_assert(sizeof(siginfo_t) == 128);

static bool is_forwardable_host_sig(unsigned sig) {
	if (!sig || sig > 64)
		return false;
	switch (sig) {
	case SIGKILL:
	case SIGSTOP:
	case SIGSEGV:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGTRAP:
	case SIGURG:
	case SIGABRT:
	case 32:
	case 33:
		return false;
	default:
		return true;
	}
}

static void host_async_signal(int sig, siginfo_t *info, void *context) {
	c64_thread *t = c64_current_thread;
	if (t && sig > 0 && sig <= 64) {
		uint64_t bit = UINT64_C(1) << (unsigned)(sig - 1);
		if (info && !(__atomic_load_n(&t->host_pending, __ATOMIC_RELAXED) & bit))
			memcpy(t->host_info[sig - 1], info, sizeof(*info));
		__atomic_fetch_or(&t->host_pending, bit, __ATOMIC_RELEASE);
		c64_signal_interrupt(context);
	}
}

static unsigned dequeue_host_pending(c64_thread *t, uint64_t mask, siginfo_t *info) {
	uint64_t hp = __atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE) & mask;
	while (hp) {
		unsigned sig = (unsigned)__builtin_ctzll(hp) + 1;
		uint64_t bit = UINT64_C(1) << (sig - 1);
		siginfo_t snap;
		memcpy(&snap, t->host_info[sig - 1], sizeof(snap));
		if (__atomic_fetch_and(&t->host_pending, ~bit, __ATOMIC_ACQ_REL) & bit) {
			if (snap.si_signo == (int)sig) {
				*info = snap;
			} else {
				memset(info, 0, sizeof(*info));
				info->si_signo = (int)sig;
				info->si_code = SI_USER;
			}
			return sig;
		}
		hp = __atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE) & mask;
	}
	return 0;
}

static bool is_ignored_signal_locked(const c64_process *p, unsigned sig) {
	if (!sig || sig > 64)
		return true;
	uint64_t handler = c64_load_le64(p->actions[sig - 1]);
	if (handler == 1)
		return true;
	return !handler && (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT);
}

static void sync_host_sigaction(unsigned sig, uint64_t handler) {
	if (!is_forwardable_host_sig(sig))
		return;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sigemptyset(&sa.sa_mask);
	if (handler > 1) {
		sa.sa_sigaction = host_async_signal;
		sa.sa_flags = SA_SIGINFO;
	} else {
		sa.sa_handler = handler == 1 ? SIG_IGN : SIG_DFL;
	}
	(void)sigaction((int)sig, &sa, nullptr);
}

void c64_desktop_init_signals(c64_process *p) {
	for (unsigned s = 1; s <= 64; ++s) {
		if (!is_forwardable_host_sig(s) || c64_load_le64(p->actions[s - 1]) != 0)
			continue;
		struct sigaction sa;
		if (sigaction((int)s, nullptr, &sa) == 0 && !(sa.sa_flags & SA_SIGINFO) &&
			sa.sa_handler == SIG_IGN)
			c64_store_le64(p->actions[s - 1], 1);
	}
}

void c64_desktop_reset_host_signals(c64_process *p, bool exec_reset) {
	for (unsigned s = 0; s < 64; ++s) {
		uint64_t handler = c64_load_le64(p->actions[s]);
		if (exec_reset ? (handler > 1) : (handler != 0))
			sync_host_sigaction(s + 1, 0);
	}
}

void c64_desktop_clear_pending(c64_thread *t) {
	while (t->signals) {
		queued_signal *s = t->signals;
		t->signals = s->next;
		free(s);
	}
	t->pending = 0;
	__atomic_store_n(&t->host_pending, 0, __ATOMIC_RELEASE);
}

static int enqueue(c64_thread *t, unsigned sig, const siginfo_t *info) {
	uint64_t bit = UINT64_C(1) << (sig - 1);
	if (sig < 32 && (__atomic_load_n(&t->pending, __ATOMIC_RELAXED) & bit))
		return 0;
	queued_signal *s = malloc(sizeof(*s));
	if (!s)
		return -EAGAIN;
	*s = (queued_signal){.info = *info};
	queued_signal **tail = &t->signals;
	while (*tail)
		tail = &(*tail)->next;
	*tail = s;
	__atomic_fetch_or(&t->pending, bit, __ATOMIC_RELEASE);
	return 0;
}

static unsigned dequeue(c64_thread *t, uint64_t mask, siginfo_t *info) {
	uint64_t pending = __atomic_load_n(&t->pending, __ATOMIC_RELAXED) & mask;
	if (!pending)
		return 0;
	unsigned sig = (unsigned)__builtin_ctzll(pending) + 1;
	queued_signal **link = &t->signals;
	while ((unsigned)(*link)->info.si_signo != sig)
		link = &(*link)->next;
	queued_signal *s = *link;
	*link = s->next;
	*info = s->info;
	free(s);
	for (s = *link; s; s = s->next)
		if ((unsigned)s->info.si_signo == sig)
			return sig;
	__atomic_fetch_and(&t->pending, ~(UINT64_C(1) << (sig - 1)), __ATOMIC_RELEASE);
	return sig;
}

static bool deliver_signal(c64_thread *t, unsigned index, bool sync, bool require_handler, int si_code,
							uint64_t fault_addr, const siginfo_t *info, uint64_t restore_mask, bool *invoked) {
	if (invoked)
		*invoked = false;
	c64_process *p = t->process;
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	uint64_t bit = UINT64_C(1) << index;
	uint8_t action[32];
	pthread_mutex_lock(&p->thread_lock);
	uint64_t handler = c64_load_le64(p->actions[index]);
	if (require_handler && ((mask & bit) || handler <= 1)) {
		pthread_mutex_unlock(&p->thread_lock);
		return false;
	}
	memcpy(action, p->actions[index], sizeof(action));
	uint64_t flags = c64_load_le64(action + 8);
	if (flags & (unsigned)SA_RESETHAND) {
		memset(p->actions[index], 0, sizeof(action));
		sync_host_sigaction(index + 1, 0);
	}
	pthread_mutex_unlock(&p->thread_lock);
	if (sync && ((mask & bit) || handler == 1))
		handler = 0;
	if (handler == 1)
		return true;
	if (!handler) {
		if (index + 1 == SIGCHLD || index + 1 == SIGURG || index + 1 == SIGWINCH || index + 1 == SIGCONT)
			return true;
		if (trace_crash()) {
			uint32_t insn = 0;
			(void)c64_desktop_read(p, t->engine->context.pc.value, &insn, sizeof(insn));
			c64_crash_log(
				"craft64-crash: pid=%d tid=%d fatal_sig=%u sync=%d si_code=%d addr=0x%" PRIx64
				" pc=0x%" PRIx64 " insn=0x%08" PRIx32 " lr=0x%" PRIx64 " sp=0x%" PRIx64 "\n",
				(int)getpid(), t->tid, index + 1, (int)sync, si_code, fault_addr,
				t->engine->context.pc.value, insn, t->engine->context.x[30], t->engine->context.sp);
		}
		c64_desktop_exit_group(p, (uint8_t)(129 + index));
		return true;
	}
	if (sync && trace_crash()) {
		uint32_t insn = 0;
		(void)c64_desktop_read(p, t->engine->context.pc.value, &insn, sizeof(insn));
		c64_crash_log(
			"craft64-crash: pid=%d tid=%d handle_sig=%u handler=0x%" PRIx64 " si_code=%d addr=0x%" PRIx64
			" pc=0x%" PRIx64 " insn=0x%08" PRIx32 " lr=0x%" PRIx64 " sp=0x%" PRIx64
			" x0=0x%" PRIx64 " x1=0x%" PRIx64 " x2=0x%" PRIx64 " x3=0x%" PRIx64 "\n",
			(int)getpid(), t->tid, index + 1, handler, si_code, fault_addr,
			t->engine->context.pc.value, insn, t->engine->context.x[30], t->engine->context.sp,
			t->engine->context.x[0], t->engine->context.x[1],
			t->engine->context.x[2], t->engine->context.x[3]);
	}
	c64_guest_context *ctx = &t->engine->context;
	uint64_t top = ctx->sp, alt = c64_load_le64(t->altstack), size = c64_load_le64(t->altstack + 16);
	if ((flags & SA_ONSTACK) && !c64_load_le32(t->altstack + 8) && ctx->sp - alt >= size)
		top = alt + size;
	uint64_t sp = (top - frame_bytes) & ~UINT64_C(15);
	uint8_t stack_frame[used_frame_bytes];
	uint8_t *direct = sig_direct_ptr(p->vm, sp, used_frame_bytes, true);
	uint8_t *frame = direct ? direct : stack_frame;
	memset(frame, 0, fp_at);
	memset(frame + fp_at + 528, 0, 8);
	c64_store_le32(frame, index + 1);
	if (sync) {
		c64_store_le32(frame + 8, (uint32_t)si_code);
		c64_store_le64(frame + 16, fault_addr);
		c64_store_le64(frame + machine, fault_addr);
	} else
		memcpy(frame, info, sizeof(*info));
	memcpy(frame + uc + 16, t->altstack, 24);
	c64_store_le64(frame + mask_at, restore_mask);
	memcpy(frame + regs_at, ctx->x, sizeof(ctx->x));
	c64_store_le64(frame + machine + 256, ctx->sp);
	c64_store_le64(frame + machine + 264, ctx->pc.value);
	c64_store_le64(frame + machine + 272, ctx->nzcv);
	c64_store_le32(frame + fp_at, 0x46508001);
	c64_store_le32(frame + fp_at + 4, 528);
	c64_store_le32(frame + fp_at + 8, ctx->fpsr);
	c64_store_le32(frame + fp_at + 12, ctx->fpcr);
	memcpy(frame + fp_at + 16, ctx->v, sizeof(ctx->v));
	if (!direct && c64_copyout(p, sp, frame, used_frame_bytes)) {
		c64_desktop_exit_group(p, 139);
		return true;
	}
	ctx->sp = sp;
	ctx->pc.value = handler;
	ctx->x[0] = index + 1;
	ctx->x[1] = sp;
	ctx->x[2] = sp + uc;
	ctx->x[30] = (flags & 0x04000000) ? c64_load_le64(action + 16) : p->sigreturn_pc;
	c64_clear_monitor(t->engine);
	set_mask(t, mask | c64_load_le64(action + 24) | ((flags & SA_NODEFER) ? 0 : bit));
	if (invoked)
		*invoked = true;
	return true;
}

static bool deliver(c64_thread *t, unsigned index, bool sync, bool require_handler, int si_code, uint64_t fault_addr,
					const siginfo_t *info) {
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	return deliver_signal(t, index, sync, require_handler, si_code, fault_addr, info, mask, nullptr);
}

void c64_desktop_deliver(c64_thread *t) {
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	siginfo_t info;
	unsigned sig = dequeue_host_pending(t, ~mask, &info);
	if (sig) {
		(void)deliver(t, sig - 1, false, false, 0, 0, &info);
		return;
	}
	pthread_mutex_lock(&t->process->thread_lock);
	sig = dequeue(t, ~mask, &info);
	pthread_mutex_unlock(&t->process->thread_lock);
	if (sig)
		(void)deliver(t, sig - 1, false, false, 0, 0, &info);
}

bool c64_desktop_temp_mask_enter(c64_thread *t, uint64_t temp_mask, uint64_t *saved_guest,
								uint64_t *saved_host, uint64_t *host_temp) {
	c64_process *p = t->process;
	uint64_t unmaskable = (UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1));
	uint64_t mask = temp_mask & ~unmaskable;
	uint64_t unblocked = ~mask & ~unmaskable;
	uint64_t wake = UINT64_C(1) << (SIGURG - 1);
	*saved_host = 0;
	(void)syscall(SYS_rt_sigprocmask, SIG_BLOCK, &wake, saved_host, sizeof(*saved_host));
	*host_temp = mask & ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
						(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
	pthread_mutex_lock(&p->thread_lock);
	*saved_guest = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	__atomic_store_n(&t->sigmask, mask, __ATOMIC_RELEASE);
	t->wait_mask = unblocked;
	/* Discard any already-pending ignored signals so they do not falsely abort wait. */
	uint64_t pend = (__atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE) |
					__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE)) &
					unblocked;
	bool ready = false;
	while (pend) {
		unsigned sig = (unsigned)__builtin_ctzll(pend) + 1;
		uint64_t bit = UINT64_C(1) << (sig - 1);
		if (!is_ignored_signal_locked(p, sig)) {
			ready = true;
			break;
		}
		siginfo_t discard;
		(void)dequeue_host_pending(t, bit, &discard);
		(void)dequeue(t, bit, &discard);
		pend &= ~bit;
	}
	pthread_mutex_unlock(&p->thread_lock);
	return ready;
}

int64_t c64_desktop_temp_mask_leave(c64_thread *t, uint64_t temp_mask, uint64_t saved_guest,
									uint64_t saved_host, int64_t rc) {
	c64_process *p = t->process;
	uint64_t unmaskable = (UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1));
	uint64_t unblocked = ~(temp_mask & ~unmaskable) & ~unmaskable;
	pthread_mutex_lock(&p->thread_lock);
	t->wait_mask = 0;
	pthread_mutex_unlock(&p->thread_lock);
	(void)syscall(SYS_rt_sigprocmask, SIG_SETMASK, &saved_host, nullptr, sizeof(saved_host));
	t->host_sigmask_valid = false;
	for (;;) {
		siginfo_t info;
		unsigned sig = dequeue_host_pending(t, unblocked, &info);
		if (!sig) {
			pthread_mutex_lock(&p->thread_lock);
			sig = dequeue(t, unblocked, &info);
			pthread_mutex_unlock(&p->thread_lock);
		}
		if (!sig)
			break;
		bool invoked = false;
		uint64_t prev_x0 = t->engine->context.x[0];
		t->engine->context.x[0] = (uint64_t)rc;
		(void)deliver_signal(t, sig - 1, false, false, 0, 0, &info, saved_guest, &invoked);
		if (invoked)
			return (int64_t)t->engine->context.x[0];
		t->engine->context.x[0] = prev_x0;
		if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
			break;
	}
	set_mask(t, saved_guest);
	return rc;
}

void c64_desktop_breakpoint(c64_thread *t) {
	(void)deliver(t, SIGTRAP - 1, true, false, TRAP_BRKPT, t->engine->context.pc.value, nullptr);
}

bool c64_desktop_fault_signal(c64_thread *t, unsigned sig, int code, uint64_t addr) {
	if (!sig || sig > 64)
		return false;
	return deliver(t, sig - 1, true, true, code, addr, nullptr);
}

static int64_t restore(c64_thread *t) {
	uint8_t stack_frame[fp_at + 528];
	c64_guest_context *ctx = &t->engine->context;
	const uint8_t *frame = sig_direct_ptr(t->process->vm, ctx->sp, sizeof(stack_frame), false);
	if (!frame) {
		if (!c64_desktop_read(t->process, ctx->sp, stack_frame, sizeof(stack_frame)))
			return -EFAULT;
		frame = stack_frame;
	}
	memcpy(ctx->x, frame + regs_at, sizeof(ctx->x));
	ctx->sp = c64_load_le64(frame + machine + 256);
	ctx->pc.value = c64_load_le64(frame + machine + 264);
	ctx->nzcv = c64_load_le32(frame + machine + 272) & 0xf0000000u;
	ctx->fpsr = c64_load_le32(frame + fp_at + 8);
	ctx->fpcr = c64_load_le32(frame + fp_at + 12);
	memcpy(ctx->v, frame + fp_at + 16, sizeof(ctx->v));
	set_mask(t, c64_load_le64(frame + mask_at));
	c64_clear_monitor(t->engine);
	return (int64_t)ctx->x[0];
}

static int64_t timed_wait(c64_thread *t, const uint64_t a[6]) {
	uint64_t mask;
	struct timespec timeout = {0}, deadline = {0};
	siginfo_t info;
	c64_process *p = t->process;
	if (a[3] != sizeof(mask))
		return -EINVAL;
	if (!c64_desktop_read(p, a[0], &mask, sizeof(mask)) ||
		(a[2] && !c64_desktop_read(p, a[2], &timeout, sizeof(timeout))))
		return -EFAULT;
	if (a[2] && (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= 1000000000))
		return -EINVAL;
	bool has_deadline = false;
	if (a[2] && (timeout.tv_sec > 0 || timeout.tv_nsec > 0) &&
		clock_gettime(CLOCK_MONOTONIC, &deadline) == 0) {
		deadline.tv_sec += timeout.tv_sec;
		deadline.tv_nsec += timeout.tv_nsec;
		if (deadline.tv_nsec >= 1000000000) {
			deadline.tv_sec += 1;
			deadline.tv_nsec -= 1000000000;
		}
		has_deadline = true;
	}
	/* Block the internal wake signal and wait set before checking guest queues.
		A signal or wake racing entry into rt_sigtimedwait stays pending in the kernel. */
	uint64_t wake = UINT64_C(1) << (SIGURG - 1), old = 0;
	uint64_t block_host = (mask | wake) & ~((UINT64_C(1) << (SIGSEGV - 1)) |
											(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
	if (syscall(SYS_rt_sigprocmask, SIG_BLOCK, &block_host, &old, sizeof(old)) < 0)
		return -errno;
	int64_t sig = 0;
	for (;;) {
		pthread_mutex_lock(&p->thread_lock);
		t->wait_mask = mask;
		sig = (int64_t)dequeue_host_pending(t, mask, &info);
		if (!sig)
			sig = (int64_t)dequeue(t, mask, &info);
		pthread_mutex_unlock(&p->thread_lock);
		if (sig)
			break;
		struct timespec rem = timeout;
		if (has_deadline) {
			struct timespec now;
			if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
				if (now.tv_sec > deadline.tv_sec ||
					(now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
					sig = -EAGAIN;
					break;
				}
				rem.tv_sec = deadline.tv_sec - now.tv_sec;
				rem.tv_nsec = deadline.tv_nsec - now.tv_nsec;
				if (rem.tv_nsec < 0) {
					rem.tv_sec -= 1;
					rem.tv_nsec += 1000000000;
				}
			}
		}
		uint64_t host_mask = mask | wake;
		sig = c64_host_result(syscall(SYS_rt_sigtimedwait, &host_mask, &info,
										a[2] ? &rem : nullptr, sizeof(mask)));
		if (sig == SIGURG) {
			sig = (int64_t)dequeue_host_pending(t, mask, &info);
			if (!sig) {
				pthread_mutex_lock(&p->thread_lock);
				sig = (int64_t)dequeue(t, mask, &info);
				pthread_mutex_unlock(&p->thread_lock);
			}
			if (sig)
				break;
			if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) || c64_interrupt_requested(p)) {
				sig = -EINTR;
				break;
			}
			continue;
		}
		if (sig == -EINTR && !__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) &&
			!c64_interrupt_requested(p))
			continue;
		break;
	}
	pthread_mutex_lock(&p->thread_lock);
	t->wait_mask = 0;
	pthread_mutex_unlock(&p->thread_lock);
	(void)syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, nullptr, sizeof(old));
	t->host_sigmask_valid = false;
	if (sig > 0 && a[1] && c64_copyout(p, a[1], &info, sizeof(info)))
		return -EFAULT;
	return sig;
}

int64_t c64_desktop_signal(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	if (nr == 134) {
		if (a[1]) {
			int err = trampoline(p);
			if (err)
				return err;
		}
		pthread_mutex_lock(&p->thread_lock);
		int64_t ret = c64_sigaction(p, a);
		if (ret == 0 && a[1] && a[0] >= 1 && a[0] <= 64) {
			uint64_t handler = c64_load_le64(p->actions[a[0] - 1]);
			sync_host_sigaction((unsigned)a[0], handler);
			if (handler > 1 && is_forwardable_host_sig((unsigned)a[0]))
				__atomic_store_n(&p->vm->async_signals, true, __ATOMIC_RELEASE);
		}
		pthread_mutex_unlock(&p->thread_lock);
		return ret;
	}
	if (nr == 133 && c64_current_thread) { /* rt_sigsuspend */
		uint64_t mask;
		if (a[1] != sizeof(mask))
			return -EINVAL;
		if (!c64_desktop_read(p, a[0], &mask, sizeof(mask)))
			return -EFAULT;
		c64_thread *t = c64_current_thread;
		uint64_t unmaskable = (UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1));
		mask &= ~unmaskable;
		uint64_t saved = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
		uint64_t unblocked = ~mask & ~unmaskable;
		uint64_t wake = UINT64_C(1) << (SIGURG - 1);
		uint64_t host_temp = (mask | wake) & ~((UINT64_C(1) << (SIGSEGV - 1)) |
												(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
		if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &host_temp, nullptr, sizeof(host_temp)) < 0)
			return -errno;
		t->host_sigmask_valid = false;
		pthread_mutex_lock(&p->thread_lock);
		__atomic_store_n(&t->sigmask, mask, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&p->thread_lock);
		for (;;) {
			siginfo_t info = {0};
			pthread_mutex_lock(&p->thread_lock);
			t->wait_mask = unblocked;
			unsigned sig = dequeue_host_pending(t, unblocked, &info);
			if (!sig)
				sig = dequeue(t, unblocked, &info);
			pthread_mutex_unlock(&p->thread_lock);
			if (!sig) {
				uint64_t host_mask = unblocked | wake;
				long rc = syscall(SYS_rt_sigtimedwait, &host_mask, &info, nullptr, sizeof(mask));
				if (rc > 0 && rc != SIGURG)
					sig = (unsigned)rc;
				else {
					sig = dequeue_host_pending(t, unblocked, &info);
					if (!sig) {
						pthread_mutex_lock(&p->thread_lock);
						sig = dequeue(t, unblocked, &info);
						pthread_mutex_unlock(&p->thread_lock);
					}
				}
			}
			pthread_mutex_lock(&p->thread_lock);
			t->wait_mask = 0;
			pthread_mutex_unlock(&p->thread_lock);
			if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
				break;
			if (!sig)
				continue;
			/* Deliver while t->sigmask is still the temporary sigsuspend mask, saving
				the caller's original mask in uc_sigmask (restored on rt_sigreturn) and
				recording -EINTR as the saved syscall return value in the frame. */
			bool invoked = false;
			uint64_t prev_x0 = t->engine->context.x[0];
			t->engine->context.x[0] = (uint64_t)(int64_t)-EINTR;
			(void)deliver_signal(t, sig - 1, false, false, 0, 0, &info, saved, &invoked);
			if (invoked)
				return (int64_t)t->engine->context.x[0];
			t->engine->context.x[0] = prev_x0;
			if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
				break;
		}
		set_mask(t, saved);
		return -EINTR;
	}
	if (nr == 136 && c64_current_thread) { /* rt_sigpending */
		uint64_t pending = 0;
		if (a[1] != sizeof(pending))
			return -EINVAL;
		if (syscall(SYS_rt_sigpending, &pending, sizeof(pending)) < 0)
			return -errno;
		pending |= __atomic_load_n(&c64_current_thread->pending, __ATOMIC_ACQUIRE) |
					__atomic_load_n(&c64_current_thread->host_pending, __ATOMIC_ACQUIRE);
		pending &= ~(UINT64_C(1) << (SIGURG - 1));
		return c64_copyout(p, a[0], &pending, sizeof(pending));
	}
	if (nr == 139 && c64_current_thread)
		return restore(c64_current_thread);
	if (nr == 137 && c64_current_thread)
		return timed_wait(c64_current_thread, a);
	bool directed = nr == 131 || nr == 240;
	if (nr != 130 && nr != 138 && !directed && !(nr == 129 && (pid_t)a[0] == getpid())) {
		if (nr == 129 && trace_crash()) {
			unsigned s = (unsigned)a[1];
			if (s == SIGKILL || s == SIGABRT || s == SIGSEGV || s == SIGILL || s == SIGTRAP)
				c64_crash_log("craft64-crash: pid=%d kill target=%d sig=%u pc=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
								(int)getpid(), (int)a[0], s,
								c64_current_thread ? c64_current_thread->engine->context.pc.value : 0,
								c64_current_thread ? c64_current_thread->engine->context.x[30] : 0);
		}
		*handled = false;
		return 0;
	}
	int tid = (int)a[directed ? 1 : 0];
	unsigned sig = (unsigned)a[directed ? 2 : 1];
	if (sig > 64)
		return -EINVAL;
	bool local = nr == 130 || (int)a[0] == getpid();
	siginfo_t info = {0};
	if (nr == 240 || nr == 138) {
		if (!c64_desktop_read(p, a[nr == 240 ? 3 : 2], &info, sizeof(info)))
			return -EFAULT;
		if ((!local || (nr == 240 && (!c64_current_thread || c64_current_thread->tid != tid))) &&
			(info.si_code >= 0 || info.si_code == SI_TKILL))
			return -EPERM;
	} else {
		info.si_code = nr == 129 ? SI_USER : SI_TKILL;
		info.si_pid = getpid();
		info.si_uid = getuid();
	}
	info.si_signo = (int)sig;
	pthread_mutex_lock(&p->thread_lock);
	c64_thread *t = nullptr;
	if (nr == 129 || nr == 138) {
		/* Process-directed signal: prefer a thread waiting for sig, then an
			unblocked thread (preferring the caller for synchronous self-delivery),
			then any live thread. */
		uint64_t bit = sig ? UINT64_C(1) << (sig - 1) : 0;
		c64_thread *unblocked_cand = nullptr;
		for (c64_thread *cand = p->threads; cand; cand = cand->next) {
			if (bit && (cand->wait_mask & bit)) {
				t = cand;
				break;
			}
			if (bit && !(__atomic_load_n(&cand->sigmask, __ATOMIC_ACQUIRE) & bit)) {
				if (!unblocked_cand || cand == c64_current_thread)
					unblocked_cand = cand;
			}
		}
		if (!t)
			t = unblocked_cand ? unblocked_cand : (c64_current_thread ? c64_current_thread : p->threads);
	} else {
		t = p->threads;
		while (t && t->tid != tid)
			t = t->next;
	}
	if (local && t && sig) {
		uint64_t bit = UINT64_C(1) << (sig - 1);
		uint64_t handler = c64_load_le64(p->actions[sig - 1]);
		bool blocked = (__atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE) & bit) != 0;
		if (handler > 1 || (t->wait_mask & bit) || ((nr == 240 || nr == 138) && handler == 0)) {
			int err = enqueue(t, sig, &info);
			if (!err && (!blocked || (t->wait_mask & bit)) && t != c64_current_thread)
				(void)pthread_kill(t->host, SIGURG);
			pthread_mutex_unlock(&p->thread_lock);
			return err;
		}
		if (handler) {
			pthread_mutex_unlock(&p->thread_lock);
			return 0;
		}
		if (!blocked && (sig == SIGABRT || sig == SIGKILL)) {
			pthread_mutex_unlock(&p->thread_lock);
			if (trace_crash())
				c64_crash_log(
					"craft64-crash: pid=%d tid=%d self_kill sig=%u pc=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
					(int)getpid(), t->tid, sig, t->engine->context.pc.value,
					t->engine->context.x[30]);
			c64_desktop_exit_group(p, (uint8_t)(128 + sig));
			return 0;
		}
	}
	pthread_mutex_unlock(&p->thread_lock);
	if (trace_crash() && (sig == SIGKILL || sig == SIGABRT || sig == SIGSEGV || sig == SIGILL || sig == SIGTRAP))
		c64_crash_log("craft64-crash: pid=%d send_sig nr=%" PRIu64 " target=%d sig=%u\n",
						(int)getpid(), nr, (int)a[0], sig);
	if ((nr == 129 || nr == 138) && (pid_t)a[0] == -1 && sig != 0)
		return -EPERM;
	if (nr == 138)
		return c64_host_result(syscall(SYS_rt_sigqueueinfo, a[0], sig, &info));
	if (nr == 240)
		return c64_host_result(syscall(SYS_rt_tgsigqueueinfo, a[0], tid, sig, &info));
	if (nr == 129)
		return c64_host_result(kill((pid_t)a[0], (int)sig));
	return c64_host_result(nr == 130 ? syscall(SYS_tkill, tid, sig) : syscall(SYS_tgkill, a[0], tid, sig));
}
#endif
