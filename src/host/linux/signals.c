#define _GNU_SOURCE
#include "jit/frontend.h"
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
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
static void handler(int sig, siginfo_t *info, void *opaque) {
    c64_native_frame *f = atomic_load_explicit(&frame, memory_order_acquire);
    ucontext_t *u = opaque;
    unsigned long *regs = u->uc_mcontext.__gregs;
    uintptr_t pc = regs[REG_PC];
    if (f && info->si_code > 0 && f->vm->direct.mapping && regs[R_FRAME] == (uintptr_t)f) {
        const c64_fault_map *map = c64_chain_fault_map(f->jit, pc);
        const c64_fault_state *p = c64_fault_find(map, pc);
        if (p) {
            uint32_t word = *(const uint32_t *)pc;
            unsigned op = word & 127, mode = word >> 12 & 7;
            unsigned rs = word >> 15 & 31;
            bool vec = (op == RV_FLOAD || op == RV_FSTORE) && (mode == 0 || mode >= 5);
            bool no_imm = vec || op == RV_AMO;
            uint32_t imm =
                p->access == C64_ACCESS_WRITE ? (word >> 25 << 5) | (word >> 7 & 31) : word >> 20;
            uintptr_t first = (rs ? regs[rs] : 0) + (no_imm ? 0 : c64_sign_extend(imm, 12));
            if ((uintptr_t)info->si_addr - first >= p->size)
                goto unrelated;
            c64_jit_project(f->ctx, map, p, regs);
            if (f->exact) {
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
        sigaction(sig, old, nullptr);
        raise(sig);
    } else if (old->sa_flags & SA_SIGINFO)
        old->sa_sigaction(sig, info, opaque);
    else
        old->sa_handler(sig);
}
static void install_handlers(void) {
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
    if (!f)
        return;
    if (f->saved[1] > C64_BLOCK_INSNS)
        f->saved[1] = C64_BLOCK_INSNS;
    ucontext_t *u = opaque;
    unsigned long *regs = u->uc_mcontext.__gregs;
    uintptr_t pc = regs[REG_PC];
    const c64_jit *j = f->jit;
    bool generated = pc - (uintptr_t)j->trampoline.base < j->trampoline.size ||
                     c64_chain_fault_map(j, pc) != nullptr;
    if (generated && regs[R_T3] > C64_BLOCK_INSNS)
        regs[R_T3] = C64_BLOCK_INSNS;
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
