#ifndef C64_ARTIFACT_REQUEST_H
#define C64_ARTIFACT_REQUEST_H

#include "compile/artifact/artifact.h"
#include "isa/aarch64/decode/decode.h"

/* Immutable input to the compiler pipeline. Only runtime owns live VM and JIT state. */
typedef struct {
	c64_block_key key;
	c64_guest_profile profile;
	const c64_decoded *predecoded;
	uint16_t libc_thunk;
	bool libc_thunk_mops;
	bool unguarded;
	bool static_code;
	bool kills_flags_known;
	bool kills_flags;
	bool baseline;
	uint8_t tier_up_mode;
	bool page2_known;
	int16_t page2_delta;
	uint8_t plt_reg_a;
	uint8_t plt_reg_b;
	bool plt_got_guarded;
	uint64_t plt_target;
	uint64_t plt_got_addr;
} c64_frozen;

#endif
