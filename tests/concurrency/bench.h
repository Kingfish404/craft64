#ifndef CRAFT64_CONCURRENCY_BENCH_H
#define CRAFT64_CONCURRENCY_BENCH_H

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static void fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    exit(EXIT_FAILURE);
}

static void system_error(const char *operation) {
    perror(operation);
    exit(EXIT_FAILURE);
}

static unsigned argument(const char *s) {
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (*s < '0' || *s > '9' || *end || errno || !n || n > UINT32_MAX)
        fail("arguments must be positive 32-bit decimal integers");
    return (unsigned)n;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        system_error("clock_gettime");
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static double elapsed_ms(uint64_t start) {
    return (double)(now_ns() - start) / 1e6;
}

#endif
