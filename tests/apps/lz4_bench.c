#include "lz4.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CORPUS_BYTES = 4 * 1024 * 1024, ITERATIONS = 24 };

static void fill_corpus(uint8_t *buf, size_t size) {
    static const char phrase[] =
        "craft64 deterministic lz4 steady-state corpus block with structured text and tables ";
    size_t plen = sizeof(phrase) - 1;
    uint32_t state = 0x2468ace1u;
    for (size_t i = 0; i < size; ++i) {
        if ((i & 63u) < 48u) {
            buf[i] = (uint8_t)phrase[i % plen];
        } else {
            state = state * 1664525u + 1013904223u;
            buf[i] = (uint8_t)(state >> 24);
        }
    }
}

int main(void) {
    int bound = LZ4_compressBound(CORPUS_BYTES);
    uint8_t *src = malloc(CORPUS_BYTES);
    uint8_t *dst = malloc((size_t)bound);
    uint8_t *out = malloc(CORPUS_BYTES);
    if (!src || !dst || !out)
        return 1;
    fill_corpus(src, CORPUS_BYTES);
    uint64_t fnv = UINT64_C(14695981039346656037);
    uint64_t total_compressed = 0;
    for (int iter = 0; iter < ITERATIONS; ++iter) {
        src[iter * 4096] ^= (uint8_t)(iter + 1);
        int csize = LZ4_compress_default((const char *)src, (char *)dst, CORPUS_BYTES, bound);
        if (csize <= 0)
            return 2;
        int dsize = LZ4_decompress_safe((const char *)dst, (char *)out, csize, CORPUS_BYTES);
        if (dsize != CORPUS_BYTES || memcmp(src, out, CORPUS_BYTES) != 0)
            return 3;
        total_compressed += (uint64_t)csize;
        for (int i = 0; i < csize; i += 257) {
            fnv ^= dst[i];
            fnv *= UINT64_C(1099511628211);
        }
    }
    printf("lz4_bench iterations=%d bytes=%" PRIu64 " fnv=%016" PRIx64 "\n", ITERATIONS,
           total_compressed, fnv);
    free(out);
    free(dst);
    free(src);
    return 0;
}
