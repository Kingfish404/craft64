#ifndef C64_CONTEXT_H
#define C64_CONTEXT_H

#include "craft64/types.h"

#define C64_CONTEXT_WIRE_SIZE 856u
#define C64_CONTEXT_VERSION 2u

typedef struct { uint64_t lo, hi; } c64_vector128;

/* NZCV occupies bits 31..28, as in the architectural status register. */
typedef struct {
	alignas(64) uint64_t x[31];
	uint64_t sp;
	c64_guest_pc pc;
	uint32_t nzcv;
	alignas(16) c64_vector128 v[32];
	uint32_t fpcr;
	uint32_t fpsr;
	uint64_t tpidr_el0;
	uint64_t pending_signals;
	uint64_t exclusive_address;
	uint64_t fp_mode_epoch;
	uint64_t invalidation_epoch;
	uint64_t tpidrro_el0;
} c64_guest_context;

static_assert(alignof(c64_guest_context) == 64);
static_assert(sizeof(c64_guest_context) == 896);
static_assert(sizeof(c64_vector128) == 16 && offsetof(c64_vector128, hi) == 8);
static_assert(offsetof(c64_guest_context, x) == 0);
static_assert(offsetof(c64_guest_context, sp) == 248);
static_assert(offsetof(c64_guest_context, pc) == 256);
static_assert(offsetof(c64_guest_context, nzcv) == 264);
static_assert(offsetof(c64_guest_context, v) == 272);
static_assert(offsetof(c64_guest_context, fpcr) == 784);
static_assert(offsetof(c64_guest_context, fpsr) == 788);
static_assert(offsetof(c64_guest_context, tpidr_el0) == 792);
static_assert(offsetof(c64_guest_context, pending_signals) == 800);
static_assert(offsetof(c64_guest_context, exclusive_address) == 808);
static_assert(offsetof(c64_guest_context, fp_mode_epoch) == 816);
static_assert(offsetof(c64_guest_context, invalidation_epoch) == 824);
static_assert(offsetof(c64_guest_context, tpidrro_el0) == 832);

[[nodiscard]] c64_status c64_context_init(c64_guest_context *context, c64_guest_pc pc);
[[nodiscard]] c64_status c64_context_validate(const c64_guest_context *context);
/* Versioned little-endian record. Decode commits to out only after validation. */
[[nodiscard]] c64_status c64_context_encode(const c64_guest_context *context,
											uint8_t *out, size_t capacity);
[[nodiscard]] c64_status c64_context_decode(c64_byte_span record, c64_guest_context *out);

#endif
