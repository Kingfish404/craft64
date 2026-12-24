#ifndef C64_CPU_INTERPRETER_H
#define C64_CPU_INTERPRETER_H

#include "isa/aarch64/decode/helpers.h"
#include "core/base/arena.h"
#include "runtime/state/session.h"
#include "compile/ir/ir.h"

void c64_interp_set_fp_caps(bool rvv, bool zvfh);
void c64_interp_cache_destroy(struct c64_interp_cache *cache);
void c64_interp_cache_reset(struct c64_interp_cache *cache);
c64_report_view c64_interp_step(c64_engine *e);
c64_report_view c64_interp_run(c64_engine *e, uint64_t limit);
c64_report_view c64_interp_run_cold(c64_engine *e, unsigned max_steps);
c64_report_view c64_interp_run_cold_ex(c64_engine *e, unsigned max_steps,
									const c64_chain_entry *table);
c64_report_view c64_interp_run_cold_tier(c64_engine *e, unsigned max_steps,
										const c64_chain_entry *table, uint8_t *cold_counts,
										unsigned cold_mask, unsigned hot_threshold,
										bool *promote_out);
c64_report_view c64_interp_run_until(c64_engine *e, uint64_t stop_pc, unsigned max_steps);
c64_report_view c64_execute_helper(c64_engine *e, const c64_helper *helper);
c64_exit_kind c64_execute_helper_fast(c64_engine *e, const c64_helper *helper, c64_fault *fault);
void c64_interp_crypto(c64_engine *e, uint32_t word, c64_helper_id id);
c64_report_view c64_interpret(c64_engine *engine, const c64_ir *unit, c64_arena *scratch,
								c64_budget budget);
c64_report_view c64_interpret_verified(c64_engine *engine, const c64_ir *unit, c64_arena *scratch,
										c64_budget budget);

#endif
