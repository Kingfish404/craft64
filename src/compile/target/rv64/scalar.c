#include "compile/target/rv64/target.h"

/* The operand field is a register, fixed unary selector, or shift amount. */
#define REG   UINT32_C(0xfe00707f)
#define UNARY UINT32_C(0xfff0707f)
#define SHAMT UINT32_C(0xfc00707f)
typedef struct {
	uint32_t bits, mask, isa;
} scalar_form;
#define OP(code, f, h) ((uint32_t)(code) | (uint32_t)(f) << 12 | (uint32_t)(h) << 25)
#define RR(isa, code, f, h) {OP(code, f, h), REG, isa}
#define UI(code, f, imm) {(code) | (f) << 12 | (uint32_t)(imm) << 20, UNARY, C64_ZBB}
#define SI(isa, code, f, h) {OP(code, f, h), SHAMT, isa}
static const scalar_form forms[RV_SCALAR_COUNT] = {
	RR(C64_ZBA, RV_OP, 2, 16),   RR(C64_ZBA, RV_OP, 4, 16),  RR(C64_ZBA, RV_OP, 6, 16),
	RR(C64_ZBA, RV_OPW, 0, 4),   SI(C64_ZBA, RV_IMMW, 1, 4), RR(C64_ZBB, RV_OP, 7, 32),
	RR(C64_ZBB, RV_OP, 6, 32),   RR(C64_ZBB, RV_OP, 4, 32),  UI(RV_IMM, 1, 0x600),
	UI(RV_IMMW, 1, 0x600),       UI(RV_IMM, 1, 0x601),       UI(RV_IMMW, 1, 0x601),
	UI(RV_IMM, 1, 0x602),        UI(RV_IMMW, 1, 0x602),      RR(C64_ZBB, RV_OP, 4, 5),
	RR(C64_ZBB, RV_OP, 6, 5),    RR(C64_ZBB, RV_OP, 5, 5),   RR(C64_ZBB, RV_OP, 7, 5),
	UI(RV_IMM, 1, 0x604),        UI(RV_IMM, 1, 0x605),       {OP(RV_OPW, 4, 4), UNARY, C64_ZBB},
	RR(C64_ZBB, RV_OP, 1, 48),   RR(C64_ZBB, RV_OP, 5, 48),  RR(C64_ZBB, RV_OPW, 1, 48),
	RR(C64_ZBB, RV_OPW, 5, 48),  SI(C64_ZBB, RV_IMM, 5, 48), RR(C64_ZBB, RV_IMMW, 5, 48),
	UI(RV_IMM, 5, 0x6b8),        RR(C64_ZBS, RV_OP, 1, 20),  RR(C64_ZBS, RV_OP, 1, 36),
	RR(C64_ZBS, RV_OP, 1, 52),   RR(C64_ZBS, RV_OP, 5, 36),  SI(C64_ZBS, RV_IMM, 1, 20),
	SI(C64_ZBS, RV_IMM, 1, 36),  SI(C64_ZBS, RV_IMM, 1, 52), SI(C64_ZBS, RV_IMM, 5, 36),
	RR(C64_ZICOND, RV_OP, 5, 7), RR(C64_ZICOND, RV_OP, 7, 7), RR(C64_ZBA, RV_OPW, 2, 16),
	RR(C64_ZBA, RV_OPW, 4, 16),  RR(C64_ZBA, RV_OPW, 6, 16)};

uint32_t rv_scalar(rv_scalar_op op, unsigned rd, unsigned rs, unsigned operand) {
	if ((unsigned)op >= RV_SCALAR_COUNT || (rd | rs) >= 32)
		return 0;
	scalar_form f = forms[op];
	unsigned limit = f.mask == REG ? 32u : f.mask == SHAMT ? 64u : 1u;
	if (operand >= limit)
		return 0;
	return f.bits | rd << 7 | rs << 15 | operand << 20;
}
static unsigned identify(uint32_t w, unsigned isa) {
	for (unsigned i = 0; i < RV_SCALAR_COUNT; ++i)
		if ((forms[i].isa & isa) && (w & forms[i].mask) == forms[i].bits)
			return i;
	return RV_SCALAR_COUNT;
}
bool rv_decode_isa(uint32_t w, unsigned isa, rv_decoded *d) {
	if (rv_decode(w, d))
		return true;
	if (!((isa & C64_RVV) && rv_vector_word(w)) && !rv_vcrypto_word(w, isa) &&
		identify(w, isa) == RV_SCALAR_COUNT)
		return false;
	if (d)
		*d = (rv_decoded){.opcode = w & 127,
							.rd = w >> 7 & 31,
							.f3 = w >> 12 & 7,
							.rs1 = w >> 15 & 31,
							.rs2 = w >> 20 & 31,
							.f7 = w >> 25,
							.imm = (int32_t)(w >> 20)};
	return true;
}
bool rv_scalar_eval(uint32_t w, uint64_t a, uint64_t b, uint64_t *result) {
	unsigned op = identify(w, C64_SCALAR_ISA);
	if (op == RV_SCALAR_COUNT)
		return false;
	unsigned width = (w & 127) == RV_OPW || (w & 127) == RV_IMMW ? 32u : 64u;
	unsigned n = (unsigned)(forms[op].mask == SHAMT || op == RV_RORIW ? w >> 20 : b) & 63;
	uint64_t bit = UINT64_C(1) << n, mask = c64_low_mask(width), r = 0;
	switch (op) {
	case RV_SH1ADD:
	case RV_SH2ADD:
	case RV_SH3ADD:
		r = (a << (op + 1)) + b;
		break;
	case RV_SH1ADD_UW:
	case RV_SH2ADD_UW:
	case RV_SH3ADD_UW:
		r = ((uint64_t)(uint32_t)a << (op - RV_SH1ADD_UW + 1)) + b;
		break;
	case RV_ADD_UW:
		r = (uint32_t)a + b;
		break;
	case RV_SLLI_UW:
		r = (uint64_t)(uint32_t)a << n;
		break;
	case RV_ANDN:
		r = a & ~b;
		break;
	case RV_ORN:
		r = a | ~b;
		break;
	case RV_XNOR:
		r = ~(a ^ b);
		break;
	case RV_CLZ:
	case RV_CLZW:
		while (r < width && !((a >> (width - 1 - r)) & 1))
			++r;
		break;
	case RV_CTZ:
	case RV_CTZW:
		while (r < width && !((a >> r) & 1))
			++r;
		break;
	case RV_CPOP:
	case RV_CPOPW:
		for (uint64_t v = a & mask; v; v &= v - 1)
			++r;
		break;
	case RV_MIN:
		r = (int64_t)a < (int64_t)b ? a : b;
		break;
	case RV_MAX:
		r = (int64_t)a > (int64_t)b ? a : b;
		break;
	case RV_MINU:
		r = a < b ? a : b;
		break;
	case RV_MAXU:
		r = a > b ? a : b;
		break;
	case RV_SEXT_B:
	case RV_SEXT_H:
		r = c64_sign_extend(a, op == RV_SEXT_B ? 8u : 16u);
		break;
	case RV_ZEXT_H:
		r = a & 65535;
		break;
	case RV_ROL:
	case RV_ROLW:
	case RV_ROR:
	case RV_RORW:
	case RV_RORI:
	case RV_RORIW:
		n &= width - 1;
		if (op == RV_ROL || op == RV_ROLW)
			n = (0u - n) & (width - 1);
		r = ((a & mask) >> n) | a << ((0u - n) & (width - 1));
		if (width == 32)
			r = c64_sign_extend(r, 32);
		break;
	case RV_REV8:
		for (unsigned i = 0; i < 8; ++i)
			r = r << 8 | (a >> (8 * i) & 255);
		break;
	case RV_BSET:
	case RV_BSETI:
		r = a | bit;
		break;
	case RV_BCLR:
	case RV_BCLRI:
		r = a & ~bit;
		break;
	case RV_BINV:
	case RV_BINVI:
		r = a ^ bit;
		break;
	case RV_BEXT:
	case RV_BEXTI:
		r = (a >> n) & 1;
		break;
	case RV_CZERO_EQZ:
		r = b ? a : 0;
		break;
	case RV_CZERO_NEZ:
		r = b ? 0 : a;
		break;
	}
	*result = r;
	return true;
}

