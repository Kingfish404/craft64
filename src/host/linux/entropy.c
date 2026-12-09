#define _POSIX_C_SOURCE 200809L
#include "host/linux/host.h"
#ifdef __linux__
#include <errno.h>
#include <sys/random.h>
#include <time.h>

int64_t c64_host_entropy(uint8_t *data, size_t size, unsigned flags) {
    unsigned host = 0;
    if (flags & C64_RANDOM_NONBLOCK)
        host |= GRND_NONBLOCK;
    if (flags & C64_RANDOM_STRONG)
        host |= GRND_RANDOM;
#ifdef GRND_INSECURE
    if (flags & C64_RANDOM_INSECURE)
        host |= GRND_INSECURE;
#endif
    ssize_t n;
    do
        n = getrandom(data, size, host);
    while (n < 0 && errno == EINTR);
    return n;
}

bool c64_host_time(unsigned id, int64_t *seconds, uint32_t *nanoseconds) {
    struct timespec ts;
    if (id > 1 || clock_gettime(id == 1 ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts) < 0)
        return false;
    *seconds = ts.tv_sec;
    *nanoseconds = (uint32_t)ts.tv_nsec;
    return true;
}
#endif
