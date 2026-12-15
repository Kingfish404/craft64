#include "compile/ir/ir.h"
#include "core/abi/versions.h"
#include "isa/aarch64/decode/helpers.h"
#include <string.h>

/* Forward guest state through a single-entry trace. A W import observes
	only the low word. A W write defines both architectural views. */
void c64_region_forward(c64_ir *u) {
	c64_value state[32] = {0};
	bool full[32] = {0};
	uint32_t scanned = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_op *p = &u->ops[i];
		while (scanned < p->origin) {
			if (u->origins[scanned].opcode == C64_OP_SIMD) {
				c64_helper h;
				if (c64_helper_classify(u->origins[scanned].word, &h)) {
					uint64_t writes = h.effects.write_gpr;
					while (writes) {
						unsigned g = (unsigned)__builtin_ctzll(writes);
						state[g] = 0;
						full[g] = false;
						writes &= writes - 1u;
					}
				}
			}
			++scanned;
		}
		if (p->tag != C64_IR_IMPORT && p->tag != C64_IR_WRITE)
			continue;
		unsigned reg = p->reg;
		if (p->tag == C64_IR_WRITE) {
			state[reg] = p->a;
			full[reg] = true;
		} else if (state[reg] && (full[reg] || p->type == C64_I32)) {
			c64_ir_type src = u->ops[u->definitions[state[reg] - 1]].type;
			p->tag = C64_IR_EXTEND;
			p->a = state[reg];
			p->bits = (uint8_t)(src == C64_I32 || p->type == C64_I32 ? 32 : 64);
		} else {
			state[reg] = p->dst;
			full[reg] = p->type == C64_I64;
		}
	}
}

typedef struct {
	c64_value base, val;
	int64_t disp;
	uint8_t size, alignment;
	bool from_load;
} mem_slot;

static bool split_mem_addr(const c64_ir *u, c64_value addr, c64_value *base_out,
							int64_t *disp_out) {
	int64_t disp = 0;
	c64_value cur = addr;
	for (unsigned depth = 0; depth < 4 && cur; ++depth) {
		const c64_ir_op *d = &u->ops[u->definitions[cur - 1]];
		if (d->tag == C64_IR_ADDRESS) {
			cur = d->a;
		} else if (d->tag == C64_IR_OFFSET) {
			int64_t off = (int64_t)d->imm;
			if (off < -1048576 || off > 1048576)
				return false;
			disp += off;
			cur = d->a;
		} else if (d->tag == C64_IR_ADD && d->type == C64_I64 && d->a && d->b) {
			const c64_ir_op *rb = &u->ops[u->definitions[d->b - 1]];
			if (rb->tag != C64_IR_CONST)
				break;
			int64_t off = (int64_t)rb->imm;
			if (off < -1048576 || off > 1048576)
				return false;
			disp += off;
			cur = d->a;
		} else {
			break;
		}
	}
	if (!cur || disp < -1048576 || disp > 1048576)
		return false;
	*base_out = cur;
	*disp_out = disp;
	return true;
}

/* Two accesses from the same SSA base cannot alias even across MAP_SHARED page
	aliases if their byte ranges are disjoint and lie strictly within 4096 bytes. */
static bool disjoint_mod4096(int64_t d1, uint8_t s1, int64_t d2, uint8_t s2) {
	int64_t e1 = d1 + s1, e2 = d2 + s2;
	if (e1 <= d2)
		return (e2 - d1) <= 4096;
	if (e2 <= d1)
		return (e1 - d2) <= 4096;
	return false;
}

bool c64_region_mem_forward(c64_ir *u, bool allow_store_forward) {
	/* Mark in-block diamond join origins so values stored/loaded inside a skipped
		branch body can never forward past the join point. */
	bool has_join = false;
	bool join_origin[C64_BLOCK_INSNS];
	if (u->instructions > 2u) {
		for (uint32_t i = 0; i < u->count; ++i) {
			if (u->ops[i].tag != C64_IR_SIDE_EXIT)
				continue;
			uint64_t tgt = u->ops[i].imm;
			for (uint32_t k = u->ops[i].origin + 1u;
				k < u->instructions && k < C64_BLOCK_INSNS; ++k) {
				if (u->origins[k].pc.value == tgt) {
					if (!has_join) {
						memset(join_origin, 0,
								u->instructions < C64_BLOCK_INSNS ? u->instructions
																: C64_BLOCK_INSNS);
						has_join = true;
					}
					join_origin[k] = true;
					break;
				}
			}
		}
	}
	mem_slot slots[16];
	unsigned nslots = 0;
	uint32_t scanned = 0;
	uint32_t last_origin = 0;
	bool changed = false;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_op *p = &u->ops[i];
		if (has_join) {
			while (last_origin < p->origin) {
				++last_origin;
				if (last_origin < C64_BLOCK_INSNS && join_origin[last_origin])
					nslots = 0;
			}
		}
		while (scanned < p->origin) {
			if (u->origins[scanned].opcode == C64_OP_SIMD) {
				c64_helper h;
				if (!c64_helper_classify(u->origins[scanned].word, &h) ||
					(h.effects.write_state & (C64_H_MEM | C64_H_ORDER)) ||
					(h.effects.read_state & C64_H_ORDER))
					nslots = 0;
			}
			++scanned;
		}
		if (p->tag == C64_IR_SIDE_EXIT) {
			nslots = 0;
			continue;
		}
		if (p->tag == C64_IR_STORE) {
			c64_value base = 0;
			int64_t disp = 0;
			bool ok = split_mem_addr(u, p->a, &base, &disp);
			if (!ok) {
				nslots = 0;
				continue;
			}
			unsigned keep = 0;
			for (unsigned s = 0; s < nslots; ++s) {
				if (slots[s].base == base &&
					disjoint_mod4096(slots[s].disp, slots[s].size, disp, p->size))
					slots[keep++] = slots[s];
			}
			nslots = keep;
			if (allow_store_forward && (p->size == 4 || p->size == 8) && p->b) {
				if (nslots == 16) {
					for (unsigned s = 1; s < 16; ++s)
						slots[s - 1] = slots[s];
					--nslots;
				}
				slots[nslots++] = (mem_slot){.base = base, .val = p->b, .disp = disp,
											.size = p->size, .alignment = p->alignment,
											.from_load = false};
			}
			continue;
		}
		if (p->tag != C64_IR_LOAD)
			continue;
		c64_value base = 0;
		int64_t disp = 0;
		if (!split_mem_addr(u, p->a, &base, &disp))
			continue;
		bool hit = false;
		for (unsigned s = 0; s < nslots; ++s) {
			if (slots[s].base == base && slots[s].disp == disp && slots[s].size == p->size &&
				(slots[s].alignment >= p->alignment || p->alignment <= 1) &&
				(slots[s].from_load || allow_store_forward)) {
				c64_ir_type vty = u->ops[u->definitions[slots[s].val - 1]].type;
				if (p->size == 8 && vty != C64_I64)
					continue;
				p->tag = C64_IR_EXTEND;
				p->a = slots[s].val;
				p->b = 0;
				p->imm = 0;
				p->mode = 0;
				p->bits = (uint8_t)(p->size * 8u);
				p->size = 0;
				p->alignment = 0;
				p->access = 0;
				changed = true;
				hit = true;
				break;
			}
		}
		if (!hit) {
			if (nslots == 16) {
				for (unsigned s = 1; s < 16; ++s)
					slots[s - 1] = slots[s];
				--nslots;
			}
			slots[nslots++] = (mem_slot){.base = base, .val = p->dst, .disp = disp,
										.size = p->size, .alignment = p->alignment,
										.from_load = true};
		}
	}
	if (changed) {
		uint32_t effect = 0;
		for (uint32_t i = 0; i < u->count; ++i) {
			u->ops[i].effect_in = effect;
			if (u->ops[i].tag >= C64_IR_LOAD)
				++effect;
			u->ops[i].effect_out = effect;
		}
		u->effects = effect;
		u->term.effect = effect;
	}
	return changed;
}
