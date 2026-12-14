#include "compile/frontend/aarch64/lift.h"

void c64_lift_memory(c64_builder *b, const c64_decoded *d) {
	c64_value base = c64_lift_read(b, d->rn);
	c64_value start = base;
	if (d->address_mode == C64_ADDR_REGISTER) {
		c64_value index = c64_lift_extended(b, d, C64_I64);
		start = c64_lift_binary(b, C64_IR_ADD, C64_I64, base, index);
	}
	c64_value addr =
		c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_ADDRESS, .type = C64_ADDRESS, .a = start});
	if (d->imm.value && d->address_mode != C64_ADDR_POST)
		addr = c64_ir_emit(
			b, (c64_ir_op){.tag = C64_IR_OFFSET, .type = C64_ADDRESS, .a = addr, .imm = d->imm.value});
	const c64_register regs[2] = {d->rd, d->rt2};
	unsigned transfers = d->info->form == C64_FORM_PAIR ? 2u : 1u;
	c64_value addrs[2] = {addr, 0};
	c64_value vals[2] = {0, 0};
	if (d->info->effects & C64_EFFECT_WRITE) {
		if (transfers == 2u)
			addrs[1] = c64_ir_emit(
				b, (c64_ir_op){.tag = C64_IR_OFFSET, .type = C64_ADDRESS, .a = addrs[0], .imm = d->access_bytes});
		for (unsigned i = 0; i < transfers; ++i)
			vals[i] = c64_lift_read(b, regs[i]);
	}
	for (unsigned i = 0; i < transfers; ++i) {
		c64_value ea = i && !addrs[i]
							? c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_OFFSET,
														.type = C64_ADDRESS,
														.a = addr,
														.imm = d->access_bytes})
							: addrs[i];
		c64_ir_type t = c64_reg_type(regs[i]);
		c64_ir_op memory = {.type = t, .size = d->access_bytes, .alignment = 1, .a = ea};
		if (d->info->effects & C64_EFFECT_WRITE) {
			memory.tag = C64_IR_STORE;
			memory.access = C64_ACCESS_WRITE;
			memory.b = vals[i];
			c64_ir_emit(b, memory);
		} else {
			memory.tag = C64_IR_LOAD;
			memory.access = C64_ACCESS_READ;
			c64_value data = c64_ir_emit(b, memory);
			if (d->info->opcode == C64_OP_LDR_SIGNED || d->info->opcode == C64_OP_LDPSW)
				data = c64_ir_emit(b, (c64_ir_op){.tag = C64_IR_EXTEND,
													.type = t,
													.a = data,
													.mode = 1,
													.bits = (uint8_t)(d->access_bytes * 8)});
			c64_lift_write(b, regs[i], data);
		}
	}
	if (d->address_mode == C64_ADDR_POST || d->address_mode == C64_ADDR_PRE) {
		c64_value delta = c64_lift_const(b, C64_I64, d->imm.value);
		c64_lift_write(b, d->rn, c64_lift_binary(b, C64_IR_ADD, C64_I64, base, delta));
	}
}
