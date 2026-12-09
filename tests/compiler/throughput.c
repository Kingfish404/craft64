#define _POSIX_C_SOURCE 200809L
#include "compiler/compiler.h"
#include "base/digest.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { JOBS = 64, REPEATS = 5 };
static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static bool wave(c64_pool *pool, c64_digest *digest) {
    c64_frozen r = {
        .profile = c64_profile_default(),
        .key = {
            .abi = C64_NATIVE_ABI, .mapping_epoch = 1, .generation = 1, .flags = C64_CHAIN, .count = 64}};
    if (c64_profile_identity(&r.profile, &r.key.profile) != C64_OK)
        return false;
    c64_ticket *tickets[JOBS] = {0};
    bool ok = true;
    for (unsigned i = 0; i < JOBS && ok; ++i) {
        r.key.pc.value = 0x10000 + i * 4096;
        for (unsigned k = 0; k < r.key.count; ++k)
            r.key.source[k] = 0x91000000u | (1 + i) << 10 | (k % 31) << 5 | ((k + 1) % 31);
        ok = c64_submit(pool, &r, C64_P0, &tickets[i]) == C64_OK;
    }
    c64_sha256 hash;
    c64_sha256_init(&hash);
    for (unsigned i = 0; i < JOBS; ++i) {
        const c64_artifact *a;
        if (ok)
            ok = c64_ticket_wait(tickets[i], -1, &a) == C64_OK &&
                 c64_sha256_update(&hash, (c64_byte_span){a->digest.bytes, 32}) == C64_OK;
        c64_ticket_release(tickets[i]);
    }
    c64_sha256_final(&hash, digest);
    return ok;
}
int main(void) {
    unsigned sizes[] = {1, 2, 8};
    c64_pool *pools[3];
    c64_digest expected, result;
    uint64_t times[3][REPEATS];
    for (unsigned i = 0; i < 3; ++i) {
        c64_run_config cfg = c64_run_config_default();
        cfg.compiler_workers = sizes[i];
        if (c64_pool_open(&cfg, &pools[i]) != C64_OK || !wave(pools[i], &result))
            return 1;
        if (!i)
            expected = result;
        if (memcmp(expected.bytes, result.bytes, 32))
            return 1;
    }
    for (unsigned round = 0; round < REPEATS; ++round)
        for (unsigned k = 0; k < 3; ++k) {
            unsigned i = (k + round) % 3;
            uint64_t start = now();
            if (!wave(pools[i], &result) || memcmp(expected.bytes, result.bytes, 32))
                return 1;
            times[i][round] = now() - start;
        }
    char hex[65];
    c64_digest_hex(&expected, hex);
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = 1; j < REPEATS; ++j)
            for (unsigned k = j; k && times[i][k] < times[i][k - 1]; --k) {
                uint64_t t = times[i][k];
                times[i][k] = times[i][k - 1];
                times[i][k - 1] = t;
            }
        printf("workers=%u requests=%u median_ns=%" PRIu64 " artifacts_per_second=%.1f digest=%s\n",
               sizes[i], JOBS, times[i][REPEATS / 2], 1e9 * (double)JOBS / (double)times[i][REPEATS / 2],
               hex);
        c64_pool_close(pools[i]);
    }
    return 0;
}
