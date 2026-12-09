#define _POSIX_C_SOURCE 200809L
#include "linux/calls.h"
#include "executor/executor.h"
#include "base/endian.h"
#include "host/linux/host.h"
#include "vm/vm.h"
#include <errno.h>
#include <stdlib.h>
#include <time.h>

static int sample(c64_process *p, unsigned id, uint8_t data[16], bool microseconds) {
    int64_t sec;
    uint32_t ns;
    if (p->services.clock) {
        if (!p->services.clock(p->services.opaque, id, &sec, &ns))
            return -C64_EIO;
    } else {
        if (!c64_host_time(id, &sec, &ns))
            return -C64_EIO;
        if (id == 1) {
            if (!p->started || sec < p->started_sec)
                return -C64_EIO;
            sec -= p->started_sec;
            if (ns < p->started_nsec) {
                --sec;
                ns += 1000000000u;
            }
            ns -= p->started_nsec;
        }
    }
    if (ns >= 1000000000u)
        return -C64_EINVAL;
    c64_store_le64(data, (uint64_t)sec);
    c64_store_le64(data + 8, microseconds ? ns / 1000 : ns);
    return 0;
}

int64_t c64_clock_gettime(c64_process *p, const uint64_t a[6]) {
    if (a[0] > 1)
        return -C64_EINVAL;
    uint8_t time[16];
    int err = sample(p, (unsigned)a[0], time, false);
    return err ? err : c64_copyout(p, a[1], time, sizeof(time));
}

int64_t c64_clock_getres(c64_process *p, const uint64_t a[6]) {
    if (a[0] > 1)
        return -C64_EINVAL;
    const uint8_t res[16] = {[8] = 1};
    return a[1] ? c64_copyout(p, a[1], res, sizeof(res)) : 0;
}

int64_t c64_gettimeofday(c64_process *p, const uint64_t a[6]) {
    const uint8_t zone[8] = {0};
    if (a[1] && c64_exec_probe(p->vm, a[1], 8, C64_ACCESS_WRITE, 1, nullptr) != C64_OK)
        return -C64_EFAULT;
    if (a[0]) {
        uint8_t time[16];
        int err = sample(p, 0, time, true);
        if (err)
            return err;
        if (c64_copyout(p, a[0], time, 16))
            return -C64_EFAULT;
    }
    return a[1] ? c64_copyout(p, a[1], zone, sizeof(zone)) : 0;
}

int64_t c64_nanosleep(c64_process *p, const uint64_t a[6]) {
    uint8_t data[16];
    if (c64_exec_read(p->vm, a[0], data, 16, nullptr) != C64_OK)
        return -C64_EFAULT;
    uint64_t sec = c64_load_le64(data), ns = c64_load_le64(data + 8);
    if (sec > 1 || (sec == 1 && ns) || ns >= 1000000000)
        return -C64_EINVAL;
    struct timespec req = {(time_t)sec, (long)ns}, rem;
    if (!nanosleep(&req, &rem))
        return 0;
    int error = errno;
    if (error == EINTR && a[1]) {
        c64_store_le64(data, (uint64_t)rem.tv_sec);
        c64_store_le64(data + 8, (uint64_t)rem.tv_nsec);
        if (c64_copyout(p, a[1], data, sizeof(data)))
            return -C64_EFAULT;
    }
    return -c64_guest_errno(error);
}

int64_t c64_clock_nanosleep(c64_process *p, const uint64_t a[6]) {
    if (a[0] > 1 || a[1])
        return -C64_EINVAL;
    return c64_nanosleep(p, (uint64_t[6]){a[2], a[3]});
}

static int64_t random_read(c64_process *p, uint8_t *data, size_t size, unsigned flags) {
    if (p->services.entropy)
        return p->services.entropy(p->services.opaque, data, size) ? (int64_t)size : -C64_EIO;
    if (!p->services.replay_entropy) {
        int64_t n = c64_host_entropy(data, size, flags);
        return n < 0 ? -c64_guest_errno(errno) : n;
    }
    for (size_t i = 0; i < size; ++i) {
        p->random ^= p->random << 13;
        p->random ^= p->random >> 7;
        p->random ^= p->random << 17;
        data[i] = (uint8_t)p->random;
    }
    return (int64_t)size;
}

bool c64_random_bytes(c64_process *p, uint8_t *data, size_t size) {
    while (size) {
        int64_t n = random_read(p, data, size, 0);
        if (n <= 0)
            return false;
        data += n;
        size -= (size_t)n;
    }
    return true;
}

int64_t c64_getrandom(c64_process *p, const uint64_t a[6]) {
    if (a[1] > C64_IO_LIMIT || a[2] > 7 || (a[2] & 6) == 6)
        return -C64_EINVAL;
    size_t size = (size_t)a[1];
    if (!size)
        return 0;
    if (c64_exec_probe(p->vm, a[0], size, C64_ACCESS_WRITE, 1, nullptr) != C64_OK)
        return -C64_EFAULT;
    uint8_t *buf = malloc(size);
    if (!buf)
        return -C64_ENOMEM;
    int64_t result = random_read(p, buf, size, (unsigned)a[2]);
    if (result > 0 && c64_exec_write(p->vm, a[0], buf, (size_t)result, nullptr) != C64_OK)
        result = -C64_EFAULT;
    free(buf);
    return result;
}
