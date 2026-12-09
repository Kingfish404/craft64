#include "linux/calls.h"
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#include "executor/executor.h"
#include "base/format.h"
#include <inttypes.h>
#include <string.h>

int64_t c64_copyout(c64_process *p, uint64_t address, const void *data, size_t size) {
    c64_status st = c64_exec_write(p->vm, address, data, size, nullptr);
    if (st == C64_ERR_NOT_FOUND && p->desktop && p->sparse_count &&
        c64_sparse_materialize_range(p, address, size, C64_ACCESS_WRITE))
        st = c64_exec_write(p->vm, address, data, size, nullptr);
    return st == C64_OK ? 0 : -C64_EFAULT;
}

static int64_t one(c64_process *p, const uint64_t a[6]) { (void)p; (void)a; return 1; }
static int64_t zero(c64_process *p, const uint64_t a[6]) { (void)p; (void)a; return 0; }
static int64_t access_at(c64_process *p, const uint64_t a[6]) { return c64_openat(p, a, true); }
static int64_t open_at(c64_process *p, const uint64_t a[6]) { return c64_openat(p, a, false); }
static int64_t close_fd(c64_process *p, const uint64_t a[6]) { return c64_fd_close(p, a[0]); }
static int64_t read_fd(c64_process *p, const uint64_t a[6]) { return c64_fd_read(p, a, false); }
static int64_t pread_fd(c64_process *p, const uint64_t a[6]) { return c64_fd_read(p, a, true); }
static int64_t write_fd(c64_process *p, const uint64_t a[6]) { return c64_fd_write(p, a, false); }
static int64_t write_vec(c64_process *p, const uint64_t a[6]) { return c64_fd_write(p, a, true); }
static int64_t stat_fd(c64_process *p, const uint64_t a[6]) { return c64_stat(p, a[0], a[1]); }
static int64_t brk_call(c64_process *p, const uint64_t a[6]) { return c64_brk(p, a[0]); }
static int64_t unmap(c64_process *p, const uint64_t a[6]) { return c64_page_call(p, a, false); }
static int64_t protect(c64_process *p, const uint64_t a[6]) { return c64_page_call(p, a, true); }

static c64_linux_call *const calls[] = {
    /* Process and identity */
    [93] = c64_exit_task, /* exit */
    [94] = c64_exit_task, /* exit_group */
    [96] = one, /* set_tid_address */
    [123] = c64_affinity,
    [160] = c64_uname,
    [167] = c64_prctl,
    [172] = one, /* getpid */
    [173] = zero, /* getppid */
    [174] = zero, /* getuid */
    [175] = zero, /* geteuid */
    [176] = zero, /* getgid */
    [177] = zero, /* getegid */
    [178] = one, /* gettid */
    [179] = c64_sysinfo,
    [261] = c64_prlimit,

    /* VFS and descriptors */
    [17] = c64_getcwd,
    [23] = c64_dup,
    [24] = c64_dup3,
    [25] = c64_fcntl,
    [29] = c64_ioctl,
    [35] = c64_unlinkat,
    [43] = c64_statfs,
    [44] = c64_fstatfs,
    [46] = c64_ftruncate,
    [48] = access_at,
    [56] = open_at,
    [57] = close_fd,
    [59] = c64_pipe2,
    [61] = c64_getdents64,
    [62] = c64_lseek,
    [63] = read_fd,
    [64] = write_fd,
    [65] = c64_fd_readv,
    [66] = write_vec,
    [67] = pread_fd,
    [68] = c64_pwrite64,
    [78] = c64_readlinkat,
    [79] = c64_fstatat,
    [80] = stat_fd,
    [82] = c64_fsync,
    [83] = c64_fdatasync,
    [291] = c64_statx,

    /* Memory and VM */
    [214] = brk_call,
    [215] = unmap,
    [216] = c64_mremap,
    [222] = c64_mmap,
    [226] = protect,
    [233] = c64_madvise,

    /* Time and entropy */
    [101] = c64_nanosleep,
    [113] = c64_clock_gettime,
    [114] = c64_clock_getres,
    [115] = c64_clock_nanosleep,
    [169] = c64_gettimeofday,
    [278] = c64_getrandom,

    /* Signals and synchronization */
    [98] = c64_futex,
    [99] = c64_robust_list,
    [100] = c64_get_robust_list,
    [131] = c64_tgkill,
    [132] = c64_altstack,
    [134] = c64_sigaction,
    [135] = c64_sigmask,
};

bool c64_linux_extensions_valid(const c64_linux_extensions *ext) {
    if (!ext || (ext->syscall_count && !ext->syscalls) || (ext->mount_count && !ext->mounts))
        return false;
    for (size_t i = 0; i < ext->syscall_count; ++i) {
        uint64_t n = ext->syscalls[i].number;
        if (!ext->syscalls[i].call || (n < sizeof(calls) / sizeof(calls[0]) && calls[n]))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (ext->syscalls[j].number == n)
                return false;
    }
    for (size_t i = 0; i < ext->mount_count; ++i) {
        const char *name = ext->mounts[i].name;
        if (!ext->mounts[i].open || !name || !*name || strchr(name, '/') || !strcmp(name, ".") ||
            !strcmp(name, "..") || !strcmp(name, "tmp"))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(ext->mounts[j].name, name))
                return false;
    }
    return true;
}

static int64_t extension_call(c64_process *p, uint16_t svc, uint64_t number, const uint64_t args[6]) {
    if (svc == C64_THUNK_SVC && p->thunks && number && number <= p->thunks->count) {
        const c64_thunk *entry = &p->thunks->entries[number - 1];
        return (int64_t)entry->invoke(entry->opaque, c64_engine_context(p->engine), p->vm);
    }
    if (!svc && p->extensions)
        for (size_t i = 0; i < p->extensions->syscall_count; ++i) {
            const c64_syscall_extension *entry = &p->extensions->syscalls[i];
            if (entry->number == number)
                return entry->call(entry->opaque, p, args);
        }
    return -C64_ENOSYS;
}

static bool syscall_uses_fd_table(uint16_t svc, uint64_t number) {
    if (svc)
        return false;
    switch (number) {
    case 96:  /* set_tid_address */
    case 101: /* nanosleep */
    case 113: /* clock_gettime */
    case 114: /* clock_getres */
    case 115: /* clock_nanosleep */
    case 123: /* sched_getaffinity */
    case 124: /* sched_yield */
    case 160: /* uname */
    case 167: /* prctl */
    case 169: /* gettimeofday */
    case 172: /* getpid */
    case 173: /* getppid */
    case 174: /* getuid */
    case 175: /* geteuid */
    case 176: /* getgid */
    case 177: /* getegid */
    case 178: /* gettid */
    case 179: /* sysinfo */
    case 261: /* prlimit64 */
    case 278: /* getrandom */
        return false;
    default:
        return true;
    }
}

int64_t c64_syscall(c64_process *p, uint16_t svc, uint64_t number, const uint64_t args[6]) {
    bool handled = false;
    int64_t result = 0;
    if (!svc && p->desktop)
        result = c64_desktop_syscall(p, number, args, &handled);
    if (!handled) {
        bool lock_fd = p->desktop && syscall_uses_fd_table(svc, number);
        if (lock_fd)
            pthread_mutex_lock(&p->fd_lock);
        result = !svc && number < sizeof(calls) / sizeof(calls[0]) && calls[number]
                         ? calls[number](p, args) : extension_call(p, svc, number, args);
        if (lock_fd)
            pthread_mutex_unlock(&p->fd_lock);
    }
    if (p->trace)
        c64_diagnostic("syscall=%" PRIu64 " svc=%u x0=0x%" PRIx64 " x1=0x%" PRIx64 " x2=0x%" PRIx64
                       " x3=0x%" PRIx64 " x4=0x%" PRIx64 " x5=0x%" PRIx64 " result=%" PRId64,
                       number, (unsigned)svc, args[0], args[1], args[2], args[3], args[4], args[5], result);
    return result;
}
