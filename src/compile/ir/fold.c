#include "compile/ir/ir.h"
#include "core/abi/versions.h"
#include "core/base/arena.h"
#include <string.h>

uint32_t c64_ir_flags(uint64_t a, uint64_t b, uint64_t result, c64_ir_type type, bool subtract) {
	unsigned width = c64_ir_width(type);
	uint64_t mask = c64_low_mask(width), sign = UINT64_C(1) << (width - 1);
	a &= mask;
	b &= mask;
	result &= mask;
	bool carry = subtract ? a >= b : result < a;
	uint64_t overflow = (subtract ? a ^ b : ~(a ^ b)) & (a ^ result);
	return (uint32_t)((result & sign) != 0) << 31 | (uint32_t)(result == 0) << 30 |
			(uint32_t)carry << 29 | (uint32_t)((overflow & sign) != 0) << 28;
}

static uint64_t high_product(uint64_t a, uint64_t b, bool signed_op) {
	uint64_t al = (uint32_t)a, bl = (uint32_t)b, ah = a >> 32, bh = b >> 32;
	uint64_t mid = ah * bl + ((al * bl) >> 32);
	uint64_t high = ah * bh + (mid >> 32) + (((uint32_t)mid + al * bh) >> 32);
	if (signed_op && a >> 63)
		high -= b;
	if (signed_op && b >> 63)
		high -= a;
	return high;
}

static uint64_t shift(uint64_t a, unsigned n, unsigned width, unsigned mode) {
	if (!n)
		return a;
	switch (mode) {
	case C64_SHIFT_LSL: return a << n;
	case C64_SHIFT_LSR: return a >> n;
	case C64_SHIFT_ASR: return c64_sign_extend(a >> n, width - n);
	default: return (a >> n) | (a << (width - n));
	}
}

static uint64_t unary(uint64_t a, unsigned width, unsigned mode) {
	uint64_t result = 0;
	if (mode == C64_CLZ) {
		while (result < width && !(a & (UINT64_C(1) << (width - 1 - result))))
			++result;
	} else if (mode == C64_REVERSE_BITS) {
		for (unsigned i = 0; i < width; ++i)
			result |= ((a >> i) & 1) << (width - 1 - i);
	} else {
		unsigned bytes = 1u << mode;
		for (unsigned i = 0; i < width / 8; ++i)
			result |= ((a >> (8 * i)) & 255) << (8 * (i ^ (bytes - 1)));
	}
	return result;
}

uint64_t c64_ir_evaluate(const c64_ir_op *op, uint64_t a, uint64_t b, uint32_t nzcv) {
	unsigned w = c64_ir_width(op->type);
	uint64_t mask = c64_low_mask(w), r;
	a &= mask;
	b &= mask;
	switch (op->tag) {
	case C64_IR_CONST: r = op->imm; break;
	case C64_IR_ADD: r = a + b; break;
	case C64_IR_SUB: r = a - b; break;
	case C64_IR_MUL: r = a * b; break;
	case C64_IR_MUL_HIGH: r = high_product(a, b, op->mode != 0); break;
	case C64_IR_AND: r = a & b; break;
	case C64_IR_OR: r = a | b; break;
	case C64_IR_XOR: r = a ^ b; break;
	case C64_IR_LSL:
	case C64_IR_LSR:
	case C64_IR_ASR:
	case C64_IR_ROR: r = shift(a, (unsigned)op->imm, w, (unsigned)op->tag - C64_IR_LSL); break;
	case C64_IR_SHIFT: r = shift(a, (unsigned)(b & (w - 1)), w, op->mode); break;
	case C64_IR_DIV: {
		uint64_t sign = UINT64_C(1) << (w - 1);
		bool na = op->mode && (a & sign), nb = op->mode && (b & sign);
		uint64_t dividend = na ? -a & mask : a, divisor = nb ? -b & mask : b;
		r = divisor ? dividend / divisor : 0;
		if (na != nb)
			r = -r;
		break;
	}
	case C64_IR_UNARY: r = unary(a, w, op->mode); break;
	case C64_IR_EXTEND: r = op->mode ? c64_sign_extend(a, op->bits) : a & c64_low_mask(op->bits); break;
	case C64_IR_BITFIELD: {
		unsigned rotate = (unsigned)op->imm, last = op->bits;
		unsigned from = rotate > last ? 0 : rotate;
		unsigned to = rotate > last ? w - rotate : 0;
		unsigned len = last - from + 1;
		uint64_t field = (a >> from) & c64_low_mask(len);
		if (op->mode == C64_FIELD_SIGNED)
			field = c64_sign_extend(field, len);
		r = field << to;
		if (op->mode == C64_FIELD_INSERT)
			r |= b & ~(c64_low_mask(len) << to);
		break;
	}
	case C64_IR_SELECT:
		if (c64_condition_holds(op->condition, nzcv))
			r = a;
		else if (op->mode == C64_INCREMENT)
			r = b + 1;
		else if (op->mode == C64_INVERT)
			r = ~b;
		else if (op->mode == C64_NEGATE)
			r = -b;
		else
			r = b;
		break;
	case C64_IR_ADDRESS: r = a; break;
	case C64_IR_OFFSET: r = a + op->imm; break;
	default: return 0;
	}
	return r & mask;
}

static bool same_expression(const c64_ir_op *a, const c64_ir_op *b) {
	return a->tag == b->tag && a->type == b->type && a->a == b->a && a->b == b->b && a->imm == b->imm &&
			a->mode == b->mode && a->bits == b->bits;
}

static inline uint32_t expr_sig(const c64_ir_op *op) {
	uint32_t h = (uint32_t)op->tag | ((uint32_t)op->type << 6) | ((uint32_t)op->mode << 8) |
				((uint32_t)op->bits << 12);
	h ^= (uint32_t)op->a * UINT32_C(0x9e3779b1);
	h ^= (uint32_t)op->b * UINT32_C(0x85ebca77);
	h ^= (uint32_t)op->imm ^ (uint32_t)(op->imm >> 32);
	return h;
}

/* The input has been verified. During compaction definitions maps each old
	SSA ID to the surviving definition. Rebuild the dense index after the
	terminator has consumed the last old ID. */
void c64_ir_fold(c64_ir *u) {
	bool has_join = false;
	uint64_t join_bits[(C64_BLOCK_INSNS + 63u) / 64u] = {0};
	if (u->instructions > 2u) {
		for (uint32_t i = 0; i < u->count; ++i) {
			if (u->ops[i].tag != C64_IR_SIDE_EXIT)
				continue;
			uint64_t tgt = u->ops[i].imm;
			for (uint32_t k = u->ops[i].origin + 1u;
				k < u->instructions && k < C64_BLOCK_INSNS; ++k) {
				if (u->origins[k].pc.value == tgt) {
					has_join = true;
					join_bits[k >> 6] |= UINT64_C(1) << (k & 63u);
					break;
				}
			}
		}
	}
	uint16_t cse[256] = {0};
	uint16_t small_def[128];
	size_t dmark = 0;
	uint16_t *new_def = u->values <= 128u
							? small_def
							: c64_host_scratch_push((size_t)u->values * sizeof(*new_def), &dmark);
	if (!new_def)
		return;
	uint32_t cse_floor = 0, last_origin = 0;
	uint16_t count = 0, values = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_op op = u->ops[i];
		if (has_join) {
			while (last_origin < op.origin) {
				++last_origin;
				if (last_origin < C64_BLOCK_INSNS &&
					((join_bits[last_origin >> 6] >> (last_origin & 63u)) & 1u))
					cse_floor = count;
			}
		}
		uint32_t left = op.a ? u->definitions[op.a - 1] : 0;
		uint32_t right = op.b ? u->definitions[op.b - 1] : 0;
		if (op.a)
			op.a = u->ops[left].dst;
		if (op.b)
			op.b = u->ops[right].dst;
		if (op.c)
			op.c = u->ops[u->definitions[op.c - 1]].dst;
		if (op.b &&
			(op.tag == C64_IR_ADD || op.tag == C64_IR_MUL || op.tag == C64_IR_AND ||
			op.tag == C64_IR_OR || op.tag == C64_IR_XOR) &&
			u->ops[left].tag == C64_IR_CONST && u->ops[right].tag != C64_IR_CONST) {
			uint32_t tmp = left;
			left = right;
			right = tmp;
			c64_value v = op.a;
			op.a = op.b;
			op.b = v;
		}
		if (op.a && op.tag < C64_IR_LOAD && op.tag != C64_IR_SELECT &&
			u->ops[left].tag == C64_IR_CONST && (!op.b || u->ops[right].tag == C64_IR_CONST)) {
			op.imm = c64_ir_evaluate(&op, u->ops[left].imm, op.b ? u->ops[right].imm : 0, 0);
			op.tag = C64_IR_CONST;
			op.a = op.b = 0;
		}
		if (op.tag == C64_IR_BITFIELD && !op.imm &&
			(op.mode == C64_FIELD_UNSIGNED || op.mode == C64_FIELD_SIGNED) &&
			(op.bits == 7u || op.bits == 15u || op.bits == 31u)) {
			unsigned ext_bits = (unsigned)op.bits + 1u;
			unsigned w = c64_ir_width(op.type);
			if (ext_bits <= w && ext_bits <= c64_ir_width(u->ops[left].type)) {
				op.tag = C64_IR_EXTEND;
				op.b = 0;
				op.bits = (uint8_t)ext_bits;
				op.mode = op.mode == C64_FIELD_SIGNED ? 1u : 0u;
				op.imm = 0;
			}
		}
		uint32_t keep = count;
		if (op.tag == C64_IR_EXTEND && op.a && u->ops[left].tag == C64_IR_EXTEND &&
			u->ops[left].a) {
			if (u->ops[left].bits >= op.bits) {
				uint32_t grand = new_def[u->ops[left].a - 1u];
				if (op.bits <= c64_ir_width(u->ops[grand].type)) {
					op.a = u->ops[left].a;
					left = grand;
				}
			} else if (u->ops[left].mode == op.mode && op.type == u->ops[left].type) {
				keep = left;
			}
		}
		if (keep == count && op.tag == C64_IR_EXTEND && !op.mode && op.a &&
			u->ops[left].tag == C64_IR_AND && op.type == u->ops[left].type && u->ops[left].b) {
			const c64_ir_op *lm = &u->ops[new_def[u->ops[left].b - 1u]];
			if (lm->tag == C64_IR_CONST && (lm->imm & ~c64_low_mask(op.bits)) == 0)
				keep = left;
		}
		if (keep == count && (op.tag == C64_IR_LSL || op.tag == C64_IR_LSR || op.tag == C64_IR_ASR) &&
			op.a && u->ops[left].tag == op.tag && op.type == u->ops[left].type && u->ops[left].a) {
			unsigned w = c64_ir_width(op.type);
			uint64_t total = op.imm + u->ops[left].imm;
			if (total < w) {
				op.a = u->ops[left].a;
				op.imm = total;
				left = new_def[op.a - 1u];
			} else if (op.tag == C64_IR_ASR) {
				op.a = u->ops[left].a;
				op.imm = w - 1u;
				left = new_def[op.a - 1u];
			} else {
				op.tag = C64_IR_CONST;
				op.a = op.b = 0;
				op.imm = 0;
			}
		}
		if (keep == count && op.a && op.b && u->ops[right].tag == C64_IR_CONST &&
			op.type == u->ops[left].type) {
			uint64_t c2 = u->ops[right].imm;
			if (op.tag == C64_IR_AND && u->ops[left].tag == C64_IR_EXTEND && !u->ops[left].mode &&
				(c2 & c64_low_mask(u->ops[left].bits)) == c64_low_mask(u->ops[left].bits)) {
				keep = left;
			} else if (u->ops[left].tag == op.tag && u->ops[left].b &&
						(op.tag == C64_IR_AND || op.tag == C64_IR_OR || op.tag == C64_IR_XOR)) {
				const c64_ir_op *lc = &u->ops[new_def[u->ops[left].b - 1u]];
				if (lc->tag == C64_IR_CONST) {
					uint64_t c1 = lc->imm;
					uint64_t mask = c64_low_mask(c64_ir_width(op.type));
					if (op.tag == C64_IR_AND) {
						if ((c1 & c2) == c1)
							keep = left;
						else if ((c1 & c2) == 0) {
							op.tag = C64_IR_CONST;
							op.a = op.b = 0;
							op.imm = 0;
						}
					} else if (op.tag == C64_IR_OR) {
						if ((c1 | c2) == c1)
							keep = left;
						else if (((c1 | c2) & mask) == mask) {
							op.tag = C64_IR_CONST;
							op.a = op.b = 0;
							op.imm = mask;
						}
					} else if (op.tag == C64_IR_XOR && c1 == c2 && u->ops[left].a) {
						keep = new_def[u->ops[left].a - 1u];
					}
				}
			}
		}
		if (op.tag == C64_IR_OFFSET && op.a && u->ops[left].tag == C64_IR_OFFSET &&
			op.type == u->ops[left].type) {
			uint64_t sum = (u->ops[left].imm + op.imm) & c64_low_mask(c64_ir_width(op.type));
			if (sum) {
				op.a = u->ops[left].a;
				op.imm = sum;
			} else {
				uint32_t lim = left > 32 ? left - 32 : 0;
				for (uint32_t k = left; k > lim; --k)
					if (u->ops[k - 1].dst == u->ops[left].a) {
						keep = k - 1;
						break;
					}
			}
		}
		bool cse_eligible = false;
		uint32_t h1 = 0, h2 = 0;
		if (keep == count && op.dst && op.tag != C64_IR_IMPORT && op.tag != C64_IR_SELECT &&
			op.tag != C64_IR_LOAD) {
			bool zero = op.b && u->ops[right].tag == C64_IR_CONST && !u->ops[right].imm;
			bool ones = op.b && u->ops[right].tag == C64_IR_CONST &&
						u->ops[right].imm == c64_low_mask(c64_ir_width(op.type));
			bool one = op.b && u->ops[right].tag == C64_IR_CONST && u->ops[right].imm == 1;
			bool same = op.a && op.a == op.b;
			unsigned load_bits = op.a && u->ops[left].tag == C64_IR_LOAD &&
										u->ops[left].size > 0 && u->ops[left].size <= 2
									? (unsigned)u->ops[left].size * 8u
									: 0u;
			bool subload_mask =
				load_bits && op.type == u->ops[left].type &&
				((op.tag == C64_IR_AND && op.b && u->ops[right].tag == C64_IR_CONST &&
					(u->ops[right].imm & c64_low_mask(load_bits)) == c64_low_mask(load_bits)) ||
				(op.tag == C64_IR_EXTEND && !op.mode && op.bits >= load_bits));
			if ((op.tag == C64_IR_EXTEND && op.type == u->ops[left].type &&
				op.bits == c64_ir_width(op.type)) ||
				subload_mask ||
				(ones && op.tag == C64_IR_AND) ||
				(one && (op.tag == C64_IR_MUL || op.tag == C64_IR_DIV)) ||
				(same && (op.tag == C64_IR_AND || op.tag == C64_IR_OR)) ||
				(zero && (op.tag == C64_IR_ADD || op.tag == C64_IR_SUB || op.tag == C64_IR_OR ||
							op.tag == C64_IR_XOR)) ||
				(!op.imm &&
				((op.tag >= C64_IR_LSL && op.tag <= C64_IR_ROR) || op.tag == C64_IR_OFFSET)))
				keep = left;
			else if ((same && (op.tag == C64_IR_SUB || op.tag == C64_IR_XOR)) ||
					(zero && (op.tag == C64_IR_AND || op.tag == C64_IR_MUL))) {
				op.tag = C64_IR_CONST;
				op.a = op.b = 0;
				op.imm = 0;
			} else {
				if (op.tag == C64_IR_AND && op.b && u->ops[right].tag == C64_IR_CONST &&
					(u->ops[right].imm == 0xffffu ||
					(op.type == C64_I64 && u->ops[right].imm == UINT32_MAX))) {
					op.tag = C64_IR_EXTEND;
					op.b = 0;
					op.bits = u->ops[right].imm == UINT32_MAX ? 32u : 16u;
					op.mode = 0;
					op.imm = 0;
				}
				/* 2-way 256-slot direct-mapped CSE within a 128-op live-range cap. */
				uint32_t s = expr_sig(&op);
				h1 = (s ^ (s >> 16)) & 255u;
				h2 = ((s >> 8) ^ (s >> 20)) & 255u;
				uint32_t s1 = cse[h1], s2 = cse[h2];
				if (s1 && s1 - 1u >= cse_floor && count - (s1 - 1u) <= 128u &&
					same_expression(&op, &u->ops[s1 - 1u]))
					keep = s1 - 1u;
				else if (s2 && s2 - 1u >= cse_floor && count - (s2 - 1u) <= 128u &&
						same_expression(&op, &u->ops[s2 - 1u]))
					keep = s2 - 1u;
				cse_eligible = true;
			}
		}
		if (op.dst) {
			u->definitions[op.dst - 1] = keep;
			if (keep != count)
				continue;
			op.dst = ++values;
			new_def[op.dst - 1u] = count;
		}
		if (cse_eligible) {
			if (cse[h1] && h2 != h1)
				cse[h2] = cse[h1];
			cse[h1] = (uint16_t)(count + 1u);
		}
		u->ops[count++] = op;
	}
	if (u->term.value)
		u->term.value = u->ops[u->definitions[u->term.value - 1]].dst;
	u->count = count;
	u->values = values;
	for (uint32_t i = 0; i < values; ++i)
		u->definitions[i] = new_def[i];
	if (new_def != small_def)
		c64_host_scratch_pop(new_def, dmark);
}
