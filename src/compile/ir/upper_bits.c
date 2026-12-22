#include "compile/ir/ir.h"

c64_upper c64_ir_upper(const c64_ir_op *op) {
	if (op->type == C64_I32 || (op->tag == C64_IR_CONST && op->imm <= UINT32_MAX) ||
		(op->tag == C64_IR_LOAD && op->size <= 4))
		return C64_UPPER_ZERO;
	if (op->tag == C64_IR_EXTEND && op->bits <= 32)
		return op->mode ? C64_UPPER_SIGN : C64_UPPER_ZERO;
	return C64_UPPER_UNKNOWN;
}

void c64_ir_upper_bits(const c64_ir *u, c64_upper *properties) {
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if (p->dst) {
			c64_upper upper = c64_ir_upper(p);
			c64_upper a = p->a ? properties[p->a - 1] : C64_UPPER_UNKNOWN;
			c64_upper b = p->b ? properties[p->b - 1] : C64_UPPER_UNKNOWN;
			if (p->tag == C64_IR_ADDRESS || (p->tag == C64_IR_EXTEND && p->bits == 64))
				upper = a;
			if ((p->tag == C64_IR_AND && (a == C64_UPPER_ZERO || b == C64_UPPER_ZERO)) ||
				((p->tag == C64_IR_OR || p->tag == C64_IR_XOR ||
					(p->tag == C64_IR_SELECT && p->mode == C64_SELECT)) &&
				a == C64_UPPER_ZERO && b == C64_UPPER_ZERO) ||
				(p->tag == C64_IR_LSR && (p->imm >= 32 || a == C64_UPPER_ZERO)) ||
				(p->tag == C64_IR_BITFIELD && p->mode == C64_FIELD_UNSIGNED && p->imm <= p->bits &&
				p->bits - p->imm < 32))
				upper = C64_UPPER_ZERO;
			properties[p->dst - 1] =
				upper == C64_UPPER_UNKNOWN && p->type == C64_I64 ? C64_UPPER_DEAD : upper;
		}
		if (p->a && !(p->tag == C64_IR_EXTEND && p->bits <= 32) &&
			properties[p->a - 1] == C64_UPPER_DEAD)
			properties[p->a - 1] = C64_UPPER_UNKNOWN;
		if (p->b && !(p->tag == C64_IR_STORE && p->size <= 4) &&
			properties[p->b - 1] == C64_UPPER_DEAD)
			properties[p->b - 1] = C64_UPPER_UNKNOWN;
		if (p->c && properties[p->c - 1] == C64_UPPER_DEAD)
			properties[p->c - 1] = C64_UPPER_UNKNOWN;
	}
	if (u->term.value && properties[u->term.value - 1] == C64_UPPER_DEAD)
		properties[u->term.value - 1] = C64_UPPER_UNKNOWN;
}
