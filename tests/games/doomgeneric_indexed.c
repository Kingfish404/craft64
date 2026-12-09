#include <doomgeneric.h>
#include "wall.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint8_t *I_VideoBuffer;

static unsigned frame_limit;
static unsigned frames;
static bool dump_frames;
static uint32_t ticks;
static uint64_t fnv = UINT64_C(14695981039346656037);
static uint64_t t_start;

/* Clear the initial display buffer so the opening melt starts deterministically. */
void __real_I_InitGraphics(void);
void __wrap_I_InitGraphics(void);
void __wrap_I_InitGraphics(void) {
    __real_I_InitGraphics();
    memset(I_VideoBuffer, 0, DOOMGENERIC_RESX * DOOMGENERIC_RESY);
}

void DG_Init(void) {}
void DG_SetWindowTitle(const char *title) { (void)title; }
int DG_GetKey(int *pressed, unsigned char *key) {
    (void)pressed;
    (void)key;
    return 0;
}
void DG_SleepMs(uint32_t ms) { ticks += ms; }
uint32_t DG_GetTicksMs(void) { return ticks += 29; }

void DG_DrawFrame(void) {
    static_assert(sizeof(pixel_t) == 1);
    const size_t size = DOOMGENERIC_RESX * DOOMGENERIC_RESY;
    if (dump_frames && frames == 0)
        puts("DOOM-FRAMES-BEGIN");
    for (size_t i = 0; i < size; ++i) {
        fnv ^= DG_ScreenBuffer[i];
        fnv *= UINT64_C(1099511628211);
    }
    if (dump_frames && fwrite(DG_ScreenBuffer, 1, size, stdout) != size)
        exit(EXIT_FAILURE);
    if (++frames == frame_limit) {
        uint64_t elapsed = wall_ns() - t_start;
        printf("\nDOOM-FRAMES-END %u %016" PRIx64 "\n", frames, fnv);
        printf("timing fps=%.3f\n", per_second(frames, elapsed));
        exit(fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
}

int main(int argc, char **argv) {
    dump_frames = argc == 3 && strcmp(argv[2], "--dump-frames") == 0;
    if ((argc != 2 && !dump_frames) || argv[1][0] == '-')
        return 2;
    char *end = nullptr;
    unsigned long count = strtoul(argv[1], &end, 10);
    if (!count || count > UINT32_MAX || *end != '\0')
        return 2;
    frame_limit = (unsigned)count;
    char *args[] = {"doom", "-iwad", "freedoom1.wad", "-timedemo", "demo1", "-nosound",
                    "-config", "headless.cfg", "-extraconfig", "headless-extra.cfg", nullptr};
    t_start = wall_ns();
    doomgeneric_Create((int)(sizeof(args) / sizeof(*args)) - 1, args);
    for (;;)
        doomgeneric_Tick();
}
