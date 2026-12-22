#ifndef C64_RV64_H
#define C64_RV64_H
#include "compile/artifact/artifact.h"
#include "compile/artifact/request.h"
#include "compile/ir/ir.h"
#include "compile/target/rv64/target.h"

static inline bool rv_link_inline(const c64_artifact *a, c64_direct_link link) {
	return rv_link_inline_words(a->words, a->word_count, link.address, link.jump);
}

enum { RV_VALUES = 16 * C64_BLOCK_INSNS };
c64_status rv_lower(const c64_ir *u, c64_artifact *a, bool seal);
c64_status rv_lower_inplace(c64_ir *u, c64_artifact *a, bool seal);
bool rv_baseline_lower(const c64_frozen *r, c64_artifact *a, c64_guest_pc successors[2],
					unsigned *count);
bool rv_plt_fold_lower(const c64_frozen *r, c64_artifact *a, c64_guest_pc successors[2],
					unsigned *count);
c64_status rv_compile(const c64_ir *u, c64_artifact *a);
c64_status rv_trampoline_emit(c64_artifact *a, size_t *exit_offset, size_t *ras_offset,
							size_t *slow_offset);
#endif
