#include "compile/frontend/aarch64/lift.h"
#include "runtime/interpreter/interpreter.h"
#include "test.h"
#include "runtime/state/session.h"
#include <string.h>

static_assert(sizeof(c64_ir_op) <= 32);
static_assert(sizeof(c64_value) == 2);

static void compact_indices(void) {
	c64_test_begin("maximum block preserves dense SSA IDs, origins, immediates and effect chains");
	c64_ir u;
	alignas(c64_ir_op) uint8_t storage[C64_IR_OPS * (sizeof(c64_ir_op) + sizeof(*u.definitions)) +
										C64_BLOCK_INSNS * sizeof(c64_origin)];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
	c64_builder b;
	c64_guest_pc pc = {0x10000};
	C64_CHECK(c64_ir_begin(&b, &u, &arena, pc, C64_BLOCK_INSNS + 1, 1) == C64_ERR_ARGUMENT);
	C64_CHECK(c64_ir_begin(&b, &u, &arena, pc, 1, C64_IR_OPS + 1) == C64_ERR_ARGUMENT);
	C64_CHECK(c64_ir_begin(&b, &u, &arena, pc, 1, UINT16_MAX + 1u) == C64_ERR_ARGUMENT);
	C64_CHECK(!arena.used);
	for (unsigned writes = 0; writes < 2; ++writes) {
		c64_arena_reset(&arena);
		C64_REQUIRE(c64_ir_begin(&b, &u, &arena, pc, C64_BLOCK_INSNS, C64_IR_OPS) == C64_OK);
		C64_CHECK(arena.used == sizeof(storage));
		for (unsigned i = 0; i < C64_BLOCK_INSNS; ++i)
			u.origins[i] = (c64_origin){{pc.value + i * 4}, 0x91000400, C64_OP_ADD_IMM};
		for (unsigned i = 0; i < C64_IR_OPS; ++i) {
			b.origin = i * C64_BLOCK_INSNS / C64_IR_OPS;
			if (writes && i)
				c64_lift_write(&b, (c64_register){C64_REG_GPR, 1, 64}, 1);
			else
				c64_lift_const(&b, C64_I64, UINT64_MAX - i);
		}
		C64_REQUIRE(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH,
								.next = {pc.value + 4 * C64_BLOCK_INSNS}}) == C64_OK);
		C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK);
		c64_ir_fold(&u);
		C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK && u.count == C64_IR_OPS);
		const c64_ir_op *last = &u.ops[C64_IR_OPS - 1];
		C64_CHECK(last->origin == C64_BLOCK_INSNS - 1);
		if (writes)
			C64_CHECK(last->effect_in == C64_IR_OPS - 2 && last->effect_out == C64_IR_OPS - 1 &&
						u.term.effect == last->effect_out);
		else
			C64_CHECK(last->dst == C64_IR_OPS && u.definitions[last->dst - 1] == C64_IR_OPS - 1 &&
						last->imm == UINT64_MAX - (C64_IR_OPS - 1));
	}
}

static bool lift_word(uint32_t word, c64_arena *arena, c64_ir *u) {
	c64_guest_profile profile = c64_profile_default();
	c64_decoded d;
	c64_arena_reset(arena);
	return c64_decode((c64_guest_pc){0x4000}, word, &profile, &d) == C64_DECODED &&
			c64_lift(&d, arena, u) == C64_OK && c64_ir_verify(u) == C64_VERIFY_OK;
}

static void inventory(void) {
	c64_test_begin("SSA operation and terminator inventory across the scalar registry");
	uint8_t storage[4096];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
	bool tags[28] = {false}, terms[7] = {false};
	for (unsigned id = 1; id <= C64_OPCODE_COUNT; ++id) {
		c64_ir u;
		C64_REQUIRE(lift_word(c64_scalar_fixture(id), &arena, &u));
		C64_CHECK((unsigned)u.origins[0].opcode == id && u.origins[0].word == c64_scalar_fixture(id));
		for (unsigned i = 0; i < u.count; ++i)
			tags[u.ops[i].tag] = true;
		terms[u.term.tag] = true;
		c64_ir_fold(&u);
		C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_OK);
	}
	for (unsigned i = 1; i <= 27; ++i)
		C64_CHECK(tags[i]);
	for (unsigned i = 1; i <= 6; ++i)
		C64_CHECK(terms[i]);
}

static void verifier(void) {
	c64_test_begin(
		"verifier rejects malformed SSA, state, effects, origins, access descriptors and exits");
	uint8_t storage[4096];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
	c64_ir u;
	C64_REQUIRE(lift_word(0xf9400020, &arena, &u)); /* ldr x0,[x1] */
	C64_REQUIRE(u.count == 4);
	c64_ir_op *load = &u.ops[2];
	c64_ir_op original = *load;
#define REJECT(change, reason)                                                                         \
	do {                                                                                               \
		change;                                                                                        \
		C64_CHECK(c64_ir_verify(&u) == reason);                                                        \
		*load = original;                                                                              \
	} while (0)
	REJECT(load->dst = 1, C64_VERIFY_VALUE);
	REJECT(load->a = load->dst, C64_VERIFY_VALUE);
	REJECT(load->a = 1, C64_VERIFY_TYPE);
	REJECT(load->a = 0, C64_VERIFY_VALUE);
	REJECT(load->b = 1, C64_VERIFY_OPERAND);
	REJECT(load->size = 3, C64_VERIFY_MEMORY);
	REJECT(load->size = 16, C64_VERIFY_MEMORY);
	REJECT(load->size = 0, C64_VERIFY_MEMORY);
	REJECT(load->alignment = 3, C64_VERIFY_MEMORY);
	load->alignment = 16;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_OK);
	*load = original;
	REJECT(load->alignment = 0, C64_VERIFY_MEMORY);
	REJECT(load->access = C64_ACCESS_WRITE, C64_VERIFY_MEMORY);
	REJECT(load->effect_in++, C64_VERIFY_EFFECT);
	REJECT(load->effect_out++, C64_VERIFY_EFFECT);
	REJECT(load->origin++, C64_VERIFY_ORIGIN);
	REJECT(load->type = C64_ADDRESS, C64_VERIFY_TYPE);
#undef REJECT
	u.ops[0].reg = 32;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_STATE);
	u.ops[0].reg = 1;
	u.ops[3].tag = C64_IR_LOGIC_FLAGS;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_STATE);
	u.ops[3].tag = C64_IR_WRITE;
	u.ops[3].dst = 4;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_VALUE);
	u.ops[3].dst = 0;
	u.definitions[0] = 1;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_VALUE);
	u.definitions[0] = 0;
	u.origins[0].pc.value += 4;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_ORIGIN);
	u.origins[0].pc = u.entry;
	u.origins[0].word = 0;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_ORIGIN);
	u.origins[0].word = 0xf9400020;
	++u.instructions;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_BOUNDS);
	--u.instructions;
	c64_terminator term = u.term;
	u.term.tag = 0;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_TERM);
	u.term = term;
	++u.term.effect;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_EFFECT);
	u.term = term;
	++u.term.next.value;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_TERM);
	u.term = term;
	u.term.tag = C64_INDIRECT;
	u.term.value = 2;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_TYPE);
	u.term = term;
	u.term.tag = C64_CONDITIONAL;
	u.term.condition = C64_COND_NONE;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_TERM);
	u.term = term;
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_OK);
	c64_builder b = {.unit = &u};
	C64_CHECK(c64_ir_end(&b, term) == C64_ERR_FORMAT);
	b.status = C64_OK;
	C64_CHECK(c64_ir_emit(&b, (c64_ir_op){.tag = C64_IR_CONST}) == 0 && b.status == C64_ERR_FORMAT);
	c64_arena tiny = {.base = storage, .capacity = 48, .used = 1};
	C64_CHECK(c64_ir_begin(&b, &u, &tiny, (c64_guest_pc){0}, 1, 8) == C64_ERR_CAPACITY &&
				tiny.used == 1);
}

static void passes(void) {
	c64_test_begin("constant folding, upper bits, CFG and last uses preserve typed effects");
	uint8_t storage[2048];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
	c64_builder b;
	c64_ir u;
	C64_REQUIRE(c64_ir_begin(&b, &u, &arena, (c64_guest_pc){0}, 1, 5) == C64_OK);
	u.origins[0] = (c64_origin){{0}, 0x11000400, C64_OP_ADD_IMM};
	c64_value a = c64_lift_const(&b, C64_I32, UINT32_MAX);
	c64_value rhs = c64_lift_const(&b, C64_I32, 2);
	c64_value sum = c64_lift_binary(&b, C64_IR_ADD, C64_I32, a, rhs);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 0, 32}, sum);
	C64_CHECK(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {4}}) == C64_OK);
	C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK);
	uint32_t last[3];
	c64_ir_last_uses(&u, last);
	C64_CHECK(last[0] == 2 && last[1] == 2 && last[2] == 3);
	c64_ir_fold(&u);
	C64_CHECK(u.ops[2].tag == C64_IR_CONST && u.ops[2].imm == 1);
	C64_CHECK(u.effects == 1 && c64_ir_verify(&u) == C64_VERIFY_OK);
	C64_CHECK(c64_ir_upper(&u.ops[2]) == C64_UPPER_ZERO);
	C64_CHECK(c64_ir_upper(&(c64_ir_op){
					.tag = C64_IR_EXTEND, .bits = 32, .mode = 1, .type = C64_I64}) == C64_UPPER_SIGN);
	c64_guest_pc out[2];
	C64_CHECK(c64_ir_successors(&u.term, out) == 1 && out[0].value == 4);
	c64_terminator t = {.tag = C64_CONDITIONAL, .target = {0x50}, .next = {4}};
	C64_CHECK(c64_ir_successors(&t, out) == 2 && out[0].value == 0x50 && out[1].value == 4);
	t.tag = C64_INDIRECT;
	C64_CHECK(c64_ir_successors(&t, out) == 0);
	c64_arena_reset(&arena);
	C64_REQUIRE(c64_ir_begin(&b, &u, &arena, (c64_guest_pc){0}, 1, 5) == C64_OK);
	u.origins[0] = (c64_origin){{0}, 0x11000400, C64_OP_ADD_IMM};
	a = c64_lift_read(&b, (c64_register){C64_REG_GPR, 0, 64});
	rhs = c64_ir_emit(&b, (c64_ir_op){.tag = C64_IR_EXTEND, .a = a, .type = C64_I32, .bits = 16});
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 1, 32}, rhs);
	C64_REQUIRE(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {4}}) == C64_OK);
	c64_upper properties[2];
	c64_ir_upper_bits(&u, properties);
	C64_CHECK(properties[0] == C64_UPPER_DEAD && properties[1] == C64_UPPER_ZERO);
	c64_arena_reset(&arena);
	C64_REQUIRE(c64_ir_begin(&b, &u, &arena, (c64_guest_pc){0}, 1, 9) == C64_OK);
	u.origins[0] = (c64_origin){{0}, 0x91000400, C64_OP_ADD_IMM};
	a = c64_lift_read(&b, (c64_register){C64_REG_GPR, 0, 64});
	c64_value zero = c64_lift_const(&b, C64_I64, 0);
	rhs = c64_lift_binary(&b, C64_IR_OR, C64_I64, a, zero);
	c64_value one = c64_lift_const(&b, C64_I64, 1);
	c64_value first = c64_lift_binary(&b, C64_IR_ADD, C64_I64, rhs, one);
	c64_value duplicate = c64_lift_binary(&b, C64_IR_ADD, C64_I64, a, one);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 0, 64}, first);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 1, 64}, duplicate);
	C64_REQUIRE(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {4}}) == C64_OK);
	C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK);
	c64_ir_fold(&u);
	C64_CHECK(c64_ir_verify(&u) == C64_VERIFY_OK && u.count == 6 && u.values == 4);
	C64_CHECK(u.ops[4].a == u.ops[5].a && u.effects == 2);
	/* 64-bit load masked by 0xff must preserve the AND; 8-bit load masked by 0xff folds away,
		while 8-bit load masked by 0x0f must preserve the AND. */
	c64_arena_reset(&arena);
	C64_REQUIRE(c64_ir_begin(&b, &u, &arena, (c64_guest_pc){0}, 1, 16) == C64_OK);
	u.origins[0] = (c64_origin){{0}, 0xf9400000, C64_OP_LDR};
	c64_value ptr = c64_lift_read(&b, (c64_register){C64_REG_GPR, 1, 64});
	c64_value addr = c64_ir_emit(&b, (c64_ir_op){.tag = C64_IR_ADDRESS, .type = C64_ADDRESS, .a = ptr});
	c64_value ld64 = c64_ir_emit(&b, (c64_ir_op){.tag = C64_IR_LOAD,
												.type = C64_I64,
												.a = addr,
												.size = 8,
												.alignment = 1,
												.access = C64_ACCESS_READ});
	c64_value m64 = c64_lift_binary(&b, C64_IR_AND, C64_I64, ld64, c64_lift_const(&b, C64_I64, 0xff));
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 0, 64}, m64);
	c64_value ld8 = c64_ir_emit(&b, (c64_ir_op){.tag = C64_IR_LOAD,
												.type = C64_I32,
												.a = addr,
												.size = 1,
												.alignment = 1,
												.access = C64_ACCESS_READ});
	c64_value m8_full = c64_lift_binary(&b, C64_IR_AND, C64_I32, ld8, c64_lift_const(&b, C64_I32, 0xff));
	c64_value m8_part = c64_lift_binary(&b, C64_IR_AND, C64_I32, ld8, c64_lift_const(&b, C64_I32, 0x0f));
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 2, 32}, m8_full);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 3, 32}, m8_part);
	C64_REQUIRE(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {4}}) == C64_OK);
	C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK);
	c64_ir_fold(&u);
	C64_REQUIRE(c64_ir_verify(&u) == C64_VERIFY_OK);
	unsigned ands = 0;
	for (uint32_t i = 0; i < u.count; ++i)
		if (u.ops[i].tag == C64_IR_AND)
			++ands;
	C64_CHECK(ands == 2);
}

static void overflow(void) {
	c64_test_begin("arena SSA overflow, per-origin budget and scratch rollback");
	uint8_t storage[10000], scratch_bytes[1024];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)},
				scratch = {.base = scratch_bytes, .capacity = 1024, .used = 1};
	c64_ir u;
	c64_builder b;
	C64_REQUIRE(c64_ir_begin(&b, &u, &arena, (c64_guest_pc){0}, 2, 80) == C64_OK);
	for (unsigned i = 0; i < 2; ++i)
		u.origins[i] = (c64_origin){{4 * i}, 0x91000400, C64_OP_ADD_IMM};
	c64_value value = 0;
	for (unsigned i = 0; i < 65; ++i)
		value = c64_lift_const(&b, C64_I64, i);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 0, 64}, value);
	b.origin = 1;
	value = c64_lift_const(&b, C64_I64, 99);
	c64_lift_write(&b, (c64_register){C64_REG_GPR, 0, 64}, value);
	C64_REQUIRE(c64_ir_end(&b, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {8}}) == C64_OK);
	c64_engine *e;
	c64_guest_profile profile = c64_profile_default();
	C64_REQUIRE(c64_engine_create(&profile, &e) == C64_OK);
	c64_report_view exit = c64_interpret(e, &u, nullptr, (c64_budget){true, 0});
	C64_CHECK(exit.kind == C64_EXIT_LIMIT && exit.pc.value == 0);
	exit = c64_interpret(e, &u, nullptr, (c64_budget){0});
	C64_CHECK(exit.kind == C64_EXIT_INTERNAL && e->context.x[0] == 0);
	exit = c64_interpret(e, &u, &scratch, (c64_budget){true, 1});
	C64_CHECK(exit.kind == C64_EXIT_LIMIT && exit.instructions == 1 && exit.pc.value == 4 &&
				e->context.x[0] == 64);
	e->context.pc.value = 0;
	exit = c64_interpret(e, &u, &scratch, (c64_budget){0});
	C64_CHECK(exit.kind == C64_EXIT_BLOCK && exit.instructions == 2 && e->context.x[0] == 99 &&
				scratch.used == 1);
	c64_engine_destroy(e);
}
void c64_test_ir(void) {
	compact_indices();
	inventory();
	verifier();
	passes();
	overflow();
}
