#define _GNU_SOURCE
#include "jit/frontend.h"
#include <fcntl.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <threads.h>
#include <ucontext.h>
#include <unistd.h>

static_assert(ATOMIC_POINTER_LOCK_FREE == 2);
static thread_local _Atomic(const c64_fault_map *) active;
static thread_local _Atomic(c64_native_frame *) frame;
void c64_fault_register(const c64_fault_map *map) {
    atomic_store_explicit(&active, map, memory_order_release);
}
void c64_signal_frame(c64_native_frame *f) {
    atomic_store_explicit(&frame, f, memory_order_release);
}
const c64_fault_state *c64_fault_lookup(uintptr_t pc) {
    return c64_fault_find(atomic_load_explicit(&active, memory_order_acquire), pc);
}

/* Set by the interrupting signal on its own thread and consumed by the run
   loop of that thread, so a signal-safe flag suffices. */
static thread_local volatile sig_atomic_t interrupted;
bool c64_interrupt_pending(void) {
    atomic_signal_fence(memory_order_seq_cst);
    return interrupted != 0;
}
void c64_interrupt_clear(void) {
    interrupted = 0;
    atomic_signal_fence(memory_order_seq_cst);
}
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
static once_flag once = ONCE_FLAG_INIT;
static struct sigaction previous[2];
static bool installed;
static const char *host_crash_path;

static void write_all(int fd, const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0)
            return;
        s += (size_t)w;
        n -= (size_t)w;
    }
}

static size_t append_str(char *buf, size_t cap, size_t pos, const char *s) {
    while (*s && pos + 1 < cap)
        buf[pos++] = *s++;
    return pos;
}

static size_t append_hex(char *buf, size_t cap, size_t pos, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    pos = append_str(buf, cap, pos, "0x");
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = hex[v & 15u];
        v >>= 4;
    } while (v);
    while (n && pos + 1 < cap)
        buf[pos++] = tmp[--n];
    return pos;
}

static size_t append_dec(char *buf, size_t cap, size_t pos, int64_t v) {
    uint64_t u;
    if (v < 0) {
        if (pos + 1 < cap)
            buf[pos++] = '-';
        u = (uint64_t)(-(v + 1)) + 1u;
    } else {
        u = (uint64_t)v;
    }
    char tmp[24];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u);
    while (n && pos + 1 < cap)
        buf[pos++] = tmp[--n];
    return pos;
}

static void log_vma_for_addr(int out_fd, const char *label, uintptr_t addr) {
    int mfd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (mfd < 0)
        return;
    char buf[4096];
    char line[512];
    size_t lpos = 0;
    for (;;) {
        ssize_t r = read(mfd, buf, sizeof(buf));
        if (r <= 0)
            break;
        for (ssize_t i = 0; i < r; ++i) {
            char c = buf[i];
            if (c == '\n') {
                line[lpos] = '\0';
                uintptr_t lo = 0, hi = 0;
                size_t k = 0;
                while (k < lpos && line[k] != '-') {
                    char ch = line[k++];
                    lo = (lo << 4) | (uintptr_t)(ch <= '9' ? ch - '0' : (ch | 32) - 'a' + 10);
                }
                if (k < lpos && line[k] == '-') {
                    ++k;
                    while (k < lpos && line[k] != ' ') {
                        char ch = line[k++];
                        hi = (hi << 4) | (uintptr_t)(ch <= '9' ? ch - '0' : (ch | 32) - 'a' + 10);
                    }
                    if (addr >= lo && addr < hi) {
                        char out[600];
                        size_t p = 0;
                        p = append_str(out, sizeof(out), p, "craft64-host-vma ");
                        p = append_str(out, sizeof(out), p, label);
                        p = append_str(out, sizeof(out), p, " off=");
                        p = append_hex(out, sizeof(out), p, (uint64_t)(addr - lo));
                        p = append_str(out, sizeof(out), p, " ");
                        p = append_str(out, sizeof(out), p, line);
                        p = append_str(out, sizeof(out), p, "\n");
                        write_all(out_fd, out, p);
                        close(mfd);
                        return;
                    }
                }
                lpos = 0;
            } else if (lpos + 1 < sizeof(line)) {
                line[lpos++] = c;
            }
        }
    }
    close(mfd);
}

static void log_host_crash(int sig, const siginfo_t *info, const unsigned long *regs,
                           const c64_native_frame *f, const c64_fault_map *map,
                           const c64_fault_state *state, uintptr_t first) {
    if (!host_crash_path)
        return;
    int fd = STDERR_FILENO;
    bool close_fd = false;
    if (host_crash_path[0] == '/') {
        fd = open(host_crash_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0)
            fd = STDERR_FILENO;
        else
            close_fd = true;
    }
    char out[768];
    size_t p = 0;
    p = append_str(out, sizeof(out), p, "craft64-host-crash: pid=");
    p = append_dec(out, sizeof(out), p, (int64_t)getpid());
    p = append_str(out, sizeof(out), p, " tid=");
    p = append_dec(out, sizeof(out), p, (int64_t)syscall(SYS_gettid));
    p = append_str(out, sizeof(out), p, " sig=");
    p = append_dec(out, sizeof(out), p, sig);
    p = append_str(out, sizeof(out), p, " code=");
    p = append_dec(out, sizeof(out), p, info->si_code);
    p = append_str(out, sizeof(out), p, " si_addr=");
    p = append_hex(out, sizeof(out), p, (uint64_t)(uintptr_t)info->si_addr);
    p = append_str(out, sizeof(out), p, " pc=");
    p = append_hex(out, sizeof(out), p, regs[REG_PC]);
    p = append_str(out, sizeof(out), p, " ra=");
    p = append_hex(out, sizeof(out), p, regs[1]);
    p = append_str(out, sizeof(out), p, " sp=");
    p = append_hex(out, sizeof(out), p, regs[2]);
    p = append_str(out, sizeof(out), p, " s0=");
    p = append_hex(out, sizeof(out), p, regs[8]);
    p = append_str(out, sizeof(out), p, " frame=");
    p = append_hex(out, sizeof(out), p, (uint64_t)(uintptr_t)f);
    p = append_str(out, sizeof(out), p, " rframe=");
    p = append_hex(out, sizeof(out), p, regs[R_FRAME]);
    p = append_str(out, sizeof(out), p, " direct=");
    p = append_hex(out, sizeof(out), p, f && f->vm ? (uint64_t)(uintptr_t)f->vm->direct.mapping : 0);
    p = append_str(out, sizeof(out), p, " map=");
    p = append_hex(out, sizeof(out), p, (uint64_t)(uintptr_t)map);
    p = append_str(out, sizeof(out), p, " state=");
    p = append_hex(out, sizeof(out), p, (uint64_t)(uintptr_t)state);
    if (state) {
        p = append_str(out, sizeof(out), p, " first=");
        p = append_hex(out, sizeof(out), p, first);
        p = append_str(out, sizeof(out), p, " sz=");
        p = append_dec(out, sizeof(out), p, (int64_t)state->size);
    }
    if (f && f->ctx) {
        p = append_str(out, sizeof(out), p, " gpc=");
        p = append_hex(out, sizeof(out), p, f->ctx->pc.value);
    }
    p = append_str(out, sizeof(out), p, "\n");
    write_all(fd, out, p);
    log_vma_for_addr(fd, "pc", regs[REG_PC]);
    log_vma_for_addr(fd, "ra", regs[1]);
    log_vma_for_addr(fd, "si_addr", (uintptr_t)info->si_addr);
    if (close_fd)
        close(fd);
}

static void handler(int sig, siginfo_t *info, void *opaque) {
    c64_native_frame *f = atomic_load_explicit(&frame, memory_order_acquire);
    ucontext_t *u = opaque;
    unsigned long *regs = u->uc_mcontext.__gregs;
    uintptr_t pc = regs[REG_PC];
    const c64_fault_map *map = nullptr;
    const c64_fault_state *p = nullptr;
    uintptr_t first = 0;
    if (f && info->si_code > 0 && f->vm->direct.mapping && regs[R_FRAME] == (uintptr_t)f) {
        map = c64_chain_fault_map(f->jit, pc);
        p = c64_fault_find(map, pc);
        if (p) {
            uint32_t word = *(const uint32_t *)pc;
            unsigned op = word & 127, mode = word >> 12 & 7;
            unsigned rs = word >> 15 & 31;
            bool vec = (op == RV_FLOAD || op == RV_FSTORE) && (mode == 0 || mode >= 5);
            bool no_imm = vec || op == RV_AMO;
            uint32_t imm =
                p->access == C64_ACCESS_WRITE ? (word >> 25 << 5) | (word >> 7 & 31) : word >> 20;
            first = (rs ? regs[rs] : 0) + (no_imm ? 0 : c64_sign_extend(imm, 12));
            /* Some RV64 Linux 6.6 kernels report si_addr == pc for BUS_ADRALN. */
            bool aligned_pc =
                sig == SIGBUS && info->si_code == BUS_ADRALN && (uintptr_t)info->si_addr == pc;
            if (!aligned_pc && (uintptr_t)info->si_addr - first >= p->size)
                goto unrelated;
            c64_jit_project(f->ctx, map, p, regs);
            if (f->exact & 1u) {
                ++f->direct_faults;
                --f->body_words;
                --f->measured_words;
            }
            /* The cold path reconstructs the guest address from the live operands
               of this element and classifies the first denied byte. */
            regs[REG_PC] = p->slow_pc;
            return;
        }
    }
unrelated:
    const struct sigaction *old = &previous[sig == SIGBUS];
    if (old->sa_handler == SIG_IGN)
        return;
    if (old->sa_handler == SIG_DFL) {
        log_host_crash(sig, info, regs, f, map, p, first);
        sigaction(sig, old, nullptr);
        raise(sig);
    } else if (old->sa_flags & SA_SIGINFO)
        old->sa_sigaction(sig, info, opaque);
    else
        old->sa_handler(sig);
}
static void install_handlers(void) {
    const char *v = getenv("CRAFT64_TRACE_CRASH");
    if (v && v[0] && v[0] != '0')
        host_crash_path = v;
    struct sigaction a = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGSEGV, &a, &previous[0]))
        return;
    if (sigaction(SIGBUS, &a, &previous[1])) {
        sigaction(SIGSEGV, &previous[0], nullptr);
        return;
    }
    installed = true;
}
bool c64_signals_enable(void) {
    call_once(&once, install_handlers);
    return installed;
}

/* Generated code keeps the remaining budget in t3 and checks it before every
   chained edge. Each block subtracts its own count, at most C64_BLOCK_INSNS,
   on entry, so lowering t3 to that bound is safe at any instruction: the
   current block cannot underflow and the next edge leaves. A helper called
   from generated code holds the budget in its call-save slot instead. While
   the frame is published, the dispatcher is not editing the block index, so
   the lookup below reads a stable index. */
void c64_signal_interrupt(void *opaque) {
    interrupted = 1;
    c64_native_frame *f = atomic_load_explicit(&frame, memory_order_acquire);
    if (!f || !f->exact)
        return;
    bool async_irq = (f->exact & 4u) != 0;
    if (async_irq)
        f->saved[1] = 0;
    else if (f->saved[1] > C64_BLOCK_INSNS)
        f->saved[1] = C64_BLOCK_INSNS;
    ucontext_t *u = opaque;
    unsigned long *regs = u->uc_mcontext.__gregs;
    uintptr_t pc = regs[REG_PC];
    const c64_jit *j = f->jit;
    bool generated = pc - (uintptr_t)j->trampoline.base < j->trampoline.size ||
                     c64_chain_fault_map(j, pc) != nullptr;
    if (generated) {
        if (async_irq)
            regs[R_T3] = 0;
        else if (regs[R_T3] > C64_BLOCK_INSNS)
            regs[R_T3] = C64_BLOCK_INSNS;
    }
}
#else
bool c64_signals_enable(void) {
    return false;
}
void c64_signal_interrupt(void *opaque) {
    (void)opaque;
    interrupted = 1;
}
#endif
