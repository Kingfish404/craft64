#define _POSIX_C_SOURCE 200809L
#include "oracle.h"
#include "aarch64/decode.h"
#include "base/endian.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

int oracle_next(FILE *manifest, FILE *assembled, oracle_case *test) {
    char line[2048];
    while (fgets(line, sizeof(line), manifest)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char *save = nullptr, *columns[6];
        for (size_t i = 0; i < 6; ++i) {
            columns[i] = strtok_r(i ? nullptr : line, "\t\r\n", &save);
            if (!columns[i])
                return -1;
        }
        if (strlen(columns[0]) != 2 || columns[0][0] != 'D' || columns[0][1] < '0' ||
            columns[0][1] > '2' || strlen(columns[1]) >= sizeof(test->name) ||
            strlen(columns[4]) >= sizeof(test->setup))
            return -1;
        *test = (oracle_case){.layer = (unsigned)(columns[0][1] - '0')};
        strcpy(test->name, columns[1]);
        strcpy(test->setup, columns[4]);
        char *digest = strtok_r(nullptr, "\t\r\n", &save);
        if (digest && strlen(digest) == 64)
            strcpy(test->digest, digest);
        char *end;
        unsigned long opcode = strtoul(columns[2], &end, 10);
        if (*end || opcode > C64_OPCODE_COUNT)
            return -1;
        test->opcode = (unsigned)opcode;
        for (char *word = strtok_r(columns[3], ",", &save); word;
             word = strtok_r(nullptr, ",", &save)) {
            errno = 0;
            unsigned long value = strtoul(word, &end, 16);
            uint8_t bytes[4];
            if (*end || errno || value > UINT32_MAX || test->count == ORACLE_WORDS ||
                (assembled && (fread(bytes, 1, 4, assembled) != 4 || c64_load_le32(bytes) != value))) {
                fprintf(stderr, "%s: assembled word %u differs from %s\n", test->name, test->count,
                        word);
                return -1;
            }
            test->words[test->count++] = (uint32_t)value;
        }
        return test->count ? 1 : -1;
    }
    return ferror(manifest) || (assembled && (fgetc(assembled) != EOF || ferror(assembled))) ? -1 : 0;
}
