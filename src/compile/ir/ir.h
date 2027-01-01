#ifndef C64_IR_H
#define C64_IR_H
#include "isa/aarch64/decode/decode.h"
#include "core/abi/versions.h"
#include "core/base/arena.h"
#include "craft64/memory.h"

enum { C64_IR_OPS = 16 * C64_BLOCK_INSNS };
static_assert(C64_IR_OPS <= UINT16_MAX && C64_BLOCK_INSNS <= UINT16_MAX);

typedef uint8_t c64_ir_type;
enum { C64_I32, C64_I64, C64_ADDRESS };
typedef uint8_t c64_ir_tag;
enum {
	C64_IR_CONST = 1,
	C64_IR_IMPORT = 2,
	C64_IR_ADD = 3,
	C64_IR_SUB = 4,
	C64_IR_MUL = 5,
	C64_IR_MUL_HIGH = 6,
	C64_IR_AND = 7,
	C64_IR_OR = 8,
	C64_IR_XOR = 9,
	C64_IR_LSL = 10,
	C64_IR_LSR = 11,
	C64_IR_ASR = 12,
	C64_IR_ROR = 13,
	C64_IR_SHIFT = 14,
	C64_IR_DIV = 15,
	C64_IR_UNARY = 16,
	C64_IR_EXTEND = 17,
	C64_IR_BITFIELD = 18,
	C64_IR_SELECT = 19,
	C64_IR_ADDRESS = 20,
	C64_IR_OFFSET = 21,
	C64_IR_LOAD = 22,
	C64_IR_STORE = 23,
	C64_IR_WRITE = 24,
	C64_IR_FLAGS = 25,
	C64_IR_LOGIC_FLAGS = 26,
	C64_IR_COND_FLAGS = 27,
	C64_IR_SIDE_EXIT = 28
};

typedef enum {
	C64_FALLTHROUGH = 1,
	C64_DIRECT = 2,
	C64_INDIRECT = 3,
	C64_SYSCALL = 4,
	C64_COMPARE_ZERO = 5,
	C64_CONDITIONAL = 6
} c64_term_tag;
typedef enum { C64_FIELD_UNSIGNED, C64_FIELD_SIGNED, C64_FIELD_INSERT } c64_field_kind;
typedef enum { C64_REVERSE_BITS, C64_REVERSE16, C64_REVERSE32, C64_REVERSE64, C64_CLZ } c64_unary;
typedef uint16_t c64_value; /* Zero is an absent operand. */

typedef struct {
	c64_guest_pc pc;
	uint32_t word;
	c64_opcode opcode;
} c64_origin;
typedef struct {
	c64_ir_tag tag;
	c64_ir_type type;
	uint8_t mode, bits;
	c64_value dst, a, b, c;
	/* Backend scans compare origin + 1 to unsigned indices. */
	uint32_t origin;
	uint64_t imm;
	uint16_t effect_in, effect_out;
	/* Register transfers, memory accesses and predicates are disjoint tags. */
	union {
		uint8_t reg;
		struct {
			uint8_t size, alignment, access;
		};
		struct {
			c64_condition condition : 8;
			uint8_t fallback;
		};
	};
} c64_ir_op;
static_assert(C64_IR_SIDE_EXIT <= UINT8_MAX && C64_ADDRESS <= UINT8_MAX &&
			C64_COND_NONE <= UINT8_MAX && C64_ACCESS_WRITE <= UINT8_MAX);
static_assert(sizeof(c64_ir_op) <= 32);
typedef struct {
	c64_guest_pc target, next;
	c64_term_tag tag : 8;
	c64_condition condition : 8;
	c64_value value;
	uint16_t origin, effect, svc;
	bool nonzero;
} c64_terminator;
typedef struct {
	c64_guest_pc entry;
	c64_guest_profile profile;
	c64_origin *origins;
	c64_ir_op *ops;
	uint32_t *definitions; /* Map dense value IDs to defining operation indices. */
	uint32_t instructions;
	uint16_t capacity, count, values, effects, origin_capacity, vector_prefix, libc_thunk;
	bool libc_thunk_mops;
	bool plt_got_guarded;
	bool trace;
	uint64_t plt_got_addr;
	uint64_t plt_target;
	c64_terminator term;
} c64_ir;
typedef struct {
	c64_ir *unit;
	uint32_t origin;
	c64_status status;
} c64_builder;
typedef enum {
	C64_VERIFY_OK,
	C64_VERIFY_BOUNDS,
	C64_VERIFY_ORIGIN,
	C64_VERIFY_VALUE,
	C64_VERIFY_TYPE,
	C64_VERIFY_STATE,
	C64_VERIFY_EFFECT,
	C64_VERIFY_MEMORY,
	C64_VERIFY_TERM,
	C64_VERIFY_OPERAND
} c64_verify_result;

c64_status c64_ir_begin(c64_builder *builder, c64_ir *unit, c64_arena *arena, c64_guest_pc entry,
						uint32_t instructions, uint32_t capacity);
c64_value c64_ir_emit(c64_builder *builder, c64_ir_op op);
c64_status c64_ir_end(c64_builder *builder, c64_terminator term);
c64_verify_result c64_ir_verify(const c64_ir *unit);
unsigned c64_ir_arity(const c64_ir_op *op);
bool c64_ir_has_value(c64_ir_tag tag);
/* Evaluate an SSA operation. */
uint32_t c64_ir_flags(uint64_t a, uint64_t b, uint64_t result, c64_ir_type type, bool subtract);
uint64_t c64_ir_evaluate(const c64_ir_op *op, uint64_t a, uint64_t b, uint32_t nzcv);
void c64_region_forward(c64_ir *u);
bool c64_region_mem_forward(c64_ir *u, bool allow_store_forward);
void c64_ir_dead_flags(const c64_ir *u, bool *dead);
bool c64_ir_flags_killed(const c64_ir *u);
bool c64_ir_flags_killed_mem(const c64_ir *u, bool ignore_mem);
typedef struct {
	c64_value base, index;
	int64_t offset;
	uint8_t index_shift;
	bool indexed, constant, index_sxtw;
} c64_pointer_proof;
bool c64_ir_pointer_proof(const c64_ir *u, const c64_ir_op *access, bool indexed_guard,
							uint64_t aperture, c64_pointer_proof *proof);
void c64_ir_fold(c64_ir *unit);
typedef uint8_t c64_upper;
enum { C64_UPPER_UNKNOWN, C64_UPPER_ZERO, C64_UPPER_SIGN, C64_UPPER_DEAD };
c64_upper c64_ir_upper(const c64_ir_op *definition);
/* Marks a wide definition dead above bit 31 when every use consumes at
	most 32 bits. Observable state, flags, addresses and exits are full uses. */
void c64_ir_upper_bits(const c64_ir *unit, c64_upper *properties);
size_t c64_ir_successors(const c64_terminator *term, c64_guest_pc out[static 2]);
void c64_ir_last_uses(const c64_ir *unit, uint32_t *last); /* One entry per SSA value. */

static inline unsigned c64_ir_width(c64_ir_type t) {
	return t == C64_I32 ? 32u : 64u;
}
#endif
