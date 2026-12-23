#include "test.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "compile/backend/rv64/emitter.h"
#include "core/host/linux/host.h"
#include "core/vm/vm.h"
#include <stdlib.h>
#include <string.h>

static bool is_vector_csr(uint32_t w) {
	if ((w & 0x7fu) != RV_SYSTEM || ((w >> 12) & 7u) == 0)
		return false;
	unsigned csr = w >> 20;
	return csr == 0x008u || csr == 0x009u || csr == 0x00au || csr == 0x00fu ||
			csr == 0xc20u || csr == 0xc21u || csr == 0xc22u;
}

static void check_non_rvv_purity(const c64_artifact *a) {
	for (uint32_t k = 0; k < a->word_count; ++k) {
		uint32_t w = a->words[k];
		C64_CHECK((w & 0x7fu) != RV_VECTOR);
		C64_CHECK(!rv_vector_word(w));
		C64_CHECK(!rv_vcrypto_word(w, C64_ZVCRYPTO | C64_ZVBB));
		C64_CHECK(!is_vector_csr(w));
	}
}

static void non_rvv_classifier_and_purity(void) {
	c64_test_begin("non-RVV unified helper classifier, deopt validation, and zero-RVV purity");
	const unsigned base_flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD;
	const uint32_t rejected[] = {
		0x4e622c20u, /* sqsub v0.8h, v1.8h, v2.8h (bit29=0) */
		0x6e620c20u, /* uqadd v0.8h, v1.8h, v2.8h (bit13=0) */
		0x7e622c20u, /* uqsub h0, h1, h2 (scalar bit28=1) */
		0x4eb0a820u, /* smaxv s0, v1.4s (bit29=0) */
		0x4c40803fu, /* ld2 {v31.16b, v0.16b}, [x1] (rd + count > 32) */
	};
	for (size_t i = 0; i < C64_COUNT(rejected); ++i) {
		c64_helper h;
		C64_REQUIRE(c64_helper_classify(rejected[i], &h));
		C64_CHECK(rv_helper_lowering(&h, base_flags) == RV_HL_UNSUPPORTED);
	}

	const uint32_t admitted[] = {
		/* Scalar FP + scalar/pair/Q memory */
		0x3dc00020u, /* ldr q0, [x1] */
		0x3d800020u, /* str q0, [x1] */
		0xad400420u, /* ldp q0, q1, [x1] */
		0xad000420u, /* stp q0, q1, [x1] */
		0xacc20420u, /* ldp q0, q1, [x1], #32 */
		0xac820420u, /* stp q0, q1, [x1], #32 */
		0x3ce27820u, /* ldr q0, [x1, x2, lsl #4] */
		0x3ca27820u, /* str q0, [x1, x2, lsl #4] */
		0x4c407020u, /* ld1 {v0.16b}, [x1] */
		0x4c40a020u, /* ld1 {v0.16b, v1.16b}, [x1] */
		0x4c402020u, /* ld1 {v0.16b-v3.16b}, [x1] */
		0x4c007020u, /* st1 {v0.16b}, [x1] */
		0x4c002020u, /* st1 {v0.16b-v3.16b}, [x1] */
		0x4c408020u, /* ld2 {v0.16b, v1.16b}, [x1] */
		0x4c400820u, /* ld4 {v0.4s-v3.4s}, [x1] */
		0x4cdf0820u, /* ld4 {v0.4s-v3.4s}, [x1], #64 */
		0x4c9f0820u, /* st4 {v0.4s-v3.4s}, [x1], #64 */
		0x4e219820u, /* frintm v0.4s, v1.4s */
		0x4ea18820u, /* frintp v0.4s, v1.4s */
		0x4f001420u, /* orr v0.4s, #0x1 */
		0x4f003420u, /* bic v0.4s, #0x1 */
		0x4ee21c20u, /* orn v0.16b, v1.16b, v2.16b */
		0x6e22d420u, /* faddp v0.4s, v1.4s, v2.4s */
		0x6ea2d420u, /* fabd v0.4s, v1.4s, v2.4s */
		0x6ea1f820u, /* fsqrt v0.4s, v1.4s */
		0x4e022020u, /* tbl v0.16b, {v1.16b-v2.16b}, v2.16b */
		0x6ea24420u, /* ushl v0.4s, v1.4s, v2.4s */
		0x4d408020u, /* ld1 {v0.s}[0], [x1] */
		0x4d008020u, /* st1 {v0.s}[0], [x1] */
		0x4d40c020u, /* ld1r {v0.16b}, [x1] */
		0xfd400020u, /* ldr d0, [x1] */
		0xfd000020u, /* str d0, [x1] */
		0x1e612800u, /* fadd d0, d0, d1 */
		0x1f410400u, /* fmadd d0, d0, d1, d1 */
		/* Scalarized NEON integer */
		0x4e221c20u, /* and v0.16b, v1.16b, v2.16b */
		0x4ea21c20u, /* orr v0.16b, v1.16b, v2.16b */
		0x6e221c20u, /* eor v0.16b, v1.16b, v2.16b */
		0x4e621c20u, /* bic v0.16b, v1.16b, v2.16b */
		0x6e205820u, /* not v0.16b, v1.16b */
		0x6ea21c20u, /* bit v0.16b, v1.16b, v2.16b */
		0x6ee21c20u, /* bif v0.16b, v1.16b, v2.16b */
		0x6e621c20u, /* bsl v0.16b, v1.16b, v2.16b */
		0x4f00e440u, /* movi v0.16b, #0x02 */
		0x4f008440u, /* movi v0.8h, #0x02 */
		0x4f000440u, /* movi v0.4s, #0x02 */
		0x6f00e440u, /* movi v0.2d, #0x000000000000ff00 */
		0x5e040420u, /* dup s0, v1.s[0] */
		0x4e040420u, /* dup v0.4s, v1.s[0] */
		0x4e083c20u, /* umov x0, v1.d[0] */
		0x7f410420u, /* ushr d0, d1, #63 */
		0x6e200820u, /* rev32 v0.16b, v1.16b */
		0x6e600820u, /* rev32 v0.8h, v1.8h */
		0x4e200820u, /* rev64 v0.16b, v1.16b */
		0x4e600820u, /* rev64 v0.8h, v1.8h */
		0x4ea00820u, /* rev64 v0.4s, v1.4s */
		0x6e021820u, /* ext v0.16b, v1.16b, v2.16b, #3 */
		0x6e025820u, /* ext v0.16b, v1.16b, v2.16b, #11 */
		0x4ea28420u, /* add v0.4s, v1.4s, v2.4s */
		0x4ee28420u, /* add v0.2d, v1.2d, v2.2d */
		0x6ea28420u, /* sub v0.4s, v1.4s, v2.4s */
		0x4ea29c20u, /* mul v0.4s, v1.4s, v2.4s */
		0x4ea2bc20u, /* addp v0.4s, v1.4s, v2.4s */
		0x5ef1b820u, /* addp d0, v1.2d */
		0x4eb1b820u, /* addv s0, v1.4s */
		0x6eb0a820u, /* umaxv s0, v1.4s */
		0x6eb1a820u, /* uminv s0, v1.4s */
		0x6e622c20u, /* uqsub v0.8h, v1.8h, v2.8h */
		0x2e622c20u, /* uqsub v0.4h, v1.4h, v2.4h */
		/* Scalarized NEON FP */
		0x4ea0f820u, /* fabs v0.4s, v1.4s */
		0x6ea0f820u, /* fneg v0.4s, v1.4s */
		0x4e22d420u, /* fadd v0.4s, v1.4s, v2.4s */
		0x4e62d420u, /* fadd v0.2d, v1.2d, v2.2d */
		0x0e22d420u, /* fadd v0.2s, v1.2s, v2.2s */
		0x4ea2d420u, /* fsub v0.4s, v1.4s, v2.4s */
		0x6e22dc20u, /* fmul v0.4s, v1.4s, v2.4s */
		0x4e22cc20u, /* fmla v0.4s, v1.4s, v2.4s */
		0x4ea2cc20u, /* fmls v0.4s, v1.4s, v2.4s */
	};

	const unsigned flag_sets[] = {
		C64_CHAIN | C64_DIRECT_VA | C64_GUARD,
		C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_ZBA | C64_ZBB | C64_OPEN_BUDGET,
		C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_ZBA | C64_ZBB | C64_OPEN_BUDGET | C64_FP_FZ,
		C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_HI_VA | C64_OPEN_BUDGET,
		C64_CHAIN | C64_DIRECT_VA,
	};
	for (size_t f = 0; f < C64_COUNT(flag_sets); ++f) {
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
								.abi = C64_NATIVE_ABI, .flags = flag_sets[f], .count = 1}};
		r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
		for (size_t i = 0; i < C64_COUNT(admitted); ++i) {
			r.key.source[0] = admitted[i];
			c64_artifact a;
			c64_guest_pc edges[2];
			unsigned count;
			C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
			C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
			check_non_rvv_purity(&a);
		}
	}

	/* Verify non-RVV self-loop with scalar FP pinning and indexed .2d FP loop stay RVV-free. */
	const uint32_t loop_prog[] = {
		0x3ce27801u, /* ldr q1, [x0, x2, lsl #4] */
		0x4e61d400u, /* fadd v0.2d, v0.2d, v1.2d */
		0x91000442u, /* add x2, x2, #1 */
		0xeb03005fu, /* cmp x2, x3 */
		0x54ffff81u, /* b.ne -16 */
	};
	c64_frozen lr = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI,
							.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_INDEX_GUARD |
									C64_OPEN_BUDGET | C64_ZBA | C64_ZBB,
							.count = C64_COUNT(loop_prog)}};
	lr.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&lr.profile, &lr.key.profile) == C64_OK);
	memcpy(lr.key.source, loop_prog, sizeof(loop_prog));
	c64_artifact la;
	c64_guest_pc ledges[2];
	unsigned lcount;
	C64_REQUIRE(c64_jit_compile(&lr, &la, ledges, &lcount) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&la) == C64_OK);
	check_non_rvv_purity(&la);
}

static void vm_unmap_reclaim_prot_none(void) {
	c64_test_begin("VM unmap reclaims empty direct metadata pages without losing PROT_NONE neighbors");
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	/* Map 4 MiB RW plus a PROT_NONE guard page adjacent at +4 MiB. */
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{0x200000}, {0x400000}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{0x600000}, {4096}}, 0) == C64_OK);
	uint64_t val = UINT64_C(0x1122334455667788);
	C64_REQUIRE(c64_vm_write(vm, 0x200000, &val, sizeof(val), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_unmap(vm, (c64_guest_range){{0x200000}, {0x400000}}) == C64_OK);
	/* The PROT_NONE guard page at 0x600000 must remain mapped with perm == 0. */
	C64_CHECK(vm->count == 1 && vm->pages[0]->number == 0x600000 / C64_PAGE_SIZE &&
			vm->pages[0]->permissions == 0);
	/* Re-mapping into the reclaimed region must succeed cleanly. */
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{0x200000}, {4096}}, 3) == C64_OK);
	uint64_t out = 0;
	C64_REQUIRE(c64_vm_read(vm, 0x200000, &out, sizeof(out), nullptr) == C64_OK);
	C64_CHECK(out == 0);
	c64_vm_destroy(vm);
}

static void non_rvv_q_fault_atomicity(void) {
	c64_test_begin("non-RVV Q load/store/pair boundary faults leave guest state and memory intact");
	const struct {
		uint32_t word;
		uint64_t addr;
		bool store;
	} cases[] = {
		{0x3dc00000u, 0x50ff8u, false}, /* ldr q0, [x0] (2nd 8B faults) */
		{0xacc20400u, 0x50fe8u, false}, /* ldp q0, q1, [x0], #32 (4th 8B faults) */
		{0x3d800000u, 0x50ff8u, true},  /* str q0, [x0] (2nd 8B faults) */
		{0xad000400u, 0x50fe8u, true},  /* stp q0, q1, [x0] (4th 8B faults) */
	};
	for (size_t c = 0; c < C64_COUNT(cases); ++c) {
		const uint32_t prog[] = {cases[c].word, 0xd4000001u};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
		uint8_t init_mem[32];
		for (unsigned i = 0; i < 32; ++i)
			init_mem[i] = (uint8_t)(0xa0u + i);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50fe0, init_mem, sizeof(init_mem), nullptr) == C64_OK);
		ref->context.x[0] = cases[c].addr;
		ref->context.v[0] = (c64_vector128){UINT64_C(0x1111222233334444), UINT64_C(0x5555666677778888)};
		ref->context.v[1] = (c64_vector128){UINT64_C(0x9999aaaabbbbcccc), UINT64_C(0xddddeeeeffff0001)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view a = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view b = c64_engine_run(jit, (c64_budget){true, 16});
		C64_CHECK(a.kind == C64_EXIT_FAULT && b.kind == C64_EXIT_FAULT);
		C64_CHECK(a.pc.value == b.pc.value && a.fault.address.value == b.fault.address.value);
		C64_CHECK(ref->context.x[0] == cases[c].addr && jit->context.x[0] == cases[c].addr);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		uint8_t after_mem[32] = {0};
		C64_REQUIRE(c64_vm_read(jit->vm, 0x50fe0, after_mem, sizeof(after_mem), nullptr) == C64_OK);
		C64_CHECK(!memcmp(init_mem, after_mem, sizeof(init_mem)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void non_rvv_scalar_neon_exec(void) {
	c64_test_begin("scalarized NEON integer, UQSUB.8H QC, and vector FP edge semantics");
	/* Part 1: Integer NEON + UQSUB non-saturating (FPSR.QC must remain 0). */
	const uint32_t int_prog[] = {
		0x4e221c23u, /* and v3.16b, v1.16b, v2.16b */
		0x4ea21c24u, /* orr v4.16b, v1.16b, v2.16b */
		0x6e221c25u, /* eor v5.16b, v1.16b, v2.16b */
		0x4e621c26u, /* bic v6.16b, v1.16b, v2.16b */
		0x6e205827u, /* not v7.16b, v1.16b */
		0x6ea21c28u, /* bit v8.16b, v1.16b, v2.16b */
		0x6ee21c29u, /* bif v9.16b, v1.16b, v2.16b */
		0x6e621c2au, /* bsl v10.16b, v1.16b, v2.16b */
		0x4f00e44bu, /* movi v11.16b, #0x02 */
		0x6f00e5acu, /* movi v12.2d, mask */
		0x4e04042du, /* dup v13.4s, v1.s[0] */
		0x4e083c20u, /* umov x0, v1.d[0] */
		0x7f41042eu, /* ushr d14, d1, #63 */
		0x6e20082fu, /* rev32 v15.16b, v1.16b */
		0x4e600830u, /* rev64 v16.8h, v1.8h */
		0x6e021821u, /* ext v1.16b, v1.16b, v2.16b, #3 (alias d==n) */
		0x4ea28431u, /* add v17.4s, v1.4s, v2.4s */
		0x6ea28432u, /* sub v18.4s, v1.4s, v2.4s */
		0x4ea29c33u, /* mul v19.4s, v1.4s, v2.4s */
		0x4ea2bc34u, /* addp v20.4s, v1.4s, v2.4s */
		0x5ef1b835u, /* addp d21, v1.2d */
		0x4eb1b836u, /* addv s22, v1.4s */
		0x6eb0a837u, /* umaxv s23, v1.4s */
		0x6eb1a838u, /* uminv s24, v1.4s */
		0x6e7a2f39u, /* uqsub v25.8h, v25.8h, v26.8h (non-saturating, alias d==n) */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, int_prog, C64_COUNT(int_prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[1] = (c64_vector128){UINT64_C(0x89abcdef01234567), UINT64_C(0xfedcba9876543210)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0x1020304050607080), UINT64_C(0x0f1e2d3c4b5a6978)};
	ref->context.v[8] = (c64_vector128){UINT64_C(0xa5a5a5a55a5a5a5a), UINT64_C(0x123456789abcdef0)};
	ref->context.v[9] = ref->context.v[8];
	ref->context.v[10] = ref->context.v[8];
	/* Every u16 lane in v25 >= v26 -> zero saturation, FPSR.QC stays 0. */
	ref->context.v[25] = (c64_vector128){UINT64_C(0xffff800010000005), UINT64_C(0x4000200000010000)};
	ref->context.v[26] = (c64_vector128){UINT64_C(0x000180000fff0005), UINT64_C(0x3fff000000010000)};
	ref->context.fpsr = 0x10u; /* pre-existing IXC only */
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 64});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 64});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == 0x10u && jit->context.fpsr == 0x10u);
	C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);

	/* Part 2: UQSUB.8H saturating on lane 7 sets FPSR.QC. */
	const uint32_t uqsat_prog[] = {
		0x6e622c20u, /* uqsub v0.8h, v1.8h, v2.8h */
		0xd4000001u,
	};
	ref = c64_test_chain_program(0x40000, uqsat_prog, C64_COUNT(uqsat_prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[1] = (c64_vector128){UINT64_C(0x10000000ffff0005), UINT64_C(0x0000123456780000)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0x1001ffff00010006), UINT64_C(0xffff123456790001)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	a = c64_engine_run(ref, (c64_budget){true, 16});
	b = c64_engine_run(jit, (c64_budget){true, 16});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == (1u << 27) && jit->context.fpsr == (1u << 27));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);

	/* Part 3: Vector FP exact cases: normal, qNaN payload, sNaN, before-rounding tininess, FPCR!=0. */
	const uint32_t fp_prog[] = {
		0x4ea0f823u, /* fabs v3.4s, v1.4s */
		0x6ea0f824u, /* fneg v4.4s, v1.4s */
		0x4e22d425u, /* fadd v5.4s, v1.4s, v2.4s */
		0x6e22dc26u, /* fmul v6.4s, v1.4s, v2.4s */
		0x4e22cc20u, /* fmla v0.4s, v1.4s, v2.4s */
		0x4ea2cc27u, /* fmls v7.4s, v1.4s, v2.4s */
		0xd4000001u,
	};
	const struct {
		c64_vector128 v0, v1, v2;
		uint32_t fpcr;
		bool expect_fast;
	} fp_cases[] = {
		/* Normal finite values */
		{{UINT64_C(0x3f80000040000000), UINT64_C(0x4040000040800000)},
		{UINT64_C(0x3fc00000c0200000), UINT64_C(0x40a000003f000000)},
		{UINT64_C(0x400000003e800000), UINT64_C(0xbf80000040400000)}, 0, true},
		/* Custom qNaN payload in lane 2 must be preserved by replay */
		{{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000003f800000)},
		{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000007fc12345)},
		{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000003f800000)}, 0, false},
		/* Signaling NaN in lane 1 sets IOC without leaking speculative IXC */
		{{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000003f800000)},
		{UINT64_C(0x7f8000013f800000), UINT64_C(0x3f8000003f800000)},
		{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000003f800000)}, 0, false},
		/* Before-rounding tininess: (1 - 2^-24) * 2^-126 rounds to 2^-126 with UFC|IXC */
		{{0, 0},
		{UINT64_C(0x3f8000003f7fffff), UINT64_C(0x3f8000003f800000)},
		{UINT64_C(0x3f80000000800000), UINT64_C(0x3f8000003f800000)}, 0, false},
		/* Nonzero FPCR (RUP) replays cleanly */
		{{UINT64_C(0x3f8000003f800000), UINT64_C(0x3f8000003f800000)},
		{UINT64_C(0x3f8000013f800001), UINT64_C(0x3f8000013f800001)},
		{UINT64_C(0x3f8000013f800001), UINT64_C(0x3f8000013f800001)}, 1u << 22, false},
	};
	for (size_t tc = 0; tc < C64_COUNT(fp_cases); ++tc) {
		ref = c64_test_chain_program(0x40000, fp_prog, C64_COUNT(fp_prog));
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.v[0] = fp_cases[tc].v0;
		ref->context.v[1] = fp_cases[tc].v1;
		ref->context.v[2] = fp_cases[tc].v2;
		ref->context.v[7] = fp_cases[tc].v0;
		ref->context.fpcr = fp_cases[tc].fpcr;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		a = c64_engine_run(ref, (c64_budget){true, 32});
		b = c64_engine_run(jit, (c64_budget){true, 32});
		C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		if (fp_cases[tc].expect_fast)
			C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void non_rvv_scalar_neon_ext_exec(void) {
	c64_test_begin("non-RVV extended scalarized NEON permutes/shifts/widening/int/FP match interpreter");
	const uint32_t prog[] = {
		0x4e021823u, /* uzp1 v3.16b, v1.16b, v2.16b */
		0x4e425824u, /* uzp2 v4.8h, v1.8h, v2.8h */
		0x4e023825u, /* zip1 v5.16b, v1.16b, v2.16b */
		0x4e427826u, /* zip2 v6.8h, v1.8h, v2.8h */
		0x4e822827u, /* trn1 v7.4s, v1.4s, v2.4s */
		0x4e026828u, /* trn2 v8.16b, v1.16b, v2.16b */
		0x4e020c29u, /* dup v9.8h, w1 */
		0x4e20182au, /* rev16 v10.16b, v1.16b */
		0x4f03f40bu, /* fmov v11.4s, #1.0 */
		0x6f03f40cu, /* fmov v12.2d, #1.0 */
		0x5ee2842du, /* add d13, d1, d2 */
		0x7ee2842eu, /* sub d14, d1, d2 */
		0x5f43542fu, /* shl d15, d1, #3 */
		0x4e228430u, /* add v16.16b, v1.16b, v2.16b */
		0x6e628431u, /* sub v17.8h, v1.8h, v2.8h */
		0x6e60b832u, /* neg v18.8h, v1.8h */
		0x4e60b833u, /* abs v19.8h, v1.8h */
		0x4e629c34u, /* mul v20.8h, v1.8h, v2.8h */
		0x4ea29434u, /* mla v20.4s, v1.4s, v2.4s */
		0x6ea29434u, /* mls v20.4s, v1.4s, v2.4s */
		0x4e205835u, /* cnt v21.16b, v1.16b */
		0x4e31b836u, /* addv b22, v1.16b */
		0x4e71b837u, /* addv h23, v1.8h */
		0x4e626c38u, /* smin v24.8h, v1.8h, v2.8h */
		0x4e626439u, /* smax v25.8h, v1.8h, v2.8h */
		0x6e226c3au, /* umin v26.16b, v1.16b, v2.16b */
		0x6e22643bu, /* umax v27.16b, v1.16b, v2.16b */
		0x4f13543cu, /* shl v28.8h, v1.8h, #3 */
		0x6f1b043du, /* ushr v29.8h, v1.8h, #5 */
		0x4f1c043eu, /* sshr v30.8h, v1.8h, #4 */
		0x0f08a43fu, /* sxtl v31.8h, v1.8b */
		0x6f10a423u, /* uxtl2 v3.4s, v1.8h */
		0x0e221064u, /* saddw v4.8h, v3.8h, v2.8b */
		0x6e621085u, /* uaddw2 v5.4s, v4.4s, v2.8h */
		0x0e62c026u, /* smull v6.4s, v1.4h, v2.4h */
		0x4e628026u, /* smlal2 v6.4s, v1.8h, v2.8h */
		0x0e212827u, /* xtn v7.8b, v1.8h */
		0x4f1c8427u, /* shrn2 v7.8h, v1.4s, #4 */
		0x4f148c28u, /* rshrn2 v8.8h, v1.4s, #12 */
		0x6ea28c29u, /* cmeq v9.4s, v1.4s, v2.4s */
		0x4e62342au, /* cmgt v10.8h, v1.8h, v2.8h */
		0x6e223c2bu, /* cmhs v11.16b, v1.16b, v2.16b */
		0x4ea28c2cu, /* cmtst v12.4s, v1.4s, v2.4s */
		0x4ea0a82du, /* cmlt v13.4s, v1.4s, #0 */
		0x4d40c80eu, /* ld1r {v14.4s}, [x0] */
		0x4e82942fu, /* sdot v15.4s, v1.16b, v2.16b */
		0x2e829430u, /* udot v16.2s, v1.8b, v2.8b */
		0x4f82e831u, /* sdot v17.4s, v1.16b, v2.4b[2] */
		0x2fa2e832u, /* udot v18.2s, v1.8b, v2.4b[3] */
		0x4e819421u, /* sdot v1.4s, v1.16b, v1.16b */
		0x4e042023u, /* tbl v3.16b, {v1.16b-v2.16b}, v4.16b */
		0x0e041025u, /* tbx v5.8b, {v1.16b}, v4.8b */
		0x6ea44426u, /* ushl v6.4s, v1.4s, v4.4s */
		0x4e644427u, /* sshl v7.8h, v1.8h, v4.8h */
		0x4f3b1428u, /* ssra v8.4s, v1.4s, #5 */
		0x6f1d1429u, /* usra v9.8h, v1.8h, #3 */
		0x4fa2802au, /* mul v10.4s, v1.4s, v2.s[1] */
		0x6f82082bu, /* mla v11.4s, v1.4s, v2.s[2] */
		0x6f72402cu, /* mls v12.8h, v1.8h, v2.h[3] */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	uint32_t sample = 0x13579bdfu;
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, &sample, sizeof(sample), nullptr) == C64_OK);
	ref->context.x[0] = 0x50000;
	ref->context.x[1] = 0x12345678u;
	ref->context.v[1] = (c64_vector128){UINT64_C(0x8001fffe7fff0003), UINT64_C(0x123456789abcdef0)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0x7fff00028000fffd), UINT64_C(0xfedcba9876543210)};
	ref->context.v[4] = (c64_vector128){UINT64_C(0xfe031f002107fc02), UINT64_C(0xe01005ff01081520)};
	ref->context.v[5] = (c64_vector128){UINT64_C(0xaabbccddeeff0011), UINT64_C(0x2233445566778899)};
	ref->context.v[8] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
	ref->context.v[9] = (c64_vector128){UINT64_C(0x0102030405060708), UINT64_C(0x090a0b0c0d0e0f10)};
	ref->context.v[11] = (c64_vector128){UINT64_C(0x0001000200030004), UINT64_C(0x0005000600070008)};
	ref->context.v[12] = (c64_vector128){UINT64_C(0x1000200030004000), UINT64_C(0x5000600070008000)};
	ref->context.v[15] = (c64_vector128){UINT64_C(0x0000001100000022), UINT64_C(0x0000003300000044)};
	ref->context.v[16] = (c64_vector128){UINT64_C(0x0000005500000066), UINT64_C(0xdeadbeefcafebabe)};
	ref->context.v[17] = (c64_vector128){UINT64_C(0xfffffff00000000f), UINT64_C(0x1111111122222222)};
	ref->context.v[18] = (c64_vector128){UINT64_C(0x0000100000002000), UINT64_C(0x3333333344444444)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 128});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 128});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	if (!(jit->jit->flags & C64_RVV))
		C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);

	/* Vector FP extensions: elem mul/fma/fms, fdiv, fcvtl/fcvtn, scvtf/ucvtf/fcvtzs/fcvtzu, fcmp. */
	const uint32_t fp_ext[] = {
		0x4f829023u, /* fmul v3.4s, v1.4s, v2.s[0] */
		0x4fa21023u, /* fmla v3.4s, v1.4s, v2.s[1] */
		0x4f825823u, /* fmls v3.4s, v1.4s, v2.s[2] */
		0x6e22fc24u, /* fdiv v4.4s, v1.4s, v2.4s */
		0x0e617825u, /* fcvtl v5.2d, v1.2s */
		0x4e617826u, /* fcvtl2 v6.2d, v1.4s */
		0x0e6168a7u, /* fcvtn v7.2s, v5.2d */
		0x4e6168c7u, /* fcvtn2 v7.4s, v6.2d */
		0x4e21d908u, /* scvtf v8.4s, v8.4s */
		0x6e21d929u, /* ucvtf v9.4s, v9.4s */
		0x4ea1b82au, /* fcvtzs v10.4s, v1.4s */
		0x6ea1b82bu, /* fcvtzu v11.4s, v1.4s */
		0x4e22e42cu, /* fcmeq v12.4s, v1.4s, v2.4s */
		0x6ea2e42du, /* fcmgt v13.4s, v1.4s, v2.4s */
		0x6e22e42eu, /* fcmge v14.4s, v1.4s, v2.4s */
		0x4ea0e82fu, /* fcmlt v15.4s, v1.4s, #0.0 */
		0x6e22d42du, /* faddp v13.4s, v1.4s, v2.4s */
		0x6e62d42eu, /* faddp v14.2d, v1.2d, v2.2d */
		0x6ea1f82fu, /* fsqrt v15.4s, v1.4s */
		0x4e22c430u, /* fmaxnm v16.4s, v1.4s, v2.4s */
		0x4ea2c431u, /* fminnm v17.4s, v1.4s, v2.4s */
		0x0e617821u, /* fcvtl v1.2d, v1.2s (aliasing d==n) */
		0xd4000001u,
	};
	for (int fast = 0; fast < 2; ++fast) {
		ref = c64_test_chain_program(0x40000, fp_ext, C64_COUNT(fp_ext));
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.v[1] = (c64_vector128){UINT64_C(0x404000003fc00000), UINT64_C(0x4120000040a00000)};
		ref->context.v[2] = (c64_vector128){UINT64_C(0x400000003f800000), UINT64_C(0x408000003f000000)};
		ref->context.v[8] = (c64_vector128){UINT64_C(0xfffffff600000005), UINT64_C(0x0000002affffff9c)};
		ref->context.v[9] = (c64_vector128){UINT64_C(0x0000000300000007), UINT64_C(0x0000010000000000)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		if (fast)
			jit->jit->desktop = true;
		a = c64_engine_run(ref, (c64_budget){true, 64});
		b = c64_engine_run(jit, fast ? (c64_budget){false, 0} : (c64_budget){true, 64});
		C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		if (!fast)
			C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		if (!(jit->jit->flags & C64_RVV))
			C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void strict_align_direct_va_exec(void) {
	c64_test_begin("C64_STRICT_ALIGN Direct-VA unaligned scalar & Q loads/stores match interpreter");
	const uint32_t prog[] = {
		0xf8401002u, /* ldur x2, [x0, #1] */
		0xb8403003u, /* ldur w3, [x0, #3] */
		0xb8805004u, /* ldursw x4, [x0, #5] */
		0x78401005u, /* ldurh w5, [x0, #1] */
		0x78803006u, /* ldursh x6, [x0, #3] */
		0xf8001022u, /* stur x2, [x1, #1] */
		0xb8009023u, /* stur w3, [x1, #9] */
		0x7800d025u, /* sturh w5, [x1, #13] */
		0x3cc01000u, /* ldur q0, [x0, #1] */
		0x3c811020u, /* stur q0, [x1, #17] */
		0x3cc04018u, /* ldur q24, [x0, #4] (4B-aligned Q load) */
		0x3c804038u, /* stur q24, [x1, #4] (4B-aligned Q store) */
		0x4c402014u, /* ld1 {v20.16b-v23.16b}, [x0] (4-reg LD1) */
		0x4c002034u, /* st1 {v20.16b-v23.16b}, [x1] (4-reg ST1) */
		0xf9400607u, /* ldr x7, [x16, #8] (aligned, spilled base -> R_T0) */
		0xf9000627u, /* str x7, [x17, #8] */
		0xb8726a08u, /* ldr w8, [x16, x18] (aligned computed base) */
		0xb8326a28u, /* str w8, [x17, x18] */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {8192}}, 3) == C64_OK);
	uint8_t src[64];
	for (unsigned i = 0; i < sizeof(src); ++i)
		src[i] = (uint8_t)(0x80u + i * 13u);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, src, sizeof(src), nullptr) == C64_OK);
	ref->context.x[0] = 0x50000;
	ref->context.x[1] = 0x51000;
	ref->context.x[16] = 0x50000;
	ref->context.x[17] = 0x51020;
	ref->context.x[18] = 16;
	for (int exact = 0; exact < 2; ++exact) {
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		setenv("CRAFT64_TEST_STRICT_ALIGN", "1", 1);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.jit_stats = exact != 0;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		unsetenv("CRAFT64_TEST_STRICT_ALIGN");
		c64_engine *ref_run = nullptr;
		C64_REQUIRE(c64_engine_clone(ref, &ref_run) == C64_OK);
		c64_report_view a = c64_engine_run(ref_run, (c64_budget){true, 32});
		c64_report_view b = c64_engine_run(jit, (c64_budget){exact != 0, 32});
		C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
		if (exact)
			C64_CHECK(c64_engine_jit_stats(jit).direct_faults == 0);
		C64_CHECK(!memcmp(ref_run->context.x, jit->context.x, sizeof(ref_run->context.x)));
		C64_CHECK(!memcmp(ref_run->context.v, jit->context.v, sizeof(ref_run->context.v)));
		uint8_t want[64], got[64];
		C64_REQUIRE(c64_vm_read(ref_run->vm, 0x51000, want, sizeof(want), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(jit->vm, 0x51000, got, sizeof(got), nullptr) == C64_OK);
		C64_CHECK(!memcmp(want, got, sizeof(want)));
		c64_engine_destroy(ref_run);
		c64_engine_destroy(jit);
	}
	c64_engine_destroy(ref);
}

static void fp_fz_dn_case(const char *label, const uint32_t *prog, unsigned n, uint32_t fpcr,
						const c64_vector128 *v_init, size_t nv, bool require_no_bail) {
	c64_test_begin(label);
	c64_engine *ref = c64_test_chain_program(0x40000, prog, n), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.fpcr = fpcr;
	ref->context.x[7] = 4;
	for (size_t k = 0; k < nv; ++k)
		ref->context.v[k] = v_init[k];
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 256});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL &&
			a.pc.value == b.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.nzcv == jit->context.nzcv);
	C64_CHECK(ref->context.fpcr == jit->context.fpcr);
	C64_CHECK(ref->context.fpsr == jit->context.fpsr);
	if (require_no_bail) {
		c64_jit_block *blk = c64_jit_find(jit, (c64_guest_pc){0x40000}, nullptr);
		C64_CHECK(blk && blk->rx.base && (blk->key.flags & C64_FP_FZ) && !blk->guard_fails);
		C64_CHECK(!c64_engine_jit_stats(jit).instruction_helper_calls);
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void fp_fz_dn_jit_exec(void) {
	/* 1. Normal scalar + vector FP loop stays 100% inside C64_FP_FZ JIT without bailing. */
	const uint32_t normal_loop[] = {
		0x1e212800u, /* fadd s0, s0, s1 */
		0x1e630842u, /* fmul d2, d2, d3 */
		0x4e25d484u, /* fadd v4.4s, v4.4s, v5.4s */
		0x4e66cc84u, /* fmla v4.2d, v4.2d, v6.2d */
		0x4e25f487u, /* fmax v7.4s, v4.4s, v5.4s */
		0x4e25e488u, /* fcmeq v8.4s, v4.4s, v5.4s */
		0x1e380001u, /* fcvtzs w1, s0 */
		0x1e212000u, /* fcmp s0, s1 */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54fffee1u, /* b.ne -36 */
		0xd4000001u, /* svc #0 */
	};
	const c64_vector128 normal_v[8] = {
		[0] = {0x3fc00000u, 0},                                      /* s0 = 1.5f */
		[1] = {0x40200000u, 0},                                      /* s1 = 2.5f */
		[2] = {0x3ff8000000000000ULL, 0},                            /* d2 = 1.5 */
		[3] = {0x3ff4000000000000ULL, 0},                            /* d3 = 1.25 */
		[4] = {0x3fc000003f800000ULL, 0x4000000040200000ULL},        /* v4.4s */
		[5] = {0x3f8000003f800000ULL, 0x3f8000003f800000ULL},        /* v5.4s = 1.0f */
		[6] = {0x3ff0000000000000ULL, 0x3ff0000000000000ULL},        /* v6.2d = 1.0 */
	};
	fp_fz_dn_case("FPCR.FZ normal scalar and vector FP loop stays in JIT",
				normal_loop, C64_COUNT(normal_loop), 0x01000000u, normal_v, 8, true);
	fp_fz_dn_case("FPCR.DN normal scalar and vector FP loop stays in JIT",
				normal_loop, C64_COUNT(normal_loop), 0x02000000u, normal_v, 8, true);
	fp_fz_dn_case("FPCR.FZ|DN normal scalar and vector FP loop stays in JIT",
				normal_loop, C64_COUNT(normal_loop), 0x03000000u, normal_v, 8, true);

	/* 2. Subnormal input, exact subnormal output (Sterbenz fsub & min_normal * 0.5),
		and vector subnormals under FPCR.FZ match interpreter bit-for-bit. */
	const uint32_t subnorm_ops[] = {
		0x1e212800u, /* fadd s0, s0, s1 (subnormal input s0 -> IDC) */
		0x1e233842u, /* fsub s2, s2, s3 (exact subnormal output -> UFC, flush to 0) */
		0x1e250884u, /* fmul s4, s4, s5 (min_normal * 0.5 exact subnormal -> UFC, flush) */
		0x1e2020c8u, /* fcmp s6, #0.0 (subnormal input -> equal to 0, Z=1, IDC) */
		0x4ea9d508u, /* fsub v8.4s, v8.4s, v9.4s (vector exact subnormal output) */
		0x4e21e4cbu, /* fcmeq v11.4s, v6.4s, v1.4s (vector subnormal compare) */
		0x1e2800c2u, /* fcvtps w2, s6 (+subnormal -> 0 under FZ instead of 1) */
		0x1e24c0ccu, /* frintp s12, s6 (+subnormal -> 0.0 under FZ instead of 1.0) */
		0xd4000001u, /* svc #0 */
	};
	const c64_vector128 subnorm_v[12] = {
		[0] = {0x00000001u, 0},                                      /* +min subnormal f32 */
		[1] = {0x00000000u, 0},                                      /* +0.0f */
		[2] = {0x00800005u, 0},                                      /* min_normal + 5 ulp */
		[3] = {0x00800000u, 0},                                      /* min_normal */
		[4] = {0x00800000u, 0},                                      /* min_normal */
		[5] = {0x3f000000u, 0},                                      /* 0.5f */
		[6] = {0x00000003u, 0},                                      /* +subnormal f32 */
		[8] = {0x0080000500800003ULL, 0x3f80000000800001ULL},        /* v8.4s */
		[9] = {0x0080000000800000ULL, 0x3f80000000800000ULL},        /* v9.4s */
	};
	fp_fz_dn_case("FPCR.FZ subnormal inputs and exact subnormal outputs match interpreter",
				subnorm_ops, C64_COUNT(subnorm_ops), 0x01000000u, subnorm_v, 12, false);

	/* 3. qNaN payload canonicalization under FPCR.DN (including vector frintn). */
	const uint32_t dn_ops[] = {
		0x1e212800u, /* fadd s0, s0, s1 (qNaN with custom payload -> default NaN) */
		0x4e218842u, /* frintn v2.4s, v2.4s (vector qNaN -> default NaN under DN) */
		0x1e214863u, /* fmax s3, s3, s1 */
		0xd4000001u, /* svc #0 */
	};
	const c64_vector128 dn_v[4] = {
		[0] = {0x7fc12345u, 0},
		[1] = {0x3f800000u, 0},
		[2] = {0x7fc543213f800000ULL, 0xffc0123440000000ULL},
		[3] = {0x7fc0abcdu, 0},
	};
	fp_fz_dn_case("FPCR.DN canonicalizes qNaN payloads across scalar FP and VFRINT",
				dn_ops, C64_COUNT(dn_ops), 0x02000000u, dn_v, 4, false);
	fp_fz_dn_case("FPCR.FZ|DN canonicalizes qNaN payloads across scalar FP and VFRINT",
				dn_ops, C64_COUNT(dn_ops), 0x03000000u, dn_v, 4, false);

	/* 4. Dynamic FPCR switching: 0 -> FZ -> DN -> RP(0x00400000) -> 0. */
	const uint32_t switch_ops[] = {
		0x1e213802u, /* fsub s2, s0, s1 (FPCR=0: keeps exact subnormal 5) */
		0xd2a02000u, /* movz x0, #0x0100, lsl #16 (FPCR.FZ) */
		0xd51b4400u, /* msr fpcr, x0 */
		0x1e213803u, /* fsub s3, s0, s1 (FPCR=FZ: flushes exact subnormal to 0) */
		0xd2a00800u, /* movz x0, #0x0040, lsl #16 (FPCR.RMode=RP) */
		0xd51b4400u, /* msr fpcr, x0 */
		0x1e252886u, /* fadd s6, s4, s5 (RP rounds up) */
		0xd51b441fu, /* msr fpcr, xzr (back to 0) */
		0x1e213807u, /* fsub s7, s0, s1 (FPCR=0 again: exact subnormal 5) */
		0xd4000001u, /* svc #0 */
	};
	const c64_vector128 switch_v[6] = {
		[0] = {0x00800005u, 0},
		[1] = {0x00800000u, 0},
		[4] = {0x3f800000u, 0}, /* 1.0f */
		[5] = {0x33000000u, 0}, /* 2^-25 (rounds up under RP, down under RN) */
	};
	fp_fz_dn_case("Dynamic FPCR transitions across 0, FZ, RP and back to 0",
				switch_ops, C64_COUNT(switch_ops), 0u, switch_v, 6, false);
}

static void non_rvv_ldst_vfrint_imm_exec(void) {
	c64_test_begin("non-RVV LD2/LD3/LD4/ST2/ST3/ST4, VFRINT*, and ORR/BIC #imm match interpreter");
	/* 1. Interleaved LD2/3/4 and ST2/3/4 (unrolled lanes<=4, loop lanes>=8, 8B clear-hi, post-inc). */
	const uint32_t ldst_prog[] = {
		0x4cdf0800u, /* ld4 {v0.4s-v3.4s}, [x0], #64 */
		0x4c9f0820u, /* st4 {v0.4s-v3.4s}, [x1], #64 */
		0x4c408004u, /* ld2 {v4.16b-v5.16b}, [x0] */
		0x4c008024u, /* st2 {v4.16b-v5.16b}, [x1] */
		0x4c404408u, /* ld3 {v8.8h-v10.8h}, [x0] */
		0x4c004428u, /* st3 {v8.8h-v10.8h}, [x1] */
		0x0c40880cu, /* ld2 {v12.2s-v13.2s}, [x0] */
		0x0c00882cu, /* st2 {v12.2s-v13.2s}, [x1] */
		0x4c400c10u, /* ld4 {v16.2d-v19.2d}, [x0] */
		0x4c000c30u, /* st4 {v16.2d-v19.2d}, [x1] */
		0x4f003654u, /* orr v20.4s, #0x12, lsl #8 */
		0x6f015695u, /* bic v21.4s, #0x34, lsl #16 */
		0x4f0296b6u, /* orr v22.8h, #0x55 */
		0x6f05b557u, /* bic v23.8h, #0xaa, lsl #8 */
		0xd4000001u,
	};
	c64_engine *ref = c64_test_chain_program(0x40000, ldst_prog, C64_COUNT(ldst_prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {8192}}, 3) == C64_OK);
	uint8_t src[192];
	for (unsigned i = 0; i < sizeof(src); ++i)
		src[i] = (uint8_t)(0x11u + i * 7u);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, src, sizeof(src), nullptr) == C64_OK);
	ref->context.x[0] = 0x50000;
	ref->context.x[1] = 0x51000;
	ref->context.v[12] = (c64_vector128){UINT64_C(0xdeadbeefcafebabe), UINT64_C(0x123456789abcdef0)};
	ref->context.v[13] = (c64_vector128){UINT64_C(0xdeadbeefcafebabe), UINT64_C(0xfedcba9876543210)};
	ref->context.v[20] = (c64_vector128){UINT64_C(0x0000000100000002), UINT64_C(0x8000000340000004)};
	ref->context.v[21] = (c64_vector128){UINT64_C(0xffffffffffffffff), UINT64_C(0x0034000000ff0000)};
	ref->context.v[22] = (c64_vector128){UINT64_C(0x1000200030004000), UINT64_C(0x00aa00aa00aa00aa)};
	ref->context.v[23] = (c64_vector128){UINT64_C(0xffffaaaa55550000), UINT64_C(0xaaaa5555ffff1234)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 64});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 64});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	uint8_t out_ref[192] = {0}, out_jit[192] = {0};
	C64_REQUIRE(c64_vm_read(ref->vm, 0x51000, out_ref, sizeof(out_ref), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x51000, out_jit, sizeof(out_jit), nullptr) == C64_OK);
	C64_CHECK(!memcmp(out_ref, out_jit, sizeof(out_ref)));
	if (!(jit->jit->flags & C64_RVV))
		C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);

	/* 2. Vector FRINT* (all 7 rounding modes, .4s and .2d, ties, -0.0, inf, huge, qNaN). */
	const uint32_t frint_prog[] = {
		0x4e21882au, /* frintn v10.4s, v1.4s */
		0x4e21982bu, /* frintm v11.4s, v1.4s */
		0x4ea1882cu, /* frintp v12.4s, v1.4s */
		0x4ea1982du, /* frintz v13.4s, v1.4s */
		0x6e21882eu, /* frinta v14.4s, v1.4s */
		0x6e21982fu, /* frintx v15.4s, v1.4s */
		0x6ea19830u, /* frinti v16.4s, v1.4s */
		0x4e619851u, /* frintm v17.2d, v2.2d */
		0x4ee18852u, /* frintp v18.2d, v2.2d */
		0x6e618853u, /* frinta v19.2d, v2.2d */
		0xd4000001u,
	};
	const c64_vector128 f32_cases[] = {
		/* +1.5f, -1.5f, +2.5f, -2.5f */
		{UINT64_C(0xbfc000003fc00000), UINT64_C(0xc020000040200000)},
		/* -0.25f, -0.0f, +inf, 2^24+0 */
		{UINT64_C(0x80000000be800000), UINT64_C(0x4b8000007f800000)},
		/* -inf, +0.0f, -2^23, qNaN */
		{UINT64_C(0x00000000ff800000), UINT64_C(0x7fc12345cb000000)},
	};
	const c64_vector128 f64_cases[] = {
		/* +1.5, -2.5 */
		{UINT64_C(0x3ff8000000000000), UINT64_C(0xc004000000000000)},
		/* -0.5, -inf */
		{UINT64_C(0xbfe0000000000000), UINT64_C(0xfff0000000000000)},
		/* 2^53, -0.0 */
		{UINT64_C(0x4340000000000000), UINT64_C(0x8000000000000000)},
	};
	for (size_t c = 0; c < C64_COUNT(f32_cases); ++c) {
		for (int fast = 0; fast < 2; ++fast) {
			if (fast && c == 2)
				continue; /* qNaN payload preservation only guaranteed in strict FP */
			ref = c64_test_chain_program(0x40000, frint_prog, C64_COUNT(frint_prog));
			C64_REQUIRE(ref);
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			ref->context.v[1] = f32_cases[c];
			ref->context.v[2] = f64_cases[c];
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
			C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
			if (fast)
				jit->jit->desktop = true;
			a = c64_engine_run(ref, (c64_budget){true, 64});
			b = c64_engine_run(jit, fast ? (c64_budget){false, 0} : (c64_budget){true, 64});
			C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
			C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
			if (!fast)
				C64_CHECK(ref->context.fpsr == jit->context.fpsr);
			if (!(jit->jit->flags & C64_RVV) && c == 0)
				C64_CHECK(c64_engine_jit_stats(jit).fallbacks == 0);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
}

static void non_rvv_inline_mem_str_exec(void) {
	c64_test_begin("inline scalar/RVV small-mem & string thunks (alignment, n=0..256, overlap, NUL)");
	const uint32_t prog[] = {
		0x94000002u, /* 0x40000: bl 0x40008 (thunk target) */
		0xd4000001u, /* 0x40004: svc #0 */
		0xd65f03c0u, /* 0x40008: ret */
	};
	const uint64_t base = 0x60000;
	const uint16_t mem_kinds[] = {C64_LIBC_MEMCPY, C64_LIBC_MEMMOVE, C64_LIBC_MEMSET,
									C64_LIBC_BZERO, C64_LIBC_MEMCMP};
	const size_t sizes[] = {0, 1, 3, 7, 8, 9, 15, 16, 31, 32, 63, 64, 65, 128};
	const unsigned aligns[] = {0u, 3u}; /* 8B-aligned and unaligned (Strict-Align safe) */
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.jit_stats = false;
	for (unsigned ki = 0; ki < C64_COUNT(mem_kinds); ++ki) {
		uint16_t kind = mem_kinds[ki];
		c64_engine *jit = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(jit);
		jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{base}, {4096}}, 3) == C64_OK);
		c64_vm_register_thunk_pc(jit->vm, 0x40008, kind, false);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		for (unsigned ai = 0; ai < C64_COUNT(aligns); ++ai) {
			unsigned off = aligns[ai];
			for (unsigned si = 0; si < C64_COUNT(sizes); ++si) {
				size_t n = sizes[si];
				uint8_t page[1024];
				for (size_t i = 0; i < sizeof(page); ++i)
					page[i] = (uint8_t)(0x21u + (i * 17u) % 213u);
				if (kind == C64_LIBC_MEMCPY || kind == C64_LIBC_MEMMOVE) {
					uint64_t src = base + 512u + off;
					/* Test forward overlap (dst > src) on ai==1 and backward overlap on ai==0. */
					uint64_t dst = kind == C64_LIBC_MEMMOVE
										? (ai ? src + 5u : src - 11u)
										: base + 64u + off;
					C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = dst;
					jit->context.x[1] = src;
					jit->context.x[2] = n;
					c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == dst);
					uint8_t got[1024];
					C64_REQUIRE(c64_vm_read(jit->vm, base, got, sizeof(got), nullptr) == C64_OK);
					memmove(page + (dst - base), page + (src - base), n);
					C64_CHECK(!memcmp(page, got, sizeof(page)));
				} else if (kind == C64_LIBC_MEMSET || kind == C64_LIBC_BZERO) {
					uint64_t dst = base + 64u + off;
					uint8_t fill = kind == C64_LIBC_BZERO ? 0u : (uint8_t)(0xa5u ^ si);
					C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) == C64_OK);
					jit->context = (c64_guest_context){.pc = {0x40000}};
					jit->context.x[0] = dst;
					if (kind == C64_LIBC_BZERO) {
						jit->context.x[1] = n;
					} else {
						jit->context.x[1] = 0x300u | fill;
						jit->context.x[2] = n;
					}
					c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
					C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
					if (kind == C64_LIBC_MEMSET)
						C64_CHECK(jit->context.x[0] == dst);
					uint8_t got[1024];
					C64_REQUIRE(c64_vm_read(jit->vm, base, got, sizeof(got), nullptr) == C64_OK);
					memset(page + 64u + off, fill, n);
					C64_CHECK(!memcmp(page, got, sizeof(page)));
				} else {
					const size_t diffs[3] = {n, 0, n > 0 ? n - 1u : 0};
					for (unsigned di = 0; di < 3u; ++di) {
						memcpy(page + 512u + off, page + 64u + off, n);
						page[512u + off + n] = (uint8_t)(page[64u + off + n] ^ 0xffu);
						int expected = 0;
						if (diffs[di] < n) {
							uint8_t a = page[64u + off + diffs[di]];
							uint8_t b = (uint8_t)(a ^ 0x25u);
							page[512u + off + diffs[di]] = b;
							expected = (int)a - (int)b;
						}
						C64_REQUIRE(c64_vm_write(jit->vm, base, page, sizeof(page), nullptr) ==
									C64_OK);
						jit->context = (c64_guest_context){.pc = {0x40000}};
						jit->context.x[0] = base + 64u + off;
						jit->context.x[1] = base + 512u + off;
						jit->context.x[2] = n;
						c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
						C64_CHECK(rv.kind == C64_EXIT_SYSCALL);
						int got = (int)(int64_t)jit->context.x[0];
						C64_CHECK((expected == 0 && got == 0) || (expected < 0 && got < 0) ||
									(expected > 0 && got > 0));
					}
				}
			}
		}
		c64_engine_destroy(jit);
	}
	/* Inline STRNCMP / STRCHR / MEMCHR including NUL, high-bit mask, and page-crossing fallback. */
	const uint16_t str_kinds[] = {C64_LIBC_STRNCMP, C64_LIBC_STRCHR, C64_LIBC_MEMCHR};
	for (unsigned ki = 0; ki < C64_COUNT(str_kinds); ++ki) {
		uint16_t kind = str_kinds[ki];
		c64_engine *jit = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(jit);
		jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{base}, {8192}}, 3) == C64_OK);
		c64_vm_register_thunk_pc(jit->vm, 0x40008, kind, false);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		uint8_t buf[64];
		memset(buf, 'k', sizeof(buf));
		if (kind == C64_LIBC_STRNCMP) {
			/* Crosses 4K boundary at base + 4096; bytes 0..19 match, byte 20 differs. */
			buf[20] = 'a';
			buf[21] = '\0';
			C64_REQUIRE(c64_vm_write(jit->vm, base + 4088u, buf, 24, nullptr) == C64_OK);
			buf[20] = 'z';
			C64_REQUIRE(c64_vm_write(jit->vm, base + 128u, buf, 24, nullptr) == C64_OK);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 4088u;
			jit->context.x[1] = base + 128u;
			jit->context.x[2] = 0u;
			c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && (int)(int64_t)jit->context.x[0] == 0);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 4088u;
			jit->context.x[1] = base + 128u;
			jit->context.x[2] = 20u;
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && (int)(int64_t)jit->context.x[0] == 0);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 4088u;
			jit->context.x[1] = base + 128u;
			jit->context.x[2] = 24u;
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && (int)(int64_t)jit->context.x[0] < 0);
		} else if (kind == C64_LIBC_STRCHR) {
			buf[15] = 'M';
			buf[16] = '\0';
			C64_REQUIRE(c64_vm_write(jit->vm, base + 4088u, buf, 20, nullptr) == C64_OK);
			/* Cross-page hit via fallback. */
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 4088u;
			jit->context.x[1] = 0x400u | (uint64_t)'M';
			c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + 4088u + 15u);
			/* Single-page hit and '\0' hit. */
			C64_REQUIRE(c64_vm_write(jit->vm, base + 64u, buf, 20, nullptr) == C64_OK);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 64u;
			jit->context.x[1] = 0u;
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + 64u + 16u);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 64u;
			jit->context.x[1] = (uint64_t)'X';
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == 0u);
		} else {
			buf[5] = '\0';
			buf[12] = 'W';
			C64_REQUIRE(c64_vm_write(jit->vm, base + 64u, buf, 20, nullptr) == C64_OK);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 64u;
			jit->context.x[1] = 0x500u | (uint64_t)'W';
			jit->context.x[2] = 0u;
			c64_report_view rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == 0u);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 64u;
			jit->context.x[1] = 0x500u | (uint64_t)'W';
			jit->context.x[2] = 13u;
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == base + 64u + 12u);
			jit->context = (c64_guest_context){.pc = {0x40000}};
			jit->context.x[0] = base + 64u;
			jit->context.x[1] = (uint64_t)'W';
			jit->context.x[2] = 12u;
			rv = c64_engine_run(jit, (c64_budget){false, 0});
			C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jit->context.x[0] == 0u);
		}
		c64_engine_destroy(jit);
	}
}

static void loop_flags_and_addr_fold_exec(void) {
	c64_test_begin("self-loop multi-flag side-exit NZCV/fault + in-place address base update");
	/* Self-loop with deferred earlier cmp+b.eq side exit before add+cmp+b.lt backedge. */
	const uint32_t loop_prog[] = {
		0xb8404401u, /* 0x40000: ldr w1, [x0], #4 */
		0x7100043fu, /* 0x40004: cmp w1, #1 */
		0x540000c0u, /* 0x40008: b.eq 0x40020 */
		0x0b010042u, /* 0x4000c: add w2, w2, w1 */
		0x91000463u, /* 0x40010: add x3, x3, #1 */
		0xeb04007fu, /* 0x40014: cmp x3, x4 */
		0x54ffff4bu, /* 0x40018: b.lt 0x40000 */
		0xd4000001u, /* 0x4001c: svc #0 (normal exit) */
		0xd4000001u, /* 0x40020: svc #0 (side exit) */
	};
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.jit_stats = false;
	for (unsigned mode = 0; mode < 3u; ++mode) {
		c64_engine *ref = c64_test_chain_program(0x40000, loop_prog, C64_COUNT(loop_prog));
		C64_REQUIRE(ref);
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
		uint32_t vals[8] = {3, 5, 7, 9, 11, 13, 15, 17};
		if (mode == 1u)
			vals[4] = 1u; /* trigger side exit on iteration 4 */
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, vals, sizeof(vals), nullptr) == C64_OK);
		/* mode 2: place x0 12 bytes before unmapped page so iteration 3 faults on ldr. */
		ref->context.x[0] = mode == 2u ? 0x50ff4u : 0x50000u;
		if (mode == 2u)
			C64_REQUIRE(c64_vm_write(ref->vm, 0x50ff4u, vals, 12, nullptr) == C64_OK);
		ref->context.x[2] = 0;
		ref->context.x[3] = 0;
		ref->context.x[4] = 8;
		ref->context.nzcv = 0x80000000u; /* distinct initial NZCV */
		c64_engine *jit = nullptr;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view a = c64_engine_run(ref, (c64_budget){false, 0});
		c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(a.kind == b.kind && a.pc.value == b.pc.value);
		C64_CHECK(ref->context.nzcv == jit->context.nzcv);
		C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* In-place address base update (add x2, x2, #32; ldur [x2, #-32]; sub sp; stp). */
	const uint32_t addr_prog[] = {
		0x91008042u, /* add x2, x2, #32 */
		0xf85e0043u, /* ldur x3, [x2, #-32] */
		0xf85e8044u, /* ldur x4, [x2, #-24] */
		0xd10083ffu, /* sub sp, sp, #32 */
		0xa90113e3u, /* stp x3, x4, [sp, #16] */
		0xa9411be5u, /* ldp x5, x6, [sp, #16] */
		0x910083ffu, /* add sp, sp, #32 */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, addr_prog, C64_COUNT(addr_prog));
	C64_REQUIRE(ref);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	const uint64_t seed[2] = {UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50100, seed, sizeof(seed), nullptr) == C64_OK);
	ref->context.x[2] = 0x50100;
	ref->context.sp = 0x50800;
	c64_engine *jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){false, 0});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == C64_EXIT_SYSCALL);
	C64_CHECK(ref->context.sp == jit->context.sp);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(jit->context.x[5] == seed[0] && jit->context.x[6] == seed[1]);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void sp_guard_preserves_prior_write(void) {
	c64_test_begin("Direct-VA SP write guard preserves earlier GPR writes overwritten later in block");
	const uint32_t prog[] = {
		0xd2800087u, /* mov x7, #4 */
		0x30000e3au, /* adr x26, #0x1c9 */
		0xd153d3bfu, /* sub sp, x29, #0x4f4, lsl #12 (underflows past 35-bit aperture) */
		0x0ea41ca4u, /* orr v4.8b, v5.8b, v4.8b */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54ffff81u, /* b.ne 0x40004 */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[7] = UINT64_C(0x91edde0343cc965f);
	ref->context.x[29] = 0x50000;
	c64_engine *jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	__atomic_store_n(&ref->vm->threaded, true, __ATOMIC_RELEASE);
	__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 512});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 512});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(a.pc.value == 0x40018 && b.pc.value == 0x40018);
	C64_CHECK(ref->context.x[7] == 0 && jit->context.x[7] == 0);
	C64_CHECK(ref->context.sp == jit->context.sp);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void non_rvv_frint_saved_nx_on_snan(void) {
	c64_test_begin("non-RVV VFRINT/scalar-NEON FP preserves incoming NX on sNaN cold bail");
	const uint32_t prog[] = {
		0x1e230284u, /* ucvtf s4, w20 (exact -> leaves fflags_pending=true, NX=0) */
		0x4ea188a1u, /* frintp v1.4s, v5.4s (lane 0=1.5f sets NX, lane 1=sNaN triggers NV bail) */
		0xd53b4426u, /* mrs x6, fpsr */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[20] = 1u; /* exact uint32 -> float */
	ref->context.v[5] =
		(c64_vector128){UINT64_C(0x7fa000013fc00000), UINT64_C(0x0000000000000000)};
	c64_engine *jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 32});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(ref->context.fpsr == 0x01u && jit->context.fpsr == 0x01u);
	C64_CHECK(ref->context.x[6] == 0x01u && jit->context.x[6] == 0x01u);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void diamond_does_not_violate_word_guards(void) {
	c64_test_begin("loop diamond skipping UPPER_ZERO write does not violate word_guards");
	const uint32_t prog[] = {
		0xd2800087u, /* mov x7, #4 */
		0x9ba87488u, /* umaddl x8, w4, w8, x29 */
		0xf9400004u, /* ldr x4, [x0] (writes 64-bit value with nonzero upper 32 bits) */
		0x5400004au, /* b.ge +8 (diamond skips ror w4) */
		0x1ad72d24u, /* ror w4, w9, w23 (32-bit write inside diamond) */
		0x3dc00401u, /* ldr q1, [x0, #16] (keeps block vector_prefix) */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54ffff41u, /* b.ne -24 (back to umaddl) */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	uint64_t val = UINT64_C(0xdeadbeef00000003);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, &val, sizeof(val), nullptr) == C64_OK);
	ref->context.x[0] = 0x50000;
	ref->context.x[4] = 5u;
	ref->context.x[8] = 7u;
	ref->context.x[29] = 11u;
	ref->context.nzcv = 0u; /* N==V -> b.ge taken */
	c64_engine *jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 256});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(jit->context.x[8] == ref->context.x[8]);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void dead_write_preserved_across_isb_exit(void) {
	c64_test_begin("rv_dead_writes preserves GPR writes before ISB cold epoch-mismatch exit");
	const uint32_t prog[] = {
		0xb20530f3u, /* orr x19, x7, #0xf80000fff80000ff */
		0xd5033fdfu, /* isb */
		0xf2830833u, /* movk x19, #0x1841 */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[7] = 0u;
	ref->context.x[19] = UINT64_C(0x2c84fc3ee0be0000);
	c64_engine *jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	__atomic_fetch_add(&jit->vm->code_epoch, 1, __ATOMIC_RELAXED);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 32});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(ref->context.x[19] == UINT64_C(0xf80000fff8001841));
	C64_CHECK(jit->context.x[19] == ref->context.x[19]);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void baseline_extended_simd_and_zero_cmp(void) {
	c64_test_begin("baseline Tier-1 extended SIMD moves/indexed loads and cmp #0 dead-flag path");
	const uint32_t prog[] = {
		0x6f04e6a8u, /* movi v8.2d, #0xff0000ff00ff00ff */
		0x4f052569u, /* movi v9.4s, #0xab, lsl #8 */
		0x6f01468au, /* mvni v10.4s, #0x34, lsl #16 */
		0x4f02e74bu, /* movi v11.16b, #0x5a */
		0x1e6f100cu, /* fmov d12, #1.5 */
		0x9e66018au, /* fmov x10, d12 */
		0x9e67014du, /* fmov d13, x10 */
		0x1e27014eu, /* fmov s14, w10 */
		0x1e2601cbu, /* fmov w11, s14 */
		0x4e181d4fu, /* mov  v15.d[1], x10 */
		0x4e183decu, /* umov x12, v15.d[1] */
		0x0e062dedu, /* smov w13, v15.h[1] */
		0x4e040d50u, /* dup  v16.4s, w10 */
		0x3ce26811u, /* ldr  q17, [x0, x2] */
		0x3ca16851u, /* str  q17, [x2, x1] */
		0xf100005fu, /* cmp  x2, #0 */
		0x54000040u, /* b.eq +8 */
		0x9100054au, /* add  x10, x10, #1 */
		0xd4200000u, /* brk  #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x60000}, {4096}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	uint64_t vec[2] = {UINT64_C(0x0123456789abcdef), UINT64_C(0xfedcba9876543210)};
	C64_REQUIRE(c64_vm_write(ref->vm, 0x60020, vec, sizeof(vec), nullptr) == C64_OK);
	ref->context.x[0] = 0x60000;
	ref->context.x[1] = 0x60080;
	ref->context.x[2] = 0x20;
	ref->context.v[15] = (c64_vector128){UINT64_C(0x1122800133445566), 0};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.compiler_workers = 1;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	jit->jit->open_budget = true;
	c64_chain_sync(jit);
	c64_frozen fr = {0};
	c64_cfg_node node = {.pc = {0x40000}};
	c64_decoded pd[C64_BLOCK_INSNS];
	bool used_single = false;
	C64_REQUIRE(c64_jit_freeze_baseline_decoded(jit, (c64_guest_pc){0x40000}, &fr, &node, pd,
												&used_single) == C64_OK);
	C64_CHECK(used_single);
	fr.baseline = true;
	c64_artifact art = {0};
	c64_guest_pc succ[2];
	unsigned succ_n = 0;
	C64_CHECK(rv_baseline_lower(&fr, &art, succ, &succ_n));
	jit->jit->host_count = 512;
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 64});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	c64_miss_reason miss = C64_MISS_COLD;
	c64_jit_block *blk = c64_jit_find(jit, (c64_guest_pc){0x40000}, &miss);
	C64_CHECK(blk && blk->baseline);
	for (unsigned r = 8; r <= 17; ++r) {
		C64_CHECK(jit->context.v[r].lo == ref->context.v[r].lo);
		C64_CHECK(jit->context.v[r].hi == ref->context.v[r].hi);
	}
	for (unsigned r = 10; r <= 13; ++r)
		C64_CHECK(jit->context.x[r] == ref->context.x[r]);
	uint64_t got[2] = {0};
	C64_REQUIRE(c64_vm_read(jit->vm, 0x600a0, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(got[0] == vec[0] && got[1] == vec[1]);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

void c64_test_non_rvv(void) {
	non_rvv_classifier_and_purity();
	vm_unmap_reclaim_prot_none();
	if (c64_native_available()) {
		non_rvv_q_fault_atomicity();
		non_rvv_scalar_neon_exec();
		non_rvv_scalar_neon_ext_exec();
		non_rvv_ldst_vfrint_imm_exec();
		non_rvv_inline_mem_str_exec();
		loop_flags_and_addr_fold_exec();
		strict_align_direct_va_exec();
		fp_fz_dn_jit_exec();
		sp_guard_preserves_prior_write();
		non_rvv_frint_saved_nx_on_snan();
		diamond_does_not_violate_word_guards();
		dead_write_preserved_across_isb_exit();
		baseline_extended_simd_and_zero_cmp();
	}
}
