#ifndef GAME_WALL_H
#define GAME_WALL_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static inline uint64_t wall_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static inline double per_second(uint64_t count, uint64_t ns) {
    if (!ns) exit(1);
    return (double)count * 1e9 / (double)ns;
}

#endif
