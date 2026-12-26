#include "test.h"
#include "../oracle/oracle.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/rv64.h"
#include "compile/backend/rv64/emitter.h"
#include "core/host/linux/host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void widening_word_aliases(void) {
	c64_test_begin("RVV .wv artifacts require distinct wide and narrow source registers");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_RVV | C64_CHAIN, .count = 1}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	const uint32_t ops[] = {0x2e241085, 0x0e241085, 0x2e243085, 0x0e243085};
	for (unsigned i = 0; i < C64_COUNT(ops); ++i) {
		r.key.source[0] = ops[i]; /* uaddw, saddw, usubw, ssubw with Rn == Rm */
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned count;
		C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		uint32_t old = rv_vop(52u + i, MVV, 5, 4, 4);
		uint32_t j = 0;
		while (j < a.word_count && (a.words[j] & ~(31u << 15)) != (old & ~(31u << 15)))
			++j;
		C64_REQUIRE(j < a.word_count && a.words[j] != old);
		a.words[j] = old;
		C64_CHECK(c64_artifact_check_layout(&a) == C64_ERR_FORMAT);
		C64_CHECK(rv_vector_word(rv_vop(48u + i, MVV, 5, 4, 4))); /* .vv can share */
	}
}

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
		bool hash_form = !strncmp(sample.name, "neon.rvv.", 9);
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

static void precision_encodings(void) {
	c64_test_begin("FCVTL/N encodings, disjoint operands, X100 serialization and FP16 exclusion");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_RVV | C64_CHAIN, .count = 2}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	r.key.source[0] = 0x1e630106u; /* ucvtf d6, w8 leaves a scalar FP writer pending */
	for (unsigned variant = 0; variant < 8; ++variant) {
		bool widen = (variant & 4u) != 0, upper = (variant & 2u) != 0;
		unsigned d = variant & 1u;
		uint32_t word = 0x0e616820u | (widen ? 1u << 12 : 0u) | (upper ? 1u << 30 : 0u) | d;
		c64_helper h;
		C64_REQUIRE(c64_helper_classify(word & ~(1u << 22), &h) && h.id == C64_H_VFP_PRECISION);
		C64_CHECK(!rv_vector_form(&h));
		C64_REQUIRE(c64_helper_classify(word, &h) && rv_vector_form(&h));
		C64_CHECK(h.effects.read_vec == (2u | (!widen && upper ? 1u << d : 0u)));
		r.key.source[1] = word;
		c64_artifact a;
		c64_guest_pc edges[2];
		unsigned count;
		C64_REQUIRE(c64_jit_compile(&r, &a, edges, &count) == C64_OK);
		C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
		unsigned conversions = 0, slides = 0;
		uint32_t config = 0;
		for (uint32_t i = 0; i < a.word_count; ++i) {
			uint32_t w = a.words[i];
			if ((w & 0x707fu) == 0x7057u)
				config = w;
			/* Assembler encodings with vd and vs2 masked out. */
			uint32_t op = w & 0xfe0ff07fu;
			if (op == (widen ? 0x4a061057u : 0x4a0a1057u)) {
				++conversions;
				C64_CHECK(config == 0xc1717057u); /* vl=2, e32,mf2,tu,mu */
				C64_CHECK(i && a.words[i - 1] == 0x00102073u); /* csrrs zero,fflags,zero */
				C64_CHECK(((w >> 7) & 31u) != ((w >> 20) & 31u));
				C64_CHECK(!rv_vector_word(op) && !rv_decode_isa(w, C64_SCALAR_ISA, nullptr));
			}
			if (op == 0x3e00b057u || op == 0x3a00b057u) {
				++slides;
				C64_CHECK(config == 0xc1817057u); /* vl=2, e64,m1,tu,mu */
				C64_CHECK(op == (widen ? 0x3e00b057u : 0x3a00b057u));
			}
		}
		C64_CHECK(conversions == 1 && slides == (unsigned)upper);
	}
}

static bool precision_configure(c64_engine *jit, bool exact) {
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_BIASED;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.jit_stats = exact;
	return c64_engine_configure(jit, &cfg) == C64_OK;
}

static void precision_compare(c64_engine *ref, c64_engine *jit, uint32_t raised, bool cold) {
	jit->context = ref->context;
	uint32_t expected = ref->context.fpsr | raised;
	c64_jit_stats before = c64_engine_jit_stats(jit);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 128});
	c64_report_view b = c64_engine_run(jit, (c64_budget){jit->jit->exact, 128});
	C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == a.kind && b.pc.value == a.pc.value);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
	C64_CHECK(ref->context.fpcr == jit->context.fpcr && ref->context.nzcv == jit->context.nzcv);
	C64_CHECK(ref->context.fpsr == expected && jit->context.fpsr == expected);
	if (jit->jit->exact) {
		c64_jit_stats after = c64_engine_jit_stats(jit);
		C64_CHECK(a.instructions == b.instructions && after.compiled_blocks > 0);
		C64_CHECK(after.fallbacks - before.fallbacks == (unsigned)cold);
		C64_CHECK(after.native_instructions - before.native_instructions == a.instructions - (unsigned)cold);
		C64_CHECK(!after.instruction_helper_calls);
	}
}

static void precision_cases(void) {
	enum { IOC = 1, OFC = 4, UFC = 8, IXC = 16, IDC = 128, FZ = 1u << 24, DN = 1u << 25 };
	typedef struct {
		const char *name;
		uint64_t lo, hi;
		uint32_t fpcr, raised;
		bool cold;
	} sample;
	static const sample from_s[] = {
		{"normal", 0xc02000003fc00000, 0, 0, 0, false},
		{"subnormal", 0x807fffff00000001, 0, 0, 0, false},
		{"signed zero", 0x8000000000000000, 0, 0, 0, false},
		{"infinity", 0xff8000007f800000, 0, 0, 0, false},
		{"quiet payload", 0x3f800000ffc12345, 0, 0, 0, true},
		{"signaling payload", 0x7fa1234540000000, 0, 0, IOC, true},
		{"flush input", 0x8000000100000001, 0, FZ, IDC, true},
		{"default NaN", 0x3f800000ffc12345, 0, DN, 0, true},
		{"alternate handling", 0x404000003f800000, 0, 2, 0, true},
		{"trap enable", 0x404000003f800000, 0, 1u << 8, 0, true},
	};
	static const sample from_d[] = {
		{"normal", 0x3ff8000000000000, 0xc004000000000000, 0, 0, false},
		{"ties to even", 0x3ff0000010000000, 0xbff0000030000000, 0, IXC, false},
		{"exact subnormal", 0x36a0000000000000, 0xb80fffffc0000000, 0, 0, false},
		{"exact min normal", 0x3810000000000000, 0xb810000000000000, 0, 0, false},
		{"tiny rounds up", 0x380fffffffffffff, 0, 0, UFC | IXC, true},
		{"negative tiny tie", 0, 0xb80fffffe0000000, 0, UFC | IXC, true},
		{"normal rounds down", 0x3810000000000001, 0, 0, IXC, true},
		{"underflow", 1, 0xb690000000000000, 0, UFC | IXC, true},
		{"overflow", 0xffefffffffffffff, 0x47f0000000000000, 0, OFC | IXC, true},
		{"signed zero", 0, 0x8000000000000000, 0, 0, false},
		{"infinity", 0x7ff0000000000000, 0xfff0000000000000, 0, 0, false},
		{"quiet payload", 0xfffabcd123456789, 0, 0, 0, true},
		{"signaling payload", 0, 0x7ff123456789abcd, 0, IOC, true},
		{"round up", 0x3ff0000000000001, 0xbff0000000000001, 1u << 22, IXC, true},
		{"flush output", 0x36a0000000000000, 0, FZ, UFC, true},
		{"default NaN", 0xfffabcd123456789, 0, DN, 0, true},
	};
	const uint64_t poison = UINT64_C(0x7f812345ffcabcde);
	for (unsigned variant = 0; variant < 8; ++variant) {
		bool widen = (variant & 4u) != 0, upper = (variant & 2u) != 0;
		unsigned d = variant & 1u;
		uint32_t word = 0x0e616820u | (widen ? 1u << 12 : 0u) | (upper ? 1u << 30 : 0u) | d;
		const uint32_t prog[] = {word, 0xd4000001u};
		c64_test_begin("prepare precision differential");
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && precision_configure(jit, true));
		unsigned count = widen ? C64_COUNT(from_s) : C64_COUNT(from_d);
		for (unsigned k = 0; k < count; ++k) {
			const sample *s = widen ? &from_s[k] : &from_d[k];
			char label[96];
			snprintf(label, sizeof(label), "FCVT%c%s v%u,v1 %s", widen ? 'L' : 'N',
					upper ? "2" : "", d, s->name);
			c64_test_begin(label);
			ref->context = (c64_guest_context){.pc = {0x40000}, .fpcr = s->fpcr, .fpsr = 0x08000002u};
			ref->context.v[0] = (c64_vector128){UINT64_C(0x123456789abcdef0), UINT64_MAX};
			ref->context.v[1] = (c64_vector128){s->lo, s->hi};
			if (widen)
				ref->context.v[1] = (c64_vector128){upper ? poison : s->lo, upper ? s->lo : poison};
			uint64_t old_lo = ref->context.v[d].lo;
			precision_compare(ref, jit, s->raised, s->cold);
			if (!widen)
				C64_CHECK(upper ? jit->context.v[d].lo == old_lo : jit->context.v[d].hi == 0);
		}
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void precision_dirty(void) {
	c64_test_begin("FCVTN2 consumes a scalar dirty low half and preserves deferred scalar IXC on replay");
	const uint32_t mixed[] = {
		0x4ea71ce1u, /* mov v1.16b, v7.16b */
		0x9e670085u, /* fmov d5, x4 */
		0x9e630000u, /* ucvtf d0, x0 */
		0x4e616820u, /* fcvtn2 v0.4s, v1.2d */
		0x0e617803u, /* fcvtl v3.2d, v0.2s */
		0x0e616865u, /* fcvtn v5.2s, v3.2d */
		0x9e6600a3u, /* fmov x3, d5 */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, mixed, C64_COUNT(mixed)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && precision_configure(jit, true));
	for (unsigned cold = 0; cold < 2; ++cold) {
		ref->context = (c64_guest_context){.pc = {0x40000}, .fpsr = 1};
		ref->context.x[0] = (UINT64_C(1) << 53) + 1; /* inexact integer conversion */
		ref->context.x[4] = UINT64_MAX;
		ref->context.v[7] = (c64_vector128){0x3ff8000000000000, cold ? 0xfff8123456789abc : 0};
		precision_compare(ref, jit, 16, cold != 0);
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);

	c64_test_begin("FCVTN2 scratch spills with 32 dirty Q registers before NaN replay");
	uint32_t full[34];
	for (unsigned q = 0; q < 32; ++q)
		full[q] = 0x6e205800u | q << 5 | q; /* mvn vQ.16b, vQ.16b */
	full[32] = 0x4e616bfeu; /* fcvtn2 v30.4s, v31.2d */
	full[33] = 0xd4000001u;
	ref = c64_test_chain_program(0x40000, full, C64_COUNT(full));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	for (unsigned q = 0; q < 32; ++q)
		ref->context.v[q] = (c64_vector128){q + 1, UINT64_C(0x123456789abcdef0) - q};
	ref->context.v[31] = (c64_vector128){~UINT64_C(0x7ff123456789abcd), UINT64_MAX};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && precision_configure(jit, true));
	precision_compare(ref, jit, 1, true);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void precision_loops(void) {
	c64_test_begin("Pinned FCVTN/FCVTN2 and FCVTL/FCVTL2 retain first-iteration IXC until exit");
	const uint32_t roundtrip[] = {
		0x0e616820u, /* fcvtn v0.2s, v1.2d */
		0x4e616840u, /* fcvtn2 v0.4s, v2.2d */
		0x0e617801u, /* fcvtl v1.2d, v0.2s */
		0x4e617802u, /* fcvtl2 v2.2d, v0.4s */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54ffff61u, /* b.ne -20 */
		0xd4000001u,
	};
	const uint32_t replay[] = {
		0x4e616820u, /* fcvtn2 v0.4s, v1.2d */
		0x4ea71ce1u, /* mov v1.16b, v7.16b (quiet NaN on next iteration) */
		0xf10004e7u, /* subs x7, x7, #1 */
		0x54ffffa1u, /* b.ne -12 */
		0xd4000001u,
	};
	for (unsigned cold = 0; cold < 2; ++cold) {
		c64_engine *ref = c64_test_chain_program(0x40000, cold ? replay : roundtrip,
							cold ? C64_COUNT(replay) : C64_COUNT(roundtrip)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[7] = cold ? 2u : 7u;
		ref->context.fpsr = 0x08000000u;
		ref->context.v[0] = (c64_vector128){0x0123456789abcdef, UINT64_MAX};
		ref->context.v[1] = (c64_vector128){0x3ff0000000000001, 0xc004000000000000};
		ref->context.v[2] = (c64_vector128){0x36a0000000000000, 0x8000000000000000};
		ref->context.v[7] = (c64_vector128){0, 0xfff8abcd12345678};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && precision_configure(jit, false));
		precision_compare(ref, jit, 16, cold != 0);
		unsigned flags = C64_GUARD | C64_DIRECT_VA | C64_OPEN_BUDGET | C64_RVV;
		C64_CHECK((jit->jit->flags & flags) == flags);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void fp_code_size(c64_frozen *r, unsigned n, unsigned guards, unsigned flag_reads,
						unsigned hot_limit, unsigned reloc_limit) {
	c64_artifact a;
	c64_guest_pc edges[2];
	unsigned count;
	r->key.count = n;
	C64_REQUIRE(c64_jit_compile(r, &a, edges, &count) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned hot = a.cold_offset / 4, reads = 0, calls = 0;
	C64_REQUIRE(hot && hot < a.word_count);
	for (unsigned i = 0; i < hot; ++i) {
		reads += (a.words[i] & ~(31u << 7)) == rv_csr(0, 2, 0, 1);
		C64_CHECK(a.words[i] != rv_j(R_T0, 0));
	}
	for (unsigned i = hot; i < a.word_count; ++i)
		calls += a.words[i] == rv_j(R_T0, 0);
	C64_CHECK(reads == flag_reads && calls == guards);
	unsigned hot_relocs = 0;
	for (unsigned i = 0; i < a.reloc_count; ++i)
		hot_relocs += a.relocs[i].offset < a.cold_offset;
	C64_CHECK(hot <= hot_limit && hot_relocs <= reloc_limit);
}

static void fp_stencils(bool execute) {
	c64_test_begin("Interleaved scalar D loads, arithmetic and stores fit a full Direct-VA block");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000}, .generation = 1, .mapping_epoch = 1,
							.abi = C64_NATIVE_ABI, .flags = C64_CHAIN | C64_RVV | C64_SCALAR_ISA |
								C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_profile_identity(&r.profile, &r.key.profile) == C64_OK);
	const uint32_t stencil[] = {
		0xfd400000, 0x1e642801, 0xfd400022, 0x1f458441, /* ldr, fadd, ldr, fmsub */
		0xfd400043, 0x1f460461, 0xfd000061, 0x1e632821, /* ldr, fmadd, str, fadd */
		0xfd400400, 0x1f450401, 0xfd000461, 0xfd000882, /* ldr, fmadd, str, str */
		0x91004000, 0x91002021, 0x91002042, 0x91004063, /* advance four pointers */
	};
	for (unsigned i = 0; i < C64_BLOCK_INSNS; ++i)
		r.key.source[i] = stencil[i % C64_COUNT(stencil)];
	fp_code_size(&r, 48, 15, 16, 264, 120); /* Includes the exit NX drain. */
	fp_code_size(&r, 192, 60, 61, 960, 448);

	c64_test_begin("Four FCVTL and four FCVTL2 feed one .2D multiply and add batch");
	uint32_t *ops = r.key.source;
	for (unsigned j = 0; j < 8; ++j) {
		ops[j] = 0x0e617800u | ((j & 1) << 30) | ((j / 2) << 5) | (8 + j);
		ops[j + 8] = 0x6e64dc00u | ((8 + j) << 5) | (8 + j);
		ops[j + 16] = 0x4e60d400u | ((8 + j) << 16) | ((16 + j) << 5) | (16 + j);
	}
	ops[24] = 0xf10004e7; /* subs x7, x7, #1 */
	ops[25] = 0x54fffce1; /* b.ne -100 */
	fp_code_size(&r, 26, 1, 1, 200, 24);
	if (!execute)
		return;
	ops[26] = 0xd4000001;
	c64_engine *ref = c64_test_chain_program(0x40000, ops, 27), *jit;
	C64_REQUIRE(ref);
	ref->profile = r.profile;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && precision_configure(jit, false));
	for (unsigned pass = 0; pass < 2; ++pass) {
		ref->context = (c64_guest_context){.pc = {0x40000}};
		ref->context.x[7] = 3;
		for (unsigned j = 0; j < 4; ++j)
			ref->context.v[j] = (c64_vector128){0x3f80000040000000 + j, 0x3fc00000bf800000};
		ref->context.v[4] = (c64_vector128){0x4000000000000000, 0x3fe0000000000000};
		if (pass)
			ref->context.v[23].hi = 0xfff8000000001234;
		precision_compare(ref, jit, 0, pass != 0);
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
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

static void scalar_fp_high_mask(void) {
	c64_test_begin("scalar FP cold writeback handles bit 31 of the dirty mask");
	c64_artifact artifact = {0};
	rv_emitter emitter = {.art = &artifact, .f_reg = {[0] = 8, [31] = 9}};
	const uint32_t mask = UINT32_C(0x80000001);
	rv_vector_cold_state(&emitter, 0, mask, mask, false, false);
	C64_REQUIRE(emitter.status == C64_OK && artifact.word_count == 4);
	int base = (int)offsetof(c64_guest_context, v);
	int last = base + 31 * (int)sizeof(c64_vector128);
	C64_CHECK(artifact.words[0] == rv_s(RV_FSTORE, 3, R_CTX, 8, base));
	C64_CHECK(artifact.words[1] == rv_s(RV_STORE, 3, R_CTX, 0, base + 8));
	C64_CHECK(artifact.words[2] == rv_s(RV_FSTORE, 3, R_CTX, 9, last));
	C64_CHECK(artifact.words[3] == rv_s(RV_STORE, 3, R_CTX, 0, last + 8));
}

static void diamond_sync_reloads_compare_operands(void) {
	c64_test_begin("RVV diamond vector sync reloads fused compare operands");
	const uint32_t prog[] = {
		0xb9404be8u, /* 0x40000: ldr  w8, [sp, #72] */
		0xad4007e0u, /* 0x40004: ldp  q0, q1, [sp] */
		0x3100051fu, /* 0x40008: cmn  w8, #1 */
		0xad0307e0u, /* 0x4000c: stp  q0, q1, [sp, #96] */
		0x54000120u, /* 0x40010: b.eq +36 (0x40034) */
		0xb94063e9u, /* 0x40014: ldr  w9, [sp, #96] */
		0xb9405be8u, /* 0x40018: ldr  w8, [sp, #88] */
		0x7100053fu, /* 0x4001c: cmp  w9, #1 */
		0x3a410900u, /* 0x40020: ccmn w8, #1, #0, eq */
		0x1a9f07e8u, /* 0x40024: cset w8, ne */
		0x7100093fu, /* 0x40028: cmp  w9, #2 */
		0x54000040u, /* 0x4002c: b.eq +8 (0x40034, diamond with dirty q0/q1!) */
		0x35000128u, /* 0x40030: cbnz w8, +36 (0x40054 fail) */
		0x4f05e540u, /* 0x40034: movi v0.16b, #0xaa */
		0xb201f3e8u, /* 0x40038: mov  x8, #0xaaaaaaaaaaaaaaaa */
		0x910103e0u, /* 0x4003c: add  x0, sp, #0x40 */
		0xf9001be8u, /* 0x40040: str  x8, [sp, #48] */
		0xd2800020u, /* 0x40044: mov  x0, #1 */
		0xad0083e0u, /* 0x40048: stp  q0, q0, [sp, #16] */
		0x3d8003e0u, /* 0x4004c: str  q0, [sp] */
		0xd4200000u, /* 0x40050: brk  #0 (pass) */
		0xd2800040u, /* 0x40054: mov  x0, #2 */
		0xd4200000u, /* 0x40058: brk  #0 (fail) */
	};
	const struct {
		uint32_t fd, ro_fd, mode, want_x0;
	} cases[] = {
		{0x98u, 0xffffffffu, 2u, 1u}, /* kUnsafe -> b.eq +8 taken (pass) */
		{0x98u, 0xffffffffu, 1u, 1u}, /* kWritable + ro_fd=-1 -> cbnz not taken (pass) */
		{0x98u, 0xffffffffu, 0u, 2u}, /* kReadOnly + fd!=-1 -> cbnz taken (fail) */
		{0xffffffffu, 0xffffffffu, 0u, 1u}, /* fd=-1 -> first b.eq taken (pass) */
	};
	for (unsigned ci = 0; ci < C64_COUNT(cases); ++ci) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x80000}, {0x1000}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		ref->context.sp = 0x80400;
		c64_fault fault = {0};
		uint32_t mode = cases[ci].mode, fd = cases[ci].fd, ro_fd = cases[ci].ro_fd;
		C64_REQUIRE(c64_vm_write(ref->vm, 0x80400, &mode, 4, &fault) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x80400 + 72, &fd, 4, &fault) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x80400 + 88, &ro_fd, 4, &fault) == C64_OK);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = C64_VA_AUTO;
		cfg.engine = C64_ENGINE_JIT;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 128});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.pc.value == jit->context.pc.value);
		C64_CHECK(ref->context.x[0] == cases[ci].want_x0 && jit->context.x[0] == cases[ci].want_x0);
		C64_CHECK(ref->context.nzcv == jit->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void rvv_ins_element_and_fdirty_promote(void) {
	c64_test_begin("RVV in-register INS_ELEMENT (lanes 1..3 + NaN payload) and f_dirty promotion");
	const uint32_t prog[] = {
		0x1e222820u, /* fadd s0, s1, s2 (leaves s0 f_dirty) */
		0x6e0c0460u, /* mov  v0.s[1], v3.s[0] (promotes f_dirty -> v_reg + lane 1) */
		0x6e140480u, /* mov  v0.s[2], v4.s[0] (vl=3, preserves sNaN payload) */
		0x6e1c04a0u, /* mov  v0.s[3], v5.s[0] (vl=4) */
		0x6e1804e6u, /* mov  v6.d[1], v7.d[0] (64-bit lane 1) */
		0xd4200000u, /* brk  #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[1] = (c64_vector128){0x3fc00000u, 0}; /* 1.5f */
	ref->context.v[2] = (c64_vector128){0x40200000u, 0}; /* 2.5f -> 4.0f */
	ref->context.v[3] = (c64_vector128){0x40a00000u, 0}; /* 5.0f */
	ref->context.v[4] = (c64_vector128){0x7fa12345u, 0}; /* sNaN payload */
	ref->context.v[5] = (c64_vector128){0xc1200000u, 0}; /* -10.0f */
	ref->context.v[6] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0xdeadbeefcafebabe)};
	ref->context.v[7] = (c64_vector128){UINT64_C(0x7ff0000012345678), 0};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	C64_CHECK(jit->context.v[0].lo == ref->context.v[0].lo);
	C64_CHECK(jit->context.v[0].hi == ref->context.v[0].hi);
	C64_CHECK(jit->context.v[6].lo == ref->context.v[6].lo);
	C64_CHECK(jit->context.v[6].hi == ref->context.v[6].hi);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void rvv_zero32_indexed_and_fcmp_diamond(void) {
	c64_test_begin("RVV zero32_gpr hoisted indexed load guard and extended fcmp diamond fusion");
	const uint32_t prog[] = {
		0x39400062u, /* ldrb w2, [x3] */
		0x3ce26800u, /* ldr  q0, [x0, x2] */
		0x3ce26801u, /* ldr  q1, [x0, x2] */
		0x1e212000u, /* fcmp s0, s1 */
		0x1e232842u, /* fadd s2, s2, s3 */
		0x54000041u, /* b.ne +8 */
		0x1e252884u, /* fadd s4, s4, s5 */
		0xd4200000u, /* brk  #0 */
	};
	const uint32_t s1_vals[] = {0x3f800000u, 0x40000000u, 0x7fc00001u};
	for (unsigned ci = 0; ci < C64_COUNT(s1_vals); ++ci) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x60000}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		uint8_t idx = 16u;
		uint32_t vec[4] = {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u};
		C64_REQUIRE(c64_vm_write(ref->vm, 0x60000, &idx, sizeof(idx), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x60100 + 16, vec, sizeof(vec), nullptr) == C64_OK);
		ref->context.x[0] = 0x60100;
		ref->context.x[2] = UINT64_C(0xdeadbeef000000ff);
		ref->context.x[3] = 0x60000;
		ref->context.v[2] = (c64_vector128){0x3f800000u, 0};
		ref->context.v[3] = (c64_vector128){0x40000000u, 0};
		ref->context.v[4] = (c64_vector128){0x40400000u, 0};
		ref->context.v[5] = (c64_vector128){0x40800000u, 0};
		if (ci > 0) {
			uint32_t v0[4] = {s1_vals[ci], 0, 0, 0};
			C64_REQUIRE(c64_vm_write(ref->vm, 0x60100 + 16, v0, sizeof(v0), nullptr) == C64_OK);
		}
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = C64_VA_AUTO;
		cfg.cache_mode = C64_CACHE_OFF;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
		c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(jit->context.v[2].lo == ref->context.v[2].lo);
		C64_CHECK(jit->context.v[4].lo == ref->context.v[4].lo);
		C64_CHECK(jit->context.nzcv == ref->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void rvv_q_range_guards_combined(void) {
	c64_test_begin("RVV combined vector_q_range_guards for read-only and store bases");
	const uint32_t prog[] = {
		0xad400400u, /* ldp q0, q1, [x0] */
		0xad410c02u, /* ldp q2, q3, [x0, #32] */
		0xad401424u, /* ldp q4, q5, [x1] */
		0xad411c26u, /* ldp q6, q7, [x1, #32] */
		0xad000440u, /* stp q0, q1, [x2] */
		0xad010c42u, /* stp q2, q3, [x2, #32] */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit = nullptr;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x60000}, {4096}}, C64_PERM_READ) == C64_OK);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x62000}, {4096}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	uint64_t src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	C64_REQUIRE(c64_vm_protect(ref->vm, (c64_guest_range){{0x60000}, {4096}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x60000, src, sizeof(src), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x60100, src, sizeof(src), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(ref->vm, (c64_guest_range){{0x60000}, {4096}}, C64_PERM_READ) == C64_OK);
	ref->context.x[0] = 0x60000;
	ref->context.x[1] = 0x60100;
	ref->context.x[2] = 0x62000;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_AUTO;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view b = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(a.kind == C64_EXIT_BREAKPOINT && b.kind == C64_EXIT_BREAKPOINT);
	uint64_t dst[8] = {0};
	C64_REQUIRE(c64_vm_read(jit->vm, 0x62000, dst, sizeof(dst), nullptr) == C64_OK);
	C64_CHECK(memcmp(dst, src, sizeof(src)) == 0);
	/* Verify write to read-only page faults accurately via guard fallback. */
	jit->context.pc.value = 0x40000;
	jit->context.x[2] = 0x60200;
	c64_report_view f = c64_engine_run(jit, (c64_budget){false, 0});
	C64_CHECK(f.kind == C64_EXIT_FAULT && f.fault.address.value == 0x60200);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

void c64_test_rvv(void) {
	scalar_fp_high_mask();
	c64_test_non_rvv();
	widening_word_aliases();
	catalogue();
	precision_encodings();
	c64_test_rvv_fp_forms();
	c64_host_caps caps = c64_host_capabilities();
	fp_stencils(caps.vlenb && c64_native_available());
	c64_test_begin("RVV feature qualification and encoded vector lengths");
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
		precision_cases();
		precision_dirty();
		precision_loops();
		dirty_fault(caps.vlenb);
		indexed_record_move();
		iter3_lowerings();
		skia_fp_and_2s();
		neon_ldnr_and_fp_ext();
		coalesce_across_simd_read();
		c64_test_rvv_lowerings();
		scalar_advsimd_fcvt();
		c64_test_rvv_fp_exec();
		c64_test_rvv_regressions();
		diamond_sync_reloads_compare_operands();
		rvv_ins_element_and_fdirty_promote();
		rvv_zero32_indexed_and_fcmp_diamond();
		rvv_q_range_guards_combined();
		c64_test_rvv_wide(caps.vlenb);
	}
}
