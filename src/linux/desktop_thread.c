#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#ifdef __linux__
#include "jit/frontend.h"
#include "compiler/storage.h"
#include "executor/executor.h"
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#if defined(__riscv) && defined(__has_include)
#if __has_include(<sys/rseq.h>)
#include <sys/rseq.h>
#define C64_HOST_RSEQ 1
#endif
#endif
#endif

static const char *crash_trace_target(void) {
    static int checked = 0;
    static const char *target = nullptr;
    if (!checked) {
        const char *v = getenv("CRAFT64_TRACE_CRASH");
        if (v && v[0] && v[0] != '0')
            target = v;
        checked = 1;
    }
    return target;
}

static bool trace_crash(void) {
    return crash_trace_target() != nullptr;
}

void c64_crash_log(const char *fmt, ...) {
    const char *target = crash_trace_target();
    if (!target)
        return;
    int fd = STDERR_FILENO;
    bool close_fd = false;
    if (target[0] == '/') {
        fd = open(target, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0)
            return;
        close_fd = true;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vdprintf(fd, fmt, ap);
    va_end(ap);
    if (close_fd)
        close(fd);
}

thread_local c64_thread *c64_current_thread;
static pthread_mutex_t signal_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned users;
static struct sigaction old_urgent;

/* SIGURG interrupts a blocking host call and ends a guest slice early: the
   handler shortens the native budget of the interrupted thread. */
static void interrupt_wait(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    c64_signal_interrupt(context);
}

/* Guest slices are long. Exclusive holders, signals and exit interrupt them. */
enum { SLICE = 1u << 22 };

#if defined(__SANITIZE_THREAD__)
#define C64_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define C64_TSAN_ENABLED 1
#endif
#endif

void c64_gate_enter_shared(c64_process *p, c64_thread *t) {
    for (;;) {
#ifdef C64_TSAN_ENABLED
        __atomic_exchange_n(&t->in_gate, 1u, __ATOMIC_SEQ_CST);
#else
        __atomic_store_n(&t->in_gate, 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
        if (__builtin_expect(__atomic_load_n(&p->gate_writers, __ATOMIC_ACQUIRE) == 0, 1)) {
            c64_vm_gate_held = true;
            return;
        }
        __atomic_store_n(&t->in_gate, 0u, __ATOMIC_RELEASE);
        pthread_mutex_lock(&p->gate_writer_lock);
        while (__atomic_load_n(&p->gate_writers, __ATOMIC_ACQUIRE) != 0)
            pthread_cond_wait(&p->gate_cond, &p->gate_writer_lock);
        pthread_mutex_unlock(&p->gate_writer_lock);
    }
}

void c64_gate_leave_shared(c64_thread *t) {
    c64_vm_gate_held = false;
    if (t)
        __atomic_store_n(&t->in_gate, 0u, __ATOMIC_RELEASE);
}

void c64_gate_exclusive(c64_process *p) {
    pthread_mutex_lock(&p->gate_writer_lock);
    __atomic_fetch_add(&p->gate_writers, 1u, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE))
        return;
    /* Wait until every other thread has left the shared gate, interrupting any
       executing guest slices with SIGURG so long slices drain promptly. */
    unsigned spins = 0;
    for (;;) {
        bool busy = false;
        pthread_mutex_lock(&p->thread_lock);
        for (c64_thread *t = p->threads; t; t = t->next) {
            if (t == c64_current_thread)
                continue;
            if (__atomic_load_n(&t->in_gate, __ATOMIC_SEQ_CST) != 0) {
                busy = true;
                if (__atomic_load_n(&t->executing, __ATOMIC_ACQUIRE) &&
                    (spins == 0 || (spins & 7u) == 0))
                    (void)pthread_kill(t->host, SIGURG);
            }
        }
        pthread_mutex_unlock(&p->thread_lock);
        if (!busy)
            return;
        ++spins;
        if (spins < 16) {
            sched_yield();
        } else {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 200000};
            nanosleep(&ts, nullptr);
        }
    }
}

void c64_gate_release(c64_process *p) {
    __atomic_fetch_sub(&p->gate_writers, 1u, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&p->gate_cond);
    pthread_mutex_unlock(&p->gate_writer_lock);
}

static void wake_threads(c64_process *p) {
    for (c64_thread *t = p->threads; t; t = t->next)
        if (t != c64_current_thread)
            (void)pthread_kill(t->host, SIGURG);
}

static void wake_and_wait(c64_process *p) {
    wake_threads(p);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 10000000;
    if (until.tv_nsec >= 1000000000) {
        ++until.tv_sec;
        until.tv_nsec -= 1000000000;
    }
    pthread_cond_timedwait(&p->thread_cond, &p->thread_lock, &until);
}

void c64_desktop_exit_group(c64_process *p, uint8_t code) {
    pthread_mutex_lock(&p->thread_lock);
    if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
        p->exit_status = code;
        __atomic_store_n(&p->exited, true, __ATOMIC_RELEASE);
    }
    wake_threads(p);
    pthread_cond_broadcast(&p->thread_cond);
    pthread_mutex_unlock(&p->thread_lock);
}

static inline void *fast_direct_ptr(c64_vm *vm, uint64_t addr, size_t len, bool write) {
    if (!addr || !vm->direct.mapping || !vm->direct.permissions ||
        addr >= C64_APERTURE || len > C64_APERTURE - addr)
        return nullptr;
    /* Aliased shared pages already have C64_PERM_WRITE cleared in
       vm->direct.permissions[], so checking perm[pg] is exact per page. */
    const uint8_t *perm = vm->direct.permissions;
    uint64_t first = addr >> 12, last = (addr + len - 1) >> 12;
    if (first == last) {
        uint8_t p = perm[first];
        if (write ? ((p & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
                     (C64_PERM_READ | C64_PERM_WRITE))
                  : !(p & C64_PERM_READ))
            return nullptr;
        return (void *)(vm->direct.bias + addr);
    }
    uint64_t pg = first;
    if (write) {
        const uint64_t mask8 =
            UINT64_C(0x0101010101010101) * (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC);
        const uint64_t want8 = UINT64_C(0x0101010101010101) * (C64_PERM_READ | C64_PERM_WRITE);
        for (; pg + 7 <= last; pg += 8) {
            uint64_t w;
            memcpy(&w, perm + pg, sizeof(w));
            if ((w & mask8) != want8)
                return nullptr;
        }
        for (; pg <= last; ++pg)
            if ((perm[pg] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
                (C64_PERM_READ | C64_PERM_WRITE))
                return nullptr;
    } else {
        const uint64_t want8 = UINT64_C(0x0101010101010101) * C64_PERM_READ;
        for (; pg + 7 <= last; pg += 8) {
            uint64_t w;
            memcpy(&w, perm + pg, sizeof(w));
            if ((w & want8) != want8)
                return nullptr;
        }
        for (; pg <= last; ++pg)
            if (!(perm[pg] & C64_PERM_READ))
                return nullptr;
    }
    return (void *)(vm->direct.bias + addr);
}

static int fast_pin_fd(c64_process *p, c64_thread *t, uint64_t guest, c64_file **out_file) {
    if (__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) <= 1) {
        c64_file *f = c64_fd_get(p, guest);
        *out_file = nullptr;
        return f ? f->host : -1;
    }
    pthread_mutex_lock(&p->fd_lock);
    c64_file *f = c64_fd_get(p, guest);
    int host = -1;
    if (f && f->host >= 0) {
        host = f->host;
        __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&t->active_fast_file, f, __ATOMIC_RELEASE);
        *out_file = f;
    }
    pthread_mutex_unlock(&p->fd_lock);
    return host;
}

static void fast_unpin_fd(c64_process *p, c64_thread *t, c64_file *f) {
    if (!f)
        return;
    __atomic_store_n(&t->active_fast_file, nullptr, __ATOMIC_RELEASE);
    c64_file_release(p, f);
}

static inline c64_page *fast_futex_page(c64_thread *t, c64_vm *vm, uint64_t addr) {
    uint64_t pgno = addr >> 12;
    if (t->futex_cache_epoch == vm->mapping_epoch && t->futex_cache_pg == pgno)
        return t->futex_cache_page;
    c64_page *pg = c64_translate_page(vm, pgno);
    if (pg && (pg->permissions & C64_PERM_READ)) {
        t->futex_cache_epoch = vm->mapping_epoch;
        t->futex_cache_pg = pgno;
        t->futex_cache_page = pg;
        return pg;
    }
    return nullptr;
}

static inline void fast_clear_reservation(c64_vm *vm) {
    if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE) && vm->monitor)
        c64_reservation_clear(vm->monitor);
}

static void futex_thread_attach(c64_process *p, c64_thread *t) {
    if (!t)
        return;
    __atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&p->futex_wait_lock);
    t->futex_prev = nullptr;
    t->futex_next = p->futex_waiters;
    if (p->futex_waiters)
        p->futex_waiters->futex_prev = t;
    p->futex_waiters = t;
    pthread_mutex_unlock(&p->futex_wait_lock);
}

static void futex_thread_detach(c64_process *p, c64_thread *t) {
    if (!t)
        return;
    __atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&p->futex_wait_lock);
    if (t->futex_prev)
        t->futex_prev->futex_next = t->futex_next;
    else if (p->futex_waiters == t)
        p->futex_waiters = t->futex_next;
    if (t->futex_next)
        t->futex_next->futex_prev = t->futex_prev;
    t->futex_prev = nullptr;
    t->futex_next = nullptr;
    pthread_mutex_unlock(&p->futex_wait_lock);
}

static inline void futex_wait_register(c64_process *p, c64_thread *t, uintptr_t host_addr) {
    (void)p;
    if (t && host_addr)
        __atomic_store_n(&t->futex_host_addr, host_addr, __ATOMIC_RELEASE);
}

static inline void futex_wait_unregister(c64_process *p, c64_thread *t) {
    (void)p;
    if (t)
        __atomic_store_n(&t->futex_host_addr, 0, __ATOMIC_RELEASE);
}

/* Called by c64_direct_close() under vm->lock right before munmap(d->alias).
   Wakes every sibling thread blocked in SYS_futex on d->alias and waits until
   it leaves the syscall so it can transparently re-wait on the migrated heap
   page instead of hanging forever on an unmapped futex key. */
static void desktop_before_direct_unmap(void *ctx, uintptr_t start, uintptr_t end) {
    c64_process *p = ctx;
    c64_thread *self = c64_current_thread;
    unsigned total_woke = 0;
    for (;;) {
        uintptr_t addrs[64];
        pthread_t hosts[64];
        unsigned count = 0;
        pthread_mutex_lock(&p->futex_wait_lock);
        for (c64_thread *cur = p->futex_waiters; cur && count < 64u; cur = cur->futex_next) {
            if (cur == self)
                continue;
            uintptr_t u = __atomic_load_n(&cur->futex_host_addr, __ATOMIC_ACQUIRE);
            if (u >= start && u < end) {
                addrs[count] = u;
                hosts[count] = cur->host;
                ++count;
            }
        }
        pthread_mutex_unlock(&p->futex_wait_lock);
        if (!count)
            break;
        total_woke += count;
        for (unsigned i = 0; i < count; ++i) {
            (void)syscall(SYS_futex, (void *)addrs[i], FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
            (void)syscall(SYS_futex, (void *)addrs[i], FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
            (void)pthread_kill(hosts[i], SIGURG);
        }
        sched_yield();
    }
    if (total_woke || crash_trace_target())
        c64_crash_log("craft64-crash: pid=%d direct_va_close woke_futex=%u\n", (int)getpid(),
                      total_woke);
}

static bool fast_prepare_iov(c64_vm *vm, uint64_t g_iov, uint64_t g_cnt, bool write,
                             struct iovec out[16], size_t *out_cnt) {
    if (!g_cnt || g_cnt > 16)
        return false;
    void *raw = fast_direct_ptr(vm, g_iov, (size_t)g_cnt * sizeof(struct iovec), false);
    if (!raw)
        return false;
    size_t total = 0;
    const struct iovec *src = raw;
    for (uint64_t i = 0; i < g_cnt; ++i) {
        uint64_t base = (uint64_t)(uintptr_t)src[i].iov_base;
        size_t len = src[i].iov_len;
        if (len > C64_IO_LIMIT - total)
            return false;
        total += len;
        if (!len) {
            out[i] = (struct iovec){nullptr, 0};
            continue;
        }
        void *hp = fast_direct_ptr(vm, base, len, write);
        if (!hp)
            return false;
        out[i] = (struct iovec){hp, len};
    }
    *out_cnt = (size_t)g_cnt;
    return true;
}

static inline bool fast_rseq_check(c64_thread *t) {
    if (!t->rseq_area)
        return true;
#ifdef C64_HOST_RSEQ
    if (__rseq_size >= 8u) {
        const volatile uint32_t *cp =
            (const volatile uint32_t *)(const void *)((const char *)__builtin_thread_pointer() +
                                                      __rseq_offset +
                                                      offsetof(struct rseq, cpu_id));
        uint32_t id = *cp;
        if (id == t->rseq_cpu)
            return true;
        return c64_rseq_resume(t);
    }
    if ((++t->rseq_tick & 63u) != 0)
        return true;
#endif
    return c64_rseq_resume(t);
}

static void fast_yield_check(c64_process *p, c64_thread *t, c64_engine *e) {
    if (!fast_rseq_check(t) || __atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
        e->fast_syscall_yield = true;
}

/* Handle high-frequency non-blocking and blocking syscalls directly inside
   c64_jit_dispatch, avoiding run_thread exit, c64_desktop_syscall dispatch,
   rseq refresh, and redundant gate/VM lock acquisitions. */
static bool desktop_fast_syscall(void *opaque, c64_engine *e, uint16_t svc) {
    (void)svc;
    c64_thread *t = opaque;
    c64_process *p = t->process;
    if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
        return false;
    uint64_t *a = e->context.x;
    uint64_t nr = a[8];
    c64_vm *vm = p->vm;
    switch (nr) {
    case 113: /* clock_gettime */
    case 114: /* clock_getres */ {
        struct timespec ts;
        int rc = nr == 113 ? clock_gettime((clockid_t)a[0], &ts) : clock_getres((clockid_t)a[0], &ts);
        if (rc < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        if (nr == 114 && !a[1]) {
            a[0] = 0;
            return true;
        }
        void *dst = fast_direct_ptr(vm, a[1], sizeof(ts), true);
        if (!dst)
            return false;
        memcpy(dst, &ts, sizeof(ts));
        a[0] = 0;
        return true;
    }
    case 169: /* gettimeofday */ {
        if (a[1])
            return false;
        struct timeval tv;
        if (gettimeofday(&tv, nullptr) < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        if (a[0]) {
            void *dst = fast_direct_ptr(vm, a[0], sizeof(tv), true);
            if (!dst)
                return false;
            memcpy(dst, &tv, sizeof(tv));
        }
        a[0] = 0;
        return true;
    }
    case 178: /* gettid */
        a[0] = (uint64_t)(int64_t)t->tid;
        return true;
    case 172: /* getpid */
        a[0] = (uint64_t)(int64_t)getpid();
        return true;
    case 173: /* getppid */
        a[0] = (uint64_t)(int64_t)getppid();
        return true;
    case 174: /* getuid */
        a[0] = (uint64_t)getuid();
        return true;
    case 175: /* geteuid */
        a[0] = (uint64_t)geteuid();
        return true;
    case 176: /* getgid */
        a[0] = (uint64_t)getgid();
        return true;
    case 177: /* getegid */
        a[0] = (uint64_t)getegid();
        return true;
    case 124: /* sched_yield */
        a[0] = (uint64_t)c64_host_result(sched_yield());
        return true;
    case 98: /* futex (O(1) wake/requeue/wake_op/EAGAIN + in-dispatch blocking wait) */ {
        int cmd = (int)a[1] & FUTEX_CMD_MASK;
        if (a[0] & 3u)
            return false;
        if (cmd != FUTEX_WAKE && cmd != FUTEX_WAKE_BITSET &&
            cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET &&
            cmd != FUTEX_CMP_REQUEUE && cmd != FUTEX_WAKE_OP)
            return false;
        if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
            if (vm->direct.mapping && vm->direct.permissions && a[0] < C64_APERTURE &&
                (vm->direct.permissions[a[0] >> 12] & C64_PERM_READ)) {
                const uint32_t *du = (const uint32_t *)(vm->direct.bias + a[0]);
                if (__atomic_load_n(du, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
                    a[0] = (uint64_t)(int64_t)-EAGAIN;
                    return true;
                }
            }
        }
        c64_page *pg = fast_futex_page(t, vm, a[0]);
        if (!pg)
            return false;
        void *u = c64_page_data(vm, pg) + (a[0] % C64_PAGE_SIZE);
        if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
            a[0] = (uint64_t)c64_host_result(
                syscall(SYS_futex, u, a[1], a[2], a[3], (uintptr_t)0, a[5]));
            return true;
        }
        if (cmd == FUTEX_CMP_REQUEUE || cmd == FUTEX_WAKE_OP) {
            if (a[4] & 3u)
                return false;
            c64_page *pg2 = (a[4] >> 12) == (a[0] >> 12) ? pg : c64_translate_page(vm, a[4] >> 12);
            if (!pg2 || !(pg2->permissions & C64_PERM_READ))
                return false;
            void *u2 = c64_page_data(vm, pg2) + (a[4] % C64_PAGE_SIZE);
            a[0] = (uint64_t)c64_host_result(
                syscall(SYS_futex, u, a[1], a[2], a[3], u2, a[5]));
            return true;
        }
        if (__atomic_load_n((const uint32_t *)u, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
            a[0] = (uint64_t)(int64_t)-EAGAIN;
            return true;
        }
        struct timespec ts, deadline = {0};
        bool has_rel_timeout = false;
        if (a[3]) {
            void *tptr = fast_direct_ptr(vm, a[3], sizeof(ts), false);
            if (!tptr)
                return false;
            memcpy(&ts, tptr, sizeof(ts));
            if (cmd == FUTEX_WAIT) {
                if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
                    a[0] = (uint64_t)(int64_t)-EINVAL;
                    return true;
                }
                struct timespec now;
                if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
                    deadline.tv_sec = now.tv_sec + ts.tv_sec + (now.tv_nsec + ts.tv_nsec) / 1000000000L;
                    deadline.tv_nsec = (now.tv_nsec + ts.tv_nsec) % 1000000000L;
                    has_rel_timeout = true;
                }
            }
        }
        int64_t rc = 0;
        for (;;) {
            bool had_direct = vm->direct.alias != nullptr;
            bool pin_page = !had_direct || pg->shared_host != nullptr || !c64_in_aperture(pg->number);
            if (pin_page)
                __atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
            if (had_direct)
                futex_wait_register(p, t, (uintptr_t)u);
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
            rc = c64_host_result(
                syscall(SYS_futex, u, a[1], a[2], a[3] ? (uintptr_t)&ts : 0, (uintptr_t)0, a[5]));
            if (had_direct)
                futex_wait_unregister(p, t);
            if (pin_page)
                c64_page_free(pg);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
            if (!(had_direct && !vm->direct.alias && (rc == 0 || rc == -EINTR || rc == -EFAULT)))
                break;
            pg = fast_futex_page(t, vm, a[0]);
            if (!pg) {
                rc = -EFAULT;
                break;
            }
            u = c64_page_data(vm, pg) + (a[0] % C64_PAGE_SIZE);
            if (__atomic_load_n((const uint32_t *)u, __ATOMIC_ACQUIRE) != (uint32_t)a[2]) {
                rc = -EAGAIN;
                break;
            }
            if (c64_interrupt_requested(p)) {
                rc = -EINTR;
                break;
            }
            if (has_rel_timeout) {
                struct timespec now;
                if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
                    int64_t ds = (int64_t)deadline.tv_sec - (int64_t)now.tv_sec;
                    int64_t dn = (int64_t)deadline.tv_nsec - (int64_t)now.tv_nsec;
                    if (dn < 0) {
                        --ds;
                        dn += 1000000000L;
                    }
                    if (ds < 0 || (ds == 0 && dn == 0)) {
                        rc = -ETIMEDOUT;
                        break;
                    }
                    ts.tv_sec = (time_t)ds;
                    ts.tv_nsec = (long)dn;
                }
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 63: /* read */
    case 64: /* write */
    case 67: /* pread64 */
    case 68: /* pwrite64 */ {
        size_t max_len = (nr == 67 || nr == 68) ? (16u << 20) : C64_IO_LIMIT;
        if (!a[2] || a[2] > max_len)
            return false;
        bool is_read = nr == 63 || nr == 67;
        void *buf = fast_direct_ptr(vm, a[1], (size_t)a[2], is_read);
        if (!buf)
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        bool threaded = f != nullptr;
        if (threaded) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
        }
        int64_t rc;
        if (nr == 63)
            C64_RETRY_INTR(rc, p, read(host, buf, (size_t)a[2]));
        else if (nr == 64)
            C64_RETRY_INTR(rc, p, write(host, buf, (size_t)a[2]));
        else if (nr == 67)
            C64_RETRY_INTR(rc, p, pread(host, buf, (size_t)a[2], (off_t)a[3]));
        else
            C64_RETRY_INTR(rc, p, pwrite(host, buf, (size_t)a[2], (off_t)a[3]));
        if (threaded) {
            fast_unpin_fd(p, t, f);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        }
        if (is_read && rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 65: /* readv */
    case 66: /* writev */ {
        struct iovec iov[16];
        size_t iovcnt = 0;
        if (!fast_prepare_iov(vm, a[1], a[2], nr == 65, iov, &iovcnt))
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        int64_t rc;
        C64_RETRY_INTR(rc, p,
                       nr == 65 ? readv(host, iov, (int)iovcnt) : writev(host, iov, (int)iovcnt));
        fast_unpin_fd(p, t, f);
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        if (nr == 65 && rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 206: /* sendto (connected + UDP/Unix sockaddr fast path) */
    case 207: /* recvfrom (connected + UDP/Unix sockaddr fast path) */ {
        if (a[2] > C64_IO_LIMIT)
            return false;
        uint8_t dummy = 0;
        void *buf = a[2] ? fast_direct_ptr(vm, a[1], (size_t)a[2], nr == 207) : &dummy;
        if (!buf)
            return false;
        struct sockaddr_storage sa;
        socklen_t salen = 0, scap = 0;
        if (a[4]) {
            if (nr == 206) {
                if (a[5] > sizeof(sa))
                    return false;
                salen = (socklen_t)a[5];
                void *sptr = salen ? fast_direct_ptr(vm, a[4], salen, false) : nullptr;
                if (salen && !sptr)
                    return false;
                if (salen)
                    memcpy(&sa, sptr, salen);
            } else {
                void *lptr = a[5] ? fast_direct_ptr(vm, a[5], sizeof(socklen_t), true) : nullptr;
                if (!lptr)
                    return false;
                memcpy(&salen, lptr, sizeof(salen));
                if (salen > sizeof(sa))
                    salen = sizeof(sa);
                scap = salen;
                if (salen && !fast_direct_ptr(vm, a[4], salen, true))
                    return false;
            }
        }
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        int64_t rc;
        C64_RETRY_INTR(rc, p,
                       nr == 206
                           ? sendto(host, buf, (size_t)a[2], (int)a[3],
                                    a[4] ? (const struct sockaddr *)&sa : nullptr, salen)
                           : recvfrom(host, buf, (size_t)a[2], (int)a[3],
                                      a[4] ? (struct sockaddr *)&sa : nullptr,
                                      a[4] ? &salen : nullptr));
        fast_unpin_fd(p, t, f);
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        if (nr == 207 && rc >= 0) {
            if (a[4]) {
                size_t copy = salen < scap ? salen : scap;
                void *aptr = copy ? fast_direct_ptr(vm, a[4], copy, true) : nullptr;
                void *lptr = fast_direct_ptr(vm, a[5], sizeof(salen), true);
                if (copy && aptr)
                    memcpy(aptr, &sa, copy);
                else if (copy && c64_copyout(p, a[4], &sa, copy))
                    rc = -EFAULT;
                if (rc >= 0) {
                    if (lptr)
                        memcpy(lptr, &salen, sizeof(salen));
                    else if (c64_copyout(p, a[5], &salen, sizeof(salen)))
                        rc = -EFAULT;
                }
            }
            if (rc > 0 || a[4])
                fast_clear_reservation(vm);
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 211: /* sendmsg (connected, no control/SCM_RIGHTS fast path) */
    case 212: /* recvmsg (connected, no control/SCM_RIGHTS fast path) */ {
        void *hdr_ptr = fast_direct_ptr(vm, a[1], sizeof(struct msghdr), nr == 212);
        if (!hdr_ptr)
            return false;
        struct msghdr g;
        memcpy(&g, hdr_ptr, sizeof(g));
        if (g.msg_name || g.msg_namelen || g.msg_controllen || !g.msg_iovlen || g.msg_iovlen > 16)
            return false;
        struct iovec hiov[16];
        size_t iovcnt = 0;
        if (!fast_prepare_iov(vm, (uint64_t)(uintptr_t)g.msg_iov, (uint64_t)g.msg_iovlen,
                              nr == 212, hiov, &iovcnt))
            return false;
        struct msghdr hmsg = {.msg_iov = hiov, .msg_iovlen = iovcnt};
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        int64_t rc;
        if (nr == 211)
            C64_RETRY_INTR(rc, p, sendmsg(host, &hmsg, (int)a[2]));
        else
            C64_RETRY_INTR(rc, p, recvmsg(host, &hmsg, (int)a[2] | MSG_CMSG_CLOEXEC));
        fast_unpin_fd(p, t, f);
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        if (nr == 212 && rc >= 0) {
            g.msg_flags = (int)((unsigned)hmsg.msg_flags & (~(unsigned)MSG_CMSG_CLOEXEC | (unsigned)a[2]));
            void *wptr = fast_direct_ptr(vm, a[1], sizeof(g), true);
            if (wptr) {
                memcpy(wptr, &g, sizeof(g));
                fast_clear_reservation(vm);
            } else if (c64_copyout(p, a[1], &g, sizeof(g))) {
                rc = -EFAULT;
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 73: /* ppoll (multi-fd <= 64 !sigmask fast path: GLib/Qt/X11/Wayland/Mojo) */ {
        if (a[1] > 64 || a[3])
            return false;
        size_t nfds = (size_t)a[1];
        size_t bytes = nfds * sizeof(struct pollfd);
        void *pptr = nfds ? fast_direct_ptr(vm, a[0], bytes, true) : nullptr;
        if (nfds && !pptr)
            return false;
        struct timespec ts;
        if (a[2]) {
            void *tptr = fast_direct_ptr(vm, a[2], sizeof(ts), false);
            if (!tptr)
                return false;
            memcpy(&ts, tptr, sizeof(ts));
        }
        struct pollfd gpfd[64], hpfd[64];
        c64_file *pinned[64];
        size_t npinned = 0;
        if (nfds) {
            memcpy(gpfd, pptr, bytes);
            bool any_pos = false;
            for (size_t i = 0; i < nfds; ++i) {
                hpfd[i] = gpfd[i];
                hpfd[i].revents = 0;
                if (gpfd[i].fd >= 0)
                    any_pos = true;
            }
            if (any_pos) {
                pthread_mutex_lock(&p->fd_lock);
                for (size_t i = 0; i < nfds; ++i) {
                    if (gpfd[i].fd < 0)
                        continue;
                    c64_file *f = c64_fd_get(p, (uint64_t)(unsigned)gpfd[i].fd);
                    if (f && f->host >= 0) {
                        hpfd[i].fd = f->host;
                        __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
                        pinned[npinned++] = f;
                    } else {
                        hpfd[i].fd = -1;
                        hpfd[i].revents = POLLNVAL;
                    }
                }
                pthread_mutex_unlock(&p->fd_lock);
            }
            if (nfds == 1 && gpfd[0].fd >= 0 && hpfd[0].revents == POLLNVAL) {
                gpfd[0].revents = POLLNVAL;
                memcpy(pptr, gpfd, sizeof(gpfd[0]));
                fast_clear_reservation(vm);
                a[0] = 1;
                return true;
            }
        }
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        int64_t rc = c64_host_result(
            syscall(SYS_ppoll, nfds ? hpfd : nullptr, nfds, a[2] ? &ts : nullptr, nullptr, a[4]));
        for (size_t i = 0; i < npinned; ++i)
            c64_file_release(p, pinned[i]);
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        if (rc >= 0 && nfds) {
            int64_t extra = 0;
            for (size_t i = 0; i < nfds; ++i) {
                if (gpfd[i].fd >= 0 && hpfd[i].fd < 0 && hpfd[i].revents == POLLNVAL) {
                    gpfd[i].revents = POLLNVAL;
                    ++extra;
                } else {
                    gpfd[i].revents = hpfd[i].revents;
                }
            }
            rc += extra;
            void *wptr = fast_direct_ptr(vm, a[0], bytes, true);
            if (wptr) {
                memcpy(wptr, gpfd, bytes);
                fast_clear_reservation(vm);
            } else if (c64_copyout(p, a[0], gpfd, bytes)) {
                rc = -EFAULT;
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 21: /* epoll_ctl */ {
        struct epoll_event ev = {0};
        if (a[1] != EPOLL_CTL_DEL) {
            typedef struct {
                uint32_t events, pad;
                uint64_t data;
            } fast_epoll_event;
            void *eptr = fast_direct_ptr(vm, a[3], sizeof(fast_epoll_event), false);
            if (!eptr)
                return false;
            fast_epoll_event g;
            memcpy(&g, eptr, sizeof(g));
            ev.events = g.events;
            ev.data.u64 = g.data;
        }
        pthread_mutex_lock(&p->fd_lock);
        c64_file *ef = c64_fd_get(p, a[0]);
        c64_file *tf = c64_fd_get(p, a[2]);
        int efd = ef && ef->host >= 0 ? ef->host : -1;
        int tfd = tf && tf->host >= 0 ? tf->host : -1;
        if (efd >= 0 && tfd >= 0) {
            __atomic_add_fetch(&ef->refs, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&tf->refs, 1, __ATOMIC_RELAXED);
        }
        pthread_mutex_unlock(&p->fd_lock);
        if (efd < 0 || tfd < 0)
            return false;
        int64_t rc = c64_host_result(epoll_ctl(efd, (int)a[1], tfd, &ev));
        c64_file_release(p, ef);
        c64_file_release(p, tf);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 22:  /* epoll_pwait (common !sigmask, maxevents <= 64 path) */
    case 441: /* epoll_pwait2 (common !sigmask, maxevents <= 64 path) */ {
#ifndef SYS_epoll_pwait2
        if (nr == 441)
            return false;
#endif
        if ((int)a[2] <= 0 || a[2] > 64 || a[4])
            return false;
        struct timespec ts;
        if (nr == 441 && a[3]) {
            void *tptr = fast_direct_ptr(vm, a[3], sizeof(ts), false);
            if (!tptr)
                return false;
            memcpy(&ts, tptr, sizeof(ts));
        }
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        struct epoll_event evs[64];
        bool threaded = f != nullptr;
        void *direct_dst = nullptr;
        if (!threaded && sizeof(struct epoll_event) == 16 &&
            offsetof(struct epoll_event, events) == 0 && offsetof(struct epoll_event, data) == 8)
            direct_dst = fast_direct_ptr(vm, a[1], (size_t)a[2] * 16u, true);
        if (threaded) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
        }
        int64_t rc = c64_host_result(
#ifdef SYS_epoll_pwait2
            nr == 441 ? syscall(SYS_epoll_pwait2, host, direct_dst ? direct_dst : (void *)evs, a[2],
                                a[3] ? (uintptr_t)&ts : 0, nullptr, a[5])
                      :
#endif
                      syscall(SYS_epoll_pwait, host, direct_dst ? direct_dst : (void *)evs, a[2],
                              a[3], nullptr, a[5]));
        if (threaded) {
            fast_unpin_fd(p, t, f);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        }
        if (rc > 0 && direct_dst) {
            fast_clear_reservation(vm);
        } else if (rc > 0) {
            typedef struct {
                uint32_t events, pad;
                uint64_t data;
            } fast_epoll_event;
            fast_epoll_event g[64];
            for (int i = 0; i < rc; ++i)
                g[i] = (fast_epoll_event){.events = evs[i].events, .data = evs[i].data.u64};
            size_t bytes = (size_t)rc * sizeof(*g);
            void *dst = fast_direct_ptr(vm, a[1], bytes, true);
            if (dst) {
                memcpy(dst, g, bytes);
                fast_clear_reservation(vm);
            } else if (c64_copyout(p, a[1], g, bytes)) {
                rc = -EFAULT;
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 62: /* lseek */ {
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc = c64_host_result(lseek(host, (off_t)a[1], (int)a[2]));
        fast_unpin_fd(p, t, f);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 86: /* timerfd_settime */
    case 87: /* timerfd_gettime */ {
        uint64_t dest = a[nr == 86 ? 3 : 1];
        void *dptr = (dest || nr == 87) ? fast_direct_ptr(vm, dest, sizeof(struct itimerspec), true)
                                        : nullptr;
        if ((dest || nr == 87) && !dptr)
            return false;
        struct itimerspec next, old;
        if (nr == 86) {
            void *sptr = fast_direct_ptr(vm, a[2], sizeof(next), false);
            if (!sptr)
                return false;
            memcpy(&next, sptr, sizeof(next));
        }
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int rc = nr == 86 ? timerfd_settime(host, (int)a[1], &next, &old)
                          : timerfd_gettime(host, &old);
        int err = rc < 0 ? errno : 0;
        fast_unpin_fd(p, t, f);
        if (rc < 0) {
            a[0] = (uint64_t)(int64_t)-err;
            return true;
        }
        if (dptr) {
            memcpy(dptr, &old, sizeof(old));
            fast_clear_reservation(vm);
        }
        a[0] = 0;
        return true;
    }
    case 101: /* nanosleep */
    case 115: /* clock_nanosleep */ {
        unsigned idx = nr == 101 ? 0 : 2;
        void *rptr = fast_direct_ptr(vm, a[idx], sizeof(struct timespec), false);
        if (!rptr)
            return false;
        struct timespec req, rem = {0};
        memcpy(&req, rptr, sizeof(req));
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        int err = clock_nanosleep(nr == 101 ? CLOCK_MONOTONIC : (clockid_t)a[0],
                                  nr == 101 ? 0 : (int)a[1], &req, &rem);
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        int64_t rc = -(int64_t)err;
        if (err == EINTR && a[idx + 1] && (nr == 101 || !(a[1] & TIMER_ABSTIME))) {
            void *wptr = fast_direct_ptr(vm, a[idx + 1], sizeof(rem), true);
            if (wptr) {
                memcpy(wptr, &rem, sizeof(rem));
                fast_clear_reservation(vm);
            } else if (c64_copyout(p, a[idx + 1], &rem, sizeof(rem))) {
                rc = -EFAULT;
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 25: /* fcntl (F_GETFL/F_SETFL/F_GETFD/F_SETFD fast path) */ {
        int cmd = (int)a[1];
        if (cmd == F_GETFD || cmd == F_SETFD) {
            pthread_mutex_lock(&p->fd_lock);
            int64_t rc = c64_fcntl(p, a);
            pthread_mutex_unlock(&p->fd_lock);
            a[0] = (uint64_t)rc;
            return true;
        }
        if (cmd != F_GETFL && cmd != F_SETFL)
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc;
        if (cmd == F_GETFL) {
            int fl = fcntl(host, F_GETFL);
            rc = fl < 0 ? -errno : (int64_t)c64_guest_flags(fl);
        } else {
            rc = c64_host_result(fcntl(host, F_SETFL, c64_open_flags((unsigned)a[2])));
        }
        fast_unpin_fd(p, t, f);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 278: /* getrandom */ {
#ifdef SYS_getrandom
        if (!a[1] || a[1] > 4096)
            return false;
        void *dst = fast_direct_ptr(vm, a[0], (size_t)a[1], true);
        if (!dst)
            return false;
        int64_t rc = c64_host_result(syscall(SYS_getrandom, dst, (size_t)a[1], (unsigned)a[2]));
        if (rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        return true;
#else
        return false;
#endif
    }
    case 123: /* sched_getaffinity */ {
        if (!a[1] || a[1] > 4096)
            return false;
        void *dst = fast_direct_ptr(vm, a[2], (size_t)a[1], true);
        if (!dst)
            return false;
        int64_t rc = c64_host_result(syscall(SYS_sched_getaffinity, a[0], (size_t)a[1], dst));
        if (rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 153: /* times */ {
        void *dst = a[0] ? fast_direct_ptr(vm, a[0], sizeof(struct tms), true) : nullptr;
        if (a[0] && !dst)
            return false;
        struct tms tm = {0};
        clock_t rc = times(&tm);
        if (rc == (clock_t)-1) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        if (dst) {
            memcpy(dst, &tm, sizeof(tm));
            fast_clear_reservation(vm);
        }
        a[0] = (uint64_t)(int64_t)rc;
        return true;
    }
    case 165: /* getrusage */ {
        void *dst = fast_direct_ptr(vm, a[1], sizeof(struct rusage), true);
        if (!dst)
            return false;
        struct rusage ru = {0};
        if (getrusage((int)a[0], &ru) < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        memcpy(dst, &ru, sizeof(ru));
        fast_clear_reservation(vm);
        a[0] = 0;
        return true;
    }
    case 168: /* getcpu */ {
        void *d0 = a[0] ? fast_direct_ptr(vm, a[0], sizeof(unsigned), true) : nullptr;
        void *d1 = a[1] ? fast_direct_ptr(vm, a[1], sizeof(unsigned), true) : nullptr;
        if ((a[0] && !d0) || (a[1] && !d1))
            return false;
        unsigned cpu = 0, node = 0;
        if (syscall(SYS_getcpu, d0 ? &cpu : nullptr, d1 ? &node : nullptr, nullptr) < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        if (d0)
            memcpy(d0, &cpu, sizeof(cpu));
        if (d1)
            memcpy(d1, &node, sizeof(node));
        if (d0 || d1)
            fast_clear_reservation(vm);
        a[0] = 0;
        return true;
    }
    case 283: /* membarrier */ {
#ifdef SYS_membarrier
        a[0] = (uint64_t)c64_host_result(
            syscall(SYS_membarrier, (int)a[0], (unsigned)a[1], (int)a[2]));
        return true;
#else
        return false;
#endif
    }
    case 57: /* close */ {
        pthread_mutex_lock(&p->fd_lock);
        int64_t rc = c64_fd_close(p, a[0]);
        pthread_mutex_unlock(&p->fd_lock);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 29: /* ioctl (hot FIONREAD/FIONBIO/TIOCGWINSZ/TCGETS fast path) */ {
        unsigned long op = (uint32_t)a[1];
        if (op != FIONREAD && op != FIONBIO && op != TIOCGWINSZ && op != TCGETS)
            return false;
        size_t n = op == TIOCGWINSZ ? 8u : (op == TCGETS ? 36u : 4u);
        bool write_in = op == FIONBIO;
        void *ptr = fast_direct_ptr(vm, a[2], n, !write_in);
        if (!ptr)
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        alignas(8) char buf[36];
        if (write_in)
            memcpy(buf, ptr, n);
        int rc = ioctl(host, op, buf);
        int err = rc < 0 ? errno : 0;
        fast_unpin_fd(p, t, f);
        if (rc < 0) {
            a[0] = (uint64_t)(int64_t)-err;
            return true;
        }
        if (!write_in) {
            memcpy(ptr, buf, n);
            fast_clear_reservation(vm);
        }
        a[0] = 0;
        return true;
    }
    case 208: /* setsockopt (small <= 128B fast path) */
    case 209: /* getsockopt (small <= 128B fast path) */ {
        if (nr == 208 && a[1] == SOL_SOCKET && a[2] == SO_ATTACH_FILTER)
            return false;
        socklen_t len = (socklen_t)a[4];
        void *lptr = nullptr;
        if (nr == 209) {
            lptr = fast_direct_ptr(vm, a[4], sizeof(len), true);
            if (!lptr)
                return false;
            memcpy(&len, lptr, sizeof(len));
        }
        if (len > 128)
            return false;
        void *vptr = len ? fast_direct_ptr(vm, a[3], len, nr == 209) : nullptr;
        if (len && !vptr)
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        alignas(8) uint8_t buf[128];
        if (nr == 208 && len)
            memcpy(buf, vptr, len);
        socklen_t cap = len;
        int64_t rc = nr == 208 ? c64_host_result(setsockopt(host, (int)a[1], (int)a[2], buf, len))
                               : c64_host_result(getsockopt(host, (int)a[1], (int)a[2], buf, &len));
        fast_unpin_fd(p, t, f);
        if (nr == 209 && !rc) {
            size_t copy = len < cap ? len : cap;
            if (copy)
                memcpy(vptr, buf, copy);
            memcpy(lptr, &len, sizeof(len));
            fast_clear_reservation(vm);
        }
        a[0] = (uint64_t)rc;
        return true;
    }
    case 32: /* flock */
    case 82: /* fsync */
    case 83: /* fdatasync */
    case 223: /* fadvise64 */ {
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc;
        if (nr == 32) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
            C64_RETRY_INTR(rc, p, flock(host, (int)a[1]));
            fast_unpin_fd(p, t, f);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
            a[0] = (uint64_t)rc;
            fast_yield_check(p, t, e);
            return true;
        }
        if (nr == 82)
            rc = c64_host_result(fsync(host));
        else if (nr == 83)
            rc = c64_host_result(fdatasync(host));
        else
            rc = -(int64_t)posix_fadvise(host, (off_t)a[1], (off_t)a[2], (int)a[3]);
        fast_unpin_fd(p, t, f);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 120: /* sched_getscheduler */
        a[0] = (uint64_t)c64_host_result(syscall(SYS_sched_getscheduler, (pid_t)a[0]));
        return true;
    case 141: /* getpriority */
        a[0] = (uint64_t)c64_host_result(syscall(SYS_getpriority, a[0], a[1]));
        return true;
    case 160: /* uname */ {
        void *dst = fast_direct_ptr(vm, a[0], sizeof(struct utsname), true);
        if (!dst)
            return false;
        struct utsname uts;
        if (uname(&uts) < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        memset(uts.machine, 0, sizeof(uts.machine));
        memcpy(uts.machine, "aarch64", sizeof("aarch64"));
        memcpy(dst, &uts, sizeof(uts));
        fast_clear_reservation(vm);
        a[0] = 0;
        return true;
    }
    case 166: /* umask */
        a[0] = (uint64_t)umask((mode_t)a[0]);
        return true;
    case 179: /* sysinfo */ {
        void *dst = fast_direct_ptr(vm, a[0], sizeof(struct sysinfo), true);
        if (!dst)
            return false;
        struct sysinfo info = {0};
        if (sysinfo(&info) < 0) {
            a[0] = (uint64_t)(int64_t)-errno;
            return true;
        }
        memcpy(dst, &info, sizeof(info));
        fast_clear_reservation(vm);
        a[0] = 0;
        return true;
    }
    case 449: /* futex_waitv (Linux 5.16+, Steam/Wine/Proton/FEX) */ {
#ifdef SYS_futex_waitv
        typedef struct {
            uint64_t val;
            uint64_t uaddr;
            uint32_t flags;
            uint32_t reserved;
        } fast_futex_waitv;
        static_assert(sizeof(fast_futex_waitv) == 24);
        if (!a[1] || a[1] > 128 || a[2])
            return false;
        size_t cnt = (size_t)a[1];
        void *wptr = fast_direct_ptr(vm, a[0], cnt * sizeof(fast_futex_waitv), false);
        if (!wptr)
            return false;
        fast_futex_waitv wv[128];
        memcpy(wv, wptr, cnt * sizeof(fast_futex_waitv));
        for (size_t i = 0; i < cnt; ++i) {
            if ((wv[i].uaddr & 3u) != 0) {
                a[0] = (uint64_t)(int64_t)-EINVAL;
                return true;
            }
            c64_page *pg = fast_futex_page(t, vm, wv[i].uaddr);
            if (!pg) {
                a[0] = (uint64_t)(int64_t)-EFAULT;
                return true;
            }
            wv[i].uaddr = (uint64_t)(uintptr_t)(c64_page_data(vm, pg) + (wv[i].uaddr & 4095u));
        }
        struct timespec ts;
        if (a[3]) {
            void *tptr = fast_direct_ptr(vm, a[3], sizeof(ts), false);
            if (!tptr)
                return false;
            memcpy(&ts, tptr, sizeof(ts));
        }
        int64_t rc = 0;
        for (;;) {
            bool had_direct = vm->direct.alias != nullptr;
            uintptr_t reg_addr = 0;
            if (had_direct) {
                uintptr_t base = (uintptr_t)vm->direct.alias;
                for (size_t i = 0; i < cnt; ++i) {
                    uintptr_t u = (uintptr_t)wv[i].uaddr;
                    if (u >= base && u < base + C64_APERTURE) {
                        reg_addr = u;
                        break;
                    }
                }
                if (reg_addr)
                    futex_wait_register(p, t, reg_addr);
            }
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
            rc = c64_host_result(
                syscall(SYS_futex_waitv, wv, (unsigned)cnt, (unsigned)a[2], a[3] ? &ts : nullptr,
                        (clockid_t)a[4]));
            if (reg_addr)
                futex_wait_unregister(p, t);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
            if (!(reg_addr && !vm->direct.alias && (rc >= 0 || rc == -EINTR || rc == -EFAULT)))
                break;
            if (c64_interrupt_requested(p)) {
                rc = -EINTR;
                break;
            }
            /* Re-translate all waitv entries after Direct-VA closed. */
            if (!c64_desktop_read(p, a[0], wv, cnt * sizeof(fast_futex_waitv))) {
                rc = -EFAULT;
                break;
            }
            bool ok = true;
            for (size_t i = 0; i < cnt; ++i) {
                c64_page *pg = fast_futex_page(t, vm, wv[i].uaddr);
                if (!pg) {
                    ok = false;
                    break;
                }
                wv[i].uaddr = (uint64_t)(uintptr_t)(c64_page_data(vm, pg) + (wv[i].uaddr & 4095u));
            }
            if (!ok) {
                rc = -EFAULT;
                break;
            }
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
#else
        return false;
#endif
    }
    case 135: /* rt_sigprocmask */ {
        if (a[3] != 8)
            return false;
        void *dptr = a[2] ? fast_direct_ptr(vm, a[2], sizeof(uint64_t), true) : nullptr;
        if (a[2] && !dptr)
            return false;
        uint64_t old = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
        if (a[1]) {
            void *sptr = fast_direct_ptr(vm, a[1], sizeof(uint64_t), false);
            if (!sptr)
                return false;
            uint64_t mask;
            memcpy(&mask, sptr, sizeof(mask));
            uint64_t next = old;
            if (a[0] == SIG_BLOCK)
                next |= mask;
            else if (a[0] == SIG_UNBLOCK)
                next &= ~mask;
            else if (a[0] == SIG_SETMASK)
                next = mask;
            else {
                a[0] = (uint64_t)(int64_t)-EINVAL;
                return true;
            }
            next &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
            uint64_t hmask = next & ~((UINT64_C(1) << (SIGURG - 1)) |
                                      (UINT64_C(1) << (SIGSEGV - 1)) |
                                      (UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
            if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &hmask, nullptr, 8) < 0) {
                a[0] = (uint64_t)(int64_t)-errno;
                return true;
            }
            __atomic_store_n(&t->sigmask, next, __ATOMIC_RELEASE);
        }
        if (dptr) {
            memcpy(dptr, &old, sizeof(old));
            fast_clear_reservation(vm);
        }
        a[0] = 0;
        fast_yield_check(p, t, e);
        return true;
    }
    case 233: /* madvise (stop-the-world-free Direct-VA fast path) */ {
        if ((a[0] % C64_PAGE_SIZE) || a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
            return false;
        bool advisory = a[2] <= 3 || a[2] == 8 || (a[2] >= 10 && a[2] <= 25);
        if (!advisory && a[2] != 4)
            return false;
        uint64_t msize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
        if (c64_vm_madvise_fast(vm, (c64_guest_range){{a[0]}, {msize}}, advisory) != C64_OK)
            return false;
        a[0] = 0;
        return true;
    }
    case 19: /* eventfd2 */ {
        if (a[1] & ~(uint64_t)(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE))
            return false;
        int hfd = eventfd((unsigned)a[0], (int)a[1] | EFD_CLOEXEC);
        a[0] = (uint64_t)(int64_t)c64_desktop_install(p, hfd, (a[1] & EFD_CLOEXEC) != 0, 0);
        return true;
    }
    case 23: /* dup */
    case 24: /* dup3 */ {
        pthread_mutex_lock(&p->fd_lock);
        int64_t rc = nr == 23 ? c64_dup(p, a) : c64_dup3(p, a);
        pthread_mutex_unlock(&p->fd_lock);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 44: /* fstatfs */ {
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc = c64_fd_filesystem(p, host, a[1]);
        fast_unpin_fd(p, t, f);
        if (!rc)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 46: /* ftruncate */
    case 47: /* fallocate */ {
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        bool threaded = f != nullptr;
        if (threaded) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
        }
        int64_t rc;
        if (nr == 46)
            C64_RETRY_INTR(rc, p, ftruncate(host, (off_t)a[1]));
        else
            C64_RETRY_INTR(rc, p, fallocate(host, (int)a[1], (off_t)a[2], (off_t)a[3]));
        if (threaded) {
            fast_unpin_fd(p, t, f);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 61: /* getdents64 (zero-copy direct buffer fast path for non-/proc/self/fd) */ {
        if (!a[2] || a[2] > C64_IO_LIMIT)
            return false;
        void *dst = fast_direct_ptr(vm, a[1], (size_t)a[2], true);
        if (!dst)
            return false;
        c64_file *f = nullptr;
        int host = -1;
        if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
            c64_file *gf = c64_fd_get(p, a[0]);
            if (!gf || gf->host < 0 || gf->proc_fd_dir)
                return false;
            host = gf->host;
        } else {
            pthread_mutex_lock(&p->fd_lock);
            c64_file *gf = c64_fd_get(p, a[0]);
            if (gf && gf->host >= 0 && !gf->proc_fd_dir) {
                host = gf->host;
                __atomic_add_fetch(&gf->refs, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&t->active_fast_file, gf, __ATOMIC_RELEASE);
                f = gf;
            }
            pthread_mutex_unlock(&p->fd_lock);
            if (host < 0)
                return false;
        }
        int64_t rc = c64_host_result(syscall(SYS_getdents64, host, dst, (size_t)a[2]));
        fast_unpin_fd(p, t, f);
        if (rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 69:  /* preadv */
    case 70:  /* pwritev */
    case 286: /* preadv2 */
    case 287: /* pwritev2 */ {
        bool is_write = nr == 70 || nr == 287;
        bool v2 = nr == 286 || nr == 287;
        struct iovec iov[16];
        size_t iovcnt = 0;
        if (!fast_prepare_iov(vm, a[1], a[2], !is_write, iov, &iovcnt))
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        bool threaded = f != nullptr;
        if (threaded) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
        }
        int64_t rc;
        if (v2)
            C64_RETRY_INTR(rc, p,
                           syscall(is_write ? SYS_pwritev2 : SYS_preadv2, host, iov, iovcnt, a[3],
                                   a[4], a[5]));
        else
            C64_RETRY_INTR(rc, p,
                           syscall(is_write ? SYS_pwritev : SYS_preadv, host, iov, iovcnt, a[3],
                                   a[4]));
        if (threaded) {
            fast_unpin_fd(p, t, f);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        }
        if (!is_write && rc > 0)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 71:  /* sendfile */
    case 76:  /* splice */
    case 77:  /* tee */
    case 285: /* copy_file_range */ {
        uint64_t gfd1 = a[0], gfd2 = nr == 71 || nr == 77 ? a[1] : a[2];
        uint64_t ip = nr == 71 ? a[2] : (nr == 77 ? 0 : a[1]);
        uint64_t op = nr == 71 || nr == 77 ? 0 : a[3];
        off_t in_off = 0, out_off = 0;
        void *iptr = ip ? fast_direct_ptr(vm, ip, sizeof(off_t), true) : nullptr;
        void *optr = op ? fast_direct_ptr(vm, op, sizeof(off_t), true) : nullptr;
        if ((ip && !iptr) || (op && !optr))
            return false;
        if (iptr)
            memcpy(&in_off, iptr, sizeof(in_off));
        if (optr)
            memcpy(&out_off, optr, sizeof(out_off));
        c64_file *f1 = nullptr, *f2 = nullptr;
        int h1 = -1, h2 = -1;
        if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
            c64_file *gf1 = c64_fd_get(p, gfd1), *gf2 = c64_fd_get(p, gfd2);
            if (!gf1 || gf1->host < 0 || !gf2 || gf2->host < 0)
                return false;
            h1 = gf1->host;
            h2 = gf2->host;
        } else {
            pthread_mutex_lock(&p->fd_lock);
            c64_file *gf1 = c64_fd_get(p, gfd1), *gf2 = c64_fd_get(p, gfd2);
            if (gf1 && gf1->host >= 0 && gf2 && gf2->host >= 0) {
                h1 = gf1->host;
                h2 = gf2->host;
                __atomic_add_fetch(&gf1->refs, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&gf2->refs, 1, __ATOMIC_RELAXED);
                f1 = gf1;
                f2 = gf2;
            }
            pthread_mutex_unlock(&p->fd_lock);
            if (h1 < 0)
                return false;
        }
        bool threaded = f1 != nullptr;
        if (threaded) {
            __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
            c64_gate_leave_shared(t);
        }
        int64_t rc;
        if (nr == 71)
            C64_RETRY_INTR(rc, p, sendfile(h1, h2, ip ? &in_off : nullptr, (size_t)a[3]));
        else if (nr == 77)
            C64_RETRY_INTR(rc, p, tee(h1, h2, (size_t)a[2], (unsigned)a[3]));
        else
            C64_RETRY_INTR(rc, p,
                           syscall(nr == 76 ? SYS_splice : SYS_copy_file_range, h1,
                                   ip ? &in_off : nullptr, h2, op ? &out_off : nullptr, a[4],
                                   a[5]));
        if (threaded) {
            c64_file_release(p, f1);
            c64_file_release(p, f2);
            c64_gate_enter_shared(p, t);
            __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        }
        if (rc >= 0 && (ip || op)) {
            if (ip) {
                void *wi = fast_direct_ptr(vm, ip, sizeof(off_t), true);
                if (wi)
                    memcpy(wi, &in_off, sizeof(in_off));
                else if (c64_copyout(p, ip, &in_off, sizeof(in_off)))
                    rc = -EFAULT;
            }
            if (rc >= 0 && op) {
                void *wo = fast_direct_ptr(vm, op, sizeof(off_t), true);
                if (wo)
                    memcpy(wo, &out_off, sizeof(out_off));
                else if (c64_copyout(p, op, &out_off, sizeof(out_off)))
                    rc = -EFAULT;
            }
            if (rc >= 0)
                fast_clear_reservation(vm);
        }
        a[0] = (uint64_t)rc;
        fast_yield_check(p, t, e);
        return true;
    }
    case 79:  /* newfstatat (AT_EMPTY_PATH fd-only fast path) */
    case 80:  /* fstat */
    case 291: /* statx (AT_EMPTY_PATH fd-only fast path) */ {
        uint64_t out = nr == 80 ? a[1] : (nr == 79 ? a[2] : a[4]);
        if (nr != 80) {
            uint64_t flags = nr == 79 ? a[3] : a[2];
            if (!(flags & AT_EMPTY_PATH) || !a[1])
                return false;
            if (nr == 291 && (a[3] & ~UINT64_C(0x7ff)))
                return false;
            const char *p0 = fast_direct_ptr(vm, a[1], 1, false);
            if (!p0 || *p0 != '\0')
                return false;
        }
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc = c64_fd_metadata(p, host, false, out, nr == 291);
        fast_unpin_fd(p, t, f);
        if (!rc)
            fast_clear_reservation(vm);
        a[0] = (uint64_t)rc;
        return true;
    }
    case 167: /* prctl (hot lightweight queries/annotations) */ {
        switch (a[0]) {
        case PR_GET_NAME: {
            void *dst = fast_direct_ptr(vm, a[1], 16, true);
            if (!dst)
                return false;
            char name[16] = {0};
            if (prctl(PR_GET_NAME, name, 0, 0, 0) < 0) {
                a[0] = (uint64_t)(int64_t)-errno;
                return true;
            }
            memcpy(dst, name, sizeof(name));
            fast_clear_reservation(vm);
            a[0] = 0;
            return true;
        }
        case PR_GET_DUMPABLE:
        case PR_GET_NO_NEW_PRIVS:
        case PR_GET_TIMERSLACK:
        case PR_SET_TIMERSLACK:
            a[0] = (uint64_t)c64_host_result(prctl((int)a[0], a[1], a[2], a[3], a[4]));
            return true;
        case PR_GET_SECCOMP:
        case 0x53564d41: /* PR_SET_VMA */
            a[0] = 0;
            return true;
        case 51: /* PR_SVE_GET_VL */
            a[0] = 16;
            return true;
        default:
            return false;
        }
    }
    case 204: /* getsockname */
    case 205: /* getpeername */ {
        void *lptr = fast_direct_ptr(vm, a[2], sizeof(socklen_t), true);
        if (!lptr)
            return false;
        socklen_t len = 0;
        memcpy(&len, lptr, sizeof(len));
        struct sockaddr_storage sa = {0};
        socklen_t cap = len > sizeof(sa) ? (socklen_t)sizeof(sa) : len;
        void *aptr = cap ? fast_direct_ptr(vm, a[1], cap, true) : nullptr;
        if (cap && !aptr)
            return false;
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        socklen_t out_len = cap;
        int64_t rc = nr == 204
                         ? c64_host_result(getsockname(host, (struct sockaddr *)&sa, &out_len))
                         : c64_host_result(getpeername(host, (struct sockaddr *)&sa, &out_len));
        fast_unpin_fd(p, t, f);
        if (!rc) {
            socklen_t copy = out_len < cap ? out_len : cap;
            if (copy)
                memcpy(aptr, &sa, copy);
            memcpy(lptr, &out_len, sizeof(out_len));
            fast_clear_reservation(vm);
        }
        a[0] = (uint64_t)rc;
        return true;
    }
    case 210: /* shutdown */ {
        c64_file *f = nullptr;
        int host = fast_pin_fd(p, t, a[0], &f);
        if (host < 0)
            return false;
        int64_t rc = c64_host_result(shutdown(host, (int)a[1]));
        fast_unpin_fd(p, t, f);
        a[0] = (uint64_t)rc;
        return true;
    }
    default:
        return false;
    }
}

static c64_report_view run_thread(c64_thread *t, c64_budget budget) {
    c64_process *p = t->process;
    uint64_t total = 0;
    c64_report_view v = {.kind = C64_EXIT_PROCESS};
    bool allow_fast = !p->vm->remote && !p->trace && !p->services.clock;
    if (allow_fast) {
        t->engine->fast_syscall = desktop_fast_syscall;
        t->engine->fast_syscall_opaque = t;
    }
    while (!t->exited && !__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE)) {
            c64_desktop_deliver(t);
            if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
                break;
        }
        c64_budget slice = budget;
        bool shared = __atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE);
        bool multi_live = __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1;
        bool async_slice = shared && multi_live && !budget.present && !p->vm->remote &&
                           t->engine->jit && !t->engine->jit->exact;
        if (((shared && !async_slice) || p->fork_keep_slice) &&
            (!slice.present || slice.instructions > SLICE))
            slice = (c64_budget){true, SLICE};
        /* Guest threads run concurrently, each holding the gate shared. The
           address space cannot change while any of them executes. */
        c64_interrupt_clear();
        c64_gate_enter_shared(p, t);
        __atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
        bool valid = c64_rseq_resume(t);
        if (valid) {
            v = p->vm->remote ? c64_remote_run(p->vm->remote, t->engine, slice)
                              : c64_engine_run(t->engine, slice);
            valid = c64_rseq_interrupt(t);
        }
        __atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
        c64_gate_leave_shared(t);
        if (!valid) {
            if (trace_crash())
                c64_crash_log("craft64-crash: pid=%d tid=%d rseq_invalid pc=0x%" PRIx64 "\n",
                              (int)getpid(), t->tid, t->engine->context.pc.value);
            c64_desktop_exit_group(p, 139);
            v.kind = C64_EXIT_PROCESS;
            break;
        }
        total += v.instructions;
        if (budget.present)
            budget.instructions -= v.instructions;
        if (v.kind == C64_EXIT_LIMIT && (!budget.present || budget.instructions)) {
            v.kind = C64_EXIT_PROCESS;
            continue;
        }
        if (v.kind == C64_EXIT_BREAKPOINT) {
            if (trace_crash())
                c64_crash_log(
                    "craft64-crash: pid=%d tid=%d breakpoint pc=0x%" PRIx64 " lr=0x%" PRIx64
                    " enc=0x%08" PRIx32 " x0=0x%" PRIx64 " x1=0x%" PRIx64 "\n",
                    (int)getpid(), t->tid, t->engine->context.pc.value,
                    t->engine->context.x[30], v.encoding, t->engine->context.x[0],
                    t->engine->context.x[1]);
            c64_desktop_breakpoint(t);
            v.kind = C64_EXIT_PROCESS;
            continue;
        }
        if (v.kind == C64_EXIT_UNSUPPORTED || v.kind == C64_EXIT_EXCEPTION) {
            if (trace_crash())
                c64_crash_log(
                    "craft64-crash: pid=%d tid=%d sigill kind=%d pc=0x%" PRIx64
                    " enc=0x%08" PRIx32 " lr=0x%" PRIx64 "\n",
                    (int)getpid(), t->tid, (int)v.kind, t->engine->context.pc.value,
                    v.encoding, t->engine->context.x[30]);
            if (c64_desktop_fault_signal(t, SIGILL, ILL_ILLOPC, t->engine->context.pc.value)) {
                v.kind = C64_EXIT_PROCESS;
                continue;
            }
        }
        if (v.kind == C64_EXIT_FAULT) {
            if (v.fault.kind == C64_FAULT_UNMAPPED || v.fault.kind == C64_FAULT_PROTECTION) {
                bool prot_fault = false;
                if (c64_sparse_demand_fault(p, v.fault.address.value, v.fault.access,
                                            &prot_fault)) {
                    v.kind = C64_EXIT_PROCESS;
                    continue;
                }
                if (prot_fault)
                    v.fault.kind = C64_FAULT_PROTECTION;
            }
            unsigned sig = v.fault.kind == C64_FAULT_ALIGNMENT ? SIGBUS : SIGSEGV;
            int code = v.fault.kind == C64_FAULT_ALIGNMENT    ? BUS_ADRALN
                       : v.fault.kind == C64_FAULT_PROTECTION ? SEGV_ACCERR
                                                              : SEGV_MAPERR;
            if (c64_desktop_fault_signal(t, sig, code, v.fault.address.value)) {
                v.kind = C64_EXIT_PROCESS;
                continue;
            }
        }
        if (v.kind != C64_EXIT_SYSCALL) {
            if (trace_crash())
                c64_crash_log(
                    "craft64-crash: pid=%d tid=%d unhandled_exit kind=%d pc=0x%" PRIx64
                    " enc=0x%08" PRIx32 " fault_kind=%d addr=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
                    (int)getpid(), t->tid, (int)v.kind, t->engine->context.pc.value,
                    v.encoding, (int)v.fault.kind, v.fault.address.value,
                    t->engine->context.x[30]);
            break;
        }
        uint64_t *regs = t->engine->context.x;
        regs[0] = (uint64_t)c64_syscall(p, v.svc_immediate, regs[8], regs);
        v.kind = C64_EXIT_PROCESS;
    }
    t->engine->fast_syscall = nullptr;
    t->engine->fast_syscall_opaque = nullptr;
    pthread_mutex_lock(&p->thread_lock);
    t->finished = true;
    pthread_cond_broadcast(&p->thread_cond);
    pthread_mutex_unlock(&p->thread_lock);
    v.instructions = total;
    return v;
}

static int store_tid(c64_process *p, uint64_t address, int tid, bool wake) {
    if (address % 4)
        return -EINVAL;
    c64_vm_rdlock(p->vm);
    void *ptr = c64_vm_host_ptr_locked(p->vm, address, 4, C64_ACCESS_WRITE);
    if (ptr) {
        __atomic_store_n((int *)ptr, tid, __ATOMIC_RELEASE);
        if (wake)
            (void)syscall(SYS_futex, ptr, FUTEX_WAKE, 1, nullptr, nullptr, 0);
    }
    c64_vm_rdunlock(p->vm);
    return ptr ? 0 : -EFAULT;
}

static void clear_tid(c64_thread *t) {
    if (t->clear_child_tid)
        (void)store_tid(t->process, t->clear_child_tid, 0, true);
}

typedef struct {
    c64_thread *thread;
    uint64_t parent_tid, child_tid;
    int tid;
} startup;

static void *worker(void *opaque) {
    startup *start = opaque;
    c64_thread *t = start->thread;
    c64_process *p = t->process;
    c64_current_thread = t;
    t->tid = (int)syscall(SYS_gettid);
    t->host = pthread_self();
    futex_thread_attach(p, t);
    if (start->parent_tid)
        (void)store_tid(p, start->parent_tid, t->tid, false);
    if (start->child_tid)
        (void)store_tid(p, start->child_tid, t->tid, false);
    pthread_mutex_lock(&p->thread_lock);
    t->next = p->threads;
    p->threads = t;
    start->tid = t->tid;
    pthread_cond_broadcast(&p->thread_cond);
    pthread_mutex_unlock(&p->thread_lock);
    c64_report_view v = run_thread(t, (c64_budget){0});
    if (v.kind != C64_EXIT_PROCESS) {
        pthread_mutex_lock(&p->thread_lock);
        if (!p->thread_failure.has_instruction && p->thread_failure.kind == C64_EXIT_BLOCK)
            p->thread_failure = v;
        pthread_mutex_unlock(&p->thread_lock);
        c64_desktop_exit_group(p, v.kind == C64_EXIT_FAULT ? 139 : 132);
    }
    clear_tid(t);
    pthread_mutex_lock(&p->thread_lock);
    if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
        bool running;
        do {
            running = false;
            for (c64_thread *other = p->threads; other; other = other->next)
                running |= !other->finished;
            if (running)
                wake_and_wait(p);
        } while (running);
    }
    pthread_mutex_unlock(&p->thread_lock);
    futex_thread_detach(p, t);
    pthread_mutex_lock(&p->fd_lock);
    pthread_mutex_lock(&p->thread_lock);
    c64_thread **link = &p->threads;
    while (*link != t)
        link = &(*link)->next;
    *link = t->next;
    c64_fd_table_release(p, t->files);
    pthread_mutex_unlock(&p->fd_lock);
    if (t->engine && t->engine->jit && !__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) &&
        !t->engine->jit->perf_map && !t->engine->jit->exact &&
        p->jit_pool_count < sizeof(p->jit_pool) / sizeof(p->jit_pool[0])) {
        t->engine->jit->engine = nullptr;
        p->jit_pool[p->jit_pool_count++] = t->engine->jit;
        t->engine->jit = nullptr;
    }
    c64_engine_destroy(t->engine);
    c64_desktop_clear_pending(t);
    free(t);
    c64_current_thread = nullptr;
    unsigned rem = __atomic_sub_fetch(&p->live_threads, 1, __ATOMIC_RELEASE);
    if (p->fork_child && !rem)
        _exit(p->exit_status);
    pthread_cond_broadcast(&p->thread_cond);
    pthread_mutex_unlock(&p->thread_lock);
    return nullptr;
}

c64_report_view c64_desktop_run(c64_process *p, c64_budget budget) {
    c64_thread main = {.process = p,
                       .engine = p->engine,
                       .tid = (int)syscall(SYS_gettid),
                       .host = pthread_self(),
                       .altstack = {[8] = 2}};
    bool previous_counter = p->engine->wall_clock_counter;
    p->engine->wall_clock_counter = true;
    p->vm->wall_clock = !p->services.clock;
    p->vm->before_direct_unmap = desktop_before_direct_unmap;
    p->vm->before_direct_unmap_ctx = p;
    c64_thread *previous = c64_current_thread;
    c64_current_thread = &main;
    p->fd_table.users = 1;
    main.files = &p->fd_table;
    p->threads = &main;
    __atomic_store_n(&p->live_threads, 1, __ATOMIC_RELEASE);
    futex_thread_attach(p, &main);
    char saved_name[16] = {0};
    bool restore_name = false;
    if (p->exe_path && *p->exe_path) {
        restore_name = prctl(PR_GET_NAME, saved_name, 0, 0, 0) == 0;
        const char *slash = strrchr(p->exe_path, '/');
        const char *base = slash && slash[1] ? slash + 1 : p->exe_path;
        size_t n = strnlen(base, sizeof(p->name) - 1);
        memset(p->name, 0, sizeof(p->name));
        memcpy(p->name, base, n);
        (void)prctl(PR_SET_NAME, p->name, 0, 0, 0);
    }
    pthread_mutex_lock(&signal_lock);
    if (!users++) {
        struct sigaction action = {.sa_sigaction = interrupt_wait, .sa_flags = SA_SIGINFO};
        sigemptyset(&action.sa_mask);
        sigaction(SIGURG, &action, &old_urgent);
    }
    pthread_mutex_unlock(&signal_lock);
    sigset_t saved;
    pthread_sigmask(SIG_SETMASK, nullptr, &saved);
    memcpy(&main.sigmask, &saved, sizeof(main.sigmask));
    sigset_t interrupt;
    sigemptyset(&interrupt);
    sigaddset(&interrupt, SIGURG);
    sigaddset(&interrupt, SIGSEGV);
    sigaddset(&interrupt, SIGBUS);
    pthread_sigmask(SIG_UNBLOCK, &interrupt, nullptr);
    c64_report_view v = run_thread(&main, budget);
    if (v.kind != C64_EXIT_PROCESS)
        c64_desktop_exit_group(p, 125);
    clear_tid(&main);
    pthread_mutex_lock(&p->fd_lock);
    if (__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) <= 1)
        p->destroying_fds = true;
    c64_fd_table_release(p, main.files);
    main.files = nullptr;
    pthread_mutex_unlock(&p->fd_lock);
    pthread_mutex_lock(&p->thread_lock);
    while (__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1) {
        if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&p->thread_cond, &p->thread_lock);
        } else {
            wake_and_wait(p);
        }
    }
    if (p->thread_failure.kind != C64_EXIT_BLOCK)
        v = p->thread_failure;
    v.process_status = p->exit_status;
    if (p->fork_child) {
        pthread_mutex_unlock(&p->thread_lock);
        _exit(v.process_status);
    }
    c64_desktop_clear_pending(&main);
    p->threads = nullptr;
    __atomic_store_n(&p->live_threads, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->thread_lock);
    futex_thread_detach(p, &main);
    pthread_sigmask(SIG_SETMASK, &saved, nullptr);
    pthread_mutex_lock(&signal_lock);
    if (!--users)
        sigaction(SIGURG, &old_urgent, nullptr);
    pthread_mutex_unlock(&signal_lock);
    c64_current_thread = previous;
    p->vm->before_direct_unmap = nullptr;
    p->vm->before_direct_unmap_ctx = nullptr;
    p->engine->wall_clock_counter = previous_counter;
    if (restore_name && !p->fork_child)
        (void)prctl(PR_SET_NAME, saved_name, 0, 0, 0);
    return v;
}

static int64_t clone_task(c64_process *p, const struct clone_args *cl) {
    c64_thread *cur = c64_current_thread;
    uint64_t flags = cl->flags;
    const uint64_t ns_mask = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET |
                             CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWCGROUP;
    uint64_t ns_flags = flags & ns_mask;
    if (flags & (CLONE_PARENT | CLONE_PTRACE))
        return -EINVAL;
    if (ns_flags && (flags & (CLONE_THREAD | CLONE_VM)))
        return -EINVAL;
    if (!(flags & CLONE_THREAD) && (flags & CLONE_FILES))
        return -EINVAL;
    if (!cur || p->vm->remote)
        return -ENOSYS;
    if ((flags & CLONE_CHILD_SETTID) &&
        c64_vm_probe(p->vm, cl->child_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
        (!c64_sparse_materialize_range(p, cl->child_tid, 4, C64_ACCESS_WRITE) ||
         c64_vm_probe(p->vm, cl->child_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
        return -EFAULT;
    if ((flags & CLONE_PARENT_SETTID) &&
        c64_vm_probe(p->vm, cl->parent_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
        (!c64_sparse_materialize_range(p, cl->parent_tid, 4, C64_ACCESS_WRITE) ||
         c64_vm_probe(p->vm, cl->parent_tid, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
        return -EFAULT;
#ifdef CLONE_PIDFD
    if ((flags & CLONE_PIDFD) &&
        c64_vm_probe(p->vm, cl->pidfd, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK &&
        (!c64_sparse_materialize_range(p, cl->pidfd, 4, C64_ACCESS_WRITE) ||
         c64_vm_probe(p->vm, cl->pidfd, 4, C64_ACCESS_WRITE, 4, nullptr) != C64_OK))
        return -EFAULT;
#endif
    if (!(flags & CLONE_THREAD) && (!(flags & CLONE_VM) || (flags & CLONE_VFORK))) {
        c64_gate_exclusive(p);
        pthread_mutex_lock(&p->fd_lock);
        pthread_mutex_lock(&p->thread_lock);
        c64_backend *backend = cur->engine->jit ? cur->engine->jit->backend : nullptr;
        bool restart_pool = backend && backend->pool;
        if (restart_pool) {
            c64_pool_close(backend->pool);
            backend->pool = nullptr;
        }
        c64_vm_wrlock(p->vm);
        /* Keep the parent's direct aperture memfd open across fork() so parent
           threads blocked in SYS_futex on private pages never lose their futex
           key. Snapshot and detach the shared memfd in the child before
           unblocking the parent via a close-on-exec sync pipe. */
        bool direct = p->vm->direct.mapping != nullptr;
        c64_va_mode va_mode = cur->engine->jit ? cur->engine->jit->va_mode : C64_VA_PORTABLE;
        int sync_fd[2] = {-1, -1};
        bool keep_parent_direct = direct && pipe2(sync_fd, O_CLOEXEC) == 0;
        if (direct && !keep_parent_direct)
            c64_direct_close(p->vm, true);
        if (keep_parent_direct && cur->engine && cur->engine->jit)
            c64_jit_prefork(cur->engine->jit);
        c64_memo_prefork();
        pid_t pid = ns_flags ? (pid_t)syscall(SYS_clone, ns_flags | (cl->exit_signal & 0xffu), 0,
                                              nullptr, nullptr, 0)
                             : fork();
        int fork_error = errno;
        if (pid != 0)
            c64_memo_postfork_parent();
        if (pid == 0) {
            bool direct_kept = false;
            if (keep_parent_direct) {
                close(sync_fd[0]);
                direct_kept = c64_direct_fork_child(p->vm);
                if (!direct_kept)
                    c64_direct_close(p->vm, true);
                close(sync_fd[1]);
                ++p->vm->mapping_epoch;
            }
            /* The fork child can translate its path to exec synchronously. */
            if (restart_pool)
                backend->inline_demand = true;
            c64_memo_fork_child();
            c64_vm_unlock(p->vm);
            pthread_mutex_unlock(&p->thread_lock);
            pthread_mutex_unlock(&p->fd_lock);
            c64_gate_release(p);
            /* The child has one thread. Its VM returns to single-thread mode,
               which also lets its JIT reopen the aperture. */
            __atomic_store_n(&p->vm->threaded, false, __ATOMIC_RELEASE);
            c64_gate_init(p);
            cur->in_gate = 0;
            cur->executing = false;
            p->fd_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
            p->thread_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
            p->futex_wait_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
            cur->futex_host_addr = 0;
            cur->futex_prev = nullptr;
            cur->futex_next = nullptr;
            p->futex_waiters = cur;
            p->thread_cond = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
            p->vm->lock = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
            signal_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
            users = 1;
            p->fork_child = true;
            p->fork_keep_slice = false;
            __atomic_store_n(&p->live_threads, 1, __ATOMIC_RELEASE);
            if (cur->engine && cur->engine->jit) {
                if (!direct_kept || !c64_jit_fork_child_keep(cur->engine->jit, p->vm))
                    c64_jit_fork_child(cur->engine->jit);
                else if (!(cur->engine->jit->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)))
                    p->fork_keep_slice = true;
            }
            bool had_others = false;
            for (c64_thread *other = p->threads; other; other = other->next) {
                if (other == cur)
                    continue;
                had_others = true;
                if (other->active_call) {
                    c64_desktop_call *call = other->active_call;
                    for (size_t i = 0; i < call->count; ++i)
                        c64_file_release(p, call->files[i]);
                }
                if (other->active_fast_file)
                    c64_file_release(p, other->active_fast_file);
                if (other->files)
                    c64_fd_table_release(p, other->files);
                if (other->engine && other->engine->jit) {
                    if (other->engine->jit->backend)
                        other->engine->jit->backend->pool = nullptr;
                    c64_jit_destroy(other->engine->jit);
                    other->engine->jit = nullptr;
                }
            }
            if (p->jit_pool_count)
                p->fork_pool_stale = true;
#ifdef __GLIBC__
            if (had_others)
                (void)malloc_trim(0);
#else
            (void)had_others;
#endif
            c64_desktop_clear_pending(cur);
            p->threads = cur;
            cur->next = nullptr;
            cur->host = pthread_self();
            cur->tid = (int)syscall(SYS_gettid);
            cur->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? cl->child_tid : 0;
            if (flags & CLONE_CHILD_SETTID)
                (void)store_tid(p, cl->child_tid, cur->tid, false);
            if (cl->stack)
                cur->engine->context.sp = cl->stack + cl->stack_size;
            if (flags & CLONE_SETTLS)
                cur->engine->context.tpidr_el0 = cl->tls;
        } else {
            if (keep_parent_direct) {
                close(sync_fd[1]);
                if (pid > 0) {
                    char done;
                    while (read(sync_fd[0], &done, 1) < 0 && errno == EINTR) {
                    }
                }
                close(sync_fd[0]);
            } else if (direct && __atomic_load_n(&p->vm->threaded, __ATOMIC_ACQUIRE)) {
                /* Fallback when pipe2 failed: reopen the aperture while other
                   threads are stopped and make every JIT resynchronize. */
                c64_direct_open(p->vm, va_mode);
                ++p->vm->mapping_epoch;
            }
            if (restart_pool && c64_pool_open(&p->run, &backend->pool) != C64_OK)
                backend->inline_demand = true;
            c64_vm_unlock(p->vm);
            pthread_mutex_unlock(&p->thread_lock);
            pthread_mutex_unlock(&p->fd_lock);
            c64_gate_release(p);
            if (pid < 0)
                return -fork_error;
            if (flags & CLONE_PARENT_SETTID)
                (void)store_tid(p, cl->parent_tid, pid, false);
#if defined(CLONE_PIDFD) && defined(SYS_pidfd_open)
            if (flags & CLONE_PIDFD) {
                int pfd = (int)syscall(SYS_pidfd_open, pid, 0u);
                if (pfd >= 0) {
                    int gpfd = c64_desktop_install(p, pfd, true, 0);
                    if (gpfd >= 0)
                        (void)store_tid(p, cl->pidfd, gpfd, false);
                    else
                        close(pfd);
                }
            }
#endif
        }
        return pid;
    }
    if (!(flags & CLONE_THREAD) || !(flags & CLONE_VM))
        return -EINVAL;
    c64_thread *t = calloc(1, sizeof(*t));
    if (!t)
        return -ENOMEM;
    /* From now on the VM is shared by parallel guest threads. Each thread
       keeps the Direct-VA aperture and gets its own JIT. */
    __atomic_store_n(&p->vm->threaded, true, __ATOMIC_RELEASE);
    struct c64_jit *pooled = nullptr;
    pthread_mutex_lock(&p->thread_lock);
    if (p->fork_pool_stale) {
        for (unsigned pi = 0; pi < p->jit_pool_count; ++pi) {
            if (p->jit_pool[pi]->backend)
                p->jit_pool[pi]->backend->pool = nullptr;
            c64_jit_destroy(p->jit_pool[pi]);
            p->jit_pool[pi] = nullptr;
        }
        p->jit_pool_count = 0;
        p->fork_pool_stale = false;
    }
    if (p->jit_pool_count)
        pooled = p->jit_pool[--p->jit_pool_count];
    pthread_mutex_unlock(&p->thread_lock);
    if (c64_engine_create_thread_with_jit(cur->engine, pooled, &t->engine) != C64_OK) {
        if (pooled) {
            pthread_mutex_lock(&p->thread_lock);
            if (p->jit_pool_count < sizeof(p->jit_pool) / sizeof(p->jit_pool[0]))
                p->jit_pool[p->jit_pool_count++] = pooled;
            else
                c64_jit_destroy(pooled);
            pthread_mutex_unlock(&p->thread_lock);
        }
        free(t);
        return -ENOMEM;
    }
    t->process = p;
    t->sigmask = __atomic_load_n(&cur->sigmask, __ATOMIC_ACQUIRE);
    t->altstack[8] = 2;
    if (cl->stack)
        t->engine->context.sp = cl->stack + cl->stack_size;
    t->engine->context.x[0] = 0;
    if (flags & CLONE_SETTLS)
        t->engine->context.tpidr_el0 = cl->tls;
    if (flags & CLONE_CHILD_CLEARTID)
        t->clear_child_tid = cl->child_tid;
    startup start = {.thread = t,
                     .parent_tid = flags & CLONE_PARENT_SETTID ? cl->parent_tid : 0,
                     .child_tid = flags & CLONE_CHILD_SETTID ? cl->child_tid : 0};
    pthread_mutex_lock(&p->fd_lock);
    if (flags & CLONE_FILES) {
        t->files = cur->files;
        ++t->files->users;
    } else
        t->files = c64_fd_table_copy(cur->files);
    pthread_mutex_unlock(&p->fd_lock);
    if (!t->files) {
        c64_engine_destroy(t->engine);
        free(t);
        return -ENOMEM;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_mutex_lock(&p->thread_lock);
    pthread_t host;
    int err = pthread_create(&host, &attr, worker, &start);
    pthread_attr_destroy(&attr);
    if (!err) {
        __atomic_add_fetch(&p->live_threads, 1, __ATOMIC_RELEASE);
        while (!start.tid)
            pthread_cond_wait(&p->thread_cond, &p->thread_lock);
    }
    pthread_mutex_unlock(&p->thread_lock);
    if (err) {
        pthread_mutex_lock(&p->fd_lock);
        c64_fd_table_release(p, t->files);
        pthread_mutex_unlock(&p->fd_lock);
        c64_engine_destroy(t->engine);
        free(t);
    }
    return err ? -err : start.tid;
}

static int64_t futex_call(c64_process *p, const uint64_t a[6]) {
    int cmd = (int)a[1] & FUTEX_CMD_MASK;
    if (a[0] % 4)
        return -EINVAL;
    bool second = cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE || cmd == FUTEX_WAKE_OP ||
                  cmd == FUTEX_WAIT_REQUEUE_PI || cmd == FUTEX_CMP_REQUEUE_PI;
    if (second && a[4] % 4)
        return -EINVAL;
    uintptr_t fourth = a[3];
    struct timespec timeout;
    c64_thread *t = c64_current_thread;
    bool gated = t && !c64_vm_gate_held;
    if (gated)
        c64_gate_enter_shared(p, t);
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI || cmd == FUTEX_LOCK_PI2 ||
        cmd == FUTEX_WAIT_REQUEUE_PI) {
        if (a[3] && !c64_desktop_read(p, a[3], &timeout, sizeof(timeout))) {
            if (gated)
                c64_gate_leave_shared(t);
            return -EFAULT;
        }
        fourth = (uintptr_t)(a[3] ? &timeout : nullptr);
    }
    bool blocking = cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_LOCK_PI ||
                    cmd == FUTEX_LOCK_PI2 || cmd == FUTEX_WAIT_REQUEUE_PI;
    struct timespec deadline = {0};
    bool has_rel_timeout = false;
    if (blocking && a[3] && cmd == FUTEX_WAIT) {
        struct timespec now;
        if (timeout.tv_sec >= 0 && timeout.tv_nsec >= 0 && timeout.tv_nsec < 1000000000L &&
            clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            deadline.tv_sec =
                now.tv_sec + timeout.tv_sec + (now.tv_nsec + timeout.tv_nsec) / 1000000000L;
            deadline.tv_nsec = (now.tv_nsec + timeout.tv_nsec) % 1000000000L;
            has_rel_timeout = true;
        }
    }
    int64_t result = 0;
    for (;;) {
        if (!gated)
            c64_vm_rdlock(p->vm);
        bool had_direct = p->vm->direct.alias != nullptr;
        c64_page *first_page = c64_translate_page(p->vm, a[0] / C64_PAGE_SIZE);
        c64_page *second_page = nullptr;
        void *u = nullptr, *v = nullptr;
        if (first_page && (first_page->permissions & C64_PERM_READ)) {
            u = c64_page_data(p->vm, first_page) + (a[0] % C64_PAGE_SIZE);
            if (second) {
                unsigned vperm = cmd == FUTEX_WAKE_OP ? C64_PERM_WRITE : C64_PERM_READ;
                second_page = c64_translate_page(p->vm, a[4] / C64_PAGE_SIZE);
                if (second_page && (second_page->permissions & vperm))
                    v = c64_page_data(p->vm, second_page) + (a[4] % C64_PAGE_SIZE);
                else
                    first_page = nullptr;
            }
            if (first_page) {
                __atomic_add_fetch(&first_page->refs, 1, __ATOMIC_RELAXED);
                if (second_page)
                    __atomic_add_fetch(&second_page->refs, 1, __ATOMIC_RELAXED);
                if (blocking && had_direct)
                    futex_wait_register(p, t, (uintptr_t)u);
            }
        } else {
            first_page = nullptr;
        }
        if (gated && t)
            c64_gate_leave_shared(t);
        else
            c64_vm_rdunlock(p->vm);
        if (!first_page)
            return -EFAULT;
        result = c64_host_result(syscall(SYS_futex, u, a[1], a[2], fourth, v, a[5]));
        if (blocking && had_direct)
            futex_wait_unregister(p, t);
        c64_page_free(first_page);
        c64_page_free(second_page);
        if (!(blocking && had_direct && (result == 0 || result == -EINTR || result == -EFAULT)))
            return result;
        if (gated && t)
            c64_gate_enter_shared(p, t);
        else
            c64_vm_rdlock(p->vm);
        bool direct_closed = p->vm->direct.alias == nullptr;
        if (!direct_closed) {
            if (gated && t)
                c64_gate_leave_shared(t);
            else
                c64_vm_rdunlock(p->vm);
            return result;
        }
        if (c64_interrupt_requested(p)) {
            if (gated && t)
                c64_gate_leave_shared(t);
            else
                c64_vm_rdunlock(p->vm);
            return -EINTR;
        }
        if (has_rel_timeout) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
                int64_t ds = (int64_t)deadline.tv_sec - (int64_t)now.tv_sec;
                int64_t dn = (int64_t)deadline.tv_nsec - (int64_t)now.tv_nsec;
                if (dn < 0) {
                    --ds;
                    dn += 1000000000L;
                }
                if (ds < 0 || (ds == 0 && dn == 0)) {
                    if (gated && t)
                        c64_gate_leave_shared(t);
                    else
                        c64_vm_rdunlock(p->vm);
                    return -ETIMEDOUT;
                }
                timeout.tv_sec = (time_t)ds;
                timeout.tv_nsec = (long)dn;
            }
        }
        if (!(gated && t))
            c64_vm_rdunlock(p->vm);
    }
}

int64_t c64_desktop_task(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
    c64_process *p = c->p;
    c64_thread *t = c64_current_thread;
    switch (nr) {
    case 92: {
        uint32_t old = p->personality;
        if ((uint32_t)a[0] != UINT32_MAX)
            p->personality = (uint32_t)a[0];
        return (int64_t)old;
    }
    case 93:
    case 94:
        if (!t)
            return -ESRCH;
        if (nr == 94) {
            if ((uint8_t)a[0] && trace_crash())
                c64_crash_log(
                    "craft64-crash: pid=%d tid=%d exit_group=%u pc=0x%" PRIx64
                    " lr=0x%" PRIx64 " x19=0x%" PRIx64 " exe=%s\n",
                    (int)getpid(), t->tid, (unsigned)(uint8_t)a[0],
                    t->engine->context.pc.value, t->engine->context.x[30],
                    t->engine->context.x[19], p->exe_path ? p->exe_path : "?");
            c64_desktop_exit_group(p, (uint8_t)a[0]);
        } else {
            pthread_mutex_lock(&p->thread_lock);
            if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE))
                p->exit_status = (uint8_t)a[0];
            pthread_mutex_unlock(&p->thread_lock);
        }
        t->exited = true;
        c64_engine_process_exit(t->engine, (uint8_t)a[0]);
        return 0;
    case 293:
        return c64_rseq_register(t, a);
    case 96:
        if (!t)
            return -ESRCH;
        t->clear_child_tid = a[0];
        return t->tid;
    case 98:
        return futex_call(p, a);
    case 99:
        if (!t || a[1] != 24)
            return -EINVAL;
        t->robust_head = a[0];
        return 0;
    case 100: {
        int pid = (int)a[0];
        uint64_t head = 0;
        bool found = false;
        if (!pid) {
            if (!t)
                return -ESRCH;
            head = t->robust_head;
            found = true;
        } else {
            pthread_mutex_lock(&p->thread_lock);
            for (c64_thread *cur = p->threads; cur; cur = cur->next)
                if (cur->tid == pid) {
                    head = cur->robust_head;
                    found = true;
                    break;
                }
            pthread_mutex_unlock(&p->thread_lock);
        }
        if (!found)
            return -ESRCH;
        if (!a[1] || !a[2])
            return -EFAULT;
        uint64_t len = 24;
        if (c64_copyout(p, a[1], &head, sizeof(head)) || c64_copyout(p, a[2], &len, sizeof(len)))
            return -EFAULT;
        return 0;
    }
    case 132:
        if (!t)
            return -ESRCH;
        pthread_mutex_lock(&p->thread_lock);
        memcpy(p->altstack, t->altstack, sizeof(t->altstack));
        {
            int64_t ret = c64_altstack(p, a);
            memcpy(t->altstack, p->altstack, sizeof(t->altstack));
            pthread_mutex_unlock(&p->thread_lock);
            return ret;
        }
    case 135: {
        uint64_t mask = 0, old = 0;
        if (a[3] != 8)
            return -EINVAL;
        if (t)
            old = __atomic_load_n(&t->sigmask, __ATOMIC_ACQUIRE);
        else if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, nullptr, &old, 8) < 0)
            return -errno;
        if (a[1]) {
            if (!c64_desktop_read(p, a[1], &mask, sizeof(mask)))
                return -EFAULT;
            uint64_t next = old;
            if (a[0] == SIG_BLOCK)
                next |= mask;
            else if (a[0] == SIG_UNBLOCK)
                next &= ~mask;
            else if (a[0] == SIG_SETMASK)
                next = mask;
            else
                return -EINVAL;
            next &= ~((UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1)));
            uint64_t hmask = next & ~((UINT64_C(1) << (SIGURG - 1)) |
                                      (UINT64_C(1) << (SIGSEGV - 1)) |
                                      (UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
            if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &hmask, nullptr, 8) < 0)
                return -errno;
            if (t)
                __atomic_store_n(&t->sigmask, next, __ATOMIC_RELEASE);
        }
        return a[2] ? c64_copyout(p, a[2], &old, sizeof(old)) : 0;
    }
    case 220:
    case 435: {
        struct clone_args cl = {0};
        if (nr == 220) {
            cl.flags = a[0] & ~UINT64_C(0xff);
            cl.exit_signal = a[0] & 0xffu;
            cl.stack = a[1];
            cl.parent_tid = a[2];
            cl.tls = a[3];
            cl.child_tid = a[4];
        } else {
            if (a[1] < CLONE_ARGS_SIZE_VER0 || a[1] > sizeof(cl))
                return -EINVAL;
            if (!c64_desktop_read(p, a[0], &cl, a[1]))
                return -EFAULT;
            if (cl.stack > UINT64_MAX - cl.stack_size)
                return -EINVAL;
        }
        return clone_task(p, &cl);
    }
    case 449: { /* futex_waitv slow-path fallback (non-Direct-VA / sparse pages) */
#ifdef SYS_futex_waitv
        typedef struct {
            uint64_t val;
            uint64_t uaddr;
            uint32_t flags;
            uint32_t reserved;
        } slow_futex_waitv;
        static_assert(sizeof(slow_futex_waitv) == 24);
        if (!a[1] || a[1] > 128 || a[2])
            return -EINVAL;
        size_t cnt = (size_t)a[1];
        slow_futex_waitv wv[128];
        if (!c64_desktop_read(p, a[0], wv, cnt * sizeof(slow_futex_waitv)))
            return -EFAULT;
        struct timespec ts;
        if (a[3] && !c64_desktop_read(p, a[3], &ts, sizeof(ts)))
            return -EFAULT;
        c64_page *held[128] = {0};
        bool gated = t && !c64_vm_gate_held;
        if (gated)
            c64_gate_enter_shared(p, t);
        else
            c64_vm_rdlock(p->vm);
        int64_t err = 0;
        size_t pinned = 0;
        for (size_t i = 0; i < cnt; ++i) {
            if (wv[i].uaddr & 3u) {
                err = -EINVAL;
                break;
            }
            c64_page *pg = c64_translate_page(p->vm, wv[i].uaddr / C64_PAGE_SIZE);
            if (!pg || !(pg->permissions & C64_PERM_READ)) {
                err = -EFAULT;
                break;
            }
            __atomic_add_fetch(&pg->refs, 1, __ATOMIC_RELAXED);
            held[pinned++] = pg;
            wv[i].uaddr =
                (uint64_t)(uintptr_t)(c64_page_data(p->vm, pg) + (wv[i].uaddr % C64_PAGE_SIZE));
        }
        if (gated && t)
            c64_gate_leave_shared(t);
        else
            c64_vm_rdunlock(p->vm);
        if (err) {
            for (size_t k = 0; k < pinned; ++k)
                c64_page_free(held[k]);
            return err;
        }
        int64_t rc = c64_host_result(
            syscall(SYS_futex_waitv, wv, (unsigned)cnt, (unsigned)a[2], a[3] ? &ts : nullptr,
                    (clockid_t)a[4]));
        for (size_t i = 0; i < pinned; ++i)
            c64_page_free(held[i]);
        return rc;
#else
        return -ENOSYS;
#endif
    }
    default:
        *handled = false;
        return 0;
    }
}
#endif
