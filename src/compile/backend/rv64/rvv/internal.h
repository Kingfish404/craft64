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
void rv_v_bcast_clear(rv_emitter *e);
void rv_v_bcast_inv(rv_emitter *e, uint32_t mask);
unsigned rv_v_bcast_get(rv_emitter *e, unsigned rm, unsigned lane, unsigned size,
						uint32_t *reserved);
unsigned rv_v_gpr(rv_emitter *e, unsigned guest, unsigned temp, bool sp);
void rv_v_write_gpr(rv_emitter *e, unsigned guest, unsigned src);
bool rv_v_needs_defer_flag(const rv_emitter *e, unsigned i);
void rv_v_flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive);
void rv_v_slow(rv_emitter *e, unsigned i);
struct rv_vec_cold *rv_v_alloc_vec_cold(rv_emitter *e, unsigned i);
void rv_v_flush_vxsat_or(rv_emitter *e, unsigned extra);

struct rv_vec_cold *rv_v_fp_cold(rv_emitter *e, unsigned i);
void rv_v_emit_fz_guard(rv_emitter *e, struct rv_vec_cold *vc, unsigned v1, unsigned v2,
						unsigned v3, unsigned tmp, unsigned mask);
void rv_v_scalar_fz_guard(rv_emitter *e, struct rv_vec_cold *vc, unsigned fmt,
						unsigned f1, unsigned f2, unsigned f3);
void rv_v_guard_fflags(rv_emitter *e, struct rv_vec_cold *vc);
void rv_v_save_batch_nx(rv_emitter *e, unsigned i);
void rv_v_fp_flags_stub(rv_emitter *e);
void rv_v_fp_dispatch(rv_emitter *e, const struct rv_vec_cold *vc, uint32_t stub);
void rv_v_fp_fault(rv_emitter *e, rv_fp_result r, uint32_t replay);
bool rv_v_batch_load(const rv_emitter *e, const c64_helper *h, unsigned i, bool vector);
void rv_v_finish_fp(rv_emitter *e, struct rv_vec_cold *vc, unsigned i, rv_fp_result result);
typedef struct {
	enum { RV_CMP_LE, RV_CMP_LT, RV_CMP_EQ } predicate; /* scalar FCOMPARE funct3 */
	bool zero, reverse, absolute;
} rv_fp_cmp;
bool rv_v_prepare_cmp(rv_emitter *e, const c64_helper *h, unsigned i, rv_fp_cmp *cmp,
					struct rv_vec_cold **vc_out);
void rv_v_cmp_flags(rv_emitter *e);
void rv_v_fp_cmp_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved);
void rv_v_vfrint_emit(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved);
void rv_v_floating(rv_emitter *e, const c64_helper *h, unsigned i, uint32_t reserved);
void rv_v_scalar_fp_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_scalar_neon_emit(rv_emitter *e, const c64_helper *h, unsigned i);
bool rv_v_scalar_neon_ext_emit(rv_emitter *e, const c64_helper *h);
bool rv_v_scalar_neon_fp_ext_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_scalar_q_mem_emit(rv_emitter *e, const c64_helper *h, struct rv_vec_cold *vc,
							unsigned i, unsigned q_addr);
void rv_v_memory_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_atomic_emit(rv_emitter *e, const c64_helper *h, unsigned i);
bool rv_v_crypto_emit(rv_emitter *e, const c64_helper *h, unsigned i);
bool rv_v_can_skip_zero_hi(rv_emitter *e, unsigned d, unsigned i);
void rv_v_alu_emit(rv_emitter *e, const c64_helper *h, unsigned i);
void rv_v_reduction(rv_emitter *e, const c64_helper *h, unsigned size, uint32_t reserved);
void rv_v_pairwise(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_unzip(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_narrow_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_widen_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_elem_int_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_permute_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_dot_mmla_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_shift_var_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_qshl_imm_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
void rv_v_sqdmull_emit(rv_emitter *e, const c64_helper *h, uint32_t reserved);
bool rv_v_ins_element_emit(rv_emitter *e, const c64_helper *h);
#endif
