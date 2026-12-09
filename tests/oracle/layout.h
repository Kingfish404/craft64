#ifndef C64_ORACLE_LAYOUT_H
#define C64_ORACLE_LAYOUT_H
#include <stdint.h>
#include <stddef.h>

#define ORACLE_CODE UINT64_C(0x11000000)
#define ORACLE_ENTRY (ORACLE_CODE + 0x400)
#define ORACLE_DATA UINT64_C(0x22000000)
#define ORACLE_STOP UINT32_C(0xd42b4b40)
#define ORACLE_WORDS 32
enum { OBS_DONE, OBS_ILLEGAL, OBS_UNMAPPED, OBS_PROTECTION, OBS_ALIGNMENT, OBS_BREAKPOINT };
typedef struct {
    uint64_t x[31], sp, pc, tls, fault_address;
    uint32_t nzcv, fpcr, fpsr, stop;
    uint64_t v[32][2];
    uint8_t memory[8192];
} observation;
typedef struct {
    observation initial;
    uint32_t words[ORACLE_WORDS], count, zva_bytes;
} oracle_image;
static_assert(offsetof(observation, v) == 296);
static_assert(sizeof(observation) == 9000);
#endif
