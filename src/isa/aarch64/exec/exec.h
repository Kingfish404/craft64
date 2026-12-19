#ifndef C64_AARCH64_EXEC_H
#define C64_AARCH64_EXEC_H

#include "isa/aarch64/decode/helpers.h"
#include "core/base/config.h"
#include "core/abi/exec_state.h"

/* For cache entries admitted by c64_lift_word. */
c64_exit_kind c64_helper_execute_verified(c64_exec_state *state, const c64_helper *helper,
											c64_fault *fault);
typedef c64_exit_kind c64_helper_fn(c64_exec_state *, const c64_helper *, c64_fault *);
c64_helper_fn c64_system, c64_atomic, c64_fp, c64_neon, c64_crypto, c64_sve;

void c64_fp_set_caps(bool rvv, bool zvfh);
uint64_t c64_fp_arithmetic(c64_guest_context *ctx, c64_helper_id id, unsigned size, uint64_t n,
							uint64_t m, uint64_t addend);
void c64_fp16_vec_arith(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va, uint8_t lane_mask);
void c64_fp32_vec_arith(c64_guest_context *c, c64_helper_id id, c64_vector128 *res,
						c64_vector128 vn, c64_vector128 vm, c64_vector128 va, uint8_t lane_mask);
uint64_t c64_fp_precision(c64_guest_context *c, unsigned size, unsigned dest, uint64_t bits);
uint32_t c64_fp_compare(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b, bool signaling);
uint64_t c64_fp_round(c64_guest_context *c, c64_helper_id id, unsigned size, uint64_t bits);
uint64_t c64_fp_recip(c64_guest_context *c, unsigned size, uint64_t bits, bool rsqrt);
uint64_t c64_fp_recip_step(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b, bool rsqrt);
uint64_t c64_fp_mulx(c64_guest_context *c, unsigned size, uint64_t a, uint64_t b);
uint64_t c64_fp_recipx(c64_guest_context *c, unsigned size, uint64_t bits);
uint64_t c64_fp_fcvtxn(c64_guest_context *c, uint64_t bits);
uint64_t c64_fp_lane_convert(c64_guest_context *ctx, const c64_helper *h, uint64_t a,
							bool to_integer, bool unsign);
uint64_t c64_fp_int_convert(c64_guest_context *ctx, unsigned fp_size, unsigned int_size,
							bool to_integer, bool unsign, uint64_t a);
uint64_t c64_fp_int_convert_mode(c64_guest_context *ctx, unsigned fp_size, unsigned int_size,
								unsigned mode, bool to_integer, bool unsign, uint64_t a);
uint16_t c64_bf16_convert(c64_guest_context *c, uint32_t f32);
uint32_t c64_bf16_mla(uint32_t acc, uint16_t a, uint16_t b);
uint32_t c64_bf16_dot(uint32_t acc, const uint16_t *a, const uint16_t *b, unsigned count);

#endif
