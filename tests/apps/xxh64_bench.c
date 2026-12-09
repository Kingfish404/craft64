#define XXH_INLINE_ALL
#include "xxhash.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { BUFFER_BYTES = 4 * 1024 * 1024, CHAINS = 128 };

int main(void) {
    uint8_t *buf = malloc(BUFFER_BYTES);
    if (!buf)
        return 1;
    uint64_t state = UINT64_C(0x9e3779b97f4a7c15);
    for (size_t i = 0; i < BUFFER_BYTES; ++i) {
        state = state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        buf[i] = (uint8_t)(state >> 56);
    }
    XXH64_hash_t seed = UINT64_C(0x0123456789abcdef);
    for (int i = 0; i < CHAINS; ++i) {
        buf[(size_t)i * 1021u] ^= (uint8_t)(seed & 0xffu);
        seed = XXH64(buf, BUFFER_BYTES, seed);
    }
    printf("%016" PRIx64 "\n", (uint64_t)seed);
    free(buf);
    return 0;
}
