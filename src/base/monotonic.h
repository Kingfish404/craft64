#ifndef C64_MONOTONIC_H
#define C64_MONOTONIC_H
#include <stdint.h>
#include <time.h>

static inline uint64_t c64_monotonic_ns(void) {
	struct timespec t;
	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return 0;
	return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
#endif
