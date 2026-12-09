#include "oracle.h"
#include "aarch64/decode.h"
#include "aarch64/helpers.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 5 || argc > 6)
        return 2;
    FILE *manifest = fopen(argv[1], "r"), *assembled = fopen(argv[2], "rb");
    if (!manifest || !assembled) {
        perror("oracle input");
        return 2;
    }
    unsigned counts[3] = {0}, failures = 0, pair_cases = 0;
    bool helpers[C64_HELPER_COUNT] = {false};
    oracle_case test;
    int result;
    c64_guest_profile profile = c64_profile_default();
    while ((result = oracle_next(manifest, assembled, &test)) > 0) {
        if (argc == 6 && strcmp(test.name, argv[5]))
            continue;
        bool pass;
        if (test.layer == 0) {
            c64_decoded decoded;
            c64_decode_status status =
                c64_decode((c64_guest_pc){ORACLE_ENTRY}, test.words[0], &profile, &decoded);
            pass = test.count == 1 &&
                   (test.opcode ? status == C64_DECODED && (unsigned)decoded.info->opcode == test.opcode
                                : status == C64_DECODE_UNALLOCATED);
        } else {
            oracle_image image;
            observation actual, expected;
            char digest[65];
            pass = oracle_initial(&test, &image) && oracle_observe(&image, &actual) &&
                   oracle_replay(argv[3], argv[4], &image, &expected) &&
                   oracle_pair_frontier(&test, &image, &expected) &&
                   oracle_compare(test.name, &actual, &expected) && oracle_digest(&expected, digest) &&
                   !strcmp(test.digest, digest);
            if (!strcmp(test.name, "program.faulted-vector") ||
                !strcmp(test.name, "edge.stp-second-fault"))
                ++pair_cases;
            if (pass)
                for (unsigned n = 0; n < test.count; ++n) {
                    c64_helper h;
                    if (c64_helper_classify(test.words[n], &h))
                        helpers[h.id] = true;
                }
        }
        if (!pass) {
            fprintf(stderr, "failed %s; replay with make oracle CASE=%s\n", test.name, test.name);
            ++failures;
        }
        ++counts[test.layer];
    }
    fclose(manifest);
    fclose(assembled);
    unsigned covered = 0;
    for (unsigned i = 0; i < C64_HELPER_COUNT; ++i)
        covered += helpers[i] ? 1u : 0u;
    printf("D0 %u assembled decode cases, D1 %u and D2 %u QEMU comparisons, %u failures; "
           "%u/%u helper registry entries in matched programs\n",
           counts[0], counts[1], counts[2], failures, covered, (unsigned)C64_HELPER_COUNT);
    if (pair_cases)
        printf("%u exact observations, %u specified pair-fault commit frontiers\n",
               counts[1] + counts[2] - pair_cases, pair_cases);
    return result < 0 || failures || !(counts[0] + counts[1] + counts[2]) ||
           (argc == 5 && (!(counts[0] && counts[1] && counts[2]) || covered != C64_HELPER_COUNT));
}
