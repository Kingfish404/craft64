#include "isa/aarch64/exec/sve/internal.h"

static c64_exit_kind sve_dispatch(c64_exec_state *e, c64_helper_id id, uint32_t w,
								c64_fault *fault, bool *ok) {
	*ok = false;
	switch (id) {
	case C64_H_SVE_INT: return c64_sve_dispatch_int(e, nullptr, w, ok);
	case C64_H_SVE_PRED: return c64_sve_dispatch_pred(e, nullptr, w, ok);
	case C64_H_SVE2_INT: return c64_sve_dispatch_sve2(e, nullptr, w, ok);
	case C64_H_SVE_FP: return c64_sve_dispatch_fp(e, nullptr, w, ok);
	case C64_H_SVE_LOAD32:
	case C64_H_SVE_LOAD:
	case C64_H_SVE_LOAD64:
	case C64_H_SVE_STORE: return c64_sve_dispatch_mem(e, nullptr, w, fault, ok);
	default: return C64_EXIT_UNSUPPORTED;
	}
}

c64_exit_kind c64_sve(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	bool ok = false;
	c64_exit_kind kind = sve_dispatch(e, h->id, h->word, fault, &ok);
	return ok ? kind : C64_EXIT_UNSUPPORTED;
}
