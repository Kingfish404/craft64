#include "compile/backend/rv64/emitter.h"
#include <string.h>

static bool diamond_val_bad(const c64_ir *u, c64_value v, uint32_t op, uint32_t first_dst) {
	if (!v)
		return false;
	uint32_t d = u->definitions[v - 1];
	return d > op && d < first_dst;
}

static bool diamond_load_proven(const rv_emitter *e, const c64_ir *u, uint32_t op, uint32_t ld) {
	const c64_ir_op *q = &u->ops[ld];
	if (q->tag != C64_IR_LOAD)
		return false;
	c64_value base = e->address_base[ld] ? e->address_base[ld] : q->a;
	int16_t disp = e->displacement[ld];
	if (!base)
		return false;
	const c64_ir_op *bdef = &u->ops[u->definitions[base - 1]];
	int base_gpr = -1;
	bool is_const = bdef->tag == C64_IR_CONST;
	uint64_t const_addr = is_const ? bdef->imm + (uint64_t)(int64_t)disp : 0;
	if (bdef->tag == C64_IR_IMPORT && bdef->type == C64_I64) {
		bool unmodified = true;
		for (uint32_t j = 0; j < u->definitions[base - 1]; ++j)
			if (u->ops[j].tag == C64_IR_WRITE && u->ops[j].reg == bdef->reg) {
				unmodified = false;
				break;
			}
		if (unmodified)
			base_gpr = (int)bdef->reg;
	}
	if (u->definitions[base - 1] >= op && base_gpr < 0 && !is_const)
		return false;
	for (uint32_t m = 0; m < op; ++m) {
		const c64_ir_op *pm = &u->ops[m];
		if (pm->tag != C64_IR_LOAD && pm->tag != C64_IR_STORE)
			continue;
		bool inside_prior = false;
		for (uint32_t d = 0; d < m; ++d)
			if (e->diamond_dst[d] && e->diamond_dst[d] > pm->origin) {
				inside_prior = true;
				break;
			}
		if (inside_prior)
			continue;
		c64_value mbase = e->address_base[m] ? e->address_base[m] : pm->a;
		if (!mbase)
			continue;
		if (is_const) {
			const c64_ir_op *mdef = &u->ops[u->definitions[mbase - 1]];
			if (mdef->tag == C64_IR_CONST &&
				mdef->imm + (uint64_t)(int64_t)e->displacement[m] == const_addr &&
				pm->size >= q->size && pm->alignment >= q->alignment)
				return true;
			continue;
		}
		bool same = mbase == base;
		if (!same && base_gpr >= 0) {
			const c64_ir_op *mdef = &u->ops[u->definitions[mbase - 1]];
			same = mdef->tag == C64_IR_IMPORT && mdef->type == C64_I64 &&
					(int)mdef->reg == base_gpr;
		}
		if (same && e->displacement[m] == disp && pm->size >= q->size &&
			pm->alignment >= q->alignment)
			return true;
	}
	return false;
}

void rv_plan_diamonds(rv_emitter *e, const c64_ir *u) {
	memset(e->diamond_dst, 0, u->count * sizeof(e->diamond_dst[0]));
	memset(e->diamond_join, 0, u->instructions * sizeof(e->diamond_join[0]));
	for (uint32_t i = 0; i < u->instructions; ++i) {
		e->diamond_checked[i] = ~UINT32_C(0);
		e->diamond_fpcr[i] = true;
	}
	if (!e->chain || e->art->key.exact || !rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ))
		return;
	for (uint32_t op = 0; op < u->count; ++op) {
		const c64_ir_op *p = &u->ops[op];
		if (p->tag != C64_IR_SIDE_EXIT || e->ccmp_flag[op] > 0)
			continue;
		uint32_t o_dst = 0;
		for (uint32_t o = p->origin + 2; o < u->instructions; ++o)
			if (u->origins[o].pc.value == p->imm) {
				o_dst = o;
				break;
			}
		if (!o_dst)
			continue;
		uint32_t first_dst = op + 1;
		while (first_dst < u->count && u->ops[first_dst].origin < o_dst)
			++first_dst;
		if (first_dst >= u->count)
			continue;
		bool bad = diamond_val_bad(u, u->term.value, op, first_dst);
		if (!bad && u->term.tag == C64_COMPARE_ZERO && u->term.value &&
			e->omit[u->term.value - 1]) {
			const c64_ir_op *td = &u->ops[u->definitions[u->term.value - 1]];
			bad = diamond_val_bad(u, td->a, op, first_dst);
		}
		if (!bad && e->fused && (e->edge_flags || u->term.tag == C64_CONDITIONAL)) {
			if (e->flag_op > op && e->flag_op < first_dst)
				bad = true;
			else {
				const c64_ir_op *fp = &u->ops[e->flag_op];
				bad = diamond_val_bad(u, fp->a, op, first_dst) ||
						diamond_val_bad(u, fp->b, op, first_dst) ||
						diamond_val_bad(u, fp->c, op, first_dst);
				if (!bad && e->term_ccmp && e->side_flag[e->flag_op] > 0) {
					uint32_t fi1 = (uint32_t)(e->side_flag[e->flag_op] - 1);
					const c64_ir_op *fp1 = &u->ops[fi1];
					bad = (fi1 > op && fi1 < first_dst) ||
							diamond_val_bad(u, fp1->a, op, first_dst) ||
							diamond_val_bad(u, fp1->b, op, first_dst) ||
							diamond_val_bad(u, fp1->c, op, first_dst);
				}
			}
		}
		for (uint32_t w = op + 1; !bad && w < first_dst; ++w) {
			if (e->dead_const_end[w] > first_dst || e->fault_zext_end[w] > first_dst)
				bad = true;
		}
		for (uint32_t w = 0; !bad && w < first_dst; ++w) {
			if (e->fault_zext_end[w] > op && e->fault_zext_end[w] <= first_dst) {
				unsigned g = u->ops[w].reg;
				bool overwritten_at_dst = false;
				for (uint32_t k = first_dst; k < u->count; ++k) {
					const c64_ir_op *q = &u->ops[k];
					if (q->tag == C64_IR_WRITE && !e->dead_write[k] && q->reg == g) {
						overwritten_at_dst = true;
						break;
					}
					if (q->tag == C64_IR_IMPORT && !e->omit[q->dst - 1] && q->reg == g)
						break;
					if (q->tag == C64_IR_SIDE_EXIT || q->tag == C64_IR_STORE ||
						(q->tag == C64_IR_LOAD && !diamond_load_proven(e, u, op, k)))
						break;
				}
				if (!overwritten_at_dst)
					bad = true;
			}
		}
		for (uint32_t k = first_dst; !bad && k < u->count; ++k) {
			const c64_ir_op *q = &u->ops[k];
			if (e->dead_write[k] || (e->dead_flags[k] && e->flag_mode[k] != 2) ||
				(q->dst && e->omit[q->dst - 1]))
				continue;
			if (diamond_val_bad(u, q->a, op, first_dst) ||
				diamond_val_bad(u, q->b, op, first_dst) ||
				diamond_val_bad(u, q->c, op, first_dst)) {
				bad = true;
				break;
			}
			if (q->tag == C64_IR_SIDE_EXIT && q->mode && q->a && e->omit[q->a - 1]) {
				const c64_ir_op *td = &u->ops[u->definitions[q->a - 1]];
				if (diamond_val_bad(u, td->a, op, first_dst)) {
					bad = true;
					break;
				}
			}
			if (e->patterns[k].valid &&
				(diamond_val_bad(u, e->patterns[k].a, op, first_dst) ||
				diamond_val_bad(u, e->patterns[k].b, op, first_dst))) {
				bad = true;
				break;
			}
			if (e->sel_fold[k].op &&
				(diamond_val_bad(u, e->sel_fold[k].base, op, first_dst) ||
				diamond_val_bad(u, e->sel_fold[k].delta, op, first_dst))) {
				bad = true;
				break;
			}
			if (e->address_base[k] && diamond_val_bad(u, e->address_base[k], op, first_dst)) {
				bad = true;
				break;
			}
			if (e->side_flag[k] > 0) {
				uint32_t fi = (uint32_t)(e->side_flag[k] - 1);
				const c64_ir_op *fp = &u->ops[fi];
				if ((fi > op && fi < first_dst) ||
					diamond_val_bad(u, fp->a, op, first_dst) ||
					diamond_val_bad(u, fp->b, op, first_dst) ||
					diamond_val_bad(u, fp->c, op, first_dst)) {
					bad = true;
					break;
				}
			}
			if (e->ccmp_flag[k] > 0) {
				uint32_t fi = (uint32_t)(e->ccmp_flag[k] - 1);
				const c64_ir_op *fp = &u->ops[fi];
				if ((fi > op && fi < first_dst) ||
					diamond_val_bad(u, fp->a, op, first_dst) ||
					diamond_val_bad(u, fp->b, op, first_dst) ||
					diamond_val_bad(u, fp->c, op, first_dst)) {
					bad = true;
					break;
				}
			}
		}
		if (bad)
			continue;
		uint32_t written_in_skip = 0, ctx_w_in_skip = 0;
		bool skipped_flag = false;
		for (uint32_t m = op + 1; m < first_dst; ++m)
			if (u->ops[m].tag == C64_IR_WRITE) {
				uint32_t bit = UINT32_C(1) << u->ops[m].reg;
				written_in_skip |= bit;
				if (!e->art->host[u->ops[m].reg] && u->ops[m].type == C64_I32)
					ctx_w_in_skip |= bit;
			}
		if (u->vector_prefix) {
			for (uint32_t o = p->origin + 1; !bad && o < o_dst; ++o) {
				if (u->origins[o].opcode != C64_OP_SIMD)
					continue;
				c64_helper h;
				if (!c64_helper_classify(u->origins[o].word, &h) || h.id == C64_H_ISB ||
					rv_atomic_form(&h, e->art->key.flags) ||
					(h.effects.write_state & C64_H_FPCR)) {
					bad = true;
					break;
				}
				if (h.effects.write_state & C64_H_NZCV)
					skipped_flag = true;
				written_in_skip |= h.effects.write_gpr;
			}
			for (uint32_t o = o_dst; !bad && o < u->instructions; ++o) {
				if (u->origins[o].opcode != C64_OP_SIMD)
					continue;
				if (e->simd_flag[o] > 0) {
					uint32_t fi = (uint32_t)(e->simd_flag[o] - 1);
					const c64_ir_op *fp = &u->ops[fi];
					if ((fi > op && fi < first_dst) ||
						diamond_val_bad(u, fp->a, op, first_dst) ||
						diamond_val_bad(u, fp->b, op, first_dst) ||
						diamond_val_bad(u, fp->c, op, first_dst)) {
						bad = true;
						break;
					}
				}
			}
		}
		for (uint32_t k = first_dst; !bad && ctx_w_in_skip && k < u->count; ++k) {
			const c64_ir_op *q = &u->ops[k];
			if (q->tag != C64_IR_WRITE || e->dead_write[k] || e->art->host[q->reg])
				continue;
			uint32_t bit = UINT32_C(1) << q->reg;
			if (ctx_w_in_skip & bit) {
				if (e->word_store[k])
					bad = true;
				else
					ctx_w_in_skip &= ~bit;
			}
		}
		for (uint32_t o = o_dst; !bad && written_in_skip && o < u->instructions; ++o) {
			if (u->origins[o].opcode == C64_OP_SIMD) {
				c64_helper h;
				if (!c64_helper_classify(u->origins[o].word, &h) ||
					(h.effects.read_gpr & written_in_skip)) {
					bad = true;
					break;
				}
				continue;
			}
			c64_decoded d;
			if (c64_trace_decode(u->origins[o].pc, u->origins[o].word, &u->profile, &d) != C64_DECODED) {
				bad = true;
				break;
			}
			const c64_register rregs[3] = {d.rn, d.rm, d.ra};
			for (unsigned r = 0; r < 3; ++r)
				if ((rregs[r].role == C64_REG_GPR || rregs[r].role == C64_REG_SP) &&
					(written_in_skip & (UINT32_C(1) << rregs[r].index))) {
					bad = true;
					break;
				}
			if (bad)
				break;
			bool reads_rd = (d.info->effects & C64_EFFECT_WRITE) != 0 ||
							d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
							d.info->opcode == C64_OP_MOVK || d.info->opcode == C64_OP_BFM;
			if (reads_rd && (d.rd.role == C64_REG_GPR || d.rd.role == C64_REG_SP) &&
				(written_in_skip & (UINT32_C(1) << d.rd.index))) {
				bad = true;
				break;
			}
			if ((d.info->effects & C64_EFFECT_WRITE) &&
				(d.rt2.role == C64_REG_GPR || d.rt2.role == C64_REG_SP) &&
				(written_in_skip & (UINT32_C(1) << d.rt2.index))) {
				bad = true;
				break;
			}
			if (!reads_rd && !(d.info->effects & C64_EFFECT_FLOW)) {
				if (d.rd.role == C64_REG_GPR || d.rd.role == C64_REG_SP)
					written_in_skip &= ~(UINT32_C(1) << d.rd.index);
				if (d.rt2.role == C64_REG_GPR || d.rt2.role == C64_REG_SP)
					written_in_skip &= ~(UINT32_C(1) << d.rt2.index);
			}
		}
		if (bad || (written_in_skip &
					(e->word_guards | e->nonneg32_guards | e->deferred_zext | e->deferred_zext_iter1)))
			continue;
		for (uint32_t m = op + 1; !skipped_flag && m < first_dst; ++m) {
			c64_ir_tag tg = u->ops[m].tag;
			if (tg == C64_IR_FLAGS || tg == C64_IR_LOGIC_FLAGS || tg == C64_IR_COND_FLAGS) {
				skipped_flag = true;
				break;
			}
		}
		bool op_deferred = false;
		if (!p->mode && e->side_flag[op] > 0) {
			uint32_t fi = (uint32_t)(e->side_flag[op] - 1);
			op_deferred = e->flag_mode[fi] == 2 || (e->fused && fi == e->flag_op);
		}
		if (skipped_flag || op_deferred) {
			bool killed = false, saw_unproven_mem = false;
			uint32_t simd_o = o_dst;
			for (uint32_t k = first_dst; k < u->count; ++k) {
				const c64_ir_op *q = &u->ops[k];
				while (u->vector_prefix && simd_o < q->origin) {
					if (u->origins[simd_o].opcode == C64_OP_SIMD) {
						c64_helper h;
						if (!c64_helper_classify(u->origins[simd_o].word, &h) ||
							(h.effects.read_state & C64_H_NZCV)) {
							saw_unproven_mem = true;
							break;
						}
						if (h.count || (h.effects.read_state & (C64_H_FPCR | C64_H_MEM)) ||
							(h.effects.write_state & C64_H_MEM))
							saw_unproven_mem = true;
						if (h.effects.write_state & C64_H_NZCV) {
							killed = true;
							break;
						}
					}
					++simd_o;
				}
				if (killed || saw_unproven_mem)
					break;
				if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS) {
					killed = true;
					break;
				}
				if (q->tag == C64_IR_SELECT || q->tag == C64_IR_COND_FLAGS ||
					(q->tag == C64_IR_SIDE_EXIT && !q->mode))
					break;
				if (q->tag == C64_IR_STORE ||
					(q->tag == C64_IR_LOAD && !diamond_load_proven(e, u, op, k)))
					saw_unproven_mem = true;
			}
			if (!killed || saw_unproven_mem)
				continue;
		}
		e->diamond_dst[op] = (uint16_t)o_dst;
		e->diamond_join[o_dst] = true;
	}
}

bool rv_try_branchless_diamond(rv_emitter *e, const c64_ir *u, uint32_t op, bool is_self_loop,
									uint32_t *next_op, uint32_t *next_i) {
	if (!is_self_loop)
		return false;
	const c64_ir_op *p = &u->ops[op];
	uint32_t o_dst = e->diamond_dst[op];
	if (!o_dst || p->tag != C64_IR_SIDE_EXIT || p->mode || e->side_flag[op] <= 0 ||
		e->ccmp_flag[op] > 0)
		return false;
	uint32_t fi = (uint32_t)(e->side_flag[op] - 1);
	if (e->flag_mode[fi] != 2)
		return false;
	if (op + 1 >= u->count || u->ops[op + 1].origin == p->origin)
		return false;
	for (uint32_t o = p->origin + 1; o < o_dst; ++o)
		if (e->diamond_join[o] || u->origins[o].opcode == C64_OP_SIMD)
			return false;
	uint32_t first_dst = op + 1;
	while (first_dst < u->count && u->ops[first_dst].origin < o_dst)
		++first_dst;
	if (first_dst >= u->count)
		return false;
	struct {
		unsigned g, rd, rb;
		bool is_sub, is_one;
	} upd[2];
	unsigned nupd = 0;
	uint32_t written_regs = 0;
	for (uint32_t k = op + 1; k < first_dst; ++k) {
		const c64_ir_op *q = &u->ops[k];
		if (e->dead_write[k] || e->dead_flags[k] || (q->dst && e->omit[q->dst - 1]))
			continue;
		if (q->tag == C64_IR_CONST)
			continue;
		if (q->tag == C64_IR_IMPORT && e->art->host[q->reg] &&
			e->locations[q->dst - 1] == (int)e->art->host[q->reg])
			continue;
		if ((q->tag == C64_IR_ADD || q->tag == C64_IR_SUB) && q->type == C64_I64 &&
			!e->patterns[k].valid && k + 1 < first_dst &&
			u->ops[k + 1].tag == C64_IR_WRITE && u->ops[k + 1].a == q->dst &&
			!e->dead_write[k + 1] && nupd < 2) {
			unsigned g = u->ops[k + 1].reg;
			unsigned r = e->art->host[g];
			if (!r || r == R_A1 || r == R_T0 || r == R_T1 ||
				(written_regs & (UINT32_C(1) << r)) ||
				e->locations[q->a - 1] != (int)r || e->locations[q->dst - 1] != (int)r ||
				e->last[q->dst - 1] != k + 1)
				return false;
			const c64_ir_op *db = &u->ops[u->definitions[q->b - 1]];
			if (db->tag == C64_IR_CONST && db->imm == 1) {
				upd[nupd].g = g;
				upd[nupd].rd = r;
				upd[nupd].rb = 0;
				upd[nupd].is_sub = q->tag == C64_IR_SUB;
				upd[nupd].is_one = true;
				++nupd;
			} else if (e->locations[q->b - 1] > 0) {
				unsigned rb = (unsigned)e->locations[q->b - 1];
				if (rb == r || rb == R_A1 || rb == R_T0 || rb == R_T1 ||
					(written_regs & (UINT32_C(1) << rb)))
					return false;
				upd[nupd].g = g;
				upd[nupd].rd = r;
				upd[nupd].rb = rb;
				upd[nupd].is_sub = q->tag == C64_IR_SUB;
				upd[nupd].is_one = false;
				++nupd;
			} else {
				return false;
			}
			written_regs |= UINT32_C(1) << r;
			++k;
			continue;
		}
		return false;
	}
	if (!nupd)
		return false;
	rv_compare_predicate(e, &u->ops[fi], p->condition);
	e->pred_flag_op = 0;
	e->a0_val = 0;
	rv_addi(e, R_T0, rv_bool(e), -1);
	for (unsigned j = 0; j < nupd; ++j) {
		if (upd[j].is_one) {
			rv_alu(e, upd[j].rd, 0, upd[j].rd, R_T0, upd[j].is_sub ? 0u : 32u);
		} else {
			rv_alu(e, R_T1, 7, upd[j].rb, R_T0, 0);
			rv_alu(e, upd[j].rd, 0, upd[j].rd, R_T1, upd[j].is_sub ? 32u : 0u);
		}
		e->checked_gpr &= ~(UINT32_C(1) << upd[j].g);
		e->aligned_bases &= ~(UINT32_C(1) << upd[j].g);
		e->vec_idx_count = 0;
		e->written_gpr |= UINT32_C(1) << upd[j].g;
	}
	*next_op = first_dst;
	*next_i = o_dst - 1;
	return true;
}
