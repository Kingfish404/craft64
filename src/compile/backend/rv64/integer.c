#include "compile/backend/rv64/emitter.h"

/* Inputs are live SSA locations or t0/t1. The allocator reserves a3/a4
	for unary operations and for rotates without Zbb. */
static void shift(rv_emitter *e, unsigned rd, unsigned a, unsigned b, unsigned width, unsigned mode) {
	unsigned op = width == 32 ? RV_OPW : RV_OP;
	if (mode == C64_SHIFT_ROR) {
		if (rv_has(e, C64_ZBB)) {
			rv_put(e, rv_scalar(width == 32 ? RV_RORW : RV_ROR, rd, a, b));
			return;
		}
		rv_alu(e, R_A3, 0, 0, b, 32);
		rv_put(e, rv_r(op, R_A3, 1, a, R_A3, 0));
		rv_put(e, rv_r(op, rd, 5, a, b, 0));
		rv_alu(e, rd, 6, rd, R_A3, 0);
	} else {
		rv_put(e,
				rv_r(op, rd, mode == C64_SHIFT_LSL ? 1u : 5u, a, b, mode == C64_SHIFT_ASR ? 32u : 0u));
	}
}
static void unary(rv_emitter *e, unsigned rd, unsigned a, unsigned width, unsigned mode) {
	if (mode == C64_CLZ && rv_has(e, C64_ZBB)) {
		rv_put(e, rv_scalar(width == 32 ? RV_CLZW : RV_CLZ, rd, a, 0));
		return;
	}
	if (rv_has(e, C64_ZBB) && (mode == C64_REVERSE64 || mode == C64_REVERSE32)) {
		rv_put(e, rv_scalar(RV_REV8, rd, a, 0));
		if (width == 32)
			rv_shift_i(e, rd, rd, 32, C64_SHIFT_LSR);
		else if (mode == C64_REVERSE32)
			rv_put(e, rv_scalar(RV_RORI, rd, rd, 32));
		return;
	}
	if (mode == C64_CLZ) {
		rv_shift_i(e, R_A3, a, 64 - width, C64_SHIFT_LSL);
		rv_li(e, rd, 0);
		rv_li(e, R_A4, width);
		uint32_t loop = rv_offset(e);
		uint32_t done = rv_edge(e, rv_b(4, R_A3, 0, 0)); /* sign bit reached */
		rv_addi(e, rd, rd, 1);
		rv_shift_i(e, R_A3, R_A3, 1, C64_SHIFT_LSL);
		rv_bind(e, rv_edge(e, rv_b(1, rd, R_A4, 0)), loop);
		rv_bind(e, done, rv_offset(e));
		return;
	}
	/* Swap adjacent fields at successively larger power-of-two widths. */
	static const uint32_t masks[] = {0x55555555, 0x33333333, 0x0f0f0f0f, 0x00ff00ff, 0x0000ffff};
	bool reverse_bytes = mode == C64_REVERSE_BITS && rv_has(e, C64_ZBB);
	unsigned group = mode == C64_REVERSE_BITS ? (reverse_bytes ? 8u : width) : 8u << mode;
	unsigned limit = group == 64 ? 32u : group;
	for (unsigned i = mode == C64_REVERSE_BITS ? 0u : 3u; (1u << i) < limit; ++i) {
		unsigned n = 1u << i;
		/* Duplicate the low mask instead of synthesizing a full 64-bit constant.
			Keep intermediate swaps in the compressed register set. */
		rv_li(e, R_A4, masks[i]);
		if (width == 64) {
			rv_shift_i(e, R_A3, R_A4, 32, C64_SHIFT_LSL);
			rv_alu(e, R_A4, 6, R_A4, R_A3, 0);
		}
		rv_alu(e, R_A3, 7, a, R_A4, 0);
		rv_shift_i(e, R_A3, R_A3, n, C64_SHIFT_LSL);
		rv_shift_i(e, R_A0, a, n, C64_SHIFT_LSR);
		rv_alu(e, R_A0, 7, R_A0, R_A4, 0);
		a = !reverse_bytes && 2 * n == group ? rd : R_A0;
		rv_alu(e, a, 6, R_A0, R_A3, 0);
	}
	if (group == 64) {
		rv_shift_i(e, R_A3, a, 32, C64_SHIFT_LSL);
		rv_shift_i(e, R_A0, a, 32, C64_SHIFT_LSR);
		rv_alu(e, rd, 6, R_A0, R_A3, 0);
	} else if (reverse_bytes) {
		rv_put(e, rv_scalar(RV_REV8, rd, a, 0));
		if (width == 32)
			rv_shift_i(e, rd, rd, 32, C64_SHIFT_LSR);
	}
}
static unsigned bitfield(rv_emitter *e, const c64_ir_op *p, unsigned rd, unsigned a, unsigned b) {
	unsigned width = c64_ir_width(p->type), rotate = (unsigned)p->imm;
	unsigned from = rotate > p->bits ? 0 : rotate, to = rotate > p->bits ? width - rotate : 0;
	unsigned length = p->bits - from + 1;
	bool insert = p->mode == C64_FIELD_INSERT, sign = p->mode == C64_FIELD_SIGNED;
	unsigned result = insert ? R_A0 : rd;
	if (from && (p->bits == 31 || p->bits == 63)) {
		/* A nonzero SRLIW shift always clears bit 31, including for an X result. */
		rv_put(e, rv_i(p->bits == 31 ? RV_IMMW : RV_IMM, result, 5, a,
						(int)from + (sign ? 1024 : 0)));
	} else if (to && length + to == width) {
		rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, result, 1, a, (int)to));
	} else if (to && !sign && length == 32 && rv_has(e, C64_ZBA)) {
		rv_put(e, rv_scalar(RV_SLLI_UW, result, a, to));
	} else if (from && !sign && length == 1 && rv_has(e, C64_ZBS)) {
		rv_put(e, rv_scalar(RV_BEXTI, result, a, from));
	} else if ((from || to) && (sign || length > 11)) {
		/* Align the top of the field with bit 63, then shift to its final position. */
		rv_shift_i(e, result, a, 64u - from - length, C64_SHIFT_LSL);
		rv_shift_i(e, result, result, 64u - length - to, sign ? C64_SHIFT_ASR : C64_SHIFT_LSR);
	} else {
		if (from)
			rv_shift_i(e, result, a, from, C64_SHIFT_LSR);
		rv_extend(e, result, from ? result : a, length, sign);
		if (to)
			rv_shift_i(e, result, result, to, C64_SHIFT_LSL);
	}
	if (insert) {
		uint64_t keep = ~(c64_low_mask(length) << to);
		if (!b || length == width)
			return result;
		if (to == 32 && length == 32 && rv_has(e, C64_ZBA)) {
			rv_put(e, rv_scalar(RV_ADD_UW, rd, b, result));
			return rd;
		}
		if (keep == c64_sign_extend(keep, 12))
			rv_put(e, rv_i(RV_IMM, R_A3, 7, b, (int)(int64_t)keep));
		else if (length == 1 && rv_has(e, C64_ZBS))
			rv_put(e, rv_scalar(RV_BCLRI, R_A3, b, to));
		else if (length + to == width)
			rv_extend(e, R_A3, b, to, false);
		else {
			rv_li(e, R_A3, keep);
			rv_alu(e, R_A3, 7, b, R_A3, 0);
		}
		rv_alu(e, rd, 6, R_A0, R_A3, 0);
		return rd;
	}
	return result;
}

/* A Zicond select can test a flag producer's value directly. A deferred
	subtraction may have no SSA result, so use its operands in that case. */
static unsigned select_test(rv_emitter *e, const c64_ir_op *fp) {
	bool word = fp->type == C64_I32;
	c64_value val = !fp->mode && fp->c ? fp->c : fp->a;
	unsigned v = rv_input(e, val, R_A3);
	if (fp->mode && fp->b) {
		const c64_ir_op *rb = &e->unit->ops[e->unit->definitions[fp->b - 1]];
		if (rb->tag == C64_IR_CONST && rb->imm) {
			uint64_t neg = word ? c64_sign_extend(0 - rb->imm, 32) : 0 - rb->imm;
			if (neg == c64_sign_extend(neg, 12)) {
				rv_put(e, rv_i(word ? RV_IMMW : RV_IMM, R_A3, 0, v, (int)(int64_t)neg));
				return R_A3;
			}
		}
		unsigned r = rv_input(e, fp->b, R_A4);
		if (r) {
			rv_put(e, rv_r(word ? RV_OPW : RV_OP, R_A3, 0, v, r, 32));
			return R_A3;
		}
	}
	if (word && v && !rv_is_zero32(e, val) && !rv_is_sign32(e, val)) {
		rv_extend(e, R_A3, v, 32, true);
		return R_A3;
	}
	return v;
}

static void select_zicond(rv_emitter *e, unsigned rd, unsigned a, unsigned b, unsigned test) {
	if (!a || !b)
		rv_put(e, rv_scalar(a ? RV_CZERO_EQZ : RV_CZERO_NEZ, rd, a ? a : b, test));
	else {
		rv_put(e, rv_scalar(RV_CZERO_NEZ, R_A0, b, test));
		rv_put(e, rv_scalar(RV_CZERO_EQZ, R_A3, a, test));
		rv_alu(e, rd, 6, R_A0, R_A3, 0);
	}
}

unsigned rv_integer(rv_emitter *e, const c64_ir_op *p, unsigned rd, unsigned a, unsigned b) {
	unsigned width = c64_ir_width(p->type);
	switch (p->tag) {
	case C64_IR_CONST:
		rv_li(e, rd, p->imm);
		return rd;
	case C64_IR_ADD:
		rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 0));
		return rd;
	case C64_IR_SUB:
		rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 32));
		return rd;
	case C64_IR_MUL:
		rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, 0, a, b, 1));
		return rd;
	case C64_IR_MUL_HIGH:
		rv_alu(e, rd, p->mode ? 1u : 3u, a, b, 1);
		return rd;
	case C64_IR_AND:
		rv_alu(e, rd, 7, a, b, 0);
		return rd;
	case C64_IR_OR:
		rv_alu(e, rd, 6, a, b, 0);
		return rd;
	case C64_IR_XOR:
		rv_alu(e, rd, 4, a, b, 0);
		return rd;
	case C64_IR_LSL:
	case C64_IR_LSR:
	case C64_IR_ASR:
	case C64_IR_ROR:
		if (p->tag == C64_IR_ROR && rv_has(e, C64_ZBB)) {
			rv_put(e, rv_scalar(width == 32 ? RV_RORIW : RV_RORI, rd, a, (unsigned)p->imm));
			return rd;
		}
		if (p->tag == C64_IR_ROR) {
			unsigned op = width == 32 ? RV_IMMW : RV_IMM;
			unsigned n = (unsigned)p->imm;
			rv_put(e, rv_i(op, R_A3, 1, a, (int)((width - n) & (width - 1u))));
			rv_put(e, rv_i(op, rd, 5, a, (int)n));
			rv_alu(e, rd, 6, rd, R_A3, 0);
			return rd;
		}
		{
			unsigned func = p->tag == C64_IR_LSL ? 1u : 5u;
			rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, rd, func, a,
							(int)p->imm + (p->tag == C64_IR_ASR ? 1024 : 0)));
			return rd;
		}
	case C64_IR_SHIFT:
		shift(e, rd, a, b, width, p->mode);
		return rd;
	case C64_IR_DIV: {
		if (!b)
			return R_ZERO;
		const c64_ir_op *divisor = &e->unit->ops[e->unit->definitions[p->b - 1]];
		if (divisor->tag == C64_IR_CONST) {
			uint64_t k = divisor->imm & c64_low_mask(width);
			if (!k)
				return R_ZERO;
			if (!p->mode && !(k & (k - 1u)))
				rv_put(e, rv_i(width == 32 ? RV_IMMW : RV_IMM, rd, 5, a, __builtin_ctzll(k)));
			else
				rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, rd, p->mode ? 4u : 5u, a, b, 1));
			return rd;
		}
		if (width == 32 && !rv_is_zero32(e, p->b) && !rv_is_sign32(e, p->b)) {
			rv_extend(e, R_T1, b, 32, true);
			b = R_T1;
		}
		if (rv_has(e, C64_ZICOND)) {
			/* RISC-V division by zero produces all ones without trapping. */
			unsigned quotient = rd == b ? R_A0 : rd;
			rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, quotient, p->mode ? 4u : 5u, a, b, 1));
			rv_put(e, rv_scalar(RV_CZERO_EQZ, rd, quotient, b));
			return rd;
		}
		unsigned dst = (rd != a && rd != b) ? rd : R_A0;
		rv_li(e, dst, 0);
		uint32_t zero = rv_edge(e, rv_b(0, b, 0, 0));
		rv_put(e, rv_r(width == 32 ? RV_OPW : RV_OP, dst, p->mode ? 4u : 5u, a, b, 1));
		rv_bind(e, zero, rv_offset(e));
		return dst;
	}
	case C64_IR_UNARY:
		unary(e, rd, a, width, p->mode);
		return rd;
	case C64_IR_EXTEND:
		rv_extend(e, rd, a, p->bits, p->mode != 0);
		return rd;
	case C64_IR_BITFIELD:
		return bitfield(e, p, rd, a, b);
	case C64_IR_SELECT: {
		uint32_t op = (uint32_t)(p - e->unit->ops);
		const struct rv_sel_fold *sf = &e->sel_fold[op];
		if (!sf->op && !p->imm && (p->condition >= C64_AL ||
			(p->mode == C64_SELECT && a == b) || (p->mode == C64_NEGATE && !a && !b)))
			return a;
		if (!sf->op && !p->imm && p->mode == C64_SELECT && p->condition <= C64_NE &&
			rv_has(e, C64_ZICOND) && e->side_flag[op] > 0 && !e->ccmp_flag[op] &&
			e->pred_flag_op != (uint32_t)e->side_flag[op]) {
			const c64_ir_op *fp = &e->unit->ops[e->side_flag[op] - 1];
			unsigned test = select_test(e, fp);
			bool eq = p->condition == C64_EQ;
			select_zicond(e, rd, eq ? b : a, eq ? a : b, test);
			return rd;
		}
		bool invert_cond = !sf->op && p->mode == C64_INCREMENT && a == b && p->condition < C64_AL;
		bool swap_sel = false;
		if (!sf->op && !p->imm && p->mode == C64_SELECT && e->side_flag[op] > 0 &&
			!e->ccmp_flag[op] && p->condition < C64_AL &&
			!(e->pred_flag_op == (uint32_t)e->side_flag[op] && e->pred_cond == p->condition)) {
			if (e->pred_flag_op == (uint32_t)e->side_flag[op] &&
				e->pred_cond == (c64_condition)(p->condition ^ 1u)) {
				swap_sel = true;
			} else if (p->condition >= C64_CS && p->condition != C64_MI && p->condition != C64_PL &&
						p->condition != C64_VS && p->condition != C64_VC) {
				const c64_ir_op *fp = &e->unit->ops[e->side_flag[op] - 1];
				const c64_ir_op *rb =
					fp->b ? &e->unit->ops[e->unit->definitions[fp->b - 1]] : nullptr;
				bool sign = p->condition >= C64_GE;
				bool swap = p->condition == C64_GT || p->condition == C64_LE ||
							p->condition == C64_HI || p->condition == C64_LS;
				bool imm_inv = false;
				if (fp->tag == C64_IR_FLAGS && !fp->mode && fp->c &&
					(p->condition == C64_CS || p->condition == C64_CC)) {
					imm_inv = p->condition == C64_CC;
				} else if (rb && rb->tag == C64_IR_CONST) {
					int64_t k = fp->type == C64_I32 ? (int64_t)(int32_t)rb->imm : (int64_t)rb->imm;
					uint64_t uk = fp->type == C64_I32 ? (uint32_t)rb->imm : rb->imm;
					if (!fp->mode) {
						k = -k;
						uk = (uint64_t)k;
					}
					if (!swap && (sign ? (k >= -2048 && k <= 2047) : (uk <= 2047)))
						imm_inv = p->condition == C64_CS || p->condition == C64_GE;
					else if (swap && (sign ? (k >= -2049 && k < 2047) : (uk < 2047)))
						imm_inv = p->condition == C64_GT || p->condition == C64_HI;
					else
						imm_inv = p->condition == C64_CS || p->condition == C64_LS ||
									p->condition == C64_GE || p->condition == C64_LE;
				} else {
					imm_inv = p->condition == C64_CS || p->condition == C64_LS ||
								p->condition == C64_GE || p->condition == C64_LE;
				}
				swap_sel = imm_inv;
			}
		}
		if (swap_sel) {
			unsigned tmp = a;
			a = b;
			b = tmp;
		}
		c64_condition cond =
			(invert_cond || swap_sel) ? (c64_condition)(p->condition ^ 1u) : p->condition;
		uint32_t start = e->art->word_count;
		if (e->ccmp_flag[op] > 0) {
			const c64_ir_op *fp1 = &e->unit->ops[e->ccmp_flag[op] - 1];
			const c64_ir_op *cc = &e->unit->ops[e->side_flag[op] - 1];
			unsigned out = rv_bool(e);
			rv_compare_predicate(e, fp1, cc->condition);
			rv_move(e, R_A0, out);
			rv_compare_predicate(e, cc, cond);
			if (c64_condition_holds(cond, (uint32_t)cc->fallback << 28)) {
				rv_put(e, rv_i(RV_IMM, R_A0, 4, R_A0, 1));
				rv_alu(e, out, 6, R_A0, out, 0);
			} else {
				rv_alu(e, out, 7, R_A0, out, 0);
			}
			e->pred_flag_op = 0;
		} else if (e->side_flag[op] > 0) {
			if (e->pred_flag_op != (uint32_t)e->side_flag[op] || e->pred_cond != cond) {
				rv_compare_predicate(e, &e->unit->ops[e->side_flag[op] - 1], cond);
				e->pred_flag_op = (uint32_t)e->side_flag[op];
				e->pred_cond = cond;
			}
		} else {
			e->pred_flag_op = 0;
			rv_predicate(e, cond);
		}
		if (p->imm && e->chain && !rv_no_budget_count(e)) {
			if (p->imm == 1)
				rv_alu(e, R_T3, 0, R_T3, rv_bool(e), 0);
			else if (p->imm == 2 && rv_has(e, C64_ZBA))
				rv_put(e, rv_scalar(RV_SH1ADD, R_T3, rv_bool(e), R_T3));
			else if (p->imm == 4 && rv_has(e, C64_ZBA))
				rv_put(e, rv_scalar(RV_SH2ADD, R_T3, rv_bool(e), R_T3));
			else {
				rv_shift_i(e, R_A0, rv_bool(e), p->imm == 4 ? 2u : 1u, C64_SHIFT_LSL);
				if (p->imm == 3)
					rv_alu(e, R_A0, 0, R_A0, rv_bool(e), 0);
				rv_alu(e, R_T3, 0, R_T3, R_A0, 0);
			}
		}
		if (sf->op) {
			const c64_ir_op *dq = &e->unit->ops[e->unit->definitions[sf->delta - 1]];
			if (sf->op == RV_SF_ADD && dq->tag == C64_IR_CONST && dq->imm == 1) {
				if (sf->invert) {
					rv_alu(e, rd, 0, a, rv_bool(e), 0);
				} else {
					rv_put(e, rv_i(RV_IMM, R_A0, 4, rv_bool(e), 1));
					rv_alu(e, rd, 0, a, R_A0, 0);
				}
				return rd;
			}
			rv_put(e, rv_scalar(sf->invert ? RV_CZERO_EQZ : RV_CZERO_NEZ, R_A0, b, rv_bool(e)));
			unsigned f = sf->op == RV_SF_OR ? 6u : sf->op == RV_SF_XOR ? 4u : 0u;
			unsigned hi = sf->op == RV_SF_SUB ? 32u : 0u;
			rv_alu(e, rd, f, a, R_A0, hi);
			return rd;
		}
		if (p->mode == C64_INCREMENT && a == b) {
			if (invert_cond) {
				if (a)
					rv_alu(e, rd, 0, a, rv_bool(e), 0);
				else if (!p->imm && (!e->incoming_compare || e->side_flag[op] > 0) &&
						e->art->word_count > start) {
					/* CSET: send the final boolean ALU instruction straight to rd.
						The old predicate register no longer holds a reusable result. */
					uint32_t *last = &e->art->words[e->art->word_count - 1];
					*last = (*last & ~(31u << 7)) | (rd << 7);
					e->pred_flag_op = 0;
				} else
					rv_move(e, rd, rv_bool(e));
			} else {
				rv_put(e, rv_i(RV_IMM, R_A0, 4, rv_bool(e), 1));
				if (a)
					rv_alu(e, rd, 0, a, R_A0, 0);
				else
					rv_move(e, rd, R_A0);
			}
			return rd;
		}
		if (p->mode == C64_INVERT && a == b) {
			rv_addi(e, a ? R_A0 : rd, rv_bool(e), -1);
			if (a)
				rv_alu(e, rd, 4, a, R_A0, 0);
			return rd;
		}
		if (p->mode == C64_NEGATE && a == b && rv_has(e, C64_ZICOND)) {
			rv_addi(e, R_A3, rv_bool(e), -1);
			rv_alu(e, R_A0, 4, a, R_A3, 0);
			rv_alu(e, rd, 0, R_A0, R_A3, 32);
			return rd;
		}
		bool plain = p->mode == C64_SELECT || (p->mode == C64_NEGATE && !b);
		if (plain && rv_has(e, C64_ZICOND)) {
			select_zicond(e, rd, a, b, rv_bool(e));
			return rd;
		}
		if (plain && (!a || !b)) {
			if (a)
				rv_alu(e, R_A0, 0, 0, rv_bool(e), 32);
			else
				rv_addi(e, R_A0, rv_bool(e), -1);
			rv_alu(e, rd, 7, a ? a : b, R_A0, 0);
			return rd;
		}
		if (!rv_has(e, C64_ZICOND)) {
			if (p->mode == C64_SELECT && rd == b && rd != a && rd != rv_bool(e)) {
				uint32_t keep = rv_edge(e, rv_b(0, rv_bool(e), 0, 0));
				rv_move(e, rd, a);
				rv_bind(e, keep, rv_offset(e));
				return rd;
			}
			unsigned out = (rd != b && rd != rv_bool(e)) ? rd : R_A0;
			rv_move(e, out, a);
			uint32_t yes = rv_edge(e, rv_b(1, rv_bool(e), 0, 0));
			switch (p->mode) {
			case C64_INCREMENT:
				rv_addi(e, out, b, 1);
				break;
			case C64_INVERT:
				rv_put(e, rv_i(RV_IMM, out, 4, b, -1));
				break;
			case C64_NEGATE:
				rv_alu(e, out, 0, 0, b, 32);
				break;
			default:
				rv_move(e, out, b);
				break;
			}
			rv_bind(e, yes, rv_offset(e));
			return out;
		}
		switch (p->mode) {
		case C64_INCREMENT:
			rv_addi(e, R_A0, b, 1);
			break;
		case C64_INVERT:
			rv_put(e, rv_i(RV_IMM, R_A0, 4, b, -1));
			break;
		case C64_NEGATE:
			rv_alu(e, R_A0, 0, 0, b, 32);
			break;
		default:
			rv_move(e, R_A0, b);
			break;
		}
		select_zicond(e, rd, a, R_A0, rv_bool(e));
		return rd;
	}
	case C64_IR_ADDRESS:
		rv_move(e, rd, a);
		return rd;
	case C64_IR_OFFSET:
		if (p->imm == c64_sign_extend(p->imm, 12))
			rv_addi(e, rd, a, (int)(int64_t)p->imm);
		else {
			rv_li(e, R_A0, p->imm);
			rv_alu(e, rd, 0, R_A0, a, 0);
		}
		return rd;
	default:
		e->status = C64_ERR_FORMAT;
		return R_A0;
	}
}
