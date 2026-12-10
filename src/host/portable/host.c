#define _POSIX_C_SOURCE 200809L
#include "host/linux/host.h"
#include <sys/resource.h>
#include <unistd.h>
#ifdef __linux__
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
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

static uint64_t probe_memory_available(void) {
    uint64_t avail = 0;
    bool have = false;
#ifdef __linux__
    /* Prefer /proc/meminfo MemAvailable (includes reclaimable page cache;
       sysinfo() freeram+bufferram omits Linux page cache and under-reports by
       5-10x on warm systems). Opened O_CLOEXEC and closed synchronously so no
       host descriptor leaks across calls or execve. */
    if (linux_mem_available(&avail))
        have = true;
    if (!have) {
        struct sysinfo info;
        if (sysinfo(&info) == 0 && info.mem_unit) {
            uint64_t unit = info.mem_unit;
            uint64_t free_ram = (uint64_t)info.freeram + (uint64_t)info.bufferram;
            avail = free_ram <= UINT64_MAX / unit ? free_ram * unit : UINT64_MAX;
            have = true;
        }
    }
#endif
#if defined(_SC_AVPHYS_PAGES) || defined(_SC_PHYS_PAGES)
    if (!have) {
#ifdef _SC_AVPHYS_PAGES
        long pages = sysconf(_SC_AVPHYS_PAGES);
#else
        long pages = sysconf(_SC_PHYS_PAGES);
#endif
        long page_size = sysconf(_SC_PAGESIZE);
        if (pages >= 0 && page_size > 0) {
            uint64_t unit = (uint64_t)page_size;
            avail = (uint64_t)pages <= UINT64_MAX / unit ? (uint64_t)pages * unit : UINT64_MAX;
            have = true;
        }
    }
#endif
    if (!have)
        avail = UINT64_C(2) << 30;
#ifdef RLIMIT_AS
    struct rlimit limit;
    if (getrlimit(RLIMIT_AS, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY &&
        (uint64_t)limit.rlim_cur < avail)
        avail = (uint64_t)limit.rlim_cur;
#endif
    return avail;
}

/* Cached host MemAvailable query (2 s monotonic TTL) so JIT caches and
   memos can scale up for speed on roomy hosts and shed cold memory under
   pressure without per-block /proc/meminfo overhead. */
uint64_t c64_host_memory_available(void) {
    static int64_t cached_sec = -10;
    static uint64_t cached_bytes = 0;
    int64_t sec = 0;
    uint32_t ns = 0;
    bool have_time = c64_host_time(1, &sec, &ns);
    if (have_time) {
        int64_t last = __atomic_load_n(&cached_sec, __ATOMIC_RELAXED);
        uint64_t val = __atomic_load_n(&cached_bytes, __ATOMIC_RELAXED);
        if (val && sec >= last && sec - last < 2)
            return val;
    }
    uint64_t avail = probe_memory_available();
    if (have_time) {
        __atomic_store_n(&cached_bytes, avail, __ATOMIC_RELAXED);
        __atomic_store_n(&cached_sec, sec, __ATOMIC_RELAXED);
    }
    return avail;
}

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
