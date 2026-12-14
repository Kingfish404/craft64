#ifndef C64_HELPERS_H
#define C64_HELPERS_H
#include "isa/aarch64/decode/decode.h"
#include "craft64/context.h"

typedef enum {
#define C64_HELPER(id, ...) C64_H_##id,
#include "isa/aarch64/decode/helper_forms.def"
#undef C64_HELPER
	C64_HELPER_COUNT
} c64_helper_id;
typedef enum {
	C64_H_MEM = 1,
	C64_H_MONITOR = 2,
	C64_H_NZCV = 4,
	C64_H_FPCR = 8,
	C64_H_FPSR = 16,
	C64_H_TLS = 32,
	C64_H_ORDER = 64,
	C64_H_CACHE = 128,
	C64_H_CONFIG = 256
} c64_helper_state;
/* Bit 31 in a GPR mask denotes SP. ZR never enters the read/write sets. */
typedef struct {
	uint32_t read_gpr, write_gpr, read_vec, write_vec, read_state, write_state;
} c64_helper_effects;
typedef struct {
	c64_helper_id id;
	uint32_t word, features;
	c64_helper_effects effects;
	c64_address_mode address_mode;
	uint64_t offset;
	uint8_t rd, rn, rm, ra, size, length, shift, count, second, lane_index;
	bool load, lane, register_post;
} c64_helper;

static inline unsigned c64_transfer_register(const c64_helper *h, unsigned element) {
	return element ? (h->second + element - 1) % 32 : h->rd;
}
static inline uint32_t c64_modified_immediate(uint32_t word, unsigned size) {
	uint32_t byte = ((word >> 11) & 224) | ((word >> 5) & 31);
	return byte << (8 * ((word >> 13) & (size - 1)));
}

bool c64_helper_classify(uint32_t word, c64_helper *out);
bool c64_helper_verify(const c64_helper *helper);
const char *c64_helper_name(c64_helper_id id);
bool c64_sve_classify(c64_helper *h);

static inline uint64_t c64_gpr(const c64_guest_context *c, unsigned i) {
	return i < 31 ? c->x[i] : 0;
}
static inline void c64_set_gpr(c64_guest_context *c, unsigned i, uint64_t v) {
	if (i < 31)
		c->x[i] = v;
}
static inline uint64_t *c64_base_reg(c64_guest_context *c, unsigned i) {
	return i < 31 ? &c->x[i] : &c->sp;
}
#endif
