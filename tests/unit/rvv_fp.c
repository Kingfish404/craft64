#include "test.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/emitter.h"
#include <stdio.h>
#include <string.h>

/* Width bits Q:scalar:sz. Register comparisons use Rn=0, Rm=1, Rd=0. */
static const uint32_t fp_widths[] = {0x50000000, 0x50400000, 0, 0x40000000, 0x40400000};
static const uint32_t fp_cmps[] = {
	0x0e21e400, 0x0ea0d800, /* FCMEQ register and zero */
	0x2e21e400, 0x2ea1e400, /* FCMGE, FCMGT */
	0x2e21ec00, 0x2ea1ec00, /* FACGE, FACGT */
	0x0ea0c800, 0x2ea0c800, 0x0ea0e800, 0x2ea0d800 /* GT, GE, LT, LE zero */
};
static const uint32_t fp_rounds[] = {
	0x0e218800, 0x0e219800, 0x0ea18800, 0x0ea19800, /* N, M, P, Z */
	0x2e218800, 0x2e219800, 0x2ea19800 /* A, X, I */
};

static const uint32_t accumulators[] = {
	0x1e6e1000, /* fmov d0, #1 */
	0x1e601001, /* fmov d1, #2 */
	0x1e621008, /* fmov d8, #4 (dirty throughout replay) */
	0x1e622800, /* fadd d0, d0, d2 */
	0x1e633821, /* fsub d1, d1, d3 */
	0x1e612800, /* fadd d0, d0, d1 */
	0x1e650804, /* fmul d4, d0, d5 */
	0x1f460020, /* fmadd d0, d1, d6, d0 */
};

static const uint32_t vector_accumulators[] = {
	0x4ea01c02, /* mov v2.16b, v0.16b */
	0x4ea11c23, /* mov v3.16b, v1.16b */
	0x6e21dc04, /* fmul v4.4s, v0.4s, v1.4s */
	0x4e21cc02, /* fmla v2.4s, v0.4s, v1.4s */
	0x4ea4cc03, /* fmls v3.4s, v0.4s, v4.4s */
	0x4e25d466, /* fadd v6.4s, v3.4s, v5.4s */
};

static void batch_form(c64_frozen *r, const uint32_t *ops, unsigned n, unsigned guards,
						unsigned copies) {
	memcpy(r->key.source, ops, n * sizeof(*ops));
	r->key.count = n;
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	C64_REQUIRE(a.cold_offset && a.cold_offset / 4 < a.word_count);
	unsigned reads = 0, moves = 0, calls = 0;
	for (unsigned i = 0; i < a.cold_offset / 4; ++i) {
		uint32_t w = a.words[i];
		if (w == rv_csr(R_A0, 2, 0, 1)) {
			++reads;
			C64_REQUIRE(i + 2 < a.cold_offset / 4);
			C64_CHECK(a.words[i + 1] == rv_i(RV_IMM, R_T1, 7, R_A0, 0x1e));
			C64_CHECK(a.words[i + 2] == rv_b(1, R_T1, 0, 0));
		}
		moves += (w & ~(31u << 7)) == rv_float(RV_FSGNJ, 1, 0, 0, 29, 29);
	}
	uint32_t target = 0;
	for (unsigned i = 0; i < a.reloc_count; ++i) {
		c64_reloc rloc = a.relocs[i];
		if (a.words[rloc.offset / 4] == rv_j(R_T0, 0)) {
			C64_CHECK(rloc.offset >= a.cold_offset && rloc.target >= a.cold_offset);
			C64_CHECK(!calls || rloc.target == target);
			target = rloc.target;
			++calls;
		}
	}
	C64_CHECK(reads == guards && calls == guards && moves == copies);
}

/* Synthetic dataflows, not recorded instruction traces. Each product has
	a distinct destination so it remains available until the tininess test. */
static void scalar_load_stream(bool cactus, bool execute) {
	uint32_t ops[49];
	unsigned n = 0;
	for (unsigned j = 0; j < 8; ++j) {
		if (cactus) {
			ops[n++] = 0xfc5f8002; /* ldur d2, [x0, #-8] */
			ops[n++] = 0x1e620828u | j; /* fmul d8+j, d1, d2 */
			ops[n++] = 0x1e614103u | (j << 5); /* fneg d3, d8+j */
			ops[n++] = 0x1e60c064; /* fabs d4, d3 */
			ops[n++] = 0x1e604085; /* fmov d5, d4 */
			ops[n++] = 0x1e652800; /* fadd d0, d0, d5 */
		} else {
			ops[n++] = 0xfd400002u | (j << 10); /* ldr d2, [x0, #8*j] */
			ops[n++] = 0x1e622800; /* fadd d0, d0, d2 */
			ops[n++] = 0xfd402003u | (j << 10); /* ldr d3, [x0, #64+8*j] */
			ops[n++] = 0x1e633801; /* fsub d1, d0, d3 */
			ops[n++] = 0xfd404004u | (j << 10); /* ldr d4, [x0, #128+8*j] */
			ops[n++] = 0x1e640828u | j; /* fmul d8+j, d1, d4 */
		}
	}
	unsigned pc = cactus ? 0x40000u : 0x1b9cu;
	if (!execute) {
		c64_test_begin("Scalar FP streams batch across guarded loads and sign moves");
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.pc = {pc}, .generation = 1, .mapping_epoch = 1, .count = n,
								.abi = C64_NATIVE_ABI, .flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
									C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_INDEX_GUARD}};
		r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
		memcpy(r.key.source, ops, n * sizeof(*ops));
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned count, reads = 0;
		C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		for (unsigned i = 0; i < a.cold_offset / 4; ++i)
			reads += (a.words[i] & ~(31u << 7)) == rv_csr(0, 2, 0, 1);
		printf("Synthetic %s n=%u hot=%u frflags=%u relocs=%u\n", cactus ? "cactus" : "lbm 0x1b9c",
				n, a.cold_offset / 4, reads, a.reloc_count);
		C64_CHECK(reads == (cactus ? 2u : 1u));
		C64_CHECK(a.cold_offset / 4 <= (cactus ? 180u : 144u));
		return;
	}
	c64_test_begin("Scalar FP load streams preserve every D result and sticky FPSR");
	ops[n] = 0xd4000001;
	c64_engine *ref = c64_test_chain_program(pc, ops, n + 1), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	uint64_t data[25];
	for (unsigned i = 0; i < C64_COUNT(data); ++i)
		data[i] = UINT64_C(0x3ff0000000000001) + ((uint64_t)i << 47);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, data, sizeof(data), nullptr) == C64_OK);
	ref->context.x[0] = 0x52008;
	ref->context.v[1].lo = data[0];
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, n + 1});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && actual.kind == first.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr && (jit->context.fpsr & 16u));
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){pc}, nullptr);
	C64_CHECK(b && b->rx.base && b->key.count >= n && !b->guard_fails);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void fp_register_forms(void) {
	c64_test_begin("FPCR and FPSR are BASE system reads and MRS FPSR prevents loop flag deferral");
	c64_origin origins[] = {
		{.opcode = C64_OP_SIMD, .word = 0xd53b4400},
		{.opcode = C64_OP_SIMD, .word = 0xd53b4421},
	};
	c64_ir u = {.entry = {0x40000}, .origins = origins, .instructions = 2, .vector_prefix = 2,
				.term = {.tag = C64_CONDITIONAL, .target = {0x40000}}};
	c64_artifact a = {.key.flags = C64_CHAIN | C64_RVV | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET};
	rv_emitter e = {.art = &a, .unit = &u, .chain = true};
	for (unsigned i = 0; i < C64_COUNT(origins); ++i) {
		c64_helper h;
		C64_REQUIRE(c64_helper_classify(origins[i].word, &h));
		C64_CHECK(h.features == C64_FEATURE_BASE && rv_v_scalar_fp_form(&h));
		C64_CHECK(h.effects.write_gpr == (1u << i));
	}
	rv_plan_vector_loop(&e, &u);
	C64_CHECK(!e.loop_defers_fflags && !e.loop_defers_vxsat);
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_CHAIN | C64_RVV, .count = 4,
							.source = {0xd53b4400, 0xd53b4421, 0xd53b441f, 0xd53b443f}}};
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	c64_guest_pc edges[2];
	unsigned count, fpcr = 0, fpsr = 0;
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	for (unsigned i = 0; i < a.cold_offset / 4; ++i) {
		fpcr += a.words[i] == rv_i(RV_LOAD, R_A0, 6, R_T6, offsetof(c64_guest_context, fpcr));
		fpsr += a.words[i] == rv_i(RV_LOAD, R_A0, 6, R_T6, offsetof(c64_guest_context, fpsr));
	}
	C64_CHECK(fpcr == 1 && fpsr == 1);
}

static void stride_bounds(void) {
	c64_test_begin("Loop flag and aperture planners reject SUB with INT64_MIN stride");
	/* Exercise the planners directly so folding cannot normalize the SUB. */
	c64_ir_op ops[] = {
		{.tag = C64_IR_IMPORT, .type = C64_I64, .dst = 1, .reg = 0},
		{.tag = C64_IR_ADDRESS, .type = C64_ADDRESS, .dst = 2, .a = 1},
		{.tag = C64_IR_LOAD, .type = C64_I64, .dst = 3, .a = 2, .size = 8},
		{.tag = C64_IR_CONST, .type = C64_I64, .dst = 4},
		{.tag = C64_IR_SUB, .type = C64_I64, .dst = 5, .a = 1, .b = 4},
		{.tag = C64_IR_WRITE, .type = C64_I64, .reg = 0, .a = 5},
		{.tag = C64_IR_IMPORT, .type = C64_I64, .dst = 6, .reg = 5},
		{.tag = C64_IR_FLAGS, .type = C64_I64, .mode = 1, .a = 5, .b = 6},
	};
	uint32_t defs[] = {0, 1, 2, 3, 4, 6}, exits[33];
	c64_ir u = {.ops = ops, .definitions = defs, .count = C64_COUNT(ops), .values = C64_COUNT(defs),
				.entry = {0x40000}, .term = {.tag = C64_CONDITIONAL, .target = {0x40000}, .condition = C64_EQ}};
	for (unsigned pass = 0; pass < 2; ++pass) {
		ops[3].imm = pass ? (UINT64_C(1) << 63) : 16;
		c64_artifact a = {.key.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_OPEN_BUDGET,
						.host = {[0] = R_A5, [5] = R_A6}};
		size_t emark = 0;
		rv_emitter *ep = rv_emitter_alloc(&u, &a, &emark);
		C64_REQUIRE(ep != nullptr);
		ep->fused = true;
		ep->flag_op = 7;
		ep->guarded[2] = true;
		ep->locations[4] = R_A5;
		ep->locations[5] = R_A6;
		rv_plan_loop_flag(ep, &u);
		C64_CHECK(ep->loop_flag_delta == (pass ? 0 : -16));
		C64_CHECK(rv_entry_guards(ep, &u, exits) == 1);
		C64_CHECK(ep->stride_proven == !pass && ep->pass1_guards == 1 - pass);
		rv_emitter_free(ep, emark);
	}
}

void c64_test_rvv_fp_forms(void) {
	fp_register_forms();
	scalar_load_stream(false, false);
	scalar_load_stream(true, false);
	stride_bounds();
	c64_test_begin("RVV mask compares, rounding, scalar arithmetic and D shifts compile and validate");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_RVV | C64_CHAIN}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	for (unsigned w = 0; w < C64_COUNT(fp_widths); ++w) {
		r.key.count = 0;
		if (w < 2) {
			uint32_t sz = fp_widths[w] & (1u << 22);
			r.key.source[r.key.count++] = 0x1e218802 | sz; /* fnmul */
			r.key.source[r.key.count++] = 0x7ea1d443 | sz; /* fabd */
			r.key.source[r.key.count++] = 0x7f410463; /* ushr d3, d3, #63 */
			r.key.source[r.key.count++] = 0x7f400464; /* ushr d4, d3, #64 */
		} else {
			for (unsigned k = 0; k < C64_COUNT(fp_rounds); ++k)
				r.key.source[r.key.count++] = fp_widths[w] | fp_rounds[k];
		}
		for (unsigned k = 0; k < C64_COUNT(fp_cmps); ++k)
			r.key.source[r.key.count++] = fp_widths[w] | fp_cmps[k];
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned count;
		C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
		C64_CHECK(c64_artifact_validate(&a) == C64_OK);
	}
	c64_helper h;
	C64_CHECK(!c64_helper_classify(0x6ea18800, &h)); /* reserved U:23:12 = 110 */
	C64_CHECK(!rv_vector_word(rv_vop(18, FVV, 0, 1, 1) & ~(1u << 25))); /* masked write to v0 */
	C64_CHECK(!rv_vector_word(rv_vop(18, FVV, 2, 1, 2) & ~(1u << 25))); /* unsigned conversion */

	/* QEMU cannot reproduce the X100 lost-fflags erratum. Check both
		directions explicitly, including FRINTX's pending vector NX. */
	r.key.count = 3;
	r.key.source[0] = 0x9e230002; /* ucvtf s2, x0 */
	r.key.source[1] = 0x6e219803; /* frintx v3.4s, v0.4s */
	r.key.source[2] = 0x1e218804; /* fnmul s4, s0, s1 */
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count, barriers = 0;
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	for (unsigned i = 0; i < a.word_count; ++i)
		barriers += a.words[i] == rv_csr(0, 2, 0, 1);
	C64_CHECK(barriers == 2);

	c64_test_begin("Dirty scalar accumulators use one guard and write directly into cached registers");
	batch_form(&r, accumulators, C64_COUNT(accumulators), 1, 0);
	const uint32_t dirty[] = {0x1e6e1000, 0x1e612800}; /* single dirty write needs scratch */
	batch_form(&r, dirty, C64_COUNT(dirty), 1, 1);
	const uint32_t repeat[] = {0x1e610800, 0x1e612800, 0x1e612800}; /* protect first product */
	batch_form(&r, repeat, C64_COUNT(repeat), 2, 0);
	const uint32_t five[] = {0x1e610802, 0x1e610803, 0x1e610804, 0x1e610805, 0x1e610806};
	batch_form(&r, five, C64_COUNT(five), 1, 0);
	c64_test_begin("Dirty vector FMLA and FMLS accumulators share the multiply and add guard");
	batch_form(&r, vector_accumulators, C64_COUNT(vector_accumulators), 1, 0);
	const uint32_t overwrite[] = {0x6e61dc02, 0x4e63d442}; /* keep the product until its probe */
	batch_form(&r, overwrite, C64_COUNT(overwrite), 2, 0);

	r.key.flags |= C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_SCALAR_ISA;
	c64_test_begin("Guarded Q and scalar loads preserve all pending tiny results");
	const uint32_t q_load[] = {0x6e61dc02, 0x3dc00003, 0x4e63d440};
	const uint32_t q_clobber[] = {0x6e61dc02, 0x3dc00002, 0x4e63d440};
	const uint32_t d_clobber[] = {0x1e610802, 0xfd400002, 0x1e612840};
	const uint32_t s_loads[] = {0x1e222820, 0x3d400405, 0x7d400406, 0xbd400407, 0x1e2e1008, 0x1e2828e4};
	batch_form(&r, q_load, C64_COUNT(q_load), 1, 0);
	batch_form(&r, q_clobber, C64_COUNT(q_clobber), 2, 0);
	batch_form(&r, d_clobber, C64_COUNT(d_clobber), 2, 0);
	batch_form(&r, s_loads, C64_COUNT(s_loads), 1, 0);

	c64_test_begin("Full-width MOV between vector FP groups preserves the incoming NX read");
	r.key.count = 48;
	for (unsigned i = 0; i < r.key.count; ++i)
		r.key.source[i] = vector_accumulators[i % C64_COUNT(vector_accumulators)];
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned reads = 0;
	for (unsigned i = 0; i < a.cold_offset / 4; ++i)
		reads += (a.words[i] & ~(31u << 7)) == rv_csr(0, 2, 0, 1);
	C64_CHECK(reads == 8 && a.cold_offset / 4 <= 271);

	c64_test_begin("Long in-place FP loops fit the code and relocation limits without splitting");
	const struct {
		uint32_t op;
		unsigned length, guards;
	} loops[] = {
		{0x1e612800, 128, 1}, /* fadd d0, d0, d1 */
		{0x4e61d400, 128, 1}, /* fadd v0.2d, v0.2d, v1.2d */
		{0x6e61dc00, 64, 64}, /* fmul v0.2d, v0.2d, v1.2d */
		{0x6e61fc00, 64, 64}, /* fdiv v0.2d, v0.2d, v1.2d */
	};
	for (unsigned k = 0; k < C64_COUNT(loops); ++k) {
		uint32_t ops[C64_BLOCK_INSNS];
		unsigned n = loops[k].length;
		for (unsigned i = 0; i < n; ++i)
			ops[i] = loops[k].op;
		ops[n++] = 0xf10004e7; /* subs x7, x7, #1 */
		ops[n] = 0x54000001u | (((0u - n) & 0x7ffffu) << 5); /* b.ne loop */
		batch_form(&r, ops, n + 1, loops[k].guards, 0);
	}
}

enum { IOC = 1, DZC = 2, OFC = 4, UFC = 8, IXC = 16, IDC = 128, FZ = 1u << 24, DN = 1u << 25 };
typedef enum { FP_EITHER, FP_NATIVE, FP_REPLAY } fp_path;

static void fp_run(const uint32_t *ops, unsigned count, const c64_vector128 v[static 32],
					uint32_t fpcr, uint32_t raised, fp_path path) {
	uint32_t prog[65];
	C64_REQUIRE(count < C64_COUNT(prog));
	memcpy(prog, ops, count * sizeof(*ops));
	prog[count] = 0xd4000001; /* svc #0 */
	c64_engine *ref = c64_test_chain_program(0x40000, prog, count + 1), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	memcpy(ref->context.v, v, sizeof(ref->context.v));
	ref->context.fpcr = fpcr;
	ref->context.fpsr = 0x08000000; /* Preserve QC and observe every FP exception bit. */
	ref->context.nzcv = 0x90000000;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.jit_stats = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_budget budget = {true, count + 1};
	c64_report_view first = c64_engine_run(ref, budget), actual = c64_engine_run(jit, budget);
	c64_jit_stats s = c64_engine_jit_stats(jit);
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && actual.kind == first.kind && actual.pc.value == first.pc.value);
	C64_CHECK(first.instructions == actual.instructions && actual.instructions == count + 1);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(jit->context.fpcr == fpcr && jit->context.nzcv == ref->context.nzcv);
	C64_CHECK(ref->context.fpsr == (0x08000000u | raised));
	C64_CHECK(jit->context.fpsr == ref->context.fpsr);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(s.compiled_blocks && !s.instruction_helper_calls);
	if (path == FP_NATIVE)
		C64_CHECK(!s.fallbacks && !s.fallback_instructions);
	if (path == FP_REPLAY)
		C64_CHECK(s.fallbacks && s.fallback_instructions);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void fp_differential(const uint32_t *ops, unsigned count, c64_vector128 a, c64_vector128 b,
							uint32_t fpcr, uint32_t raised, bool fast) {
	c64_vector128 v[32];
	for (unsigned r = 0; r < 32; ++r)
		v[r] = (r & 1u) ? b : a;
	fp_run(ops, count, v, fpcr, raised, fast ? FP_NATIVE : FP_EITHER);
}

static void scalar_product_difference(void) {
	c64_test_begin("FNMUL and FABD signed zero, payloads, underflow boundary, alias and batch replay");
	for (unsigned dbl = 0; dbl < 2; ++dbl) {
		uint32_t mul = 0x1e218800 | (dbl << 22), diff = 0x7ea1d400 | (dbl << 22);
		uint64_t sign = UINT64_C(1) << (dbl ? 63 : 31);
		uint64_t tiny = UINT64_C(1) << (dbl ? 52 : 23);
		uint64_t inf = sign - tiny, one = sign / 2 - tiny, two = sign / 2;
		uint64_t quiet = sign | inf | (tiny >> 1) | 0x45u;
		uint64_t upper = dbl ? 0 : UINT64_C(0x7f80000100000000);
		const uint32_t pair[] = {mul | 2, diff}; /* finish a batch in place */
		const uint32_t reverse[] = {diff | 2, mul | 1}; /* Rd == Rm */
		const struct {
			uint64_t x, y;
			uint32_t fpcr, flags;
			bool fast;
		} cases[] = {
			{0, two, 0, 0, true}, {sign, 0, 0, 0, true}, {one | sign, two, 0, 0, true},
			{inf, two, 0, 0, true}, {inf, inf, 0, IOC, false}, {0, inf, 0, IOC, false},
			{quiet, one, 0, 0, false}, {quiet, inf | 7, 0, IOC, false}, {one, quiet, DN, 0, false},
			{tiny, one - 1, 0, UFC | IXC, false}, /* rounds up to minimum normal */
			{tiny | sign, one - 1, 0, UFC | IXC, false},
			{inf - 1, two, 0, OFC | IXC, true}, {1, two, FZ, IDC, false},
			{one + 1, one + 1, 1u << 22, IXC, false},
			{one + 1, one + 1, 0, IXC, true}
		};
		for (unsigned k = 0; k < C64_COUNT(cases); ++k) {
			c64_vector128 a = {upper | cases[k].x, UINT64_MAX}, b = {upper | cases[k].y, UINT64_MAX};
			fp_differential(pair, 2, a, b, cases[k].fpcr, cases[k].flags, cases[k].fast);
			fp_differential(reverse, 2, a, b, cases[k].fpcr, cases[k].flags, cases[k].fast);
		}
		c64_vector128 a = {tiny, UINT64_MAX}, b = {one - tiny, UINT64_MAX}; /* min_normal * 0.5 */
		fp_differential(&mul, 1, a, b, 0, 0, true);
		b.lo = tiny - 1;
		fp_differential(&diff, 1, a, b, 0, 0, true); /* exact smallest subnormal */
	}
}

static void scalar_exception_masks(void) {
	c64_test_begin("All combinations of scalar UF, OF and DZ with exact or inexact division");
	for (unsigned dbl = 0; dbl < 2; ++dbl) {
		uint32_t sz = dbl << 22;
		const uint32_t ops[] = {
			0x1e210800 | sz, /* fmul s0, s0, s1 */
			0x1e230842 | sz, /* fmul s2, s2, s3 */
			0x1e251884 | sz, /* fdiv s4, s4, s5 */
			0x1e2718c6 | sz, /* fdiv s6, s6, s7 */
		};
		uint64_t sign = UINT64_C(1) << (dbl ? 63 : 31);
		uint64_t tiny = UINT64_C(1) << (dbl ? 52 : 23);
		uint64_t two = sign / 2, one = two - tiny, half = one - tiny;
		c64_vector128 v[32] = {0};
		for (unsigned r = 0; r < 8; ++r)
			v[r].hi = UINT64_MAX;
		for (unsigned bits = 0; bits < 8; ++bits) {
			v[0].lo = bits & 1u ? 3u : tiny; /* inexact vs exact subnormal */
			v[1].lo = half;
			v[2].lo = bits & 2u ? sign - tiny - 1 : one;
			v[3].lo = two;
			v[4].lo = one;
			v[5].lo = bits & 4u ? sign : one; /* -0 */
			v[6].lo = one;
			v[7].lo = two + (tiny >> 1); /* 3 */
			uint32_t raised = (bits & 1u ? UFC | IXC : 0u) | (bits & 2u ? OFC | IXC : 0u) |
								(bits & 4u ? DZC : 0u);
			fp_run(ops, 3, v, 0, raised, FP_NATIVE);
			fp_run(ops, 4, v, 0, raised | IXC, FP_NATIVE);
		}
		v[0].lo = sign | 1; /* underflow to negative zero */
		fp_run(ops, 1, v, 0, UFC | IXC, FP_NATIVE);
		fp_run(ops, 1, v, FZ, IDC, FP_REPLAY);
		v[6].lo = 0;
		v[7].lo = 0; /* NV after UF, OF and DZ */
		fp_run(ops, 4, v, 0, UFC | OFC | DZC | IXC | IOC, FP_REPLAY);
	}
}

static void scalar_replay(void) {
	c64_test_begin("Dirty accumulators restore both inputs and unrelated dirty registers on replay");
	for (unsigned dbl = 0; dbl < 2; ++dbl) {
		uint32_t ops[C64_COUNT(accumulators)];
		for (unsigned i = 0; i < C64_COUNT(ops); ++i)
			ops[i] = accumulators[i] ^ (dbl ? 0u : 1u << 22);
		uint64_t sign = UINT64_C(1) << (dbl ? 63 : 31);
		uint64_t tiny = UINT64_C(1) << (dbl ? 52 : 23);
		uint64_t two = sign / 2, one = two - tiny, inf = sign - tiny;
		c64_vector128 v[32];
		memset(v, 0xff, sizeof(v));
		v[2].lo = one;
		v[3].lo = one - tiny; /* d0 becomes 3.5 and d1 becomes 1.5 */
		v[5].lo = one;
		v[6].lo = two;
		fp_run(ops, C64_COUNT(ops), v, 0, 0, FP_NATIVE);
		v[5].lo = 1;
		fp_run(ops, C64_COUNT(ops), v, 0, UFC | IXC, FP_NATIVE);
		v[6].lo = inf | (tiny >> 1) | 91;
		fp_run(ops, C64_COUNT(ops), v, 0, UFC | IXC, FP_REPLAY);
		v[6].lo = sign | inf | 7;
		fp_run(ops, C64_COUNT(ops), v, 0, UFC | IXC | IOC, FP_REPLAY);
		fp_run(ops, C64_COUNT(ops), v, DN, UFC | IXC | IOC, FP_REPLAY);
	}

	c64_test_begin("Fused NaN addend priority, invalid infinity times zero and payload sign");
	const uint32_t fused[] = {0x1f410800, 0x1f418800, 0x1f610800, 0x1f618800};
	const uint64_t inf = 0x7ff0000000000000, one = 0x3ff0000000000000, quiet = 0xfff8000000000123;
	for (unsigned i = 0; i < C64_COUNT(fused); ++i) {
		c64_vector128 v[32] = {{one, 0}, {one, 0}, {quiet, 0}};
		fp_run(&fused[i], 1, v, 0, 0, FP_REPLAY);
		v[0].lo = inf | 7;
		fp_run(&fused[i], 1, v, 0, IOC, FP_REPLAY);
		v[0].lo = inf;
		v[1].lo = 0;
		fp_run(&fused[i], 1, v, 0, IOC, FP_REPLAY);
		v[0].lo = 0;
		v[1].lo = inf;
		fp_run(&fused[i], 1, v, 0, IOC, FP_REPLAY);
	}
}

static void scalar_tininess(void) {
	c64_test_begin("Inexact minimum normal before overwrite, with prior OF or UF in the batch");
	for (unsigned dbl = 0; dbl < 2; ++dbl) {
		uint32_t sz = dbl << 22;
		const uint32_t ops[] = {
			0x1e250886 | sz, /* fmul s6, s4, s5 */
			0x1f010800 | sz, /* fmadd s0, s0, s1, s2 */
			0x1e232800 | sz, /* fadd s0, s0, s3 overwrites the tiny result */
		};
		uint64_t sign = UINT64_C(1) << (dbl ? 63 : 31);
		uint64_t tiny = UINT64_C(1) << (dbl ? 52 : 23);
		uint64_t two = sign / 2, one = two - tiny;
		/* +/-1/8 of the smallest subnormal rounds to the same normal
			from below and above, with only NX on RV64. */
		c64_vector128 v[32] = {{1, 0}, {sign | (one - 3 * tiny), 0}, {tiny, 0}, {one, 0}};
		fp_run(ops + 1, 2, v, 0, UFC | IXC, FP_REPLAY);
		v[4].lo = sign - tiny - 1;
		v[5].lo = two;
		fp_run(ops, 3, v, 0, OFC | UFC | IXC, FP_REPLAY);
		v[1].lo ^= sign;
		fp_run(ops, 3, v, 0, OFC | IXC, FP_REPLAY);
		v[1].lo ^= sign;
		v[4].lo = 3;
		v[5].lo = one - tiny;
		fp_run(ops, 3, v, 0, UFC | IXC, FP_NATIVE);
	}
	c64_test_begin("Scalar narrowing and mixed S/D aliases preserve zero upper lanes and flags");
	const uint32_t cvt[] = {0x1e624000, 0x1e22c000, 0x1e602800}; /* D -> S -> D, double it */
	c64_vector128 v[32] = {{1, UINT64_MAX}};
	fp_run(cvt, C64_COUNT(cvt), v, 0, UFC | IXC, FP_NATIVE);
	v[0].lo = 0xffefffffffffffff;
	fp_run(cvt, C64_COUNT(cvt), v, 0, OFC | IXC, FP_NATIVE);
	v[0].lo = 0x380fffffffffffff;
	fp_run(cvt, C64_COUNT(cvt), v, 0, UFC | IXC, FP_REPLAY);
	v[0].lo = 0xfff8123456789abc;
	fp_run(cvt, C64_COUNT(cvt), v, 0, 0, FP_REPLAY);

	c64_test_begin("Scalar S moves read the low word of a dirty D register without quieting NaNs");
	const uint32_t moves[] = {
		0x1e604020, /* fmov d0, d1 */
		0x1e204002, /* fmov s2, s0 */
		0x1e214003, /* fneg s3, s0 */
		0x1e20c000, /* fabs s0, s0 */
	};
	v[1] = (c64_vector128){0x12345678ff800077, UINT64_MAX};
	fp_run(moves, C64_COUNT(moves), v, 0, 0, FP_NATIVE);
}

static c64_engine *native_program(const uint32_t *ops, unsigned n) {
	c64_engine *e = c64_test_chain_program(0x40000, ops, n);
	if (!e)
		return nullptr;
	e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	if (c64_engine_configure(e, &cfg) == C64_OK)
		return e;
	c64_engine_destroy(e);
	return nullptr;
}

static void native_boundary(c64_engine *e, unsigned n, unsigned retired, uint64_t expected) {
	c64_jit *j = e->jit;
	c64_jit_block *b;
	c64_guest_pc pc = e->context.pc;
	C64_REQUIRE(c64_jit_lookup(e, pc, false, &b) == C64_OK && b->rx.base && b->key.count == n);
	C64_REQUIRE(b->key.flags & C64_GUARD);
	c64_native_frame f = {.ctx = &e->context, .vm = e->vm, .jit = j, .entry = b->rx.base,
						.bias = e->vm->direct.bias, .table = j->table, .exact = j->open_budget ? 0u : 2u,
						.exit = (uint8_t *)j->trampoline.base + j->exit_offset};
	uint64_t token = c64_native_call(&j->trampoline, &f, n);
	C64_CHECK(c64_native_result(&f, token) == expected);
	C64_CHECK(f.source_pc == pc.value && e->context.pc.value == pc.value + 4 * retired);
	if (!j->open_budget)
		C64_CHECK(f.remaining == n - retired);
}

static void tiny_before_overflow(void) {
	c64_test_begin("A minimum-normal product replays before a later OF or DZ reaches FPSR");
	const uint64_t tiny = UINT64_C(1) << 52, one = 0x3ff0000000000000;
	for (unsigned dz = 0; dz < 2; ++dz) {
		const uint32_t ops[] = {
			0x1e610800, /* fmul d0, d0, d1 */
			dz ? 0x1e631842u : 0x1e630842u, /* fdiv or fmul d2, d2, d3 */
			0xd4000001
		};
		c64_engine *e = native_program(ops, C64_COUNT(ops));
		C64_REQUIRE(e);
		for (unsigned inexact = 0; inexact < 2; ++inexact) {
			/* (1 + 2^-52) * (1 - 2^-52) rounds up with NX but no RV64 UF. */
			c64_vector128 v[32] = {{tiny + inexact, UINT64_MAX}, {one - 2 * inexact, 0},
								{0x7fefffffffffffff, UINT64_MAX}, {dz ? 0 : one + tiny, 0}};
			memcpy(e->context.v, v, sizeof(v));
			e->context.fpsr = 0x08000000;
			native_boundary(e, 3, 0, C64_REPLAY_EXIT);
			C64_CHECK(e->context.fpsr == 0x08000000 && !memcmp(e->context.v, v, sizeof(v)));
			fp_run(ops, 2, v, 0, (inexact ? UFC | IXC : 0u) | (dz ? DZC : OFC | IXC), FP_REPLAY);
		}
		/* UF bypasses the probe, merges all sticky bits and resumes natively. */
		e->context.v[0].lo = 3;
		e->context.v[1].lo = one - tiny;
		native_boundary(e, 3, 3, C64_EXIT_SYSCALL | (3u << 8));
		C64_CHECK(e->context.fpsr == (0x08000000u | UFC | IXC | (dz ? DZC : OFC)));
		c64_engine_destroy(e);
	}
}

static void prior_nx_replay(void) {
	c64_test_begin("Only pre-batch NX is visible on replay with overflow in a different lane or operation");
	const uint64_t one = 0x3ff0000000000000, tiny = UINT64_C(1) << 52, max = 0x7fefffffffffffff;
	/* The GPR transfer keeps the division outside the replay batch. */
	const uint32_t scalar[] = {0x1e6718c6, 0x9e670008, 0x1e610800, 0x1e630842, 0xd4000001};
	const uint32_t vector[] = {0x1e6718c6, 0x6e61dc00, 0x6e63dc42, 0xd4000001};
	const uint32_t lanes[] = {0x1e6718c6, 0x6e61dc00, 0xd4000001};
	for (unsigned k = 0; k < 3; ++k) {
		const uint32_t *ops = k == 0 ? scalar : k == 1 ? vector : lanes;
		unsigned n = 5 - k, retired = k ? 1u : 2u;
		c64_engine *e = native_program(ops, n);
		C64_REQUIRE(e);
		for (unsigned nx = 0; nx < 2; ++nx) {
			c64_vector128 v[32] = {{tiny, k == 2 ? max : one}, {one, one + tiny},
								{max, one}, {one + tiny, one}};
			v[6].lo = one;
			v[7].lo = one + tiny + nx * (tiny >> 1); /* 1/2 or 1/3 */
			memcpy(e->context.v, v, sizeof(v));
			e->context.pc.value = 0x40000;
			e->context.fpsr = IOC;
			native_boundary(e, n, retired, C64_REPLAY_EXIT);
			C64_CHECK(e->context.fpsr == (IOC | (nx ? IXC : 0u)));
			C64_CHECK(!memcmp(e->context.v, v, 4 * sizeof(*v)));
			fp_run(ops, n - 1, v, 0, OFC | IXC, FP_REPLAY);
		}
		c64_engine_destroy(e);
	}
}

static void load_guard_replay(void) {
	c64_test_begin("A failed LDUR guard commits narrow loads or rewinds with only the incoming NX");
	const uint32_t ops[] = {
		0x1e6718c6, 0x9e670008, /* fdiv d6, d6, d7; fmov d8, x0 */
		0x1e610800,             /* fmul d0, d0, d1 */
		0x7d4002c5, 0x3d4002c9, 0xbd4002ca, /* ldr h5/b9/s10, [x22] */
		0x1e6e1003, 0xfc5f82e4, /* fmov d3, #1; ldur d4, [x23, #-8] */
		0x1e642862, 0xd4000001
	};
	c64_engine *e = native_program(ops, C64_COUNT(ops));
	C64_REQUIRE(e);
	e->context.x[22] = 0x40000;
	e->context.x[23] = C64_APERTURE + 8;
	const uint64_t one = UINT64_C(0x3ff0000000000000);
	for (unsigned nx = 0; nx < 2; ++nx) {
		for (unsigned rewind = 0; rewind < 2; ++rewind) {
			memset(e->context.v, 0xff, sizeof(e->context.v));
			e->context.v[0].lo = rewind ? UINT64_C(0x7fefffffffffffff) : one;
			e->context.v[1].lo = UINT64_C(0x4000000000000000);
			e->context.v[6].lo = one;
			e->context.v[7].lo = nx ? UINT64_C(0x4008000000000000) : one;
			e->context.pc.value = 0x40000;
			e->context.fpsr = IOC;
			native_boundary(e, C64_COUNT(ops), rewind ? 2u : 7u, rewind ? C64_REPLAY_EXIT : C64_GUARD_EXIT);
			C64_CHECK(e->context.fpsr == (IOC | (nx ? IXC : 0u)));
			C64_CHECK(e->context.v[0].lo == (rewind ? UINT64_C(0x7fefffffffffffff) : e->context.v[1].lo));
			C64_CHECK(e->context.v[3].lo == (rewind ? UINT64_MAX : one));
			C64_CHECK(e->context.v[5].lo == (rewind ? UINT64_MAX : 0x18c6u));
			C64_CHECK(e->context.v[9].lo == (rewind ? UINT64_MAX : 0xc6u));
			C64_CHECK(e->context.v[10].lo == (rewind ? UINT64_MAX : ops[0]));
			C64_CHECK(e->context.v[10].hi == (rewind ? UINT64_MAX : 0));
		}
	}
	c64_engine_destroy(e);
}

static void loop_entry_replay(void) {
	c64_test_begin("FPCR and pinned upper lanes replay a self-loop without training its pointer guard");
	const uint32_t ops[] = {0x1e612800, 0xf9400022, 0xf10004e7, 0x54ffffa1, 0xd4000001};
	c64_engine *e = native_program(ops, C64_COUNT(ops));
	C64_REQUIRE(e);
	e->jit->open_budget = true;
	e->context.x[1] = 0x40000;
	e->context.v[1].lo = 0x3ff0000000000000;
	for (unsigned i = 0; i < 4; ++i) {
		e->context.pc.value = 0x40000;
		e->context.x[7] = 2;
		e->context.fpcr = i < 2 ? (1u << 22) : 0;
		e->context.v[0] = (c64_vector128){0, i < 2 ? 0 : UINT64_MAX};
		native_boundary(e, 4, 0, C64_REPLAY_EXIT);
		c64_report_view r = c64_engine_run(e, (c64_budget){0});
		C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.v[0].lo == 0x4000000000000000 &&
					!e->context.v[0].hi && !e->context.x[7]);
		c64_jit_block *b = c64_jit_find(e, (c64_guest_pc){0x40000}, nullptr);
		C64_REQUIRE(b && (b->key.flags & C64_GUARD) && !b->guard_fails && !b->unguarded);
	}
	e->context.pc.value = 0x40000;
	e->context.x[1] = UINT64_MAX;
	native_boundary(e, 4, 0, C64_GUARD_EXIT);
	c64_engine_destroy(e);
	/* Scalar FP ops after a side exit must not enter loop_f_pin, so dirty upper
		lanes on skipped iterations never trigger infinite C64_REPLAY_EXIT loops. */
	const uint32_t side_ops[] = {0xb4000063, 0xfd400021, 0x1f410020, 0xf10004e7, 0x54ffff81, 0xd4000001};
	c64_engine *s = native_program(side_ops, C64_COUNT(side_ops));
	C64_REQUIRE(s);
	const uint64_t two = UINT64_C(0x4000000000000000); /* 2.0 */
	C64_REQUIRE(c64_vm_map(s->vm, (c64_guest_range){{0x41000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_write(s->vm, 0x41000, &two, sizeof(two), nullptr) == C64_OK);
	s->jit->desktop = true;
	s->jit->open_budget = true;
	c64_chain_sync(s);
	s->context.x[1] = 0x41000;
	s->context.x[3] = 0;
	s->context.x[7] = 4;
	s->context.v[0] = (c64_vector128){0, UINT64_MAX};
	s->context.v[1] = (c64_vector128){0x1111, UINT64_MAX};
	/* cbz x3, +12 merges into a diamond inside the self-loop; skipped iterations
		run natively without pinning v0/v1 or replaying on dirty upper lanes. */
	native_boundary(s, 5, 5, C64_EXIT_BLOCK | (UINT64_C(5) << 8));
	C64_CHECK(!s->context.x[7] && s->context.v[0].hi == UINT64_MAX &&
			s->context.v[1].hi == UINT64_MAX);
	c64_report_view sr = c64_engine_run(s, (c64_budget){0});
	C64_CHECK(sr.kind == C64_EXIT_SYSCALL && !s->context.x[7] &&
			s->context.v[0].hi == UINT64_MAX && s->context.v[1].hi == UINT64_MAX);
	s->context.pc.value = 0x40000;
	s->context.x[3] = 1;
	s->context.x[7] = 3;
	s->context.v[0] = (c64_vector128){0, 0};
	s->context.v[1] = (c64_vector128){0x1111, UINT64_MAX};
	sr = c64_engine_run(s, (c64_budget){0});
	C64_CHECK(sr.kind == C64_EXIT_SYSCALL && !s->context.x[7] &&
			s->context.v[0].lo == UINT64_C(0x4028000000000000) && !s->context.v[0].hi &&
			s->context.v[1].lo == UINT64_C(0x4000000000000000) && !s->context.v[1].hi);
	c64_engine_destroy(s);
}

static void scalar_d_shifts(void) {
	c64_test_begin("USHR D all shift counts, dirty Q/D/S inputs and clean FLW backing bits");
	c64_vector128 a = {UINT64_C(0xfedcba983f800000), UINT64_MAX};
	c64_vector128 b = {UINT64_C(0x8123456740000000), UINT64_MAX};
	for (unsigned base = 0; base < 64; base += 32) {
		uint32_t ops[32];
		for (unsigned d = 0; d < 32; ++d)
			ops[d] = 0x7f4007e0 | ((63u - base - d) << 16) | d; /* last shift aliases d31 */
		fp_differential(ops, C64_COUNT(ops), a, b, FZ | DN, 0, true);
	}
	const uint32_t mixed[] = {
		0x1e218802, /* fnmul s2, s0, s1 */
		0x7f5f0403, /* ushr d3, d0, #33 (S0 clean, backing upper word nonzero) */
		0x7f7f0442, /* ushr d2, d2, #1 (S2 dirty, zero above bit 31) */
		0x7f410464, /* ushr d4, d3, #63 */
		0x6e211c05, /* eor v5.16b, v0.16b, v1.16b */
		0x7f6104a5, /* ushr d5, d5, #31 */
		0x4ea51ca6, /* mov v6.16b, v5.16b */
		0x7f4004c6, /* ushr d6, d6, #64 */
	};
	fp_differential(mixed, C64_COUNT(mixed), a, b, 0, 0, true);
}

static void vector_exceptions(void) {
	c64_test_begin("RVV division accumulates UF, OF, DZ and NX across active lanes");
	const uint32_t div[] = {
		0x2e21fc00, /* fdiv v0.2s, v0.2s, v1.2s */
		0x6e21fc00, /* fdiv v0.4s, v0.4s, v1.4s */
		0x6e61fc00, /* fdiv v0.2d, v0.2d, v1.2d */
	};
	c64_vector128 v[32] = {
		{0x7f7fffff00000003, 0x3f8000003f800000}, /* 3 subnormal units, max, 1, 1 */
		{0x3f00000040000000, 0x4040000080000000}, /* 2, 0.5, -0, 3 */
	};
	fp_run(div, 1, v, 0, UFC | OFC | IXC, FP_NATIVE);
	fp_run(div + 1, 1, v, 0, UFC | OFC | DZC | IXC, FP_NATIVE);
	v[0].hi = 0x7fc123457f800001;
	fp_run(div, 1, v, 0, UFC | OFC | IXC, FP_NATIVE);
	fp_run(div + 1, 1, v, 0, UFC | OFC | IXC | IOC, FP_REPLAY);
	v[0] = (c64_vector128){0x3ff0000000000000, 0xbff0000000000000};
	v[1] = (c64_vector128){0, 0x8000000000000000};
	fp_run(div + 2, 1, v, 0, DZC, FP_NATIVE);
	fp_run(div + 2, 1, v, 1u << 22, DZC, FP_REPLAY);

	c64_test_begin("Vector multiply batch replays NaNs and checks a rounded minimum normal");
	const uint32_t pair[] = {0x6e61dc02, 0x4e63d442}; /* v2 = v0 * v1, v2 += v3 */
	v[0] = (c64_vector128){3, 0x7fefffffffffffff};
	v[1] = (c64_vector128){0x3fe0000000000000, 0x4000000000000000};
	fp_run(pair, 2, v, 0, UFC | OFC | IXC, FP_NATIVE);
	v[3].hi = 0xfff800000000007b;
	fp_run(pair, 2, v, 0, UFC | OFC | IXC, FP_REPLAY);
	const uint32_t mla = 0x4e61cc02; /* fmla v2.2d, v0.2d, v1.2d */
	v[0].lo = 1;
	v[1].lo = 0xbfc0000000000000;
	v[2].lo = 0x0010000000000000;
	fp_run(&mla, 1, v, 0, OFC | UFC | IXC, FP_REPLAY);
	v[0].hi = 3;
	v[1].hi = 0x3fe0000000000000;
	fp_run(&mla, 1, v, 0, UFC | IXC, FP_NATIVE);

	c64_test_begin("An in-place vector accumulator remains replayable after overflow");
	const uint32_t add[] = {0x4e61d400, 0x4e61d400, 0x4e62d400};
	v[0] = v[1] = (c64_vector128){0x7fefffffffffffff, 0x3ff0000000000000};
	v[2] = (c64_vector128){0, 0};
	fp_run(add, 3, v, 0, OFC | IXC, FP_NATIVE);
	v[2].lo = 0xfff8000000000001;
	fp_run(add, 3, v, 0, OFC | IXC, FP_REPLAY);
}

static void vector_scratch_replay(void) {
	c64_test_begin("A late NaN replays dirty vector accumulators and aliased widening inputs");
	c64_vector128 input[32] = {{0x3f80000040000000, 0x3f0000003fc00000},
								{0xbf80000040000000, 0x3f0000003f800000}};
	fp_run(vector_accumulators, C64_COUNT(vector_accumulators), input, 0, 0, FP_NATIVE);
	input[5].hi = 0xffc0004200000000;
	fp_run(vector_accumulators, C64_COUNT(vector_accumulators), input, 0, 0, FP_REPLAY);
	input[5].hi = 0x7f80000100000000;
	fp_run(vector_accumulators, C64_COUNT(vector_accumulators), input, 0, IOC, FP_REPLAY);
	const uint32_t aliases[] = {0x0e617800, 0x4e617821, 0x6e61dc00, 0x4e62d421};
	fp_run(aliases, C64_COUNT(aliases), input, 0, 0, FP_NATIVE);
	input[1].hi = 0xffc1234500000000;
	fp_run(aliases, C64_COUNT(aliases), input, 0, 0, FP_REPLAY);

	c64_test_begin("RVV replay preserves dirty registers evicted by result, mask and tininess scratch");
	uint32_t ops[33];
	c64_vector128 v[32];
	for (unsigned i = 0; i < 32; ++i) {
		v[i] = (c64_vector128){i, UINT64_MAX};
		if (i)
			ops[i - 1] = 0x6e205800 | i << 5 | i; /* mvn vI.16b, vI.16b */
	}
	ops[31] = 0x4e62d420; /* fadd v0.2d, v1.2d, v2.2d */
	ops[32] = 0x6e62dc24; /* fmul v4.2d, v1.2d, v2.2d */
	v[1].lo = ~UINT64_C(0xfff8000000000066);
	v[2].lo = ~UINT64_C(0x4000000000000000);
	fp_run(ops, 33, v, 0, 0, FP_REPLAY);
	ops[31] = 0x4e61cc02; /* fmla v2.2d, v0.2d, v1.2d */
	v[0] = (c64_vector128){1, 0};
	v[1].lo = ~UINT64_C(0xbfc0000000000000);
	v[2].lo = ~UINT64_C(0x0010000000000000);
	fp_run(ops, 32, v, 0, UFC | IXC, FP_REPLAY);
}

static void deferred_exceptions(void) {
	c64_test_begin("Shared scalar and RVV guards preserve deferred NX and clear consumed DZ");
	const uint32_t ops[] = {
		0x1e6718c6, /* fdiv d6, d6, d7 */
		0x6e65fc84, /* fdiv v4.2d, v4.2d, v5.2d */
		0x1e610800, /* fmul d0, d0, d1 */
		0x1e6e1009, /* fmov d9, #1 forces the final drain at block exit */
	};
	const uint64_t one = 0x3ff0000000000000, two = 0x4000000000000000;
	c64_vector128 v[32] = {{one, 0}, {one, 0}, {0}, {0}, {one, one}, {0}, {one, 0}, {two, 0}};
	fp_run(ops, C64_COUNT(ops), v, 0, DZC, FP_NATIVE);
	v[7].lo = 0x4008000000000000; /* 1/3 leaves NX for the vector guard */
	fp_run(ops, C64_COUNT(ops), v, 0, DZC | IXC, FP_NATIVE);
	v[0].lo = 3;
	v[1].lo = 0x3fe0000000000000;
	fp_run(ops, C64_COUNT(ops), v, 0, DZC | UFC | IXC, FP_NATIVE);
	v[1].lo = 0xfff8000000000035;
	fp_run(ops, C64_COUNT(ops), v, 0, DZC | IXC, FP_REPLAY);
}

static void vector_rounding(void) {
	c64_test_begin("FRINT N/M/P/Z/A/X/I ties, masked large values, signed zero, sNaN and sticky IXC");
	for (unsigned w = 2; w < C64_COUNT(fp_widths); ++w) {
		bool dbl = w == 4;
		c64_vector128 ties = dbl ? (c64_vector128){0xbfe0000000000000, 0x4004000000000000}
								: (c64_vector128){0x40200000bf000000, 0xbfc000003e800000};
		c64_vector128 large = dbl ? (c64_vector128){0xfff0000000000000, 0x4330000000000000}
								: (c64_vector128){0x4b000000ff800000, 0x800000007f7fffff};
		c64_vector128 quiet = dbl ? (c64_vector128){0xfff8000000000042, 0x8000000000000000}
								: (c64_vector128){0x80000000ffc00042, 0x000000007f800000};
		c64_vector128 signal = dbl ? (c64_vector128){0xfff0000000000001, 0}
									: (c64_vector128){0xff800001, 0};
		if (w == 2)
			ties.hi = 0x7f8000017f800001; /* inactive signaling NaNs */
		for (unsigned k = 0; k < C64_COUNT(fp_rounds); ++k) {
			uint32_t op = fp_widths[w] | fp_rounds[k];
			uint32_t flags = k == 5 ? IXC : 0;
			fp_differential(&op, 1, ties, large, 0, flags, true);
			fp_differential(&op, 1, large, ties, 0, 0, true);
			fp_differential(&op, 1, quiet, ties, 0, 0, true);
			fp_differential(&op, 1, signal, ties, 0, IOC, false);
			fp_differential(&op, 1, ties, large, 1u << 22, flags, false);
			uint32_t separate = op | 1; /* distinct destination, Rn == v0 */
			c64_vector128 mixed = dbl ? (c64_vector128){0x8000000000000001, 0x7fefffffffffffff}
									: (c64_vector128){0x7f7fffff80000001, 0x3fc000007fc00001};
			fp_differential(&separate, 1, mixed, large, 0, flags, true);
		}
	}
}

static void fp_mask_comparisons(void) {
	c64_test_begin("FCMEQ, ordered and absolute comparisons on S/D/2S/4S/2D including signaling rules");
	for (unsigned w = 0; w < C64_COUNT(fp_widths); ++w) {
		bool dbl = w == 1 || w == 4;
		c64_vector128 a = dbl ? (c64_vector128){0xc008000000000000, 0x8000000000000000}
							: (c64_vector128){0x80000000c0400000, 0x7f800000bf800000};
		c64_vector128 b = dbl ? (c64_vector128){0x4000000000000000, 0}
							: (c64_vector128){0x40000000, 0xff8000003f800000};
		if (w < 3)
			a.hi = b.hi = 0x7ff000017f800001; /* poison every inactive lane */
		if (!w) {
			a.lo = 0x7f800001c0400000; /* -3 vs +2 with sNaNs above bit 31 */
			b.lo = 0x7f80000140000000;
		}
		uint64_t snan = dbl ? 0x7ff0000000000001 : 0x7f800001;
		uint64_t qnan = dbl ? 0xfff8000000000042 : 0xffc00042;
		uint64_t sign = dbl ? UINT64_C(1) << 63 : UINT64_C(1) << 31;
		for (unsigned k = 0; k < C64_COUNT(fp_cmps); ++k) {
			uint32_t op = fp_cmps[k] | fp_widths[w];
			bool eq = k < 2;
			fp_differential(&op, 1, a, b, 0, 0, true);
			fp_differential(&op, 1, (c64_vector128){sign, 0}, (c64_vector128){0}, 0, 0, true);
			fp_differential(&op, 1, (c64_vector128){qnan, 0}, b, 0, eq ? 0 : IOC, true);
			fp_differential(&op, 1, (c64_vector128){snan, 0}, b, 0, IOC, true);
			fp_differential(&op, 1, (c64_vector128){1, 0}, b, FZ, IDC, false);
			if (op & (1u << 16)) {
				op |= 1; /* Rd == Rm, qNaN on the right */
				fp_differential(&op, 1, a, (c64_vector128){qnan, 0}, 0, eq ? 0 : IOC, true);
			}
		}
	}
	/* Dirty v0 written earlier in the same block must survive FPCR/FZ cold deopt in rv_v_fp_cmp_emit. */
	const uint32_t dirty_v0_eq[] = {0x0f078540u, 0x4ea0d800u}; /* movi v0.4h, #234; fcmeq v0.4s, v0.4s, #0.0 */
	const uint32_t dirty_v0_lt[] = {0x0f04c7c0u, 0x4ee0e800u}; /* movi v0.2s, #158, msl #8; fcmlt v0.2d, v0.2d, #0.0 */
	const c64_vector128 poison_v0 = {UINT64_C(0x1122334455667788), UINT64_C(0x8000000000000001)};
	fp_differential(dirty_v0_eq, 2, poison_v0, (c64_vector128){0}, 0x00c00000u, 0, false);
	fp_differential(dirty_v0_lt, 2, poison_v0, (c64_vector128){0}, 0x00400000u, 0, false);
	fp_differential(dirty_v0_lt, 2, poison_v0, (c64_vector128){0}, FZ, IDC, false);
	/* Fixed-point FCVTZU overflow replay must not leak speculative fmul NX into FPSR. */
	const uint32_t fix_ovf[] = {0x9e43387cu, 0x9e19e80du}; /* ucvtf d28, x3, #50; fcvtzu x13, s0, #6 */
	fp_differential(fix_ovf, 2, (c64_vector128){0x7f7fffffu, 0}, (c64_vector128){0}, 0, IOC, false);
}

static void mixed_fp_flags(void) {
	c64_test_begin("scalar and vector FP transitions preserve NX across FRINT and signaling comparisons");
	const uint32_t ops[] = {
		0x4ea01c02, /* mov v2.16b, v0.16b */
		0x6e219840, /* frintx v0.4s, v2.4s */
		0x1e208803, /* fnmul s3, s0, s0 */
		0x6ea19844, /* frinti v4.4s, v2.4s */
		0x6ea1ec45, /* facgt v5.4s, v2.4s, v1.4s */
		0x5e21e446, /* fcmeq s6, s2, s1 */
		0x7f4104a7, /* ushr d7, d5, #63 */
	};
	c64_vector128 a = {0x3e80000040200000, 0x3fc00000bf000000}, b = {0x7fc00001, 0};
	fp_differential(ops, C64_COUNT(ops), a, b, 0, IOC | IXC, true);
	const uint32_t preserve[] = {
		0x1e208802, /* fnmul s2, s0, s0 */
		0x4ea19803, /* frintz v3.4s, v0.4s */
		0x7ea1d444, /* fabd s4, s2, s1 */
	};
	a.lo = 0x3f800001;
	b.lo = 0x3f800000;
	fp_differential(preserve, C64_COUNT(preserve), a, b, 0, IXC, true);
}

static void fp_loop(void) {
	c64_test_begin("open-budget FP loop preserves scalar accumulators, vector masks and rounding flags");
	const uint32_t ops[] = {
		0xd28000c7, /* mov x7, #6 */
		0x1e628823, /* fnmul d3, d1, d2 */
		0x7ee2d461, /* fabd d1, d3, d2 */
		0x7e62ec24, /* facge d4, d1, d2 */
		0x7f410485, /* ushr d5, d4, #63 */
		0x6e219806, /* frintx v6.4s, v0.4s */
		0x6ea19807, /* frinti v7.4s, v0.4s */
		0x6ea7ecc8, /* facgt v8.4s, v6.4s, v7.4s */
		0xf10004e7, /* subs x7, x7, #1 */
		0x54ffff01, /* b.ne -32 */
		0xd4000001, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, ops, C64_COUNT(ops)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[0] = (c64_vector128){0x3fa00000bfc00000, 0x7fc000013f800000};
	ref->context.v[1].lo = 0x3ff0000000000000;
	ref->context.v[2].lo = 0x4000000000000000;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 128});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && first.kind == actual.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(jit->context.fpsr == (IOC | IXC) && ref->context.fpsr == jit->context.fpsr);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void nx_preserved_across_scalar_fp_mem(void) {
	c64_test_begin("A scalar FP batch spans LDR/LDUR D and recovers IXC on late NV replay");
	const uint32_t ops[] = {
		0x1e612802, /* fadd d2, d0, d1 (sets NX) */
		0x1e610843, /* fmul d3, d2, d1 */
		0xfd400404, /* ldr d4, [x0, #8] (direct_off) */
		0xfc5f8005, /* ldur d5, [x0, #-8] (fast_guard else -> a3) */
		0x1e642866, /* fadd d6, d3, d4 (exact) */
		0x1e6518a7, /* fdiv d7, d5, d5 (0/0 -> NV replay) */
		0xd4000001, /* svc #0 */
	};
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.count = C64_COUNT(ops) - 1, .abi = C64_NATIVE_ABI,
							.flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
								C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_INDEX_GUARD}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	memcpy(r.key.source, ops, r.key.count * sizeof(*ops));
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned frflags = 0;
	for (unsigned i = 0; i < a.cold_offset / 4; ++i)
		frflags += (a.words[i] & ~(31u << 7)) == rv_csr(0, 2, 0, 1);
	C64_CHECK(frflags == 1);

	c64_engine *ref = c64_test_chain_program(0x40000, ops, C64_COUNT(ops)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	const uint64_t mem[4] = {0, 0x3ff0000000000000, 0x4000000000000000, 0};
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52008, mem, sizeof(mem), nullptr) == C64_OK);
	ref->context.x[0] = 0x52010; /* [x0, #8]=2.0, [x0, #-8]=0.0 */
	ref->context.v[0].lo = 0x3ff0000000000000; /* 1.0 */
	ref->context.v[1].lo = 0x3ca0000000000001; /* tiny -> 1.0 + tiny sets NX */
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 16});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && actual.kind == first.kind &&
			actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr && jit->context.fpsr == (IOC | IXC));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void fp_register_reads(bool loop) {
	c64_test_begin(loop ? "MRS FPSR observes deferred NX and saturation in a loop"
						: "MRS FPCR and FPSR zero extend nonzero state and discard XZR writes");
	const uint32_t regs[] = {
		0xd53b4400, 0xd53b4429, /* mrs x0, fpcr; mrs x9, fpsr */
		0xd53b441f, 0xd53b443f, /* mrs xzr, fpcr; mrs xzr, fpsr */
		0xd4000001
	};
	const uint32_t sticky[] = {
		0x9e630002, /* ucvtf d2, x0 */
		0xd53b4423, /* mrs x3, fpsr */
		0x6e210c00, /* uqadd v0.16b, v0.16b, v1.16b */
		0xd53b4424, /* mrs x4, fpsr */
		0xf10004e7, 0x54ffff61, /* subs x7, x7, #1, b.ne -20 */
		0xd4000001
	};
	unsigned n = loop ? C64_COUNT(sticky) : C64_COUNT(regs);
	c64_engine *ref = c64_test_chain_program(0x40000, loop ? sticky : regs, n), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.x[0] = ref->context.x[9] = UINT64_MAX;
	ref->context.x[7] = 2;
	ref->context.fpcr = loop ? 0 : FZ | DN | (1u << 22);
	ref->context.fpsr = loop ? IOC : 0x88000011;
	ref->context.v[0].lo = 255;
	ref->context.v[1].lo = 1;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = !loop;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){!loop, 32});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && actual.kind == first.kind && actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpcr == jit->context.fpcr && ref->context.fpsr == jit->context.fpsr);
	if (loop)
		C64_CHECK(jit->context.x[3] == 0x08000011 && jit->context.x[4] == 0x08000011);
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){0x40000}, nullptr);
	C64_CHECK(b && b->rx.base && b->key.count >= n - 1 && !b->guard_fails);
	C64_CHECK(!c64_engine_jit_stats(jit).instruction_helper_calls);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void fast_fp_vfrint_fcvt_and_ld1r_pin(void) {
	c64_test_begin("Fast-FP VFRINT, VFCVT/VFIX_FCVT, scalar FCVT* and LD1R loop pin match interpreter");
	/* Test normal, -0.0, +inf, -inf, out-of-range, and qNaN lanes across vector & scalar paths. */
	const uint32_t prog[] = {
		0x4ddfca01u, /* ld1r {v1.4s}, [x16], #4 */
		0x4e218a02u, /* frintn v2.4s, v0.4s */
		0x4ea19a03u, /* frintz v3.4s, v0.4s */
		0x4ea1ba04u, /* fcvtzs v4.4s, v0.4s */
		0x6ea1ba05u, /* fcvtzu v5.4s, v0.4s */
		0x4f1cfc06u, /* fcvtzs v6.4s, v0.4s, #4 (fixed-point) */
		0x6f1cfc07u, /* fcvtzu v7.4s, v0.4s, #4 (fixed-point) */
		0x9e380008u, /* fcvtzs x8, s0 */
		0x9e390009u, /* fcvtzu x9, s0 */
		0x1e78002au, /* fcvtzs w10, d1 */
		0x1e79002bu, /* fcvtzu w11, d1 */
		0x9e18f00cu, /* fcvtzs x12, s0, #4 */
		0x4e21d421u, /* fadd v1.4s, v1.4s, v1.4s */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54fffe41u, /* b.ne -56 (back to ld1r) */
		0xd4000001u, /* svc #0 */
	};
	static const uint32_t cases[2][4] = {
		{0xbfc00000u, 0x80000000u, 0x7f800000u, 0x7fc00123u}, /* -1.5, -0.0, +inf, qNaN */
		{0xff800000u, 0x4f800000u, 0xcf800000u, 0x40200000u}, /* -inf, +2^32, -2^32, +2.5 */
	};
	for (unsigned c = 0; c < 2; ++c) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		c64_guest_range data = {{0x50000}, {4096}};
		C64_REQUIRE(c64_vm_map(ref->vm, data, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		const uint32_t vals[2] = {0x3fc00000u, 0x40400000u}; /* 1.5f, 3.0f */
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, vals, sizeof(vals), nullptr) == C64_OK);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		memcpy(&ref->context.v[0], cases[c], sizeof(cases[c]));
		ref->context.v[1].lo = c ? UINT64_C(0x7ff8000000000001) : UINT64_C(0xc029000000000000);
		ref->context.x[7] = 2;
		ref->context.x[16] = 0x50000;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		jit->jit->desktop = true;
		c64_report_view rv = c64_engine_run(ref, (c64_budget){true, 64});
		c64_report_view jv = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(rv.kind == C64_EXIT_SYSCALL && jv.kind == C64_EXIT_SYSCALL);
		C64_CHECK(jit->context.x[8] == ref->context.x[8] && jit->context.x[9] == ref->context.x[9]);
		C64_CHECK(jit->context.x[10] == ref->context.x[10] && jit->context.x[11] == ref->context.x[11]);
		C64_CHECK(jit->context.x[12] == ref->context.x[12]);
		for (unsigned r = 1; r <= 7; ++r)
			C64_CHECK(!memcmp(&ref->context.v[r], &jit->context.v[r], sizeof(c64_vector128)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void sha1_native_rvv_lowering(void) {
	const uint32_t prog[] = {
		0x5e280820u, /* sha1h s0, s1 (distinct) */
		0x5e280821u, /* sha1h s1, s1 (d==n) */
		0x5e043062u, /* sha1su0 v2.4s, v3.4s, v4.4s (distinct) */
		0x5e043042u, /* sha1su0 v2.4s, v2.4s, v4.4s (d==n) */
		0x5e023062u, /* sha1su0 v2.4s, v3.4s, v2.4s (d==m) */
		0x5e023042u, /* sha1su0 v2.4s, v2.4s, v2.4s (d==n==m) */
		0x5e2818a5u, /* sha1su1 v5.4s, v5.4s (d==n) */
		0x5e2818c5u, /* sha1su1 v5.4s, v6.4s (distinct) */
		0x5e090107u, /* sha1c q7, s8, v9.4s (distinct) */
		0x5e091107u, /* sha1p q7, s8, v9.4s (distinct) */
		0x5e092107u, /* sha1m q7, s8, v9.4s (distinct) */
		0x5e0900e7u, /* sha1c q7, s7, v9.4s (d==n) */
		0x5e071107u, /* sha1p q7, s8, v7.4s (d==m) */
		0x5e082107u, /* sha1m q7, s8, v8.4s (n==m) */
		0x5e0700e7u, /* sha1c q7, s7, v7.4s (d==n==m) */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	for (unsigned r = 0; r < 12; ++r) {
		ref->context.v[r].lo =
			UINT64_C(0x13579bdf2468ace0) ^ ((uint64_t)r * UINT64_C(0x9e3779b97f4a7c15));
		ref->context.v[r].hi =
			UINT64_C(0xfedcba9876543210) ^ ((uint64_t)r * UINT64_C(0xbf58476d1ce4e5b9));
	}
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_AUTO;
	cfg.engine = C64_ENGINE_JIT;
	cfg.desktop = true;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 64});
	c64_report_view j0 = c64_engine_run(jit, (c64_budget){true, 64});
	C64_CHECK(r0.kind == j0.kind);
	C64_CHECK(ref->context.pc.value == jit->context.pc.value);
	for (unsigned r = 0; r < 12; ++r) {
		C64_CHECK(ref->context.v[r].lo == jit->context.v[r].lo);
		C64_CHECK(ref->context.v[r].hi == jit->context.v[r].hi);
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

void c64_test_rvv_fp_exec(void) {
	fast_fp_vfrint_fcvt_and_ld1r_pin();
	sha1_native_rvv_lowering();
	fp_register_reads(false);
	fp_register_reads(true);
	scalar_load_stream(false, true);
	scalar_load_stream(true, true);
	scalar_product_difference();
	scalar_exception_masks();
	scalar_replay();
	scalar_tininess();
	tiny_before_overflow();
	prior_nx_replay();
	load_guard_replay();
	loop_entry_replay();
	scalar_d_shifts();
	vector_exceptions();
	vector_scratch_replay();
	deferred_exceptions();
	vector_rounding();
	fp_mask_comparisons();
	mixed_fp_flags();
	fp_loop();
	nx_preserved_across_scalar_fp_mem();
}
