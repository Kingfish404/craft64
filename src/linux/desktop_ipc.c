#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#ifdef __linux__
#include <fcntl.h>
#include <linux/filter.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <unistd.h>

typedef struct {
    uint64_t address, size;
} guest_iov;
typedef struct {
    guest_iov entries[1024];
    size_t count, size;
    char *data;
} payload;

/* SO_ATTACH_FILTER / SO_ATTACH_REUSEPORT_CBPF embed a guest pointer in the
   otherwise fixed-size socket option. Supply the kernel with a checked copy. */
static int64_t attach_filter(c64_process *p, int fd, int optname, uint64_t ptr, uint64_t len) {
    struct {
        uint16_t count, pad[3];
        uint64_t instructions;
    } guest;
    if (len != sizeof(guest))
        return -EINVAL;
    if (!c64_desktop_read(p, ptr, &guest, sizeof(guest)))
        return -EFAULT;
    if (!guest.count || guest.count > BPF_MAXINSNS)
        return -EINVAL;
    size_t bytes = guest.count * sizeof(struct sock_filter);
    struct sock_fprog prog = {.len = guest.count, .filter = malloc(bytes)};
    if (!prog.filter)
        return -ENOMEM;
    int64_t ret = -EFAULT;
    if (c64_desktop_read(p, guest.instructions, prog.filter, bytes))
        ret = c64_host_result(setsockopt(fd, SOL_SOCKET, optname, &prog, sizeof(prog)));
    free(prog.filter);
    return ret;
}

/* Return a direct host pointer into the guest Direct-VA aperture when the
   entire span is safely readable (or writable non-executable, non-aliased). */
static void *direct_io_span(c64_process *p, uint64_t addr, size_t len, bool write_guest) {
    c64_vm *vm = p->vm;
    if (!len || vm->remote || addr >= C64_APERTURE || len > C64_APERTURE - addr)
        return nullptr;
    c64_thread *t = c64_current_thread;
    bool gated = t && !c64_vm_gate_held;
    if (gated)
        c64_gate_enter_shared(p, t);
    else
        c64_vm_rdlock(vm);
    void *result = nullptr;
    if (vm->direct.mapping && vm->direct.permissions) {
        const uint8_t *perm = vm->direct.permissions;
        uint64_t first = addr >> 12, last = (addr + len - 1) >> 12;
        bool ok = true;
        if (write_guest) {
            for (uint64_t pg = first; pg <= last; ++pg) {
                if ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE) {
                    ok = false;
                    break;
                }
            }
            if (ok && vm->has_aliased) {
                size_t pos = c64_page_position(vm, first);
                for (uint64_t pg = first; pg <= last; ++pg, ++pos) {
                    if (pos >= vm->count || vm->pages[pos]->number != pg ||
                        c64_page_aliased(vm->pages[pos])) {
                        ok = false;
                        break;
                    }
                }
            }
        } else {
            for (uint64_t pg = first; pg <= last; ++pg) {
                if (!(perm[pg] & C64_PERM_READ)) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok)
            result = (void *)(vm->direct.bias + addr);
    }
    if (gated)
        c64_gate_leave_shared(t);
    else
        c64_vm_rdunlock(vm);
    return result;
}

static void direct_io_finish_write(c64_process *p) {
    c64_vm *vm = p->vm;
    if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE) && vm->monitor)
        c64_reservation_clear(vm->monitor);
}

/* Prepare up to 16 Direct-VA host iovecs without heap allocation or copying. */
static bool direct_iov_prepare(c64_process *p, uint64_t iov_addr, uint64_t iov_cnt, bool write_guest,
                               struct iovec out[16], size_t *out_cnt) {
    if (!iov_cnt || iov_cnt > 16)
        return false;
    guest_iov g[16];
    if (!c64_desktop_read(p, iov_addr, g, (size_t)iov_cnt * sizeof(*g)))
        return false;
    size_t total = 0, used = 0;
    for (size_t i = 0; i < (size_t)iov_cnt; ++i) {
        if (!g[i].size)
            continue;
        if (g[i].size > C64_IO_LIMIT - total)
            return false;
        void *ptr = direct_io_span(p, g[i].address, (size_t)g[i].size, write_guest);
        if (!ptr)
            return false;
        out[used++] = (struct iovec){.iov_base = ptr, .iov_len = (size_t)g[i].size};
        total += (size_t)g[i].size;
    }
    *out_cnt = used;
    return true;
}

/* A guest buffer may span independently allocated VM pages. Gather/scatter
   once so a vectored datagram or pipe write remains a single host operation. */
static int gather(c64_process *p, payload *io, uint64_t addr, uint64_t len, bool vector, bool input,
                  bool clamp) {
    if (vector) {
        if (len > 1024)
            return -EINVAL;
        io->count = len;
        if (!c64_desktop_read(p, addr, io->entries, io->count * sizeof(guest_iov)))
            return -EFAULT;
    } else {
        io->count = 1;
        io->entries[0] = (guest_iov){addr, len};
    }
    for (size_t i = 0; i < io->count; ++i) {
        guest_iov v = io->entries[i];
        if (v.size > C64_IO_LIMIT - io->size) {
            if (!clamp)
                return -EMSGSIZE;
            v.size = C64_IO_LIMIT - io->size;
            io->entries[i].size = v.size;
            io->count = i + 1;
        }
        c64_access acc = input ? C64_ACCESS_READ : C64_ACCESS_WRITE;
        if (c64_vm_probe(p->vm, v.address, v.size, acc, 1, nullptr) != C64_OK &&
            (!c64_sparse_materialize_range(p, v.address, v.size, acc) ||
             c64_vm_probe(p->vm, v.address, v.size, acc, 1, nullptr) != C64_OK))
            return -EFAULT;
        io->size += v.size;
    }
    io->data = malloc(io->size ? io->size : 1);
    if (!io->data)
        return -ENOMEM;
    size_t pos = 0;
    for (size_t i = 0; input && i < io->count; ++i) {
        guest_iov v = io->entries[i];
        if (!c64_desktop_read(p, v.address, io->data + pos, v.size)) {
            free(io->data);
            return -EFAULT;
        }
        pos += v.size;
    }
    return 0;
}

static int scatter(c64_process *p, const payload *io, size_t size) {
    size_t pos = 0;
    for (size_t i = 0; pos < size && i < io->count; ++i) {
        guest_iov v = io->entries[i];
        size_t n = v.size < size - pos ? v.size : size - pos;
        if (c64_copyout(p, v.address, io->data + pos, n))
            return -EFAULT;
        pos += n;
    }
    return 0;
}

static int64_t pair(c64_process *p, int fds[2], uint64_t addr, bool cloexec) {
    int slots[2];
    pthread_mutex_lock(&p->fd_lock);
    slots[0] = c64_desktop_install_locked(p, fds[0], cloexec, 0);
    slots[1] = c64_desktop_install_locked(p, fds[1], cloexec, 0);
    int64_t ret = slots[0] < 0   ? slots[0]
                  : slots[1] < 0 ? slots[1]
                                 : c64_copyout(p, addr, slots, sizeof(slots));
    if (ret < 0) {
        for (unsigned i = 0; i < 2; ++i)
            if (slots[i] >= 0)
                (void)c64_fd_close(p, (unsigned)slots[i]);
    }
    pthread_mutex_unlock(&p->fd_lock);
    return ret;
}

typedef struct {
    uint64_t name;
    uint32_t namelen, pad;
    uint64_t iov, iovlen, control, controllen;
    uint32_t flags, reserved;
} guest_msg;

static int rights(c64_desktop_call *c, struct msghdr *msg, bool send, bool cloexec, int installed[253],
                  size_t *count) {
    int error = 0;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(msg); h; h = CMSG_NXTHDR(msg, h)) {
        size_t left = msg->msg_controllen - (size_t)((char *)h - (char *)msg->msg_control);
        if (h->cmsg_len < CMSG_LEN(0) || h->cmsg_len > left)
            return -EINVAL;
        if (h->cmsg_type != SCM_RIGHTS || h->cmsg_level != SOL_SOCKET)
            continue;
        size_t n = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int *fds = (int *)(void *)CMSG_DATA(h);
        for (size_t j = 0; j < n; ++j) {
            if (send) {
                fds[j] = c64_desktop_fd(c, (unsigned)fds[j]);
                if (fds[j] < 0)
                    return -EBADF;
            } else if (error || *count >= 253) {
                close(fds[j]);
                if (!error)
                    error = -EMFILE;
            } else {
                fds[j] = c64_desktop_install_locked(c->p, fds[j], cloexec, 0);
                if (fds[j] < 0)
                    error = fds[j];
                else
                    installed[(*count)++] = fds[j];
            }
        }
    }
    return error;
}

static int64_t message(c64_desktop_call *c, int fd, const uint64_t a[6], bool send) {
    c64_process *p = c->p;
    guest_msg g;
    if (!c64_desktop_read(p, a[1], &g, sizeof(g)))
        return -EFAULT;
    struct sockaddr_storage name;
    if (g.controllen > C64_IO_LIMIT || (send && g.namelen > sizeof(name)))
        return -EINVAL;
    socklen_t namelen = g.namelen < sizeof(name) ? g.namelen : sizeof(name);
    if (send && g.name && !c64_desktop_read(p, g.name, &name, namelen))
        return -EFAULT;
    struct iovec direct_iov[16];
    size_t direct_cnt = 0;
    bool use_direct = direct_iov_prepare(p, g.iov, g.iovlen, !send, direct_iov, &direct_cnt);
    payload io;
    io.data = nullptr;
    io.size = 0;
    io.count = 0;
    struct iovec fallback_iov = {0};
    int64_t ret = 0;
    if (!use_direct) {
        ret = gather(p, &io, g.iov, g.iovlen, true, send, false);
        if (ret)
            return ret;
        fallback_iov = (struct iovec){io.data, io.size};
    }
    uint8_t ctrl_stack[256];
    void *ctrl = nullptr;
    bool ctrl_heap = false;
    if (g.controllen) {
        if (g.controllen <= sizeof(ctrl_stack)) {
            memset(ctrl_stack, 0, g.controllen);
            ctrl = ctrl_stack;
        } else {
            ctrl = calloc(1, g.controllen);
            ctrl_heap = true;
        }
    }
    struct msghdr msg = {.msg_name = g.name ? &name : nullptr,
                         .msg_namelen = namelen,
                         .msg_iov = use_direct ? direct_iov : &fallback_iov,
                         .msg_iovlen = use_direct ? direct_cnt : 1,
                         .msg_control = ctrl,
                         .msg_controllen = g.controllen};
    int installed[253];
    size_t count = 0;
    if (g.controllen && !ctrl)
        ret = -ENOMEM;
    else if (send && g.controllen && !c64_desktop_read(p, g.control, ctrl, g.controllen))
        ret = -EFAULT;
    else if (send) {
        ret = g.controllen ? rights(c, &msg, true, false, installed, &count) : 0;
        if (!ret)
            C64_RETRY_INTR(ret, p, sendmsg(fd, &msg, (int)a[2]));
    } else {
        C64_RETRY_INTR(ret, p, recvmsg(fd, &msg, (int)a[2] | MSG_CMSG_CLOEXEC));
        if (ret >= 0) {
            int err = 0;
            bool locked_fds = msg.msg_controllen > 0;
            if (locked_fds) {
                pthread_mutex_lock(&p->fd_lock);
                err = rights(c, &msg, false, (a[2] & MSG_CMSG_CLOEXEC) != 0, installed, &count);
            }
            size_t namebytes = msg.msg_namelen < namelen ? msg.msg_namelen : namelen;
            g.namelen = msg.msg_namelen;
            g.controllen = msg.msg_controllen;
            g.flags = (unsigned)msg.msg_flags & (~(unsigned)MSG_CMSG_CLOEXEC | (unsigned)a[2]);
            if (err)
                ret = err;
            else if ((!use_direct && scatter(p, &io, (size_t)ret)) ||
                     (g.name && c64_copyout(p, g.name, &name, namebytes)) ||
                     (g.controllen && c64_copyout(p, g.control, ctrl, g.controllen)) ||
                     c64_copyout(p, a[1], &g, sizeof(g)))
                ret = -EFAULT;
            else if (use_direct && ret > 0)
                direct_io_finish_write(p);
            if (locked_fds) {
                while (ret < 0 && count)
                    (void)c64_fd_close(p, (unsigned)installed[--count]);
                pthread_mutex_unlock(&p->fd_lock);
            }
        }
    }
    if (ctrl_heap)
        free(ctrl);
    free(io.data);
    return ret;
}

typedef struct {
    guest_msg hdr;
    uint32_t len, pad;
} guest_mmsg;
static_assert(sizeof(guest_mmsg) == 64);

static int64_t mmessage(c64_desktop_call *c, int fd, const uint64_t a[6], bool send) {
    c64_process *p = c->p;
    uint32_t vlen = (uint32_t)a[2];
    if (vlen > 1024u)
        vlen = 1024u;
    if (!vlen)
        return 0;
    uint64_t flags = a[3];
    if (!send && a[4]) {
        struct timespec ts;
        if (!c64_desktop_read(p, a[4], &ts, sizeof(ts)))
            return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
            return -EINVAL;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int64_t pr = c64_host_result(syscall(SYS_ppoll, &pfd, 1, &ts, nullptr, 0));
        if (pr <= 0)
            return pr == 0 ? -EAGAIN : pr;
    }
    uint64_t msg_flags = flags & ~(uint64_t)MSG_WAITFORONE;
    uint32_t done = 0;
    for (; done < vlen; ++done) {
        uint64_t addr = a[1] + (uint64_t)done * sizeof(guest_mmsg);
        uint64_t ma[6] = {a[0], addr, msg_flags, 0, 0, 0};
        int64_t r = message(c, fd, ma, send);
        if (r < 0)
            return done ? (int64_t)done : r;
        uint32_t n = (uint32_t)r;
        if (c64_copyout(p, addr + offsetof(guest_mmsg, len), &n, sizeof(n)))
            return done ? (int64_t)done : -EFAULT;
        if (!send && (flags & MSG_WAITFORONE))
            msg_flags |= MSG_DONTWAIT;
    }
    return (int64_t)done;
}

static int64_t socket_io(c64_desktop_call *c, uint64_t nr, int fd, const uint64_t a[6]) {
    c64_process *p = c->p;
    struct sockaddr_storage addr;
    bool input = nr == 200 || nr == 203 || nr == 206;
    uint64_t address = a[nr == 206 || nr == 207 ? 4 : 1];
    uint64_t length = a[nr == 206 || nr == 207 ? 5 : 2];
    socklen_t n = 0;
    if (input) {
        if (length > sizeof(addr))
            return -EINVAL;
        n = (socklen_t)length;
        if (address && !c64_desktop_read(p, address, &addr, n))
            return -EFAULT;
    } else if (address && !c64_desktop_read(p, length, &n, sizeof(n)))
        return -EFAULT;
    if (n > sizeof(addr))
        n = sizeof(addr);
    socklen_t capacity = n;
    struct sockaddr *sa = address ? (void *)&addr : nullptr;
    socklen_t *len = address ? &n : nullptr;
    int64_t ret;
    switch (nr) {
    case 200:
        return c64_host_result(bind(fd, sa, n));
    case 203:
        C64_RETRY_INTR(ret, p, connect(fd, sa, n));
        return ret;
    case 204:
        ret = c64_host_result(getsockname(fd, sa, len));
        break;
    case 205:
        ret = c64_host_result(getpeername(fd, sa, len));
        break;
    case 202:
    case 242:
        C64_RETRY_INTR(ret, p, accept4(fd, sa, len, SOCK_CLOEXEC | (nr == 242 ? (int)a[3] : 0)));
        break;
    default: {
        if (a[2] <= C64_IO_LIMIT) {
            if (!a[2]) {
                uint8_t dummy = 0;
                if (input)
                    C64_RETRY_INTR(ret, p, sendto(fd, &dummy, 0, (int)a[3], sa, n));
                else
                    C64_RETRY_INTR(ret, p, recvfrom(fd, &dummy, 0, (int)a[3], sa, len));
                break;
            }
            void *direct = direct_io_span(p, a[1], (size_t)a[2], !input);
            if (direct) {
                if (input)
                    C64_RETRY_INTR(ret, p, sendto(fd, direct, (size_t)a[2], (int)a[3], sa, n));
                else {
                    C64_RETRY_INTR(ret, p, recvfrom(fd, direct, (size_t)a[2], (int)a[3], sa, len));
                    if (ret > 0)
                        direct_io_finish_write(p);
                }
                break;
            }
        }
        payload io = {0};
        ret = gather(p, &io, a[1], a[2], false, input, false);
        if (ret)
            return ret;
        if (input)
            C64_RETRY_INTR(ret, p, sendto(fd, io.data, io.size, (int)a[3], sa, n));
        else {
            C64_RETRY_INTR(ret, p, recvfrom(fd, io.data, io.size, (int)a[3], sa, len));
            if (ret >= 0 && scatter(p, &io, (size_t)ret))
                ret = -EFAULT;
        }
        free(io.data);
        break;
    }
    }
    if (ret >= 0 && !input && address &&
        (c64_copyout(p, length, &n, sizeof(n)) ||
         c64_copyout(p, address, &addr, n < capacity ? n : capacity))) {
        if (nr == 202 || nr == 242)
            close((int)ret);
        return -EFAULT;
    }
    if (ret >= 0 && (nr == 202 || nr == 242))
        return c64_desktop_install(p, (int)ret, nr == 242 && (a[3] & SOCK_CLOEXEC), 0);
    return ret;
}

typedef struct {
    uint32_t events, pad;
    uint64_t data;
} guest_event;
static int64_t epoll_call(c64_desktop_call *c, uint64_t nr, int fd, const uint64_t a[6]) {
    c64_process *p = c->p;
    if (nr == 21) {
        struct epoll_event ev = {0};
        if (a[1] != EPOLL_CTL_DEL) {
            guest_event g;
            if (!c64_desktop_read(p, a[3], &g, sizeof(g)))
                return -EFAULT;
            ev.events = g.events;
            ev.data.u64 = g.data;
        }
        return c64_host_result(epoll_ctl(fd, (int)a[1], c64_desktop_fd(c, a[2]), &ev));
    }
    if (!(int)a[2] || a[2] > C64_IO_LIMIT / sizeof(guest_event))
        return -EINVAL;
    struct timespec timeout;
    uint64_t mask;
    if ((nr == 441 && a[3] && !c64_desktop_read(p, a[3], &timeout, sizeof(timeout))) ||
        (a[4] && !c64_desktop_read(p, a[4], &mask, sizeof(mask))))
        return -EFAULT;
    if (a[4])
        mask &= ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
                  (UINT64_C(1) << (SIGBUS - 1)));
    struct epoll_event stack_events[64];
    struct epoll_event *events = a[2] <= 64 ? stack_events : calloc(a[2], sizeof(*events));
    if (!events)
        return -ENOMEM;
    int64_t rc = c64_host_result(syscall(nr == 441 ? SYS_epoll_pwait2 : SYS_epoll_pwait, fd, events, a[2],
                                         nr == 441 ? (uintptr_t)(a[3] ? &timeout : nullptr) : a[3],
                                         a[4] ? &mask : nullptr, a[5]));
    if (rc > 0) {
        c64_thread *t = c64_current_thread;
        bool gated = t && !c64_vm_gate_held;
        if (gated)
            c64_gate_enter_shared(p, t);
        if ((size_t)rc <= 64) {
            guest_event g[64];
            for (int i = 0; i < rc; ++i)
                g[i] = (guest_event){.events = events[i].events, .data = events[i].data.u64};
            if (c64_copyout(p, a[1], g, (size_t)rc * sizeof(*g)))
                rc = -EFAULT;
        } else {
            for (int i = 0; i < rc; ++i) {
                guest_event g = {.events = events[i].events, .data = events[i].data.u64};
                if (c64_copyout(p, a[1] + (unsigned)i * sizeof(g), &g, sizeof(g)))
                    rc = -EFAULT;
            }
        }
        if (gated)
            c64_gate_leave_shared(t);
    }
    if (events != stack_events)
        free(events);
    return rc;
}

static int64_t poll_call(c64_desktop_call *c, const uint64_t a[6], bool select) {
    c64_process *p = c->p;
    uint64_t nfds = a[select ? 0 : 1], timeaddr = a[select ? 4 : 2];
    if (nfds > C64_FD_LIMIT)
        return -EINVAL;
    struct timespec timeout;
    if (timeaddr && !c64_desktop_read(p, timeaddr, &timeout, sizeof(timeout)))
        return -EFAULT;
    uint64_t sig[2] = {a[3], a[4]}, mask;
    if (select) {
        sig[0] = 0;
        if (a[5] && !c64_desktop_read(p, a[5], sig, sizeof(sig)))
            return -EFAULT;
    }
    if (sig[0] && !c64_desktop_read(p, sig[0], &mask, sizeof(mask)))
        return -EFAULT;
    if (sig[0])
        mask &= ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
                  (UINT64_C(1) << (SIGBUS - 1)));
    uint64_t sets[3][C64_FD_LIMIT / 64] = {{0}};
    size_t bytes = ((nfds + 63) / 64) * 8;
    struct pollfd guest[C64_FD_LIMIT], host[C64_FD_LIMIT];
    if (select) {
        for (unsigned k = 0; k < 3; ++k)
            if (a[k + 1] && !c64_desktop_read(p, a[k + 1], sets[k], bytes))
                return -EFAULT;
    } else if (!c64_desktop_read(p, a[0], guest, nfds * sizeof(*guest)))
        return -EFAULT;
    bool invalid = false;
    for (unsigned i = 0; i < nfds; ++i) {
        if (select) {
            short events = 0;
            uint64_t bit = UINT64_C(1) << (i % 64);
            if (sets[0][i / 64] & bit)
                events |= POLLIN;
            if (sets[1][i / 64] & bit)
                events |= POLLOUT;
            if (sets[2][i / 64] & bit)
                events |= POLLPRI;
            guest[i] = (struct pollfd){events ? (int)i : -1, events, 0};
        }
        host[i] = guest[i];
        if (guest[i].fd < 0)
            continue;
        host[i].fd = c64_desktop_fd(c, (unsigned)guest[i].fd);
        if (host[i].fd < 0) {
            if (select)
                return -EBADF;
            invalid = true;
        }
    }
    struct timespec zero = {0};
    int64_t ret = c64_host_result(syscall(SYS_ppoll, host, nfds,
                                          invalid    ? &zero
                                          : timeaddr ? &timeout
                                                     : nullptr,
                                          sig[0] ? &mask : nullptr, sig[1]));
    if (ret < 0)
        return ret;
    memset(sets, 0, sizeof(sets));
    ret = 0;
    for (unsigned i = 0; i < nfds; ++i) {
        short ev = guest[i].fd >= 0 && host[i].fd < 0 ? POLLNVAL : host[i].revents;
        guest[i].revents = ev;
        if (!select) {
            ret += ev != 0;
            continue;
        }
        const short modes[] = {POLLIN | POLLHUP | POLLERR, POLLOUT | POLLERR, POLLPRI};
        const short requests[] = {POLLIN, POLLOUT, POLLPRI};
        for (unsigned k = 0; k < 3; ++k)
            if ((ev & modes[k]) && (guest[i].events & requests[k])) {
                sets[k][i / 64] |= UINT64_C(1) << (i % 64);
                ++ret;
            }
    }
    if (select) {
        for (unsigned k = 0; k < 3; ++k)
            if (a[k + 1] && c64_copyout(p, a[k + 1], sets[k], bytes))
                return -EFAULT;
    } else if (c64_copyout(p, a[0], guest, nfds * sizeof(*guest)))
        return -EFAULT;
    return ret;
}

int64_t c64_desktop_ipc(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
    c64_process *p = c->p;
    int fd;
    switch (nr) {
    case 19:
        return c64_desktop_install(p, eventfd((unsigned)a[0], (int)a[1] | EFD_CLOEXEC),
                                   (a[1] & EFD_CLOEXEC) != 0, 0);
    case 20:
        return c64_desktop_install(p, epoll_create1((int)a[0] | EPOLL_CLOEXEC), (a[0] & EPOLL_CLOEXEC) != 0,
                                   0);
    case 59:
    case 199: {
        int fds[2];
        if ((nr == 59 ? pipe2(fds, c64_open_flags((unsigned)a[1]) | O_CLOEXEC)
                      : socketpair((int)a[0], (int)a[1] | SOCK_CLOEXEC, (int)a[2], fds)) < 0)
            return -errno;
        return pair(p, fds, a[nr == 59 ? 0 : 3], (a[1] & O_CLOEXEC) != 0);
    }
    case 72:
    case 73:
        return poll_call(c, a, nr == 72);
    case 74: {
        uint64_t mask;
        if (!c64_desktop_read(p, a[1], &mask, sizeof(mask)))
            return -EFAULT;
        fd = (int)a[0] == -1 ? -1 : c64_desktop_fd(c, a[0]);
        if (fd < 0 && (int)a[0] != -1)
            return -EBADF;
        int r = (int)syscall(SYS_signalfd4, fd, &mask, a[2], a[3] | O_CLOEXEC);
        if (r < 0)
            return -errno;
        return fd < 0 ? c64_desktop_install(p, r, (a[3] & O_CLOEXEC) != 0, 0) : (int)a[0];
    }
    case 85:
        return c64_desktop_install(p, timerfd_create((int)a[0], (int)a[1] | TFD_CLOEXEC),
                                   (a[1] & TFD_CLOEXEC) != 0, 0);
    case 198:
        return c64_desktop_install(p, socket((int)a[0], (int)a[1] | SOCK_CLOEXEC, (int)a[2]),
                                   (a[1] & SOCK_CLOEXEC) != 0, 0);
    case 279: {
        char name[C64_PATH_LIMIT];
        int err = c64_guest_path(p->vm, a[0], name);
        return err ? -err
                   : c64_desktop_install(p, memfd_create(name, (unsigned)a[1] | MFD_CLOEXEC),
                                         (a[1] & MFD_CLOEXEC) != 0, 0);
    }
    case 436: {
        if (a[0] > a[1] || (a[2] & ~UINT64_C(6)))
            return -EINVAL;
        pthread_mutex_lock(&p->fd_lock);
        c64_thread *t = c64_current_thread;
        if ((a[2] & 2) && t && t->files->users > 1) {
            c64_fd_table *copy = c64_fd_table_copy(t->files);
            if (!copy) {
                pthread_mutex_unlock(&p->fd_lock);
                return -ENOMEM;
            }
            c64_fd_table_release(p, t->files);
            t->files = copy;
        }
        for (uint64_t i = a[0]; i < C64_FD_LIMIT && i <= a[1]; ++i) {
            if (a[2] & 4)
                c64_fd_slots(p)[i].cloexec = true;
            else
                (void)c64_fd_close(p, i);
        }
        pthread_mutex_unlock(&p->fd_lock);
        return 0;
    }
    case 272: /* kcmp */ {
#ifdef SYS_kcmp
        pid_t p1 = (pid_t)a[0], p2 = (pid_t)a[1];
        int type = (int)a[2];
        uint64_t idx1 = a[3], idx2 = a[4];
        if (type == 0) { /* KCMP_FILE */
            pid_t self = getpid();
            if (p1 == self) {
                int h1 = c64_desktop_fd(c, idx1);
                if (h1 < 0)
                    return -EBADF;
                idx1 = (uint64_t)(unsigned)h1;
            }
            if (p2 == self) {
                int h2 = c64_desktop_fd(c, idx2);
                if (h2 < 0)
                    return -EBADF;
                idx2 = (uint64_t)(unsigned)h2;
            }
        }
        return c64_host_result(syscall(SYS_kcmp, p1, p2, type, idx1, idx2));
#else
        return -ENOSYS;
#endif
    }
    case 21:
    case 22:
    case 63:
    case 64:
    case 65:
    case 66:
    case 67:
    case 68:
    case 69:
    case 70:
    case 71:
    case 75:
    case 76:
    case 77:
    case 86:
    case 87:
    case 200:
    case 201:
    case 202:
    case 203:
    case 204:
    case 205:
    case 206:
    case 207:
    case 208:
    case 209:
    case 210:
    case 211:
    case 212:
    case 242:
    case 243:
    case 269:
    case 285:
    case 286:
    case 287:
    case 441:
        fd = c64_desktop_fd(c, a[0]);
        break;
    default:
        *handled = false;
        return 0;
    }
    if (fd < 0) {
        if ((p->services.output || p->run.loader_repeat > 1) && (nr == 64 || nr == 66))
            *handled = false;
        return -EBADF;
    }
    switch (nr) {
    case 21:
    case 22:
    case 441:
        return epoll_call(c, nr, fd, a);
    case 63:
    case 64:
    case 65:
    case 66:
    case 67:
    case 68: {
        bool input = !(nr & 1);
        bool vector = nr == 65 || nr == 66;
        if (vector) {
            struct iovec direct_iov[16];
            size_t direct_cnt = 0;
            if (direct_iov_prepare(p, a[1], a[2], !input, direct_iov, &direct_cnt)) {
                if (!direct_cnt)
                    return 0;
                int64_t ret;
                C64_RETRY_INTR(ret, p,
                               input ? writev(fd, direct_iov, (int)direct_cnt)
                                     : readv(fd, direct_iov, (int)direct_cnt));
                if (!input && ret > 0)
                    direct_io_finish_write(p);
                return ret;
            }
        }
        if (!vector) {
            if (!a[2]) {
                uint8_t dummy = 0;
                int64_t ret;
                if (nr == 67)
                    C64_RETRY_INTR(ret, p, pread(fd, &dummy, 0, (off_t)a[3]));
                else if (nr == 68)
                    C64_RETRY_INTR(ret, p, pwrite(fd, &dummy, 0, (off_t)a[3]));
                else
                    C64_RETRY_INTR(ret, p, input ? write(fd, &dummy, 0) : read(fd, &dummy, 0));
                return ret;
            }
            size_t direct_len = a[2] > C64_IO_LIMIT ? C64_IO_LIMIT : (size_t)a[2];
            if (a[2] > C64_IO_LIMIT) {
                struct stat st;
                if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
                    direct_len = (size_t)(a[2] > 0x7ffff000u ? 0x7ffff000u : a[2]);
            }
            void *direct = direct_io_span(p, a[1], direct_len, !input);
            if (direct) {
                int64_t ret;
                if (nr == 67)
                    C64_RETRY_INTR(ret, p, pread(fd, direct, direct_len, (off_t)a[3]));
                else if (nr == 68)
                    C64_RETRY_INTR(ret, p, pwrite(fd, direct, direct_len, (off_t)a[3]));
                else if (input)
                    C64_RETRY_INTR(ret, p, write(fd, direct, direct_len));
                else
                    C64_RETRY_INTR(ret, p, read(fd, direct, direct_len));
                if (!input && ret > 0)
                    direct_io_finish_write(p);
                return ret;
            }
        }
        if (!vector && a[2] > C64_IO_LIMIT) {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
                uint64_t want = a[2] > 0x7ffff000u ? 0x7ffff000u : a[2];
                size_t chunk_cap = 4u * 1024u * 1024u;
                char *buf = malloc(chunk_cap);
                if (!buf)
                    return -ENOMEM;
                uint64_t done = 0;
                int64_t err = 0;
                while (done < want) {
                    size_t step = (size_t)(want - done < chunk_cap ? want - done : chunk_cap);
                    if (input && !c64_desktop_read(p, a[1] + done, buf, step)) {
                        err = -EFAULT;
                        break;
                    }
                    int64_t n;
                    if (nr == 67)
                        C64_RETRY_INTR(n, p, pread(fd, buf, step, (off_t)(a[3] + done)));
                    else if (nr == 68)
                        C64_RETRY_INTR(n, p, pwrite(fd, buf, step, (off_t)(a[3] + done)));
                    else if (input)
                        C64_RETRY_INTR(n, p, write(fd, buf, step));
                    else
                        C64_RETRY_INTR(n, p, read(fd, buf, step));
                    if (n < 0) {
                        err = n;
                        break;
                    }
                    if (!n)
                        break;
                    if (!input && c64_copyout(p, a[1] + done, buf, (size_t)n)) {
                        err = -EFAULT;
                        break;
                    }
                    done += (uint64_t)n;
                    if ((size_t)n < step)
                        break;
                }
                free(buf);
                return done ? (int64_t)done : err;
            }
        }
        payload io = {0};
        int64_t ret = gather(p, &io, a[1], a[2], vector, input, true);
        if (ret)
            return ret;
        if (nr == 67)
            C64_RETRY_INTR(ret, p, pread(fd, io.data, io.size, (off_t)a[3]));
        else if (nr == 68)
            C64_RETRY_INTR(ret, p, pwrite(fd, io.data, io.size, (off_t)a[3]));
        else if (input)
            C64_RETRY_INTR(ret, p, write(fd, io.data, io.size));
        else
            C64_RETRY_INTR(ret, p, read(fd, io.data, io.size));
        if (!input && ret > 0 && scatter(p, &io, (size_t)ret))
            ret = -EFAULT;
        free(io.data);
        return ret;
    }
    case 69:
    case 70:
    case 286:
    case 287: {
        bool input = nr == 70 || nr == 287;
        bool v2 = nr == 286 || nr == 287;
        struct iovec direct_iov[16];
        size_t direct_cnt = 0;
        if (direct_iov_prepare(p, a[1], a[2], !input, direct_iov, &direct_cnt)) {
            if (!direct_cnt)
                return 0;
            int64_t ret;
            if (v2)
                C64_RETRY_INTR(ret, p,
                               syscall(input ? SYS_pwritev2 : SYS_preadv2, fd, direct_iov,
                                       direct_cnt, a[3], a[4], a[5]));
            else
                C64_RETRY_INTR(ret, p,
                               syscall(input ? SYS_pwritev : SYS_preadv, fd, direct_iov,
                                       direct_cnt, a[3], a[4]));
            if (!input && ret > 0)
                direct_io_finish_write(p);
            return ret;
        }
        payload io;
        io.data = nullptr;
        io.size = 0;
        io.count = 0;
        int64_t ret = gather(p, &io, a[1], a[2], true, input, true);
        if (ret)
            return ret;
        struct iovec iov = {io.data, io.size};
        if (v2)
            C64_RETRY_INTR(ret, p,
                           syscall(input ? SYS_pwritev2 : SYS_preadv2, fd, &iov, (size_t)1, a[3],
                                   a[4], a[5]));
        else
            C64_RETRY_INTR(ret, p,
                           syscall(input ? SYS_pwritev : SYS_preadv, fd, &iov, (size_t)1, a[3],
                                   a[4]));
        if (!input && ret > 0 && scatter(p, &io, (size_t)ret))
            ret = -EFAULT;
        free(io.data);
        return ret;
    }
    case 77: /* tee */ {
        int other = c64_desktop_fd(c, a[1]);
        if (other < 0)
            return -EBADF;
        int64_t ret;
        C64_RETRY_INTR(ret, p, tee(fd, other, (size_t)a[2], (unsigned)a[3]));
        return ret;
    }
    case 71:
    case 76:
    case 285: {
        off_t in = 0, out = 0;
        uint64_t ip = a[nr == 71 ? 2 : 1], op = nr == 71 ? 0 : a[3];
        if ((ip && !c64_desktop_read(p, ip, &in, sizeof(in))) ||
            (op && !c64_desktop_read(p, op, &out, sizeof(out))))
            return -EFAULT;
        int other = c64_desktop_fd(c, a[nr == 71 ? 1 : 2]);
        int64_t ret;
        if (nr == 71)
            C64_RETRY_INTR(ret, p, sendfile(fd, other, ip ? &in : nullptr, a[3]));
        else
            C64_RETRY_INTR(ret, p,
                           syscall(nr == 76 ? SYS_splice : SYS_copy_file_range, fd,
                                   ip ? &in : nullptr, other, op ? &out : nullptr, a[4], a[5]));
        if (ret >= 0 &&
            ((ip && c64_copyout(p, ip, &in, sizeof(in))) || (op && c64_copyout(p, op, &out, sizeof(out)))))
            return -EFAULT;
        return ret;
    }
    case 75: { /* vmsplice(fd, iov, nr_segs, flags) */
        payload io = {0};
        int err = gather(p, &io, a[1], a[2], true, true, true);
        if (err)
            return err;
        struct iovec iov = {.iov_base = io.data, .iov_len = io.size};
        int64_t rc = c64_host_result(
            io.size ? vmsplice(fd, &iov, 1, (unsigned)a[3] & ~(unsigned)SPLICE_F_GIFT) : 0);
        free(io.data);
        return rc;
    }
    case 86:
    case 87: {
        struct itimerspec next, old;
        if (nr == 86 && !c64_desktop_read(p, a[2], &next, sizeof(next)))
            return -EFAULT;
        if ((nr == 86 ? timerfd_settime(fd, (int)a[1], &next, &old) : timerfd_gettime(fd, &old)) < 0)
            return -errno;
        uint64_t dest = a[nr == 86 ? 3 : 1];
        return dest || nr == 87 ? c64_copyout(p, dest, &old, sizeof(old)) : 0;
    }
    case 201:
        return c64_host_result(listen(fd, (int)a[1]));
    case 208:
    case 209: {
        if (nr == 208 && a[1] == SOL_SOCKET &&
            (a[2] == SO_ATTACH_FILTER
#ifdef SO_ATTACH_REUSEPORT_CBPF
             || a[2] == SO_ATTACH_REUSEPORT_CBPF
#endif
             ))
            return attach_filter(p, fd, (int)a[2], a[3], a[4]);
#ifdef SO_ATTACH_BPF
        if (nr == 208 && a[1] == SOL_SOCKET &&
            (a[2] == SO_ATTACH_BPF
#ifdef SO_ATTACH_REUSEPORT_EBPF
             || a[2] == SO_ATTACH_REUSEPORT_EBPF
#endif
             )) {
            int guest_prog_fd = -1;
            if (a[4] != sizeof(guest_prog_fd))
                return -EINVAL;
            if (!c64_desktop_read(p, a[3], &guest_prog_fd, sizeof(guest_prog_fd)))
                return -EFAULT;
            int host_prog_fd = c64_desktop_fd(c, (uint64_t)(unsigned)guest_prog_fd);
            if (host_prog_fd < 0)
                return -EBADF;
            return c64_host_result(
                setsockopt(fd, SOL_SOCKET, (int)a[2], &host_prog_fd, sizeof(host_prog_fd)));
        }
#endif
#ifdef SO_PEERPIDFD
        if (nr == 209 && a[1] == SOL_SOCKET && a[2] == SO_PEERPIDFD) {
            socklen_t len = 0;
            if (!c64_desktop_read(p, a[4], &len, sizeof(len)))
                return -EFAULT;
            if (len < sizeof(int))
                return -EINVAL;
            int host_pfd = -1;
            socklen_t hlen = sizeof(host_pfd);
            if (getsockopt(fd, SOL_SOCKET, SO_PEERPIDFD, &host_pfd, &hlen) < 0)
                return -errno;
            int guest_pfd = c64_desktop_install(p, host_pfd, true, 0);
            if (guest_pfd < 0) {
                close(host_pfd);
                return guest_pfd;
            }
            if (c64_copyout(p, a[3], &guest_pfd, sizeof(guest_pfd)) ||
                c64_copyout(p, a[4], &hlen, sizeof(hlen))) {
                pthread_mutex_lock(&p->fd_lock);
                (void)c64_fd_close(p, (uint64_t)(unsigned)guest_pfd);
                pthread_mutex_unlock(&p->fd_lock);
                return -EFAULT;
            }
            return 0;
        }
#endif
        socklen_t len = (socklen_t)a[4];
        if (nr == 209 && !c64_desktop_read(p, a[4], &len, sizeof(len)))
            return -EFAULT;
        if (len > C64_IO_LIMIT)
            return -EINVAL;
        alignas(8) uint8_t sbuf[256];
        void *buf = len <= sizeof(sbuf) ? (void *)sbuf : malloc(len ? len : 1);
        if (!buf)
            return -ENOMEM;
        socklen_t cap = len;
        int64_t ret;
        if (nr == 208 && !c64_desktop_read(p, a[3], buf, len))
            ret = -EFAULT;
        else if (nr == 208)
            ret = c64_host_result(setsockopt(fd, (int)a[1], (int)a[2], buf, len));
        else {
            ret = c64_host_result(getsockopt(fd, (int)a[1], (int)a[2], buf, &len));
            if (!ret && (c64_copyout(p, a[3], buf, len < cap ? len : cap) ||
                         c64_copyout(p, a[4], &len, sizeof(len))))
                ret = -EFAULT;
        }
        if (buf != (void *)sbuf)
            free(buf);
        return ret;
    }
    case 210:
        return c64_host_result(shutdown(fd, (int)a[1]));
    case 211:
    case 212:
        return message(c, fd, a, nr == 211);
    case 243:
    case 269:
        return mmessage(c, fd, a, nr == 269);
    default:
        return socket_io(c, nr, fd, a);
    }
}
#endif
