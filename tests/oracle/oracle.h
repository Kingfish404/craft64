#ifndef C64_ORACLE_H
#define C64_ORACLE_H
#include "layout.h"
#include "craft64/engine.h"
#include <stdio.h>

typedef struct {
    char name[96], setup[384], digest[65];
    unsigned layer, opcode;
    uint32_t words[ORACLE_WORDS], count;
} oracle_case;
int oracle_next(FILE *manifest, FILE *assembled, oracle_case *test);
bool oracle_initial(const oracle_case *test, oracle_image *image);
bool oracle_observe_mode(const oracle_image *image, observation *out, c64_engine_mode mode, unsigned *boundaries);
bool oracle_same_boundary(c64_engine *a, c64_engine *b, c64_report_view first, c64_report_view second);
bool oracle_observe(const oracle_image *image, observation *out);
bool oracle_compare(const char *name, const observation *actual, const observation *expected);
bool oracle_pair_frontier(const oracle_case *test, const oracle_image *image, observation *qemu);
bool oracle_digest(const observation *obs, char hex[static 65]);
bool oracle_replay(const char *qemu, const char *runner, const oracle_image *image, observation *out);
#endif
