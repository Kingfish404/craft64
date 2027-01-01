#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"
#include <string.h>

static bool val_upper_zero(const rv_emitter *e, c64_value v) {
	if (!v)
		return true;
	if (!e->low_only[v - 1])
		return e->upper[v - 1] == C64_UPPER_ZERO;
	uint32_t def = e->unit->definitions[v - 1];
	const c64_ir_op *d = &e->unit->ops[def];
	if (d->tag == C64_IR_CONST && d->imm <= UINT32_MAX)
		return true;
	if (d->tag == C64_IR_LOAD && d->size <= 4 && !e->signed_load[def])
		return true;
	if (d->tag == C64_IR_IMPORT && d->type == C64_I32 &&
		(!e->art->host[d->reg] || e->canonical_import[v - 1]))
		return true;
	return false;
}

static bool narrow_result(const c64_ir *u, const c64_ir_op *p) {
	switch (p->tag) {
	case C64_IR_IMPORT:
	case C64_IR_LOAD:
	case C64_IR_CONST:
	case C64_IR_AND:
	case C64_IR_OR:
	case C64_IR_XOR:
		return true;
	case C64_IR_EXTEND:
		return !p->mode && p->bits <= 32;
	case C64_IR_LSR:
		return p->imm != 0;
	case C64_IR_UNARY:
		return p->mode != C64_REVERSE_BITS;
	case C64_IR_BITFIELD:
		return p->mode == C64_FIELD_UNSIGNED &&
				(p->imm <= p->bits ||
				(p->type == C64_I32 && (p->bits + 1u) + (32u - (unsigned)p->imm) < 32u));
	case C64_IR_SELECT:
		if (p->mode == C64_SELECT)
			return true;
		if (p->mode == C64_INCREMENT) {
			bool az = !p->a || (u->ops[u->definitions[p->a - 1]].tag == C64_IR_CONST &&
								u->ops[u->definitions[p->a - 1]].imm == 0);
			bool bz = !p->b || (u->ops[u->definitions[p->b - 1]].tag == C64_IR_CONST &&
								u->ops[u->definitions[p->b - 1]].imm == 0);
			return az && bz;
		}
		return false;
	default:
		return false;
	}
}
static bool immediate(const c64_ir *u, const c64_ir_op *p, int *imm, unsigned *f) {
	if (!p->b || u->ops[u->definitions[p->b - 1]].tag != C64_IR_CONST)
		return false;
	uint64_t k = u->ops[u->definitions[p->b - 1]].imm;
	switch (p->tag) {
	case C64_IR_SUB:
		k = 0 - k;
		[[fallthrough]];
	case C64_IR_ADD:
		*f = 0;
		break;
	case C64_IR_AND:
		*f = 7;
		break;
	case C64_IR_OR:
		*f = 6;
		break;
	case C64_IR_XOR:
		*f = 4;
		break;
	default:
		return false;
	}
	if (p->type == C64_I32)
		k = c64_sign_extend(k, 32);
	if (k != c64_sign_extend(k, 12))
		return false;
	*imm = (int)(int64_t)k;
	return true;
}

static void operation(rv_emitter *e, const c64_ir_op *p) {
	if (p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS || p->tag == C64_IR_COND_FLAGS)
		e->fcmp_deferred = false;
	if (e->dead_write[p - e->unit->ops] || e->dead_flags[p - e->unit->ops])
		return;
	if (p->dst && e->omit[p->dst - 1])
		return;
	if (e->chain && p->tag == C64_IR_CONST && !e->locations[p->dst - 1])
		return;
	if (e->fused && (size_t)(p - e->unit->ops) == e->flag_op) {
		if (!e->edge_flags && e->unit->term.tag != C64_CONDITIONAL) {
			e->a0_val = 0;
			e->t0_hi_live = false;
			rv_defer_flags(e, p);
		}
		return;
	}
	if ((p->tag == C64_IR_FLAGS || p->tag == C64_IR_LOGIC_FLAGS) &&
		e->flag_mode[p - e->unit->ops] == 1) {
		e->a0_val = 0;
		e->t0_hi_live = false;
		rv_defer_flags(e, p);
		return;
	}
	size_t op_idx = (size_t)(p - e->unit->ops);
	uint32_t op_start = e->art->word_count;
	bool a0_reuse =
		e->chain &&
		(p->tag == C64_IR_WRITE ||
		(p->tag == C64_IR_SIDE_EXIT && p->mode != 0 && !e->diamond_dst[op_idx]) ||
		(p->tag >= C64_IR_ADD && p->tag <= C64_IR_XOR) ||
		(p->tag >= C64_IR_LSL && p->tag <= C64_IR_ASR) ||
		(p->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) ||
		p->tag == C64_IR_EXTEND ||
		((p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE) && rv_has(e, C64_DIRECT_VA) &&
			!e->art->key.exact && !rv_has(e, C64_BIASED) && !e->displacement[op_idx]));
	if (!a0_reuse)
		e->a0_val = 0;
	unsigned rd = p->dst && e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
	if (p->tag != C64_IR_SELECT && (p->tag != C64_IR_WRITE || e->art->host[p->reg] == R_A1))
		e->pred_flag_op = 0;
	unsigned result = R_A0;
	const struct rv_pattern *pattern = &e->patterns[op_idx];
	unsigned f;
	int imm;
	if (pattern->valid) {
		e->t0_hi_live = false;
		unsigned a, b;
		if (p->type == C64_I32 && (pattern->op == RV_MIN || pattern->op == RV_MAX)) {
			const c64_ir_op *da = &e->unit->ops[e->unit->definitions[pattern->a - 1]];
			const c64_ir_op *db = &e->unit->ops[e->unit->definitions[pattern->b - 1]];
			if (da->tag == C64_IR_CONST && !e->locations[pattern->a - 1]) {
				rv_li(e, R_T0, (uint64_t)(int64_t)(int32_t)da->imm);
			} else {
				a = rv_input(e, pattern->a, R_T0);
				rv_extend(e, R_T0, a, 32, true);
			}
			if (db->tag == C64_IR_CONST && !e->locations[pattern->b - 1]) {
				rv_li(e, R_T1, (uint64_t)(int64_t)(int32_t)db->imm);
			} else {
				b = rv_input(e, pattern->b, R_T1);
				rv_extend(e, R_T1, b, 32, true);
			}
			a = R_T0;
			b = R_T1;
		} else {
			a = rv_input(e, pattern->a, R_T0);
			b = pattern->b ? rv_input(e, pattern->b, R_T1) : pattern->immediate;
			if (pattern->op == RV_CZERO_EQZ) {
				if (pattern->immediate == 0)
					rv_put(e, rv_i(RV_IMM, R_T1, 7, b, 1));
				else
					rv_put(e, rv_scalar(RV_BEXTI, R_T1, b, pattern->immediate));
				b = R_T1;
			}
		}
		rv_put(e, rv_scalar(pattern->op, rd, a, b));
		result = rd;
	} else if (p->tag == C64_IR_AND && e->unit->ops[e->unit->definitions[p->b - 1]].tag == C64_IR_CONST &&
				(e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT16_MAX ||
				e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT32_MAX)) {
		e->t0_hi_live = false;
		unsigned bits = e->unit->ops[e->unit->definitions[p->b - 1]].imm == UINT16_MAX ? 16u : 32u;
		rv_extend(e, rd, rv_input(e, p->a, R_T0), bits, false);
		result = rd;
	} else if (immediate(e->unit, p, &imm, &f)) {
		e->t0_hi_live = false;
		unsigned a = rv_input(e, p->a, R_T0);
		rv_put(e, rv_i(p->type == C64_I32 && f == 0 ? RV_IMMW : RV_IMM, rd, f, a, imm));
		result = rd;
	} else {
		c64_value base = e->address_base[op_idx];
		const struct rv_sel_fold *sf = &e->sel_fold[op_idx];
		bool sf_inc1 = sf->op == RV_SF_ADD &&
						e->unit->ops[e->unit->definitions[sf->delta - 1]].tag == C64_IR_CONST &&
						e->unit->ops[e->unit->definitions[sf->delta - 1]].imm == 1;
		unsigned a = 0;
		bool const_mem = false;
		e->const_mem_disp = 0;
		e->const_mem_active = false;
		if ((p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE) && e->chain &&
			rv_has(e, C64_DIRECT_VA) && !rv_has(e, C64_BIASED) &&
			rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
			e->guarded[op_idx]) {
			c64_value av = base ? base : p->a;
			if (!e->locations[av - 1]) {
				const c64_ir_op *ad = &e->unit->ops[e->unit->definitions[av - 1]];
				uint64_t addr = ad->imm + (uint64_t)(int64_t)e->displacement[op_idx];
				if (ad->tag == C64_IR_CONST && addr < rv_aperture(e) &&
					(p->alignment <= 1 || (addr & (p->alignment - 1)) == 0) &&
					(!rv_has(e, C64_STRICT_ALIGN) || p->size <= 1 || (addr & (p->size - 1)) == 0)) {
					uint64_t hi = (addr + 0x800u) & ~UINT64_C(0xfff);
					int64_t lo = (int64_t)(addr - hi);
					if ((int64_t)(int32_t)hi == (int64_t)hi && lo >= -2048 && lo <= 2047) {
						if (e->page_base_reg && hi == e->page_base_hi) {
							a = e->page_base_reg;
							e->const_mem_disp = (int)lo;
							e->const_mem_active = true;
							const_mem = true;
						} else if (e->loop_const_live) {
							for (unsigned k = 0; k < e->loop_const_count; ++k) {
								int64_t diff = (int64_t)(addr - e->loop_const[k].val);
								if (diff >= -2048 && diff <= 2047) {
									a = e->loop_const[k].reg;
									e->const_mem_disp = (int)diff;
									e->const_mem_active = true;
									const_mem = true;
									break;
								}
							}
						}
						if (!const_mem && lo != 0 && rv_has(e, C64_FAST_LUI_MEM)) {
							if (!e->t0_hi_live || e->t0_hi != hi) {
								rv_put(e, rv_u(RV_LUI, R_T0, (unsigned)(hi >> 12) & 0xfffffu));
								e->t0_hi_live = true;
								e->t0_hi = hi;
							}
							a = R_T0;
							e->const_mem_disp = (int)lo;
							e->const_mem_active = true;
							const_mem = true;
						}
					}
				}
			}
		}
		bool keep_t0 = const_mem || (p->tag == C64_IR_WRITE && e->art->host[p->reg] &&
									!(!e->locations[p->a - 1] &&
									e->unit->ops[e->unit->definitions[p->a - 1]].tag == C64_IR_CONST) &&
									e->locations[p->a - 1] > 0);
		if (!keep_t0)
			e->t0_hi_live = false;
		unsigned r = (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) ? e->art->host[p->reg] : 0;
		bool const_write = p->tag == C64_IR_WRITE && r && !e->locations[p->a - 1] &&
							e->unit->ops[e->unit->definitions[p->a - 1]].tag == C64_IR_CONST;
		if (!const_mem && !const_write)
			a = rv_input(e, base ? base : sf->op ? sf->base : p->a, R_T0);
		unsigned b = rv_input(e, sf->op ? (sf_inc1 ? 0 : sf->delta) : p->b, R_T1);
		uint32_t start = e->art->word_count;
		switch (p->tag) {
		case C64_IR_IMPORT:
			if (p->type == C64_I64) {
				e->gpr_val[p->reg] = p->dst;
				if (e->checked_gpr & (UINT32_C(1) << p->reg))
					e->checked_val[p->dst - 1] = true;
			}
			if (e->preloaded_import[p->dst - 1]) {
				result = rd;
				break;
			}
			if (r)
				rv_extend(e, rd, r, e->low_only[p->dst - 1] || e->canonical_import[p->dst - 1]
										? 64 : c64_ir_width(p->type), false);
			else
				rv_put(e, rv_i(RV_LOAD, rd, p->type == C64_I32 ? 6u : 3u, rv_ctx(e), p->reg * 8));
			result = rd;
			break;
		case C64_IR_WRITE:
			e->written_gpr |= UINT32_C(1) << p->reg;
			e->checked_gpr &= ~(UINT32_C(1) << p->reg);
			e->aligned_bases &= ~(UINT32_C(1) << p->reg);
			for (unsigned hk = 0; hk < 2u; ++hk) {
				if (p->type == C64_I64 && p->a && p->a == e->hi_win_cached_val[hk])
					e->hi_win_cached_gpr[hk] = (uint8_t)p->reg;
				else if (p->reg == e->hi_win_cached_gpr[hk])
					e->hi_win_cached_gpr[hk] = 32;
			}
			for (unsigned vk = 0; vk < e->vec_idx_count;) {
				unsigned rn = e->vec_idx_key[vk] & 31u;
				unsigned rm = (e->vec_idx_key[vk] >> 5) & 31u;
				if (rn == p->reg || rm == p->reg)
					e->vec_idx_key[vk] = e->vec_idx_key[--e->vec_idx_count];
				else
					++vk;
			}
			e->gpr_val[p->reg] = p->type == C64_I64 ? p->a : 0;
			uint32_t wbit = UINT32_C(1) << p->reg;
			if (p->type == C64_I32) {
				uint32_t widx = (uint32_t)(p - e->unit->ops);
				if (!e->word_store[widx] && !e->dead_write[widx] && !(e->deferred_zext & wbit))
					e->zero32_gpr |= wbit;
				else
					e->zero32_gpr &= ~wbit;
			} else if (rv_is_zero32(e, p->a)) {
				e->zero32_gpr |= wbit;
			} else {
				e->zero32_gpr &= ~wbit;
			}
			if (p->type == C64_I64) {
				const c64_ir_op *wd = &e->unit->ops[e->unit->definitions[p->a - 1]];
				if (e->checked_val[p->a - 1] ||
					(wd->tag == C64_IR_CONST && wd->imm < rv_aperture(e)))
					e->checked_gpr |= UINT32_C(1) << p->reg;
			}
			if (p->reg == 31) {
				uint32_t widx1 = (uint32_t)(p - e->unit->ops) + 1u;
				if (e->sp_safe_write == widx1 || e->sp_safe_write2 == widx1)
					e->checked_gpr |= UINT32_C(1) << 31;
			}
			if (r) {
				if (const_write) {
					uint64_t cval = e->unit->ops[e->unit->definitions[p->a - 1]].imm;
					rv_li(e, r, p->type == C64_I32 ? (cval & UINT32_MAX) : cval);
				} else
					rv_move(e, r, a);
			} else if (e->word_store[p - e->unit->ops])
				rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), a, p->reg * 8));
			else if (p->type == C64_I32 && e->low_only[p->a - 1] && !rv_is_zero32(e, p->a)) {
				rv_extend(e, R_T0, a, 32, false);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, p->reg * 8));
			} else
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), a, p->reg * 8));
			break;
		case C64_IR_FLAGS:
		case C64_IR_COND_FLAGS:
		case C64_IR_LOGIC_FLAGS:
			if (e->flag_mode[p - e->unit->ops] == 1)
				rv_defer_flags(e, p);
			else
				rv_flags(e, p, a, b, rv_input(e, p->c, R_T2));
			break;
		case C64_IR_SIDE_EXIT:
			rv_side_exit(e, p);
			break;
		case C64_IR_LOAD:
		case C64_IR_STORE:
			rv_memory(e, p, a, b);
			memset(e->v_bcast, 0, sizeof(e->v_bcast));
			e->const_mem_disp = 0;
			e->const_mem_active = false;
			if (e->chain)
				result = rd;
			break;
		case C64_IR_EXTEND:
			if ((!p->mode && p->bits == 32 &&
				(e->low_only[p->dst - 1] ||
					(!e->low_only[p->a - 1] && e->upper[p->a - 1] == C64_UPPER_ZERO))) ||
				(p->mode && p->bits == 32 && rv_is_sign32(e, p->a))) {
				if (e->locations[p->dst - 1] == e->locations[p->a - 1] && e->locations[p->dst - 1] != 0) {
					if (e->a0_val == p->a && e->locations[p->dst - 1] < 0)
						e->a0_val = p->dst;
					return;
				}
				result = a;
				break;
			}
			uint32_t adef = e->unit->definitions[p->a - 1];
			if (p->mode && e->signed_load[adef] && p->bits == 8u * e->unit->ops[adef].size) {
				result = a;
				break;
			}
			[[fallthrough]];
		default:
			result = rv_integer(e, p, rd, a, b);
			if (result == R_A0 && e->art->word_count == start + 1 &&
				(e->art->words[start] >> 7 & 31) == R_A0) {
				e->art->words[start] = (e->art->words[start] & ~(31u << 7)) | (rd << 7);
				result = rd;
			}
			break;
		}
	}
	if (p->dst) {
		if (e->locations[p->dst - 1] == R_A1)
			e->pred_flag_op = 0;
		bool andn_clean = pattern->valid &&
							(pattern->op == RV_ANDN || pattern->op == RV_CZERO_EQZ) &&
							val_upper_zero(e, pattern->a);
		bool dirty_bitwise = false;
		if (!pattern->valid && p->type == C64_I32 && !e->low_only[p->dst - 1]) {
			bool neg_imm = false;
			if (p->b && e->unit->ops[e->unit->definitions[p->b - 1]].tag == C64_IR_CONST) {
				uint64_t sk = c64_sign_extend(e->unit->ops[e->unit->definitions[p->b - 1]].imm, 32);
				neg_imm = (int64_t)sk < 0 && sk == c64_sign_extend(sk, 12);
			}
			if (p->tag == C64_IR_AND)
				dirty_bitwise = neg_imm ? !val_upper_zero(e, p->a)
										: (!val_upper_zero(e, p->a) && !val_upper_zero(e, p->b));
			else if (p->tag == C64_IR_OR || p->tag == C64_IR_XOR)
				dirty_bitwise = neg_imm || !val_upper_zero(e, p->a) || !val_upper_zero(e, p->b);
			else if (p->tag == C64_IR_SELECT && p->mode == C64_SELECT && !e->sel_fold[op_idx].op)
				dirty_bitwise = !val_upper_zero(e, p->a) || !val_upper_zero(e, p->b);
		}
		bool nonneg_add32 = false;
		if (p->type == C64_I32 && p->tag == C64_IR_ADD && !pattern->valid && p->a && p->b) {
			/* word_loop_guards bounds the final update too. ADDIW already
				has the required zero upper word on every admitted path. */
			if (e->unit->vector_prefix && e->loop_flag_indexed &&
				e->unit->ops[e->loop_flag_write_op].a == p->dst)
				nonneg_add32 = true;
			uint32_t da = e->unit->definitions[p->a - 1];
			const c64_ir_op *oa = &e->unit->ops[da];
			const c64_ir_op *db = &e->unit->ops[e->unit->definitions[p->b - 1]];
			bool is_s8 = (e->signed_load[da] && oa->size == 1) ||
						(oa->tag == C64_IR_EXTEND && oa->mode && oa->bits == 8);
			if (is_s8 && db->tag == C64_IR_CONST && db->imm >= 128 && db->imm <= 0x7fffff00u)
				nonneg_add32 = true;
		}
		if (p->type == C64_I32 && !e->low_only[p->dst - 1] && !nonneg_add32 &&
			(!narrow_result(e->unit, p) || dirty_bitwise ||
			(pattern->valid &&
				(pattern->op == RV_ORN || pattern->op == RV_XNOR ||
				((pattern->op == RV_ANDN || pattern->op == RV_CZERO_EQZ) && !andn_clean) ||
				pattern->op == RV_MIN || pattern->op == RV_MAX || pattern->op == RV_SH1ADD ||
				pattern->op == RV_SH2ADD || pattern->op == RV_SH3ADD || pattern->op == RV_RORIW)))) {
			rv_extend(e, rd, result, 32, false);
			result = rd;
		}
		bool skip_spill = false;
		if (e->chain && e->locations[p->dst - 1] < 0 && result == R_A0 &&
			e->uses[p->dst - 1] == 1 && !e->art->key.exact) {
			const c64_ir *u = e->unit;
			uint32_t last_use = e->last[p->dst - 1];
			if (last_use > op_idx && last_use < u->count) {
				uint32_t nxt = (uint32_t)op_idx + 1u;
				while (nxt < last_use) {
					const c64_ir_op *q = &u->ops[nxt];
					if (e->dead_write[nxt] || e->dead_flags[nxt] ||
						(q->dst && e->omit[q->dst - 1]) ||
						(q->tag == C64_IR_CONST && !e->locations[q->dst - 1])) {
						++nxt;
						continue;
					}
					break;
				}
				if (nxt == last_use) {
					const c64_ir_op *q = &u->ops[nxt];
					bool ok_tag = q->tag == C64_IR_WRITE ||
								(q->tag >= C64_IR_ADD && q->tag <= C64_IR_XOR) ||
								(q->tag >= C64_IR_LSL && q->tag <= C64_IR_ASR) ||
								(q->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) ||
								(q->tag == C64_IR_EXTEND && e->locations[q->dst - 1] >= 0) ||
								(q->tag == C64_IR_SIDE_EXIT && q->mode != 0 && !e->diamond_dst[nxt]);
					bool store_orig = q->origin != p->origin &&
									(c64_opcode_metadata(u->origins[p->origin].opcode)->effects &
										C64_EFFECT_WRITE) != 0;
					if (ok_tag && !store_orig && !e->diamond_join[q->origin]) {
						bool barrier = false;
						for (uint32_t o = p->origin + 1u; o <= q->origin; ++o) {
							if (e->diamond_join[o] ||
								(u->vector_prefix && u->origins[o].opcode == C64_OP_SIMD)) {
								barrier = true;
								break;
							}
						}
						if (!barrier)
							skip_spill = true;
					}
				}
			}
		}
		if (!skip_spill)
			rv_output(e, p->dst, result);
		if (e->chain && e->locations[p->dst - 1] < 0 && result == R_A0)
			e->a0_val = p->dst;
		else if (e->art->word_count != op_start)
			e->a0_val = 0;
	} else if (p->tag != C64_IR_WRITE) {
		e->a0_val = 0;
	}
}

static void terminate(rv_emitter *e, const c64_ir *u) {
	const c64_terminator *t = &u->term;
	unsigned value = rv_input(e, t->value, R_T0);
	unsigned kind = C64_EXIT_BRANCH;
	if (t->tag == C64_CONDITIONAL || t->tag == C64_COMPARE_ZERO) {
		unsigned yes = 1;
		if (t->tag == C64_CONDITIONAL) {
			rv_predicate(e, t->condition);
			value = R_A5;
		} else
			yes = t->nonzero ? 1u : 0u;
		uint32_t taken = rv_edge(e, rv_b(yes, value, 0, 0));
		rv_li(e, R_A1, t->next.value);
		rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)u->instructions << 8);
		uint32_t done = rv_edge(e, rv_j(0, 0));
		rv_bind(e, taken, rv_offset(e));
		rv_li(e, R_A1, t->target.value);
		rv_li(e, R_A0, C64_EXIT_BRANCH | (uint64_t)u->instructions << 8);
		rv_bind(e, done, rv_offset(e));
	} else {
		if (t->tag == C64_INDIRECT)
			rv_move(e, R_A1, value);
		else
			rv_li(e, R_A1, t->tag == C64_DIRECT ? t->target.value : t->next.value);
		if (t->tag == C64_SYSCALL)
			kind = C64_EXIT_SYSCALL;
		if (t->tag == C64_FALLTHROUGH)
			kind = C64_EXIT_BLOCK;
		rv_li(e, R_A0, kind | (uint64_t)u->instructions << 8);
	}
	rv_put(e, rv_s(RV_STORE, 3, R_CTX, R_A1, offsetof(c64_guest_context, pc)));
}


static void emit_sp_write_guard(rv_emitter *e, uint32_t op, uint32_t origin) {
	if (e->sp_cold_count >= 8u) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	unsigned spr = e->art->host[31];
	if (spr) {
		rv_shift_i(e, R_T0, spr, rv_aperture_bits(e), C64_SHIFT_LSR);
	} else {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), 31 * 8));
		rv_shift_i(e, R_T0, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
	}
	e->sp_cold[e->sp_cold_count++] = (typeof(e->sp_cold[0])){
		.branch = rv_edge(e, rv_b(1, R_T0, 0, 0)),
		.tramp = UINT32_MAX,
		.op = op,
		.origin = origin,
		.q_dirty = e->q_dirty,
		.f_dirty = e->f_dirty,
		.f_double = e->f_double,
		.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
		.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat};
	if (rv_has(e, C64_GUARD))
		e->checked_gpr |= UINT32_C(1) << 31;
}

void rv_select(rv_emitter *e, const c64_ir *u) {
	if (e->chain) {
		uint32_t exits[33];
		if (e->generation_reg)
			rv_put(e, rv_i(RV_LOAD, e->generation_reg, 3, R_FRAME, offsetof(c64_native_frame, generations)));
		if (e->bias_reg)
			rv_put(e, rv_i(RV_LOAD, e->bias_reg, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		if (e->hi_win_reg && !(e->hi_win_reg == R_A7 && rv_a7_hi_win(e)))
			rv_put(e, rv_i(RV_LOAD, e->hi_win_reg, 3, R_FRAME, RV_HI_WIN_OFF));
		e->hi_win_cached_val[0] = e->hi_win_cached_val[1] = 0;
		e->hi_win_cached_gpr[0] = e->hi_win_cached_gpr[1] = 32;
		e->hi_win_cache_lru = 0;
		bool skip_t3 = rv_no_budget_count(e);
		bool is_self_loop =
			(u->term.tag == C64_CONDITIONAL || u->term.tag == C64_COMPARE_ZERO) &&
			(u->entry.value == u->term.target.value || u->entry.value == u->term.next.value);
		e->hoist_t3 = rv_skip_budget(e);
		rv_plan_loop_flag(e, u);
		rv_plan_page_base(e, u, is_self_loop);
		rv_plan_loop_consts(e, u, is_self_loop);
		rv_plan_vector_loop(e, u);
		rv_plan_diamonds(e, u);
		if (!e->art->key.exact && rv_has(e, C64_FAST_FP)) {
			bool writes_fpcr = false;
			for (uint32_t i = 0; u->vector_prefix && i < u->instructions; ++i) {
				c64_helper h;
				if (u->origins[i].opcode == C64_OP_SIMD &&
					(!rv_classify_helper(u->origins[i].word, &h) ||
					(h.effects.write_state & C64_H_FPCR))) {
					writes_fpcr = true;
					break;
				}
			}
			if (!writes_fpcr)
				e->fpcr_checked = true;
		}
		unsigned guards = rv_entry_guards(e, u, exits);
		/* rv_entry_guards emits the upper-lane and FPCR checks together,
			after the two optional integer checks and before pointer proofs. */
		unsigned fp_first = (e->word_guards ? 1u : 0u) + (e->nonneg32_guards ? 1u : 0u);
		unsigned fp_guards = e->fp_entry_guards;
		bool kills_flags = !u->libc_thunk && (!guards || !e->art->key.exact) &&
							c64_ir_flags_killed(u);
		if (kills_flags && u->vector_prefix) {
			uint32_t first_flag = u->instructions;
			for (uint32_t i = 0; i < u->count; ++i)
				if (u->ops[i].tag == C64_IR_FLAGS || u->ops[i].tag == C64_IR_LOGIC_FLAGS) {
					first_flag = u->ops[i].origin;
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
						kills_flags = false;
						break;
					}
				}
		}
		e->art->kills_entry_flags = kills_flags;
		rv_resolve_entry_flags(e);
		if (!skip_t3)
			rv_addi(e, R_T3, R_T3, -(int)u->instructions);
		if (rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact &&
			rv_has(e, C64_DIRECT_VA) &&
			(!u->vector_prefix || rv_has(e, C64_GUARD))) {
			unsigned store_count = 0;
			bool has_atomic = false;
			for (uint32_t i = 0; i < u->count; ++i)
				store_count += u->ops[i].tag == C64_IR_STORE;
			for (uint32_t i = 0; u->vector_prefix && i < u->instructions && !has_atomic; ++i) {
				c64_helper h;
				if (u->origins[i].opcode == C64_OP_SIMD &&
					rv_classify_helper(u->origins[i].word, &h)) {
					if (rv_atomic_form(&h, e->art->key.flags)) {
						if (h.id == C64_H_LDXR || h.id == C64_H_LDAXR || h.id == C64_H_STXR ||
							h.id == C64_H_STLXR || h.id == C64_H_LDXP || h.id == C64_H_STXP ||
							h.id == C64_H_CLREX)
							has_atomic = true;
						else if (h.effects.write_state & C64_H_MEM)
							++store_count;
					} else if (h.count && !h.load)
						++store_count;
				}
			}
			e->defer_mutation = !has_atomic && (is_self_loop ? store_count >= 1 : store_count >= 2);
		}
		rv_count(e, offsetof(c64_native_frame, blocks));
		uint32_t last_simd = 0;
		if (u->vector_prefix)
			for (uint32_t i = 0; i < u->instructions; ++i)
				if (u->origins[i].opcode == C64_OP_SIMD)
					last_simd = i + 1;
		e->last_simd = last_simd;
		uint32_t op = 0;
		for (uint32_t i = 0; i < u->instructions; ++i) {
			if (e->diamond_join[i]) {
				if (u->vector_prefix) {
					rv_vector_loop_sync(e);
					e->fpcr_checked &= e->diamond_fpcr[i];
					e->nx_in_a0_at = 0;
					e->nx_in_a3_at = 0;
				}
				e->origin_pc[i] = rv_offset(e);
				e->checked_gpr &= e->diamond_checked[i];
				e->zero32_gpr = 0;
				e->vec_idx_count = 0;
				e->pred_flag_op = 0;
				e->fcmp_fused = false;
				e->fcmp_deferred = false;
				e->a0_val = 0;
				e->t0_hi_live = false;
				e->hi_win_cached_val[0] = e->hi_win_cached_val[1] = 0;
				e->hi_win_cached_gpr[0] = e->hi_win_cached_gpr[1] = 32;
				e->hi_win_cache_lru = 0;
				memset(e->gpr_val, 0, sizeof(e->gpr_val));
				e->vset_pos = 0;
				e->vxrm_mode = 0;
				for (uint32_t v = 0; v < u->values; ++v) {
					if (!e->checked_val[v])
						continue;
					const c64_ir_op *dv = &u->ops[u->definitions[v]];
					if (dv->tag != C64_IR_IMPORT || dv->type != C64_I64 ||
						(e->written_gpr & (UINT32_C(1) << dv->reg)) ||
						!(e->checked_gpr & (UINT32_C(1) << dv->reg)))
						e->checked_val[v] = false;
				}
			} else {
				e->origin_pc[i] = rv_offset(e);
			}
			if (u->origins[i].opcode == C64_OP_SIMD) {
				e->pred_flag_op = 0;
				e->a0_val = 0;
				e->t0_hi_live = false;
				c64_helper h;
				bool classified = c64_helper_classify(u->origins[i].word, &h);
				if (classified) {
					e->checked_gpr &= ~h.effects.write_gpr;
					e->aligned_bases &= ~h.effects.write_gpr;
					if (h.effects.write_gpr) {
						for (unsigned vk = 0; vk < e->vec_idx_count;) {
							unsigned rn = e->vec_idx_key[vk] & 31u;
							unsigned rm = (e->vec_idx_key[vk] >> 5) & 31u;
							if (h.effects.write_gpr & ((UINT32_C(1) << rn) | (UINT32_C(1) << rm)))
								e->vec_idx_key[vk] = e->vec_idx_key[--e->vec_idx_count];
							else
								++vk;
						}
					}
					e->written_gpr |= h.effects.write_gpr;
					e->zero32_gpr &= ~h.effects.write_gpr;
					for (unsigned hk = 0; hk < 2u; ++hk)
						if (e->hi_win_cached_gpr[hk] < 32 &&
							(h.effects.write_gpr & (UINT32_C(1) << e->hi_win_cached_gpr[hk])))
							e->hi_win_cached_gpr[hk] = 32;
					uint32_t wm = h.effects.write_gpr;
					while (wm) {
						unsigned g = (unsigned)__builtin_ctz(wm);
						wm &= wm - 1u;
						e->gpr_val[g] = 0;
					}
				} else {
					e->checked_gpr = 0;
					e->aligned_bases = 0;
					e->zero32_gpr = 0;
					e->vec_idx_count = 0;
					e->written_gpr = ~UINT32_C(0);
					e->hi_win_cached_val[0] = e->hi_win_cached_val[1] = 0;
					e->hi_win_cached_gpr[0] = e->hi_win_cached_gpr[1] = 32;
					memset(e->gpr_val, 0, sizeof(e->gpr_val));
				}
				uint32_t pop_wgpr = 0;
				if (rv_try_vector_popcnt(e, &i, &pop_wgpr)) {
					if (pop_wgpr) {
						e->checked_gpr &= ~pop_wgpr;
						e->aligned_bases &= ~pop_wgpr;
						e->zero32_gpr &= ~pop_wgpr;
						e->vec_idx_count = 0;
						e->written_gpr |= pop_wgpr;
						for (unsigned hk = 0; hk < 2u; ++hk)
							if (e->hi_win_cached_gpr[hk] < 32 &&
								(pop_wgpr & (UINT32_C(1) << e->hi_win_cached_gpr[hk])))
								e->hi_win_cached_gpr[hk] = 32;
						uint32_t wm = pop_wgpr;
						while (wm) {
							unsigned g = (unsigned)__builtin_ctz(wm);
							wm &= wm - 1u;
							e->gpr_val[g] = 0;
						}
					}
					continue;
				}
				rv_vector_emit(e, i);
				if (!classified || (h.effects.write_state & C64_H_NZCV))
					e->fcmp_deferred = false;
				if (e->sp_guard_writes && (!classified || (h.effects.write_gpr & (UINT32_C(1) << 31))))
					emit_sp_write_guard(e, op, i);
				continue;
			}
			bool store = false, skipped_diamond = false, wrote_sp = false;
			while (op < u->count && u->ops[op].origin == i) {
				uint32_t d_start = op;
				if (rv_try_branchless_diamond(e, u, op, is_self_loop, &op, &i)) {
					e->t0_hi_live = false;
					e->zero32_gpr = 0;
					memset(e->gpr_val, 0, sizeof(e->gpr_val));
					if (e->sp_guard_writes) {
						for (uint32_t k = d_start; k < op; ++k)
							if (u->ops[k].tag == C64_IR_WRITE && !e->dead_write[k] &&
								u->ops[k].reg == 31) {
								emit_sp_write_guard(e, op, i);
								break;
							}
					}
					skipped_diamond = true;
					break;
				}
				if ((u->ops[op].tag == C64_IR_LOAD || u->ops[op].tag == C64_IR_STORE) &&
					(!rv_has(e, C64_DIRECT_VA) ||
					(!e->loop_q_pin && !e->loop_q_ro && !e->loop_f_pin && !e->loop_f_ro &&
					!e->loop_defers_fflags && !e->loop_defers_vxsat &&
					i >= last_simd && (e->q_loaded || e->q_dirty || e->q_size || e->vxsat_pending)))) {
					e->a0_val = 0;
					e->t0_hi_live = false;
					rv_vector_flush(e);
				}
				store |= u->ops[op].tag == C64_IR_STORE;
				wrote_sp |= u->ops[op].tag == C64_IR_WRITE && !e->dead_write[op] &&
							u->ops[op].reg == 31;
				operation(e, &u->ops[op++]);
			}
			if (skipped_diamond)
				continue;
			unsigned form = c64_opcode_metadata(u->origins[i].opcode)->form;
			bool pair_cold = form == C64_FORM_PAIR && e->cold_count >= 2 &&
							e->unit->ops[e->cold[e->cold_count - 2].op].origin == i;
			if (store && rv_has(e, C64_DIRECT_VA) && e->cold_count &&
				(form == C64_FORM_SINGLE || pair_cold)) {
				e->cold[e->cold_count - 1].commit = rv_offset(e);
				if (pair_cold) {
					e->cold[e->cold_count - 2].pair_second = e->cold_count - 1;
					e->cold[e->cold_count - 2].commit = rv_offset(e);
				}
			} else if (store && i + 1 < u->instructions) {
				e->a0_val = 0;
				/* Complete both elements and base writeback before leaving a
					trace whose remaining frozen instructions may be stale. */
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, stop)));
				uint32_t clean = rv_edge(e, rv_b(0, R_A0, 0, 0));
				rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
									e->fflags_pending || e->loop_defers_fflags,
									e->vxsat_pending || e->loop_defers_vxsat);
				rv_fault_zext(e, op);
				rv_fault_defer_flags(e, op);
				rv_fault_const_writes(e, op);
				rv_capsule_exit(e, rv_op_written_mask(e, op));
				if (!skip_t3)
					rv_addi(e, R_T3, R_T3, (int)(u->instructions - i - 1));
				rv_li(e, R_A1, u->origins[i].pc.value + 4);
				rv_li(e, R_A2, u->entry.value);
				rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)(i + 1) << 8);
				rv_chain_return(e);
				rv_bind(e, clean, rv_offset(e));
			}
			if (e->sp_guard_writes && wrote_sp)
				emit_sp_write_guard(e, op, i);
		}
		if (u->vector_prefix) {
			if (e->loop_q_pin || e->loop_q_ro || e->loop_f_pin || e->loop_f_ro ||
				e->loop_defers_fflags || e->loop_defers_vxsat)
				rv_vector_loop_sync(e);
			else
				rv_vector_flush(e);
		}
		if (e->defer_mutation && !is_self_loop)
			rv_addi(e, R_T4, R_T4, 1);
		uint32_t off = rv_offset(e);
		rv_checkpoint(e, (c64_deopt){.offset = off,
									.recovery = off,
									.instruction = u->instructions - 1,
									.reason = C64_DEOPT_CONTROL,
									.frontier = C64_AFTER_INSTRUCTION,
									.resume = C64_RESUME_DISPATCH});
		e->a0_val = 0;
		e->t0_hi_live = false;
		e->page_base_live = false;
		e->loop_const_live = false;
		e->zero32_gpr = 0;
		memset(e->gpr_val, 0, sizeof(e->gpr_val));
		rv_chain_tail(e, u);
		rv_bind_diamonds(e);
		uint32_t guard_p1 = UINT32_MAX, guard_p2 = UINT32_MAX, guard_fp = UINT32_MAX;
		if (guards) {
			unsigned p1 = e->pass1_guards <= guards ? e->pass1_guards : guards;
			if (fp_guards) {
				uint32_t tramp_fp = rv_offset(e);
				for (unsigned i = fp_first; i < fp_first + fp_guards; ++i)
					rv_bind(e, exits[i], tramp_fp);
				guard_fp = rv_edge(e, rv_j(0, 0));
			}
			if (p1 > fp_guards) {
				uint32_t tramp1 = rv_offset(e);
				for (unsigned i = 0; i < p1; ++i)
					if (i < fp_first || i >= fp_first + fp_guards)
						rv_bind(e, exits[i], tramp1);
				guard_p1 = rv_edge(e, rv_j(0, 0));
			}
			if (p1 < guards) {
				uint32_t tramp2 = rv_offset(e);
				for (unsigned i = p1; i < guards; ++i)
					rv_bind(e, exits[i], tramp2);
				guard_p2 = rv_edge(e, rv_j(0, 0));
			}
		}
		for (unsigned k = 0; k < e->sp_cold_count; ++k) {
			rv_bind(e, e->sp_cold[k].branch, rv_offset(e));
			e->sp_cold[k].tramp = rv_edge(e, rv_j(0, 0));
		}
		rv_side_stubs(e);
		rv_split_cold(e);
		rv_tail_cold(e);
		for (unsigned k = 0; k < e->sp_cold_count; ++k) {
			rv_bind(e, e->sp_cold[k].tramp, rv_offset(e));
			uint32_t sop = e->sp_cold[k].op, sorig = e->sp_cold[k].origin;
			if (e->defer_mutation)
				rv_addi(e, R_T4, R_T4, 1);
			rv_vector_cold_state(e, e->sp_cold[k].q_dirty, e->sp_cold[k].f_dirty,
								e->sp_cold[k].f_double, e->sp_cold[k].flush_fflags,
								e->sp_cold[k].flush_vxsat);
			rv_fault_zext(e, sop);
			rv_fault_defer_flags(e, sop);
			rv_fault_const_writes(e, sop);
			rv_capsule_exit(e, rv_op_written_mask(e, sop));
			if (!skip_t3)
				rv_addi(e, R_T3, R_T3, (int)(u->instructions - sorig - 1));
			rv_li(e, R_A1, u->origins[sorig].pc.value + 4);
			rv_li(e, R_A2, u->entry.value);
			rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)(sorig + 1) << 8);
			rv_chain_return(e);
		}
		if (guards) {
			uint32_t to_ret = UINT32_MAX;
			if (guard_p2 != UINT32_MAX) {
				/* Pass-2 self-loop guards run after e->loop (iteration 2+); flush
					loop-deferred state and non-core capsule registers before exiting. */
				rv_bind(e, guard_p2, rv_offset(e));
				if (e->defer_mutation)
					rv_addi(e, R_T4, R_T4, 1);
				rv_vector_cold_state(e, e->loop_q_pin, e->loop_f_pin, e->loop_f_double,
									e->loop_defers_fflags, e->loop_defers_vxsat);
				rv_loop_flag_reconstruct(e, 0);
				rv_fault_zext(e, 0);
				rv_capsule_transfer(e, false);
				if (guard_p1 != UINT32_MAX || guard_fp != UINT32_MAX)
					to_ret = rv_edge(e, rv_j(0, 0));
			}
			if (guard_fp != UINT32_MAX) {
				rv_bind(e, guard_fp, rv_offset(e));
				rv_li(e, R_T0, C64_REPLAY_EXIT);
				rv_put(e, rv_s(RV_STORE, 2, R_FRAME, R_T0, offsetof(c64_native_frame, replay_exit)));
			}
			if (guard_p1 != UINT32_MAX || guard_fp != UINT32_MAX) {
				/* Both pass-1 paths precede the first retired instruction. */
				rv_bind(e, guard_p1, rv_offset(e));
				rv_capsule_exit(e, 0);
			}
			rv_bind(e, to_ret, rv_offset(e));
			rv_li(e, R_A2, u->entry.value);
			rv_move(e, R_A1, R_A2);
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_chain_return(e);
		}
		rv_link_stubs(e);
		rv_vector_cold(e);
		rv_memory_cold(e);
		return;
	}
	uint32_t op = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (i) {
			/* A full-budget caller skips the short-prefix return. The prefix
				contains exactly i complete guest instructions, including NOPs. */
			rv_li(e, R_T0, i);
			uint32_t offset = rv_offset(e);
			rv_checkpoint(e, (c64_deopt){.offset = offset,
										.recovery = offset + 4,
										.instruction = i,
										.reason = C64_DEOPT_BUDGET,
										.frontier = C64_BEFORE_INSTRUCTION,
										.resume = C64_RESUME_DISPATCH});
			uint32_t proceed = rv_edge(e, rv_b(1, R_LIMIT, R_T0, 0));
			rv_li(e, R_A0, C64_EXIT_LIMIT | (uint64_t)i << 8);
			rv_leave(e);
			rv_bind(e, proceed, rv_offset(e));
		}
		while (op < u->count && u->ops[op].origin == i)
			operation(e, &u->ops[op++]);
	}
	terminate(e, u);
	uint32_t end = rv_offset(e);
	rv_checkpoint(e, (c64_deopt){.offset = end,
								.recovery = end,
								.instruction = u->instructions - 1,
								.reason = C64_DEOPT_CONTROL,
								.frontier = C64_AFTER_INSTRUCTION,
								.resume = C64_RESUME_DISPATCH});
}
