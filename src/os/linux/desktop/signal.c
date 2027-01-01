#define _GNU_SOURCE
#include "os/linux/desktop.h"
#ifdef __linux__
#include "core/abi/aarch64_caps.h"
#include "core/base/endian.h"
#include "os/format/elf/elf.h"
#include "runtime/state/session.h"
#include "runtime/jit/jit.h"
#include <inttypes.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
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
	esr_at = fp_at + 528,
	sve_record_bytes = 576, /* 16B header + 32*16B Z + 16*2B P + 2B FFR + 14B pad */
	used_frame_bytes = esr_at + 16 + sve_record_bytes + 16,
	frame_bytes = fp_at + 4096
};

static int enqueue(c64_thread *t, unsigned sig, const siginfo_t *info);

static void raise_fatal_child_signal(int sig) {
	/* Disable host core dumps before terminating a forked child with a
		default-fatal signal so the kernel/apport never dumps multi-GiB/TiB
		Direct-VA mappings (especially under qemu-user). */
	struct rlimit rl = {0, 0};
	(void)setrlimit(RLIMIT_CORE, &rl);
	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	struct sigaction dfl = {.sa_handler = SIG_DFL};
	sigemptyset(&dfl.sa_mask);
	(void)sigaction(sig, &dfl, nullptr);
	uint64_t unmask = 0;
	(void)syscall(SYS_rt_sigprocmask, SIG_SETMASK, &unmask, nullptr, sizeof(unmask));
	(void)raise(sig);
}

void c64_desktop_drain_unblocked_rt(c64_thread *t, uint64_t unblocked) {
	uint64_t rt = unblocked & ~((UINT64_C(1) << 33) - 1u);
	if (!rt || !t)
		return;
	c64_process *p = t->process;
	uint64_t drain = 0;
	pthread_mutex_lock(&p->thread_lock);
	for (uint64_t m = rt; m; m &= m - 1u) {
		unsigned idx = (unsigned)__builtin_ctzll(m);
		if (c64_load_le64(p->actions[idx]) > 1)
			drain |= UINT64_C(1) << idx;
	}
	pthread_mutex_unlock(&p->thread_lock);
	if (!drain)
		return;
	struct timespec zero = {0, 0};
	for (;;) {
		siginfo_t info = {0};
		long rc = syscall(SYS_rt_sigtimedwait, &drain, &info, &zero, sizeof(drain));
		if (rc <= 0)
			break;
		pthread_mutex_lock(&p->thread_lock);
		(void)enqueue(t, (unsigned)rc, &info);
		pthread_mutex_unlock(&p->thread_lock);
	}
}

static void set_mask(c64_thread *t, uint64_t mask) {
	mask &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
	uint64_t old = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	if ((old & ~mask) >> 33)
		c64_desktop_drain_unblocked_rt(t, old & ~mask);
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
		c64_page *vdso_pg = c64_translate_page(p->vm, C64_VDSO_BASE / C64_PAGE_SIZE);
		if (vdso_pg && (vdso_pg->permissions & (C64_PERM_READ | C64_PERM_EXEC)) ==
							(C64_PERM_READ | C64_PERM_EXEC)) {
			p->sigreturn_pc = C64_VDSO_BASE + C64_VDSO_RT_SIGRETURN_OFF;
			addr = (int64_t)p->sigreturn_pc;
		}
	}
	if (!addr) {
		/* Kernel-created fallback restorer when vDSO is absent; exempt from guest MDWE. */
		uint64_t saved_mdwe = __atomic_exchange_n(&p->mdwe_flags, 0, __ATOMIC_ACQ_REL);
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
		__atomic_store_n(&p->mdwe_flags, saved_mdwe, __ATOMIC_RELEASE);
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
		if (sig >= 34) {
			uint32_t tail = __atomic_load_n(&t->host_rt_tail, __ATOMIC_RELAXED);
			uint32_t head = __atomic_load_n(&t->host_rt_head, __ATOMIC_ACQUIRE);
			if (tail - head < 64u) {
				uint8_t *slot = t->host_rt_info[tail & 63u];
				if (info) {
					memcpy(slot, info, sizeof(*info));
				} else {
					siginfo_t synth = {0};
					synth.si_signo = sig;
					synth.si_code = SI_USER;
					memcpy(slot, &synth, sizeof(synth));
				}
				__atomic_store_n(&t->host_rt_tail, tail + 1u, __ATOMIC_RELEASE);
			}
		} else if (info && !(__atomic_load_n(&t->host_pending, __ATOMIC_RELAXED) & bit)) {
			memcpy(t->host_info[sig - 1], info, sizeof(*info));
		}
		__atomic_fetch_or(&t->host_pending, bit, __ATOMIC_RELEASE);
		c64_signal_interrupt(context);
	}
}

static unsigned dequeue_host_pending(c64_thread *t, uint64_t mask, siginfo_t *info) {
	uint64_t hp = __atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE) & mask;
	while (hp) {
		unsigned sig = (unsigned)__builtin_ctzll(hp) + 1;
		uint64_t bit = UINT64_C(1) << (sig - 1);
		if (sig >= 34) {
			uint32_t head = __atomic_load_n(&t->host_rt_head, __ATOMIC_RELAXED);
			uint32_t tail = __atomic_load_n(&t->host_rt_tail, __ATOMIC_ACQUIRE);
			bool found = false, more = false;
			for (uint32_t idx = head; idx != tail; ++idx) {
				siginfo_t cur;
				memcpy(&cur, t->host_rt_info[idx & 63u], sizeof(cur));
				if (cur.si_signo != (int)sig)
					continue;
				if (!found) {
					*info = cur;
					int zero = 0;
					memcpy(t->host_rt_info[idx & 63u], &zero, sizeof(zero));
					found = true;
				} else {
					more = true;
					break;
				}
			}
			while (head != tail) {
				int s = 0;
				memcpy(&s, t->host_rt_info[head & 63u], sizeof(s));
				if (s != 0)
					break;
				++head;
			}
			__atomic_store_n(&t->host_rt_head, head, __ATOMIC_RELEASE);
			if (!more) {
				__atomic_fetch_and(&t->host_pending, ~bit, __ATOMIC_ACQ_REL);
				uint32_t new_tail = __atomic_load_n(&t->host_rt_tail, __ATOMIC_ACQUIRE);
				for (uint32_t idx = tail; idx != new_tail; ++idx) {
					int s = 0;
					memcpy(&s, t->host_rt_info[idx & 63u], sizeof(s));
					if (s == (int)sig) {
						__atomic_fetch_or(&t->host_pending, bit, __ATOMIC_RELEASE);
						break;
					}
				}
			}
			if (!found) {
				memset(info, 0, sizeof(*info));
				info->si_signo = (int)sig;
				info->si_code = SI_USER;
			}
			return sig;
		}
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

static void sync_host_sigaction(unsigned sig, uint64_t handler, uint64_t flags) {
	if (!is_forwardable_host_sig(sig))
		return;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sigemptyset(&sa.sa_mask);
	if (sig == SIGCHLD) {
		if (flags & (uint64_t)SA_NOCLDSTOP)
			sa.sa_flags |= SA_NOCLDSTOP;
		if (flags & (uint64_t)SA_NOCLDWAIT)
			sa.sa_flags |= SA_NOCLDWAIT;
	}
	if (handler > 1) {
		sa.sa_sigaction = host_async_signal;
		sa.sa_flags |= SA_SIGINFO;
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
		if (sigaction((int)s, nullptr, &sa) == 0 && !(sa.sa_flags & SA_SIGINFO)) {
			if (sa.sa_handler == SIG_IGN)
				c64_store_le64(p->actions[s - 1], 1);
			if (s == SIGCHLD) {
				uint64_t keep = (uint64_t)(sa.sa_flags & (SA_NOCLDSTOP | SA_NOCLDWAIT));
				if (keep)
					c64_store_le64(p->actions[s - 1] + 8, keep);
			}
		}
	}
}

void c64_desktop_reset_host_signals(c64_process *p, bool exec_reset) {
	for (unsigned s = 0; s < 64; ++s) {
		uint64_t handler = c64_load_le64(p->actions[s]);
		uint64_t flags = c64_load_le64(p->actions[s] + 8);
		if (exec_reset ? (handler > 1) : (handler != 0 || (s + 1 == SIGCHLD && flags != 0)))
			sync_host_sigaction(s + 1, 0, 0);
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
	__atomic_store_n(&t->host_rt_head, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&t->host_rt_tail, 0, __ATOMIC_RELEASE);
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
							uint64_t fault_addr, c64_access fault_access, const siginfo_t *info,
							uint64_t restore_mask, bool *invoked) {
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
	if (handler > 1 && (flags & (unsigned)SA_RESETHAND) && !(sync && (mask & bit))) {
		memset(p->actions[index], 0, sizeof(action));
		sync_host_sigaction(index + 1, 0, 0);
	}
	pthread_mutex_unlock(&p->thread_lock);
	if (sync && ((mask & bit) || handler == 1))
		handler = 0;
	if (handler == 1)
		return true;
	if (!handler) {
		unsigned sig = index + 1;
		if (sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT)
			return true;
		if (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU || sig == SIGSTOP) {
			(void)raise((int)sig);
			return true;
		}
		if (trace_crash()) {
			uint32_t insn = 0;
			(void)c64_desktop_read(p, t->engine->context.pc.value, &insn, sizeof(insn));
			c64_crash_log(
				"craft64-crash: pid=%d tid=%d fatal_sig=%u sync=%d si_code=%d addr=0x%" PRIx64
				" pc=0x%" PRIx64 " insn=0x%08" PRIx32 " lr=0x%" PRIx64 " sp=0x%" PRIx64 "\n",
				(int)getpid(), t->tid, sig, (int)sync, si_code, fault_addr,
				t->engine->context.pc.value, insn, t->engine->context.x[30], t->engine->context.sp);
		}
		if (p->fork_child)
			raise_fatal_child_signal((int)sig);
		c64_desktop_exit_group(p, (uint8_t)(128 + sig));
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
	uint32_t alt_flags = c64_load_le32(t->altstack + 8);
	bool alt_enabled = !(alt_flags & 2u) && size != 0;
	bool on_alt = alt_enabled && ctx->sp > alt && ctx->sp - alt <= size;
	if ((flags & SA_ONSTACK) && alt_enabled && !on_alt)
		top = alt + size;
	uint64_t sp = (top - frame_bytes) & ~UINT64_C(15);
	uint8_t frame[used_frame_bytes];
	memset(frame, 0, sizeof(frame));
	c64_store_le32(frame, index + 1);
	if (sync) {
		c64_store_le32(frame + 8, (uint32_t)si_code);
		c64_store_le64(frame + 16, fault_addr);
		c64_store_le64(frame + machine, fault_addr);
	} else
		memcpy(frame, info, sizeof(*info));
	memcpy(frame + uc + 16, t->altstack, 24);
	if (on_alt)
		c64_store_le32(frame + uc + 24, (alt_flags & ~UINT32_C(3)) | 1u);
	if ((flags & SA_ONSTACK) && alt_enabled && (alt_flags & UINT32_C(0x80000000))) {
		memset(t->altstack, 0, sizeof(t->altstack));
		t->altstack[8] = 2;
	}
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
	size_t rec_off = esr_at;
	if (sync && (index + 1 == SIGSEGV || index + 1 == SIGBUS)) {
		uint64_t ec, fsc, wnr = 0;
		if (index + 1 == SIGBUS && si_code == BUS_ADRALN) {
			if (fault_access == C64_ACCESS_FETCH) {
				ec = UINT64_C(0x22); /* PC alignment fault */
				fsc = UINT64_C(0x00);
			} else {
				ec = UINT64_C(0x24); /* Data abort, lower EL */
				fsc = UINT64_C(0x21); /* Alignment fault */
				wnr = (fault_access == C64_ACCESS_WRITE) ? (UINT64_C(1) << 6) : 0u;
			}
		} else {
			ec = (fault_access == C64_ACCESS_FETCH) ? UINT64_C(0x20) : UINT64_C(0x24);
			fsc = (index + 1 == SIGSEGV && si_code == SEGV_ACCERR) ? UINT64_C(0x0f) : UINT64_C(0x07);
			wnr = (ec == UINT64_C(0x24) && fault_access == C64_ACCESS_WRITE) ? (UINT64_C(1) << 6)
																			: 0u;
		}
		uint64_t esr = (ec << 26) | wnr | fsc;
		c64_store_le32(frame + rec_off, 0x45535201u); /* ESR_MAGIC */
		c64_store_le32(frame + rec_off + 4, 16u);
		c64_store_le64(frame + rec_off + 8, esr);
		rec_off += 16u;
	}
	bool has_sve = c64_aarch64_caps_resolve(true).has_sve || t->engine->sve_ffr != 0;
	if (!has_sve) {
		for (unsigned i = 0; i < 16; ++i)
			if (t->engine->sve_p[i]) {
				has_sve = true;
				break;
			}
	}
	if (has_sve) {
		c64_store_le32(frame + rec_off, 0x53564501u); /* SVE_MAGIC */
		c64_store_le32(frame + rec_off + 4, sve_record_bytes);
		c64_store_le16(frame + rec_off + 8, 16u); /* vl = 128-bit = 16 bytes */
		memcpy(frame + rec_off + 16, ctx->v, sizeof(ctx->v));
		for (unsigned i = 0; i < 16; ++i)
			c64_store_le16(frame + rec_off + 528u + i * 2u, t->engine->sve_p[i]);
		c64_store_le16(frame + rec_off + 560u, t->engine->sve_ffr);
	}
	if (c64_copyout(p, sp, frame, used_frame_bytes)) {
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

static bool deliver(c64_thread *t, unsigned index, bool sync, bool require_handler, int si_code,
					uint64_t fault_addr, c64_access fault_access, const siginfo_t *info) {
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	return deliver_signal(t, index, sync, require_handler, si_code, fault_addr, fault_access, info,
							mask, nullptr);
}

void c64_desktop_deliver(c64_thread *t) {
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	siginfo_t info;
	unsigned sig = dequeue_host_pending(t, ~mask, &info);
	if (sig) {
		(void)deliver(t, sig - 1, false, false, 0, 0, C64_ACCESS_READ, &info);
		return;
	}
	pthread_mutex_lock(&t->process->thread_lock);
	sig = dequeue(t, ~mask, &info);
	pthread_mutex_unlock(&t->process->thread_lock);
	if (sig)
		(void)deliver(t, sig - 1, false, false, 0, 0, C64_ACCESS_READ, &info);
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
		(void)deliver_signal(t, sig - 1, false, false, 0, 0, C64_ACCESS_READ, &info, saved_guest, &invoked);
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
	(void)deliver(t, SIGTRAP - 1, true, false, TRAP_BRKPT, t->engine->context.pc.value, C64_ACCESS_FETCH,
					nullptr);
}

bool c64_desktop_fault_signal(c64_thread *t, unsigned sig, int code, uint64_t addr, c64_access access) {
	if (!sig || sig > 64)
		return false;
	return deliver(t, sig - 1, true, true, code, addr, access, nullptr);
}

static bool syscall_is_restartable(uint64_t nr) {
	switch (nr) {
	case 32:  /* flock */
	case 25:  /* fcntl */
	case 56:  /* openat */
	case 63:  /* read */
	case 64:  /* write */
	case 65:  /* readv */
	case 66:  /* writev */
	case 67:  /* pread64 */
	case 68:  /* pwrite64 */
	case 69:  /* preadv */
	case 70:  /* pwritev */
	case 71:  /* sendfile */
	case 75:  /* vmsplice */
	case 76:  /* splice */
	case 95:  /* waitid */
	case 98:  /* futex */
	case 202: /* accept */
	case 206: /* sendto */
	case 207: /* recvfrom */
	case 211: /* sendmsg */
	case 212: /* recvmsg */
	case 242: /* accept4 */
	case 243: /* recvmmsg */
	case 260: /* wait4 */
	case 285: /* copy_file_range */
	case 286: /* preadv2 */
	case 287: /* pwritev2 */
	case 449: /* futex_waitv */
	case 455: /* futex_wait */
		return true;
	default:
		return false;
	}
}

bool c64_desktop_should_restart(c64_thread *t, uint64_t nr, const uint64_t a[6]) {
	if (!t || !syscall_is_restartable(nr))
		return false;
	if (nr == 98) {
		uint32_t op = (uint32_t)a[1] & (uint32_t)FUTEX_CMD_MASK;
		if ((op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET) && a[3] != 0)
			return false;
	} else if ((nr == 449 && a[3] != 0) || (nr == 455 && a[4] != 0) || (nr == 243 && a[4] != 0)) {
		return false;
	} else if (nr == 202 || nr == 206 || nr == 207 || nr == 211 || nr == 212 || nr == 242 ||
				nr == 243) {
		c64_process *p = t->process;
		c64_file *f = nullptr;
		int hfd = -1;
		pthread_mutex_lock(&p->fd_lock);
		f = c64_fd_get(p, a[0]);
		if (f && f->host >= 0) {
			__atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
			hfd = f->host;
		} else {
			f = nullptr;
		}
		pthread_mutex_unlock(&p->fd_lock);
		if (hfd >= 0) {
			bool is_recv = nr == 202 || nr == 207 || nr == 212 || nr == 242 || nr == 243;
			struct timeval tv = {0};
			socklen_t len = sizeof(tv);
			bool has_timeo =
				getsockopt(hfd, SOL_SOCKET, is_recv ? SO_RCVTIMEO : SO_SNDTIMEO, &tv, &len) == 0 &&
				(tv.tv_sec != 0 || tv.tv_usec != 0);
			c64_file_release(p, f);
			if (has_timeo)
				return false;
		}
	}
	uint64_t mask = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
	uint64_t hp = __atomic_load_n(&t->host_pending, __ATOMIC_ACQUIRE) & ~mask;
	uint64_t gp = __atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) & ~mask;
	uint64_t pend = hp ? hp : gp;
	if (!pend)
		return false;
	unsigned idx = (unsigned)__builtin_ctzll(pend);
	c64_process *p = t->process;
	pthread_mutex_lock(&p->thread_lock);
	uint64_t handler = c64_load_le64(p->actions[idx]);
	uint64_t sflags = c64_load_le64(p->actions[idx] + 8);
	pthread_mutex_unlock(&p->thread_lock);
	return handler > 1 && (sflags & (unsigned)SA_RESTART) != 0;
}

static void force_badframe_segv(c64_thread *t) {
	c64_process *p = t->process;
	if (p->fork_child)
		raise_fatal_child_signal(SIGSEGV);
	c64_desktop_exit_group(p, (uint8_t)(128 + SIGSEGV));
}

static int64_t restore(c64_thread *t) {
	uint8_t frame[frame_bytes];
	c64_guest_context *ctx = &t->engine->context;
	size_t read_bytes = sizeof(frame);
	if (!c64_desktop_read(t->process, ctx->sp, frame, read_bytes)) {
		read_bytes = used_frame_bytes;
		if (!c64_desktop_read(t->process, ctx->sp, frame, read_bytes)) {
			force_badframe_segv(t);
			return -EFAULT;
		}
	}
	/* Validate all AArch64 _aarch64_ctx records before committing any state.
		Per Linux arm64 SVE ABI, Z0..Z31 low 128 bits ALWAYS come from FPSIMD_MAGIC;
		SVE_MAGIC restores only predicate/FFR state at VL=16 (or clears them on 16B header). */
	uint32_t tmp_fpsr = 0, tmp_fpcr = 0;
	uint8_t tmp_v[sizeof(ctx->v)];
	uint16_t tmp_sve_p[16] = {0};
	uint16_t tmp_sve_ffr = 0;
	bool found_fp = false, found_sve = false, bad_frame = false;
	size_t off = fp_at;
	while (off + 8u <= read_bytes) {
		uint32_t magic = c64_load_le32(frame + off);
		uint32_t rec_sz = c64_load_le32(frame + off + 4);
		if (!magic && !rec_sz)
			break;
		if (!magic || rec_sz < 8u || (rec_sz & 15u) || rec_sz > read_bytes - off) {
			bad_frame = true;
			break;
		}
		if (magic == 0x46508001u) { /* FPSIMD_MAGIC */
			if (found_fp || rec_sz != 528u) {
				bad_frame = true;
				break;
			}
			tmp_fpsr = c64_load_le32(frame + off + 8);
			tmp_fpcr = c64_load_le32(frame + off + 12);
			memcpy(tmp_v, frame + off + 16, sizeof(tmp_v));
			found_fp = true;
		} else if (magic == 0x53564501u) { /* SVE_MAGIC */
			if (found_sve || rec_sz < 16u) {
				bad_frame = true;
				break;
			}
			uint16_t vl = c64_load_le16(frame + off + 8);
			if (vl != 16u) {
				bad_frame = true;
				break;
			}
			if (rec_sz == 16u) {
				memset(tmp_sve_p, 0, sizeof(tmp_sve_p));
				tmp_sve_ffr = 0;
			} else if (rec_sz >= sve_record_bytes) {
				for (unsigned i = 0; i < 16; ++i)
					tmp_sve_p[i] = c64_load_le16(frame + off + 528u + i * 2u);
				tmp_sve_ffr = c64_load_le16(frame + off + 560u);
			} else {
				bad_frame = true;
				break;
			}
			found_sve = true;
		}
		off += rec_sz;
	}
	if (bad_frame || !found_fp) {
		force_badframe_segv(t);
		return -EFAULT;
	}
	memcpy(ctx->x, frame + regs_at, sizeof(ctx->x));
	ctx->sp = c64_load_le64(frame + machine + 256);
	ctx->pc.value = c64_load_le64(frame + machine + 264);
	ctx->nzcv = c64_load_le32(frame + machine + 272) & 0xf0000000u;
	ctx->fpsr = tmp_fpsr;
	ctx->fpcr = tmp_fpcr;
	memcpy(ctx->v, tmp_v, sizeof(ctx->v));
	if (found_sve) {
		for (unsigned i = 0; i < 16; ++i)
			t->engine->sve_p[i] = tmp_sve_p[i];
		t->engine->sve_ffr = tmp_sve_ffr;
	}
	/* Restore uc_stack (supports SS_AUTODISARM re-arming on rt_sigreturn). */
	uint32_t uc_flags = c64_load_le32(frame + uc + 24);
	uint32_t uc_mode = uc_flags & ~UINT32_C(0x80000001);
	if (uc_mode == 2u) {
		memset(t->altstack, 0, sizeof(t->altstack));
		t->altstack[8] = 2;
	} else if (uc_mode == 0u) {
		uint64_t uc_sz = c64_load_le64(frame + uc + 32);
		if (uc_sz >= 5120u) {
			memcpy(t->altstack, frame + uc + 16, 24);
			c64_store_le32(t->altstack + 8, uc_flags & ~UINT32_C(1));
		}
	}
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
		if (!a[0] || a[0] > 64 || a[3] != 8 || (a[1] && (a[0] == 9 || a[0] == 19)))
			return -EINVAL;
		uint8_t next[32] = {0}, old[32] = {0};
		if (a[1]) {
			if (!c64_desktop_read(p, a[1], next, sizeof(next)))
				return -EFAULT;
			uint64_t mask = c64_load_le64(next + 24);
			mask &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));
			c64_store_le64(next + 24, mask);
			int err = trampoline(p);
			if (err)
				return err;
		}
		if (a[2]) {
			pthread_mutex_lock(&p->thread_lock);
			memcpy(old, p->actions[a[0] - 1], sizeof(old));
			pthread_mutex_unlock(&p->thread_lock);
			/* Materialize/validate destination outside thread_lock before mutating action. */
			if (c64_copyout(p, a[2], old, sizeof(old)))
				return -EFAULT;
		}
		if (a[1]) {
			uint8_t prev[32];
			pthread_mutex_lock(&p->thread_lock);
			memcpy(prev, p->actions[a[0] - 1], sizeof(prev));
			memcpy(p->actions[a[0] - 1], next, sizeof(next));
			uint64_t handler = c64_load_le64(next);
			uint64_t sflags = c64_load_le64(next + 8);
			sync_host_sigaction((unsigned)a[0], handler, sflags);
			if (handler > 1 && is_forwardable_host_sig((unsigned)a[0]))
				__atomic_store_n(&p->vm->async_signals, true, __ATOMIC_RELEASE);
			if (handler > 1 && (a[0] == SIGSEGV || a[0] == SIGBUS) &&
				__atomic_exchange_n(&p->vm->no_fault_sig, false, __ATOMIC_ACQ_REL))
				c64_vm_invalidate_all_code(p->vm);
			pthread_mutex_unlock(&p->thread_lock);
			if (a[2] && memcmp(prev, old, sizeof(prev)) != 0 &&
				c64_copyout(p, a[2], prev, sizeof(prev)))
				return -EFAULT;
		}
		return 0;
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
			(void)deliver_signal(t, sig - 1, false, false, 0, 0, C64_ACCESS_READ, &info, saved, &invoked);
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
		uint64_t mask = __atomic_load_n(&c64_current_thread->sigmask, __ATOMIC_ACQUIRE);
		pending &= ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
					(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
		pending &= mask;
		pending |= (__atomic_load_n(&c64_current_thread->pending, __ATOMIC_ACQUIRE) |
					__atomic_load_n(&c64_current_thread->host_pending, __ATOMIC_ACQUIRE)) &
					mask;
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
		if (blocked && !(t->wait_mask & bit) && is_forwardable_host_sig(sig)) {
			/* Keep blocked forwardable signals kernel-backed so signalfd4/epoll/poll,
				rt_sigpending, and rt_sigtimedwait observe them natively. */
		} else if (handler > 1 || (t->wait_mask & bit) ||
			(handler == 0 && sig != SIGKILL && sig != SIGSTOP &&
			((nr == 240 || nr == 138) || blocked || !is_forwardable_host_sig(sig)))) {
			int err = enqueue(t, sig, &info);
			if (!err && (!blocked || (t->wait_mask & bit)) && t != c64_current_thread)
				(void)pthread_kill(t->host, SIGURG);
			pthread_mutex_unlock(&p->thread_lock);
			return err;
		} else if (handler) {
			pthread_mutex_unlock(&p->thread_lock);
			return 0;
		} else if (!blocked && (sig == SIGABRT || sig == SIGKILL)) {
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
