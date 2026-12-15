#include "test.h"
#include "runtime/jit/jit.h"
#include "bridge/thunk/host_thunk.h"
#include <string.h>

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

void c64_test_rvv_lowerings(void) {
	phase2_hot_lowerings();
	dirty_lane_load_unguarded();
	carry_arithmetic_and_prefetch();
	simd_stnp_ldnp_pair();
	high_va_cas_and_host_thunk_bounds();
	atomic_cold_exit_preserves_deferred_flags();
	unaligned_segment_load_store();
}
