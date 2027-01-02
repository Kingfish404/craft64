#include "compile/backend/rv64/emitter.h"

static void bit(rv_emitter *e, unsigned dst, unsigned src, unsigned index) {
	if (index == 63) {
		rv_shift_i(e, dst, src, 63, C64_SHIFT_LSR);
		return;
	}
	if (rv_has(e, C64_ZBS)) {
		rv_put(e, rv_scalar(RV_BEXTI, dst, src, index));
		return;
	}
	rv_shift_i(e, dst, src, index, C64_SHIFT_LSR);
	rv_put(e, rv_i(RV_IMM, dst, 7, dst, 1));
}

/* Produce a canonical boolean in a5, leaving SSA values and t0..t2 intact. */
static void packed_predicate(rv_emitter *e, c64_condition cond) {
	if (cond >= C64_AL) {
		rv_li(e, rv_bool(e), 1);
		return;
	}
	unsigned flags = e->chain ? R_A3 : R_A7;
	unsigned tmp = e->chain ? R_A2 : R_A6;
	unsigned out = rv_bool(e);
	rv_put(e, rv_i(RV_LOAD, flags, 6, rv_ctx(e), offsetof(c64_guest_context, nzcv)));
	bool invert = (cond & 1u) != 0;
	switch ((unsigned)cond / 2) {
	case 0:
		bit(e, out, flags, 30);
		break;
	case 1:
		bit(e, out, flags, 29);
		break;
	case 2:
		rv_shift_i(e, out, flags, 31, C64_SHIFT_LSR);
		break;
	case 3:
		bit(e, out, flags, 28);
		break;
	case 4:
		bit(e, out, flags, 29);
		bit(e, tmp, flags, 30);
		rv_alu(e, out, 3, tmp, out, 0);
		break;
	default:
		/* Form LT (N ^ V) or LE ((N ^ V) | Z) in bit 31. SRLIW discards
			the other bits, so only GE and GT need a final inversion. */
		rv_shift_i(e, out, flags, 3, C64_SHIFT_LSL);
		rv_alu(e, out, 4, out, flags, 0);
		if (cond == C64_GT || cond == C64_LE) {
			rv_shift_i(e, tmp, flags, 1, C64_SHIFT_LSL);
			rv_alu(e, out, 6, out, tmp, 0);
		}
		rv_put(e, rv_i(RV_IMMW, out, 5, out, 31));
		invert = !invert;
		break;
	}
	if (invert)
		rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
}

static void resolve_call(rv_emitter *e) {
	/* Called inside a conditional cold branch that rejoins the hot path:
		preserve live vector/FP cache state without mutating emitter masks. */
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double, false, false);
	rv_call_preserve(e, false);
	rv_move(e, R_A0, R_FRAME);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, resolve_flags)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	rv_call_preserve(e, true);
	rv_vector_cold_reload(e, e->q_loaded, (uint8_t)e->q_size, e->vset_word, e->vxrm_mode, false);
	rv_vector_cold_f_reload(e);
}

void rv_predicate(rv_emitter *e, c64_condition cond) {
	if (cond >= C64_AL) {
		rv_li(e, rv_bool(e), 1);
		return;
	}
	if (!e->incoming_compare) {
		packed_predicate(e, cond);
		return;
	}
	bool sign = cond >= C64_GE;
	bool carry = cond == C64_CS || cond == C64_CC;
	unsigned out = rv_bool(e);
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
	uint32_t narrow = rv_edge(e, rv_b(5, R_A3, 0, 0));
	rv_addi(e, R_A4, R_A3, -RV_FLAGS_PACKED);
	uint32_t known = rv_edge(e, rv_b(0, R_A4, 0, 0));
	uint32_t add_x = UINT32_MAX;
	if (carry) {
		rv_addi(e, R_A4, R_A3, -RV_FLAGS_ADD_X);
		add_x = rv_edge(e, rv_b(0, R_A4, 0, 0));
	}
	rv_addi(e, R_A4, R_A3, -RV_FLAGS_SUB_X);
	uint32_t other = rv_edge(e, rv_b(1, R_A4, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
	if (!sign)
		rv_bind(e, narrow, rv_offset(e));
	rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
	if (sign) {
		uint32_t wide = rv_edge(e, rv_j(0, 0));
		rv_bind(e, narrow, rv_offset(e));
		rv_extend(e, R_A3, R_A3, 32, true);
		rv_put(e, rv_i(RV_LOAD, R_A2, 2, R_FRAME, offsetof(c64_native_frame, flag_right)));
		rv_bind(e, wide, rv_offset(e));
	}
	if (cond <= C64_NE) {
		rv_alu(e, out, 4, R_A3, R_A2, 0);
		if (cond == C64_EQ)
			rv_put(e, rv_i(RV_IMM, out, 3, out, 1));
		else
			rv_alu(e, out, 3, 0, out, 0);
	} else {
		bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
		rv_alu(e, out, sign ? 2u : 3u, swap ? R_A2 : R_A3, swap ? R_A3 : R_A2, 0);
		if (cond == C64_CS || cond == C64_LS || cond == C64_GE || cond == C64_LE)
			rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
	}
	uint32_t done = rv_edge(e, rv_j(0, 0));
	uint32_t done_add = UINT32_MAX;
	if (carry) {
		rv_bind(e, add_x, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_A3, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
		rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
		rv_alu(e, R_A2, 0, R_A3, R_A2, 0);
		rv_alu(e, out, 3u, R_A2, R_A3, 0);
		if (cond == C64_CC)
			rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
		done_add = rv_edge(e, rv_j(0, 0));
	}
	rv_bind(e, other, rv_offset(e));
	if (e->chain) {
		rv_move(e, R_A0, R_T0);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, RV_RESOLVE_FLAGS));
		rv_move(e, R_T0, R_A0);
	} else {
		resolve_call(e);
	}
	rv_bind(e, known, rv_offset(e));
	packed_predicate(e, cond);
	rv_bind(e, done, rv_offset(e));
	if (done_add != UINT32_MAX)
		rv_bind(e, done_add, rv_offset(e));
}

void rv_compare_predicate(rv_emitter *e, const c64_ir_op *fp, c64_condition cond) {
	unsigned out = rv_bool(e);
	if (cond >= C64_AL) {
		rv_li(e, out, 1);
		return;
	}
	if (cond == C64_MI || cond == C64_PL) {
		unsigned v = rv_input(e, fp->c ? fp->c : fp->a, R_A3);
		bit(e, out, v, fp->type == C64_I32 ? 31u : 63u);
		if (cond == C64_PL)
			rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
		return;
	}
	const c64_ir_op *rb = fp->b ? &e->unit->ops[e->unit->definitions[fp->b - 1]] : nullptr;
	if (cond <= C64_NE) {
		bool word = fp->type == C64_I32;
		bool compare = fp->mode && rb && (rb->tag != C64_IR_CONST || rb->imm);
		c64_value val = !fp->mode && fp->c ? fp->c : fp->a;
		unsigned v = rv_input(e, val, R_A3);
		if (compare) {
			/* A word subtraction tests equality independently of both upper halves. */
			uint64_t neg = word ? c64_sign_extend(0 - rb->imm, 32) : 0 - rb->imm;
			if (rb->tag == C64_IR_CONST && neg == c64_sign_extend(neg, 12))
				rv_put(e, rv_i(word ? RV_IMMW : RV_IMM, out, 0, v, (int)(int64_t)neg));
			else {
				unsigned r = rv_input(e, fp->b, R_A4);
				rv_put(e, rv_r(word ? RV_OPW : RV_OP, out, 0, v, r, 32));
			}
			v = out;
		} else if (word && v && !rv_is_zero32(e, val) && !rv_is_sign32(e, val)) {
			rv_extend(e, R_A3, v, 32, true);
			v = R_A3;
		}
		if (cond == C64_EQ)
			rv_put(e, rv_i(RV_IMM, out, 3, v, 1)); /* seqz */
		else
			rv_alu(e, out, 3, 0, v, 0); /* snez */
		return;
	}
	if (fp->tag == C64_IR_FLAGS && !fp->mode && fp->c && (cond == C64_CS || cond == C64_CC)) {
		c64_value other = rv_add_carry_operand(e->unit, fp);
		unsigned r = rv_input(e, fp->c, R_A3), l = rv_input(e, other, R_A4);
		if (fp->type == C64_I32) {
			if (r && !rv_is_zero32(e, fp->c)) {
				rv_extend(e, R_A3, r, 32, false);
				r = R_A3;
			}
			if (l && !rv_is_zero32(e, other)) {
				rv_extend(e, R_A4, l, 32, false);
				l = R_A4;
			}
		}
		rv_alu(e, out, 3u, r, l, 0); /* sltu out, result, other */
		if (cond == C64_CC)
			rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
		return;
	}
	bool sign = cond >= C64_GE;
	bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
	if (rb && rb->tag == C64_IR_CONST && (fp->mode || sign)) {
		int64_t k = fp->type == C64_I32 ? (int64_t)(int32_t)rb->imm : (int64_t)rb->imm;
		uint64_t uk = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
		bool cmn_min = !fp->mode && (fp->type == C64_I32 ? k == INT32_MIN : k == INT64_MIN);
		if (!cmn_min) {
			if (!fp->mode) {
				k = -k;
				uk = (uint64_t)k;
			}
			bool fits = false;
			int imm = 0;
			bool invert = false;
			if (!swap) {
				fits = sign ? (k >= -2048 && k <= 2047) : (uk <= 2047);
				imm = sign ? (int)k : (int)uk;
				invert = cond == C64_CS || cond == C64_GE;
			} else if (sign ? (k >= -2049 && k < 2047) : (uk < 2047)) {
				fits = true;
				imm = sign ? (int)(k + 1) : (int)(uk + 1);
				invert = cond == C64_GT || cond == C64_HI;
			}
			if (fits) {
				unsigned l = rv_input(e, fp->a, R_A3);
				if (fp->type == C64_I32 && l) {
					if (sign && !rv_is_sign32(e, fp->a)) {
						rv_extend(e, R_A3, l, 32, true);
						l = R_A3;
					} else if (!sign && !rv_is_zero32(e, fp->a)) {
						rv_extend(e, R_A3, l, 32, false);
						l = R_A3;
					}
				}
				rv_put(e, rv_i(RV_IMM, out, sign ? 2u : 3u, l, imm)); /* slti / sltiu */
				if (invert)
					rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
				return;
			}
			if (!fp->mode) {
				unsigned l = rv_input(e, fp->a, R_A3);
				if (fp->type == C64_I32 && l && !rv_is_sign32(e, fp->a)) {
					rv_extend(e, R_A3, l, 32, true);
					l = R_A3;
				}
				rv_li(e, R_A4, (uint64_t)k);
				rv_alu(e, out, 2u, swap ? R_A4 : l, swap ? l : R_A4, 0);
				if (cond == C64_GE || cond == C64_LE)
					rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
				return;
			}
		}
	}
	unsigned l = rv_input(e, fp->a, R_A3), r = rv_input(e, fp->b, R_A4);
	if (fp->type == C64_I32) {
		if (sign) {
			if (l && !rv_is_sign32(e, fp->a)) {
				rv_extend(e, R_A3, l, 32, true);
				l = R_A3;
			}
			if (r && !rv_is_sign32(e, fp->b)) {
				rv_extend(e, R_A4, r, 32, true);
				r = R_A4;
			}
		} else {
			if (l && !rv_is_zero32(e, fp->a)) {
				rv_extend(e, R_A3, l, 32, false);
				l = R_A3;
			}
			if (r && !rv_is_zero32(e, fp->b)) {
				rv_extend(e, R_A4, r, 32, false);
				r = R_A4;
			}
		}
	}
	rv_alu(e, out, sign ? 2u : 3u, swap ? r : l, swap ? l : r, 0);
	if (cond == C64_CS || cond == C64_LS || cond == C64_GE || cond == C64_LE)
		rv_put(e, rv_i(RV_IMM, out, 4, out, 1));
}

/* Append a single bit to the unpacked NZCV prefix in a4. */
static void append_flag(rv_emitter *e, unsigned value) {
	if (rv_has(e, C64_ZBA))
		rv_put(e, rv_scalar(RV_SH1ADD, R_A4, R_A4, value));
	else {
		rv_shift_i(e, R_A4, R_A4, 1, C64_SHIFT_LSL);
		rv_alu(e, R_A4, 6, R_A4, value, 0);
	}
}

void rv_flags(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b, unsigned result) {
	uint32_t use_fallback = UINT32_MAX;
	if (p->tag == C64_IR_COND_FLAGS && p->condition < C64_AL) {
		uint32_t op = (uint32_t)(p - e->unit->ops);
		if (e->side_flag[op] > 0)
			rv_compare_predicate(e, &e->unit->ops[e->side_flag[op] - 1], p->condition);
		else
			rv_predicate(e, p->condition);
		rv_li(e, R_A4, c64_sign_extend((uint64_t)p->fallback << 28, 32));
		use_fallback = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
	}
	unsigned sign = c64_ir_width(p->type) - 1;
	unsigned tmp = e->chain ? R_A2 : R_A6, pred = rv_bool(e);
	bool logical = p->tag == C64_IR_LOGIC_FLAGS;
	if (logical)
		result = a;
	bit(e, R_A4, result, sign);
	rv_put(e, rv_i(RV_IMM, pred, 3, result, 1)); /* seqz */
	append_flag(e, pred);
	if (logical || !b) {
		/* Logical operations and adding zero clear C and V. Subtracting
			zero always sets C and never overflows. */
		if (!logical && p->mode) {
			rv_shift_i(e, R_A4, R_A4, 1, C64_SHIFT_LSL);
			rv_addi(e, R_A4, R_A4, 1);
			rv_shift_i(e, R_A4, R_A4, 29, C64_SHIFT_LSL);
		} else
			rv_shift_i(e, R_A4, R_A4, 30, C64_SHIFT_LSL);
	} else {
		if (p->mode) {
			rv_alu(e, pred, 3, a, b, 0);
			rv_put(e, rv_i(RV_IMM, pred, 4, pred, 1));
		} else
			rv_alu(e, pred, 3, result, a, 0);
		append_flag(e, pred);
		rv_alu(e, tmp, 4, a, b, 0);
		rv_alu(e, pred, 4, a, result, 0);
		if (!p->mode && rv_has(e, C64_ZBB))
			rv_put(e, rv_scalar(RV_ANDN, pred, pred, tmp));
		else {
			if (!p->mode)
				rv_put(e, rv_i(RV_IMM, tmp, 4, tmp, -1));
			rv_alu(e, pred, 7, pred, tmp, 0);
		}
		bit(e, pred, pred, sign);
		append_flag(e, pred);
		rv_shift_i(e, R_A4, R_A4, 28, C64_SHIFT_LSL);
	}
	rv_bind(e, use_fallback, rv_offset(e));
	if (e->chain) {
		rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
	}
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A4, offsetof(c64_guest_context, nzcv)));
	e->incoming_compare = false;
}

/* Arithmetic flags may cross native edges, including a faulting successor.
	Keep the original operands until a condition or an architectural exit
	observes them. The descriptor distinguishes W and X arithmetic. */
void rv_defer_flags(rv_emitter *e, const c64_ir_op *p) {
	unsigned a = rv_input(e, p->a, R_T0);
	unsigned b = rv_input(e, p->b, R_T1);
	bool word = p->type == C64_I32;
	if (word && p->mode && (p->tag == C64_IR_FLAGS || p->tag == C64_IR_COND_FLAGS)) {
		/* A canonical W operand is itself the descriptor for a W compare.
			Extend into a3/a4 so t0/t1 retain their original loaded values for
			a following compare_branch(..., load=false). */
		if (a && !rv_is_zero32(e, p->a)) {
			rv_extend(e, R_A3, a, 32, false);
			a = R_A3;
		}
		if (p->b && b && !rv_is_zero32(e, p->b)) {
			rv_extend(e, R_A4, b, 32, false);
			b = R_A4;
		}
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, a, offsetof(c64_native_frame, flag_kind)));
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, b, offsetof(c64_native_frame, flag_right)));
		return;
	}
	int kind = p->tag == C64_IR_LOGIC_FLAGS ? (word ? RV_FLAGS_LOGIC_W : RV_FLAGS_LOGIC_X)
				: p->mode ? RV_FLAGS_SUB_X : (word ? RV_FLAGS_ADD_W : RV_FLAGS_ADD_X);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, a, offsetof(c64_native_frame, flag_left)));
	if (p->b)
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, b, offsetof(c64_native_frame, flag_right)));
	rv_addi(e, R_A4, 0, kind);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A4, offsetof(c64_native_frame, flag_kind)));
}

void c64_native_resolve_flags(c64_native_frame *f) {
	int64_t kind = (int64_t)f->flag_kind;
	if (kind == RV_FLAGS_PACKED)
		return;
	bool compare = kind >= 0 || kind == RV_FLAGS_SUB_X;
	bool logical = kind == RV_FLAGS_LOGIC_W || kind == RV_FLAGS_LOGIC_X;
	bool word = kind >= 0 || kind == RV_FLAGS_LOGIC_W || kind == RV_FLAGS_ADD_W;
	uint64_t a = kind >= 0 ? f->flag_kind : f->flag_left, b = f->flag_right;
	uint64_t result = logical ? a : compare ? a - b : a + b;
	f->ctx->nzcv = c64_ir_flags(a, b, result, word ? C64_I32 : C64_I64, compare);
	if (logical)
		f->ctx->nzcv &= UINT32_C(0xc0000000);
	f->flag_kind = (uint64_t)RV_FLAGS_PACKED;
}

static bool simple_incoming_cond(c64_condition cond) {
	return cond <= C64_CC || (cond >= C64_HI && cond <= C64_LE);
}

void rv_resolve_entry_flags(rv_emitter *e) {
	const c64_ir *u = e->unit;
	bool read = false, killed = false;
	bool simple = e->chain;
	uint32_t first_flag_origin = u->instructions;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		c64_ir_tag tag = p->tag;
		if (tag == C64_IR_SIDE_EXIT && p->mode)
			continue;
		if (tag == C64_IR_FLAGS || tag == C64_IR_LOGIC_FLAGS) {
			killed = true;
			first_flag_origin = p->origin;
			break;
		}
		if (tag == C64_IR_COND_FLAGS) {
			read = true;
			simple = false;
			first_flag_origin = p->origin;
			break;
		}
		if (tag == C64_IR_SELECT || tag == C64_IR_SIDE_EXIT) {
			if (p->condition < C64_AL) {
				read = true;
				if (!simple_incoming_cond(p->condition))
					simple = false;
			}
		}
	}
	if (u->vector_prefix) {
		for (uint32_t o = 0; o < first_flag_origin; ++o) {
			if (u->origins[o].opcode != C64_OP_SIMD)
				continue;
			c64_helper h;
			if (!rv_origin_helper(e, o, &h)) {
				simple = false;
				read = true;
				break;
			}
			if (h.effects.read_state & C64_H_NZCV) {
				read = true;
				if (h.id != C64_H_ADC && h.id != C64_H_ADCS && h.id != C64_H_SBC &&
					h.id != C64_H_SBCS) {
					simple = false;
					break;
				}
			}
			if (h.effects.write_state & C64_H_NZCV) {
				killed = true;
				break;
			}
		}
	}
	if (!killed && u->term.tag == C64_CONDITIONAL) {
		read = true;
		if (!simple_incoming_cond(u->term.condition))
			simple = false;
	}
	e->incoming_compare = read && simple;
	if (!read || e->incoming_compare)
		return;
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
	rv_addi(e, R_T0, R_T0, -RV_FLAGS_PACKED);
	uint32_t ready = rv_edge(e, rv_b(0, R_T0, 0, 0));
	if (e->chain) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, RV_RESOLVE_FLAGS));
	} else {
		resolve_call(e);
	}
	rv_bind(e, ready, rv_offset(e));
}
