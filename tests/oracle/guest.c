/* Independent AArch64 observer. Linux sigreturn installs the input state.
   BRK or a synchronous exception saves every register on a private stack. */
#define _GNU_SOURCE
#include "layout.h"
#include <asm/sigcontext.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <ucontext.h>
#include <unistd.h>

static oracle_image input;
static observation output;
static uint64_t host_tls;
static uint8_t altstack[65536];
extern uint64_t oracle_tls(uint64_t replacement);

static struct _aarch64_ctx *find_record(mcontext_t *mc, uint32_t magic, size_t min_size) {
    for (size_t offset = 0; offset + sizeof(struct _aarch64_ctx) <= sizeof(mc->__reserved);) {
        struct _aarch64_ctx *header = (void *)(mc->__reserved + offset);
        if (!header->size || header->size > sizeof(mc->__reserved) - offset)
            break;
        if (header->magic == magic && header->size >= min_size)
            return header;
        offset += header->size;
    }
    return NULL;
}

static struct fpsimd_context *fp_record(mcontext_t *mc) {
    struct _aarch64_ctx *h = find_record(mc, FPSIMD_MAGIC, sizeof(struct fpsimd_context));
    if (!h)
        _exit(111);
    return (void *)h;
}

static void sve_sync(mcontext_t *mc, uint64_t v[32][2], bool write_to_frame) {
    struct sve_context *sve =
        (void *)find_record(mc, SVE_MAGIC, sizeof(struct sve_context));
    if (!sve || !sve_vl_valid(sve->vl))
        return;
    unsigned vq = sve_vq_from_vl(sve->vl);
    if (sve->head.size < SVE_SIG_CONTEXT_SIZE(vq))
        return;
    uint8_t *base = (uint8_t *)sve;
    if (write_to_frame) {
        memset(base + SVE_SIG_ZREGS_OFFSET, 0, SVE_SIG_CONTEXT_SIZE(vq) - SVE_SIG_ZREGS_OFFSET);
        for (unsigned i = 0; i < 32; ++i)
            memcpy(base + SVE_SIG_ZREG_OFFSET(vq, i), v[i], 16);
    } else {
        for (unsigned i = 0; i < 32; ++i)
            memcpy(v[i], base + SVE_SIG_ZREG_OFFSET(vq, i), 16);
    }
}

static void handler(int sig, siginfo_t *info, void *opaque) {
    ucontext_t *uc = opaque;
    mcontext_t *mc = &uc->uc_mcontext;
    if (sig == SIGUSR1) {
        observation *s = &input.initial;
        struct fpsimd_context *fp = fp_record(mc);
        memcpy(mc->regs, s->x, sizeof(s->x));
        memcpy(fp->vregs, s->v, sizeof(s->v));
        sve_sync(mc, s->v, true);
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
    sve_sync(mc, output.v, false);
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
    (void)prctl(50, 16, 0, 0, 0); /* PR_SVE_SET_VL = 16 bytes (128-bit) */
    return raise(SIGUSR1) ? 8 : 9;
}
