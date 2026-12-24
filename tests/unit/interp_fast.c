#include "test.h"
#include "core/base/endian.h"
#include "runtime/interpreter/internal.h"
#include "runtime/interpreter/interpreter.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

static uint64_t f64_bits(double v) {
	uint64_t b;
	memcpy(&b, &v, sizeof(b));
	return b;
}

static uint32_t f32_bits(float v) {
	uint32_t b;
	memcpy(&b, &v, sizeof(b));
	return b;
}

static c64_engine *make_fp_engine(uint64_t pc, uint32_t word, bool wall_clock) {
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_engine *e = nullptr;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return nullptr;
	e->vm->wall_clock = wall_clock;
	if (c64_vm_map(e->vm, (c64_guest_range){{pc}, {4096}},
					C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC) != C64_OK) {
		c64_engine_destroy(e);
		return nullptr;
	}
	uint8_t bytes[4];
	c64_store_le32(bytes, word);
	if (c64_vm_write(e->vm, pc, bytes, 4, nullptr) != C64_OK) {
		c64_engine_destroy(e);
		return nullptr;
	}
	e->context.pc.value = pc;
	return e;
}

static void check_fp_word_matches_canonical(uint32_t word, const c64_guest_context *init,
											bool expect_fast) {
	const uint64_t pc = 0x10000;
	c64_engine *fast_e = make_fp_engine(pc, word, true);
	c64_engine *ref_e = make_fp_engine(pc, word, true);
	C64_REQUIRE(fast_e != nullptr && ref_e != nullptr);
	fast_e->context = *init;
	fast_e->context.pc.value = pc;
	ref_e->context = *init;
	ref_e->context.pc.value = pc;

	c64_exit_kind fast_kind = C64_EXIT_LIMIT;
	bool took_fast = c64_interp_fast_fp(fast_e, pc, word, &fast_kind);
	C64_CHECK(took_fast == expect_fast);

	/* Force canonical fp.c execution on ref_e via strict_fp_budget. */
	ref_e->vm->strict_fp_budget = 16;
	c64_report_view ref_r = c64_interp_step(ref_e);
	if (took_fast) {
		C64_CHECK(fast_kind == C64_EXIT_BLOCK);
		C64_CHECK(ref_r.kind == C64_EXIT_BLOCK);
		C64_CHECK(fast_e->context.pc.value == ref_e->context.pc.value);
		C64_CHECK(fast_e->context.nzcv == ref_e->context.nzcv);
		for (unsigned i = 0; i < 31u; ++i)
			C64_CHECK(fast_e->context.x[i] == ref_e->context.x[i]);
		for (unsigned i = 0; i < 32u; ++i) {
			C64_CHECK(fast_e->context.v[i].lo == ref_e->context.v[i].lo);
			C64_CHECK(fast_e->context.v[i].hi == ref_e->context.v[i].hi);
		}
	}

	c64_engine_destroy(fast_e);
	c64_engine_destroy(ref_e);
}

static void fast_fp_equivalence_and_fallbacks(void) {
	c64_test_begin("c64_interp_fast_fp matches canonical fp.c and falls back on edge cases");
	c64_guest_context ctx = {0};
	ctx.v[1].lo = f64_bits(1.5);
	ctx.v[1].hi = UINT64_C(0xdeadbeefcafebabe); /* verify upper 64 bits zeroed */
	ctx.v[2].lo = f64_bits(-2.25);
	ctx.v[3].lo = f64_bits(0.125);
	ctx.v[4].lo = f32_bits(3.5f);
	ctx.v[4].hi = UINT64_C(0x1122334455667788);
	ctx.v[5].lo = f32_bits(-1.75f);
	ctx.v[6].lo = f32_bits(0.5f);
	ctx.x[1] = (uint64_t)(int64_t)-1234567;
	ctx.x[2] = UINT64_C(0x123456789abcdef0);
	ctx.nzcv = 0x60000000u; /* Z=1, C=1 */

	/* Bit-exact moves / imm / fcsel */
	check_fp_word_matches_canonical(0x1e604020u, &ctx, true); /* FMOV D0, D1 */
	check_fp_word_matches_canonical(0x1e204080u, &ctx, true); /* FMOV S0, S4 */
	check_fp_word_matches_canonical(0x1e60c040u, &ctx, true); /* FABS D0, D2 */
	check_fp_word_matches_canonical(0x1e20c0a0u, &ctx, true); /* FABS S0, S5 */
	check_fp_word_matches_canonical(0x1e614020u, &ctx, true); /* FNEG D0, D1 */
	check_fp_word_matches_canonical(0x1e214080u, &ctx, true); /* FNEG S0, S4 */
	check_fp_word_matches_canonical(0x1e6e1000u, &ctx, true); /* FMOV D0, #1.0 (imm8=0x70) */
	check_fp_word_matches_canonical(0x1e2e1000u, &ctx, true); /* FMOV S0, #1.0 */
	check_fp_word_matches_canonical(0x1e620c20u, &ctx, true); /* FCSEL D0, D1, D2, EQ */
	check_fp_word_matches_canonical(0x1e621c20u, &ctx, true); /* FCSEL D0, D1, D2, NE */
	check_fp_word_matches_canonical(0x1e250c80u, &ctx, true); /* FCSEL S0, S4, S5, EQ */

	/* 2-source FP arithmetic (D and S) */
	check_fp_word_matches_canonical(0x1e620820u, &ctx, true); /* FMUL D0, D1, D2 */
	check_fp_word_matches_canonical(0x1e621820u, &ctx, true); /* FDIV D0, D1, D2 */
	check_fp_word_matches_canonical(0x1e622820u, &ctx, true); /* FADD D0, D1, D2 */
	check_fp_word_matches_canonical(0x1e623820u, &ctx, true); /* FSUB D0, D1, D2 */
	check_fp_word_matches_canonical(0x1e628820u, &ctx, true); /* FNMUL D0, D1, D2 */
	check_fp_word_matches_canonical(0x1e250880u, &ctx, true); /* FMUL S0, S4, S5 */
	check_fp_word_matches_canonical(0x1e251880u, &ctx, true); /* FDIV S0, S4, S5 */
	check_fp_word_matches_canonical(0x1e252880u, &ctx, true); /* FADD S0, S4, S5 */
	check_fp_word_matches_canonical(0x1e253880u, &ctx, true); /* FSUB S0, S4, S5 */
	check_fp_word_matches_canonical(0x1e258880u, &ctx, true); /* FNMUL S0, S4, S5 */

	/* 3-source FMA (FMADD/FMSUB/FNMADD/FNMSUB, D and S) */
	check_fp_word_matches_canonical(0x1f420c20u, &ctx, true); /* FMADD D0, D1, D2, D3 */
	check_fp_word_matches_canonical(0x1f428c20u, &ctx, true); /* FMSUB D0, D1, D2, D3 */
	check_fp_word_matches_canonical(0x1f620c20u, &ctx, true); /* FNMADD D0, D1, D2, D3 */
	check_fp_word_matches_canonical(0x1f628c20u, &ctx, true); /* FNMSUB D0, D1, D2, D3 */
	check_fp_word_matches_canonical(0x1f051880u, &ctx, true); /* FMADD S0, S4, S5, S6 */
	check_fp_word_matches_canonical(0x1f059880u, &ctx, true); /* FMSUB S0, S4, S5, S6 */
	check_fp_word_matches_canonical(0x1f251880u, &ctx, true); /* FNMADD S0, S4, S5, S6 */
	check_fp_word_matches_canonical(0x1f259880u, &ctx, true); /* FNMSUB S0, S4, S5, S6 */

	/* FSQRT, FCVT S<->D, FCMP, SCVTF/UCVTF, FCVTZS/FCVTZU */
	check_fp_word_matches_canonical(0x1e61c020u, &ctx, true); /* FSQRT D0, D1 */
	check_fp_word_matches_canonical(0x1e21c080u, &ctx, true); /* FSQRT S0, S4 */
	check_fp_word_matches_canonical(0x1e22c080u, &ctx, true); /* FCVT D0, S4 */
	check_fp_word_matches_canonical(0x1e624020u, &ctx, true); /* FCVT S0, D1 */
	check_fp_word_matches_canonical(0x1e622020u, &ctx, true); /* FCMP D1, D2 */
	check_fp_word_matches_canonical(0x1e602028u, &ctx, true); /* FCMP D1, #0.0 */
	check_fp_word_matches_canonical(0x1e252080u, &ctx, true); /* FCMP S4, S5 */
	check_fp_word_matches_canonical(0x9e620020u, &ctx, true); /* SCVTF D0, X1 */
	check_fp_word_matches_canonical(0x9e630040u, &ctx, true); /* UCVTF D0, X2 */
	check_fp_word_matches_canonical(0x1e220020u, &ctx, true); /* SCVTF S0, W1 */
	check_fp_word_matches_canonical(0x9e780040u, &ctx, true); /* FCVTZS X0, D2 */
	check_fp_word_matches_canonical(0x1e780020u, &ctx, true); /* FCVTZS W0, D1 */
	check_fp_word_matches_canonical(0x9e790020u, &ctx, true); /* FCVTZU X0, D1 */

	/* Edge cases MUST fall back to canonical fp.c (expect_fast == false) */
	c64_guest_context edge = ctx;
	edge.v[2].lo = f64_bits(0.0);
	check_fp_word_matches_canonical(0x1e621820u, &edge, false); /* FDIV by zero */
	edge.v[1].lo = f64_bits(-4.0);
	check_fp_word_matches_canonical(0x1e61c020u, &edge, false); /* FSQRT negative */
	edge.v[1].lo = f64_bits(NAN);
	check_fp_word_matches_canonical(0x1e622020u, &edge, false); /* FCMP NaN */
	check_fp_word_matches_canonical(0x9e780020u, &edge, false); /* FCVTZS NaN */
	edge = ctx;
	edge.v[1].lo = f64_bits(-5.0);
	check_fp_word_matches_canonical(0x9e790020u, &edge, false); /* FCVTZU negative */
	edge = ctx;
	edge.fpcr = 0x00400000u; /* RMode = RP (non-RN) */
	check_fp_word_matches_canonical(0x1e622820u, &edge, false); /* non-RN FADD */
	edge = ctx;
	edge.fpcr = 0x01000000u; /* FZ=1 */
	edge.v[1].lo = UINT64_C(0x0000000000000001); /* subnormal */
	check_fp_word_matches_canonical(0x1e622820u, &edge, false); /* subnormal with FZ=1 */
}

static void interp_run_budget_and_equivalence(void) {
	c64_test_begin("c64_interp_run matches single-step execution and enforces exact instruction limits");
	const uint64_t pc = 0x20000;
	const uint64_t data = 0x30000;
	const uint32_t prog[] = {
		0xd2800140u, /* movz x0, #10 */
		0xd2800001u, /* movz x1, #0 */
		0x9e630020u, /* ucvtf d0, x1 (0.0) */
		0x1e6f1001u, /* fmov d1, #1.5 (imm8=0x78) */
		/* loop (pc + 16): */
		0x8b000021u, /* add x1, x1, x0 */
		0x1e612800u, /* fadd d0, d0, d1 */
		0xf9000041u, /* str x1, [x2] */
		0xf1000400u, /* subs x0, x0, #1 */
		0x54ffff81u, /* b.ne -16 */
		0xd4000001u, /* svc #0 */
	};

	for (int direct_mode = 0; direct_mode < 2; ++direct_mode) {
		c64_guest_profile profile = c64_profile_default();
		profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		c64_engine *eb = nullptr, *es = nullptr;
		C64_REQUIRE(c64_engine_create(&profile, &eb) == C64_OK);
		C64_REQUIRE(c64_engine_create(&profile, &es) == C64_OK);
		eb->vm->wall_clock = true;
		es->vm->wall_clock = true;
		if (direct_mode == 1)
			c64_direct_open(eb->vm, C64_VA_AUTO);
		C64_REQUIRE(c64_vm_map(eb->vm, (c64_guest_range){{pc}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC) == C64_OK);
		C64_REQUIRE(c64_vm_map(eb->vm, (c64_guest_range){{data}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		C64_REQUIRE(c64_vm_map(es->vm, (c64_guest_range){{pc}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC) == C64_OK);
		C64_REQUIRE(c64_vm_map(es->vm, (c64_guest_range){{data}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		for (size_t i = 0; i < C64_COUNT(prog); ++i) {
			uint8_t b[4];
			c64_store_le32(b, prog[i]);
			C64_REQUIRE(c64_vm_write(eb->vm, pc + i * 4u, b, 4, nullptr) == C64_OK);
			C64_REQUIRE(c64_vm_write(es->vm, pc + i * 4u, b, 4, nullptr) == C64_OK);
		}

		eb->context.pc.value = pc;
		eb->context.x[2] = data;
		es->context.pc.value = pc;
		es->context.x[2] = data;

		/* Step 1: exact budget of 0 must execute 0 instructions. */
		c64_report_view r0 = c64_engine_run(eb, (c64_budget){true, 0});
		C64_CHECK(r0.kind == C64_EXIT_LIMIT);
		C64_CHECK(r0.instructions == 0);
		C64_CHECK(eb->context.pc.value == pc);

		/* Step 2: exact budget of 13 instructions must match 13 single steps. */
		c64_report_view r13 = direct_mode == 1
								? c64_interp_run(eb, 13)
								: c64_engine_run(eb, (c64_budget){true, 13});
		C64_CHECK(r13.kind == C64_EXIT_LIMIT);
		C64_CHECK(r13.instructions == 13);
		for (int i = 0; i < 13; ++i)
			(void)c64_interp_step(es);
		C64_CHECK(eb->context.pc.value == es->context.pc.value);
		C64_CHECK(eb->context.x[0] == es->context.x[0]);
		C64_CHECK(eb->context.x[1] == es->context.x[1]);
		C64_CHECK(eb->context.v[0].lo == es->context.v[0].lo);

		/* Step 3: run to completion (SVC #0): 4 setup + 10*5 loop + 1 svc = 55 insns total (42 remaining). */
		c64_report_view rend = direct_mode == 1
								? c64_interp_run(eb, 1000)
								: c64_engine_run(eb, (c64_budget){true, 1000});
		C64_CHECK(rend.kind == C64_EXIT_SYSCALL);
		C64_CHECK(rend.instructions == 42);
		C64_CHECK(eb->context.x[0] == 0);
		C64_CHECK(eb->context.x[1] == 55);
		C64_CHECK(eb->context.v[0].lo == f64_bits(15.0));

		uint64_t stored = 0;
		C64_REQUIRE(c64_vm_read(eb->vm, data, &stored, sizeof(stored), nullptr) == C64_OK);
		C64_CHECK(stored == 55);

		c64_engine_destroy(eb);
		c64_engine_destroy(es);
	}
}

void c64_test_interp_fast(void) {
	fast_fp_equivalence_and_fallbacks();
	interp_run_budget_and_equivalence();
}
