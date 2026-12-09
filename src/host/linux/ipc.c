#define _GNU_SOURCE
#include "ipc/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

bool c64_ipc_pair(int fd[2], bool stream) {
    int flags = 0;
#ifdef SOCK_CLOEXEC
    flags = SOCK_CLOEXEC;
#endif
    const char *mode = getenv("CRAFT64_TEST_SOCKET_STREAM");
    stream |= mode && !strcmp(mode, "1");
    if ((stream || socketpair(AF_UNIX, SOCK_SEQPACKET | flags, 0, fd)) &&
        socketpair(AF_UNIX, SOCK_STREAM | flags, 0, fd))
        return false;
    for (unsigned i = 0; i < 2; ++i) {
        bool ok = fcntl(fd[i], F_SETFD, FD_CLOEXEC) == 0;
#ifdef SO_NOSIGPIPE
        int on = 1;
        ok = ok && !setsockopt(fd[i], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
        if (!ok) {
            close(fd[0]);
            close(fd[1]);
            return false;
        }
    }
    return true;
}
static int64_t milliseconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static bool ready(int fd, short events, int64_t end) {
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        int64_t left = end < 0 ? -1 : end - milliseconds();
        if (end >= 0 && left < 0) {
            errno = ETIMEDOUT;
            return false;
        }
        int n = poll(&p, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (!n)
            errno = ETIMEDOUT;
        if (n >= 0 || errno != EINTR)
            return n == 1 && (p.revents & events);
    }
}
static int socket_type(int fd) {
    int type;
    socklen_t n = sizeof(type);
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &n) ? -1 : type;
}
bool c64_send(int fd, const c64_control *c, c64_byte_span bytes, int right, int timeout) {
    if (!c || (bytes.size && !bytes.data) || c->channel < C64_BOOT || c->channel > C64_FINALIZE ||
        bytes.size > C64_PACKET_MAX)
        return false;
    uint8_t header[C64_CONTROL_BYTES];
    c64_control_encode(c, bytes.size, header);
    struct iovec iov[] = {{header, sizeof(header)}, {(void *)bytes.data, bytes.size}};
    struct msghdr msg = {.msg_iov = iov, .msg_iovlen = bytes.size ? 2 : 1};
    alignas(struct cmsghdr) char rights[CMSG_SPACE(sizeof(int))] = {0};
    if (right >= 0) {
        msg.msg_control = rights;
        msg.msg_controllen = sizeof(rights);
        struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(right));
        memcpy(CMSG_DATA(h), &right, sizeof(right));
    }
    int type = socket_type(fd);
    int64_t end = timeout < 0 ? -1 : milliseconds() + timeout;
    while (msg.msg_iovlen && ready(fd, POLLOUT, end)) {
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            return false;
        size_t sent = (size_t)n;
        while (msg.msg_iovlen && sent >= msg.msg_iov->iov_len) {
            sent -= msg.msg_iov->iov_len;
            ++msg.msg_iov;
            --msg.msg_iovlen;
        }
        if (!msg.msg_iovlen)
            return true;
        if (type != SOCK_STREAM)
            return false;
        msg.msg_iov->iov_base = (uint8_t *)msg.msg_iov->iov_base + sent;
        msg.msg_iov->iov_len -= sent;
        msg.msg_control = nullptr;
        msg.msg_controllen = 0;
    }
    return false;
}
static ssize_t receive_part(int fd, struct iovec *iov, bool second, int *right, int64_t end) {
    while (ready(fd, POLLIN, end)) {
        alignas(struct cmsghdr) char control[CMSG_SPACE(16 * sizeof(int))];
        struct msghdr msg = {
            .msg_iov = iov, .msg_iovlen = second ? 2 : 1, .msg_control = control,
            .msg_controllen = sizeof(control)};
        int flags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
        flags |= MSG_CMSG_CLOEXEC;
#endif
        ssize_t n = recvmsg(fd, &msg, flags);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (n <= 0) {
            if (!n)
                errno = ECONNRESET;
            return -1;
        }
        bool valid = !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC));
        for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h)) {
            if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS || h->cmsg_len < CMSG_LEN(0)) {
                valid = false;
                continue;
            }
            size_t bytes = h->cmsg_len - CMSG_LEN(0);
            valid &= bytes == sizeof(int);
            for (size_t i = 0; i + sizeof(int) <= bytes; i += sizeof(int)) {
                int received;
                memcpy(&received, CMSG_DATA(h) + i, sizeof(received));
#ifndef MSG_CMSG_CLOEXEC
                if (fcntl(received, F_SETFD, FD_CLOEXEC))
                    valid = false;
#endif
                if (right && *right < 0)
                    *right = received;
                else {
                    close(received);
                    valid = false;
                }
            }
        }
        return valid ? n : -1;
    }
    return -1;
}
static bool read_full(int fd, uint8_t *data, size_t length, int *right, int64_t end) {
    while (length) {
        struct iovec iov = {data, length};
        ssize_t n = receive_part(fd, &iov, false, right, end);
        if (n <= 0)
            return false;
        length -= (size_t)n;
        data += n;
    }
    return true;
}
bool c64_receive(int fd, c64_control *c, uint8_t *data, size_t capacity, size_t *length, int *right,
                 int timeout) {
    int64_t end = timeout < 0 ? -1 : milliseconds() + timeout;
    uint8_t h[C64_CONTROL_BYTES];
    int received = -1;
    int *rights = right ? &received : nullptr;
    bool ok;
    if (socket_type(fd) == SOCK_STREAM)
        ok = read_full(fd, h, sizeof(h), rights, end) && c64_control_decode(h, c, length) &&
             *length <= capacity && read_full(fd, data, *length, rights, end);
    else {
        struct iovec iov[] = {{h, sizeof(h)}, {data, capacity}};
        ssize_t n = receive_part(fd, iov, capacity != 0, rights, end);
        ok = n >= C64_CONTROL_BYTES && c64_control_decode(h, c, length) && *length == (size_t)n - sizeof(h);
    }
    if (!ok && received >= 0)
        close(received);
    if (right)
        *right = ok ? received : -1;
    return ok;
}
#ifdef __linux__
enum { seals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE };
int c64_payload_seal(c64_byte_span data) {
    int fd = memfd_create("craft64-artifact", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -1;
    size_t pos = 0;
    while (pos < data.size) {
        ssize_t n = write(fd, data.data + pos, data.size - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        pos += (size_t)n;
    }
    if (pos == data.size && !fcntl(fd, F_ADD_SEALS, seals))
        return fd;
    close(fd);
    return -1;
}
void *c64_payload_map(int fd, size_t length) {
    struct stat st;
    int bits = fcntl(fd, F_GET_SEALS);
    if (!length || bits < 0 || (bits & seals) != seals || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || (uintmax_t)st.st_size != length)
        return nullptr;
    void *p = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, fd, 0);
    return p == MAP_FAILED ? nullptr : p;
}
#endif
