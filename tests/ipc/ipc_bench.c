#define _GNU_SOURCE
#include "../concurrency/bench.h"
#include <fcntl.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { block_size = 16384, blocks_per_mib = 1048576 / block_size };
static const uint64_t fnv_basis = UINT64_C(14695981039346656037);

static uint64_t fnv1a(uint64_t hash, const void *data, size_t length) {
    const unsigned char *bytes = data;
    for (size_t i = 0; i < length; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static void write_all(int fd, const void *data, size_t size) {
    const unsigned char *pos = data;
    while (size) {
        ssize_t n = write(fd, pos, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            system_error("write");
        pos += n;
        size -= (size_t)n;
    }
}

static size_t read_some(int fd, void *data, size_t size) {
    ssize_t n;
    do {
        n = read(fd, data, size);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        system_error("read");
    return (size_t)n;
}

static void read_all(int fd, void *data, size_t size) {
    unsigned char *pos = data;
    while (size) {
        size_t n = read_some(fd, pos, size);
        if (!n)
            fail("unexpected end of stream");
        pos += n;
        size -= n;
    }
}

static void wait_child(pid_t pid, int code) {
    int status;
    while (wait4(pid, &status, 0, NULL) < 0)
        if (errno != EINTR)
            system_error("wait4");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != code) {
        fprintf(stderr, "child wait status %#x, expected exit %d\n", (unsigned)status, code);
        exit(EXIT_FAILURE);
    }
}

static void pipe_phase(unsigned mib) {
    int fds[2];
    unsigned char block[block_size], buffer[block_size];
    for (size_t i = 0; i < sizeof(block); ++i)
        block[i] = (unsigned char)(i ^ (i >> 8));
    uint64_t blocks = (uint64_t)mib * blocks_per_mib;
    if (pipe2(fds, O_CLOEXEC) < 0)
        system_error("pipe2");
    uint64_t start = now_ns();
    pid_t pid = fork();
    if (pid < 0)
        system_error("fork");
    if (pid == 0) {
        close(fds[0]);
        for (uint64_t i = 0; i < blocks; ++i) {
            memcpy(block, &i, sizeof(i));
            write_all(fds[1], block, sizeof(block));
        }
        _exit(0);
    }
    close(fds[1]);
    uint64_t hash = fnv_basis, bytes = 0;
    size_t n;
    while ((n = read_some(fds[0], buffer, sizeof(buffer))) != 0) {
        hash = fnv1a(hash, buffer, n);
        bytes += n;
    }
    close(fds[0]);
    wait_child(pid, 0);
    double ms = elapsed_ms(start);
    uint64_t expected = fnv_basis;
    for (uint64_t i = 0; i < blocks; ++i) {
        memcpy(block, &i, sizeof(i));
        expected = fnv1a(expected, block, sizeof(block));
    }
    if (bytes != blocks * block_size || hash != expected)
        fail("pipe length or checksum mismatch");
    printf("pipe_ms=%.6f pipe_mbs=%.6f checksum=%016" PRIx64 "\n", ms, mib * 1000.0 / ms, hash);
}

static void watch(int ep, int fd) {
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) < 0)
        system_error("epoll_ctl");
}

static void wait_readable(int ep, int fd) {
    struct epoll_event event;
    int n;
    do {
        n = epoll_pwait(ep, &event, 1, 30000, NULL);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        system_error("epoll_pwait");
    if (n != 1 || event.data.fd != fd || !(event.events & EPOLLIN))
        fail("missing epoll readiness");
}

static void socket_phase(unsigned rounds) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
        system_error("socketpair");
    int ready = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (ready < 0)
        system_error("eventfd");
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0)
        system_error("epoll_create1");
    watch(ep, ready);
    watch(ep, pair[0]);
    pid_t pid = fork();
    if (pid < 0)
        system_error("fork");
    if (pid == 0) {
        close(pair[0]);
        close(ep);
        uint64_t value = 1;
        write_all(ready, &value, sizeof(value));
        close(ready);
        for (unsigned i = 0; i < rounds; ++i) {
            read_all(pair[1], &value, sizeof(value));
            value = ~value;
            write_all(pair[1], &value, sizeof(value));
        }
        _exit(0);
    }
    close(pair[1]);
    wait_readable(ep, ready);
    uint64_t value;
    read_all(ready, &value, sizeof(value));
    if (value != 1)
        fail("unexpected eventfd count");
    close(ready);

    uint64_t hash = fnv_basis;
    uint64_t start = now_ns();
    for (unsigned i = 0; i < rounds; ++i) {
        uint64_t request = UINT64_C(0x0123456789abcdef) + i;
        write_all(pair[0], &request, sizeof(request));
        wait_readable(ep, pair[0]);
        read_all(pair[0], &value, sizeof(value));
        if (value != ~request)
            fail("socket reply mismatch");
        hash = fnv1a(hash, &value, sizeof(value));
    }
    double ms = elapsed_ms(start);
    close(pair[0]);
    close(ep);
    wait_child(pid, 0);
    printf("epoll_ms=%.6f epoll_kops=%.6f checksum=%016" PRIx64 "\n", ms, rounds / ms, hash);
}

static void exec_phase(unsigned iters) {
    uint64_t start = now_ns();
    for (unsigned i = 0; i < iters; ++i) {
        char token[32], expected[40], actual[40];
        snprintf(token, sizeof(token), "craft64-%u", i);
        int length = snprintf(expected, sizeof(expected), "ECHO:%s\n", token);
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) < 0)
            system_error("pipe2");
        pid_t pid = fork();
        if (pid < 0)
            system_error("fork");
        if (pid == 0) {
            close(fds[0]);
            if (dup3(fds[1], STDOUT_FILENO, 0) < 0)
                system_error("dup3");
            close(fds[1]);
            char *args[] = {"/proc/self/exe", "--child-echo", token, NULL};
            execve(args[0], args, environ);
            system_error("execve");
        }
        close(fds[1]);
        size_t used = 0;
        while (used < sizeof(actual)) {
            size_t n = read_some(fds[0], actual + used, sizeof(actual) - used);
            if (!n)
                break;
            used += n;
        }
        close(fds[0]);
        wait_child(pid, 42);
        if (used != (size_t)length || memcmp(actual, expected, used))
            fail("exec stdout mismatch");
    }
    double ms = elapsed_ms(start);
    printf("exec_ms=%.6f exec_ops=%.6f count=%u\n", ms, iters * 1000.0 / ms, iters);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--child-echo") == 0) {
        if (printf("ECHO:%s\n", argv[2]) < 0 || fflush(stdout))
            system_error("echo");
        return 42;
    }
    if (argc > 4)
        fail("usage: ipc [pipe_mb [sock_iters [exec_iters]]]");
    unsigned mib = argc > 1 ? argument(argv[1]) : 8;
    unsigned rounds = argc > 2 ? argument(argv[2]) : 4000;
    unsigned iters = argc > 3 ? argument(argv[3]) : 10;
    setvbuf(stdout, NULL, _IOLBF, 0);
    pipe_phase(mib);
    socket_phase(rounds);
    exec_phase(iters);
    return 0;
}
