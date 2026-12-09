#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static thread_local volatile unsigned tls_value = 41;

int main(void) {
    static const char expected[] = "craft64 rootfs probe\n";
    struct stat st;
    int fd = open("/probe.txt", O_RDONLY);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != sizeof(expected) - 1)
        return 1;
    char data[sizeof(expected)] = {0};
    if (read(fd, data, sizeof(data)) != sizeof(expected) - 1 || strcmp(data, expected) ||
        read(fd, data, 1) != 0)
        return 2;
    void *page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    if (page == MAP_FAILED || memcmp(page, expected, sizeof(expected) - 1) ||
        mprotect(page, 4096, PROT_READ | PROT_WRITE) || munmap(page, 4096) || close(fd))
        return 3;
    if (open("/craft64-no-such-fixture", O_RDONLY) != -1 || errno != ENOENT)
        return 4;
    struct timespec time;
    uint64_t random;
    if (clock_gettime(CLOCK_MONOTONIC, &time) || time.tv_nsec < 0 || time.tv_nsec >= 1000000000 ||
        getrandom(&random, sizeof(random), 0) != sizeof(random) || ++tls_value != 42)
        return 5;
    unsigned char *memory = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *dest = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED || dest == MAP_FAILED)
        return 6;
    memory[4095] = 42;
    memory = mremap(memory, 4096, 8192, MREMAP_MAYMOVE | MREMAP_FIXED, dest);
    if (memory != dest || memory[4095] != 42 || memory[4096] ||
        madvise(memory, 8192, MADV_DONTNEED) || memory[4095] || munmap(memory, 8192))
        return 7;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) || write(pipefd[1], expected, 4) != 4 ||
        read(pipefd[0], data, 4) != 4 || memcmp(data, expected, 4) || close(pipefd[0]) || close(pipefd[1]))
        return 8;
    struct iovec out[] = {{"abi ", 4}, {"ok\n", 3}};
    struct iovec err[] = {{"abi ", 4}, {"stderr\n", 7}};
    return writev(1, out, 2) != 7 || writev(2, err, 2) != 11;
}
