#ifndef C64_FORMAL_FIXTURE_H
#define C64_FORMAL_FIXTURE_H

#include "compile/artifact/artifact.h"
#include "compile/target/rv64/target.h"

/* One guest ADD, one host return path and its mandatory control point.
	This is the shortest wire shape accepted by the full validator. */
static inline void init_artifact(c64_artifact *a) {
	*a = (c64_artifact){
		.key = {.pc = {0x1000}, .mapping_epoch = 1, .generation = 1,
				.abi = C64_NATIVE_ABI, .count = 1, .source = {0x91000400}},
		.word_count = 1,
		.words = {rv_i(RV_LOAD, R_RA, 3, R_SP, 0)},
		.deopt_count = 1,
		.deopts = {{.reason = C64_DEOPT_CONTROL, .frontier = C64_AFTER_INSTRUCTION,
					.resume = C64_RESUME_DISPATCH}}
	};
}

#endif
