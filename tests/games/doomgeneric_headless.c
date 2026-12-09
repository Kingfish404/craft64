#include <doomgeneric.h>
#include "base/digest.h"
#include "wall.h"
#include <string.h>

// These int counters are exported by the engine's play loop.
extern int gameepisode, gamemap, leveltime;
static unsigned frames, changed, min_colors = 16;
static int last_tic;
static bool recording;
static uint32_t virtual_ms = 1;
static uint32_t rgba[DOOMGENERIC_RESX * DOOMGENERIC_RESY];
static c64_sha256 rolling;
static c64_digest final_frame;
static uint64_t verify_ns;

void DG_Init(void) {}
void DG_SetWindowTitle(const char *title) { (void)title; }
int DG_GetKey(int *pressed, unsigned char *key) {
    (void)pressed;
    (void)key;
    return 0;  // DEMO1 supplies the original player's commands.
}
uint32_t DG_GetTicksMs(void) { return virtual_ms; }
void DG_SleepMs(uint32_t ms) { virtual_ms += ms; }

// Sample the central 3D view, away from the status bar and screen border.
static unsigned viewport_colors(void) {
    uint32_t seen[16];
    unsigned count = 0;
    for (unsigned y = 40; y < 128; y += 4) {
        for (unsigned x = 64; x < 256; x += 4) {
            uint32_t pixel = rgba[y * DOOMGENERIC_RESX + x];
            unsigned i = 0;
            while (i < count && seen[i] != pixel) ++i;
            if (i == count) {
                seen[count++] = pixel;
                if (count == 16) return count;
            }
        }
    }
    return count;
}

void DG_DrawFrame(void) {
    if (!recording) return;
    if (gameepisode != 1 || gamemap != 6 || leveltime != last_tic + 1) {
        fprintf(stderr, "unexpected E%dM%d tic %d after %d\n", gameepisode, gamemap, leveltime, last_tic);
        exit(1);
    }
    last_tic = leveltime;
    // Upstream supplies 0x00RRGGBB; the byte stream is R,G,B,255 on both LE targets.
    for (size_t i = 0; i < sizeof(rgba) / sizeof(*rgba); ++i) {
        uint32_t rgb = DG_ScreenBuffer[i];
        rgba[i] = UINT32_C(0xff000000) | ((rgb & 255u) << 16) | (rgb & 0xff00u) | (rgb >> 16);
    }
    uint64_t start = wall_ns();
    unsigned colors = viewport_colors();
    if (colors < min_colors) min_colors = colors;
    c64_digest digest;
    if (c64_sha256_bytes((c64_byte_span){(const uint8_t *)rgba, sizeof(rgba)}, &digest) != C64_OK ||
        c64_sha256_update(&rolling, (c64_byte_span){digest.bytes, sizeof(digest.bytes)}) != C64_OK)
        exit(1);
    if (frames && memcmp(final_frame.bytes, digest.bytes, sizeof(digest.bytes)) != 0) ++changed;
    final_frame = digest;
    ++frames;
    verify_ns += wall_ns() - start;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char *end;
    long count = strtol(argv[1], &end, 10);
    if (*end || count < 2 || count > 7000) return 2;
    char *args[] = {"doom", "-iwad", "freedoom1.wad", "-timedemo", "demo1", "-nosound",
                    "-config", "headless.cfg", "-extraconfig", "headless-extra.cfg", nullptr};
    doomgeneric_Create((int)(sizeof(args) / sizeof(*args)) - 1, args);
    // Creation renders the initial melt transition. Start at its next complete level tic.
    last_tic = leveltime;
    if (last_tic != 2) { fprintf(stderr, "initial level tic %d\n", last_tic); return 1; }
    recording = true;
    c64_sha256_init(&rolling);
    uint64_t start = wall_ns();
    for (long i = 0; i < count; ++i) {
        virtual_ms += 29;
        doomgeneric_Tick();
    }
    uint64_t elapsed = wall_ns() - start;
    if (frames != (unsigned)count || min_colors < 4 || changed < frames / 2 || elapsed <= verify_ns) {
        fprintf(stderr, "DOOM validation failed: %u frames, %u changes, %u viewport colors\n",
                frames, changed, min_colors);
        return 1;
    }
    c64_digest stream;
    char stream_hex[65], final_hex[65];
    c64_sha256_final(&rolling, &stream);
    c64_digest_hex(&stream, stream_hex);
    c64_digest_hex(&final_frame, final_hex);
    printf("DOOM E1M6 frames=%u tics=3..%d rgba=320x200 changed=%u min_colors=%u rolling=%s final=%s\n",
           frames, last_tic, changed, min_colors, stream_hex, final_hex);
    printf("timing verified_fps=%.3f render_fps=%.3f\n",
           per_second(frames, elapsed), per_second(frames, elapsed - verify_ns));
    return 0;
}
