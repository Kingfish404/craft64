#include "compile/backend/rv64/emitter.h"
#include "core/base/checked.h"
#include <stddef.h>

void rv_bind_diamonds(rv_emitter *e) {
	for (uint32_t s = 0; s < e->side_count; ++s) {
		const struct rv_side_exit *se = &e->side[s];
		if (se->diamond_origin)
			rv_bind(e, se->branch, e->origin_pc[se->diamond_origin]);
	}
}

static uint32_t side_zext_mask(const rv_emitter *e, const struct rv_side_exit *se) {
	if (!e->fault_zext_count)
		return 0;
	uint32_t zext = 0;
	if (e->fault_zext_count <= RV_SPARSE_FAULT_OPS) {
		for (uint32_t k = 0; k < e->fault_zext_count; ++k) {
			uint32_t w = e->fault_zext_ops[k];
			if (w >= se->op)
				break;
			if (e->fault_zext_end[w] > se->op)
				zext |= UINT32_C(1) << e->unit->ops[w].reg;
		}
		return zext;
	}
	for (uint32_t w = 0; w < se->op; ++w)
		if (e->fault_zext_end[w] > se->op)
			zext |= UINT32_C(1) << e->unit->ops[w].reg;
	return zext;
}

static bool side_can_defer_flags(const rv_emitter *e, const struct rv_side_exit *se, uint32_t zext,
								unsigned ext_idx, bool is_external) {
	bool hint_ok = is_external
						? (ext_idx < C64_DEAD_SIDE_MAX &&
							(e->art->key.flags & (UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + ext_idx))) != 0)
						: rv_has(e, C64_DEAD_INT_SIDES);
	if (se->fallback_nzcv || !se->defer_in_stub || e->art->key.exact || !hint_ok ||
		!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || se->q_dirty || se->f_dirty)
		return false;
	const c64_ir_op *fp = &e->unit->ops[se->flag_op];
	if (fp->tag != C64_IR_FLAGS && fp->tag != C64_IR_LOGIC_FLAGS)
		return false;
	uint32_t clobbered = (!rv_has(e, C64_ZBA) && !e->word_mask) ? (UINT32_C(1) << R_A7) : 0u;
	for (unsigned g = 0; g < 32; ++g) {
		if (e->displaced & (UINT32_C(1) << g))
			clobbered |= UINT32_C(1) << rv_core[g];
		if ((zext & (UINT32_C(1) << g)) && e->art->host[g])
			clobbered |= UINT32_C(1) << e->art->host[g];
	}
	const c64_value vals[3] = {fp->a, fp->b, fp->c};
	for (unsigned k = 0; k < 3; ++k) {
		if (!vals[k])
			continue;
		int loc = e->locations[vals[k] - 1];
		if (loc > 0 && (clobbered & (UINT32_C(1) << (unsigned)loc)))
			return false;
	}
	return true;
}

static uint32_t side_written_mask(const c64_ir *u, const struct rv_side_exit *se) {
	uint32_t mask = 0;
	for (uint32_t i = 0; i < se->op; ++i)
		if (u->ops[i].tag == C64_IR_WRITE)
			mask |= UINT32_C(1) << u->ops[i].reg;
	if (u->vector_prefix) {
		for (uint32_t o = 0; o < se->origin; ++o) {
			if (u->origins[o].opcode == C64_OP_SIMD) {
				c64_helper h;
				if (!c64_helper_classify(u->origins[o].word, &h))
					return ~UINT32_C(0);
				mask |= h.effects.write_gpr;
			}
		}
	}
	return mask;
}

static bool side_has_store(const c64_ir *u, const struct rv_side_exit *se) {
	for (uint32_t i = 0; i < se->op; ++i)
		if (u->ops[i].tag == C64_IR_STORE)
			return true;
	if (u->vector_prefix) {
		for (uint32_t o = 0; o < se->origin; ++o) {
			if (u->origins[o].opcode == C64_OP_SIMD) {
				c64_helper h;
				if (!c64_helper_classify(u->origins[o].word, &h) ||
					(h.effects.write_state & C64_H_MEM))
					return true;
			}
		}
	}
	return false;
}

static void fallback_flags(rv_emitter *e, uint8_t fallback) {
	if (fallback)
		rv_li(e, R_A4, c64_sign_extend((uint64_t)fallback << 28, 32));
	rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), fallback ? R_A4 : R_ZERO,
					offsetof(c64_guest_context, nzcv)));
}

void rv_side_stubs(rv_emitter *e) {
	const c64_ir *u = e->unit;
	c64_guest_pc succ[2];
	size_t nsucc = c64_ir_successors(&u->term, succ);
	bool is_self = false;
	for (size_t k = 0; k < nsucc; ++k)
		is_self |= succ[k].value == u->entry.value;
	unsigned ext_idx = 0;
	for (uint32_t s = 0; s < e->side_count; ++s) {
		const struct rv_side_exit *se = &e->side[s];
		bool is_external = true;
		for (uint32_t o = 0; o < u->instructions; ++o)
			if (u->origins[o].pc.value == se->target) {
				is_external = false;
				break;
			}
		unsigned my_ext = is_external ? ext_idx++ : 16u;
		if (se->diamond_origin)
			continue;
		if (e->art->link_count == C64_LINKS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		rv_bind(e, se->branch, rv_offset(e));
		if (e->defer_mutation && (is_self || side_has_store(u, se)))
			rv_addi(e, R_T4, R_T4, 1);
		rv_vector_cold_state(e, se->q_dirty, se->f_dirty, se->f_double, se->flush_fflags,
							se->flush_vxsat);
		unsigned index = e->art->link_count;
		uint32_t zext = side_zext_mask(e, se);
		bool defer_edge = side_can_defer_flags(e, se, zext, my_ext, is_external);
		if (se->fallback_nzcv) {
			fallback_flags(e, u->ops[se->flag_op].fallback);
		} else if (se->fcmp_materialize) {
			rv_v_materialize_fcmp_nzcv(e, se->fcmp_rn, se->fcmp_rm, se->fcmp_fmt, se->fcmp_zero);
		} else if (se->defer_in_stub) {
			if (defer_edge) {
				e->art->deferred_edges |= 1u << index;
				e->edge_path[index].flag_op = se->flag_op;
			} else {
				rv_defer_flags(e, &u->ops[se->flag_op]);
			}
		} else if (e->loop_flag_sreg && se->op < e->flag_op) {
			bool prior_flag = false;
			for (uint32_t k = 0; k < se->op; ++k)
				if (u->ops[k].tag == C64_IR_FLAGS || u->ops[k].tag == C64_IR_LOGIC_FLAGS ||
					u->ops[k].tag == C64_IR_COND_FLAGS) {
					prior_flag = true;
					break;
				}
			if (!prior_flag)
				rv_loop_flag_reconstruct(e, se->op);
		}
		uint64_t zext_iter = zext;
		while (zext_iter) {
			unsigned g = (unsigned)__builtin_ctzll(zext_iter);
			unsigned r = e->art->host[g];
			rv_extend(e, r, r, 32, false);
			zext_iter &= zext_iter - 1u;
		}
		if (!rv_no_budget_count(e))
			rv_addi(e, R_T3, R_T3, (int)(u->instructions - se->origin - 1));
		rv_capsule_exit(e, is_self ? ~UINT32_C(0) : side_written_mask(u, se));
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		++e->art->link_count;
		if (!e->art->key.exact && rv_has(e, C64_ASYNC_IRQ)) {
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		} else if (!e->art->key.exact && !rv_has(e, C64_OPEN_BUDGET)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		}
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {se->target}, .address = rv_offset(e), .jump = rv_offset(e)};
		if (!e->art->key.exact && !(e->art->deferred_edges & (1u << index))) {
			rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		} else
			e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
		e->edge_path[index].kind = C64_EXIT_BRANCH;
		e->edge_path[index].local = se->origin + 1;
	}
}

void rv_chain_tail(rv_emitter *e, const c64_ir *u) {
	const c64_terminator *t = &u->term;
	c64_opcode op = u->origins[u->instructions - 1].opcode;
	if (t->tag == C64_SYSCALL) {
		if (!e->art->key.exact && !e->edge_flags && rv_has(e, C64_DIRECT_VA) &&
			rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) &&
			u->origins[u->instructions - 1].word == UINT32_C(0xd4000001) &&
			e->art->link_count < C64_LINKS) {
			rv_capsule_transfer(e, false);
			rv_li(e, R_A1, t->next.value);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
			rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, RV_FAST_SYSCALL));
			uint32_t slow = rv_edge(e, rv_b(0, R_A0, 0, 0));
			rv_addi(e, R_T0, R_A0, -1);
			uint32_t yield = rv_edge(e, rv_b(1, R_T0, 0, 0));
			uint32_t saved_dirty = e->dirty, saved_disp = e->displaced;
			e->dirty = 0;
			e->displaced = 0;
			rv_tail_edge(e, C64_EXIT_BLOCK, true, t->next.value, false);
			e->dirty = saved_dirty;
			e->displaced = saved_disp;
			rv_bind(e, yield, rv_offset(e));
			rv_put(e, rv_i(RV_LOAD, R_A1, 3, R_T6, offsetof(c64_guest_context, pc)));
			rv_li(e, R_A2, u->entry.value);
			rv_li(e, R_A0, C64_EXIT_LIMIT | (uint64_t)u->instructions << 8);
			rv_chain_return(e);
			rv_bind(e, slow, rv_offset(e));
			rv_li(e, R_A1, t->next.value);
			rv_li(e, R_A2, u->entry.value);
			rv_li(e, R_A0, C64_EXIT_SYSCALL | (uint64_t)u->instructions << 8);
			rv_chain_return(e);
			return;
		}
		rv_tail_leave(e, C64_EXIT_SYSCALL, true, t->next.value);
		return;
	}
	if (t->tag == C64_INDIRECT) {
		if (e->edge_flags) {
			int tloc = e->locations[t->value - 1];
			if (tloc == R_A3 || tloc == R_A4) {
				rv_move(e, R_A0, (unsigned)tloc);
				rv_defer_flags(e, &u->ops[e->flag_op]);
				rv_move(e, R_A1, R_A0);
			} else {
				rv_defer_flags(e, &u->ops[e->flag_op]);
				rv_move(e, R_A1, rv_input(e, t->value, R_A1));
			}
		} else {
			rv_move(e, R_A1, rv_input(e, t->value, R_A1));
		}
		if (op == C64_OP_RET) {
			rv_capsule_transfer(e, false);
			if (e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
				rv_li(e, R_A2, u->entry.value);
				rv_li(e, R_A0, C64_EXIT_BRANCH | (uint64_t)u->instructions << 8);
			}
			if (e->art->key.exact) {
				uint32_t start = e->art->word_count;
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
				uint32_t pending = rv_edge(e, rv_b(1, R_SP, R_T0, 0));
				rv_count(e, offsetof(c64_native_frame, ras_underflows));
				rv_bind(e, pending, rv_offset(e));
				for (uint32_t i = start; i < e->art->word_count; ++i)
					e->instrumentation[i] = 1;
			}
			rv_put(e, rv_i(RV_JALR, 0, 0, R_RA, 0));
		} else
			rv_tail_edge(e, C64_EXIT_BRANCH, false, 0, op == C64_OP_BLR);
		return;
	}
	if (t->tag == C64_CONDITIONAL || t->tag == C64_COMPARE_ZERO) {
		bool self = (rv_has(e, C64_OPEN_BUDGET) || !e->art->key.exact) &&
					(u->entry.value == t->target.value || u->entry.value == t->next.value);
		if (self)
			rv_count(e, offsetof(c64_native_frame, chain_hits));
		unsigned value, right = 0, f;
		bool defer_after_loop = false;
		uint32_t to_fb = UINT32_MAX;
		uint32_t fb_edge = UINT32_MAX;
		bool fb_taken = false;
		if (t->tag == C64_COMPARE_ZERO) {
			f = rv_tail_test_zero_branch(e, t->value, t->nonzero, &value, &right);
		} else if (e->fcmp_fused) {
			value = rv_bool(e);
			f = e->fcmp_invert ? 0u : 1u;
		} else if (e->fused) {
			if (e->term_ccmp) {
				const c64_ir_op *cc = &u->ops[e->flag_op];
				fb_taken = c64_condition_holds(t->condition, (uint32_t)cc->fallback << 28);
				unsigned v1, r1 = 0;
				unsigned f1 = rv_tail_compare_branch(e, (uint32_t)e->side_flag[e->flag_op] - 1,
											cc->condition, true, &v1, &r1);
				to_fb = rv_edge(e, rv_b(f1 ^ 1u, v1, r1, 0));
			}
			bool killed = c64_ir_flags_killed(u);
			if (killed && u->vector_prefix) {
				uint32_t first_flag = u->ops[e->flag_op].origin;
				for (uint32_t fi = 0; fi < u->count; ++fi)
					if (u->ops[fi].tag == C64_IR_FLAGS || u->ops[fi].tag == C64_IR_LOGIC_FLAGS) {
						first_flag = u->ops[fi].origin;
						break;
					}
				for (uint32_t o = 0; o < first_flag; ++o)
					if (u->origins[o].opcode == C64_OP_SIMD) {
						c64_helper h;
						bool pure_fast_fp =
							!e->art->key.exact && rv_has(e, C64_FAST_FP) &&
							!rv_has(e, C64_FP_FZ) &&
							rv_classify_helper(u->origins[o].word, &h) && !h.count &&
							rv_v_scalar_fp_form(&h) && rv_sfp_batchable(h.id) &&
							!((h.effects.read_state | h.effects.write_state) &
							(C64_H_NZCV | C64_H_MEM));
						if (!pure_fast_fp) {
							killed = false;
							break;
						}
					}
			}
			if (self && (killed || e->loop_flag_sreg)) {
				/* Back-edge re-enters a loop that overwrites NZCV before any
					observation; defer flags only on the loop-exit path. */
				defer_after_loop = true;
			} else if (!e->edge_flags) {
				rv_defer_flags(e, &u->ops[e->flag_op]);
			}
			f = rv_tail_compare_branch(e, e->flag_op, t->condition, defer_after_loop, &value, &right);
		} else {
			/* Use the branch polarity for free inversion. Deferred comparisons
				produce LT/GT and CC/HI directly, packed flags produce LT/LE. */
			c64_condition cond = t->condition;
			bool invert = e->incoming_compare
							? cond == C64_CS || cond == C64_LS || cond == C64_GE || cond == C64_LE
							: cond < C64_AL && ((cond & 1u) != (cond >= C64_GE));
			rv_predicate(e, (c64_condition)(cond ^ (unsigned)invert));
			value = rv_bool(e);
			f = invert ? 0u : 1u;
		}
		if (self) {
			bool taken = u->entry.value == t->target.value;
			if (e->loop_flag_save)
				rv_move(e, e->loop_flag_sreg, e->loop_flag_ra);
			if (!rv_has(e, C64_OPEN_BUDGET)) {
				/* Bounded slices (multi-threaded desktop or --max-instructions)
					re-enter the loop only while budget/preemption allows, keeping
					SIGURG preemption responsive within a single iteration without
					an unconditional jump on the hot back-edge. */
				uint32_t low;
				if (rv_has(e, C64_ASYNC_IRQ)) {
					low = rv_edge(e, rv_b(0, R_T3, 0, 0));
				} else {
					rv_addi(e, R_A0, R_T3, -(int)u->instructions);
					low = rv_edge(e, rv_b(4, R_A0, 0, 0));
				}
				rv_bind(e, rv_edge(e, rv_b(taken ? f : (f ^ 1u), value, right, 0)), e->loop);
				uint32_t normal_exit = rv_edge(e, rv_j(0, 0));
				rv_bind(e, low, rv_offset(e));
				uint32_t exit_br = rv_edge(e, rv_b(taken ? (f ^ 1u) : f, value, right, 0));
				rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
				if (e->defer_mutation)
					rv_addi(e, R_T4, R_T4, 1);
				uint64_t zext_low = e->deferred_zext;
				while (zext_low) {
					unsigned g = (unsigned)__builtin_ctzll(zext_low);
					unsigned r = e->art->host[g];
					rv_extend(e, r, r, 32, false);
					zext_low &= zext_low - 1u;
				}
				bool loop_flags_killed = defer_after_loop && rv_has(e, C64_ASYNC_IRQ) &&
										c64_ir_flags_killed(u) &&
										rv_has(e, taken ? C64_DEAD_NEXT : C64_DEAD_TAKEN);
				if (loop_flags_killed && u->vector_prefix) {
					uint32_t first_flag = u->ops[e->flag_op].origin;
					for (uint32_t fi = 0; fi < u->count; ++fi)
						if (u->ops[fi].tag == C64_IR_FLAGS || u->ops[fi].tag == C64_IR_LOGIC_FLAGS) {
							first_flag = u->ops[fi].origin;
							break;
						}
					for (uint32_t o = 0; o < first_flag; ++o)
						if (u->origins[o].opcode == C64_OP_SIMD) {
							c64_helper h;
							bool pure_fast_fp =
								!e->art->key.exact && rv_has(e, C64_FAST_FP) &&
								!rv_has(e, C64_FP_FZ) &&
								rv_classify_helper(u->origins[o].word, &h) && !h.count &&
								rv_v_scalar_fp_form(&h) && rv_sfp_batchable(h.id) &&
								!((h.effects.read_state | h.effects.write_state) &
								(C64_H_NZCV | C64_H_MEM));
							if (!pure_fast_fp) {
								loop_flags_killed = false;
								break;
							}
						}
				}
				if (defer_after_loop && !loop_flags_killed)
					rv_defer_flags(e, &u->ops[e->flag_op]);
				if (e->loop_q_pin || e->loop_f_pin || e->loop_defers_fflags || e->loop_defers_vxsat)
					rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
										e->fflags_pending || e->loop_defers_fflags,
										e->vxsat_pending || e->loop_defers_vxsat);
				if (e->fcmp_fused && (!rv_has(e, C64_ASYNC_IRQ) ||
					!rv_has(e, taken ? C64_DEAD_TAKEN : C64_DEAD_NEXT)))
					rv_v_materialize_fcmp_nzcv(e, e->fcmp_rn, e->fcmp_rm, e->fcmp_fmt, e->fcmp_zero);
				/* This edge already failed the budget/IRQ check above. */
				rv_count(e, offsetof(c64_native_frame, chain_misses));
				rv_tail_leave(e, taken ? C64_EXIT_BRANCH : C64_EXIT_BLOCK, true, u->entry.value);
				rv_bind(e, normal_exit, rv_offset(e));
				rv_bind(e, exit_br, rv_offset(e));
			} else {
				rv_bind(e, rv_edge(e, rv_b(taken ? f : f ^ 1u, value, right, 0)), e->loop);
			}
			rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
			if (e->defer_mutation)
				rv_addi(e, R_T4, R_T4, 1);
			if (e->loop_q_pin || e->loop_f_pin || e->loop_defers_fflags || e->loop_defers_vxsat)
				rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
									e->fflags_pending || e->loop_defers_fflags,
									e->vxsat_pending || e->loop_defers_vxsat);
			if (e->fcmp_fused && (!rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) ||
				!rv_has(e, taken ? C64_DEAD_NEXT : C64_DEAD_TAKEN)))
				rv_v_materialize_fcmp_nzcv(e, e->fcmp_rn, e->fcmp_rm, e->fcmp_fmt, e->fcmp_zero);
			uint64_t zext = e->deferred_zext;
			while (zext) {
				unsigned g = (unsigned)__builtin_ctzll(zext);
				unsigned r = e->art->host[g];
				rv_extend(e, r, r, 32, false);
				zext &= zext - 1u;
			}
			if (defer_after_loop &&
				(!rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) ||
				!rv_has(e, taken ? C64_DEAD_NEXT : C64_DEAD_TAKEN)))
				rv_defer_flags(e, &u->ops[e->flag_op]);
			rv_tail_edge(e, taken ? C64_EXIT_BLOCK : C64_EXIT_BRANCH, true,
				taken ? t->next.value : t->target.value, false);
		} else {
			uint32_t no = rv_edge(e, rv_b(f ^ 1u, value, right, 0));
			uint32_t yes_edge = rv_offset(e);
			rv_tail_edge(e, C64_EXIT_BRANCH, true, t->target.value, false);
			rv_bind(e, no, rv_offset(e));
			fb_edge = fb_taken ? yes_edge : rv_offset(e);
			rv_tail_edge(e, C64_EXIT_BLOCK, true, t->next.value, false);
		}
		if (to_fb != UINT32_MAX) {
			bool need_flags = !rv_has(e, fb_taken ? C64_DEAD_TAKEN : C64_DEAD_NEXT);
			/* CCMP's fallback has a known outcome. Reuse the corresponding
				dispatch and miss stub after restoring the fallback NZCV. */
			if (!self && !need_flags) {
				rv_bind(e, to_fb, fb_edge);
				return;
			}
			rv_bind(e, to_fb, rv_offset(e));
			if (self) {
				rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
				if (e->defer_mutation)
					rv_addi(e, R_T4, R_T4, 1);
				if (e->loop_q_pin || e->loop_f_pin || e->loop_defers_fflags || e->loop_defers_vxsat)
					rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
										e->fflags_pending || e->loop_defers_fflags,
										e->vxsat_pending || e->loop_defers_vxsat);
				uint64_t zext = e->deferred_zext;
				while (zext) {
					unsigned g = (unsigned)__builtin_ctzll(zext);
					unsigned r = e->art->host[g];
					rv_extend(e, r, r, 32, false);
					zext &= zext - 1u;
				}
			}
			if (need_flags)
				fallback_flags(e, u->ops[e->flag_op].fallback);
			if (self)
				rv_tail_edge(e, fb_taken ? C64_EXIT_BRANCH : C64_EXIT_BLOCK, true,
							fb_taken ? t->target.value : t->next.value, false);
			else
				rv_bind(e, rv_edge(e, rv_j(0, 0)), fb_edge);
		}
	} else if (t->tag == C64_DIRECT)
		rv_tail_edge(e, C64_EXIT_BRANCH, true, t->target.value, op == C64_OP_BL);
	else
		rv_tail_edge(e, C64_EXIT_BLOCK, true, t->next.value, false);
}

void rv_loop_flag_reconstruct(rv_emitter *e, uint32_t fop) {
	if (!e->loop_flag_sreg)
		return;
	if (e->loop_flag_save) {
		if (e->loop_flag_wide)
			rv_move(e, R_T0, e->loop_flag_sreg);
		else
			rv_extend(e, R_T0, e->loop_flag_sreg, 32, false);
		unsigned other = e->loop_flag_rb;
		if (e->loop_flag_has_imm) {
			rv_li(e, R_T1,
					e->loop_flag_wide ? e->loop_flag_imm : (e->loop_flag_imm & UINT32_MAX));
			other = R_T1;
		} else if (!e->loop_flag_wide) {
			rv_extend(e, R_T1, other, 32, false);
			other = R_T1;
		}
		uint32_t first = rv_edge(e, rv_b(0, R_T0, other, 0));
		unsigned left = e->loop_flag_swapped ? other : R_T0;
		unsigned right = e->loop_flag_swapped ? R_T0 : other;
		if (!e->loop_flag_wide) {
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_kind)));
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
		} else {
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_left)));
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
			rv_addi(e, R_T1, 0, RV_FLAGS_SUB_X);
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T1, offsetof(c64_native_frame, flag_kind)));
		}
		rv_bind(e, first, rv_offset(e));
		return;
	}
	if (fop > e->loop_flag_write_op)
		rv_addi(e, R_T0, e->loop_flag_ra, -e->loop_flag_delta);
	else
		rv_move(e, R_T0, e->loop_flag_ra);
	if (!e->loop_flag_wide)
		rv_extend(e, R_T0, R_T0, 32, false);
	unsigned sreg = e->loop_flag_sreg;
	if (sreg == RV_LOOP_FLAG_SLOT_REG) {
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, RV_LOOP_FLAG_OFF));
		sreg = R_T1;
	} else if (e->loop_flag_is_fp) {
		rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T1, sreg, 0));
		sreg = R_T1;
	}
	uint32_t first = rv_edge(e, rv_b(0, R_T0, sreg, 0));
	if (e->loop_flag_pre_step) {
		rv_addi(e, R_T0, R_T0, -e->loop_flag_delta);
		if (!e->loop_flag_wide)
			rv_extend(e, R_T0, R_T0, 32, false);
	}
	unsigned other = e->loop_flag_rb;
	if (e->loop_flag_has_imm) {
		rv_li(e, R_T1, e->loop_flag_wide ? e->loop_flag_imm : (e->loop_flag_imm & UINT32_MAX));
		other = R_T1;
	} else if (!e->loop_flag_wide && e->loop_flag_swapped) {
		rv_extend(e, R_T1, other, 32, false);
		other = R_T1;
	}
	unsigned left = e->loop_flag_swapped ? other : R_T0;
	unsigned right = e->loop_flag_swapped ? R_T0 : other;
	if (!e->loop_flag_wide) {
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_kind)));
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
	} else {
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, left, offsetof(c64_native_frame, flag_left)));
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, right, offsetof(c64_native_frame, flag_right)));
		rv_addi(e, R_T1, 0, RV_FLAGS_SUB_X);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T1, offsetof(c64_native_frame, flag_kind)));
	}
	rv_bind(e, first, rv_offset(e));
}

void rv_fault_defer_flags_origin(rv_emitter *e, uint32_t orig) {
	if (!e->has_deferred_flags && !e->fused && !e->loop_flag_sreg)
		return;
	const c64_ir *u = e->unit;
	uint32_t fop = 0;
	while (fop < u->count && u->ops[fop].origin < orig)
		++fop;
	for (uint32_t k = fop; k--;) {
		c64_ir_tag tag = u->ops[k].tag;
		if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS || tag == C64_IR_COND_FLAGS) {
			bool simd_kill = false;
			for (uint32_t o = u->ops[k].origin + 1; u->vector_prefix && o < orig; ++o) {
				c64_helper h;
				if (u->origins[o].opcode == C64_OP_SIMD &&
					c64_helper_classify(u->origins[o].word, &h) &&
					(h.effects.write_state & C64_H_NZCV)) {
					simd_kill = true;
					break;
				}
			}
			if (!simd_kill &&
				(e->flag_mode[k] == 2 ||
				(e->fused && k == e->flag_op &&
					(e->edge_flags || u->term.tag == C64_CONDITIONAL))))
				rv_defer_flags(e, &u->ops[k]);
			return;
		}
	}
	rv_loop_flag_reconstruct(e, fop);
}

void rv_fault_defer_flags(rv_emitter *e, uint32_t fop) {
	if (!e->has_deferred_flags && !e->fused && !e->loop_flag_sreg)
		return;
	const c64_ir *u = e->unit;
	uint32_t f_orig = fop < u->count ? u->ops[fop].origin : u->instructions;
	for (uint32_t k = fop; k--;) {
		c64_ir_tag tag = u->ops[k].tag;
		if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS || tag == C64_IR_COND_FLAGS) {
			bool simd_kill = false;
			for (uint32_t o = u->ops[k].origin + 1; u->vector_prefix && o < f_orig; ++o) {
				c64_helper h;
				if (u->origins[o].opcode == C64_OP_SIMD &&
					c64_helper_classify(u->origins[o].word, &h) &&
					(h.effects.write_state & C64_H_NZCV)) {
					simd_kill = true;
					break;
				}
			}
			if (!simd_kill &&
				(e->flag_mode[k] == 2 ||
				(e->fused && k == e->flag_op &&
					(e->edge_flags || u->term.tag == C64_CONDITIONAL))))
				rv_defer_flags(e, &u->ops[k]);
			return;
		}
	}
	rv_loop_flag_reconstruct(e, fop);
}

void rv_fault_zext(rv_emitter *e, uint32_t fop) {
	if (!e->deferred_zext && !e->fault_zext_count)
		return;
	const c64_ir *u = e->unit;
	uint64_t zext = e->deferred_zext & ~e->deferred_zext_iter1;
	uint64_t zext_iter1 = 0;
	uint64_t iter_mask = e->deferred_zext_iter1;
	bool has_iter0 = e->loop_flag_sreg && !e->loop_flag_save;
	while (iter_mask) {
		unsigned g = (unsigned)__builtin_ctzll(iter_mask);
		iter_mask &= iter_mask - 1u;
		bool wrote = false;
		for (uint32_t w = 0; w < fop; ++w)
			if (u->ops[w].tag == C64_IR_WRITE && !e->dead_write[w] && u->ops[w].reg == g) {
				wrote = true;
				break;
			}
		if (wrote || !has_iter0)
			zext |= UINT64_C(1) << g;
		else
			zext_iter1 |= UINT64_C(1) << g;
	}
	if (e->fault_zext_count) {
		if (e->fault_zext_count <= RV_SPARSE_FAULT_OPS) {
			for (uint32_t k = 0; k < e->fault_zext_count; ++k) {
				uint32_t w = e->fault_zext_ops[k];
				if (w >= fop)
					break;
				if (e->fault_zext_end[w] >= fop)
					zext |= UINT64_C(1) << u->ops[w].reg;
			}
		} else {
			for (uint32_t w = 0; w < fop; ++w)
				if (e->fault_zext_end[w] >= fop)
					zext |= UINT64_C(1) << u->ops[w].reg;
		}
	}
	while (zext) {
		unsigned g = (unsigned)__builtin_ctzll(zext);
		unsigned r = e->art->host[g];
		rv_extend(e, r, r, 32, false);
		zext &= zext - 1u;
	}
	if (zext_iter1) {
		if (fop > e->loop_flag_write_op)
			rv_addi(e, R_T0, e->loop_flag_ra, -e->loop_flag_delta);
		else
			rv_move(e, R_T0, e->loop_flag_ra);
		if (!e->loop_flag_wide)
			rv_extend(e, R_T0, R_T0, 32, false);
		unsigned sreg = e->loop_flag_sreg;
		if (sreg == RV_LOOP_FLAG_SLOT_REG) {
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, RV_LOOP_FLAG_OFF));
			sreg = R_T1;
		} else if (e->loop_flag_is_fp) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_T1, sreg, 0));
			sreg = R_T1;
		}
		uint32_t skip = rv_edge(e, rv_b(0, R_T0, sreg, 0));
		while (zext_iter1) {
			unsigned g = (unsigned)__builtin_ctzll(zext_iter1);
			unsigned r = e->art->host[g];
			rv_extend(e, r, r, 32, false);
			zext_iter1 &= zext_iter1 - 1u;
		}
		rv_bind(e, skip, rv_offset(e));
	}
}

static void emit_fault_const_write(rv_emitter *e, uint32_t w) {
	const c64_ir *u = e->unit;
	const c64_ir_op *pw = &u->ops[w];
	uint64_t val = u->ops[u->definitions[pw->a - 1]].imm;
	if (pw->type == C64_I32)
		val &= UINT32_MAX;
	unsigned r = e->art->host[pw->reg];
	if (r) {
		rv_li(e, r, val);
	} else {
		rv_li(e, R_T0, val);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, (int)pw->reg * 8));
	}
}

void rv_fault_const_writes(rv_emitter *e, uint32_t fop) {
	if (!e->dead_const_count)
		return;
	if (e->dead_const_count <= RV_SPARSE_FAULT_OPS) {
		for (uint32_t k = e->dead_const_count; k--;) {
			uint32_t w = e->dead_const_ops[k];
			if (w >= fop)
				break;
			if (e->dead_const_end[w] >= fop)
				emit_fault_const_write(e, w);
		}
		return;
	}
	for (uint32_t w = 0; w < fop; ++w)
		if (e->dead_const_end[w] >= fop)
			emit_fault_const_write(e, w);
}

void rv_cold_return(rv_emitter *e, uint64_t pc, bool is_guard) {
	int64_t delta = (int64_t)(pc - e->unit->entry.value);
	bool can_share = e->chain && !e->art->key.exact && e->art->cold_offset &&
					delta >= -2048 && delta <= 2047 &&
					e->art->reloc_count + 96u < C64_RELOCS;
	if (can_share) {
		if (is_guard && e->cold_guard_off) {
			rv_addi(e, R_A1, 0, (int)delta);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_guard_off);
			return;
		}
		if (!is_guard && e->cold_ret_off) {
			rv_addi(e, R_A1, 0, (int)delta);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_ret_off);
			return;
		}
		if (is_guard && e->cold_ret_off) {
			rv_addi(e, R_A1, 0, (int)delta);
			e->cold_guard_off = rv_offset(e);
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_ret_off);
			return;
		}
		rv_addi(e, R_A1, 0, (int)delta);
		if (is_guard) {
			e->cold_guard_off = rv_offset(e);
			rv_li(e, R_A0, C64_GUARD_EXIT);
		}
		e->cold_ret_off = rv_offset(e);
		rv_li(e, R_A2, e->unit->entry.value);
		rv_alu(e, R_A1, 0, R_A1, R_A2, 0);
		rv_capsule_transfer(e, false);
		rv_chain_return(e);
		return;
	}
	rv_capsule_transfer(e, false);
	rv_li(e, R_A1, pc);
	rv_li(e, R_A2, e->unit->entry.value);
	if (is_guard)
		rv_li(e, R_A0, C64_GUARD_EXIT);
	rv_chain_return(e);
}

uint32_t rv_op_written_mask(const rv_emitter *e, uint32_t op_limit) {
	uint32_t mask = e->local_load_mask;
	const c64_ir *u = e->unit;
	for (uint32_t i = 0; i < op_limit && i < u->count; ++i)
		if (u->ops[i].tag == C64_IR_WRITE && (!e->dead_write[i] || e->dead_const_end[i] >= op_limit))
			mask |= UINT32_C(1) << u->ops[i].reg;
	return mask;
}

void rv_cold_return_written(rv_emitter *e, uint64_t pc, bool is_guard, uint32_t op_limit) {
	uint32_t valid = rv_op_written_mask(e, op_limit);
	if ((e->dirty & ~valid) == 0) {
		rv_cold_return(e, pc, is_guard);
		return;
	}
	rv_capsule_exit(e, valid);
	int64_t delta = (int64_t)(pc - e->unit->entry.value);
	if (e->chain && !e->art->key.exact && e->art->cold_offset &&
		delta >= -2048 && delta <= 2047 && e->art->reloc_count + 96u < C64_RELOCS) {
		rv_addi(e, R_A1, 0, (int)delta);
		if (is_guard)
			rv_li(e, R_A0, C64_GUARD_EXIT);
		if (e->cold_bare_ret_off) {
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_bare_ret_off);
			return;
		}
		e->cold_bare_ret_off = rv_offset(e);
		rv_li(e, R_A2, e->unit->entry.value);
		rv_alu(e, R_A1, 0, R_A1, R_A2, 0);
		rv_chain_return(e);
		return;
	}
	rv_li(e, R_A1, pc);
	rv_li(e, R_A2, e->unit->entry.value);
	if (is_guard)
		rv_li(e, R_A0, C64_GUARD_EXIT);
	rv_chain_return(e);
}

void rv_chain_fault(rv_emitter *e, const c64_ir_op *p, uint32_t q_dirty,
					uint32_t f_dirty, uint32_t f_double, bool flush_fflags, bool flush_vxsat) {
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - p->origin));
	if (q_dirty || f_dirty || flush_fflags || flush_vxsat)
		rv_vector_cold_state(e, q_dirty, f_dirty, f_double, flush_fflags, flush_vxsat);
	if (e->defer_mutation)
		rv_addi(e, R_T4, R_T4, 1);
	uint32_t fop = (uint32_t)(p - e->unit->ops);
	rv_fault_zext(e, fop);
	rv_fault_defer_flags(e, fop);
	rv_fault_const_writes(e, fop);
	rv_cold_return_written(e, e->unit->origins[p->origin].pc.value, false, fop);
}

/* Cross-slab targets use bounded mutable cells. Within an immutable slab a
	same-page target shares its source lease and can use a constant budget
	test followed by a direct JAL. Both paths have their own measured edges. */
void rv_link_stubs(rv_emitter *e) {
	for (unsigned i = 0; i < e->art->link_count; ++i) {
		c64_direct_link *l = &e->art->links[i];
		if (l->target.value == UINT64_MAX)
			continue;
		bool in_place = rv_link_inline(e->art, *l);
		bool is_call = !in_place && l->address == l->jump &&
						e->art->words[l->address / 4] == rv_j(R_RA, 0);
		if (!in_place)
			rv_bind(e, e->edge_path[i].dispatch, rv_offset(e));
		if (e->art->deferred_edges & (1u << i))
			rv_defer_flags(e, &e->unit->ops[e->edge_path[i].flag_op]);
		l->check = rv_offset(e);
		if (!in_place)
			rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
		if (l->address == l->jump) {
			if (!in_place) {
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
				rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
			}
			if (is_call) {
				/* Unwind the shadow return frame pushed before JAL ra, call_stub. */
				rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
				rv_addi(e, R_SP, R_SP, 16);
				if (e->edge_path[i].has_budget_miss) {
					if (e->art->deferred_edges & (1u << i)) {
						uint32_t skip_defer = rv_edge(e, rv_j(0, 0));
						rv_bind(e, e->edge_path[i].budget_miss, rv_offset(e));
						rv_defer_flags(e, &e->unit->ops[e->edge_path[i].flag_op]);
						rv_bind(e, skip_defer, rv_offset(e));
					} else {
						rv_bind(e, e->edge_path[i].budget_miss, rv_offset(e));
					}
				}
			} else if (e->edge_path[i].has_budget_miss) {
				if (e->art->deferred_edges & (1u << i)) {
					uint32_t skip_defer = rv_edge(e, rv_j(0, 0));
					rv_bind(e, e->edge_path[i].budget_miss, rv_offset(e));
					rv_defer_flags(e, &e->unit->ops[e->edge_path[i].flag_op]);
					rv_bind(e, skip_defer, rv_offset(e));
				} else {
					rv_bind(e, e->edge_path[i].budget_miss, rv_offset(e));
				}
			}
			rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
			rv_count(e, offsetof(c64_native_frame, chain_misses));
			rv_li(e, R_A1, l->target.value);
			int64_t delta = (int64_t)(e->unit->entry.value - l->target.value);
			if (delta >= -2048 && delta <= 2047)
				rv_addi(e, R_A2, R_A1, (int)delta);
			else
				rv_li(e, R_A2, e->unit->entry.value);
			rv_li(e, R_A0, e->edge_path[i].kind | (uint64_t)e->edge_path[i].local << 8);
			rv_chain_return(e);
			/* Reserve the displaced jump's word so moving the cell into the
				hot path preserves the entry alignment of successive blocks. */
			if (in_place)
				rv_put(e, rv_i(RV_IMM, 0, 0, 0, 0));
			continue;
		}
		rv_addi(e, R_T1, R_T1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
		uint32_t miss = e->art->relocs[e->edge_path[i].admit].target;
		rv_bind(e, rv_edge(e, rv_b(6, R_T3, R_T0, 0)), miss);
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 8));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), e->edge_path[i].ready);
	}
}
