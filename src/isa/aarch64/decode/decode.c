#include "isa/aarch64/decode/decode.h"

static const c64_opcode_info registry[C64_OPCODE_COUNT + 1] = {
#define C64_OPCODE(id, op, name, form, effects, mask, value) \
	[id] = { C64_OP_##op, name, C64_FORM_##form, effects, C64_FEATURE_BASE, mask, value },
#include "isa/aarch64/decode/opcodes.def"
#undef C64_OPCODE
};

const c64_opcode_info *c64_opcode_metadata(c64_opcode opcode) {
	static const c64_opcode_info simd = {C64_OP_SIMD, "simd", C64_FORM_HINT, C64_EFFECT_BOUNDARY, C64_FEATURE_NEON, 0, 0};
	if (opcode == C64_OP_SIMD) return &simd;
	if (opcode == C64_OP_INVALID || (unsigned)opcode > C64_OPCODE_COUNT) return nullptr;
	return &registry[opcode];
}

/* The primary encoding group and operation bits select a single candidate.
	Its catalogue mask then checks all fixed bits, including reserved fields. */
static c64_opcode immediate_opcode(uint32_t word) {
	const unsigned op = (word >> 29) & 3;
	static const c64_opcode wide[] = { C64_OP_MOVN, C64_OP_INVALID, C64_OP_MOVZ, C64_OP_MOVK };
	static const c64_opcode bitfield[] = { C64_OP_SBFM, C64_OP_BFM, C64_OP_UBFM, C64_OP_INVALID };
	switch ((word >> 23) & 7) {
	case 0:
	case 1: return word >> 31 ? C64_OP_ADRP : C64_OP_ADR;
	case 2: return (c64_opcode)(C64_OP_ADD_IMM + op);
	case 4: return (c64_opcode)(C64_OP_AND_IMM + op);
	case 5: return wide[op];
	case 6: return bitfield[op];
	case 7: return C64_OP_EXTR;
	default: return C64_OP_INVALID;
	}
}

static c64_opcode branch_opcode(uint32_t word) {
	if ((word & 0x7c000000) == 0x14000000) return word >> 31 ? C64_OP_BL : C64_OP_B;
	switch (word >> 24) {
	case 0x34: case 0xb4: return C64_OP_CBZ;
	case 0x35: case 0xb5: return C64_OP_CBNZ;
	case 0x36: case 0xb6: return C64_OP_TBZ;
	case 0x37: case 0xb7: return C64_OP_TBNZ;
	case 0x54: return C64_OP_B_COND;
	case 0xd4: return C64_OP_SVC;
	case 0xd5: return C64_OP_NOP;
	case 0xd6:
		switch ((word >> 21) & 3) {
		case 0: return C64_OP_BR;
		case 1: return C64_OP_BLR;
		case 2: return C64_OP_RET;
		default: break;
		}
	}
	return C64_OP_INVALID;
}

static c64_opcode multiply_opcode(uint32_t word) {
	const bool sub = (word & 0x8000) != 0;
	switch ((word >> 21) & 7) {
	case 0: return sub ? C64_OP_MSUB : C64_OP_MADD;
	case 1: return sub ? C64_OP_SMSUBL : C64_OP_SMADDL;
	case 2: return C64_OP_SMULH;
	case 5: return sub ? C64_OP_UMSUBL : C64_OP_UMADDL;
	case 6: return C64_OP_UMULH;
	default: return C64_OP_INVALID;
	}
}

static c64_opcode data_register_opcode(uint32_t word) {
	if ((word & 0x01000000) != 0) return multiply_opcode(word);
	const unsigned operation = (word >> 10) & 63;
	switch ((word >> 21) & 7) {
	case 2: return C64_OP_CCMP;
	case 4: return C64_OP_CSEL;
	case 6:
		if ((word & 0x40000000) != 0) {
			if (operation <= 4) return (c64_opcode)(C64_OP_RBIT + operation);
		} else {
			if (operation == 2) return C64_OP_UDIV;
			if (operation == 3) return C64_OP_SDIV;
			if (operation >= 8 && operation <= 11)
				return (c64_opcode)(C64_OP_LSLV + (operation - 8));
		}
	}
	return C64_OP_INVALID;
}

static c64_opcode candidate(uint32_t word, c64_encoding_class *class_out) {
	const bool variant = (word & 0x00200000) != 0;
	const unsigned op = (word >> 29) & 3;
	switch ((word >> 25) & 15) {
	case 8: case 9:
		*class_out = C64_CLASS_DATA_IMMEDIATE;
		return immediate_opcode(word);
	case 10: case 11:
		*class_out = C64_CLASS_BRANCH_SYSTEM;
		return branch_opcode(word);
	case 4: case 6: case 12: case 14:
		*class_out = C64_CLASS_MEMORY;
		if ((word & 0x10000000) == 0) {
			if ((word & 0x40000000) != 0) return C64_OP_LDPSW;
			return (word & 0x00400000) != 0 ? C64_OP_LDP : C64_OP_STP;
		}
		if ((word & 0x00800000) != 0)
			return (word & 0xffc00000) == 0xf9800000 ? C64_OP_PRFM : C64_OP_LDR_SIGNED;
		return (word & 0x00400000) != 0 ? C64_OP_LDR : C64_OP_STR;
	case 5:
		*class_out = C64_CLASS_DATA_REGISTER;
		if ((word & 0x01000000) != 0)
			return (c64_opcode)((variant ? C64_OP_ADD_EXT : C64_OP_ADD_SHIFT) + op);
		return (c64_opcode)((variant ? C64_OP_BIC_SHIFT : C64_OP_AND_SHIFT) + op);
	case 13:
		*class_out = C64_CLASS_DATA_REGISTER;
		return data_register_opcode(word);
	default: return C64_OP_INVALID;
	}
}

c64_decode_status c64_decode(c64_guest_pc pc, uint32_t word, const c64_guest_profile *profile,
							c64_decoded *out) {
	if (out == nullptr) return C64_DECODE_INVARIANT;
	const c64_decoded origin = { .pc = pc, .word = word, .schema = C64_DECODER_SCHEMA,
								.condition = C64_COND_NONE };
	*out = origin;
	if ((pc.value & 3) != 0 || profile == nullptr) return C64_DECODE_INVARIANT;
	const c64_opcode_info *info = c64_opcode_metadata(candidate(word, &out->encoding_class));
	if (info == nullptr || (word & info->mask) != info->value) return C64_DECODE_UNALLOCATED;

	out->info = info;
	out->form_id = (uint16_t)info->opcode;
	if (!c64_decode_operands(out)) {
		const c64_encoding_class encoding_class = out->encoding_class;
		*out = origin;
		out->encoding_class = encoding_class;
		return C64_DECODE_UNALLOCATED;
	}
	return c64_profile_supports(profile, info->features) ? C64_DECODED : C64_DECODE_UNSUPPORTED_FEATURE;
}

int64_t c64_displacement(const c64_immediate *imm) {
	/* Convert the expanded bit pattern without an out-of-range signed cast. */
	if (imm->value <= INT64_MAX) return (int64_t)imm->value;
	return -1 - (int64_t)(UINT64_MAX - imm->value);
}

c64_guest_address c64_pc_target(const c64_decoded *instruction) {
	uint64_t base = instruction->pc.value;
	if (instruction->info->opcode == C64_OP_ADRP) base &= ~UINT64_C(4095);
	return (c64_guest_address){ base + instruction->imm.value };
}

bool c64_condition_holds(c64_condition condition, uint32_t flags) {
	bool n = (flags >> 31) != 0, z = (flags & (1u << 30)) != 0;
	bool c = (flags & (1u << 29)) != 0, v = (flags & (1u << 28)) != 0;
	bool test;
	switch ((unsigned)condition / 2) {
	case 0: test = z; break;
	case 1: test = c; break;
	case 2: test = n; break;
	case 3: test = v; break;
	case 4: test = c && !z; break;
	case 5: test = n == v; break;
	case 6: test = n == v && !z; break;
	default: return true;
	}
	return test != (((unsigned)condition & 1) != 0);
}
