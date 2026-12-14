#include "isa/aarch64/exec/exec.h"

static c64_helper_fn *const executors[] = {
#define C64_HELPER(id, family, mask, value, layout, regs, reads, writes) \
	[C64_H_##id] = c64_##family,
#include "isa/aarch64/decode/helper_forms.def"
#undef C64_HELPER
};
static_assert(sizeof(executors) / sizeof(*executors) == C64_HELPER_COUNT);

c64_exit_kind c64_helper_execute_verified(c64_exec_state *e, const c64_helper *h,
											c64_fault *fault) {
	return executors[h->id](e, h, fault);
}
