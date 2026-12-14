#ifndef C64_JIT_PIPELINE_H
#define C64_JIT_PIPELINE_H

#include "isa/aarch64/decode/helpers.h"
#include "compile/artifact/request.h"

bool c64_jit_decode(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile,
					c64_decoded *d);
bool c64_jit_decode_tier(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile,
						unsigned flags, c64_decoded *d, c64_helper *h);
c64_status c64_jit_lower(const c64_frozen *r, c64_artifact *out, c64_guest_pc successors[2],
						unsigned *count, bool seal);
c64_status c64_jit_compile(const c64_frozen *request, c64_artifact *out, c64_guest_pc successors[2],
							unsigned *count);
bool c64_baseline_matches(const c64_artifact *a);

#endif
