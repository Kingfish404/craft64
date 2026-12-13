#ifndef C64_COMPILER_REQUEST_H
#define C64_COMPILER_REQUEST_H
#include "artifact/artifact.h"

/* Immutable input to the compiler. Only the executor owns live VM and JIT state. */
typedef struct {
	c64_block_key key;
	c64_guest_profile profile;
	uint16_t libc_thunk;
	bool libc_thunk_mops;
	bool unguarded;
	bool static_code;
} c64_frozen;

c64_status c64_jit_compile(const c64_frozen *request, c64_artifact *out, c64_guest_pc successors[2],
							unsigned *count);
#endif
