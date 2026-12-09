/* Independent AArch64 observer. Linux sigreturn installs the input state.
   BRK or a synchronous exception saves every register on a private stack. */
#define _GNU_SOURCE
#include "layout.h"
#include <asm/sigcontext.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static oracle_image input;
static observation output;
static uint64_t host_tls;
static uint8_t altstack[65536];
extern uint64_t oracle_tls(uint64_t replacement);

static struct fpsimd_context *fp_record(mcontext_t *mc) {
    for (size_t offset = 0; offset + sizeof(struct _aarch64_ctx) <= sizeof(mc->__reserved);) {
        struct _aarch64_ctx *header = (void *)(mc->__reserved + offset);
        if (!header->size || header->size > sizeof(mc->__reserved) - offset)
            break;
        if (header->magic == FPSIMD_MAGIC && header->size >= sizeof(struct fpsimd_context))
            return (void *)header;
        offset += header->size;
    }
    _exit(111);
}

static void handler(int sig, siginfo_t *info, void *opaque) {
    ucontext_t *uc = opaque;
    mcontext_t *mc = &uc->uc_mcontext;
    if (sig == SIGUSR1) {
        observation *s = &input.initial;
        struct fpsimd_context *fp = fp_record(mc);
        memcpy(mc->regs, s->x, sizeof(s->x));
        memcpy(fp->vregs, s->v, sizeof(s->v));
        fp->fpsr = s->fpsr;
        fp->fpcr = s->fpcr;
        mc->sp = s->sp;
        mc->pc = s->pc;
        mc->pstate = (mc->pstate & ~UINT64_C(0xf0000000)) | s->nzcv;
        host_tls = oracle_tls(s->tls);
        return;
    }
    output.tls = oracle_tls(host_tls);
    struct fpsimd_context *fp = fp_record(mc);
    memcpy(output.x, mc->regs, sizeof(output.x));
    memcpy(output.v, fp->vregs, sizeof(output.v));
    output.sp = mc->sp;
    output.pc = mc->pc;
    output.nzcv = (uint32_t)mc->pstate & 0xf0000000;
    output.fpcr = fp->fpcr;
    output.fpsr = fp->fpsr;
    if (sig == SIGSEGV)
        output.stop = info->si_code == SEGV_ACCERR ? OBS_PROTECTION : OBS_UNMAPPED;
    else if (sig == SIGBUS)
        output.stop = OBS_ALIGNMENT;
    else if (sig == SIGILL)
        output.stop = OBS_ILLEGAL;
    else if (sig == SIGTRAP && mc->pc >= ORACLE_ENTRY && mc->pc < ORACLE_ENTRY + 4u * input.count)
        output.stop = OBS_BREAKPOINT;
    else if (sig != SIGTRAP)
        _exit(112);
    if (output.stop >= OBS_UNMAPPED)
        output.fault_address = (uintptr_t)info->si_addr;
    memcpy(output.memory, (const void *)ORACLE_DATA, sizeof(output.memory));
    const uint8_t *p = (const void *)&output;
    for (size_t done = 0; done < sizeof(output);) {
        ssize_t n = write(STDOUT_FILENO, p + done, sizeof(output) - done);
        if (n <= 0)
            _exit(113);
        done += (size_t)n;
    }
    _exit(0);
}

int main(void) {
    uint8_t *buffer = (void *)&input;
    for (size_t n = 0; n < sizeof(input);) {
        ssize_t got = read(0, buffer + n, sizeof(input) - n);
        if (got <= 0)
            return 2;
        n += (size_t)got;
    }
    if (input.count > ORACLE_WORDS)
        return 3;
    void *code = mmap((void *)ORACLE_CODE, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void *data = mmap((void *)ORACLE_DATA, 8192, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (code != (void *)ORACLE_CODE || data != (void *)ORACLE_DATA)
        return 4;
    uint32_t *words = code;
    for (unsigned i = 0; i < 1024; ++i)
        words[i] = ORACLE_STOP;
    memcpy((void *)ORACLE_ENTRY, input.words, input.count * 4u);
    memcpy(data, input.initial.memory, 8192);
    if (mprotect(code, 4096, PROT_READ | PROT_EXEC) ||
        mprotect((uint8_t *)data + 4096, 4096, PROT_READ))
        return 5;
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    stack_t stack = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    if (sigaltstack(&stack, NULL))
        return 6;
    const int signals[] = {SIGUSR1, SIGTRAP, SIGILL, SIGSEGV, SIGBUS};
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
        if (sigaction(signals[i], &action, NULL))
            return 7;
    alarm(3);
    return raise(SIGUSR1) ? 8 : 9;
}
