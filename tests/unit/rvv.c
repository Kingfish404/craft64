#include "test.h"
#include "../oracle/oracle.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "bridge/thunk/host_thunk.h"
#include "core/host/linux/host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void catalogue(void) {
	c64_test_begin("all 73 Q arithmetic arrangements and aliases emit admitted RVV words");
	FILE *file = fopen("tests/oracle/corpus.tsv", "r");
	C64_REQUIRE(file);
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000},
							.generation = 1,
							.mapping_epoch = 1,
							.abi = C64_NATIVE_ABI,
							.flags = C64_RVV | C64_CHAIN,
							.count = 1}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	oracle_case sample;
	unsigned arrangements = 0, aliases = 0, memory = 0, masks = 0, hash_forms = 0;
	while (oracle_next(file, nullptr, &sample) > 0) {
		bool qmem = (!strncmp(sample.name, "vmem.", 5) && strstr(sample.name, ".q.")) ||
					(!strncmp(sample.name, "struct.", 7) &&
					(strstr(sample.name, ".whole.") || strstr(sample.name, ".two.") ||
						strstr(sample.name, ".three.") || strstr(sample.name, ".four.")));
		bool mask = !strncmp(sample.name, "mask.", 5);
		bool hash_form = !strncmp(sample.name, "app.uzp", 7) || !strncmp(sample.name, "app.xtn.", 8) ||
						!strncmp(sample.name, "app.umlal", 9);
		if (!hash_form && !qmem && !mask && strncmp(sample.name, "q.", 2))
			continue;
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned count;
		r.key.source[0] = sample.words[0];
		bool emitted =
			c64_jit_compile(&r, &a, edges, &count) == C64_OK && c64_artifact_validate(&a) == C64_OK;
		bool vector = false;
		for (unsigned i = 0; emitted && i < a.word_count; ++i)
			vector |= qmem ? ((a.words[i] & 127) == RV_FLOAD || (a.words[i] & 127) == RV_FSTORE)
							: ((a.words[i] & 127) == RV_VECTOR && ((a.words[i] >> 12) & 7) != 7);
		c64_test_check(emitted && vector, sample.name, __FILE__, __LINE__);
		if (hash_form)
			++hash_forms;
		else if (qmem)
			++memory;
		else if (mask)
			++masks;
		else if (strstr(sample.name, ".alias"))
			++aliases;
		else
			++arrangements;
	}
	fclose(file);
	C64_CHECK(arrangements == 73 && aliases == 73 && memory == 40 && masks == 12 && hash_forms == 10);
	printf("RVV lowering: %u/73 arrangements, %u alias cases, %u/40 Q memory forms, %u/12 immediate masks\n",
			arrangements, aliases, memory, masks);
}
static void dirty_fault(unsigned bytes) {
	c64_test_begin("32 dirty Q registers, SEW transition and a guard-page scalar SIGSEGV");
	uint32_t words[34];
	for (unsigned q = 0; q < 32; ++q)
		words[q] = 0x4e208400 | q | q << 5 | q << 16;
	words[32] = 0x6e60bbff; /* NEG V31.8H,V31.8H */
	words[33] = 0xf9400265; /* LDR X5,[X19] */
	c64_engine *ref = c64_test_chain_program(0x40000, words, 34), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[19] = 0x52000;
	ref->context.x[5] = 0x12345;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 0) == C64_OK);
	for (unsigned q = 0; q < 32; ++q)
		ref->context.v[q] =
			(c64_vector128){UINT64_C(0xb16eab1703ff7d43) + q, UINT64_C(0x7f00a5fef1518100) - q};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_frozen r;
	C64_REQUIRE(c64_jit_freeze(jit, jit->context.pc, &r) == C64_OK && r.key.count == 34);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 35});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, 35});
	C64_CHECK(first.kind == C64_EXIT_FAULT && actual.kind == C64_EXIT_FAULT && actual.instructions == 33 &&
				actual.pc.value == 0x40084 && actual.fault.address.value == 0x52000);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)) &&
				!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(s.vector_configs == 2 && s.direct_faults == 1 && s.native_faults == 1 && !s.fallbacks);
	printf("RVV VLEN=%u dirty-Q probe: direct_faults=%llu, vsetivli=%llu, retired=%llu\n", bytes * 8,
			(unsigned long long)s.direct_faults, (unsigned long long)s.vector_configs,
			(unsigned long long)actual.instructions);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}
static void indexed_record_move(void) {
	c64_test_begin("checked RVV writeback preserves a spilled pointer to the end of a record");
	const uint32_t loop[] = {
		0xa93f7edf, /* stp xzr,xzr,[x22,#-16] */
		0xaa1603e9, /* mov x9,x22 */
		0x3cde8e60, /* ldr q0,[x19,#-24]! */
		0xeb19027f, /* cmp x19,x25 */
		0x3c9e8ec0, /* str q0,[x22,#-24]! */
		0xf9400a6a, /* ldr x10,[x19,#16] */
		0xf81f812a, /* stur x10,[x9,#-8] */
		0xa9007e7f, /* stp xzr,xzr,[x19] */
		0xf9000a7f, /* str xzr,[x19,#16] */
		0x54fffee1, /* b.ne loop */
	};
	c64_engine *e = c64_test_chain_program(0x40000, loop, C64_COUNT(loop));
	C64_REQUIRE(e);
	e->profile.features |= C64_FEATURE_NEON | C64_FEATURE_FP;
	uint64_t source = 0x52000, dest = source + 128;
	uint64_t records[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{source}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(e->vm, source, records, sizeof(records), nullptr) == C64_OK);
	e->context.x[19] = source + sizeof(records);
	e->context.x[22] = dest + sizeof(records);
	e->context.x[25] = source;
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_PORTABLE;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	c64_report_view v = c64_engine_run(e, (c64_budget){true, 4 * C64_COUNT(loop)});
	C64_CHECK(v.kind == C64_EXIT_LIMIT && e->context.pc.value == 0x40000 + sizeof(loop));
	uint64_t result[C64_COUNT(records)];
	C64_CHECK(c64_vm_read(e->vm, dest, result, sizeof(result), nullptr) == C64_OK &&
				!memcmp(records, result, sizeof(records)));
	c64_engine_destroy(e);
}

static void iter3_lowerings(void) {
	c64_test_begin("FCSEL flag liveness, INS, DUP_SCALAR, widening shifts/muls, LDAR/STLR, TLS, LDR literal");
	const uint32_t prog[] = {
		/* CMP -> FCSEL -> CMP -> FCSEL: first CMP must NOT be marked dead by c64_ir_dead_flags. */
		0x7100001f, /* cmp w0, #0 */
		0x1e62bc20, /* fcsel d0, d1, d2, lt */
		0x7100003f, /* cmp w1, #0 */
		0x1e640c03, /* fcsel d3, d0, d4, eq */
		0x1e6a1c09, /* fcsel d9, d0, d10, ne */
		0x7200005f, /* tst w2, #1 */
		0x1e251cc5, /* fcsel s5, s6, s5, ne */
		0x71000442, /* subs w2, w2, #1 */
		0x4e181c60, /* ins v0.d[1], x3 */
		0x4e141c81, /* ins v1.s[2], w4 */
		0x4e0e1c82, /* ins v2.h[3], w4 */
		0x4e0b1c83, /* ins v3.b[5], w4 */
		0x6e0c6404, /* ins v4.s[1], v0.s[3] */
		0x5e180405, /* dup d5, v0.d[1] */
		0x5e140406, /* dup s6, v0.s[2] */
		0x2f13a407, /* ushll v7.4s, v0.4h, #3 */
		0x4f25a408, /* sshll2 v8.2d, v0.4s, #5 */
		0x2e613809, /* shll v9.4s, v0.4h, #16 */
		0x2e61c00a, /* umull v10.4s, v0.4h, v1.4h */
		0x4ea1c00b, /* smull2 v11.2d, v0.4s, v1.4s */
		0xd503245f, /* bti c */
		0xd51bd045, /* msr tpidr_el0, x5 */
		0xd53bd046, /* mrs x6, tpidr_el0 */
		0x089ffe67, /* stlrb w7, [x19] */
		0x08dffe68, /* ldarb w8, [x19] */
		0x489ffe87, /* stlrh w7, [x20] */
		0x48dffe89, /* ldarh w9, [x20] */
		0x180000aa, /* ldr w10, +20 (0x40080) */
		0x5800008b, /* ldr x11, +16 (0x40080, 8-byte aligned) */
		0x9800006c, /* ldrsw x12, +12 (0x40080) */
		0x14000000, /* b . */
		0xd503201f, /* nop (align literal pool to 8 bytes) */
		0x87654321, /* literal data word 0 (negative 32-bit for ldrsw) */
		0xfedcba98, /* literal data word 1 */
	};
	for (int trial = 0; trial < 4; ++trial) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
		ref->context.x[0] = (trial & 1) ? UINT64_C(0xffffffff) : 2;
		ref->context.x[1] = (trial & 2) ? 0 : 7;
		ref->context.x[2] = (uint64_t)(trial + 1);
		ref->context.x[3] = UINT64_C(0x1122334455667788);
		ref->context.x[4] = UINT64_C(0xaabbccdd);
		ref->context.x[5] = UINT64_C(0x00007fff12345678);
		ref->context.x[7] = UINT64_C(0xdeadbeef);
		ref->context.x[19] = 0x52000;
		ref->context.x[20] = 0x52002;
		ref->context.nzcv = (trial & 1) ? 0 : 0x80000000u; /* opposite initial N flag */
		for (unsigned q = 0; q < 16; ++q)
			ref->context.v[q] =
				(c64_vector128){UINT64_C(0x3ff0000000000000) ^ (q * UINT64_C(0x0123456789abcdef)),
								UINT64_C(0x8000123456789abc) + q * UINT64_C(0x1000100010001)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		cfg.jit_stats = true;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view first = c64_engine_run(ref, (c64_budget){true, 31});
		c64_report_view actual = c64_engine_run(jit, (c64_budget){true, 31});
		C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
		C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.nzcv == jit->context.nzcv &&
					ref->context.tpidr_el0 == jit->context.tpidr_el0);
		c64_jit_stats s = c64_engine_jit_stats(jit);
		C64_CHECK(!s.fallbacks);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void skia_fp_and_2s(void) {
	c64_test_begin("scalar FCVT[NPMA]S/U, FMAX/FMIN/FMAXNM/FMINNM, and .2s vector FP with NaN upper lanes");
	const uint32_t prog[] = {
		0x1e240000, /* fcvtas w0, s0 */
		0x1e640021, /* fcvtas w1, d1 */
		0x9e650022, /* fcvtau x2, d1 */
		0x1e300003, /* fcvtms w3, s0 */
		0x1e280004, /* fcvtps w4, s0 */
		0x1e200005, /* fcvtns w5, s0 */
		0x1e214802, /* fmax s2, s0, s1 */
		0x1e215803, /* fmin s3, s0, s1 */
		0x1e616804, /* fmaxnm d4, d0, d1 */
		0x1e617805, /* fminnm d5, d0, d1 */
		0x0e27d4c6, /* fadd v6.2s, v6.2s, v7.2s */
		0x2e27dcce, /* fmul v14.2s, v6.2s, v7.2s */
		0x2e27fccc, /* fdiv v12.2s, v6.2s, v7.2s */
		0x0e21d908, /* scvtf v8.2s, v8.2s */
		0x0ea1b8c9, /* fcvtzs v9.2s, v6.2s */
		0x0e21c8cd, /* fcvtas v13.2s, v6.2s */
		0x6e21ca0f, /* fcvtau v15.4s, v16.4s */
		0x4e61ca51, /* fcvtas v17.2d, v18.2d */
		0x0f8798ca, /* fmul v10.2s, v6.2s, v7.s[2] */
		0x2e27e4cb, /* fcmgt v11.2s, v6.2s, v7.2s */
		0x14000000, /* b . */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	/* s0 = 3.5f (0x40600000), s1 = -2.5f (0xc0200000), d0 = -0.0, d1 = 4.5 */
	ref->context.v[0] = (c64_vector128){UINT64_C(0x8000000040600000), 0};
	ref->context.v[1] = (c64_vector128){UINT64_C(0x4012000000000000), 0};
	/* v6/v7 have valid finite floats in lanes 0..1 and sNaN/qNaN in upper lanes 2..3! */
	ref->context.v[6] = (c64_vector128){UINT64_C(0x404000003fc00000), UINT64_C(0x7fc000017f800001)};
	ref->context.v[7] = (c64_vector128){UINT64_C(0xc000000040200000), UINT64_C(0x7fc0000240800000)};
	ref->context.v[8] = (c64_vector128){UINT64_C(0xfffffffb0000002a), UINT64_C(0xdeadbeefcafebabe)};
	ref->context.v[16] = (c64_vector128){UINT64_C(0x402000003fc00000), UINT64_C(0x406000003f000000)};
	ref->context.v[18] = (c64_vector128){UINT64_C(0xc004000000000000), UINT64_C(0x3ff8000000000000)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr);
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(!s.fallbacks);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void neon_ldnr_and_fp_ext(void) {
	c64_test_begin("LD2R/LD3R/LD4R, vector FADDP, fixed-point VSCVTF/VUCVTF, scalar FCM*, SHSUB/UHSUB");
	const uint32_t prog[] = {
		0x4d60e960, /* ld4r {v0.4s-v3.4s}, [x11] */
		0x4dffe8a5, /* ld4r {v5.4s-v8.4s}, [x5], #16 */
		0x4d60c569, /* ld2r {v9.8h-v10.8h}, [x11] */
		0x4d40e16b, /* ld3r {v11.16b-v13.16b}, [x11] */
		0x6e21d40e, /* faddp v14.4s, v0.4s, v1.4s */
		0x2e21d40f, /* faddp v15.2s, v0.2s, v1.2s */
		0x6e61d410, /* faddp v16.2d, v0.2d, v1.2d */
		0x4f3ae411, /* scvtf v17.4s, v0.4s, #6 */
		0x6f3ae432, /* ucvtf v18.4s, v1.4s, #6 */
		0x7ea1e413, /* fcmgt s19, s0, s1 */
		0x7e20e434, /* fcmge s20, s1, s0 */
		0x5e20e415, /* fcmeq s21, s0, s0 */
		0x7ea0d816, /* fcmle s22, s0, #0.0 */
		0x5ea0e817, /* fcmlt s23, s0, #0.0 */
		0x4e6a2538, /* shsub v24.8h, v9.8h, v10.8h */
		0x6e6a2539, /* uhsub v25.8h, v9.8h, v10.8h */
		0x14000000, /* b . */
	};
	const uint32_t words[8] = {0x3fc00000u, 0xc0200000u, 0x40400000u, 0x41200000u,
								0x80017fffu, 0x0001ffffu, 0x12345678u, 0x9abcdef0u};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, words, sizeof(words), nullptr) == C64_OK);
	ref->context.x[11] = 0x52000;
	ref->context.x[5] = 0x52000;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(ref->context.x[5] == 0x52010 && jit->context.x[5] == 0x52010);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void coalesce_across_simd_read(void) {
	c64_test_begin("CSE write coalescing does not clobber GPR read by intervening SIMD op");
	const uint32_t prog[] = {
		0x6d400400, /* ldp d0, d1, [x0] */
		0x52a6b009, /* mov w9, #0x35800000 */
		0x6d400c22, /* ldp d2, d3, [x1] */
		0xaa0003e8, /* mov x8, x0 */
		0x0e21d401, /* fadd v1.2s, v0.2s, v1.2s */
		0x0e23d443, /* fadd v3.2s, v2.2s, v3.2s */
		0x2ea0e444, /* fcmgt v4.2s, v2.2s, v0.2s */
		0x2ea3e425, /* fcmgt v5.2s, v1.2s, v3.2s */
		0x2ea41c40, /* bit v0.8b, v2.8b, v4.8b */
		0x2f00e404, /* movi d4, #0x0 */
		0x2ea51c61, /* bit v1.8b, v3.8b, v5.8b */
		0x0e040d23, /* dup v3.2s, w9 */
		0x5e0c0405, /* mov s5, v0.s[1] */
		0x2ea1e402, /* fcmgt v2.2s, v0.2s, v1.2s */
		0x0ea0d421, /* fsub v1.2s, v1.2s, v0.2s */
		0x2e205842, /* mvn v2.8b, v2.8b */
		0x2ea3e423, /* fcmgt v3.2s, v1.2s, v3.2s */
		0x0e0c3c49, /* mov w9, v2.s[1] */
		0x1e26004a, /* fmov w10, s2 */
		0x2f00e402, /* movi d2, #0x0 */
		0x0e231c21, /* and v1.8b, v1.8b, v3.8b */
		0x0a090149, /* and w9, w10, w9 */
		0x7200013f, /* tst w9, #0x1 */
		0x1e200c80, /* fcsel s0, s4, s0, eq */
		0x1e250c83, /* fcsel s3, s4, s5, eq */
		0x1e610c41, /* fcsel d1, d2, d1, eq */
		0xbd000000, /* str s0, [x0] */
		0x12000120, /* and w0, w9, #0x1 */
		0xbd000503, /* str s3, [x8, #4] */
		0xfd000501, /* str d1, [x8, #8] */
		0x14000000, /* b . */
	};
	const float rects[8] = {10.0f, 20.0f, 100.0f, 200.0f, 30.0f, 40.0f, 50.0f, 60.0f};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, rects, sizeof(rects), nullptr) == C64_OK);
	ref->context.x[0] = 0x52000;
	ref->context.x[1] = 0x52010;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(ref->context.x[0] == 1 && jit->context.x[0] == 1);
	uint8_t want[16], got[16];
	C64_REQUIRE(c64_vm_read(ref->vm, 0x52000, want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52000, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(want, got, sizeof(want)));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void phase2_hot_lowerings(void) {
	c64_test_begin("Phase 2 RVV/scalar hot lowerings (LDST, LD1_LANE, ADC/SBC, narrowing, widening, permutes, USHL, FP)");
	const uint32_t prog[] = {
		0xf8800000, /* prfum pldl1keep, [x0] */
		0xab010022, /* adds x2, x1, x1 */
		0x9a020023, /* adc x3, x1, x2 */
		0xba020064, /* adcs x4, x3, x2 */
		0xfa010085, /* sbcs x5, x4, x1 */
		0xda0300a6, /* sbc x6, x5, x3 */
		0x3a020027, /* adcs w7, w1, w2 */
		0x7a0300e8, /* sbcs w8, w7, w3 */
		0x4cdf0000, /* ld4 {v0.16b-v3.16b}, [x0], #64 */
		0x4c9f0140, /* st4 {v0.16b-v3.16b}, [x10], #64 */
		0x4c404404, /* ld3 {v4.8h-v6.8h}, [x0] */
		0x4c9f4544, /* st3 {v4.8h-v6.8h}, [x10], #48 */
		0x0c408807, /* ld2 {v7.2s-v8.2s}, [x0] */
		0x0c9f8947, /* st2 {v7.2s-v8.2s}, [x10], #16 */
		0x4ddf8009, /* ld1 {v9.s}[2], [x0], #4 */
		0x4d9f8149, /* st1 {v9.s}[2], [x10], #4 */
		0x0d607810, /* ld4 {v16.h-v19.h}[3], [x0] */
		0x0dbf7950, /* st4 {v16.h-v19.h}[3], [x10], #8 */
		0x0c40a00a, /* ld1 {v10.8b-v11.8b}, [x0] */
		0x0c9fa14a, /* st1 {v10.8b-v11.8b}, [x10], #16 */
		0x4e212810, /* xtn2 v16.16b, v0.8h */
		0x4f1b8430, /* shrn2 v16.8h, v1.4s, #5 */
		0x0f0c8c51, /* rshrn v17.8b, v2.8h, #4 */
		0x4f098c71, /* rshrn2 v17.16b, v3.8h, #7 */
		0x0e214012, /* addhn v18.8b, v0.8h, v1.8h */
		0x6e234052, /* raddhn2 v18.16b, v2.8h, v3.8h */
		0x0e656093, /* subhn v19.4h, v4.4s, v5.4s */
		0x2e214814, /* uqxtn v20.8b, v0.8h */
		0x4e214834, /* sqxtn2 v20.16b, v1.8h */
		0x2e612855, /* sqxtun v21.4h, v2.4s */
		0x2f0d9416, /* uqshrn v22.8b, v0.8h, #3 */
		0x6f0c9c36, /* uqrshrn2 v22.16b, v1.8h, #4 */
		0x0f149457, /* sqshrn v23.4h, v2.4s, #12 */
		0x4f119c77, /* sqrshrn2 v23.8h, v3.4s, #15 */
		0x2f0b8498, /* sqshrun v24.8b, v4.8h, #5 */
		0x6f0a8cb8, /* sqrshrun2 v24.16b, v5.8h, #6 */
		0x2e201210, /* uaddw v16.8h, v16.8h, v0.8b */
		0x4e211210, /* saddw2 v16.8h, v16.8h, v1.16b */
		0x2e623231, /* usubw v17.4s, v17.4s, v2.4h */
		0x4e633231, /* ssubw2 v17.4s, v17.4s, v3.8h */
		0x2e210012, /* uaddl v18.8h, v0.8b, v1.8b */
		0x4e630053, /* saddl2 v19.4s, v2.8h, v3.8h */
		0x0e212014, /* ssubl v20.8h, v0.8b, v1.8b */
		0x6e632055, /* usubl2 v21.4s, v2.8h, v3.8h */
		0x2e217016, /* uabdl v22.8h, v0.8b, v1.8b */
		0x4e235056, /* sabal2 v22.8h, v2.16b, v3.16b */
		0x0e658097, /* smlal v23.4s, v4.4h, v5.4h */
		0x6e65a097, /* umlsl2 v23.4s, v4.8h, v5.8h */
		0x0e21a018, /* smlsl v24.8h, v0.8b, v1.8b */
		0x4f758099, /* mul v25.8h, v4.8h, v5.h[3] */
		0x6f5700d9, /* mla v25.8h, v6.8h, v7.h[1] */
		0x6f854899, /* mls v25.4s, v4.4s, v5.s[2] */
		0x2f65a09a, /* umull v26.4s, v4.4h, v5.h[2] */
		0x4f55289a, /* smlal2 v26.4s, v4.8h, v5.h[5] */
		0x2f4760da, /* umlsl v26.4s, v6.4h, v7.h[0] */
		0x4e65b49b, /* sqdmulh v27.8h, v4.8h, v5.8h */
		0x6ea7b4dc, /* sqrdmulh v28.4s, v6.4s, v7.4s */
		0x4f45d89c, /* sqrdmulh v28.8h, v4.8h, v5.h[4] */
		0x6e20281d, /* uaddlp v29.8h, v0.16b */
		0x4e20683d, /* sadalp v29.8h, v1.16b */
		0x6e30381e, /* uaddlv h30, v0.16b */
		0x4eb0389f, /* saddlv d31, v4.4s */
		0x6f1b249d, /* urshr v29.8h, v4.8h, #5 */
		0x4f2024be, /* srshr v30.4s, v5.4s, #32 */
		0x6f1c14dd, /* usra v29.8h, v6.8h, #4 */
		0x6f1834fd, /* ursra v29.8h, v7.8h, #8 */
		0x4f3914de, /* ssra v30.4s, v6.4s, #7 */
		0x4f3334fe, /* srsra v30.4s, v7.4s, #13 */
		0x6e210c00, /* uqadd v0.16b, v0.16b, v1.16b */
		0x4e622c00, /* sqsub v0.8h, v0.8h, v2.8h */
		0x2e632c21, /* uqsub v1.4h, v1.4h, v3.4h */
		0x6e210402, /* uhadd v2.16b, v0.16b, v1.16b */
		0x4e641443, /* srhadd v3.8h, v2.8h, v4.8h */
		0x6e652464, /* uhsub v4.8h, v3.8h, v5.8h */
		0x6e217405, /* uabd v5.16b, v0.16b, v1.16b */
		0x4e637c45, /* saba v5.8h, v2.8h, v3.8h */
		0x4ea48c00, /* cmtst v0.4s, v0.4s, v4.4s */
		0x4f05a566, /* movi v6.8h, #0xab, lsl #8 */
		0x6f02d747, /* mvni v7.4s, #0x5a, msl #16 */
		0x4e013800, /* zip1 v0.16b, v0.16b, v1.16b */
		0x4e427801, /* zip2 v1.8h, v0.8h, v2.8h */
		0x4e832800, /* trn1 v0.4s, v0.4s, v3.4s */
		0x0e026822, /* trn2 v2.8b, v1.8b, v2.8b */
		0x4e201863, /* rev16 v3.16b, v3.16b */
		0x6e600884, /* rev32 v4.8h, v4.8h */
		0x4e2008a5, /* rev64 v5.16b, v5.16b */
		0x6e012806, /* ext v6.16b, v0.16b, v1.16b, #5 */
		0x2e031847, /* ext v7.8b, v2.8b, v3.8b, #3 */
		0x4e080000, /* tbl v0.16b, {v0.16b}, v8.16b */
		0x4e086009, /* tbl v9.16b, {v0.16b-v3.16b}, v8.16b */
		0x4e083020, /* tbx v0.16b, {v1.16b-v2.16b}, v8.16b */
		0x6e284400, /* ushl v0.16b, v0.16b, v8.16b */
		0x4e684421, /* sshl v1.8h, v1.8h, v8.8h */
		0x6ea85442, /* urshl v2.4s, v2.4s, v8.4s */
		0x4ee85463, /* srshl v3.2d, v3.2d, v8.2d */
		0x4eadf58a, /* fmin v10.4s, v12.4s, v13.4s */
		0x4e6ff5cb, /* fmax v11.2d, v14.2d, v15.2d */
		0x4ea1a990, /* fcvtps v16.4s, v12.4s */
		0x6e21b9b1, /* fcvtmu v17.4s, v13.4s */
		0x4e218992, /* frintn v18.4s, v12.4s */
		0x4e219993, /* frintm v19.4s, v12.4s */
		0x4ea18994, /* frintp v20.4s, v12.4s */
		0x4ea19995, /* frintz v21.4s, v12.4s */
		0x6e6189d6, /* frinta v22.2d, v14.2d */
		0x9100054b, /* add x11, x10, #0x1 */
		0x085f7d6c, /* ldxrb w12, [x11] */
		0x080d7d61, /* stxrb w13, w1, [x11] */
		0x9100094b, /* add x11, x10, #0x2 */
		0x485ffd6e, /* ldaxrh w14, [x11] */
		0x480ffd61, /* stlxrh w15, w1, [x11] */
		0x1e2d2180, /* fcmp s12, s13 */
		0x1e2dc584, /* fccmp s12, s13, #0x4, gt */
		0x1e6fb5c9, /* fccmp d14, d15, #0x9, lt */
		0x4eadbd8a, /* addp v10.4s, v12.4s, v13.4s */
		0x6e2dad8c, /* uminp v12.16b, v12.16b, v13.16b */
		0x6e6da58d, /* umaxp v13.8h, v12.8h, v13.8h */
		0x4eeebdce, /* addp v14.2d, v14.2d, v14.2d */
		0x0e2fbdef, /* addp v15.8b, v15.8b, v15.8b */
		0x0e6cbd94, /* addp v20.4h, v12.4h, v12.4h */
		0x6e2ca595, /* umaxp v21.16b, v12.16b, v12.16b */
		0x14000000, /* b . */
	};
	uint8_t mem[256];
	for (unsigned i = 0; i < sizeof(mem); ++i)
		mem[i] = (uint8_t)(i * 37u + 13u);
	mem[64] = 0x00; mem[65] = 0x80; mem[80] = 0x00; mem[81] = 0x80; /* INT16_MIN pairs */
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, mem, sizeof(mem), nullptr) == C64_OK);
	ref->context.x[0] = 0x52000;
	ref->context.x[1] = UINT64_C(0x9123456789abcdef);
	ref->context.x[10] = 0x52200;
	/* Seed v8 with nasty TBL indices (0..15, 16..31, 47, 63, 64, 128/-128, 255/-1) and USHL shifts! */
	ref->context.v[8] = (c64_vector128){UINT64_C(0x80ff403f2f1f1000), UINT64_C(0xf808fc04f0030001)};
	/* Seed v12/v13 (f32) and v14/v15 (f64) with finite floats including -0.0 and halfways. */
	ref->context.v[12] = (c64_vector128){UINT64_C(0xc02000003fc00000), UINT64_C(0x8000000040a00000)};
	ref->context.v[13] = (c64_vector128){UINT64_C(0x3f00000041480000), UINT64_C(0x0000000042f68000)};
	ref->context.v[14] = (c64_vector128){UINT64_C(0x3ff8000000000000), UINT64_C(0xc004000000000000)};
	ref->context.v[15] = (c64_vector128){UINT64_C(0x8000000000000000), UINT64_C(0x4029000000000000)};
	for (unsigned r = 16; r < 32; ++r)
		ref->context.v[r] = (c64_vector128){UINT64_C(0x1122334455667788) ^ (r * UINT64_C(0x0101010101010101)),
											UINT64_C(0x99aabbccddeeff00) ^ (r * UINT64_C(0x0303030303030303))};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(ref->context.nzcv == jit->context.nzcv);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr);
	uint8_t want[256], got[256];
	C64_REQUIRE(c64_vm_read(ref->vm, 0x52200, want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52200, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(want, got, sizeof(want)));
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(!s.fallbacks);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void dirty_lane_load_unguarded(void) {
	c64_test_begin("RVV unguarded direct-VA lane load preserves loaded value across dirty flush");
	/* Reproduces a register-clobber bug where flush_one() overwrote R_T0 (load_tmps[0])
		after loading lane 0 in an unguarded (!C64_GUARD) direct-VA block. */
	const uint32_t prog[] = {
		0x4ea81d00u, /* mov v0.16b, v8.16b (marks v0 dirty in RVV) */
		0x0d409000u, /* ld1 {v0.s}[1], [x0] */
		0x4ea91d21u, /* mov v1.16b, v9.16b (marks v1 dirty in RVV) */
		0x4d609020u, /* ld2 {v0.s, v1.s}[2], [x1] */
		0xd4000001u, /* svc #0 */
	};
	uint32_t mem[4] = {0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, mem, sizeof(mem), nullptr) == C64_OK);
	ref->context.x[0] = 0x52000;
	ref->context.x[1] = 0x52004;
	ref->context.v[8] = (c64_vector128){UINT64_C(0x123456789abcdef0), UINT64_C(0x0fedcba987654321)};
	ref->context.v[9] = (c64_vector128){UINT64_C(0xa5a5a5a55a5a5a5a), UINT64_C(0xf0f0f0f00f0f0f0f)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_NO_GUARD;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void carry_arithmetic_and_prefetch(void) {
	c64_test_begin("JIT verifies and lowers ADC/ADCS/SBC/SBCS and PRFUM/PRFM_REG without fallback");
	const uint32_t prog[] = {
		0xf8800000u, /* prfum pldl1keep, [x0] */
		0xf8a16800u, /* prfm pldl1keep, [x0, x1] */
		0xab030042u, /* adds x2, x2, x3 */
		0xba050084u, /* adcs x4, x4, x5 */
		0x9a1f00c6u, /* adc x6, x6, xzr */
		0xfa0800e7u, /* sbcs x7, x7, x8 */
		0xda0a0129u, /* sbc x9, x9, x10 */
		0x3a0c016bu, /* adcs w11, w11, w12 */
		0x7a0e01adu, /* sbcs w13, w13, w14 */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[0] = 0x52000;
	ref->context.x[1] = 64;
	ref->context.x[2] = UINT64_MAX;
	ref->context.x[3] = 2;
	ref->context.x[4] = UINT64_MAX;
	ref->context.x[5] = 0;
	ref->context.x[6] = 41;
	ref->context.x[7] = 10;
	ref->context.x[8] = 20;
	ref->context.x[9] = 100;
	ref->context.x[10] = 10;
	ref->context.x[11] = UINT32_MAX;
	ref->context.x[12] = 1;
	ref->context.x[13] = 5;
	ref->context.x[14] = 10;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(ref->context.nzcv == jit->context.nzcv);
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(!s.fallbacks && s.compiled_blocks > 0);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void simd_stnp_ldnp_pair(void) {
	c64_test_begin("SIMD&FP STNP/LDNP pair stores and loads match interpreter without fallback");
	const uint32_t prog[] = {
		0xac0009b0u, /* stnp q16, q2, [x13] */
		0xac401da4u, /* ldnp q4, q7, [x13] */
		0x6c041da6u, /* stnp d6, d7, [x13, #32] */
		0x2c4825a8u, /* ldnp s8, s9, [x13, #32] */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	ref->context.x[13] = 0x52100;
	ref->context.v[16] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0x0102030405060708), UINT64_C(0xfedcba9876543210)};
	ref->context.v[6] = (c64_vector128){UINT64_C(0xdeadbeefcafebabe), UINT64_C(0x5555555555555555)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	uint8_t want[64], got[64];
	C64_REQUIRE(c64_vm_read(ref->vm, 0x52100, want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52100, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(want, got, sizeof(want)));
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(!s.fallbacks && s.compiled_blocks > 0);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void high_va_cas_and_host_thunk_bounds(void) {
	c64_test_begin("High-VA CAS mismatch, NZCV/CNTVCT/CVAU/IVAU lowering, and host_thunk high-VA bounds");
	const uint64_t hi = C64_APERTURE + 0x10000u;
	const uint32_t prog[] = {
		0xd53b4204u, /* mrs x4, nzcv */
		0xd51b4205u, /* msr nzcv, x5 */
		0xd53b4206u, /* mrs x6, nzcv */
		0xd50b7b20u, /* dc cvau, x0 */
		0xd50b7520u, /* ic ivau, x0 */
		0xf9400027u, /* ldr x7, [x1] (warms hi_tlb for high-VA page) */
		0xc8a27c23u, /* cas x2, x3, [x1] (mismatch: [x1] != x2) */
		0xc8a77c23u, /* cas x7, x3, [x1] (match: [x1] == x7 -> stores x3) */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{hi}, {8192}}, 3) == C64_OK);
	uint64_t init = UINT64_C(0x1122334455667788);
	C64_REQUIRE(c64_vm_write(ref->vm, hi, &init, sizeof(init), nullptr) == C64_OK);
	ref->context.x[0] = 0x40000;
	ref->context.x[1] = hi;
	ref->context.x[2] = UINT64_C(0x9999999999999999);
	ref->context.x[3] = UINT64_C(0xaabbccddeeff0011);
	ref->context.x[5] = UINT64_C(0x50000000);
	ref->context.nzcv = UINT64_C(0xa0000000);
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_NO_GUARD;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, C64_COUNT(prog)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, C64_COUNT(prog)});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(ref->context.nzcv == jit->context.nzcv);
	uint64_t want = 0, got = 0;
	C64_REQUIRE(c64_vm_read(ref->vm, hi, &want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, hi, &got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(want == got && got == UINT64_C(0xaabbccddeeff0011));
	/* Unbounded host_thunk pointers (len == 0) above C64_APERTURE must fail closed. */
	c64_native_frame nf = {.vm = jit->vm, .bias = jit->vm->direct.bias};
	C64_CHECK(c64_thunk_g2h(&nf, hi, 0, true) == nullptr);
	C64_CHECK(c64_thunk_g2h(&nf, hi, 0, false) == nullptr);
	C64_CHECK(c64_thunk_g2h(&nf, hi, 16, true) != nullptr);
	C64_CHECK(c64_thunk_g2h(&nf, hi, 8192, true) == nullptr);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void atomic_cold_exit_preserves_deferred_flags(void) {
	c64_test_begin("Atomic cold exit on high-VA hi_tlb miss preserves deferred block flags");
	const uint64_t hi = C64_APERTURE + 0x20000u;
	const uint32_t prog[] = {
		0xeb01001fu, /* cmp x0, x1 (fused with b.eq below) */
		0xc8dffc62u, /* ldar x2, [x3] (cold hi_tlb miss -> rv_vector_cold) */
		0x54000040u, /* b.eq +8 (to svc #0) */
		0xd2800024u, /* mov x4, #1 (skipped when Z=1 is preserved) */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{hi}, {4096}}, 3) == C64_OK);
	uint64_t init = UINT64_C(0xfeedfacecafebeef);
	C64_REQUIRE(c64_vm_write(ref->vm, hi, &init, sizeof(init), nullptr) == C64_OK);
	ref->context.x[0] = 42;
	ref->context.x[1] = 42;
	ref->context.x[3] = hi;
	ref->context.x[4] = 0;
	ref->context.nzcv = 0; /* Z=0 initially so stale flags would mispredict b.eq */
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_NO_GUARD;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){true, 16});
	C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(jit->context.x[2] == init);
	C64_CHECK(jit->jit->hi_tlb && jit->jit->hi_tlb_dirty);
	C64_CHECK(jit->context.x[4] == 0);
	C64_CHECK(ref->context.nzcv == jit->context.nzcv);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void unaligned_segment_load_store(void) {
	c64_test_begin("unaligned LD2/ST2 segment accesses guard against strict-alignment RVV SIGBUS");
	const uint32_t prog[] = {
		0x4c408a82u, /* ld2 {v2.4s, v3.4s}, [x20] */
		0x4c9f8ea2u, /* st2 {v2.2d, v3.2d}, [x21], #32 */
		0x4c408e80u, /* ld2 {v0.2d, v1.2d}, [x20] */
		0x4c008aa0u, /* st2 {v0.4s, v1.4s}, [x21] */
		0xd4000001u, /* svc #0 */
	};
	const c64_va_mode modes[] = {C64_VA_BIASED, C64_VA_PORTABLE};
	for (unsigned m = 0; m < C64_COUNT(modes); ++m) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		const uint64_t page = 0x54000;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{page}, {4096}}, 3) == C64_OK);
		uint8_t src[128];
		for (unsigned i = 0; i < sizeof(src); ++i)
			src[i] = (uint8_t)(i * 17u + 3u);
		C64_REQUIRE(c64_vm_write(ref->vm, page, src, sizeof(src), nullptr) == C64_OK);
		/* Odd offsets (+1, +65) force misaligned e32/e64 segment accesses. */
		ref->context.x[20] = page + 1;
		ref->context.x[21] = page + 65;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = modes[m];
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view actual = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.x[21] == jit->context.x[21]);
		uint8_t ref_mem[128], jit_mem[128];
		C64_REQUIRE(c64_vm_read(ref->vm, page, ref_mem, sizeof(ref_mem), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(jit->vm, page, jit_mem, sizeof(jit_mem), nullptr) == C64_OK);
		C64_CHECK(!memcmp(ref_mem, jit_mem, sizeof(ref_mem)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void scalar_advsimd_fcvt(void) {
	c64_test_begin("scalar AdvSIMD VFCVTZS/VFCVTZU/VFCVTA lower without fallback and handle NaN/overflow");
	const uint32_t prog[] = {
		0x5ea1b800u, /* fcvtzs s0, s0 */
		0x5e21a841u, /* fcvtns s1, s2 */
		0x7ea1b883u, /* fcvtzu s3, s4 */
		0x5e21c8c5u, /* fcvtas s5, s6 */
		0x7e61c8e7u, /* fcvtau d7, d7 */
		0x5ee1b949u, /* fcvtzs d9, d10 */
		0x5ea1b98bu, /* fcvtzs s11, s12 */
		0x5ea1a9adu, /* fcvtps s13, s13 */
		0x5e21b9ceu, /* fcvtms s14, s14 */
		0x1e3801e3u, /* fcvtzs w3, s15 */
		0xd4000001u, /* svc #0 */
	};
	for (unsigned pass = 0; pass < 2; ++pass) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		/* Pre-fill upper lanes with non-zero bits to verify scalar zero-extension. */
		for (unsigned r = 0; r < 16; ++r)
			ref->context.v[r] = (c64_vector128){UINT64_C(0xdeadbeef00000000), UINT64_C(0xfeedfacecafebeef)};
		ref->context.v[15].lo = pass ? 0xcf000000u : 0x4effffffu; /* -2^31 or just below +2^31 */
		if (pass == 0) {
			/* In-range normal values: must execute with zero fallbacks. */
			ref->context.v[0].lo = 0xdeadbeefc14c0000ULL; /* -12.75f */
			ref->context.v[2].lo = 0xdeadbeef40600000ULL; /* 3.5f */
			ref->context.v[4].lo = 0xdeadbeef422a0000ULL; /* 42.5f */
			ref->context.v[6].lo = 0xdeadbeefc0200000ULL; /* -2.5f */
			ref->context.v[7].lo = 0x4029000000000000ULL; /* 12.5 */
			ref->context.v[10].lo = 0xc0934a0000000000ULL; /* -1234.5 */
			ref->context.v[12].lo = 0xdeadbeef42c78000ULL; /* 99.75f */
			ref->context.v[13].lo = 0xdeadbeef3fc00000ULL; /* 1.5f */
			ref->context.v[14].lo = 0xdeadbeefbfc00000ULL; /* -1.5f */
		} else {
			/* Edge cases (NaN, negative-to-unsigned, overflow): must match interpreter + FPSR. */
			ref->context.v[0].lo = 0xdeadbeef7fc00000ULL; /* qNaN */
			ref->context.v[2].lo = 0xdeadbeef7f800000ULL; /* +Inf */
			ref->context.v[4].lo = 0xdeadbeefbf800000ULL; /* -1.0f -> unsigned */
			ref->context.v[6].lo = 0xdeadbeefcf000000ULL; /* -2^31 */
			ref->context.v[7].lo = 0xfff0000000000000ULL; /* -Inf -> unsigned */
			ref->context.v[10].lo = 0x43f0000000000000ULL; /* 2^64 overflow */
			ref->context.v[12].lo = 0xdeadbeef4f000000ULL; /* 2^31 overflow */
			ref->context.v[13].lo = 0xdeadbeef7fc00000ULL; /* qNaN */
			ref->context.v[14].lo = 0xdeadbeefff800000ULL; /* -Inf */
		}
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		cfg.jit_stats = true;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view first = c64_engine_run(ref, (c64_budget){true, 32});
		c64_report_view actual = c64_engine_run(jit, (c64_budget){true, 32});
		C64_CHECK(first.kind == actual.kind && actual.pc.value == first.pc.value);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.x[3] == jit->context.x[3]);
		C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		c64_jit_stats s = c64_engine_jit_stats(jit);
		if (pass == 0)
			C64_CHECK(!s.fallbacks && s.compiled_blocks > 0);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void diff_fuzz_regressions(void) {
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
}

void c64_test_rvv(void) {
	catalogue();
	c64_test_begin("RVV feature qualification and encoded vector lengths");
	c64_host_caps caps = c64_host_capabilities();
	const char *expect = getenv("CRAFT64_EXPECT_VLEN");
	if (expect)
		C64_REQUIRE(caps.vlenb * 8 == (unsigned)atoi(expect));
	unsigned sizes[] = {1, 2, 4, 8};
	for (unsigned i = 0; i < 4; ++i) {
		unsigned size = sizes[i];
		uint32_t w = rv_vset(size);
		C64_CHECK(w && rv_decode_isa(w, C64_RVV, nullptr) && !rv_decode_isa(w, C64_SCALAR_ISA, nullptr));
		C64_CHECK(((w >> 15) & 31) * size == 16);
	}
	if (caps.vlenb && c64_native_available()) {
		dirty_fault(caps.vlenb);
		indexed_record_move();
		iter3_lowerings();
		skia_fp_and_2s();
		neon_ldnr_and_fp_ext();
		coalesce_across_simd_read();
		phase2_hot_lowerings();
		dirty_lane_load_unguarded();
		carry_arithmetic_and_prefetch();
		simd_stnp_ldnp_pair();
		high_va_cas_and_host_thunk_bounds();
		atomic_cold_exit_preserves_deferred_flags();
		unaligned_segment_load_store();
		scalar_advsimd_fcvt();
		diff_fuzz_regressions();
	}
}
