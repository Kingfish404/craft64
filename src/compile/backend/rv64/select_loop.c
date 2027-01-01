#include "compile/backend/rv64/emitter.h"

/* A terminal CMP must use the updated W value and the unchanged limit.
	The entry guards will prove a strictly increasing, nonnegative sequence,
	so the saved initial index also identifies first-iteration faults. */
static bool indexed_word_loop(const rv_emitter *e, const c64_ir *u, uint32_t write,
								unsigned limit, unsigned step) {
	if (u->term.target.value != u->entry.value ||
		u->term.next.value == u->entry.value ||
		(u->term.condition != C64_NE && u->term.condition != C64_LT && u->term.condition != C64_CC))
		return false;
	const c64_ir_op *w = &u->ops[write], *cmp = &u->ops[e->flag_op];
	const c64_ir_op *bound = &u->ops[u->definitions[cmp->b - 1]];
	if (w->reg == 31 || w->a != cmp->a || bound->tag != C64_IR_IMPORT || bound->type != C64_I32 ||
		bound->reg != limit)
		return false;
	uint32_t modified = 0, bases = 0;
	for (uint32_t j = 0; j < u->count; ++j)
		if (u->ops[j].tag == C64_IR_WRITE)
			modified |= rv_v_bit(u->ops[j].reg);
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!rv_classify_helper(u->origins[i].word, &h) ||
			((h.effects.read_state | h.effects.write_state) & C64_H_NZCV) ||
			rv_atomic_form(&h, e->art->key.flags))
			return false;
		if (h.effects.write_gpr & (rv_v_bit(w->reg) | rv_v_bit(limit)))
			return false;
		modified |= h.effects.write_gpr;
		unsigned ext = h.word >> 13 & 7u;
		if (h.id == C64_H_V_INDEXED && h.load && h.rm == w->reg && i < w->origin &&
			(ext == C64_SXTW || ext == C64_UXTW) && h.size >= 4 && step <= (4096u >> h.shift))
			bases |= rv_v_bit(h.rn);
	}
	return (bases & ~modified) != 0;
}

/* SIMD can clobber a1 and a2. The other candidates are available only
	when neither the guest map nor an SSA value owns them. */
static unsigned loop_flag_temp(const rv_emitter *e, const c64_ir *u) {
	const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2, R_A1};
	unsigned sreg = 0;
	for (unsigned c = 0; c < (u->vector_prefix ? 4u : 6u) && !sreg; ++c) {
		unsigned cand = cands[c];
		if ((cand == R_A7 && !rv_a7_free(e)) || (cand == R_T3 && !rv_skip_budget(e)))
			continue;
		bool used = cand == e->generation_reg || cand == e->bias_reg || cand == e->hi_win_reg ||
					cand == e->hi_win_cache_reg[0] || cand == e->hi_win_cache_reg[1];
		for (unsigned g = 0; g < 32 && !used; ++g)
			used |= e->art->host[g] == cand;
		for (uint32_t v = 0; v < u->values && !used; ++v)
			used |= e->locations[v] == (int)cand;
		if (!used)
			sreg = cand;
	}
	return sreg;
}

static bool vector_loop_flag_safe(const rv_emitter *e, const c64_ir *u, unsigned ga,
									unsigned gb, bool has_imm, uint32_t flag_origin) {
	uint32_t watch = rv_v_bit(ga) | (has_imm ? 0u : rv_v_bit(gb));
	unsigned cold_before = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!rv_classify_helper(u->origins[i].word, &h) ||
			((h.effects.read_state | h.effects.write_state) & C64_H_NZCV) ||
			rv_atomic_form(&h, e->art->key.flags) || (h.effects.write_gpr & watch))
			return false;
		if (i < flag_origin &&
			(h.count || (!rv_has(e, C64_FAST_FP) && (h.effects.write_state & C64_H_FPSR))))
			++cold_before;
	}
	return cold_before <= 20;
}

void rv_plan_loop_flag(rv_emitter *e, const c64_ir *u) {
	if (e->art->key.exact || !rv_has(e, C64_DIRECT_VA) || !e->fused || e->edge_flags ||
		u->term.tag != C64_CONDITIONAL ||
		(u->entry.value != u->term.target.value && u->entry.value != u->term.next.value))
		return;
	if (u->vector_prefix && !rv_has(e, C64_INDEX_GUARD) &&
		!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES))
		return;
	if (!u->vector_prefix &&
		(!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || c64_ir_flags_killed(u)))
		return;
	const c64_ir_op *fp = &u->ops[e->flag_op];
	if (fp->tag != C64_IR_FLAGS || fp->mode != 1 ||
		(fp->type != C64_I32 && fp->type != C64_I64))
		return;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_tag tag = u->ops[i].tag;
		if (tag == C64_IR_SELECT || tag == C64_IR_COND_FLAGS)
			return;
		if (tag == C64_IR_SIDE_EXIT) {
			if (u->vector_prefix)
				return;
			if (!u->ops[i].mode) {
				if (e->side_flag[i] <= 0)
					return;
				uint32_t sf = (uint32_t)(e->side_flag[i] - 1);
				if (sf >= e->flag_op || e->flag_mode[sf] != 2)
					return;
			}
		} else if ((tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS) && i != e->flag_op) {
			if (u->vector_prefix || i > e->flag_op || e->flag_mode[i] != 2)
				return;
		}
	}
	bool wide = fp->type == C64_I64;
	for (unsigned swap = 0; swap < 2; ++swap) {
		c64_value ind = swap ? fp->b : fp->a;
		c64_value inv = swap ? fp->a : fp->b;
		if (!ind || !inv)
			continue;
		unsigned ra = 0, ga = 32;
		if (e->locations[ind - 1] > 0) {
			ra = (unsigned)e->locations[ind - 1];
			for (unsigned g = 0; g < 32; ++g)
				if (e->art->host[g] == ra) {
					ga = g;
					break;
				}
		}
		if (ga >= 32 && !swap) {
			const c64_ir_op *ind_def = &u->ops[u->definitions[ind - 1]];
			if (ind_def->tag == C64_IR_IMPORT && ind_def->reg < 31 && e->art->host[ind_def->reg] > 0) {
				ga = ind_def->reg;
				ra = e->art->host[ga];
			}
		}
		if (ga >= 32)
			continue;
		bool has_imm = false;
		uint64_t imm = 0;
		unsigned rb = 0, gb = 32;
		if (e->locations[inv - 1] == 0) {
			const c64_ir_op *inv_op = &u->ops[u->definitions[inv - 1]];
			if (inv_op->tag != C64_IR_CONST)
				continue;
			has_imm = true;
			imm = inv_op->imm;
		} else if (e->locations[inv - 1] > 0) {
			rb = (unsigned)e->locations[inv - 1];
			for (unsigned g = 0; g < 32; ++g)
				if (e->art->host[g] == rb) {
					gb = g;
					break;
				}
			if (gb >= 32 || gb == ga)
				continue;
		} else {
			continue;
		}
		uint32_t w_idx = UINT32_MAX, w_cnt = 0;
		bool gb_written = false;
		for (uint32_t i = 0; i < u->count; ++i) {
			if (u->ops[i].tag == C64_IR_WRITE && (!e->dead_write[i] || u->vector_prefix)) {
				if (!has_imm && u->ops[i].reg == gb)
					gb_written = true;
				if (u->ops[i].reg == ga) {
					w_idx = i;
					++w_cnt;
				}
			}
		}
		if (gb_written || w_cnt != 1 ||
			(w_idx >= e->flag_op && u->ops[w_idx].origin != fp->origin) ||
			u->ops[w_idx].type != fp->type)
			continue;
		const c64_ir_op *ind_def = &u->ops[u->definitions[ind - 1]];
		const c64_ir_op *step = &u->ops[u->definitions[u->ops[w_idx].a - 1]];
		bool pre_step = !swap && has_imm && step->tag == C64_IR_SUB && step->type == fp->type &&
						ind == step->a && fp->b == step->b && u->ops[w_idx].origin == fp->origin &&
						e->art->host[ga] == ra;
		bool ind_matches = w_idx < e->flag_op &&
							((ind == u->ops[w_idx].a) ||
							(ind_def->tag == C64_IR_IMPORT && ind_def->reg == ga &&
								u->definitions[ind - 1] > w_idx));
		if (!ind_matches && !pre_step)
			continue;
		if ((step->tag != C64_IR_ADD && step->tag != C64_IR_SUB) || step->type != fp->type)
			continue;
		const c64_ir_op *op_a = &u->ops[u->definitions[step->a - 1]];
		const c64_ir_op *op_b = &u->ops[u->definitions[step->b - 1]];
		if (op_a->tag != C64_IR_IMPORT || op_a->reg != ga || op_b->tag != C64_IR_CONST)
			continue;
		int64_t raw = (int64_t)(wide ? op_b->imm : c64_sign_extend(op_b->imm, 32));
		if (!raw || raw < -2047 || raw > (u->vector_prefix ? 4096 : 2047))
			continue;
		if (step->tag == C64_IR_SUB)
			raw = -raw;
		if (pre_step && !wide && raw != 1 && raw != -1)
			continue;
		bool indexed = false;
		if (u->vector_prefix) {
			if (!pre_step && !wide && !swap && !has_imm && raw > 0 && step->tag == C64_IR_ADD &&
				op_a->type == C64_I32 && !e->dead_write[w_idx] && rv_has(e, C64_INDEX_GUARD) &&
				indexed_word_loop(e, u, w_idx, gb, (unsigned)raw)) {
				indexed = true;
				e->nonneg32_guards |= rv_v_bit(gb);
				e->word_guards &= ~rv_v_bit(ga); /* the unsigned entry comparison covers all 64 bits */
			} else if (!rv_has(e, C64_FAST_FP) || !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) ||
						raw < -2047 || raw > 2047 || (!wide && raw != 1 && raw != -1) ||
						!vector_loop_flag_safe(e, u, ga, gb, has_imm, fp->origin)) {
				continue;
			}
		}
		/* Cold reconstruction subtracts the step with a single ADDI. */
		unsigned sreg = raw > 2048 ? 0 : loop_flag_temp(e, u);
		bool is_fp = false;
		if (!sreg && u->vector_prefix && !indexed && raw >= -2047 && raw <= 2047)
			sreg = RV_LOOP_FLAG_SLOT_REG;
		if (!sreg && !u->vector_prefix) {
			/* f10 is untouched by scalar blocks and preserved by memory_slow. */
			sreg = 10u;
			is_fp = true;
		}
		if (sreg == RV_LOOP_FLAG_SLOT_REG) {
			unsigned src = ra;
			if (!wide && !indexed) {
				rv_extend(e, R_T0, ra, 32, false);
				src = R_T0;
			}
			rv_put(e, rv_s(RV_STORE, 3, R_FRAME, src, RV_LOOP_FLAG_OFF));
		} else if (is_fp) {
			unsigned src = ra;
			if (!wide) {
				rv_extend(e, R_T0, ra, 32, false);
				src = R_T0;
			}
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, 1, 0, sreg, src, 0));
		} else if (u->vector_prefix) {
			/* SIMD owns a1/a2 and may use f10. With no spare register
				keep the address proof but defer NZCV on every iteration. */
			if (sreg) {
				if (wide || indexed)
					rv_move(e, sreg, ra);
				else
					rv_extend(e, sreg, ra, 32, false);
			}
		} else if (wide)
			rv_move(e, sreg, ra);
		else
			rv_extend(e, sreg, ra, 32, false);
		e->loop_flag_sreg = sreg;
		e->loop_flag_is_fp = is_fp;
		e->loop_flag_indexed = indexed;
		e->loop_flag_pre_step = pre_step;
		e->loop_flag_ra = ra;
		e->loop_flag_rb = rb;
		e->loop_flag_write_op = w_idx;
		e->loop_flag_delta = (int)raw;
		e->loop_flag_wide = wide;
		e->loop_flag_swapped = swap != 0;
		e->loop_flag_has_imm = has_imm;
		e->loop_flag_imm = imm;
		return;
	}
	if (u->vector_prefix)
		return;
	/* General strict-inequality self-loop (e.g. linked-list search with CBZ
		before CMP + B.NE): back-edge guarantees ind != inv on every iteration
		after the first, so initializing sreg = inv before the loop and saving
		sreg = ind right before the back-edge distinguishes iteration 1 from
		iteration 2+ in cold fault/side-exit stubs with a single register move. */
	bool taken_back = u->entry.value == u->term.target.value;
	c64_condition back_cond =
		taken_back ? u->term.condition : (c64_condition)(u->term.condition ^ 1u);
	if (back_cond != C64_NE && back_cond != C64_LT && back_cond != C64_GT &&
		back_cond != C64_CC && back_cond != C64_HI)
		return;
	unsigned sreg = loop_flag_temp(e, u);
	if (!sreg)
		return;
	for (unsigned swap = 0; swap < 2; ++swap) {
		c64_value ind = swap ? fp->b : fp->a;
		c64_value inv = swap ? fp->a : fp->b;
		if (!ind || !inv || e->locations[ind - 1] <= 0)
			continue;
		unsigned ra = (unsigned)e->locations[ind - 1];
		bool has_imm = false;
		uint64_t imm = 0;
		unsigned rb = 0, gb = 32;
		if (e->locations[inv - 1] == 0) {
			const c64_ir_op *inv_op = &u->ops[u->definitions[inv - 1]];
			if (inv_op->tag != C64_IR_CONST)
				continue;
			has_imm = true;
			imm = inv_op->imm;
		} else if (e->locations[inv - 1] > 0) {
			rb = (unsigned)e->locations[inv - 1];
			for (unsigned g = 0; g < 32; ++g)
				if (e->art->host[g] == rb) {
					gb = g;
					break;
				}
			if (gb >= 32 || rb == ra)
				continue;
		} else {
			continue;
		}
		bool gb_written = false;
		for (uint32_t i = 0; !has_imm && i < u->count; ++i)
			if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == gb)
				gb_written = true;
		if (gb_written)
			continue;
		if (has_imm)
			rv_li(e, sreg, wide ? imm : (imm & UINT32_MAX));
		else if (wide)
			rv_move(e, sreg, rb);
		else
			rv_extend(e, sreg, rb, 32, false);
		e->loop_flag_sreg = sreg;
		e->loop_flag_save = true;
		e->loop_flag_ra = ra;
		e->loop_flag_rb = rb;
		e->loop_flag_wide = wide;
		e->loop_flag_swapped = swap != 0;
		e->loop_flag_has_imm = has_imm;
		e->loop_flag_imm = imm;
		return;
	}
}

void rv_plan_vector_loop(rv_emitter *e, const c64_ir *u) {
	bool vec_hi_win = !rv_has(e, C64_GUARD) && rv_has(e, C64_RVV) && rv_has(e, C64_HI_VA) &&
					rv_has(e, C64_FAST_STORES) &&
					!(rv_has(e, C64_WIDE_APERTURE) && !rv_has(e, C64_BIASED));
	if (!u->vector_prefix || !rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact ||
		!rv_has(e, C64_DIRECT_VA) || (!rv_has(e, C64_GUARD) && !vec_hi_win) ||
		(u->term.tag != C64_CONDITIONAL && u->term.tag != C64_COMPARE_ZERO) ||
		(u->entry.value != u->term.target.value && u->entry.value != u->term.next.value))
		return;
	bool has_rvv = rv_has(e, C64_RVV);
	bool reads_fpsr = false, has_vxsat = false;
	/* For SIMD blocks only indexed_word_loop sets loop_flag_indexed, even
		when register pressure prevents hoisting the flag recipe. */
	bool counted = e->loop_flag_indexed;
	bool defer_fma = counted;
	/* A scalar memory slow call can return to the loop with a changed FCSR. */
	for (uint32_t j = 0; defer_fma && j < u->count; ++j)
		if (u->ops[j].tag == C64_IR_LOAD || u->ops[j].tag == C64_IR_STORE)
			defer_fma = false;
	uint32_t first_side_exit = u->instructions;
	for (uint32_t j = 0; j < u->count; ++j)
		if (u->ops[j].tag == C64_IR_SIDE_EXIT && u->ops[j].origin < first_side_exit)
			first_side_exit = u->ops[j].origin;
	uint32_t vec_written = 0, vec_read = 0, scalar_touched = 0, indexed_loads = 0;
	uint32_t smem_read = 0, smem_written = 0;
	uint32_t sfp_read = 0, sfp_written = 0, sfp_live_in = 0, sfp_loads = 0, sfp_f32 = 0, sfp_f64 = 0,
			sfp_bad = 0, sfp_no_pin = 0, sfp_uncond_written = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (i == first_side_exit)
			sfp_uncond_written = sfp_written;
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!rv_classify_helper(u->origins[i].word, &h) || h.id == C64_H_ISB)
			return;
		bool native_crypto = rv_v_crypto_native(&h, e->art->key.flags);
		if (rv_atomic_form(&h, e->art->key.flags) && !native_crypto) {
			if (h.id == C64_H_VLDR_LITERAL && (h.size == 4 || h.size == 8)) {
				uint32_t bit = UINT32_C(1) << h.rd;
				scalar_touched |= bit;
				sfp_written |= bit;
				if (h.size == 8)
					sfp_f64 |= bit;
				else
					sfp_f32 |= bit;
				continue;
			}
			return;
		}
		/* The scalar FMA guard dispatches all flags except sticky NX.
			Like the conversions, drain IXC on loop exit or cold recovery. */
		if ((h.effects.read_state & C64_H_FPSR) && h.id != C64_H_SCVTF && h.id != C64_H_UCVTF &&
			!(defer_fma && h.id == C64_H_FMADD) &&
			h.id != C64_H_LANE_SCVTF && h.id != C64_H_LANE_UCVTF && h.id != C64_H_VFP_PRECISION)
			reads_fpsr = true;
		if (!has_rvv && ((h.id >= C64_H_VFADD && h.id <= C64_H_VFMLS) || h.id == C64_H_UQADD_SUB ||
						h.id == C64_H_VFP_PRECISION))
			reads_fpsr = true;
		if (has_rvv && (h.id == C64_H_UQADD_SUB || h.id == C64_H_QXTN || h.id == C64_H_QSHRN ||
						h.id == C64_H_QSHL_IMM || h.id == C64_H_QSHL ||
						h.id == C64_H_SQDMULL || h.id == C64_H_SQDMULL_ELEM ||
						h.id == C64_H_QDMULH || h.id == C64_H_QDMULH_ELEM))
			has_vxsat = true;
		/* FCVTL/N use length to select the half. All four stay in Q registers. */
		bool is_128 = has_rvv && (native_crypto || (h.count && (h.size == 16 || h.lane)) ||
						h.id == C64_H_LD1R ||
						(h.id == C64_H_INS_ELEMENT && h.size == 8 && h.lane_index == 1 && h.second <= 1) ||
						(!h.count && (h.length == 16 || h.length == 8 || h.id == C64_H_VFP_PRECISION) &&
						(rv_vector_form(&h) || (rv_has(e, C64_ZVFH) && rv_zvfh_form(&h)) ||
						(rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ) && rv_fast_fp_vec_form(&h))) &&
						!rv_v_scalar_fp_form(&h)));
		if (is_128) {
			vec_read |= h.effects.read_vec;
			/* A preceding indexed load already made its Q register dirty.
				Keep it pinned through an in-place multiply and the back edge. */
			if (h.id == C64_H_V_INDEXED && h.load)
				indexed_loads |= h.effects.write_vec;
			if (!rv_has(e, C64_FAST_FP) && !h.count && h.id >= C64_H_VFADD && h.id <= C64_H_VFMUL &&
				!(indexed_loads & h.effects.write_vec))
				scalar_touched |= h.effects.write_vec;
			else
				vec_written |= h.effects.write_vec;
			sfp_bad |= h.effects.read_vec | h.effects.write_vec;
			continue;
		}
		if (has_rvv && h.id == C64_H_DUP_SCALAR && (h.size == 4 || h.size == 8)) {
			vec_read |= UINT32_C(1) << h.rn;
			sfp_bad |= UINT32_C(1) << h.rn;
			uint32_t db = UINT32_C(1) << h.rd;
			scalar_touched |= db;
			sfp_written |= db;
			if (h.size == 8)
				sfp_f64 |= db;
			else
				sfp_f32 |= db;
			continue;
		}
		if (h.id == C64_H_INS_ELEMENT && (h.size == 4 || h.size == 8) && h.second == 0) {
			uint32_t db = UINT32_C(1) << h.rd, rb = UINT32_C(1) << h.rn;
			scalar_touched |= db | rb;
			sfp_bad |= db;
			sfp_live_in |= rb & ~sfp_written;
			sfp_read |= rb;
			if (h.size == 8)
				sfp_f64 |= rb;
			else
				sfp_f32 |= rb;
			continue;
		}
		bool is_ldst = h.id == C64_H_LDST2 || h.id == C64_H_LDST3 || h.id == C64_H_LDST4;
		if ((h.count == 1 || h.count == 2) && (h.size == 4 || h.size == 8) && !h.lane &&
			!is_ldst && h.id != C64_H_LD1R) {
			for (unsigned k = 0; k < h.count; ++k) {
				unsigned q = c64_transfer_register(&h, k);
				uint32_t bit = UINT32_C(1) << q;
				if (h.load) {
					sfp_written |= bit;
					smem_written |= bit;
					if (h.count == 1 || (h.count == 2 && rv_has(e, C64_FAST_FP)))
						sfp_loads |= bit;
				} else {
					sfp_live_in |= bit & ~sfp_written;
					sfp_read |= bit;
					smem_read |= bit;
				}
				if (h.size == 8)
					sfp_f64 |= bit;
				else
					sfp_f32 |= bit;
			}
		} else {
			scalar_touched |= h.effects.read_vec | h.effects.write_vec;
			if (!h.count && rv_v_scalar_fp_form(&h) && h.id != C64_H_INS_GPR &&
					h.id != C64_H_INS_ELEMENT &&
					(h.id != C64_H_FCSEL || h.size == 4 || h.size == 8) && h.id != C64_H_FCCMP &&
					h.id != C64_H_HIGH_TO_X && h.id != C64_H_X_TO_HIGH &&
					h.id != C64_H_FADDP_SCALAR && h.id != C64_H_VFMUL_ELEM &&
					h.id != C64_H_VFMLA_ELEM && h.id != C64_H_VFMLS_ELEM) {
				if (h.id == C64_H_FCVT_TO_S) {
					uint32_t rb = UINT32_C(1) << h.rn, wb = UINT32_C(1) << h.rd;
					sfp_live_in |= rb & ~sfp_written;
					sfp_read |= rb;
					sfp_f64 |= rb;
					sfp_written |= wb;
					sfp_f32 |= wb;
				} else if (h.id == C64_H_FCVT_TO_D) {
					uint32_t rb = UINT32_C(1) << h.rn, wb = UINT32_C(1) << h.rd;
					sfp_live_in |= rb & ~sfp_written;
					sfp_read |= rb;
					sfp_f32 |= rb;
					sfp_written |= wb;
					sfp_f64 |= wb;
				} else if (h.id == C64_H_LANE_SCVTF || h.id == C64_H_LANE_UCVTF) {
					sfp_bad |= UINT32_C(1) << h.rn;
					uint32_t db = UINT32_C(1) << h.rd;
					sfp_written |= db;
					if (h.size == 8)
						sfp_f64 |= db;
					else
						sfp_f32 |= db;
				} else {
					uint32_t rv = h.effects.read_vec, wv = h.effects.write_vec;
					sfp_live_in |= rv & ~sfp_written;
					sfp_read |= rv;
					sfp_written |= wv;
					if (h.size == 8)
						sfp_f64 |= rv | wv;
					else
						sfp_f32 |= rv | wv;
					if (!rv_has(e, C64_FAST_FP) && rv_sfp_batchable(h.id) && i + 1 < u->instructions &&
						u->origins[i + 1].opcode == C64_OP_SIMD) {
						c64_helper nh = {0};
						if (rv_classify_helper(u->origins[i + 1].word, &nh) &&
							rv_v_scalar_fp_form(&nh) && rv_sfp_batchable(nh.id) &&
							nh.size == h.size)
							sfp_no_pin |= wv;
					}
				}
			} else {
				sfp_bad |= h.effects.read_vec | h.effects.write_vec;
			}
		}
	}
	if (has_rvv) {
		uint32_t vec_smem = (smem_read | smem_written) & (vec_read | vec_written) & ~scalar_touched;
		vec_read |= smem_read & vec_smem;
		vec_written |= smem_written & vec_smem;
		scalar_touched |= (smem_read | smem_written) & ~vec_smem;
	} else {
		scalar_touched |= smem_read | smem_written;
	}
	e->loop_defers_fflags = !reads_fpsr && !rv_has(e, C64_FAST_FP);
	if (has_vxsat && !reads_fpsr) {
		e->loop_defers_vxsat = true;
		rv_put(e, rv_csr(0, 5, 0, 0x009)); /* clear vxsat once before loop entry */
		e->vxsat_pending = true;
	}
	uint32_t pin = vec_written & ~scalar_touched;
	uint32_t acc_pin = pin & vec_read;
	uint32_t wo_pin = pin & ~vec_read;
	uint32_t ro_pin = vec_read & ~vec_written & ~scalar_touched;
	unsigned max_pin = rv_has(e, C64_FAST_FP) ? 24u : 16u;
	unsigned pinned = 0;
	uint32_t kept = 0, kept_ro = 0;
	for (unsigned q = 0; q < 32 && pinned < max_pin; ++q)
		if (acc_pin & (UINT32_C(1) << q)) {
			kept |= UINT32_C(1) << q;
			++pinned;
		}
	for (unsigned q = 0; q < 32 && pinned < max_pin; ++q)
		if (wo_pin & (UINT32_C(1) << q)) {
			kept |= UINT32_C(1) << q;
			++pinned;
		}
	for (unsigned q = 0; q < 32 && pinned < max_pin; ++q)
		if (ro_pin & (UINT32_C(1) << q)) {
			kept_ro |= UINT32_C(1) << q;
			++pinned;
		}
	if (kept || kept_ro)
		rv_vector_pin(e, kept, kept_ro);
	sfp_bad |= (sfp_f32 & sfp_f64) | kept | kept_ro;
	uint32_t mapped = 0;
	for (unsigned q = 0; q < 32; ++q)
		if (e->f_reg[q])
			mapped |= UINT32_C(1) << q;
	if (first_side_exit == u->instructions)
		sfp_uncond_written = sfp_written;
	/* In counted or fast-FP loops keep unconditionally written scalar loads
		across the back edge. Registers only written after a C64_IR_SIDE_EXIT
		must not enter loop_f_pin: a taken side exit skips the write and leaves
		any non-zero upper lane intact, which would replay forever at entry. */
	if (counted || rv_has(e, C64_FAST_FP))
		sfp_live_in |= sfp_loads & sfp_read;
	if (!e->art->key.exact && rv_has(e, C64_FAST_FP) && !rv_has(e, C64_FP_FZ)) {
		bool no_hi_guard = true;
		for (uint32_t i = 0; i < u->count; ++i)
			if (u->ops[i].tag == C64_IR_LOAD || u->ops[i].tag == C64_IR_STORE ||
				u->ops[i].tag == C64_IR_SIDE_EXIT) {
				no_hi_guard = false;
				break;
			}
		for (uint32_t i = 0; no_hi_guard && u->vector_prefix && i < u->instructions; ++i) {
			if (u->origins[i].opcode != C64_OP_SIMD)
				continue;
			c64_helper h;
			if (!c64_helper_classify(u->origins[i].word, &h) || h.count ||
				!rv_v_scalar_fp_form(&h) ||
				((h.effects.read_state | h.effects.write_state) & (C64_H_MEM | C64_H_FPCR)) ||
				!rv_sfp_batchable(h.id)) {
				no_hi_guard = false;
				break;
			}
		}
		if (no_hi_guard)
			sfp_live_in |= sfp_uncond_written;
	}
	uint32_t f_pin = sfp_uncond_written & sfp_live_in & mapped & ~sfp_bad & ~sfp_no_pin;
	uint32_t f_ro = sfp_read & mapped & ~sfp_written & ~sfp_bad;
	if (rv_has(e, C64_GUARD) && (f_pin || f_ro))
		rv_vector_f_pin(e, f_pin, f_ro, sfp_f64 & (f_pin | f_ro));
}

static unsigned rv_li_cost(const rv_emitter *e, uint64_t v) {
	int low = (int)(v & 4095);
	if (low >= 2048)
		low -= 4096;
	if (v == (uint64_t)(int64_t)low)
		return 1u;
	if (v == c64_sign_extend(v, 32))
		return low ? 2u : 1u;
	if (v <= UINT32_MAX && rv_has(e, C64_ZBA))
		return low ? 3u : 2u;
	return 4u;
}

void rv_plan_loop_consts(rv_emitter *e, const c64_ir *u, bool is_self_loop) {
	if (!is_self_loop || !e->chain || e->art->key.exact)
		return;
	uint64_t vals[12] = {0};
	unsigned scores[12] = {0};
	unsigned nvals = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if (p->tag != C64_IR_CONST || !p->dst || e->omit[p->dst - 1])
			continue;
		uint64_t v = p->imm;
		unsigned cost = rv_li_cost(e, v);
		if (cost < 1u || (cost == 1u && (v == 0 || e->locations[p->dst - 1] != 0)))
			continue;
		if (e->page_base_live && e->page_base_reg) {
			int64_t diff = (int64_t)(v - e->page_base_hi);
			if (diff >= -2048 && diff <= 2047)
				continue;
		}
		unsigned uses = e->uses[p->dst - 1];
		if (!uses)
			continue;
		unsigned gain = (cost - 1u) * uses;
		if (e->locations[p->dst - 1] == 0)
			gain += uses; /* rv_input() returns hoisted reg directly (0 insns in loop). */
		unsigned slot = nvals;
		for (unsigned k = 0; k < nvals; ++k)
			if (vals[k] == v) {
				slot = k;
				break;
			}
		if (slot < 12u) {
			if (slot == nvals) {
				vals[nvals] = v;
				scores[nvals] = 0;
				++nvals;
			}
			scores[slot] += gain;
		}
	}
	if (!nvals)
		return;
	bool clobbers_a2 = u->vector_prefix || !rv_has(e, C64_DIRECT_VA) ||
						(is_self_loop && u->term.tag == C64_CONDITIONAL && !e->fused);
	for (uint32_t i = 0; !clobbers_a2 && i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i])
			continue;
		bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
		if ((p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i]) ||
			(p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred) ||
			(p->tag == C64_IR_SELECT && e->side_flag[i] <= 0)) {
			clobbers_a2 = true;
			break;
		}
	}
	const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2};
	for (unsigned c = 0; c < 5u && e->loop_const_count < 4u; ++c) {
		unsigned cand = cands[c];
		if ((cand == R_A7 && !rv_a7_free(e)) || (cand == R_T3 && !rv_skip_budget(e)) ||
			(cand == R_A2 && clobbers_a2))
			continue;
		bool used = cand == e->generation_reg || cand == e->bias_reg || cand == e->hi_win_reg ||
					cand == e->hi_win_cache_reg[0] || cand == e->hi_win_cache_reg[1] ||
					cand == e->loop_flag_sreg || cand == e->page_base_reg;
		for (unsigned g = 0; g < 32u && !used; ++g)
			used |= e->art->host[g] == cand;
		for (uint32_t v = 0; v < u->values && !used; ++v)
			used |= e->locations[v] == (int)cand;
		if (used)
			continue;
		unsigned best = 12u, best_sc = 0;
		for (unsigned k = 0; k < nvals; ++k)
			if (scores[k] > best_sc) {
				best_sc = scores[k];
				best = k;
			}
		if (best >= 12u || best_sc < 2u)
			break;
		uint64_t val = vals[best];
		scores[best] = 0;
		rv_li(e, cand, val);
		e->loop_const[e->loop_const_count].val = val;
		e->loop_const[e->loop_const_count].reg = (uint8_t)cand;
		++e->loop_const_count;
	}
	e->loop_const_live = e->loop_const_count > 0;
}

