#include "aarch64/sve/internal.h"

static c64_exit_kind sve_dispatch(c64_engine *e, c64_helper *h, c64_fault *fault, bool *ok) {
	uint32_t w = h->word;
	*ok = false;
	switch (h->id) {
	case C64_H_SVE_INT: return c64_sve_dispatch_int(e, h, w, ok);
	case C64_H_SVE_PRED: return c64_sve_dispatch_pred(e, h, w, ok);
	case C64_H_SVE2_INT: return c64_sve_dispatch_sve2(e, h, w, ok);
	case C64_H_SVE_FP: return c64_sve_dispatch_fp(e, h, w, ok);
	case C64_H_SVE_LOAD32:
	case C64_H_SVE_LOAD:
	case C64_H_SVE_LOAD64:
	case C64_H_SVE_STORE: return c64_sve_dispatch_mem(e, h, w, fault, ok);
	default: return C64_EXIT_UNSUPPORTED;
	}
}

bool c64_sve_classify(c64_helper *h) {
	bool ok = false;
	sve_dispatch(NULL, h, NULL, &ok);
	return ok;
}

c64_exit_kind c64_sve(c64_engine *e, const c64_helper *h, c64_fault *fault) {
	c64_helper copy = *h;
	bool ok = false;
	c64_exit_kind kind = sve_dispatch(e, &copy, fault, &ok);
	return ok ? kind : C64_EXIT_UNSUPPORTED;
}
