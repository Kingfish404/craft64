#include "test.h"
#include "compile/backend/rv64/rv64.h"
#include "core/host/linux/host.h"
#include "runtime/jit/jit.h"
#include "bridge/thunk/host_thunk.h"
#include <stdio.h>
#include <string.h>

/* The two pot3d inner loops, including the actual load order and back edges. */
static const uint32_t stencil[] = {
	0x3ce06ae1, 0x3ce06b20, 0x3ce06a04, 0x3ce06b03, 0x6e61dc00, /* four LDR Q, FMUL */
	0x3ce06882, 0x3ce06ac1, 0x4e63cc80, /* FMLA v0.2d, v4.2d, v3.2d */
	0x3ce06844, 0x3ce06aa3, 0x4e61cc40, /* FMLA v0.2d, v2.2d, v1.2d */
	0x3ce06822, 0x3ce06bc1, 0x4e63cc80,
	0x3ce06b44, 0x3ce06a43, 0x4e61cc40,
	0x3ce069e2, 0x3ce06a21, 0x4e63cc80, 0x4e61cc40,
	0x3ca068c0, 0x91004000, 0xeb0000bf, 0x54fffd01, /* STR Q, ADD, CMP, B.NE */
};
static const uint32_t update[] = {
	0x3ce168e2, 0x3ce16880, 0x4e61cc40, 0x3ca16880, /* two LDR Q, FMLA, STR Q */
	0x3ce16842, 0x3ce16860, 0x4ee2cc20, 0x3ca16860, 0x3ca16840, /* FMLS, two STR Q */
	0x91004021, 0xeb0100bf, 0x54fffea1,
};

static void pot3d_form(unsigned pc, const uint32_t *ops, unsigned n) {
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {pc}, .generation = 1, .mapping_epoch = 1, .count = n,
							.abi = C64_NATIVE_ABI, .flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
								C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_INDEX_GUARD}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	memcpy(r.key.source, ops, n * sizeof(*ops));
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned hot = a.cold_offset / 4, begin = 0, end = 0;
	for (unsigned i = 0; i < a.reloc_count; ++i) {
		c64_reloc b = a.relocs[i];
		if (b.kind == C64_RELOC_BRANCH && b.offset < a.cold_offset && b.target < b.offset &&
			b.offset - b.target >= 4 * (end - begin)) {
			begin = b.target / 4;
			end = b.offset / 4 + 1;
		}
	}
	C64_REQUIRE(begin < end && end <= hot);
	/* Cold split size includes entry, exit and trampolines. Only count
		per-iteration instructions from the back-edge target to its branch. */
	unsigned spills = 0, configs = 0, checks = 0, reads = 0, direct = 0, wide = 0;
	for (unsigned i = begin; i < end; ++i) {
		uint32_t w = a.words[i], no_rd = w & ~(31u << 7);
		spills += (no_rd & ~(7u << 12)) == rv_vmem(true, 1, 0, R_T0);
		configs += (w & 0x707fu) == (RV_VECTOR | 0x7000u);
		checks += (w & ~(31u << 15)) == rv_i(RV_IMM, R_T0, 5, 0, C64_APERTURE_BITS);
		reads += no_rd == rv_csr(0, 2, 0, 1);
		uint32_t op = w & ~(0x3ffu << 15);
		direct += op == rv_vop(44, FVV, 0, 0, 0) || op == rv_vop(47, FVV, 0, 0, 0);
	}
	for (unsigned i = 0; i < a.deopt_count; ++i) {
		const c64_deopt *d = &a.deopts[i];
		if (d->reason != C64_DEOPT_MEMORY)
			continue;
		uint32_t w = a.words[d->offset / 4];
		wide += d->size == 16 && w == rv_vmem(d->access == C64_ACCESS_WRITE, 8,
											(w >> 7) & 31u, (w >> 15) & 31u);
	}
	unsigned hot_relocs = 0;
	for (unsigned i = 0; i < a.reloc_count; ++i)
		hot_relocs += a.relocs[i].offset < a.cold_offset;
	printf("pot3d %#x hot=%u loop=%u total=%u spills=%u vset=%u aperture=%u frflags=%u relocs=%u/%u e64=%u\n",
			pc, hot, end - begin, a.word_count, spills, configs, checks, reads, hot_relocs,
			a.reloc_count, wide);
	C64_CHECK(!spills && !configs && !checks);
	bool long_loop = ops == stencil;
	C64_CHECK(wide == (long_loop ? 15u : 7u) && direct == (long_loop ? 6u : 2u));
	C64_CHECK(reads == 1);
	C64_CHECK(end - begin <= (long_loop ? 110u : 59u));
	C64_CHECK(hot <= (long_loop ? 186u : 100u) && hot_relocs <= (long_loop ? 25u : 21u));
}

static void update_replay(unsigned sample) {
	c64_test_begin("Indexed FMA replay preserves precisely the store and flags before the failing FMA");
	c64_engine *ref = c64_test_chain_program(0x24888, update, C64_COUNT(update)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	const uint64_t one = UINT64_C(0x3ff0000000000000);
	/* Exchange which FMA is inexact in the low lane. Invalid in the
		second high lane must discard only the second FMA's NX. */
	c64_vector128 data[] = {
		{one + (sample == 0), 0x7ff0000000001234}, {0, one},
		{0, one}, {one + (sample == 1), one}
	};
	if (sample == 2)
		data[3].hi = 0xfff8000000005678; /* replay before the first store */
	if (sample == 3) {
		data[3].hi = 1;
		data[2].hi = UINT64_C(1) << 52;
	}
	C64_REQUIRE(c64_vm_write(ref->vm, 0x52000, data, sizeof(data), nullptr) == C64_OK);
	ref->context.x[2] = 0x52000;
	ref->context.x[3] = 0x52010;
	ref->context.x[4] = 0x52020;
	ref->context.x[7] = 0x52030;
	ref->context.x[5] = 16;
	ref->context.v[1] = (c64_vector128){one + 1, sample == 3 ? UINT64_C(0xbfc0000000000000) : one};
	ref->context.fpsr = 0x08000002;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_jit *j = jit->jit;
	j->open_budget = true;
	c64_jit_block *b;
	C64_REQUIRE(c64_jit_lookup(jit, jit->context.pc, false, &b) == C64_OK && b->rx.base);
	C64_REQUIRE(b->key.count == C64_COUNT(update) && (b->key.flags & C64_INDEX_GUARD));
	c64_native_frame f = {.ctx = &jit->context, .vm = jit->vm, .jit = j, .entry = b->rx.base,
						.bias = jit->vm->direct.bias, .table = j->table,
						.exit = (uint8_t *)j->trampoline.base + j->exit_offset};
	uint64_t token = c64_native_call(&j->trampoline, &f, C64_COUNT(update));
	C64_CHECK(c64_native_result(&f, token) == C64_REPLAY_EXIT);
	unsigned retired = sample < 2 ? 6u : 2u;
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, retired});
	C64_CHECK(first.kind == C64_EXIT_LIMIT && ref->context.pc.value == jit->context.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr);
	c64_vector128 want[4], got[4];
	C64_REQUIRE(c64_vm_read(ref->vm, 0x52000, want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52000, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(want, got, sizeof(got)));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void pot3d_run(unsigned pc, const uint32_t *ops, unsigned n, bool replay) {
	uint32_t program[C64_COUNT(stencil) + 1];
	memcpy(program, ops, n * sizeof(*ops));
	program[n] = 0xd4000001; /* svc #0 */
	c64_engine *ref = c64_test_chain_program(pc, program, n + 1), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	const uint64_t one = UINT64_C(0x3ff0000000000000);
	const unsigned index = ops == stencil ? 0u : 1u;
	for (unsigned g = 0; g < 31; ++g) {
		/* Also exercise addresses aligned to eight bytes but not sixteen. */
		ref->context.x[g] = 0x52008u + 128u * g;
		c64_vector128 row[3];
		for (unsigned i = 0; i < C64_COUNT(row); ++i)
			row[i] = (c64_vector128){one + g + i, one + ((uint64_t)g << 45)};
		/* One invalid lane forces replay with a live, inexact accumulator.
			The other lane detects applying the same FMA twice. */
		if (replay && g == (index ? 2u : 24u))
			row[1].hi = 0x7ff0000000001234;
		C64_REQUIRE(c64_vm_write(ref->vm, ref->context.x[g], row, sizeof(row), nullptr) == C64_OK);
	}
	ref->context.v[1] = (c64_vector128){one + 1, one};
	ref->context.x[index] = 0;
	ref->context.x[5] = 48;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 3 * n + 1});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && first.kind == actual.kind && first.pc.value == actual.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr && ref->context.nzcv == jit->context.nzcv);
	C64_CHECK((jit->context.fpsr & 17u) == (replay ? 17u : 16u));
	uint8_t want[4096], got[4096];
	C64_REQUIRE(c64_vm_read(ref->vm, 0x52000, want, sizeof(want), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52000, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(want, got, sizeof(got)));
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){pc}, nullptr);
	C64_CHECK(b && b->rx.base && b->key.count == n && (b->key.flags & C64_INDEX_GUARD) && !b->guard_fails);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void pot3d_page_straddle_and_upper_aperture(void) {
	c64_test_begin("pot3d indexed loops stay guarded across 8B-aligned page straddles and >16 GiB bases");
	uint32_t program[C64_COUNT(update) + 1];
	memcpy(program, update, sizeof(update));
	program[C64_COUNT(update)] = 0xd4000001; /* svc #0 */
	/* Use a base in [16 GiB, 32 GiB) starting 8 bytes before a page boundary,
		and iterate across three consecutive 4 KiB page boundaries (0xff8). */
	const uint64_t base_page = UINT64_C(0x500000000);
	const uint64_t span = 4u * 4096u;
	c64_engine *ref = c64_test_chain_program(0x24888, program, C64_COUNT(program)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{base_page}, {span}}, 3) == C64_OK);
	const uint64_t one = UINT64_C(0x3ff0000000000000);
	uint64_t init[512];
	for (unsigned i = 0; i < C64_COUNT(init); ++i)
		init[i] = one + (uint64_t)(i & 31u);
	for (uint64_t off = 0; off < span; off += sizeof(init))
		C64_REQUIRE(c64_vm_write(ref->vm, base_page + off, init, sizeof(init), nullptr) == C64_OK);
	ref->context.x[2] = base_page + 0x0ff8u;
	ref->context.x[3] = base_page + 0x0ff8u;
	ref->context.x[4] = base_page + 0x0ff8u;
	ref->context.x[7] = base_page + 0x0ff8u;
	ref->context.v[1] = (c64_vector128){one + 1, one};
	ref->context.x[1] = 0;
	ref->context.x[5] = 3u * 4096u; /* 768 iterations crossing 3 page boundaries at 0xff8 */
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view first = c64_engine_run(ref, (c64_budget){true, 800 * C64_COUNT(update)});
	c64_report_view actual = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(first.kind == C64_EXIT_SYSCALL && actual.kind == first.kind &&
			actual.pc.value == first.pc.value);
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(ref->context.fpsr == jit->context.fpsr && ref->context.nzcv == jit->context.nzcv);
	uint8_t want[4096], got[4096];
	for (uint64_t off = 0; off < span; off += sizeof(want)) {
		C64_REQUIRE(c64_vm_read(ref->vm, base_page + off, want, sizeof(want), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_read(jit->vm, base_page + off, got, sizeof(got), nullptr) == C64_OK);
		C64_CHECK(!memcmp(want, got, sizeof(got)));
	}
	c64_jit_block *b = c64_jit_find(jit, (c64_guest_pc){0x24888}, nullptr);
	C64_CHECK(b && b->rx.base && (b->key.flags & C64_INDEX_GUARD) && !b->unguarded && !b->guard_fails);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void indexed_forms(void) {
	c64_test_begin("Indexed Q proof rejects changing bases, extensions and oversized steps");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
								C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_INDEX_GUARD}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	const struct {
		uint32_t load, step;
		bool checked, wide;
	} cases[] = {
		{0x3ce06ae1, 0xd1004000, false, true}, /* sub x0, x0, #16 */
		{0x3ce07ae1, 0x91000400, false, true}, /* x0, lsl #4 */
		{0x3ce06ae1, 0x91000400, false, false}, /* byte stride loses alignment */
		{0x3ce06ae1, 0x91400800, true, false}, /* step 8192 */
		{0x3ce07ae1, 0x91400400, true, false}, /* scaled step 65536 */
		{0x3ce06ae1, 0x910042f7, true, false}, /* mutable x23 */
		{0x3ce0cae1, 0x91004000, true, false}, /* SXTW */
		{0x3ce04ae1, 0x91004000, true, false}, /* UXTW */
	};
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count;
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		const uint32_t ops[] = {cases[i].load, 0x4e63cc41, cases[i].step, 0xeb0000bf, 0x54ffff81};
		r.key.count = C64_COUNT(ops);
		memcpy(r.key.source, ops, sizeof(ops));
		C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		uint32_t w = a.words[a.deopts[0].offset / 4];
		C64_CHECK(w == rv_vmem(false, cases[i].wide ? 8u : 1u, (w >> 7) & 31u, R_A0));
		bool checked = false;
		for (unsigned j = 0; j < a.cold_offset / 4; ++j)
			checked |= a.words[j] == rv_i(RV_IMM, R_T0, 5, R_A1, C64_APERTURE_BITS) ||
						a.words[j] == rv_i(RV_IMM, R_T0, 5, R_A0, C64_APERTURE_BITS);
		C64_CHECK(checked == cases[i].checked);
	}

	c64_test_begin("Scaled D and S addressing shares an entry proof across iterations");
	const uint32_t scaled[] = {
		0xfc607ae1, 0xfc207b01, /* ldr/str d1, [x23/x24, x0, lsl #3] */
		0xbc607b22, 0xbc207b42, /* ldr/str s2, [x25/x26, x0, lsl #2] */
		0x91000400, 0xeb0000bf, 0x54ffff41, 0xd4000001,
	};
	r.key.count = C64_COUNT(scaled) - 1;
	memcpy(r.key.source, scaled, r.key.count * sizeof(*scaled));
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned fused = 0;
	for (unsigned j = 0; j < a.cold_offset / 4; ++j) {
		uint32_t w = a.words[j];
		C64_CHECK(w != rv_i(RV_IMM, R_T0, 5, R_A1, C64_APERTURE_BITS));
		uint32_t op = w & ~(0x3ffu << 15);
		fused += op == rv_scalar(RV_SH2ADD, R_A0, 0, 0) || op == rv_scalar(RV_SH3ADD, R_A0, 0, 0);
	}
	C64_CHECK(fused == 4);
	c64_engine *jit = c64_test_chain_program(0x40000, scaled, C64_COUNT(scaled));
	C64_REQUIRE(jit);
	jit->profile = r.profile;
	C64_REQUIRE(c64_vm_map(jit->vm, (c64_guest_range){{0x52000}, {4096}}, 3) == C64_OK);
	uint8_t src[32], got[32];
	for (unsigned i = 0; i < sizeof(src); ++i)
		src[i] = (uint8_t)(37u * i + 19u);
	C64_REQUIRE(c64_vm_write(jit->vm, 0x52000, src, sizeof(src), nullptr) == C64_OK);
	jit->context.x[23] = jit->context.x[25] = 0x52000;
	jit->context.x[24] = 0x52100;
	jit->context.x[26] = 0x52200;
	jit->context.x[5] = 4;
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	C64_CHECK(c64_engine_run(jit, (c64_budget){0}).kind == C64_EXIT_SYSCALL);
	C64_CHECK(jit->context.x[0] == 4);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52100, got, sizeof(got), nullptr) == C64_OK);
	C64_CHECK(!memcmp(src, got, sizeof(src)));
	C64_REQUIRE(c64_vm_read(jit->vm, 0x52200, got, 16, nullptr) == C64_OK);
	C64_CHECK(!memcmp(src, got, 16));
	c64_engine_destroy(jit);

	c64_test_begin("Indexed Q load saves its old destination when all 32 vectors are dirty");
	for (unsigned q = 0; q < 32; ++q)
		r.key.source[q] = 0x4e208400u | q | q << 5 | q << 16; /* add vq.16b, vq.16b, vq.16b */
	r.key.source[32] = 0x3ce06ae1; /* ldr q1, [x23, x0] */
	r.key.count = 33;
	C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned load = 0;
	for (unsigned j = 0; j < a.deopt_count; ++j)
		if (a.deopts[j].reason == C64_DEOPT_MEMORY)
			load = a.deopts[j].offset / 4;
	C64_REQUIRE(load != 0);
	C64_CHECK(a.words[load] == rv_vmem(false, 1, 1, R_A0));
	bool saved = false;
	for (unsigned j = 0; j < load; ++j)
		saved |= a.words[j] == rv_vmem(true, 1, 1, R_T0);
	C64_CHECK(saved);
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
		/* Both operands read the same NEON register at different element widths. */
		0x2e241085, /* uaddw v5.8h, v4.8h, v4.8b */
		0x0e6510a6, /* saddw v6.4s, v5.4s, v5.4h */
		0x2ea630c7, /* usubw v7.2d, v6.2d, v6.2s */
		0x0e243084, /* ssubw v4.8h, v4.8h, v4.8b */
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

static unsigned count_vaes_words(const c64_artifact *a, unsigned *last_vs1) {
	unsigned n = 0;
	for (unsigned i = 0; i < a->word_count; ++i) {
		uint32_t w = a->words[i];
		if ((w & 127u) == 0x77u && (w >> 26) == 0x29u) {
			if (last_vs1)
				*last_vs1 = (w >> 15) & 31u;
			++n;
		}
	}
	return n;
}

static void aes_zvkned_fusion(void) {
	c64_test_begin("RVV Zvkned AESE+AESMC / AESD+AESIMC fusion and guardrails");
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	const struct {
		uint32_t insns[4];
		unsigned count;
		bool exact;
		unsigned want_vaes;
		unsigned want_vs1;
	} cases[] = {
		/* Fused AESE+AESMC -> single vaesem.vs (vs1=2) */
		{{0x4e284820u, 0x4e286800u}, 2, false, 1u, 2u},
		/* Fused AESD+AESIMC -> single vaesdm.vs (vs1=0) */
		{{0x4e285820u, 0x4e287800u}, 2, false, 1u, 0u},
		/* Exact mode must not fuse */
		{{0x4e284820u, 0x4e286800u}, 2, true, 3u, 2u},
		/* Different destination register (v2 != v0) must not fuse */
		{{0x4e284820u, 0x4e286802u}, 2, false, 3u, 2u},
		/* Mismatched encrypt/decrypt (AESE + AESIMC) must not fuse */
		{{0x4e284820u, 0x4e287800u}, 2, false, 3u, 0u},
	};
	for (size_t c = 0; c < C64_COUNT(cases); ++c) {
		c64_frozen req = {
			.profile = prof,
			.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
					.abi = C64_NATIVE_ABI,
					.flags = C64_SCALAR_ISA | C64_CHAIN | C64_OPEN_BUDGET | C64_RVV | C64_ZVCRYPTO,
					.exact = cases[c].exact, .count = cases[c].count},
		};
		for (unsigned i = 0; i < cases[c].count; ++i)
			req.key.source[i] = cases[c].insns[i];
		C64_REQUIRE(c64_profile_identity(&req.profile, &req.key.profile) == C64_OK);
		c64_artifact a;
		c64_guest_pc edges[C64_LINKS];
		unsigned ecount = 0;
		C64_REQUIRE(c64_jit_compile(&req, &a, edges, &ecount) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		unsigned last_vs1 = 99u;
		unsigned vaes_n = count_vaes_words(&a, &last_vs1);
		C64_CHECK(vaes_n == cases[c].want_vaes);
		C64_CHECK(last_vs1 == cases[c].want_vs1);
	}
	/* Differential execution of fused AESE+AESMC and AESD+AESIMC (non-exact). */
	const uint32_t prog[] = {
		0x4e284820u, /* aese v0.16b, v1.16b */
		0x4e286800u, /* aesmc v0.16b, v0.16b */
		0x4e284840u, /* aese v0.16b, v2.16b */
		0x4e286800u, /* aesmc v0.16b, v0.16b */
		0x4e285843u, /* aesd v3.16b, v2.16b */
		0x4e287863u, /* aesimc v3.16b, v3.16b */
		0x4e285823u, /* aesd v3.16b, v1.16b */
		0x4e287863u, /* aesimc v3.16b, v3.16b */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[0] = (c64_vector128){UINT64_C(0x3243f6a8885a308d), UINT64_C(0x313198a2e0370734)};
	ref->context.v[1] = (c64_vector128){UINT64_C(0x2b7e151628aed2a6), UINT64_C(0xabf7158809cf4f3c)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0xa0fafe1788542cb1), UINT64_C(0x23a339392a6c7605)};
	ref->context.v[3] = (c64_vector128){UINT64_C(0x3925841d02dc09fb), UINT64_C(0xdc118597196a0b32)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_AUTO;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(!memcmp(&ref->context.v[0], &jit->context.v[0], sizeof(c64_vector128)));
	C64_CHECK(!memcmp(&ref->context.v[3], &jit->context.v[3], sizeof(c64_vector128)));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
	/* Branch-join differential test: cbz skips AESE into AESMC vs fallthrough AESE+AESMC. */
	const uint32_t join_prog[] = {
		0xb4000040u, /* cbz x0, +8 (to aesmc) */
		0x4e284820u, /* aese v0.16b, v1.16b */
		0x4e286800u, /* aesmc v0.16b, v0.16b */
		0xf1000421u, /* subs x1, x1, #1 */
		0x54ffff81u, /* b.ne -16 */
		0xd4200000u, /* brk #0 */
	};
	for (unsigned skip = 0; skip < 2; ++skip) {
		ref = c64_test_chain_program(0x40000, join_prog, C64_COUNT(join_prog));
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[0] = skip ? 0u : 1u;
		ref->context.x[1] = 4u;
		ref->context.v[0] = (c64_vector128){UINT64_C(0x3243f6a8885a308d), UINT64_C(0x313198a2e0370734)};
		ref->context.v[1] = (c64_vector128){UINT64_C(0x2b7e151628aed2a6), UINT64_C(0xabf7158809cf4f3c)};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		r0 = c64_engine_run(ref, (c64_budget){true, 64});
		j0 = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(!memcmp(&ref->context.v[0], &jit->context.v[0], sizeof(c64_vector128)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void neon_64bit_skip_zero_and_unzip_regression(void) {
	c64_test_begin("P0-4/P2-3: 64-bit NEON skip_zero_hi, vmv.x.s store, and direct-rd UZP1/UZP2");
	/* 64-bit chain: add v2.2s, v0.2s, v1.2s; eor v2.8b, v2.8b, v3.8b; str d2, [x0];
		uzp1 v4.4s, v0.4s, v1.4s; uzp2 v0.4s, v0.4s, v1.4s; brk #0 */
	const uint32_t prog[] = {
		0x0ea18402u, /* add v2.2s, v0.2s, v1.2s */
		0x2e231c42u, /* eor v2.8b, v2.8b, v3.8b */
		0xfd000002u, /* str d2, [x0] */
		0x4e811804u, /* uzp1 v4.4s, v0.4s, v1.4s */
		0x4e815800u, /* uzp2 v0.4s, v0.4s, v1.4s (aliases rd == rn) */
		0xd4200000u, /* brk #0 */
	};
	/* Code-size gate: compile directly and verify compact RVV hot body. */
	c64_frozen req = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.count = C64_COUNT(prog) - 1u, .abi = C64_NATIVE_ABI,
							.flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
								C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD}};
	req.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&req.profile, &req.key.profile) == C64_OK);
	memcpy(req.key.source, prog, (C64_COUNT(prog) - 1u) * sizeof(prog[0]));
	c64_artifact a = {0};
	c64_guest_pc edges[2] = {0};
	unsigned count = 0;
	C64_REQUIRE(c64_jit_compile(&req, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned hot_words = a.cold_offset ? a.cold_offset / 4u : a.word_count;
	C64_CHECK(hot_words <= 64u);
	if (!c64_native_available() || !c64_host_capabilities().vlenb)
		return;
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {C64_PAGE_SIZE}}, 3) == C64_OK);
	ref->context.x[0] = 0x50000;
	ref->context.v[0] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
	ref->context.v[1] = (c64_vector128){UINT64_C(0x0102030405060708), UINT64_C(0x1020304050607080)};
	ref->context.v[2] = (c64_vector128){UINT64_C(0xffffffffffffffff), UINT64_C(0xdeadbeefcafebabe)};
	ref->context.v[3] = (c64_vector128){UINT64_C(0x0f0f0f0f0f0f0f0f), UINT64_C(0xf0f0f0f0f0f0f0f0)};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(!memcmp(&ref->context.v[0], &jit->context.v[0], sizeof(c64_vector128)));
	C64_CHECK(!memcmp(&ref->context.v[2], &jit->context.v[2], sizeof(c64_vector128)));
	C64_CHECK(jit->context.v[2].hi == 0);
	C64_CHECK(!memcmp(&ref->context.v[4], &jit->context.v[4], sizeof(c64_vector128)));
	uint64_t rmem = 0, jmem = 0;
	C64_REQUIRE(c64_vm_read(ref->vm, 0x50000, &rmem, sizeof(rmem), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_read(jit->vm, 0x50000, &jmem, sizeof(jmem), nullptr) == C64_OK);
	C64_CHECK(rmem == jmem);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
	/* High-pressure regression: dirty all 32 V-registers before direct-rd UZP1/UZP2
		so rv_v_scratch() must spill a dirty register without clobbering rv_v_half_config(). */
	uint32_t pressure[36];
	unsigned pn = 0;
	for (unsigned r = 0; r < 32u; ++r)
		pressure[pn++] = 0x4e208400u | (r << 5) | r; /* add vR.16b, vR.16b, v0.16b */
	pressure[pn++] = 0x4e031825u; /* uzp1 v5.16b, v1.16b, v3.16b (odd srcs, direct_rd) */
	pressure[pn++] = 0x4e845847u; /* uzp2 v7.4s, v2.4s, v4.4s (direct_rd, sh=32) */
	pressure[pn++] = 0x0e4618a8u; /* uzp1 v8.4h, v5.4h, v6.4h (64-bit, direct_rd) */
	pressure[pn++] = 0xd4200000u; /* brk #0 */
	ref = c64_test_chain_program(0x41000, pressure, pn);
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	for (unsigned r = 0; r < 32u; ++r)
		ref->context.v[r] = (c64_vector128){
			UINT64_C(0x0102030405060708) * (r + 1u),
			UINT64_C(0x1112131415161718) * (r + 3u)};
	jit = nullptr;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	r0 = c64_engine_run(ref, (c64_budget){true, 64});
	j0 = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void baseline_dead_flags_simd_and_peephole_regression(void) {
	c64_test_begin("P1-1/P2-1: baseline dead-flag liveness across SIMD/CBZ and IR peephole fold");
	/* Exact libmonitor.so sequence: ands x11, x10, #0x1f; mov w12, #0x20; movi v0.2d, #0;
		csel x11, x12, x11, eq; subs x12, x12, #0x20; brk #0 */
	const uint32_t prog[] = {
		0xf240114bu, /* ands x11, x10, #0x1f */
		0x5280040cu, /* mov w12, #0x20 */
		0x6f00e400u, /* movi v0.2d, #0 */
		0x9a8b018bu, /* csel x11, x12, x11, eq */
		0xf100818cu, /* subs x12, x12, #0x20 */
		0xd4200000u, /* brk #0 */
	};
	/* Verify baseline lowering emits ctx->flag_op store (not elided) for ands before movi+csel. */
	c64_decoded pre[C64_COUNT(prog)] = {0};
	c64_frozen req = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.count = C64_COUNT(prog) - 1u, .abi = C64_NATIVE_ABI,
							.flags = C64_CHAIN | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD |
								C64_OPEN_BUDGET | C64_DEAD_NEXT},
					.predecoded = pre, .baseline = true};
	req.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&req.profile, &req.key.profile) == C64_OK);
	for (unsigned k = 0; k < req.key.count; ++k) {
		req.key.source[k] = prog[k];
		c64_guest_pc pc = {0x40000 + k * 4u};
		if (c64_decode(pc, prog[k], &req.profile, &pre[k]) != C64_DECODED) {
			c64_helper h = {0};
			C64_REQUIRE(c64_helper_classify(prog[k], &h));
			pre[k] = (c64_decoded){.pc = pc, .word = prog[k], .info = c64_opcode_metadata(C64_OP_SIMD)};
		}
	}
	c64_artifact a = {0};
	c64_guest_pc edges[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(rv_baseline_lower(&req, &a, edges, &sc) && a.is_baseline && a.word_count > 0u);
	bool saw_flag_kind_store = false;
	int fkind_off = (int)offsetof(c64_native_frame, flag_kind);
	for (uint32_t i = 0; i < a.word_count; ++i) {
		uint32_t w = a.words[i];
		if ((w & 127u) == 0x23u && ((w >> 15) & 31u) == 8u) {
			int imm = (int)((((w >> 25) & 127u) << 5) | ((w >> 7) & 31u));
			if (imm & 2048)
				imm -= 4096;
			if (imm == fkind_off)
				saw_flag_kind_store = true;
		}
	}
	C64_CHECK(saw_flag_kind_store);
	/* Peephole IR test: (x << 3) << 4, and(uxtb(x), 0xff), (x ^ 0x55) ^ 0x55. */
	const uint32_t fold_prog[] = {
		0xd37df000u, /* lsl x0, x0, #3 */
		0xd37ce000u, /* lsl x0, x0, #4 */
		0xd3401c21u, /* uxtb x1, x1 */
		0x92401c21u, /* and x1, x1, #0xff */
		0xd2800aa3u, /* mov x3, #0x55 */
		0xca030042u, /* eor x2, x2, x3 */
		0xca030042u, /* eor x2, x2, x3 */
		0xd4200000u, /* brk #0 */
	};
	c64_frozen freq = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.count = C64_COUNT(fold_prog) - 1u, .abi = C64_NATIVE_ABI,
							.flags = C64_CHAIN | C64_SCALAR_ISA | C64_OPEN_BUDGET |
								C64_DIRECT_VA | C64_GUARD}};
	C64_REQUIRE(c64_profile_identity(&freq.profile, &freq.key.profile) == C64_OK);
	memcpy(freq.key.source, fold_prog, freq.key.count * sizeof(fold_prog[0]));
	C64_REQUIRE(c64_jit_compile(&freq, &a, edges, &sc) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	if (!c64_native_available())
		return;
	for (unsigned x10_val = 0; x10_val < 2; ++x10_val) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[10] = x10_val ? 64u : 45u;
		ref->context.nzcv = x10_val ? 0u : (UINT32_C(1) << 30); /* opposite stale Z flag */
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.x[11] == jit->context.x[11]);
		C64_CHECK(jit->context.x[11] == (x10_val ? 32u : 13u));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	c64_engine *ref = c64_test_chain_program(0x40000, fold_prog, C64_COUNT(fold_prog)), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->context.x[0] = 0x12345u;
	ref->context.x[1] = 0xabcdef98u;
	ref->context.x[2] = UINT64_C(0x1122334455667788);
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(ref->context.x[0] == jit->context.x[0] && jit->context.x[0] == (0x12345u << 7));
	C64_CHECK(ref->context.x[1] == jit->context.x[1] && jit->context.x[1] == 0x98u);
	C64_CHECK(ref->context.x[2] == jit->context.x[2] &&
			jit->context.x[2] == UINT64_C(0x1122334455667788));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

void c64_test_rvv_lowerings(void) {
	indexed_forms();
	c64_test_begin("Indexed pot3d vector loop shapes");
	pot3d_form(0x243f0, stencil, C64_COUNT(stencil));
	pot3d_form(0x24888, update, C64_COUNT(update));
	for (unsigned sample = 0; sample < 4; ++sample)
		update_replay(sample);
	for (unsigned i = 0; i < 2; ++i) {
		c64_test_begin("pot3d stencil loop matches the interpreter across FMLA and replay");
		pot3d_run(0x243f0, stencil, C64_COUNT(stencil), i != 0);
		c64_test_begin("pot3d update loop matches the interpreter across stores and FMLS replay");
		pot3d_run(0x24888, update, C64_COUNT(update), i != 0);
	}
	pot3d_page_straddle_and_upper_aperture();
	phase2_hot_lowerings();
	dirty_lane_load_unguarded();
	carry_arithmetic_and_prefetch();
	simd_stnp_ldnp_pair();
	high_va_cas_and_host_thunk_bounds();
	atomic_cold_exit_preserves_deferred_flags();
	unaligned_segment_load_store();
	aes_zvkned_fusion();
	neon_64bit_skip_zero_and_unzip_regression();
	baseline_dead_flags_simd_and_peephole_regression();
}
