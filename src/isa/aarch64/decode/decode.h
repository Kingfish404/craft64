#ifndef C64_DECODE_H
#define C64_DECODE_H

#include "core/base/checked.h"
#include "craft64/profile.h"

#define C64_DECODER_SCHEMA 2u

typedef enum {
	C64_OP_INVALID = 0,
#define C64_OPCODE(id, op, name, form, effects, mask, value) C64_OP_##op = id,
#include "isa/aarch64/decode/opcodes.def"
#undef C64_OPCODE
	C64_OP_SIMD = 256 /* Native trace origin for a classified SIMD helper. */
} c64_opcode;

enum {
	C64_OPCODE_COUNT = 0
#define C64_OPCODE(id, op, name, form, effects, mask, value) + 1
#include "isa/aarch64/decode/opcodes.def"
#undef C64_OPCODE
};

typedef enum {
	C64_FORM_ADD_IMM, C64_FORM_B26, C64_FORM_HINT, C64_FORM_SVC, C64_FORM_SINGLE,
	C64_FORM_WIDE, C64_FORM_ARITH_SHIFT, C64_FORM_LOGIC_SHIFT, C64_FORM_CB19,
	C64_FORM_COND19, C64_FORM_PC21, C64_FORM_BR_REG, C64_FORM_PAIR, C64_FORM_LOGIC_IMM,
	C64_FORM_EXT, C64_FORM_BITFIELD, C64_FORM_TB14, C64_FORM_SELECT, C64_FORM_MUL,
	C64_FORM_LONG_MUL, C64_FORM_COMPARE, C64_FORM_BINARY, C64_FORM_UNARY, C64_FORM_EXTRACT
} c64_operand_form;

typedef enum {
	C64_EFFECT_FLOW = 1, C64_EFFECT_LINK = 2, C64_EFFECT_RFLAGS = 4, C64_EFFECT_WFLAGS = 8,
	C64_EFFECT_READ = 16, C64_EFFECT_WRITE = 32, C64_EFFECT_BOUNDARY = 64, C64_EFFECT_HINT = 128
} c64_effect;

typedef struct {
	c64_opcode opcode;
	const char *name;
	c64_operand_form form;
	uint32_t effects, features, mask, value;
} c64_opcode_info;

typedef enum { C64_REG_NONE, C64_REG_GPR, C64_REG_SP, C64_REG_ZR } c64_register_role;
typedef struct {
	c64_register_role role;
	uint8_t index, width;
} c64_register;

typedef enum { C64_SHIFT_LSL, C64_SHIFT_LSR, C64_SHIFT_ASR, C64_SHIFT_ROR } c64_shift;
typedef enum {
	C64_UXTB, C64_UXTH, C64_UXTW, C64_UXTX, C64_SXTB, C64_SXTH, C64_SXTW, C64_SXTX
} c64_extend;
typedef enum {
	C64_ADDR_NONE, C64_ADDR_SCALED, C64_ADDR_UNSCALED, C64_ADDR_OFFSET,
	C64_ADDR_POST, C64_ADDR_PRE, C64_ADDR_REGISTER
} c64_address_mode;
/* Allocated memory forms can have architecturally constrained-unpredictable
	register overlaps. Preserve the operands and identify the constraint. */
typedef enum {
	C64_OVERLAP_NONE = 0, C64_OVERLAP_WRITEBACK = 1, C64_OVERLAP_LOAD_PAIR = 2
} c64_operand_overlap;

typedef enum { C64_SELECT, C64_INCREMENT, C64_INVERT, C64_NEGATE } c64_select_kind;
typedef enum {
	C64_EQ, C64_NE, C64_CS, C64_CC, C64_MI, C64_PL, C64_VS, C64_VC,
	C64_HI, C64_LS, C64_GE, C64_LT, C64_GT, C64_LE, C64_AL, C64_NV, C64_COND_NONE
} c64_condition;

typedef struct {
	uint32_t raw;
	uint8_t bits, shift;
	bool is_signed;
	uint64_t value;          /* Expanded bits, including sign extension or bitmask replication. */
} c64_immediate;

typedef enum {
	C64_ALIAS_NONE, C64_ALIAS_MOV, C64_ALIAS_CMP, C64_ALIAS_CMN, C64_ALIAS_TST,
	C64_ALIAS_NEG, C64_ALIAS_NEGS, C64_ALIAS_MVN, C64_ALIAS_ASR, C64_ALIAS_LSR,
	C64_ALIAS_LSL, C64_ALIAS_ROR, C64_ALIAS_BFI, C64_ALIAS_BFC, C64_ALIAS_BFXIL,
	C64_ALIAS_SBFIZ, C64_ALIAS_SBFX, C64_ALIAS_UBFIZ, C64_ALIAS_UBFX,
	C64_ALIAS_SXTB, C64_ALIAS_SXTH, C64_ALIAS_SXTW, C64_ALIAS_UXTB, C64_ALIAS_UXTH,
	C64_ALIAS_CSET, C64_ALIAS_CSETM, C64_ALIAS_CINC, C64_ALIAS_CINV, C64_ALIAS_CNEG,
	C64_ALIAS_MUL, C64_ALIAS_MNEG, C64_ALIAS_SMULL, C64_ALIAS_SMNEGL,
	C64_ALIAS_UMULL, C64_ALIAS_UMNEGL, C64_ALIAS_REV
} c64_alias;

typedef enum {
	C64_CLASS_UNKNOWN, C64_CLASS_DATA_IMMEDIATE, C64_CLASS_BRANCH_SYSTEM,
	C64_CLASS_MEMORY, C64_CLASS_DATA_REGISTER
} c64_encoding_class;

typedef struct {
	c64_guest_pc pc;
	uint32_t word;
	uint16_t schema, form_id;
	c64_encoding_class encoding_class;
	const c64_opcode_info *info;
	c64_alias alias;
	/* rd is the low five-bit Rd/Rt field (also the source of STR, CBZ and TBZ).
		rn is the first input or memory base, rm the second input or index. */
	c64_register rd, rn, rm, ra, rt2;
	c64_immediate imm;
	c64_condition condition;
	c64_select_kind select_kind;
	c64_address_mode address_mode;
	c64_shift shift;
	c64_extend extend;
	uint8_t amount, access_bytes, immr, imms, bit_index, fallback_nzcv;
	uint8_t overlaps;
	bool inverted, subtract;
} c64_decoded;

typedef enum {
	C64_DECODED, C64_DECODE_UNALLOCATED, C64_DECODE_UNSUPPORTED_FEATURE, C64_DECODE_INVARIANT
} c64_decode_status;

[[nodiscard]] const c64_opcode_info *c64_opcode_metadata(c64_opcode opcode);
/* Unallocated results retain PC, word, schema and broad class. A feature
	rejection additionally retains the complete normalized instruction. */
[[nodiscard]] c64_decode_status c64_decode(c64_guest_pc pc, uint32_t word,
											const c64_guest_profile *profile, c64_decoded *out);
[[nodiscard]] c64_guest_address c64_pc_target(const c64_decoded *instruction);
[[nodiscard]] int64_t c64_displacement(const c64_immediate *imm);

/* Internal operand decoder, called only after the fixed-bit check. */
[[nodiscard]] bool c64_decode_operands(c64_decoded *instruction);

/* Helper selectors occupy a separate namespace from the scalar opcode IDs. */
typedef enum { C64_SYS_DCZID_EL0, C64_SYS_TPIDR_EL0, C64_SYS_FPCR, C64_SYS_FPSR } c64_sysreg;
typedef struct {
	c64_sysreg selector;
	bool write;
	c64_register rt;
} c64_sysreg_transfer;
[[nodiscard]] bool c64_decode_sysreg(uint32_t word, c64_sysreg_transfer *out);
bool c64_condition_holds(c64_condition condition, uint32_t flags);

static inline c64_guest_pc c64_trace_next(c64_guest_pc pc, uint32_t word) {
	if ((word >> 26) == 5)
		pc.value += c64_sign_extend(word & 0x3ffffff, 26) << 2;
	else
		pc.value += 4;
	return pc;
}

/* BC.cond carries a branch consistency hint. Use the same control flow
	as B.cond while keeping the original encoding for source validation. */
static inline c64_decode_status c64_trace_decode(c64_guest_pc pc, uint32_t word,
												const c64_guest_profile *profile, c64_decoded *out) {
	uint32_t canonical = word >> 24 == 0x54u ? word & ~UINT32_C(16) : word;
	c64_decode_status status = c64_decode(pc, canonical, profile, out);
	out->word = word;
	return status;
}

static inline c64_guest_pc c64_trace_step(c64_guest_pc pc, uint32_t word, uint64_t *lr) {
	if ((word >> 26) == 5) {
		pc.value += c64_sign_extend(word & 0x3ffffff, 26) << 2;
	} else if ((word >> 26) == 37 && lr && !*lr) {
		*lr = pc.value + 4;
		pc.value += c64_sign_extend(word & 0x3ffffff, 26) << 2;
	} else if (word == 0xd65f03c0u && lr && *lr) {
		pc.value = *lr;
		*lr = 0;
	} else {
		pc.value += 4;
	}
	return pc;
}

#endif
