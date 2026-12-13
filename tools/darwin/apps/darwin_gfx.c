#include <stdint.h>

static inline uint64_t bsd_call(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
								uint64_t a3, uint64_t a4, uint64_t a5) {
	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;
	register uint64_t x5 __asm__("x5") = a5;
	register uint64_t x16 __asm__("x16") = nr;
	__asm__ volatile("svc #0x80\n"
		: "+r"(x0)
		: "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
		: "cc", "memory");
	return x0;
}

static inline uint64_t darwin_present(const void *rgba, uint32_t w, uint32_t h) {
	register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)rgba;
	register uint64_t x1 __asm__("x1") = w;
	register uint64_t x2 __asm__("x2") = h;
	register uint64_t x16 __asm__("x16") = 0x80000100ULL;
	__asm__ volatile("svc #0x80\n" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "cc", "memory");
	return x0;
}

static void write_str(const char *s) {
	uint64_t n = 0;
	while (s[n])
		++n;
	bsd_call(4, 1, (uint64_t)(uintptr_t)s, n, 0, 0, 0);
}

__attribute__((noinline))
static void render_frame(uint8_t *fb, uint32_t w, uint32_t h, uint32_t frame) {
	uint32_t phase = frame * 6u;
	uint32_t bar_w = ((frame + 1u) * (w - 40u)) / 30u;
	if (bar_w > w - 40u)
		bar_w = w - 40u;
	for (uint32_t y = 0; y < h; ++y) {
		uint32_t g_base = (y * 255u) / h;
		int32_t dy = (int32_t)y - (int32_t)(h / 2u);
		int32_t ady = dy < 0 ? -dy : dy;
		for (uint32_t x = 0; x < w; ++x) {
			uint8_t r = (uint8_t)(((x * 255u) / w + phase) & 0xffu);
			uint8_t g = (uint8_t)g_base;
			uint8_t b = (uint8_t)(90u + ((phase * 2u) & 0x7fu));
			int32_t dx = (int32_t)x - (int32_t)(w / 2u);
			int32_t adx = dx < 0 ? -dx : dx;
			if (adx + ady < 95) {
				r = 250u;
				g = 195u;
				b = 40u;
			} else if (y >= h - 28u && y < h - 12u && x >= 20u && x < 20u + bar_w) {
				r = 60u;
				g = 230u;
				b = 180u;
			}
			uint8_t *p = fb + ((uint64_t)y * w + x) * 4u;
			p[0] = r;
			p[1] = g;
			p[2] = b;
			p[3] = 255u;
		}
	}
}

void _start(void) {
	const uint32_t W = 480u, H = 320u;
	uint64_t fb_bytes = (uint64_t)W * H * 4u;
	uint64_t fb_addr = bsd_call(197, 0, fb_bytes, 3, 0x1002, (uint64_t)-1, 0);
	if (!fb_addr) {
		write_str("DARWIN_GFX_MMAP_FAIL\n");
		bsd_call(1, 2, 0, 0, 0, 0, 0);
	}
	uint8_t *fb = (uint8_t *)(uintptr_t)fb_addr;
	for (uint32_t f = 0; f < 30u; ++f) {
		render_frame(fb, W, H, f);
		if (darwin_present(fb, W, H) != 0) {
			write_str("DARWIN_GFX_PRESENT_FAIL\n");
			bsd_call(1, 3, 0, 0, 0, 0, 0);
		}
	}
	const uint8_t *center = fb + ((uint64_t)(H / 2u) * W + (W / 2u)) * 4u;
	if (center[0] != 250u || center[1] != 195u || center[2] != 40u) {
		write_str("DARWIN_GFX_PIXEL_FAIL\n");
		bsd_call(1, 4, 0, 0, 0, 0, 0);
	}
	write_str("DARWIN_ARM64E_GFX_OK frames=30 size=480x320\n");
	bsd_call(73, fb_addr, fb_bytes, 0, 0, 0, 0);
	bsd_call(1, 0, 0, 0, 0, 0, 0);
}
