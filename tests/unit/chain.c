#include "test.h"
#include "compile/cache/storage.h"
#include "runtime/jit/jit.h"
#include "runtime/jit/shared_rx.h"
#include "compile/backend/rv64/rv64.h"
#include "bridge/thunk/host_thunk.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
#include "../oracle/oracle.h"
#include <math.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>

static void layout(void) {
	c64_test_begin("shared register layout reserves twelve distinct architectural states");
	unsigned count = 0;
	uint32_t mask = 0;
	for (unsigned i = 0; i < 32; ++i) {
		if (!rv_core[i])
			continue;
		uint32_t bit = UINT32_C(1) << rv_core[i];
		C64_CHECK(!(mask & bit));
		mask |= bit;
		++count;
	}
	C64_CHECK(count == 14 && rv_core[30] == 27 && rv_core[23] == 30);
}

c64_engine *c64_test_chain_program(uint64_t pc, const uint32_t *words, unsigned n) {
	c64_guest_profile profile = c64_profile_default();
	c64_engine *e = nullptr;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return nullptr;
	uint64_t start = pc & ~UINT64_C(4095), end = (pc + 4 * n + 4095) & ~UINT64_C(4095);
	if (c64_vm_map(e->vm, (c64_guest_range){{start}, {end - start}}, 7) != C64_OK)
		goto fail;
	for (unsigned i = 0; i < n; ++i) {
		uint8_t bytes[4];
		c64_store_le32(bytes, words[i]);
		if (c64_vm_write(e->vm, pc + 4 * i, bytes, 4, nullptr) != C64_OK)
			goto fail;
	}
	e->context.pc.value = pc;
	return e;
fail:
	c64_engine_destroy(e);
	return nullptr;
}
static bool native(c64_engine *e, bool counters, c64_va_mode va) {
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = counters;
	cfg.va_mode = va;
	return c64_engine_configure(e, &cfg) == C64_OK;
}
static void crypto_calls(void) {
	c64_test_begin("register-only crypto calls preserve integer and vector state in a chain");
	const uint32_t words[] = {
		0x91000400, 0x4ee2e020, 0x5e020020, 0x5e282820, 0x5e024020,
		0x5400005e, /* bc.al .+8 */
		0x91001000, 0x91000400, 0xd4000001};
	c64_engine *ref = c64_test_chain_program(0x40000, words, C64_COUNT(words)), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[1] = (c64_vector128){123, 456};
	ref->context.v[2] = (c64_vector128){789, 1234};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_AUTO));
	c64_report_view a = c64_engine_run(ref, (c64_budget){0});
	c64_report_view b = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(oracle_same_boundary(ref, jit, a, b) && jit->context.x[0] == 2);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(jit->jit->stats.native_instructions >= 6);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void calls(void) {
	for (unsigned changed = 0; changed < 2; ++changed) {
		c64_test_begin(changed ? "BLR X30 with modified LR returns to the actual guest continuation"
								: "BLR X30 validates the captured target and every short return budget");
		uint32_t words[] = {0xd63f03c0, 0x91001c21, 0xd4000001, 0x91002442,
							0xd4000001, 0,          0x91000400, changed ? 0x910023deu : 0xd503201fu,
							0xd65f03c0};
		c64_engine *initial = c64_test_chain_program(0x40000, words, C64_COUNT(words));
		C64_REQUIRE(initial);
		initial->context.x[30] = 0x40018;
		for (unsigned mode = 0; mode < 2; ++mode)
			for (unsigned n = 0; n < 9; ++n) {
				c64_engine *ref, *jit;
				C64_REQUIRE(c64_engine_clone(initial, &ref) == C64_OK &&
							c64_engine_clone(initial, &jit) == C64_OK);
				C64_REQUIRE(native(jit, mode != 0, C64_VA_BIASED));
				c64_jit_block *callee;
				C64_REQUIRE(c64_jit_lookup(jit, (c64_guest_pc){0x40018}, false, &callee) == C64_OK);
				c64_budget budget = {true, n};
				c64_report_view a = c64_engine_run(ref, budget), b = c64_engine_run(jit, budget);
				C64_CHECK(oracle_same_boundary(ref, jit, a, b));
				if (n >= 6) {
					C64_CHECK(jit->context.x[0] == 1 &&
								jit->context.x[changed ? 2 : 1] == (changed ? 9u : 7u));
					if (mode)
						C64_CHECK(changed ? jit->jit->stats.ras_mismatches == 1
											: jit->jit->stats.ras_hits == 1);
				}
				if (!mode)
					C64_CHECK(!jit->jit->stats.native_instructions && !jit->jit->stats.chain_hits);
				c64_engine_destroy(ref);
				c64_engine_destroy(jit);
			}
		c64_engine_destroy(initial);
	}
	c64_test_begin("recursive native calls stop at the prospective shadow-stack limit");
	uint32_t recurse = 0x94000000;
	c64_engine *e = c64_test_chain_program(0x40000, &recurse, 1);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	c64_report_view report = c64_engine_run(e, (c64_budget){true, RV_SHADOW_DEPTH + 3});
	C64_CHECK(report.kind == C64_EXIT_LIMIT && report.instructions == RV_SHADOW_DEPTH + 3 &&
				e->context.pc.value == 0x40000 && e->context.x[30] == 0x40004 &&
				e->jit->stats.ras_overflows == 1);
	c64_engine_destroy(e);
	c64_test_begin("native return underflow dispatches RET X7 to the supplied guest PC");
	uint32_t outer[] = {0xd65f00e0, 0xd4000001};
	e = c64_test_chain_program(0x40000, outer, 2);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	e->context.x[7] = 0x40004;
	report = c64_engine_run(e, (c64_budget){true, 2});
	C64_CHECK(report.kind == C64_EXIT_SYSCALL && e->jit->stats.ras_underflows == 1);
	c64_engine_destroy(e);
}

static void linked_smc(void) {
	c64_test_begin("cross-page linked loop rewrites its fetched predecessor and follows the old edge");
	uint32_t words[] = {0x91000400, 0x14000001, 0xb9000041, 0x17fffffd};
	c64_engine *ref = c64_test_chain_program(0x40ff8, words, 4), *jit;
	C64_REQUIRE(ref);
	ref->context.x[1] = 0x91001c00;
	ref->context.x[2] = 0x40ff8;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_BIASED));
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 6});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 6});
	C64_CHECK(oracle_same_boundary(ref, jit, a, b) && jit->context.x[0] == 8);
	C64_CHECK(jit->jit->stats.chain_hits && jit->jit->stats.invalidations &&
				jit->jit->stats.direct_faults);
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void rewritten_successor(void) {
	c64_test_begin("an executable write between native calls invalidates an existing cross-page edge");
	const uint32_t words[] = {0x14000001, 0x91000400, 0xd4000001};
	for (unsigned mode = 0; mode < 2; ++mode) {
		c64_engine *e = c64_test_chain_program(0x40ffc, words, 3);
		C64_REQUIRE(e && native(e, true, mode ? C64_VA_BIASED : C64_VA_PORTABLE));
		C64_CHECK(c64_engine_run(e, (c64_budget){true, 3}).kind == C64_EXIT_SYSCALL &&
					e->context.x[0] == 1 && e->jit->stats.chain_hits);
		uint64_t epoch = e->vm->mapping_epoch;
		uint8_t bytes[4];
		c64_store_le32(bytes, 0x91002000); /* ADD X0,X0,#8 */
		C64_REQUIRE(c64_vm_write(e->vm, 0x41000, bytes, 4, nullptr) == C64_OK);
		C64_CHECK(e->vm->mapping_epoch == epoch && e->vm->code_epoch != e->jit->code_epoch);
		e->context.pc.value = 0x40ffc;
		C64_CHECK(c64_engine_run(e, (c64_budget){true, 3}).kind == C64_EXIT_SYSCALL &&
					e->context.x[0] == 9 && e->jit->stats.invalidations);
		c64_engine_destroy(e);
	}
}

static void invalidation_ranges(void) {
	c64_test_begin("merged invalidations preserve gaps and discard stale cross-page links");
	const uint32_t words[] = {0x14000001, 0x91000400, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40ffc, words, 3);
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x42000}, {20 * 4096}}, 7) == C64_OK);
	uint8_t bytes[4];
	c64_store_le32(bytes, words[2]);
	for (unsigned i = 0; i < 20; ++i)
		C64_REQUIRE(c64_vm_write(e->vm, 0x42000 + i * 4096, bytes, 4, nullptr) == C64_OK);
	C64_REQUIRE(native(e, true, C64_VA_PORTABLE));
	C64_REQUIRE(c64_engine_run(e, (c64_budget){true, 3}).kind == C64_EXIT_SYSCALL);
	c64_jit_block *block;
	for (unsigned i = 0; i < 20; ++i)
		C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x42000 + i * 4096}, false, &block) == C64_OK);
	C64_REQUIRE(e->jit->host_count >= 16);
	c64_vm_bump_code_epoch(e->vm, 0x48, 0x49);
	c64_vm_bump_code_epoch(e->vm, 0x46, 0x47);
	c64_vm_bump_code_epoch(e->vm, 0x47, 0x48);
	c64_vm_bump_code_epoch(e->vm, 0x42, 0x42);
	c64_vm_bump_code_epoch(e->vm, 0x46, 0x47);
	c64_store_le32(bytes, 0x91002000); /* add x0,x0,#8 */
	C64_REQUIRE(c64_vm_write(e->vm, 0x41000, bytes, 4, nullptr) == C64_OK);
	uint64_t removed = e->jit->stats.invalidations, hits = e->jit->stats.cache_hits;
	c64_chain_sync(e);
	C64_CHECK(e->jit->stats.invalidations - removed == 6);
	C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x43000}, false, &block) == C64_OK);
	C64_CHECK(e->jit->stats.cache_hits == hits + 1);
	e->context.pc.value = 0x40ffc;
	C64_CHECK(c64_engine_run(e, (c64_budget){true, 3}).kind == C64_EXIT_SYSCALL && e->context.x[0] == 9);
	c64_test_begin("missing and overrun invalidation records still force a full link refresh");
	for (unsigned overrun = 0; overrun < 2; ++overrun) {
		c64_store_le32(bytes, overrun ? 0x91001000 : 0x91000800);
		C64_REQUIRE(c64_vm_write(e->vm, 0x41000, bytes, 4, nullptr) == C64_OK);
		if (overrun) {
			for (unsigned i = 0; i < C64_CODE_INVAL_SLOTS; ++i)
				c64_vm_bump_code_epoch(e->vm, 0x48, 0x49);
		} else
			e->vm->code_inval[e->vm->code_epoch % C64_CODE_INVAL_SLOTS].epoch = 0;
		e->context.pc.value = 0x40ffc;
		C64_CHECK(c64_engine_run(e, (c64_budget){true, 3}).kind == C64_EXIT_SYSCALL &&
					e->context.x[0] == (overrun ? 15u : 11u));
	}
	c64_engine_destroy(e);
}

static void helper_clobbers(void) {
	c64_test_begin(
		"a checked helper clobbers every caller-saved native register with dirty fixed core");
	const uint32_t words[] = {0x91000400, 0x910006f7, 0xf9400041, 0x8b170000, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40000, words, C64_COUNT(words));
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	e->context.x[0] = 4;
	e->context.x[23] = 8;
	e->context.x[2] = 0x20001;
	c64_jit_block *b;
	C64_REQUIRE(c64_jit_lookup(e, e->context.pc, false, &b) == C64_OK);
	uint32_t code[40];
	unsigned at = 0;
	const unsigned clobber[] = {R_T0, R_T1, R_T2, R_T3, R_T4, R_T5, R_T6,
								R_A1, R_A2, R_A3, R_A4, R_A5, R_A6, R_A7};
	for (unsigned i = 0; i < C64_COUNT(clobber); ++i)
		code[at++] = rv_i(RV_IMM, clobber[i], 0, 0, -1);
	code[at++] = rv_i(RV_IMM, R_A0, 0, 0, 77);
	for (unsigned i = 0; i < RV_FLOAT_SCRATCH; ++i)
		code[at++] = rv_float(RV_FMOVE_FROM_INT, 1, 0, rv_float_scratch(i), R_T0, 0);
	code[at++] = rv_i(RV_JALR, 0, 0, R_RA, 0);
	c64_executable helper;
	C64_REQUIRE(c64_publish_words(code, at, &helper) == C64_OK);
	c64_native_frame f = {.ctx = &e->context,
							.vm = e->vm,
							.entry = b->rx.base,
							.table = e->jit->table,
							.exit = (uint8_t *)e->jit->trampoline.base + e->jit->exit_offset};
	memcpy(&f.slow, &helper.base, sizeof(f.slow));
	uint64_t result = c64_native_call(&e->jit->trampoline, &f, 5);
	C64_CHECK((result & 255) == C64_EXIT_SYSCALL && !f.remaining && e->context.x[1] == 77 &&
				e->context.x[0] == 14 && e->context.x[23] == 9);
	c64_unpublish(&helper);
	c64_engine_destroy(e);
}

static bool direct_jump(const c64_jit_block *b, const c64_jit_block *target, unsigned link) {
	for (size_t i = 0; i < b->rx.size; i += 4) {
		const uint8_t *p = (const uint8_t *)b->rx.base + i;
		rv_decoded d;
		if (rv_decode(c64_load_le32(p), &d) && d.opcode == RV_JAL && d.rd == link &&
			(uintptr_t)p + (uintptr_t)(intptr_t)d.imm == (uintptr_t)target->rx.base)
			return true;
	}
	return false;
}

static bool mapping_has(const void *address, size_t size, const char *expected) {
	FILE *maps = fopen("/proc/self/maps", "r");
	if (!maps)
		return false;
	char line[512], perms[5];
	uintptr_t low, high, point = (uintptr_t)address;
	bool found = false;
	while (fgets(line, sizeof(line), maps))
		if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &low, &high, perms) == 3 &&
			low <= point && point < high && size <= high - point) {
			found = !strncmp(perms, expected, strlen(expected));
			break;
		}
	fclose(maps);
	return found;
}

static void direct_edges(void) {
	c64_test_begin("both conditional edges and a static call link to distinct RX entries");
	const uint32_t words[] = {0xb4000060, 0x94000004, 0xd4000001, 0x91000421, 0xd4000001, 0xd65f03c0};
	c64_engine *e = c64_test_chain_program(0x40000, words, 6);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	c64_jit_block *from, *yes, *no, *callee;
	C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x40000}, false, &from) == C64_OK &&
				c64_jit_lookup(e, (c64_guest_pc){0x4000c}, false, &yes) == C64_OK &&
				c64_jit_lookup(e, (c64_guest_pc){0x40004}, false, &no) == C64_OK &&
				c64_jit_lookup(e, (c64_guest_pc){0x40014}, false, &callee) == C64_OK);
	C64_CHECK(from->rx.slab && from->rx.slab == yes->rx.slab && yes->rx.slab == no->rx.slab);
	C64_CHECK(mapping_has(from->rx.base, from->rx.size, "r-x") &&
				mapping_has(yes->rx.base, yes->rx.size, "r-x") &&
				mapping_has(no->rx.base, no->rx.size, "r-x") &&
				mapping_has(from->rx.links, sizeof(*from->rx.links), "rw-p"));
	C64_CHECK(direct_jump(from, yes, 0) && direct_jump(from, no, 0) && direct_jump(no, callee, R_RA));
	for (unsigned i = 0; i < 2; ++i) {
		e->context.pc.value = 0x40000;
		e->context.x[0] = i;
		C64_CHECK(c64_engine_run(e, (c64_budget){true, 6}).kind == C64_EXIT_SYSCALL);
	}
	C64_CHECK(e->jit->stats.ras_hits == 1 && e->context.x[1] == 1);
	c64_engine_destroy(e);
}

static void budget_modes(void) {
	c64_test_begin("changing budget modes preserves NZCV and exact prefixes across linked loops");
	const uint32_t words[] = {0x71000400, 0x54ffffe1, 0xd4000001};
	c64_engine *ref = c64_test_chain_program(0x40000, words, C64_COUNT(words)), *jit = nullptr;
	C64_REQUIRE(ref && c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_EXACT));
	for (unsigned n = 0; n < 7; ++n) {
		ref->context.pc.value = jit->context.pc.value = 0x40000;
		ref->context.x[0] = jit->context.x[0] = UINT64_C(0xfeedface00000003);
		c64_budget budget = {n % 2 == 0, n};
		c64_report_view a = c64_engine_run(ref, budget), b = c64_engine_run(jit, budget);
		C64_CHECK(oracle_same_boundary(ref, jit, a, b));
	}
	c64_engine_destroy(jit);
	c64_engine_destroy(ref);
}

static void loop_store_alignment(void) {
	c64_test_begin("loop stores recheck changing base alignment and preserve a page-crossing fault");
	/* STR W1,[X0,#4]; ADD X0,X0,#1; SUBS W2,W2,#1; B.NE back; SVC #0 */
	const uint32_t words[] = {0xb9000401, 0x91000400, 0x71000442, 0x54ffffa1, 0xd4000001};
	const uint64_t bases[] = {0x20000, 0x20001, 0x20ff8};
	for (unsigned i = 0; i < C64_COUNT(bases); ++i) {
		c64_engine *ref = c64_test_chain_program(0x40000, words, C64_COUNT(words)), *jit = nullptr;
		C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
		ref->context.x[0] = bases[i];
		ref->context.x[1] = 0x12345678;
		ref->context.x[2] = 3;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_BIASED));
		c64_report_view a = c64_engine_run(ref, (c64_budget){0});
		c64_report_view b = c64_engine_run(jit, (c64_budget){0});
		C64_CHECK(oracle_same_boundary(ref, jit, a, b));
		C64_CHECK(i == 2 ? b.kind == C64_EXIT_FAULT : b.kind == C64_EXIT_SYSCALL);
		c64_engine_destroy(jit);
		c64_engine_destroy(ref);
	}
}

static void compare_edges(void) {
	c64_test_begin("fused signed and unsigned branches recover NZCV on both edges and short budgets");
	const uint64_t values[] = {0, UINT64_MAX, UINT64_C(0x8000000080000000)};
	for (unsigned w = 0; w < 2; ++w)
		for (unsigned cond = 0; cond < 14; ++cond) {
			uint32_t words[] = {w ? 0xeb01001fu : 0x6b01001fu,
								0x54000060u | cond,
								0x91000442,
								0xd4000001,
								0x91000842,
								0xd4000001};
			c64_engine *e = c64_test_chain_program(0x40000, words, 6), *ref;
			C64_REQUIRE(e && c64_engine_clone(e, &ref) == C64_OK && native(e, false, C64_VA_PORTABLE));
			for (unsigned i = 0; i < 3; ++i)
				for (unsigned budget = 1; budget <= 4; ++budget) {
					c64_guest_context state = {.pc = {0x40000}, .nzcv = 0xb0000000u};
					state.x[0] = values[i];
					state.x[1] = values[(i + 1) % 3];
					e->context = ref->context = state;
					c64_report_view a = c64_engine_run(ref, (c64_budget){true, budget});
					c64_report_view b = c64_engine_run(e, (c64_budget){true, budget});
					C64_CHECK(oracle_same_boundary(ref, e, a, b));
				}
			c64_engine_destroy(e);
			c64_engine_destroy(ref);
		}
}
static void indirect_collision(void) {
	c64_test_begin("BR validates the whole target PC when two executable addresses share a table slot");
	const uint32_t words[] = {0xd61f0120, 0x91000400, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40000, words, C64_COUNT(words));
	C64_REQUIRE(e);
	const uint64_t near = 0x40004, far = near + 4u * RV_CHAIN_SIZE + 4u;
	C64_REQUIRE(rv_chain_slot(near) == rv_chain_slot(far));
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{far & ~UINT64_C(4095)}, {4096}}, 7) == C64_OK);
	uint8_t code[8];
	c64_store_le32(code, 0x91002000); /* ADD X0,X0,#8 */
	c64_store_le32(code + 4, 0xd4000001);
	C64_REQUIRE(c64_vm_write(e->vm, far, code, sizeof(code), nullptr) == C64_OK);
	C64_REQUIRE(native(e, true, C64_VA_BIASED));
	const uint64_t targets[] = {near, far, far, near, near};
	for (unsigned i = 0; i < C64_COUNT(targets); ++i) {
		e->context.x[0] = 0;
		e->context.x[9] = targets[i];
		e->context.pc.value = 0x40000;
		c64_report_view r = c64_engine_run(e, (c64_budget){true, 3});
		C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 3 &&
					e->context.x[0] == (targets[i] == far ? 8u : 1u));
	}
	C64_CHECK(e->jit->stats.chain_hits >= 2 && e->jit->stats.chain_misses >= 2);
	c64_engine_destroy(e);
}
static void flag_fusion_and_unguard(void) {
	c64_test_begin("fused CMP/CCMP ladders, SIMD-interleaved side exits, and negative-index unguard match interpreter");
	/* 1. CMP + B.EQ + LDR + CSEL eq + CCMP (fb_taken=false and true) + B.NE/B.EQ */
	const uint32_t ccmp_prog[] = {
		0x6b01001f, /* cmp w0, w1 */
		0x540000c0, /* b.eq +24 (to svc) */
		0xb9400043, /* ldr w3, [x2] */
		0x1a840065, /* csel w5, w3, w4, eq */
		0x7100001f, /* cmp w0, #0 */
		0xfa401824, /* ccmp x1, #0, #4, ne */
		0x54000041, /* b.ne +8 (to svc) */
		0x910004a5, /* add x5, x5, #1 */
		0xd4000001, /* svc #0 */
	};
	const uint64_t cases[][3] = {{0, 0, 7}, {1, 0, 7}, {0, 2, 7}, {3, 4, 7}};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		c64_engine *ref = c64_test_chain_program(0x40000, ccmp_prog, C64_COUNT(ccmp_prog)),
					*jit = nullptr;
		C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
		uint8_t val[4];
		c64_store_le32(val, 42);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x20000, val, sizeof(val), nullptr) == C64_OK);
		ref->context.x[0] = cases[i][0];
		ref->context.x[1] = cases[i][1];
		ref->context.x[2] = 0x20000;
		ref->context.x[4] = cases[i][2];
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, false, C64_VA_BIASED));
		c64_report_view a = c64_engine_run(ref, (c64_budget){0});
		c64_report_view b = c64_engine_run(jit, (c64_budget){0});
		C64_CHECK(oracle_same_boundary(ref, jit, a, b));
		c64_engine_destroy(jit);
		c64_engine_destroy(ref);
	}
	/* 2. Negative 64-bit index loop triggers auto-unguard cleanly. */
	const uint32_t neg_loop[] = {
		0xd2800000, /* mov x0, #0 */
		0x78e06822, /* ldrsh w2, [x1, x0] */
		0x0b020063, /* add w3, w3, w2 */
		0xd1000800, /* sub x0, x0, #2 */
		0xb100281f, /* cmn x0, #10 */
		0x54ffff81, /* b.ne -16 */
		0xd4000001, /* svc #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, neg_loop, C64_COUNT(neg_loop)), *jit = nullptr;
	C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
	for (unsigned k = 0; k < 16; ++k) {
		uint8_t h[2];
		c64_store_le16(h, (uint16_t)(k + 1));
		C64_REQUIRE(c64_vm_write(ref->vm, 0x20020 + k * 2, h, 2, nullptr) == C64_OK);
	}
	ref->context.x[1] = 0x20030;
	ref->context.x[3] = 0;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, false, C64_VA_BIASED));
	c64_report_view a = c64_engine_run(ref, (c64_budget){0});
	c64_report_view b = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(b.kind == a.kind && jit->context.pc.value == ref->context.pc.value &&
				jit->context.x[0] == ref->context.x[0] && jit->context.x[3] == ref->context.x[3] &&
				jit->context.nzcv == ref->context.nzcv);
	c64_engine_destroy(jit);
	c64_engine_destroy(ref);
}
static void guard_training(bool fp) {
	c64_test_begin(fp ? "repeated scalar and NEON FP replays leave all memory guards intact"
						: "two Direct-VA misses demote only the 40 failing PCs");
	enum { count = 40, guards = C64_GUARD | C64_INDEX_GUARD };
	const uint64_t base = 0x40000, high = C64_APERTURE + 0x10000;
	uint32_t words[3 * (count + 1)];
	for (unsigned i = 0; i <= count; ++i) {
		words[3 * i] = 0xf9400022; /* ldr x2, [x1] */
		words[3 * i + 1] = fp && i < count
			? (i & 1u ? 0x1e222820u : 0x4e22d420u) /* fadd s0,s1,s2 or v0.4s,v1.4s,v2.4s */
			: 0x91000442u; /* add x2, x2, #1 */
		words[3 * i + 2] = 0xd4000001; /* svc #0 */
	}
	c64_engine *e = c64_test_chain_program(base, words, C64_COUNT(words));
	C64_REQUIRE(e);
	e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_guest_range page = {{high}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map(e->vm, page, 3) == C64_OK && native(e, false, C64_VA_BIASED));
	c64_jit *j = e->jit;
	unsigned enabled = j->flags & guards;
	C64_REQUIRE(enabled & C64_GUARD);
	e->context.x[1] = fp ? base : high;
	e->context.fpcr = 1u << 25; /* DN forces the FPCR cold path. */
	e->context.v[1].lo = e->context.v[2].lo = 0x3f800000; /* 1.0f */
	c64_jit_block *b;
	for (unsigned i = 0; i < count; ++i) {
		c64_guest_pc pc = {base + 12 * i};
		C64_REQUIRE(c64_jit_lookup(e, pc, false, &b) == C64_OK && b->rx.base && b->key.count == 3);
		C64_CHECK(!b->unguarded && (b->key.flags & guards) == enabled);
		/* Observe the emitted token and suffix refund before exercising dispatch. */
		c64_native_frame f = {.ctx = &e->context, .vm = e->vm, .jit = j, .entry = b->rx.base,
							.bias = e->vm->direct.bias, .table = j->table, .exact = 2,
							.exit = (uint8_t *)j->trampoline.base + j->exit_offset};
		e->context.pc = pc;
		uint64_t result = c64_native_result(&f, c64_native_call(&j->trampoline, &f, 3));
		C64_CHECK(result == (fp ? C64_REPLAY_EXIT : C64_GUARD_EXIT));
		C64_CHECK(f.source_pc == pc.value && f.remaining == (fp ? 2u : 3u) &&
					e->context.pc.value == pc.value + (fp ? 4u : 0u));
		for (unsigned pass = 0; pass < 2; ++pass) {
			e->context.pc = pc;
			e->context.v[0].lo = 0;
			c64_report_view r = c64_engine_run(e, (c64_budget){true, 3});
			C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 3);
			C64_CHECK(fp ? e->context.v[0].lo == 0x40000000 : e->context.x[2] == 1);
			b = c64_jit_find(e, pc, nullptr);
			C64_REQUIRE(b && b->rx.base);
			bool demoted = !fp && pass == 1;
			C64_CHECK(b->unguarded == demoted && (b->key.flags & guards) == (demoted ? 0u : enabled));
			C64_CHECK(b->guard_fails == (!fp && !pass ? 1u : 0u));
		}
	}
	c64_guest_pc healthy = {base + 12 * count};
	C64_REQUIRE(c64_jit_lookup(e, healthy, false, &b) == C64_OK && b->rx.base);
	C64_CHECK(!b->unguarded && (b->key.flags & guards) == enabled);
	if (fp) {
		/* Exercise fflags with a signaling NaN in production open-budget mode. */
		e->context.fpcr = 0;
		e->context.v[1].lo = 0x7f800001;
		for (unsigned pass = 0; pass < 2; ++pass) {
			e->context.pc.value = base;
			e->context.fpsr = 0;
			c64_report_view r = c64_engine_run(e, (c64_budget){0});
			C64_CHECK(r.kind == C64_EXIT_SYSCALL && (e->context.fpsr & 1u));
			b = c64_jit_find(e, (c64_guest_pc){base}, nullptr);
			C64_CHECK(b && b->rx.base && !b->guard_fails && !b->unguarded && (b->key.flags & C64_GUARD));
		}
	} else {
		c64_test_begin("guard demotion survives eviction at one PC and expires on remap");
		c64_guest_pc bad = {healthy.value - 12};
		b = c64_jit_find(e, bad, nullptr);
		C64_REQUIRE(b && b->unguarded);
		c64_chain_discard_slab(j, b);
		C64_REQUIRE(!c64_jit_find(e, bad, nullptr));
		C64_REQUIRE(c64_jit_lookup(e, bad, false, &b) == C64_OK && b->rx.base);
		C64_CHECK(b->unguarded && !(b->key.flags & guards));
		c64_chain_discard_slab(j, b);
		C64_REQUIRE(c64_jit_lookup(e, healthy, false, &b) == C64_OK && b->rx.base);
		C64_CHECK(!b->unguarded && (b->key.flags & guards) == enabled);
		C64_REQUIRE(c64_vm_unmap(e->vm, page) == C64_OK);
		C64_REQUIRE(c64_jit_lookup(e, bad, false, &b) == C64_OK && b->rx.base);
		C64_CHECK(!b->unguarded && (b->key.flags & guards) == enabled);
	}
	c64_engine_destroy(e);
}

static void exclusive_mixed_paths(void) {
	c64_test_begin("single-threaded exclusive monitor survives mixed interpreter/JIT and store-commit boundaries");
	/* Outline CAS loop: ldaxr w0,[x2]; cmp w0,w16; b.ne +12; stxr w17,w1,[x2]; cbnz w17,-16; svc */
	const uint32_t cas[] = {
		0x885ffc40, /* ldaxr w0, [x2] */
		0x6b10001f, /* cmp w0, w16 */
		0x54000061, /* b.ne +12 */
		0x88117c41, /* stxr w17, w1, [x2] */
		0x35ffff91, /* cbnz w17, -16 */
		0xd4000001, /* svc #0 */
	};
	c64_engine *e = c64_test_chain_program(0x40000, cas, C64_COUNT(cas));
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
	uint8_t buf[4];
	c64_store_le32(buf, 0x12345678u);
	C64_REQUIRE(c64_vm_write(e->vm, 0x20000, buf, 4, nullptr) == C64_OK);
	C64_REQUIRE(native(e, false, C64_VA_BIASED));
	/* Unguard the LDAXR block so LDAXR runs via c64_atomic() while STXR stays native JIT. */
	c64_jit_unguard(e, 0x40000);
	e->reservation.value = 0xdeadbeefu;
	e->context.x[1] = 0x55aa1122u;
	e->context.x[2] = 0x20000;
	e->context.x[16] = 0x12345678u;
	c64_report_view r = c64_engine_run(e, (c64_budget){true, 100});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 0x12345678u && e->context.x[17] == 0);
	C64_REQUIRE(c64_vm_read(e->vm, 0x20000, buf, 4, nullptr) == C64_OK);
	C64_CHECK(c64_load_le32(buf) == 0x55aa1122u);
	c64_engine_destroy(e);

	/* Store before LDAXR in the same native run, then budget exit before STXR. */
	const uint32_t store_then_cas[] = {
		0xb9000464, /* str w4, [x3, #4] */
		0x885ffc40, /* ldaxr w0, [x2] */
		0x88117c41, /* stxr w17, w1, [x2] */
		0xd4000001, /* svc #0 */
	};
	e = c64_test_chain_program(0x40000, store_then_cas, C64_COUNT(store_then_cas));
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
	c64_store_le32(buf, 7);
	C64_REQUIRE(c64_vm_write(e->vm, 0x20000, buf, 4, nullptr) == C64_OK);
	C64_REQUIRE(native(e, false, C64_VA_BIASED));
	e->context.x[1] = 9;
	e->context.x[2] = 0x20000;
	e->context.x[3] = 0x20000;
	e->context.x[4] = 99;
	r = c64_engine_run(e, (c64_budget){true, 2});
	C64_CHECK(r.kind == C64_EXIT_LIMIT && e->context.pc.value == 0x40008 && e->reservation.size == 4);
	r = c64_engine_run(e, (c64_budget){true, 10});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 7 && e->context.x[17] == 0);
	C64_REQUIRE(c64_vm_read(e->vm, 0x20000, buf, 4, nullptr) == C64_OK);
	C64_CHECK(c64_load_le32(buf) == 9);
	c64_engine_destroy(e);
}
static uint64_t host_callback_driver(uint64_t (*cb)(uint64_t, uint64_t), uint64_t a, uint64_t b) {
	return cb ? cb(a, b) + 100u : 0u;
}
static void thunk_and_callback_paths(void) {
	c64_test_begin("expanded libc/libm thunks, dynamic stubs, and host-to-guest reverse callbacks work");
	/* Caller at 0x40000: blr x9; svc #0. Target stub at 0x40040: ret.
		Guest callback at 0x40080: add x0, x0, x1; ret. */
	const uint32_t prog[] = {
		0xd63f0120, /* blr x9 */
		0xd4000001, /* svc #0 */
	};
	c64_engine *e = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK);
	uint8_t extra[256] = {0};
	c64_store_le32(extra + 0x40, 0xd65f03c0u); /* ret (strcpy thunk target) */
	c64_store_le32(extra + 0x48, 0xd65f03c0u); /* ret (strstr thunk target) */
	c64_store_le32(extra + 0x50, 0xd65f03c0u); /* ret (pow thunk target) */
	c64_store_le32(extra + 0x80, 0x8b010000u); /* add x0, x0, x1 */
	c64_store_le32(extra + 0x84, 0xd65f03c0u); /* ret */
	C64_REQUIRE(c64_vm_write(e->vm, 0x40000 + 0x40, extra + 0x40, 20, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(e->vm, 0x40000 + 0x80, extra + 0x80, 8, nullptr) == C64_OK);
	C64_REQUIRE(native(e, false, C64_VA_BIASED));
	e->vm->wall_clock = true;

	/* 1. Expanded libc thunks: strcpy, strstr. */
	const char *src_str = "alpha-beta-alpha";
	C64_REQUIRE(c64_vm_write(e->vm, 0x20000, src_str, strlen(src_str) + 1, nullptr) == C64_OK);
	const char *needle = "beta";
	C64_REQUIRE(c64_vm_write(e->vm, 0x20100, needle, strlen(needle) + 1, nullptr) == C64_OK);
	c64_vm_register_thunk_pc(e->vm, 0x40040, C64_LIBC_STRCPY, false);
	c64_vm_register_thunk_pc(e->vm, 0x40048, C64_LIBC_STRSTR, false);
	c64_vm_register_thunk_pc(e->vm, 0x40050, C64_LIBM_POW, false);
	e->context.pc.value = 0x40000;
	e->context.x[9] = 0x40040;
	e->context.x[0] = 0x20200;
	e->context.x[1] = 0x20000;
	c64_report_view r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 0x20200);
	char copied[32] = {0};
	C64_REQUIRE(c64_vm_read(e->vm, 0x20200, copied, strlen(src_str) + 1, nullptr) == C64_OK);
	C64_CHECK(strcmp(copied, src_str) == 0);

	e->context.pc.value = 0x40000;
	e->context.x[9] = 0x40048;
	e->context.x[0] = 0x20200;
	e->context.x[1] = 0x20100;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 0x20206);

	/* 2. libm pow(2.0, 10.0) == 1024.0. */
	double d0 = 2.0, d1 = 10.0, d_out = 0.0;
	memcpy(&e->context.v[0], &d0, sizeof(d0));
	memcpy(&e->context.v[1], &d1, sizeof(d1));
	e->context.pc.value = 0x40000;
	e->context.x[9] = 0x40050;
	r = c64_engine_run(e, (c64_budget){0});
	memcpy(&d_out, &e->context.v[0], sizeof(d_out));
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && fabs(d_out - 1024.0) < 1e-9);

	/* 3. Dynamic stub + Reverse Callback (host_callback_driver invokes guest 0x40080). */
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}},
							C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	uint32_t stub_page[C64_PAGE_SIZE / 4];
	for (size_t i = 0; i < C64_PAGE_SIZE / 4; ++i)
		stub_page[i] = 0xd65f03c0u;
	stub_page[0] = 0xd4200000u; /* brk #0 sentinel */
	C64_REQUIRE(c64_vm_write(e->vm, C64_THUNK_STUB_BASE, stub_page, sizeof(stub_page), nullptr) ==
				C64_OK);
	C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}},
								C64_PERM_READ | C64_PERM_EXEC) == C64_OK);
	static const c64_host_sym_desc cb_desc = {"host_callback_driver", "l:cll", nullptr, false};
	void *sym = nullptr;
	uint64_t (*drv)(uint64_t (*)(uint64_t, uint64_t), uint64_t, uint64_t) = host_callback_driver;
	memcpy(&sym, &drv, sizeof(sym));
	uint64_t stub_pc = c64_thunk_alloc_dynamic_stub(e->vm, sym, &cb_desc);
	C64_REQUIRE(stub_pc >= C64_THUNK_STUB_FIRST);
	e->context.sp = 0x20f00;
	e->context.pc.value = 0x40000;
	e->context.x[9] = stub_pc;
	e->context.x[0] = 0x40080; /* guest callback PC */
	e->context.x[1] = 17;
	e->context.x[2] = 25;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 142);
	c64_engine_destroy(e);
}

static void rebind_exec_attribution_and_memory_stats(void) {
	c64_test_begin("in-process exec rebind reactivates code, attributes recompiles, and accounts memory");
	const uint32_t prog1[] = {
		0xd2800160, /* mov x0, #11 */
		0xd4000001, /* svc #0 */
	};
	const uint32_t prog2[] = {
		0xd28002c0, /* mov x0, #22 */
		0xd4000001, /* svc #0 */
	};
	const uint32_t prog3[] = {
		0xd2800420, /* mov x0, #33 */
		0xd4000001, /* svc #0 */
	};
	c64_engine *e = c64_test_chain_program(0x40000, prog1, C64_COUNT(prog1));
	C64_REQUIRE(e);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	c64_jit *j = e->jit;
	C64_REQUIRE(j);
	c64_report_view r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 11);
	C64_CHECK(j->stats.compile_requests ==
				j->recompile_cold + j->recompile_source + j->recompile_epoch);
	C64_CHECK(j->recompile_cold >= 1 && !j->recompile_source && !j->recompile_epoch);
	size_t jit_bytes = c64_jit_memory_bytes(j);
	C64_CHECK(jit_bytes > sizeof(*j));
	size_t memo_entries = 0, memo_bytes = 0;
	c64_memo_stats(&memo_entries, &memo_bytes);
	size_t pool_count = 0, pool_bytes = 0;
	c64_arena_pool_stats(&pool_count, &pool_bytes);
	C64_CHECK((pool_count == 0) == (pool_bytes == 0));

	/* 1. Rebind onto a new VM with identical code at 0x40000: reactivates without recompiling.
		Release the previous VM before opening the next Direct-VA aperture (matching real execve
		and avoiding 39-bit Sv39 VA exhaustion on RV64 hardware). */
	c64_engine *e2 = c64_test_chain_program(0x40000, prog1, C64_COUNT(prog1));
	C64_REQUIRE(e2);
	j->stats = (c64_jit_stats){0};
	j->reactivated_blocks = j->recompile_cold = j->recompile_source = j->recompile_epoch = 0;
	e->jit = nullptr;
	c64_engine_destroy(e);
	c64_jit_rebind_exec(e2, j);
	r = c64_engine_run(e2, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e2->context.x[0] == 11);
	C64_CHECK(j->reactivated_blocks >= 1 && j->stats.compile_requests == 0);

	/* 2. Rebind exec onto a new VM with different code at 0x40000 and new code at 0x40020. */
	c64_engine *e3 = c64_test_chain_program(0x40000, prog2, C64_COUNT(prog2));
	C64_REQUIRE(e3);
	C64_REQUIRE(c64_vm_write(e3->vm, 0x40020, prog3, sizeof(prog3), nullptr) == C64_OK);
	j->stats = (c64_jit_stats){0};
	j->reactivated_blocks = j->recompile_cold = j->recompile_source = j->recompile_epoch = 0;
	e2->jit = nullptr;
	c64_engine_destroy(e2);
	c64_jit_rebind_exec(e3, j);
	r = c64_engine_run(e3, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e3->context.x[0] == 22);
	C64_CHECK(j->recompile_source == 1 && j->recompile_cold == 0 && j->recompile_epoch == 0);
	e3->context.pc.value = 0x40020;
	r = c64_engine_run(e3, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e3->context.x[0] == 33);
	C64_CHECK(j->recompile_cold == 1 && j->recompile_source == 1);
	C64_CHECK(j->stats.compile_requests ==
				j->recompile_cold + j->recompile_source + j->recompile_epoch);

	/* 3. Mode mismatch across rebind_exec attributes to recompile_epoch. */
	c64_engine *e4 = c64_test_chain_program(0x40000, prog2, C64_COUNT(prog2));
	C64_REQUIRE(e4);
	__atomic_store_n(&e4->vm->threaded, true, __ATOMIC_RELEASE);
	e3->jit = nullptr;
	c64_engine_destroy(e3);
	c64_jit_rebind(e4, j);
	/* Force a flags mismatch against the previously compiled single-thread open-budget block. */
	j->open_budget = false;
	j->flags &= ~(unsigned)C64_OPEN_BUDGET;
	r = c64_engine_run(e4, (c64_budget){true, 16});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e4->context.x[0] == 22);
	C64_CHECK(j->recompile_epoch >= 1);
	C64_CHECK(j->stats.compile_requests ==
				j->recompile_cold + j->recompile_source + j->recompile_epoch);

	c64_engine_destroy(e4);
	(void)c64_arena_pool_trim(0);
	c64_arena_pool_stats(&pool_count, &pool_bytes);
	C64_CHECK(pool_count == 0 && pool_bytes == 0);
}

static void shared_rx_direct_jal_patching(void) {
	c64_test_begin("shared_rx direct JAL link patching, invalidation unpatch, and prefork safety");
	const uint32_t entry_prog[] = {
		0xd2800000u, /* mov x0, #0 */
		0x94000010u, /* bl +0x40 (0x40044) */
		0x14000016u, /* b +0x58 (0x40060) */
	};
	const uint32_t callee_v1[] = {
		0x91002c00u, /* add x0, x0, #11 */
		0xd65f03c0u, /* ret */
	};
	const uint32_t callee_v2[] = {
		0x9100dc00u, /* add x0, x0, #55 */
		0xd65f03c0u, /* ret */
	};
	const uint32_t tail_prog[] = {
		0xf1000400u, /* subs x0, x0, #1 */
		0x54000060u, /* b.eq +12 (0x40070) */
		0x91000c00u, /* add x0, x0, #3 */
		0xd4000001u, /* svc #0 */
		0xd2801400u, /* mov x0, #160 */
		0xd4000001u, /* svc #0 */
	};
	c64_engine *e = c64_test_chain_program(0x40000, entry_prog, C64_COUNT(entry_prog));
	C64_REQUIRE(e);
	C64_REQUIRE(c64_vm_write(e->vm, 0x40044, callee_v1, sizeof(callee_v1), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(e->vm, 0x40060, tail_prog, sizeof(tail_prog), nullptr) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	__atomic_store_n(&e->vm->threaded, true, __ATOMIC_RELEASE);

	/* 1. Initial run populates shared_rx; global flush patches BL/B edges to direct JAL. */
	c64_report_view r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 13);
	c64_shared_rx_flush_global(e->jit->shared);

	/* 2. Re-run executes through patched direct JAL links. */
	e->context.pc.value = 0x40000;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 13);

	/* 3. Overwrite callee page; sync must unpatch stale JAL and execute callee_v2. */
	C64_REQUIRE(c64_vm_write(e->vm, 0x40044, callee_v2, sizeof(callee_v2), nullptr) == C64_OK);
	e->context.pc.value = 0x40000;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 57);
	c64_shared_rx_flush_global(e->jit->shared);

	/* 4. Re-run after re-patching to callee_v2, then verify prefork unpatches cleanly. */
	e->context.pc.value = 0x40000;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 57);
	c64_shared_rx_prefork(e->jit->shared);
	e->context.pc.value = 0x40000;
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && e->context.x[0] == 57);
	c64_engine_destroy(e);
}

static void loop_const_deferred_compare_branch(void) {
	c64_test_begin("hoisted loop constant works with deferred compare side exits");
	/* Self-loop compares x0 against hoisted 32-bit constant 0x12345678 twice
		(B.eq + B.hi exercises prev_same / need_load=false in compare_input). */
	static const uint32_t prog[] = {
		0xd28acf02u, /* 0x40000: movz x2, #0x5678 */
		0xf2a24682u, /* 0x40004: movk x2, #0x1234, lsl #16 (0x12345678) */
		0xeb02001fu, /* 0x40008: cmp  x0, x2 */
		0x54000100u, /* 0x4000c: b.eq +0x20 -> 0x4002c */
		0x54000128u, /* 0x40010: b.hi +0x24 -> 0x40034 */
		0x91000400u, /* 0x40014: add  x0, x0, #1 */
		0xf1000421u, /* 0x40018: subs x1, x1, #1 */
		0x54ffff41u, /* 0x4001c: b.ne 0x40000 */
		0xd2800023u, /* 0x40020: movz x3, #1 (loop done) */
		0xd4000001u, /* 0x40024: svc  #0 */
		0xd503201fu, /* 0x40028: nop */
		0xd2800043u, /* 0x4002c: movz x3, #2 (hit eq) */
		0xd4000001u, /* 0x40030: svc  #0 */
		0xd2800063u, /* 0x40034: movz x3, #3 (hit hi) */
		0xd4000001u, /* 0x40038: svc  #0 */
	};
	const uint64_t starts[3] = {0x12345675u, 0x12345670u, 0x12345690u};
	for (unsigned k = 0; k < 3; ++k) {
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->context.x[0] = starts[k];
		ref->context.x[1] = 4;
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){0});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){0});
		C64_CHECK(r0.kind == C64_EXIT_SYSCALL && j0.kind == C64_EXIT_SYSCALL);
		C64_CHECK(ref->context.x[0] == jit->context.x[0]);
		C64_CHECK(ref->context.x[1] == jit->context.x[1]);
		C64_CHECK(ref->context.x[3] == jit->context.x[3]);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void compact_jit_metadata_and_chain_meta(void) {
	c64_test_begin("compact JIT metadata layouts, mode packing, and 32-bit link refs");
	C64_CHECK(sizeof(c64_chain_entry) == 16);
	C64_CHECK(sizeof(c64_chain_meta) == 2);
	C64_CHECK(sizeof(c64_bound_link) == 64);
	C64_CHECK(sizeof(c64_jit_block) == 112);
	C64_CHECK(sizeof(c64_fault_map) == 16);
	C64_CHECK(sizeof(c64_fault_state) == 32);
	C64_CHECK(RV_CHAIN_TABLE_BYTES == (1u << 20));
	for (unsigned b = 0; b < 32; ++b) {
		unsigned bit = 1u << b;
		if (!(C64_MODE_MASK & bit))
			continue;
		uint32_t packed = c64_link_pack_mode(bit);
		C64_CHECK(packed != 0 && packed <= C64_LINK_MODE_MASK);
		C64_CHECK(c64_link_unpack_mode(packed) == bit);
	}
	uint32_t full = c64_link_pack_mode(C64_MODE_MASK);
	C64_CHECK(full <= C64_LINK_MODE_MASK && c64_link_unpack_mode(full) == C64_MODE_MASK);
	const uint16_t arenas[] = {0, 1, 31, 511, 1039};
	const uint32_t cells[] = {0, 1, 4095, 8191, 0xfffffu};
	for (size_t i = 0; i < C64_COUNT(arenas); ++i) {
		for (size_t k = 0; k < C64_COUNT(cells); ++k) {
			uint32_t ref = c64_link_make_ref(arenas[i], cells[k]);
			C64_CHECK(ref != 0 && !(ref & C64_LINK_PREV_HEAD));
			C64_CHECK(c64_link_ref_arena(ref) == arenas[i]);
			C64_CHECK(c64_link_ref_cell(ref) == cells[k]);
		}
	}
}

void c64_test_chain(void) {
	layout();
	compact_jit_metadata_and_chain_meta();
	if (!c64_native_available())
		return;
	crypto_calls();
	calls();
	linked_smc();
	rewritten_successor();
	invalidation_ranges();
	helper_clobbers();
	direct_edges();
	budget_modes();
	loop_store_alignment();
	compare_edges();
	indirect_collision();
	flag_fusion_and_unguard();
	if (c64_host_capabilities().vlenb)
		guard_training(true);
	guard_training(false);
	exclusive_mixed_paths();
	thunk_and_callback_paths();
	rebind_exec_attribution_and_memory_stats();
	shared_rx_direct_jal_patching();
	loop_const_deferred_compare_branch();
}
