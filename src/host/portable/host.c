#define _POSIX_C_SOURCE 200809L
#include "host/linux/host.h"
#include <sys/resource.h>
#include <unistd.h>
#ifdef __linux__
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#endif
#ifndef __linux__
#include <errno.h>
#include <fcntl.h>
#include <time.h>

c64_host_caps c64_host_capabilities(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (c64_host_caps){.available_cpus =
                               n > 0 && (unsigned long)n <= UINT32_MAX ? (uint32_t)n : 1};
}

int64_t c64_host_entropy(uint8_t *data, size_t size, unsigned flags) {
    const char *path = flags & C64_RANDOM_STRONG ? "/dev/random" : "/dev/urandom";
    int fd = open(path, O_RDONLY | O_CLOEXEC | (flags & C64_RANDOM_NONBLOCK ? O_NONBLOCK : 0));
    if (fd < 0)
        return -1;
    ssize_t n;
    do
        n = read(fd, data, size);
    while (n < 0 && errno == EINTR);
    int error = errno;
    close(fd);
    errno = error;
    return n;
}

bool c64_host_time(unsigned id, int64_t *seconds, uint32_t *nanoseconds) {
    struct timespec ts;
    if (id > 1 || clock_gettime(id ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts) < 0)
        return false;
    *seconds = ts.tv_sec;
    *nanoseconds = (uint32_t)ts.tv_nsec;
    return true;
}
#endif

#ifdef __linux__
static bool linux_mem_available(uint64_t *bytes) {
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    const char *p = strstr(buf, "MemAvailable:");
    if (!p)
        return false;
    p += 13;
    char *end = nullptr;
    unsigned long long kb = strtoull(p, &end, 10);
    if (end == p)
        return false;
    *bytes = (uint64_t)kb * 1024u;
    return true;
}
#endif

/* An eagerly backed request must fit the host address space and physical
   backing. The allocator can still report pressure after this admission check. */
bool c64_host_memory_fits(uint64_t bytes) {
    if (bytes > SIZE_MAX)
        return false;
#ifdef RLIMIT_AS
    struct rlimit limit;
    if (getrlimit(RLIMIT_AS, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY &&
        bytes > limit.rlim_cur)
        return false;
#endif
#ifdef __linux__
    uint64_t avail = 0;
    if (linux_mem_available(&avail))
        return bytes <= avail;
#endif
#if defined(_SC_AVPHYS_PAGES) || defined(_SC_PHYS_PAGES)
#ifdef _SC_AVPHYS_PAGES
    long pages = sysconf(_SC_AVPHYS_PAGES);
#else
    long pages = sysconf(_SC_PHYS_PAGES);
#endif
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages >= 0 && page_size > 0) {
        uint64_t unit = (uint64_t)page_size;
        return bytes / unit + (bytes % unit != 0) <= (uint64_t)pages;
    }
#endif
    return true;
}
