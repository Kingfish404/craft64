#include "test.h"
#include "../oracle/oracle.h"
#include "compile/backend/rv64/rv64.h"
#include "runtime/jit/jit.h"
#include <string.h>

static void indexed_q_fault(bool exact, bool store, bool bounded) {
	c64_test_begin("Second-iteration page crossing preserves dirty Q1 and the first page");
	const uint32_t prog[] = {
		0x4e63cc41, /* fmla v1.2d, v2.2d, v3.2d */
		store ? 0x3ca06ae1u : 0x3ce06ae1u, /* str/ldr q1, [x23, x0] */
		0x91004000, 0xeb0000bf, 0x54ffff81, /* add x0, x0, #16, cmp x5, x0, b.ne */
		0xd4000001,
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	const uint64_t one = 0x3ff0000000000000, two = 0x4000000000000000;
	const uint64_t data[] = {one, two, 0xdeadcafebadc0ded};
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52fe8, data, sizeof(data), nullptr) == C64_OK);
	ref->context.x[23] = 0x52fe8;
	ref->context.x[5] = 32;
	ref->context.v[2] = (c64_vector128){two, two};
	/* The second addition rounds to even in the high lane. IXC must
		survive the fault alongside the original accumulator. */
	ref->context.v[3] = (c64_vector128){one, one + 1};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.jit_stats = exact;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){bounded, 16});
	C64_CHECK(first.kind == C64_EXIT_FAULT && actual.kind == first.kind);
	C64_CHECK(actual.pc.value == 0x40004 && actual.fault.address.value == 0x53000);
	C64_CHECK(actual.fault.kind == first.fault.kind && jit->context.x[0] == 16);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(jit->context.nzcv == ref->context.nzcv && jit->context.fpsr == ref->context.fpsr);
	if (!store) {
		C64_CHECK(jit->context.v[1].lo == 0x4008000000000000 && jit->context.v[1].hi == 0x4010000000000000);
		C64_CHECK(jit->context.fpsr & 16u);
	}
	uint64_t last;
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52ff8, &last, sizeof(last), nullptr) == C64_OK);
	C64_CHECK(last == data[2]);
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){0x40000}, nullptr);
	C64_REQUIRE(b && b->faults.count == 1 && b->faults.table);
	const c64_fault_state *p = b->faults.table->points;
	uint32_t w;
	memcpy(&w, (const void *)c64_fault_host_pc(&b->faults, p), sizeof(w));
	unsigned vd = (w >> 7) & 31u;
	C64_CHECK(p->size == 16 && p->guest_pc.value == 0x40004);
	C64_CHECK(w == rv_vmem(store, exact ? 1u : 8u, vd, (w >> 15) & 31u));
	C64_CHECK(store ? vd == 1 : vd != 1);
	if (exact)
		C64_CHECK(c64_engine_jit_stats(jit).direct_faults == 1);
	else
		C64_CHECK(b->guard_fails == (store ? 0u : 1u));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

/* A successful load replaces a dirty register, then a second load into
	that same register faults. The vector version also overwrites the first
	product before the fault, so a minimum normal survives only in scratch. */
static void fp_load_fault(bool vector, bool exact, unsigned sample) {
	c64_test_begin(vector ? "FMLA chain before a page-straddling LDR Q fault"
						: "Scalar arithmetic and a dirty D register before an LDR D fault");
	const uint32_t vec[] = {
		0x3ce06ac0, 0x3ce06ac4, /* ldr q0/q4, [x22, x0] */
		0x4e63cc40,             /* fmla v0.2d, v2.2d, v3.2d */
		0x3ce06b04, 0x4e63cc80, /* ldr q4, [x24, x0], fmla v0.2d, v4.2d, v3.2d */
		0x3ce06ae4, 0x4e64d406, /* ldr q4, [x23, x0], fadd v6.2d, v0.2d, v4.2d */
		0x91004000, 0xeb0000bf, 0x54fffee1, /* add, cmp, b.ne -36 */
		0xd4000001
	};
	const uint32_t scalar[] = {
		0xfd4002c0, 0xfd4002c4, /* ldr d0/d4, [x22] */
		sample == 2 ? 0x1e632840u : 0x1e630840u, /* fadd/fmul d0, d2, d3 */
		0xfd400304, 0x1e602886, /* ldr d4, [x24], fadd d6, d4, d0 */
		0xfd4002e4, 0x1e6428c7, /* ldr d4, [x23], fadd d7, d6, d4 */
		0xd4000001
	};
	const uint64_t one = UINT64_C(0x3ff0000000000000), tiny = UINT64_C(1) << 52;
	const struct {
		uint64_t n, m;
		uint32_t raised;
	} cases[] = {
		{one, one, 0}, {one + 1, one + 1, 16},
		{0xfff800000000a531, one, 0}, {0x7ff000000000beef, one, 1},
		{vector ? 1u : tiny + 1, vector ? UINT64_C(0xbfc0000000000000) : one - 2, 24},
		{0x7fefffffffffffff, one + tiny, 20}, {3, one - tiny, 24}
	};
	c64_engine *ref = c64_test_chain_program(0x40000, vector ? vec : scalar,
											vector ? C64_COUNT(vec) : C64_COUNT(scalar)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	const c64_vector128 data[] = {{sample == 4 ? tiny : 0, one}, {one, one + tiny}};
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, data, sizeof(data), nullptr) == C64_OK);
	ref->context.x[5] = 16;
	ref->context.x[22] = 0x52000;
	ref->context.x[23] = vector ? 0x52ff8 : 0x53000;
	ref->context.x[24] = 0x52010;
	ref->context.v[2] = (c64_vector128){cases[sample].n, one};
	ref->context.v[3] = (c64_vector128){cases[sample].m, one};
	ref->context.v[4] = (c64_vector128){UINT64_MAX, UINT64_MAX};
	ref->context.fpsr = 0x08000002;
	ref->context.nzcv = 0x90000000;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.jit_stats = exact;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){exact, 16});
	C64_CHECK(first.kind == C64_EXIT_FAULT && actual.kind == first.kind);
	C64_CHECK(first.pc.value == 0x40014 && actual.pc.value == first.pc.value);
	C64_CHECK(actual.fault.address.value == 0x53000 && actual.fault.address.value == first.fault.address.value);
	C64_CHECK(actual.fault.kind == first.fault.kind && jit->context.nzcv == ref->context.nzcv);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == (0x08000002u | cases[sample].raised));
	C64_CHECK(jit->context.fpsr == ref->context.fpsr);
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){0x40000}, nullptr);
	C64_REQUIRE(b && b->rx.base && b->faults.count == 4 && (b->key.flags & C64_GUARD));
	if (exact) {
		C64_CHECK(actual.instructions == first.instructions);
		C64_CHECK(c64_engine_jit_stats(jit).direct_faults >= 1);
	} else {
		/* FP replay must not train the faulting block's pointer guard. */
		C64_CHECK(b->guard_fails == (sample < 2 ? 1u : 0u));
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void indexed_bounds(void) {
	const struct {
		uint64_t base, index;
		bool reverse, fault, rejected;
	} cases[] = {
		{C64_APERTURE + 0x52000, 0, false, true, true},
		{0x52000, C64_APERTURE, false, true, true},
		{UINT64_MAX - 15, 0x52010, false, false, true}, /* sum wraps into mapped memory */
		{0x52010, UINT64_MAX - 15, false, false, true},
		{0x52001, 0, false, false, true},
		{0x52000, 1, false, false, true},
		{0x52020, 0, true, false, false}, /* index wraps to -16 on the back edge */
		{0x52000, 0, true, true, false}, /* second iteration below mapped page */
		{C64_APERTURE / 2 - 16, C64_APERTURE / 2 - 16, false, true, false},
	};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		c64_test_begin("Indexed Q aperture, alignment, wrapped sums and descending loop");
		const uint32_t prog[] = {
			0x3ce06ae1, 0x4e63cc41, /* ldr q1, [x23, x0], fmla v1.2d, v2.2d, v3.2d */
			cases[i].reverse ? 0xd1004000u : 0x91004000u,
			0xeb0000bf, 0x54ffff81, 0xd4000001,
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
		bool top = cases[i].base + cases[i].index == C64_APERTURE - 32;
		if (top)
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{C64_APERTURE - 4096}, {4096}}, 3) == C64_OK);
		uint8_t data[64];
		for (unsigned j = 0; j < sizeof(data); ++j)
			data[j] = (uint8_t)(j + 1);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, data, sizeof(data), nullptr) == C64_OK);
		ref->context.x[23] = cases[i].base;
		ref->context.x[0] = cases[i].index;
		ref->context.x[5] = cases[i].reverse ? cases[i].index - 32 : cases[i].index + (top ? 48u : 16u);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_BIASED;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view actual = c64_engine_run(jit, (c64_budget){0});
		C64_CHECK(first.kind == (cases[i].fault ? C64_EXIT_FAULT : C64_EXIT_SYSCALL));
		C64_CHECK(first.kind == actual.kind && first.pc.value == actual.pc.value);
		if (cases[i].fault)
			C64_CHECK(first.fault.address.value == actual.fault.address.value &&
					first.fault.kind == actual.fault.kind);
		if (top)
			C64_CHECK(actual.fault.address.value == C64_APERTURE && jit->context.x[0] == cases[i].index + 32);
		C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.nzcv == jit->context.nzcv && ref->context.fpsr == jit->context.fpsr);
		c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){0x40000}, nullptr);
		C64_REQUIRE(b && b->rx.base && (b->key.flags & C64_INDEX_GUARD));
		C64_CHECK(b->guard_fails == (cases[i].rejected || cases[i].fault));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void high_va_vector_memory(bool open_budget) {
	c64_test_begin(open_budget ? "open-budget high VA SIMD memory matches the interpreter"
		: "bounded high VA SIMD memory matches the interpreter");
	const uint64_t high = C64_APERTURE + 0x40000;
	const uint64_t low = 0x52000;
	const uint32_t words[] = {
		0x3cc10541u, /* ldr q1, [x10], #16 (high VA) */
		0x3ceb6920u, /* ldr q0, [x9, x11] (high VA) */
		0xad3f8180u, /* stp q0, q1, [x12, #-16]! (high VA) */
		0xfc403040u, /* ldur d0, [x2, #3] (low VA mixed in same block) */
		0xd4000001u,
	};
	c64_engine *reference = c64_test_chain_program(0x40000, words, C64_COUNT(words));
	c64_engine *native = nullptr;
	C64_REQUIRE(reference);
	reference->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(reference->vm, (c64_guest_range){{high}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(reference->vm, (c64_guest_range){{low}, {4096}}, 3) == C64_OK);
	uint8_t data[1024];
	for (unsigned index = 0; index < sizeof(data); ++index)
		data[index] = (uint8_t)index;
	C64_REQUIRE(c64_vm_write(reference->vm, high, data, sizeof(data), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(reference->vm, low, data, sizeof(data), nullptr) == C64_OK);
	reference->context.x[10] = high + 0x80;
	reference->context.x[9] = high + 0x100;
	reference->context.x[11] = 16;
	reference->context.x[12] = high + 0x180;
	reference->context.x[2] = low + 0x200;
	C64_REQUIRE(c64_engine_clone(reference, &native) == C64_OK);
	c64_run_config config = c64_run_config_default();
	config.engine = C64_ENGINE_JIT;
	config.va_mode = C64_VA_NO_GUARD;
	config.pretranslate = C64_PRETRANSLATE_OFF;
	config.cache_mode = C64_CACHE_OFF;
	C64_REQUIRE(c64_engine_configure(native, &config) == C64_OK);
	for (unsigned iteration = 0; iteration < 3; ++iteration) {
		reference->context.pc.value = native->context.pc.value = 0x40000;
		c64_budget budget = {!open_budget, C64_COUNT(words)};
		c64_report_view expected = c64_engine_run(reference, budget);
		c64_report_view actual = c64_engine_run(native, budget);
		if (open_budget) {
			uint8_t expected_context[C64_CONTEXT_WIRE_SIZE], actual_context[C64_CONTEXT_WIRE_SIZE];
			C64_REQUIRE(c64_context_encode(&reference->context, expected_context,
				sizeof(expected_context)) == C64_OK);
			C64_REQUIRE(c64_context_encode(&native->context, actual_context,
				sizeof(actual_context)) == C64_OK);
			C64_CHECK(!memcmp(expected_context, actual_context, sizeof(expected_context)));
			C64_CHECK(expected.kind == actual.kind && expected.pc.value == actual.pc.value &&
				expected.instructions == actual.instructions);
		} else
			C64_CHECK(oracle_same_boundary(reference, native, expected, actual));
		uint8_t expected_bytes[32], actual_bytes[32];
		C64_REQUIRE(c64_vm_read(reference->vm, high + 0x170, expected_bytes,
			sizeof(expected_bytes), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(native->vm, high + 0x170, actual_bytes,
			sizeof(actual_bytes), nullptr) == C64_OK);
		C64_CHECK(!memcmp(expected_bytes, actual_bytes, sizeof(expected_bytes)));
	}
	if (c64_native_available()) {
		c64_jit_block *block = c64_jit_find(native, (c64_guest_pc){0x40000}, nullptr);
		c64_jit_stats stats = c64_engine_jit_stats(native);
		C64_CHECK(block && block->rx.base && stats.fallbacks == 0);
	}
	c64_engine_destroy(reference);
	c64_engine_destroy(native);
}

void c64_test_rvv_regressions(void) {
	for (unsigned sample = 0; sample < 7; ++sample) {
		fp_load_fault(true, false, sample);
		fp_load_fault(false, false, sample);
		fp_load_fault(false, true, sample);
	}
	indexed_bounds();
	indexed_q_fault(true, false, true);
	indexed_q_fault(false, false, false);
	indexed_q_fault(false, true, false);
	indexed_q_fault(false, true, true);
	c64_test_begin("differential-fuzz regressions (TBX alias, FCMP+CSEL, defer_flags, page-cross vle, loop fault NZCV)");
	/* 1. TBX destination aliasing inside its own multi-register table. */
	{
		const uint32_t prog[] = {
			0x0e1a7109u, /* tbx v9.8b, {v8.16b-v11.16b}, v26.8b */
			0x4e09712cu, /* tbx v12.16b, {v9.16b-v12.16b}, v9.16b */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		for (unsigned r = 0; r < 32; ++r)
			ref->context.v[r] = (c64_vector128){
				UINT64_C(0x1122334455667700) ^ (uint64_t)r * UINT64_C(0x01030507090b0d0f),
				UINT64_C(0x8899aabbccddeeff) ^ (uint64_t)r * UINT64_C(0x1020304050607080)};
		ref->context.v[26] = (c64_vector128){UINT64_C(0x4031221304152607), 0};
		ref->context.v[9].lo = UINT64_C(0x3f2e1d0c41322314);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 2. SUBS + FCMP + CSEL must not fuse into Zbb MIN/MAX across FCMP's NZCV write. */
	{
		const uint32_t prog[] = {
			0x6b4000e2u, /* subs w2, w7, w0 */
			0x1e222060u, /* fcmp s3, s2 */
			0x4e259c02u, /* mul v2.16b, v0.16b, v5.16b */
			0x1a80b0eau, /* csel w10, w7, w0, lt */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[7] = 0x225dc388u;
		ref->context.x[0] = 0x00051430u;
		ref->context.v[3].lo = 0xbf800000u; /* -1.0f */
		ref->context.v[2].lo = 0x3f800000u; /* +1.0f */
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == j0.kind && ref->context.x[10] == jit->context.x[10]);
		C64_CHECK(ref->context.nzcv == jit->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 3. Deferred W SUBS with negative sign32 operand before fused B.LT. */
	{
		const uint32_t prog[] = {
			0x6b0a1fe6u, /* subs w6, wzr, w10, lsl #7 */
			0x1e203861u, /* fsub s1, s3, s0 */
			0x1b062a68u, /* madd w8, w19, w6, w10 */
			0x5400006bu, /* b.lt +12 */
			0xd2800027u, /* mov x7, #1 */
			0xd4000001u, /* svc #0 */
			0xd2800047u, /* mov x7, #2 */
			0xd4000001u, /* svc #0 */
		};
		const c64_va_mode modes[] = {C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			ref->context.x[10] = UINT64_C(0x10809f18cd6b0399);
			ref->context.x[19] = 0x12345678u;
			ref->context.v[3].lo = 0x40000000u;
			ref->context.v[0].lo = 0x3f800000u;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 32});
			C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
			C64_CHECK(ref->context.x[7] == jit->context.x[7]);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 4. Fault recovery after ADDS W on a pinned GPR with non-zero upper 32 bits (bit 63 = 1). */
	{
		const uint32_t prog[] = {
			0x3172ce74u, /* adds w20, w19, #0xcb3, lsl #12 */
			0x7842a288u, /* ldurh w8, [x20, #0x2a] -> faults! */
			0xfa5ec0a2u, /* ccmp x5, x30, #2, gt */
			0x2b051c29u, /* adds w9, w1, w5, lsl #7 */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[19] = UINT64_C(0x80000000a2ec0000);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value && ref->context.nzcv == jit->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 5. Page-crossing faulting 16-byte LDR Q must not clobber dirty pre-fault vector state. */
	{
		const uint32_t prog[] = {
			0x10007274u, /* adr x20, #0xe4c -> 0x40e4c */
			0x2e042085u, /* ext v5.8b, v4.8b, v4.8b, #4 */
			0x3dc06e85u, /* ldr q5, [x20, #0x1b0] -> 0x40ffc crosses into unmapped 0x41000 */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.v[4] = (c64_vector128){UINT64_C(0x706c0253a0eef4fa), UINT64_C(0x123456789abcdef0)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value);
		C64_CHECK(ref->context.v[5].lo == jit->context.v[5].lo &&
					ref->context.v[5].hi == jit->context.v[5].hi);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 6. Zicond CZERO_EQZ pattern on AND feeding TBZ must not omit AND over an omitted EXTEND. */
	{
		const uint32_t prog[] = {
			0x937ffc46u, /* asr x6, x2, #63 */
			0x4e619427u, /* sub v7.4s, v1.4s, v1.4s */
			0x1e60c004u, /* fabs d4, d0 */
			0x36580066u, /* tbz w6, #11, +12 */
			0xd2800023u, /* mov x3, #1 */
			0xd4000001u, /* svc #0 */
			0xd2800043u, /* mov x3, #2 */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[2] = UINT64_C(0x8000000000000000);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
		C64_CHECK(ref->context.x[3] == jit->context.x[3] && jit->context.x[3] == 1);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 7. Self-loop with faulting load before SUBS must preserve previous-iteration NZCV. */
	{
		const uint32_t prog[] = {
			0xd28000c7u, /* mov x7, #6 */
			0x5ac00953u, /* rev16 w19, w10 */
			0xa8c61c04u, /* ldp x4, x7, [x0], #0x60 */
			0xf10004e7u, /* subs x7, x7, #1 */
			0x54ffffa1u, /* b.ne -12 (self-loop to 0x40004) */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		const uint64_t data = 0x50000;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{data}, {4096}}, 3) == C64_OK);
		uint64_t fill[512];
		for (unsigned i = 0; i < 512; ++i)
			fill[i] = UINT64_C(0x8000000000000005) + i;
		C64_REQUIRE(c64_vm_write(ref->vm, data, fill, sizeof(fill), nullptr) == C64_OK);
		ref->context.x[0] = data;
		ref->context.nzcv = 0x20000000u;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 512});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 512});
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value && ref->context.nzcv == jit->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 8. Self-loop Pass-2 alignment guard exit must flush modified non-core capsule regs. */
	{
		const uint32_t prog[] = {
			0xd28000a7u, /* mov x7, #5 */
			0xb80167e2u, /* str w2, [sp], #0x16 (alternates 4-byte aligned / unaligned) */
			0x0ea49ca2u, /* mul v2.2s, v5.2s, v4.2s */
			0xf0005721u, /* adrp x1, ... */
			0xf10004e7u, /* subs x7, x7, #1 (x7 is non-core capsule reg) */
			0x54ffff81u, /* b.ne -16 (self-loop to 0x40004) */
			0xd4000001u, /* svc #0 */
		};
		const c64_va_mode modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			const uint64_t data = 0x50000;
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{data}, {8192}}, 3) == C64_OK);
			ref->context.sp = data + 0x1800;
			ref->context.x[2] = 0x12345678u;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 256});
			C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
			C64_CHECK(ref->context.sp == jit->context.sp && jit->context.sp == data + 0x186e);
			C64_CHECK(ref->context.x[7] == jit->context.x[7] && jit->context.x[7] == 0);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 9. Page-crossing faulting LD4/LD3 (48-64B vlseg) must record full segment size in deopt. */
	{
		const uint32_t prog[] = {
			0x4c400000u, /* ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0] (64B at page_end - 32) */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		const uint64_t data = 0x56000;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{data}, {4096}}, 3) == C64_OK);
		ref->context.x[0] = data + 4096u - 32u; /* crosses into unmapped page at +32 (> 16!) */
		for (unsigned r = 0; r < 4; ++r)
			ref->context.v[r] = (c64_vector128){UINT64_C(0x1111222233334444) + r,
												UINT64_C(0x5555666677778888) + r};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value &&
					r0.fault.address.value == j0.fault.address.value &&
					j0.fault.address.value == data + 4096u);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, 4 * sizeof(ref->context.v[0])));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 10. Scalar FP -> RVV FP fflags serialization (guards SpacemiT X100 FCVT/FMAX->VFCVT hazard). */
	{
		const uint32_t prog[] = {
			0x4ee1cca3u, /* fmls v3.2d, v5.2d, v1.2d */
			0x1e630106u, /* ucvtf d6, w8 */
			0x0ea1b862u, /* fcvtzs v2.2s, v3.2s (lane 1 = -qNaN -> must bail & set IOC, v2 = 0) */
			0x6ea12846u, /* sqxtun2 v6.4s, v2.2d */
			0x9e630040u, /* ucvtf d0, x2 */
			0x2ea1b826u, /* fcvtzu v6.2s, v1.2s (both lanes = -qNaN -> must bail & set IOC, v6 = 0) */
			0x1e626841u, /* fmaxnm d1, d2, d2 */
			0x4ea1b8e0u, /* fcvtzs v0.4s, v7.4s (lane 1 = +qNaN -> must bail & set IOC, v0.s[1] = 0) */
			0xd4000001u, /* svc #0 */
		};
		const c64_va_mode modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			ref->context.x[2] = UINT64_C(0x123456789abcdef1);
			ref->context.x[8] = 0x12345678u;
			ref->context.v[1] = (c64_vector128){UINT64_MAX, 0};
			ref->context.v[2] = (c64_vector128){UINT64_C(0x3ff0000000000000), 0};
			ref->context.v[3] = (c64_vector128){UINT64_C(0xfff0000000000000),
												UINT64_C(0xfff0000000000000)};
			ref->context.v[5] = (c64_vector128){0, 0};
			ref->context.v[7] = (c64_vector128){UINT64_C(0x7ff0000000000000),
												UINT64_C(0x4029000000000000)};
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 64});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 64});
			C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
			C64_CHECK(ref->context.fpsr == jit->context.fpsr);
			C64_CHECK(!memcmp(&ref->context.v[0], &jit->context.v[0], sizeof(c64_vector128)));
			C64_CHECK(!memcmp(&ref->context.v[2], &jit->context.v[2], sizeof(c64_vector128)));
			C64_CHECK(!memcmp(&ref->context.v[6], &jit->context.v[6], sizeof(c64_vector128)));
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 11. Direct-VA scalar fault with dirty e64 vector reg must flush via vsetivli e8 + vse8.v. */
	{
		const uint32_t prog[] = {
			0x6f00e405u, /* movi v5.2d, #0 (leaves v5 dirty with e64 vtype) */
			0xf94000a0u, /* ldr x0, [x5] (unmapped -> SIGSEGV -> point->slow -> rv_vector_cold_store) */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[5] = 0x1100de33u; /* unmapped unaligned address inside 32 GiB Direct-VA */
		ref->context.v[5] = (c64_vector128){UINT64_C(0x1122334455667788),
											UINT64_C(0x99aabbccddeeff00)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == C64_EXIT_FAULT && j0.kind == C64_EXIT_FAULT);
		C64_CHECK(r0.pc.value == j0.pc.value &&
					r0.fault.address.value == j0.fault.address.value);
		C64_CHECK(!memcmp(&ref->context.v[5], &jit->context.v[5], sizeof(c64_vector128)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	high_va_vector_memory(false);
	high_va_vector_memory(true);
	/* 12. Diamond branch must not skip an SSA import consumed by a fused CMP+B.cond at join. */
	{
		const uint32_t prog[] = {
			0x36100069u, /* 0x40000: tbz w9, #2, +12 (0x4000c) */
			0x7100211fu, /* 0x40004: cmp w8, #8 (first import of w8 inside skipped region) */
			0x540000c3u, /* 0x40008: b.cc +24 (0x40020) */
			0x71001d1fu, /* 0x4000c: cmp w8, #7 (fused into next b.cc via side_flag) */
			0x54000063u, /* 0x40010: b.cc +12 (0x4001c) */
			0xd2800020u, /* 0x40014: mov x0, #1 */
			0xd4000001u, /* 0x40018: svc #0 */
			0xd2800040u, /* 0x4001c: mov x0, #2 */
			0xd4000001u, /* 0x40020: svc #0 */
		};
		const c64_va_mode modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->context.x[8] = 9;
			ref->context.x[9] = 0; /* bit 2 clear -> takes diamond branch over 0x40004..0x40008 */
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){false, 0});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(r0.kind == j0.kind && r0.pc.value == j0.pc.value);
			C64_CHECK(ref->context.x[0] == 1 && jit->context.x[0] == 1);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 13. 32-bit pair LDXP reservation must not falsely match 64-bit single STXR. */
	{
		const uint32_t prog[] = {
			0x887f0801u, /* ldxp w1, w2, [x0] (pair reservation: 8 bytes = 2x32b) */
			0xc8037c04u, /* stxr w3, x4, [x0] (single 64-bit store-exclusive -> must fail: w3=1) */
			0xd4200000u, /* brk #0 */
		};
		const c64_va_mode modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			c64_guest_range dr = {{0x50000}, {C64_PAGE_SIZE}};
			C64_REQUIRE(c64_vm_map(ref->vm, dr, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			uint64_t init_mem = UINT64_C(0x1122334455667788);
			c64_fault flt = {0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, &init_mem, sizeof(init_mem), &flt) == C64_OK);
			ref->context.x[0] = 0x50000;
			ref->context.x[4] = UINT64_C(0xdeadbeefcafebabe);
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
			C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
			C64_CHECK(ref->context.x[3] == 1 && jit->context.x[3] == 1);
			uint64_t rmem = 0, jmem = 0;
			C64_REQUIRE(c64_vm_read(ref->vm, 0x50000, &rmem, sizeof(rmem), &flt) == C64_OK);
			C64_REQUIRE(c64_vm_read(jit->vm, 0x50000, &jmem, sizeof(jmem), &flt) == C64_OK);
			C64_CHECK(rmem == init_mem && jmem == init_mem);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 14. Open-budget Direct-VA RVV self-loop with scalar-in-SIMD LANE_UCVTF must not pin V1. */
	{
		const uint32_t prog[] = {
			0xd28000c7u, /* mov x7, #6 */
			0x7e61d821u, /* ucvtf d1, d1 (C64_H_LANE_UCVTF: scalar FP, bit30=1 -> length=16!) */
			0x3dc00002u, /* ldr q2, [x0] (128-bit vector load -> triggers rv_plan_vector_loop) */
			0xf10004e7u, /* subs x7, x7, #1 */
			0x54ffffa1u, /* b.ne -12 (loop to ucvtf) */
			0xd4200000u, /* brk #0 */
		};
		const c64_va_mode modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			c64_guest_range dr = {{0x50000}, {C64_PAGE_SIZE}};
			C64_REQUIRE(c64_vm_map(ref->vm, dr, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			ref->context.x[0] = 0x50000;
			ref->context.v[1] = (c64_vector128){UINT64_C(0x7312ae40a3a98663),
												UINT64_C(0x5b105903edd333f1)};
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = modes[m];
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
			C64_CHECK(!memcmp(&ref->context.v[1], &jit->context.v[1], sizeof(c64_vector128)));
			C64_CHECK(jit->context.v[1].hi == 0);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 15. Threaded sub-word SWPB/SWPH with non-zero upper bits in Rs must not corrupt neighbors. */
	{
		const uint32_t prog[] = {
			0x38a18002u, /* swpab w1, w2, [x0] (1-byte swap at offset 0) */
			0x78a18064u, /* swpah w1, w4, [x3] (2-byte swap at offset 4) */
			0xd4200000u, /* brk #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		c64_guest_range dr = {{0x50000}, {C64_PAGE_SIZE}};
		C64_REQUIRE(c64_vm_map(ref->vm, dr, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		uint64_t init_mem = UINT64_C(0x1122334455667788);
		c64_fault flt = {0};
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, &init_mem, sizeof(init_mem), &flt) == C64_OK);
		ref->context.x[0] = 0x50000;
		ref->context.x[3] = 0x50004;
		ref->context.x[1] = UINT64_C(0x00050caa); /* non-zero upper bits above byte/half */
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.x[2] == 0x88u && jit->context.x[2] == 0x88u);
		C64_CHECK(ref->context.x[4] == 0x3344u && jit->context.x[4] == 0x3344u);
		uint64_t rmem = 0, jmem = 0;
		C64_REQUIRE(c64_vm_read(ref->vm, 0x50000, &rmem, sizeof(rmem), &flt) == C64_OK);
		C64_REQUIRE(c64_vm_read(jit->vm, 0x50000, &jmem, sizeof(jmem), &flt) == C64_OK);
		C64_CHECK(rmem == UINT64_C(0x11220caa556677aa) && jmem == rmem);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 16. DC CVAU/CVAC/CIVAC and IC IVAU must probe memory under FAST_STORES/open-budget. */
	{
		const uint32_t ops[4] = {
			0xd50b7b20u, /* dc cvau, x0 */
			0xd50b7a20u, /* dc cvac, x0 */
			0xd50b7e20u, /* dc civac, x0 */
			0xd50b7520u, /* ic ivau, x0 */
		};
		const c64_va_mode modes[3] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
		for (unsigned o = 0; o < 4; ++o) {
			const uint32_t prog[] = {
				ops[o],
				0xd4200000u, /* brk #0 */
			};
			for (unsigned m = 0; m < 3; ++m) {
				for (unsigned mapped = 0; mapped < 2; ++mapped) {
					c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
					C64_REQUIRE(ref);
					c64_guest_range dr = {{0x50000}, {C64_PAGE_SIZE}};
					C64_REQUIRE(c64_vm_map(ref->vm, dr, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
					ref->context.x[0] = mapped ? 0x50040u : 0xdead0a00u;
					C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
					c64_run_config cfg = c64_run_config_default();
					cfg.pretranslate = C64_PRETRANSLATE_OFF;
					cfg.va_mode = modes[m];
					cfg.engine = C64_ENGINE_JIT;
					C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
					__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
					c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
					c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(r0.kind == (mapped ? C64_EXIT_BREAKPOINT : C64_EXIT_FAULT));
					C64_CHECK(j0.kind == r0.kind && j0.pc.value == r0.pc.value);
					if (!mapped)
						C64_CHECK(j0.fault.address.value == r0.fault.address.value &&
								j0.fault.kind == r0.fault.kind);
					c64_engine_destroy(ref);
					c64_engine_destroy(jit);
				}
			}
		}
	}
	/* 17. Vector self-loop with incoming NZCV flag check must preserve pinned RVV state. */
	{
		const uint32_t prog[] = {
			0xd28000a7u, /* mov x7, #5 */
			0x0e602805u, /* saddlp v5.2s, v0.4h */
			0x54000066u, /* b.vs +12 */
			0x6ea67c21u, /* uaba v1.4s, v1.4s, v6.4s */
			0xd10004e7u, /* sub x7, x7, #1 */
			0xb5ffff87u, /* cbnz x7, -16 (loop to saddlp) */
			0xd4200000u, /* brk #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.nzcv = 0x60000000u;
		ref->context.v[0] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
		ref->context.v[1] = (c64_vector128){UINT64_C(0x725910e6dff19bfc), UINT64_C(0xc08522a5f0179e89)};
		ref->context.v[6] = (c64_vector128){UINT64_C(0x725910e6dff19bfc), UINT64_C(0x151e49c9f0179e89)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 256});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(!memcmp(&ref->context.v[1], &jit->context.v[1], sizeof(c64_vector128)));
		C64_CHECK(!memcmp(&ref->context.v[5], &jit->context.v[5], sizeof(c64_vector128)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 18. Unaligned LDAR/LDARH/STLRH under FAST_STORES must match strict alignment faults. */
	{
		const uint32_t ops[3] = {
			0xc8dffc01u, /* ldar x1, [x0] */
			0x48dffc01u, /* ldarh w1, [x0] */
			0x489ffc01u, /* stlrh w1, [x0] */
		};
		for (unsigned o = 0; o < 3; ++o) {
			const uint32_t prog[] = {ops[o], 0xd4200000u};
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			c64_guest_range dr = {{0x50000}, {C64_PAGE_SIZE}};
			C64_REQUIRE(c64_vm_map(ref->vm, dr, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			ref->context.x[0] = 0x50021u;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = C64_VA_AUTO;
			cfg.engine = C64_ENGINE_JIT;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 16});
			C64_CHECK(r0.kind == C64_EXIT_FAULT && r0.fault.kind == C64_FAULT_ALIGNMENT);
			C64_CHECK(j0.kind == r0.kind && j0.fault.kind == r0.fault.kind &&
					j0.fault.address.value == r0.fault.address.value);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 19. Fast-FP vector FRECPE/FRECPS/FRSQRTE/FRSQRTS and exact QSHL_IMM RVV lowering. */
	{
		const uint32_t prog[] = {
			0x4e21fc02u, /* frecps v2.4s, v0.4s, v1.4s */
			0x4ea1fc03u, /* frsqrts v3.4s, v0.4s, v1.4s */
			0x4ea1d804u, /* frecpe v4.4s, v0.4s */
			0x6ea1d805u, /* frsqrte v5.4s, v0.4s */
			0x4e24fc06u, /* frecps v6.4s, v0.4s, v4.4s */
			0x6e26dc84u, /* fmul v4.4s, v4.4s, v6.4s (refined 1/x) */
			0x4f0c7407u, /* sqshl v7.16b, v0.16b, #4 */
			0xd4200000u, /* brk #0 */
		};
		/* Lanes: 4.0f, 0.0f, +inf, -2.5f in v0; 0.25f, +inf, 0.0f, 2.0f in v1 */
		const float f0[4] = {4.0f, 0.0f, 1.0f / 0.0f, -2.5f};
		const float f1[4] = {0.25f, 1.0f / 0.0f, 0.0f, 2.0f};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		memcpy(&ref->context.v[0], f0, sizeof(f0));
		memcpy(&ref->context.v[1], f1, sizeof(f1));
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		cfg.desktop = true;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 32});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		/* FRECPS and FRSQRTS must be bit-exact including 0*inf -> 2.0/1.5. */
		C64_CHECK(!memcmp(&ref->context.v[2], &jit->context.v[2], sizeof(c64_vector128)));
		C64_CHECK(!memcmp(&ref->context.v[3], &jit->context.v[3], sizeof(c64_vector128)));
		/* Refined 1/x in v4 and rsqrt est in v5 match special lanes & tight accuracy. */
		float j4[4], r4[4], j5[4];
		memcpy(j4, &jit->context.v[4], sizeof(j4));
		memcpy(r4, &ref->context.v[4], sizeof(r4));
		memcpy(j5, &jit->context.v[5], sizeof(j5));
		C64_CHECK(j4[0] > 0.24999f && j4[0] < 0.25001f);
		C64_CHECK(j4[3] < -0.39999f && j4[3] > -0.40001f);
		C64_CHECK(memcmp(&j4[1], &r4[1], sizeof(float)) == 0);
		C64_CHECK(memcmp(&j4[2], &r4[2], sizeof(float)) == 0);
		C64_CHECK(j5[0] > 0.499f && j5[0] < 0.501f);
		C64_CHECK(j5[3] != j5[3]); /* negative -> NaN */
		C64_CHECK(!memcmp(&ref->context.v[7], &jit->context.v[7], sizeof(c64_vector128)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 20. Wave 8: FMLA_ELEM broadcast cache, LDP load_tmp[2], aligned/unaligned Q guard,
		grouped SMMLA, and SDOT_ELEM broadcast cache match interpreter bit-for-bit. */
	{
		const uint32_t prog[] = {
			0xad40741cu, /* ldp q28, q29, [x0] */
			0x3cc10438u, /* ldr q24, [x1], #16 */
			0x4f981380u, /* fmla v0.4s, v28.4s, v24.s[0] */
			0x4f9813a1u, /* fmla v1.4s, v29.4s, v24.s[0] */
			0x4fb81382u, /* fmla v2.4s, v28.4s, v24.s[1] */
			0x4fb813a3u, /* fmla v3.4s, v29.4s, v24.s[1] */
			0x91008000u, /* add x0, x0, #32 */
			0xf1000442u, /* subs x2, x2, #1 */
			0x54ffff01u, /* b.ne -32 (loop top) */
			0x4e9da784u, /* smmla v4.4s, v28.16b, v29.16b */
			0x4f98e385u, /* sdot v5.4s, v28.16b, v24.4b[0] */
			0x4f98e3a6u, /* sdot v6.4s, v29.16b, v24.4b[0] */
			0xd4200000u, /* brk #0 */
		};
		for (unsigned mis = 0; mis < 4; ++mis) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x80000}, {0x2000}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			uint8_t buf_a[256] = {0}, buf_b[128] = {0};
			for (unsigned k = 0; k < 32; ++k) {
				float fa = (float)((int)k - 15) * 0.25f;
				memcpy(buf_a + mis + k * 4, &fa, 4);
			}
			for (unsigned k = 0; k < 16; ++k) {
				float fb = (float)((int)(k % 7) - 3) * 0.5f;
				memcpy(buf_b + mis + k * 4, &fb, 4);
			}
			c64_fault fault = {0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x80000, buf_a, sizeof(buf_a), &fault) == C64_OK);
			C64_REQUIRE(c64_vm_write(ref->vm, 0x80800, buf_b, sizeof(buf_b), &fault) == C64_OK);
			ref->context.x[0] = 0x80000u + mis;
			ref->context.x[1] = 0x80800u + mis;
			ref->context.x[2] = 4;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = C64_VA_AUTO;
			cfg.engine = C64_ENGINE_JIT;
			cfg.desktop = true;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 128});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 128});
			C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
			for (unsigned q = 0; q <= 6; ++q)
				C64_CHECK(!memcmp(&ref->context.v[q], &jit->context.v[q], sizeof(c64_vector128)));
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 21. Wave 9: negative-offset LDP + stride_reg align guard, rn==rm VFADDP,
		direct RVV FADDP_SCALAR/INS_ELEMENT/D_TO_X/S_TO_W, grouped SDOT, and
		FCMP+B.cc fusion (ordered & NaN). */
	{
		const uint32_t prog[] = {
			0xad7f0801u, /* ldp q1, q2, [x0, #-32] */
			0x4ea2d421u, /* fsub v1.4s, v1.4s, v2.4s */
			0x6e21dc21u, /* fmul v1.4s, v1.4s, v1.4s */
			0x6e21d421u, /* faddp v1.4s, v1.4s, v1.4s */
			0x7e30d821u, /* faddp s1, v1.2s */
			0x1e212800u, /* fadd s0, s0, s1 */
			0x8b030000u, /* add x0, x0, x3 */
			0xf1000484u, /* subs x4, x4, #1 */
			0x54ffff01u, /* b.ne -32 */
			0x6e180462u, /* mov v2.d[1], v3.d[0] */
			0x9e660045u, /* fmov x5, d2 */
			0x1e260006u, /* fmov w6, s0 */
			0x4e829446u, /* sdot v6.4s, v2.16b, v2.16b */
			0x4e839447u, /* sdot v7.4s, v2.16b, v3.16b */
			0x1e292908u, /* fadd s8, s8, s9 */
			0x1e2a2100u, /* fcmp s8, s10 */
			0x54ffffcdu, /* b.le -8 */
			0x1e2b2100u, /* fcmp s8, s11 (s11 = NaN) */
			0x5400004cu, /* b.gt +8 */
			0x910004e7u, /* add x7, x7, #1 */
			0xd4200000u, /* brk #0 */
		};
		for (unsigned mis = 0; mis < 4; ++mis) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x80000}, {0x2000}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			uint8_t buf[256] = {0};
			for (unsigned k = 0; k < 48; ++k) {
				float fv = (float)((int)(k % 11) - 5) * 0.5f;
				memcpy(buf + mis + k * 4, &fv, 4);
			}
			c64_fault fault = {0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x80000, buf, sizeof(buf), &fault) == C64_OK);
			ref->context.x[0] = 0x80020u + mis;
			ref->context.x[3] = 32;
			ref->context.x[4] = 4;
			ref->context.x[7] = 0;
			ref->context.v[3] = (c64_vector128){UINT64_C(0x0102030405060708), UINT64_C(0x1112131415161718)};
			float one = 1.0f, lim = 3.5f, qnan = 0.0f / 0.0f;
			memcpy(&ref->context.v[9], &one, 4);
			memcpy(&ref->context.v[10], &lim, 4);
			memcpy(&ref->context.v[11], &qnan, 4);
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = C64_VA_AUTO;
			cfg.engine = C64_ENGINE_JIT;
			cfg.desktop = true;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 256});
			C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
			C64_CHECK(ref->context.x[5] == jit->context.x[5]);
			C64_CHECK(ref->context.x[6] == jit->context.x[6]);
			C64_CHECK(ref->context.x[7] == 1 && jit->context.x[7] == 1);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv);
			for (unsigned q = 0; q <= 8; ++q)
				C64_CHECK(!memcmp(&ref->context.v[q], &jit->context.v[q], sizeof(c64_vector128)));
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 22. Wave 9E/9F/10: direct-store INS_ELEMENT (incl. self-insert), DUP_SCALAR
		vfmv.f.s into f_reg, get_scalar_fp vfmv.f.s from VRF, deferred side-exit
		flags across inline SIMD ops, and vector_prefix pre_step subs loop. */
	{
		const uint32_t prog[] = {
			0xd2800001u, /* mov x1, #0 */
			0xeb05003fu, /* cmp x1, x5 */
			0x54000202u, /* b.cs +64 (done1) */
			0x91000421u, /* add x1, x1, #1 */
			0xbc627800u, /* ldr s0, [x0, x2, lsl #2] */
			0xbc637801u, /* ldr s1, [x0, x3, lsl #2] */
			0x6e0c0420u, /* mov v0.s[1], v1.s[0] */
			0x6e140400u, /* mov v0.s[2], v0.s[0] */
			0x6e1c0420u, /* mov v0.s[3], v1.s[0] */
			0x6e20dc02u, /* fmul v2.4s, v0.4s, v0.4s */
			0x5e0c0444u, /* mov s4, v2.s[1] */
			0x5e140445u, /* mov s5, v2.s[2] */
			0x5e1c0446u, /* mov s6, v2.s[3] */
			0x1e242847u, /* fadd s7, s2, s4 */
			0x1e2528e7u, /* fadd s7, s7, s5 */
			0x1e2628e7u, /* fadd s7, s7, s6 */
			0x1e2820e0u, /* fcmp s7, s8 */
			0x54fffe0du, /* b.le -64 (loop1) */
			0x71000484u, /* subs w4, w4, #1 */
			0x3ce26803u, /* ldr q3, [x0, x2] */
			0x4e22d463u, /* fadd v3.4s, v3.4s, v2.4s */
			0x54ffffa1u, /* b.ne -12 (done1) */
			0xd4200000u, /* brk #0 */
		};
		for (unsigned mode = 0; mode < 2; ++mode) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x80000}, {0x2000}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			float data[16] = {1.5f, -2.25f, 3.0f, 0.5f, 4.0f, -1.0f, 2.5f, 0.75f};
			c64_fault fault = {0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x80000, data, sizeof(data), &fault) == C64_OK);
			ref->context.x[0] = 0x80000u;
			ref->context.x[2] = mode ? 1 : 0;
			ref->context.x[3] = 2;
			ref->context.x[4] = 3;
			ref->context.x[5] = 4;
			float lim = mode ? 100.0f : 5.0f; /* mode 1 exits via side-exit b.cs */
			memcpy(&ref->context.v[8], &lim, 4);
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = C64_VA_AUTO;
			cfg.engine = C64_ENGINE_JIT;
			cfg.desktop = true;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 256});
			C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
			C64_CHECK(ref->context.x[1] == jit->context.x[1]);
			C64_CHECK(ref->context.x[4] == jit->context.x[4]);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv);
			for (unsigned q = 0; q <= 8; ++q)
				C64_CHECK(!memcmp(&ref->context.v[q], &jit->context.v[q], sizeof(c64_vector128)));
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* 23. Wave 11: FCMP+B.cc side-exit fusion across Direct-VA SIMD loads
		(including exact NZCV materialization on side-exit and load fault) and
		ADDS carry fusion (CSET/CSEL/B.CS in 64-bit and 32-bit). */
	{
		const uint32_t prog[] = {
			0xbd400002u, /* ldr s2, [x0] */
			0x1e292040u, /* fcmp s2, s9 */
			0x5400028bu, /* b.lt +80 (side_f) */
			0xbd400403u, /* ldr s3, [x0, #4] */
			0x1e292060u, /* fcmp s3, s9 */
			0x5400022bu, /* b.lt +68 (side_f) */
			0x1e202040u, /* fcmp s2, s0 */
			0x540001ecu, /* b.gt +60 (side_f) */
			0x91002000u, /* add x0, x0, #8 */
			0xf1000421u, /* subs x1, x1, #1 */
			0x54fffec1u, /* b.ne -40 (loop_f) */
			0xab030042u, /* adds x2, x2, x3 */
			0x9a9f37e4u, /* cset x4, cs */
			0x9a9f27e5u, /* cset x5, cc */
			0x2b0700c6u, /* adds w6, w6, w7 */
			0x1a8a2128u, /* csel w8, w9, w10, cs */
			0xb100056bu, /* adds x11, x11, #1 */
			0x54000062u, /* b.cs +12 (carry_hit) */
			0xd280022cu, /* mov x12, #0x11 */
			0x14000004u, /* b +16 (done) */
			0xd280044cu, /* mov x12, #0x22 */
			0x14000002u, /* b +8 (done) */
			0xd280066cu, /* mov x12, #0x33 */
			0xd4200000u, /* brk #0 */
		};
		for (unsigned mode = 0; mode < 4; ++mode) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x80000}, {0x1000}},
									C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
			float pts[8] = {1.0f, 2.0f, 3.0f, mode == 2 ? -5.0f : 4.0f, 2.0f, 3.0f, 1.0f, 2.0f};
			c64_fault fault = {0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x80000, pts, sizeof(pts), &fault) == C64_OK);
			if (mode == 3) {
				/* Put s2 at last 4 bytes of mapped page so ldr s3, [x0, #4] faults! */
				float edge = 2.0f;
				C64_REQUIRE(c64_vm_write(ref->vm, 0x80ffc, &edge, 4, &fault) == C64_OK);
				ref->context.x[0] = 0x80ffcu;
			} else {
				ref->context.x[0] = 0x80000u;
			}
			ref->context.x[1] = 3;
			ref->context.x[2] = mode == 1 ? UINT64_C(0xffffffffffffff00) : 100u;
			ref->context.x[3] = mode == 1 ? 0x200u : 50u;
			ref->context.x[6] = mode == 1 ? UINT64_C(0x12340000fffffffe) : UINT64_C(0xabcd000000000005);
			ref->context.x[7] = mode == 1 ? UINT64_C(0x5678000000000005) : UINT64_C(0xef01000000000003);
			ref->context.x[9] = 0x1111u;
			ref->context.x[10] = 0x2222u;
			ref->context.x[11] = mode == 1 ? UINT64_MAX : 7u;
			float lo = 0.0f, hi = 10.0f;
			memcpy(&ref->context.v[9], &lo, 4);
			memcpy(&ref->context.v[0], &hi, 4);
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			c64_run_config cfg = c64_run_config_default();
			cfg.pretranslate = C64_PRETRANSLATE_OFF;
			cfg.va_mode = C64_VA_AUTO;
			cfg.engine = C64_ENGINE_JIT;
			cfg.desktop = true;
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 256});
			c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 256});
			C64_CHECK(r0.kind == j0.kind);
			C64_CHECK(ref->context.pc.value == jit->context.pc.value);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv);
			for (unsigned r = 0; r <= 12; ++r)
				C64_CHECK(ref->context.x[r] == jit->context.x[r]);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
}
