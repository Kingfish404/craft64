#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#ifdef __linux__
#include "cpu/session.h"
#include <sched.h>
#include <stddef.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__riscv) && defined(__GLIBC__) && defined(__has_include)
#if __has_include(<sys/rseq.h>)
#include <sys/rseq.h>
#define C64_HOST_RSEQ 1
#endif
#endif

/* Linux's original 32-byte ABI, including the node and mm_cid fields that
   fit in its padding. Each guest thread refreshes its reported CPU/node at
   slice entry and aborts any active critical section on slice exit. */
typedef struct {
    uint32_t cpu_start, cpu;
    uint64_t cs;
    uint32_t flags, node, cid, padding;
} guest_rseq;
static_assert(sizeof(guest_rseq) == 32);

static bool update_cpu(c64_thread *t, bool force) {
    if (!force) {
#ifdef C64_HOST_RSEQ
        int fast_cpu = -1;
        if (__rseq_size >= 8u) {
            const volatile uint32_t *cp =
                (const volatile uint32_t *)(const void *)((const char *)__builtin_thread_pointer() +
                                                          __rseq_offset +
                                                          offsetof(struct rseq, cpu_id));
            uint32_t id = *cp;
            if (id < (uint32_t)INT32_MAX)
                fast_cpu = (int)id;
        }
        if (fast_cpu < 0)
            fast_cpu = sched_getcpu();
#else
        int fast_cpu = sched_getcpu();
#endif
        if (fast_cpu >= 0 && (unsigned)fast_cpu == t->rseq_cpu)
            return true;
    }
    unsigned cpu, node;
    if (syscall(SYS_getcpu, &cpu, &node, nullptr) < 0)
        return false;
    if (!force && cpu == t->rseq_cpu && node == t->rseq_node)
        return true;
    uint32_t ids[2] = {cpu, cpu}, locality[2] = {node, cpu};
    if (c64_copyout(t->process, t->rseq_area, ids, sizeof(ids)) ||
        c64_copyout(t->process, t->rseq_area + offsetof(guest_rseq, node), locality, sizeof(locality)))
        return false;
    t->rseq_cpu = cpu;
    t->rseq_node = node;
    return true;
}

bool c64_rseq_resume(c64_thread *t) {
    return !t->rseq_area || update_cpu(t, false);
}

bool c64_rseq_interrupt(c64_thread *t) {
    if (!t->rseq_area)
        return true;
    uint64_t ptr = 0;
    uint64_t field = t->rseq_area + offsetof(guest_rseq, cs);
    c64_vm *vm = t->process->vm;
    if (!vm->remote && vm->direct.mapping && vm->direct.permissions &&
        field < C64_APERTURE && sizeof(ptr) <= C64_APERTURE - field &&
        (vm->direct.permissions[field >> 12] & C64_PERM_READ)) {
        memcpy(&ptr, (const void *)(vm->direct.bias + field), sizeof(ptr));
    } else if (!c64_desktop_read(t->process, field, &ptr, sizeof(ptr))) {
        return false;
    }
    if (!ptr)
        return true;
    struct {
        uint32_t version, flags;
        uint64_t start, length, abort_ip;
    } cs;
    uint32_t sig;
    if (!c64_desktop_read(t->process, ptr, &cs, sizeof(cs)) || cs.version || cs.flags ||
        cs.length > UINT64_MAX - cs.start || cs.abort_ip - cs.start < cs.length || cs.abort_ip < 4 ||
        !c64_desktop_read(t->process, cs.abort_ip - 4, &sig, sizeof(sig)) || sig != t->rseq_sig)
        return false;
    uint64_t zero = 0;
    if (c64_copyout(t->process, field, &zero, sizeof(zero)))
        return false;
    if (t->engine->context.pc.value - cs.start < cs.length)
        t->engine->context.pc.value = cs.abort_ip;
    return true;
}

int64_t c64_rseq_register(c64_thread *t, const uint64_t a[6]) {
    if (!t || !a[0] || a[0] % 32 || a[1] != sizeof(guest_rseq) || a[2] > 1)
        return -EINVAL;
    if (t->rseq_area && a[0] != t->rseq_area)
        return -EINVAL;
    if (t->rseq_area && (uint32_t)a[3] != t->rseq_sig)
        return -EPERM;
    if (a[2]) {
        if (!t->rseq_area)
            return -EINVAL;
        uint32_t ids[2] = {0, UINT32_MAX}, clear[2] = {0, 0};
        if (c64_copyout(t->process, a[0], ids, sizeof(ids)) ||
            c64_copyout(t->process, a[0] + offsetof(guest_rseq, node), clear, sizeof(clear)))
            return -EFAULT;
        t->rseq_area = 0;
        return 0;
    }
    if (t->rseq_area)
        return -EBUSY;
    if (c64_vm_probe(t->process->vm, a[0], sizeof(guest_rseq), C64_ACCESS_WRITE, 1, nullptr) != C64_OK &&
        (!c64_sparse_materialize_range(t->process, a[0], sizeof(guest_rseq), C64_ACCESS_WRITE) ||
         c64_vm_probe(t->process->vm, a[0], sizeof(guest_rseq), C64_ACCESS_WRITE, 1, nullptr) != C64_OK))
        return -EFAULT;
    t->rseq_area = a[0];
    t->rseq_sig = (uint32_t)a[3];
    if (!update_cpu(t, true)) {
        t->rseq_area = 0;
        return -EFAULT;
    }
    return 0;
}
#endif
