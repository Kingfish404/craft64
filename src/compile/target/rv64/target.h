#ifndef C64_RV64_TARGET_H
#define C64_RV64_TARGET_H
#include "isa/aarch64/decode/helpers.h"
#include "core/abi/isa.h"

/* The baseline emits four-byte GC instructions. Each format encoder returns
	zero for an unrepresentable field. Immediates are byte displacements. */
enum {
	RV_LOAD = 0x03,
	RV_FLOAD = 0x07,
	RV_FENCE = 0x0f,
	RV_IMM = 0x13,
	RV_AUIPC = 0x17,
	RV_IMMW = 0x1b,
	RV_STORE = 0x23,
	RV_FSTORE = 0x27,
	RV_AMO = 0x2f,
	RV_OP = 0x33,
	RV_LUI = 0x37,
	RV_OPW = 0x3b,
	RV_MADD = 0x43,
	RV_MSUB = 0x47,
	RV_NMSUB = 0x4b,
	RV_NMADD = 0x4f,
	RV_FP = 0x53,
	RV_BRANCH = 0x63,
	RV_JALR = 0x67,
	RV_JAL = 0x6f,
	RV_VECTOR = 0x57,
	RV_SYSTEM = 0x73
};
enum {
	R_ZERO = 0,
	R_RA = 1,
	R_SP = 2,
	R_T0 = 5,
	R_T1 = 6,
	R_T2 = 7,
	R_FRAME = 8,
	R_CTX = 9,
	R_A0 = 10,
	R_A1 = 11,
	R_A2 = 12,
	R_A3 = 13,
	R_A4 = 14,
	R_A5 = 15,
	R_A6 = 16,
	R_A7 = 17,
	R_LIMIT = 18,
	R_T3 = 28,
	R_T4 = 29,
	R_T5 = 30,
	R_T6 = 31
};
enum { VV = 0, FVV = 1, MVV = 2, VI = 3, VX = 4, FVF = 5, MVX = 6 };
/* Unary vs1 selectors for OPFVV funct6 = 010010. */
enum { RV_VFWCVT_F_F = 12, RV_VFNCVT_F_F = 20 };

uint32_t rv_r(unsigned opcode, unsigned rd, unsigned f3, unsigned rs1, unsigned rs2, unsigned f7);
uint32_t rv_i(unsigned opcode, unsigned rd, unsigned f3, unsigned rs1, int imm);
uint32_t rv_s(unsigned opcode, unsigned f3, unsigned rs1, unsigned rs2, int imm);
uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int displacement);
uint32_t rv_j(unsigned rd, int displacement);
uint32_t rv_u(unsigned opcode, unsigned rd, unsigned high20);
uint32_t rv_r4(unsigned opcode, unsigned rd, unsigned rm, unsigned rs1, unsigned rs2, unsigned rs3,
				unsigned format);
uint32_t rv_fence(unsigned predecessor, unsigned successor);
uint32_t rv_fence_i(void);
uint32_t rv_fence_tso(void);
uint32_t rv_csr(unsigned rd, unsigned function, unsigned source, unsigned address);
uint32_t rv_atomic(unsigned rd, unsigned width, unsigned address, unsigned value, unsigned operation,
					bool acquire, bool release);
typedef enum {
	RV_FADD = 0,
	RV_FSUB = 1,
	RV_FMUL = 2,
	RV_FDIV = 3,
	RV_FSGNJ = 4,
	RV_FMINMAX = 5,
	RV_FCVT_FLOAT = 8,
	RV_FSQRT = 11,
	RV_FCOMPARE = 20,
	RV_FCVT_TO_INT = 24,
	RV_FCVT_FROM_INT = 26,
	RV_FMOVE_TO_INT = 28,
	RV_FMOVE_FROM_INT = 30
} rv_fp_family;
uint32_t rv_float(rv_fp_family family, unsigned format, unsigned function3, unsigned rd, unsigned rs1,
					unsigned rs2);
typedef enum {
	RV_C_ADDI4SPN,
	RV_C_FLD,
	RV_C_LW,
	RV_C_LD,
	RV_C_FSD,
	RV_C_SW,
	RV_C_SD,
	RV_C_NOP,
	RV_C_ADDI,
	RV_C_ADDIW,
	RV_C_LI,
	RV_C_ADDI16SP,
	RV_C_LUI,
	RV_C_SRLI,
	RV_C_SRAI,
	RV_C_ANDI,
	RV_C_SUB,
	RV_C_XOR,
	RV_C_OR,
	RV_C_AND,
	RV_C_SUBW,
	RV_C_ADDW,
	RV_C_J,
	RV_C_BEQZ,
	RV_C_BNEZ,
	RV_C_SLLI,
	RV_C_FLDSP,
	RV_C_LWSP,
	RV_C_LDSP,
	RV_C_JR,
	RV_C_MV,
	RV_C_EBREAK,
	RV_C_JALR,
	RV_C_ADD,
	RV_C_FSDSP,
	RV_C_SWSP,
	RV_C_SDSP
} rv_c_op;
uint16_t rv_compressed(rv_c_op op, unsigned r, unsigned s, int imm);
bool rv_expand_compressed(uint16_t half, uint32_t *word);
uint16_t rv_try_compress(uint32_t word);
bool rv_rvc_enabled(void);
uint32_t rv_rvc_plan(const uint32_t *words, uint32_t word_count, const uint64_t *pin32_bits,
					const uint64_t *align4_bits, uint16_t *comp_out, uint16_t *off_map);
void rv_rvc_emit(const uint32_t *words, uint32_t start_word, uint32_t end_word,
				const uint16_t *comp, const uint16_t *off_map, uint8_t *dst);
typedef struct {
	unsigned opcode, rd, f3, rs1, rs2, rs3, f7;
	int32_t imm;
} rv_decoded;
bool rv_decode(uint32_t word, rv_decoded *out);

typedef struct {
	uint64_t x[32], f[32], pc;
	void *opaque;
	bool (*memory)(void *opaque, uint64_t address, unsigned size, bool write, uint64_t *value);
} rv_model;
bool rv_model_step(rv_model *m, uint32_t word);

typedef enum {
	RV_SH1ADD,
	RV_SH2ADD,
	RV_SH3ADD,
	RV_ADD_UW,
	RV_SLLI_UW,
	RV_ANDN,
	RV_ORN,
	RV_XNOR,
	RV_CLZ,
	RV_CLZW,
	RV_CTZ,
	RV_CTZW,
	RV_CPOP,
	RV_CPOPW,
	RV_MIN,
	RV_MAX,
	RV_MINU,
	RV_MAXU,
	RV_SEXT_B,
	RV_SEXT_H,
	RV_ZEXT_H,
	RV_ROL,
	RV_ROR,
	RV_ROLW,
	RV_RORW,
	RV_RORI,
	RV_RORIW,
	RV_REV8,
	RV_BSET,
	RV_BCLR,
	RV_BINV,
	RV_BEXT,
	RV_BSETI,
	RV_BCLRI,
	RV_BINVI,
	RV_BEXTI,
	RV_CZERO_EQZ,
	RV_CZERO_NEZ,
	RV_SH1ADD_UW,
	RV_SH2ADD_UW,
	RV_SH3ADD_UW,
	RV_SCALAR_COUNT
} rv_scalar_op;
uint32_t rv_scalar(rv_scalar_op op, unsigned rd, unsigned rs, unsigned operand);
bool rv_decode_isa(uint32_t word, unsigned isa, rv_decoded *d);
bool rv_scalar_eval(uint32_t word, uint64_t a, uint64_t b, uint64_t *result);

typedef enum {
	RV_HL_UNSUPPORTED = 0,
	RV_HL_ATOMIC_SYS,
	RV_HL_SCALAR_FP,
	RV_HL_SCALAR_MEM,
	RV_HL_SCALAR_NEON,
	RV_HL_RVV
} rv_helper_kind;
bool rv_vector_form(const c64_helper *h);
bool rv_zvfh_form(const c64_helper *h);
bool rv_fast_fp_vec_form(const c64_helper *h);
bool rv_zfh_form(const c64_helper *h);
bool rv_v_scalar_fp_form(const c64_helper *h);
bool rv_v_scalar_mem_form(const c64_helper *h);
bool rv_v_scalar_neon_form(const c64_helper *h);
rv_helper_kind rv_helper_lowering(const c64_helper *h, unsigned flags);
bool rv_sve_as_neon(const c64_helper *h, c64_helper *out, unsigned *pg, uint16_t *pmask);
static inline bool rv_classify_helper(uint32_t word, c64_helper *h) {
	if (!c64_helper_classify(word, h))
		return false;
	c64_helper nh;
	unsigned pg;
	uint16_t pmask;
	if (rv_sve_as_neon(h, &nh, &pg, &pmask))
		*h = nh;
	return true;
}
static inline bool rv_crypto_form(c64_helper_id id) {
	return id == C64_H_AES_ED || id == C64_H_AES_MC || id == C64_H_PMULL_64 ||
			id == C64_H_SHA256_3 || id == C64_H_SHA1_3 || id == C64_H_SHA_2;
}
bool rv_atomic_form(const c64_helper *h, unsigned flags);
bool rv_vector_word(uint32_t word);
bool rv_vcrypto_word(uint32_t word, unsigned isa);
uint32_t rv_vset(unsigned size);
uint32_t rv_vmem(bool store, unsigned size, unsigned reg, unsigned base);
uint32_t rv_vseg(bool store, unsigned nf, unsigned size, unsigned reg, unsigned base);
uint32_t rv_vop(unsigned fn, unsigned mode, unsigned vd, unsigned vs2, unsigned vs1);
static inline uint32_t rv_vcrypto_op(unsigned fn6, unsigned vd, unsigned vs2, unsigned vs1) {
	return (fn6 << 26) | (UINT32_C(1) << 25) | ((vs2 & 31u) << 20) | ((vs1 & 31u) << 15) |
			(2u << 12) | ((vd & 31u) << 7) | 0x77u;
}
static inline uint32_t rv_clmul(unsigned rd, unsigned rs1, unsigned rs2) {
	return (5u << 25) | ((rs2 & 31u) << 20) | ((rs1 & 31u) << 15) | (1u << 12) |
			((rd & 31u) << 7) | RV_OP;
}
static inline uint32_t rv_clmulh(unsigned rd, unsigned rs1, unsigned rs2) {
	return (5u << 25) | ((rs2 & 31u) << 20) | ((rs1 & 31u) << 15) | (3u << 12) |
			((rd & 31u) << 7) | RV_OP;
}

static inline uint32_t rv_v_bit(unsigned r) { return UINT32_C(1) << r; }
static inline uint32_t rv_v_half_config(unsigned size) {
	return (rv_vset(size) & ~(31u << 15)) | (7u << 20) | ((8u / size) << 15);
}
static inline uint32_t rv_v_m1_half_config(unsigned size) {
	return (rv_vset(size) & ~(31u << 15)) | ((8u / size) << 15);
}
static inline uint32_t rv_v_one_config(unsigned size) {
	return (rv_vset(size) & ~(31u << 15)) | (1u << 15);
}
static inline uint32_t rv_v_vl_config(unsigned size, unsigned vl) {
	return (rv_vset(size) & ~(31u << 15)) | ((vl & 31u) << 15);
}
static inline uint32_t rv_v_two_s_config(void) { return rv_v_m1_half_config(4); }

static inline bool rv_link_inline_words(const uint32_t *words, size_t word_count,
					uint32_t address, uint32_t jump) {
	return address == jump && address / 4 < word_count &&
			words[address / 4] == rv_u(RV_AUIPC, R_T1, 0);
}

#endif
