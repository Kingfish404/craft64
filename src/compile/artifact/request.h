#ifndef C64_ARTIFACT_REQUEST_H
#define C64_ARTIFACT_REQUEST_H

#include "compile/artifact/artifact.h"

/* Immutable input to the compiler pipeline. Only runtime owns live VM and JIT state. */
typedef struct {
	c64_block_key key;
	c64_guest_profile profile;
	uint16_t libc_thunk;
	bool libc_thunk_mops;
	bool unguarded;
	bool static_code;
} c64_frozen;

#endif
