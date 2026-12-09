#ifndef C64_NEON_INPUTS_H
#define C64_NEON_INPUTS_H
#include <stdint.h>

#ifdef C64_NEON_ROUNDS
enum { rounds = C64_NEON_ROUNDS };
#elif defined(C64_NEON_BENCH)
enum { rounds = 1024 };
#else
enum { rounds = 1 };
#endif
enum { samples = 64, lanes = 4 };
typedef struct {
    uint32_t a[lanes], b[lanes];
    float x[lanes], y[lanes], acc[lanes];
} operands;
typedef struct {
    uint32_t integer[lanes], pair[lanes], sum[lanes], maximum[lanes];
    float product[lanes], fused[lanes];
} result;
static_assert(sizeof(result) == 96);

/* Carry all six vector results into the next kernel invocation. All generated
   floating-point values here are exactly representable, bounded integers. */
static inline uint32_t next_seed(const result *r) {
    return r->integer[0] ^ r->pair[1] ^ r->sum[0] ^ r->maximum[0] ^
           (uint32_t)(int32_t)r->product[3] ^ (uint32_t)(int32_t)r->fused[1];
}

static inline void inputs(operands *v, uint32_t seed) {
    for (unsigned j = 0; j < lanes; ++j) {
        seed = seed * 1664525u + 1013904223u;
        v->a[j] = seed;
        v->b[j] = seed ^ (0x53197abdu >> j);
        v->x[j] = (float)((int)(seed & 63) - 31);
        v->y[j] = (float)((int)((seed >> 8) & 15) - 7);
        v->acc[j] = (float)((int)((seed >> 16) & 127) - 63);
    }
}
#endif
