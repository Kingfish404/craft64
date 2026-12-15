#ifndef C64_JIT_RV64_RVV_INTERNAL_H
#define C64_JIT_RV64_RVV_INTERNAL_H
#include "core/abi/jit_layout.h"
#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"
#include <string.h>

static inline int rv_v_vec_offset(unsigned q) {
	return (int)(offsetof(c64_guest_context, v) + q * sizeof(c64_vector128));
}

void rv_v_reset_vtype(rv_emitter *e);
void rv_v_set_word(rv_emitter *e, uint32_t w, unsigned full_size);
void rv_v_set_vxrm(rv_emitter *e, unsigned mode);
void rv_v_prep_vxsat(rv_emitter *e);
void rv_v_flush_vxsat(rv_emitter *e);
void rv_v_config(rv_emitter *e, unsigned size);
void rv_v_op(rv_emitter *e, unsigned fn, unsigned mode, unsigned d, unsigned n, unsigned m);
void rv_v_context_mem(rv_emitter *e, bool store, unsigned q);
void rv_v_flush_scalar_one(rv_emitter *e, unsigned q);
void rv_v_flush_fflags_nx(rv_emitter *e);
void rv_v_flush_one(rv_emitter *e, unsigned q);
void rv_v_load(rv_emitter *e, unsigned q);
unsigned rv_v_scratch(rv_emitter *e, uint32_t *reserved);
unsigned rv_v_gpr(rv_emitter *e, unsigned guest, unsigned temp, bool sp);
void rv_v_write_gpr(rv_emitter *e, unsigned guest, unsigned src);
bool rv_v_needs_defer_flag(const rv_emitter *e, unsigned i);
void rv_v_flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive);
void rv_v_slow(rv_emitter *e, unsigned i);
struct rv_vec_cold *rv_v_alloc_vec_cold(rv_emitter *e, unsigned i);
void rv_v_flush_vxsat_or(rv_emitter *e, unsigned extra);

bool rv_v_is_vec_fp_op(const c64_helper *h);
void rv_v_vfrint_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved);
void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved);
void rv_v_scalar_fp_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_atomic_emit(rv_emitter *e, const c64_helper *h, unsigned i);
bool rv_v_crypto_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_alu_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved);
void rv_v_pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_unzip(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_narrow_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_widen_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_permute_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
#endif
