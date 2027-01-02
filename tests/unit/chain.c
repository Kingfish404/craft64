#include "test.h"
#include "compile/cache/storage.h"
#include "runtime/jit/jit.h"
#include "runtime/jit/shared_rx.h"
#include "compile/backend/rv64/rv64.h"
#include "compile/target/rv64/target.h"
#include "bridge/thunk/host_thunk.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
#include "core/vm/fast_va.h"
#include "../oracle/oracle.h"
#include <math.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include <pthread.h>

#define PROGRAM(words) c64_test_chain_program(0x40000, (words), C64_COUNT(words))

static bool data_page(c64_engine *e) {
	return c64_vm_map(e->vm, (c64_guest_range){{0x20000}, {4096}}, 3) == C64_OK;
}
static bool write_word(c64_engine *e, uint64_t pc, uint32_t value) {
	uint8_t bytes[4];
	c64_store_le32(bytes, value);
	return c64_vm_write(e->vm, pc, bytes, 4, nullptr) == C64_OK;
}
static c64_report_view run(c64_engine *e, uint64_t limit) {
	return c64_engine_run(e, (c64_budget){limit != 0, limit});
}
static void dispose_pair(c64_engine *a, c64_engine *b) {
	c64_engine_destroy(a);
	c64_engine_destroy(b);
}
static bool same_run(c64_engine *ref, c64_engine *jit, c64_budget budget) {
	c64_report_view a = c64_engine_run(ref, budget), b = c64_engine_run(jit, budget);
	return oracle_same_boundary(ref, jit, a, b);
}
static void layout(void) {
	c64_test_begin("shared register layout reserves fourteen distinct architectural states");
	uint32_t mask = 0;
	for (unsigned i = 0; i < 32; ++i) {
		if (!rv_core[i])
			continue;
		uint32_t bit = UINT32_C(1) << rv_core[i];
		C64_CHECK(!(mask & bit));
		mask |= bit;
	}
	C64_CHECK(__builtin_popcount(mask) == 14 && rv_core[30] == 27 && rv_core[23] == 30);
}

c64_engine *c64_test_chain_program(uint64_t pc, const uint32_t *words, unsigned n) {
	c64_guest_profile profile = c64_profile_default();
	c64_engine *e = nullptr;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return nullptr;
	uint64_t start = pc & ~UINT64_C(4095), end = (pc + 4 * n + 4095) & ~UINT64_C(4095);
	if (c64_vm_map(e->vm, (c64_guest_range){{start}, {end - start}}, 7) != C64_OK)
		goto fail;
	for (unsigned i = 0; i < n; ++i)
		if (!write_word(e, pc + 4 * i, words[i]))
			goto fail;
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
	const uint32_t words[] = {0x91000400, 0x4ee2e020, 0x5e020020, 0x5e282820, 0x5e024020,
							0x5400005e, 0x91001000, 0x91000400, 0xd4000001};
	c64_engine *ref = PROGRAM(words), *jit;
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	ref->context.v[1] = (c64_vector128){123, 456};
	ref->context.v[2] = (c64_vector128){789, 1234};
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_AUTO));
	C64_CHECK(same_run(ref, jit, (c64_budget){0}) && jit->context.x[0] == 2);
	C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
	C64_CHECK(jit->jit->stats.native_instructions >= 6);
	dispose_pair(ref, jit);
}
static void calls(void) {
	for (unsigned changed = 0; changed < 2; ++changed) {
		c64_test_begin(changed ? "BLR X30 with modified LR returns to the actual guest continuation"
								: "BLR X30 validates the captured target and every short return budget");
		uint32_t words[] = {0xd63f03c0, 0x91001c21, 0xd4000001, 0x91002442,
							0xd4000001, 0,          0x91000400, changed ? 0x910023deu : 0xd503201fu,
							0xd65f03c0};
		c64_engine *initial = PROGRAM(words);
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
				C64_CHECK(same_run(ref, jit, (c64_budget){true, n}));
				if (n >= 6) {
					C64_CHECK(jit->context.x[0] == 1 &&
								jit->context.x[changed ? 2 : 1] == (changed ? 9u : 7u));
					if (mode)
						C64_CHECK(changed ? jit->jit->stats.ras_mismatches == 1
											: jit->jit->stats.ras_hits == 1);
				}
				if (!mode)
					C64_CHECK(!jit->jit->stats.native_instructions && !jit->jit->stats.chain_hits);
				dispose_pair(ref, jit);
			}
		c64_engine_destroy(initial);
	}
	c64_test_begin("recursive native calls respect both budget and shadow-stack limit");
	const uint32_t recurse[] = {0x94000000};
	c64_engine *e = PROGRAM(recurse);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	c64_report_view report = run(e, RV_SHADOW_DEPTH + 3);
	C64_CHECK(report.kind == C64_EXIT_LIMIT && report.instructions == RV_SHADOW_DEPTH + 3 &&
				e->context.pc.value == 0x40000 && e->context.x[30] == 0x40004 &&
				e->jit->stats.ras_overflows == 1);
	c64_engine_destroy(e);
	c64_test_begin("native return underflow dispatches RET X7 to the supplied guest PC");
	uint32_t outer[] = {0xd65f00e0, 0xd4000001};
	e = PROGRAM(outer);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	e->context.x[7] = 0x40004;
	C64_CHECK(run(e, 2).kind == C64_EXIT_SYSCALL && e->jit->stats.ras_underflows == 1);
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
	C64_CHECK(same_run(ref, jit, (c64_budget){true, 6}) && jit->context.x[0] == 8);
	C64_CHECK(jit->jit->stats.chain_hits && jit->jit->stats.invalidations && jit->jit->stats.direct_faults);
	dispose_pair(ref, jit);
}
static void rewritten_successor(void) {
	c64_test_begin("an executable write between native calls invalidates an existing cross-page edge");
	const uint32_t words[] = {0x14000001, 0x91000400, 0xd4000001};
	for (unsigned mode = 0; mode < 2; ++mode) {
		c64_engine *e = c64_test_chain_program(0x40ffc, words, 3);
		C64_REQUIRE(e && native(e, true, mode ? C64_VA_BIASED : C64_VA_PORTABLE));
		C64_CHECK(run(e, 3).kind == C64_EXIT_SYSCALL && e->context.x[0] == 1 && e->jit->stats.chain_hits);
		uint64_t epoch = e->vm->mapping_epoch;
		C64_REQUIRE(write_word(e, 0x41000, 0x91002000));
		C64_CHECK(e->vm->mapping_epoch == epoch && e->vm->code_epoch != e->jit->code_epoch);
		e->context.pc.value = 0x40ffc;
		C64_CHECK(run(e, 3).kind == C64_EXIT_SYSCALL && e->context.x[0] == 9 && e->jit->stats.invalidations);
		c64_engine_destroy(e);
	}
}
static void invalidation_ranges(void) {
	c64_test_begin("merged invalidations preserve gaps and discard stale cross-page links");
	const uint32_t words[] = {0x14000001, 0x91000400, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40ffc, words, 3);
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x42000}, {20 * 4096}}, 7) == C64_OK);
	for (unsigned i = 0; i < 20; ++i)
		C64_REQUIRE(write_word(e, 0x42000 + i * 4096, words[2]));
	C64_REQUIRE(native(e, true, C64_VA_PORTABLE));
	C64_REQUIRE(run(e, 3).kind == C64_EXIT_SYSCALL);
	c64_jit_block *block;
	for (unsigned i = 0; i < 20; ++i)
		C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x42000 + i * 4096}, false, &block) == C64_OK);
	C64_REQUIRE(e->jit->host_count >= 16);
	c64_vm_bump_code_epoch(e->vm, 0x48, 0x49);
	c64_vm_bump_code_epoch(e->vm, 0x46, 0x47);
	c64_vm_bump_code_epoch(e->vm, 0x47, 0x48);
	c64_vm_bump_code_epoch(e->vm, 0x42, 0x42);
	c64_vm_bump_code_epoch(e->vm, 0x46, 0x47);
	C64_REQUIRE(write_word(e, 0x41000, 0x91002000));
	uint64_t removed = e->jit->stats.invalidations, hits = e->jit->stats.cache_hits;
	c64_chain_sync(e);
	C64_CHECK(e->jit->stats.invalidations - removed == 6);
	C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x43000}, false, &block) == C64_OK);
	C64_CHECK(e->jit->stats.cache_hits == hits + 1);
	e->context.pc.value = 0x40ffc;
	C64_CHECK(run(e, 3).kind == C64_EXIT_SYSCALL && e->context.x[0] == 9);
	c64_test_begin("missing and overrun invalidation records still force a full link refresh");
	for (unsigned overrun = 0; overrun < 2; ++overrun) {
		C64_REQUIRE(write_word(e, 0x41000, overrun ? 0x91001000 : 0x91000800));
		if (overrun) {
			for (unsigned i = 0; i < C64_CODE_INVAL_SLOTS; ++i)
				c64_vm_bump_code_epoch(e->vm, 0x48, 0x49);
		} else
			e->vm->code_inval[e->vm->code_epoch % C64_CODE_INVAL_SLOTS].epoch = 0;
		e->context.pc.value = 0x40ffc;
		C64_CHECK(run(e, 3).kind == C64_EXIT_SYSCALL &&
					e->context.x[0] == (overrun ? 15u : 11u));
	}
	c64_engine_destroy(e);
}
static void helper_clobbers(void) {
	c64_test_begin("a checked helper clobbers every caller-saved native register with dirty fixed core");
	const uint32_t words[] = {0x91000400, 0x910006f7, 0xf9400041, 0x8b170000, 0xd4000001};
	c64_engine *e = PROGRAM(words);
	C64_REQUIRE(e && native(e, true, C64_VA_PORTABLE));
	e->context = (c64_guest_context){.pc = {0x40000}, .x = {[0] = 4, [2] = 0x20001, [23] = 8}};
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
	c64_native_frame f = {.ctx = &e->context, .vm = e->vm, .entry = b->rx.base, .table = e->jit->table,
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
	c64_engine *e = PROGRAM(words);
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
		C64_CHECK(run(e, 6).kind == C64_EXIT_SYSCALL);
	}
	C64_CHECK(e->jit->stats.ras_hits == 1 && e->context.x[1] == 1);
	c64_engine_destroy(e);
}
static void budget_modes(void) {
	c64_test_begin("changing budget modes preserves NZCV and exact prefixes across linked loops");
	const uint32_t words[] = {0x71000400, 0x54ffffe1, 0xd4000001};
	c64_engine *ref = PROGRAM(words), *jit = nullptr;
	C64_REQUIRE(ref && c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_EXACT));
	for (unsigned n = 0; n < 7; ++n) {
		ref->context.pc.value = jit->context.pc.value = 0x40000;
		ref->context.x[0] = jit->context.x[0] = UINT64_C(0xfeedface00000003);
		C64_CHECK(same_run(ref, jit, (c64_budget){n % 2 == 0, n}));
	}
	dispose_pair(jit, ref);
}
static void loop_store_alignment(void) {
	c64_test_begin("loop stores recheck changing base alignment and preserve a page-crossing fault");
	/* STR W1,[X0,#4]; ADD X0,X0,#1; SUBS W2,W2,#1; B.NE back; SVC #0 */
	const uint32_t words[] = {0xb9000401, 0x91000400, 0x71000442, 0x54ffffa1, 0xd4000001};
	const uint64_t bases[] = {0x20000, 0x20001, 0x20ff8};
	for (unsigned i = 0; i < C64_COUNT(bases); ++i) {
		c64_engine *ref = PROGRAM(words), *jit = nullptr;
		C64_REQUIRE(ref && data_page(ref));
		ref->context = (c64_guest_context){.pc = {0x40000}, .x = {bases[i], 0x12345678, 3}};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, true, C64_VA_BIASED));
		c64_report_view a = run(ref, 0), b = run(jit, 0);
		C64_CHECK(oracle_same_boundary(ref, jit, a, b));
		C64_CHECK(i == 2 ? b.kind == C64_EXIT_FAULT : b.kind == C64_EXIT_SYSCALL);
		dispose_pair(jit, ref);
	}
}
static void compare_edges(void) {
	c64_test_begin("fused signed and unsigned branches recover NZCV on both edges and short budgets");
	const uint64_t values[] = {0, UINT64_MAX, UINT64_C(0x8000000080000000)};
	for (unsigned w = 0; w < 2; ++w)
		for (unsigned cond = 0; cond < 14; ++cond) {
			uint32_t words[] = {w ? 0xeb01001fu : 0x6b01001fu, 0x54000060u | cond,
								0x91000442, 0xd4000001, 0x91000842, 0xd4000001};
			c64_engine *e = PROGRAM(words), *ref;
			C64_REQUIRE(e && c64_engine_clone(e, &ref) == C64_OK && native(e, false, C64_VA_PORTABLE));
			for (unsigned i = 0; i < 3; ++i)
				for (unsigned budget = 1; budget <= 4; ++budget) {
					e->context = ref->context = (c64_guest_context){.pc = {0x40000}, .nzcv = 0xb0000000u,
						.x = {values[i], values[(i + 1) % 3]}};
					C64_CHECK(same_run(ref, e, (c64_budget){true, budget}));
				}
			dispose_pair(e, ref);
		}
}
static void integer_edges(void) {
	c64_test_begin("integer selects, word views, division and CCMP exits match the interpreter");
	static const uint32_t selects[] = {
		0xeb01001f, 0x9a9fa7e3, 0x5a9fd3e4, 0x9a821445, /* CMP, CSET, CSETM, CINC */
		0xda82c046, 0xda82b447, 0x9a8217e8, 0x5a8203e9, /* CINV, CNEG, CSINC, CSINV */
		0xda82b7ea, 0x9a82102b, 0x9a9f004c, 0x6b01001f, /* CSNEG, CSEL, CSEL, CMP W */
		0x1a82102d, 0x1a9f17ee, 0x7a401849, 0x9a9fa7ef, 0x9a9fd7f0, 0xd4000001};
	static const uint32_t arithmetic[] = {
		0x937a4c03, 0xb3607c02, 0xb3483c04, 0xd34a7c05, 0x93497c06, /* signed and inserted fields */
		0x9ac10807, 0x1ac10c08, 0x9ac10c09, 0x1ac10801, /* DIV X/W, including W1 as divisor and dst */
		0xdac0000a, 0x5ac0000b, 0xdac0080c, 0x5ac0100d, 0x330f0004, 0xd4000001};
	static const uint32_t immediates[] = {
		0xd2800807, 0x9ac70808, 0x52800069, 0x1ac90c09, /* UDIV by 64, SDIV by 3 */
		0xf100041f, 0x9a82102a, 0xf27d001f, 0x9a9f004b, /* CMP/CSEL, TST/CSEL */
		0x7100041f, 0x1a82002c, 0xd4000001};
	static const uint32_t bits[] = {0x71000403, 0x37f80063, 0x35000061, 0x91000484,
									0x91000884, 0xd4000001}; /* SUBS, TBNZ #31, CBNZ */
	static const uint32_t reverse[] = {0x9ac12c05, 0xdac00c06, 0x5ac00807, 0x5ac00408, 0xd4000001};
	static const uint32_t ccmn[] = {0xeb01001f, 0xba431041, 0x9a9f77e4, 0x9a9f97e5, 0xd4000001};
	static const uint32_t branch[] = {0xeb01001f, 0xfa431044, 0x54000060, 0x91000484,
									0xd4000001, 0x91000c84, 0xd4000001};
	static const uint32_t word_branch[] = {0x6b01001f, 0x7a43904f, 0x5400006c, 0x91000484,
											0xd4000001, 0x91000c84, 0xd4000001};
	static const struct {
		const uint32_t *words;
		unsigned count;
		uint64_t pc;
	} programs[] = {
		{selects, C64_COUNT(selects), 0x40000}, {arithmetic, C64_COUNT(arithmetic), 0x40000},
		{immediates, C64_COUNT(immediates), 0x40000}, {bits, C64_COUNT(bits), 0x40000},
		{reverse, C64_COUNT(reverse), 0x40000}, {ccmn, C64_COUNT(ccmn), 0x40000},
		/* End the page at B.cond or just before it to exercise both entry paths. */
		{branch, C64_COUNT(branch), 0x40ff4}, {word_branch, C64_COUNT(word_branch), 0x40ff4},
		{branch, C64_COUNT(branch), 0x40ff8}, {word_branch, C64_COUNT(word_branch), 0x40ff8},
	};
	static const uint64_t inputs[][4] = {
		{0, 0, UINT64_MAX, 0}, {1, 0, 0, 0}, {UINT64_MAX, 1, INT64_MAX, 1},
		{UINT64_C(0x8000000000000000), UINT64_MAX, 1, UINT64_MAX},
		{UINT64_C(0x80000000), UINT32_MAX, UINT32_MAX, 1},
		{UINT64_C(0x100000001), 1, UINT64_C(0xfedcba9876543210), 3},
		{UINT64_C(0x12345678abcd9876), UINT64_C(0x100000000), 0x80000000, 0x80000000},
	};
	for (unsigned i = 0; i < C64_COUNT(programs); ++i) {
		uint64_t pc = programs[i].pc;
		c64_engine *ref = c64_test_chain_program(pc, programs[i].words, programs[i].count);
		C64_REQUIRE(ref);
		for (unsigned mode = 0; mode < 3; ++mode) {
			c64_engine *jit;
			C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, mode == 0, C64_VA_AUTO));
			jit->jit->keep_async_irq = mode == 2;
			for (unsigned k = 0; k < C64_COUNT(inputs); ++k) {
				ref->context = (c64_guest_context){.pc = {pc}, .nzcv = 0xb0000000u};
				memcpy(ref->context.x, inputs[k], sizeof(inputs[k]));
				jit->context = ref->context;
				c64_report_view a = run(ref, 0), b = run(jit, 0);
				C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == a.kind &&
							a.origin_pc.value == b.origin_pc.value);
				C64_CHECK(!memcmp(&ref->context, &jit->context, sizeof(ref->context)));
				C64_CHECK(!jit->jit->exact || oracle_same_boundary(ref, jit, a, b));
			}
			c64_engine_destroy(jit);
		}
		c64_engine_destroy(ref);
	}
}
static void indirect_collision(void) {
	c64_test_begin("BR and RET probe all four ways with distinct budgets and evict the oldest");
	const uint32_t words[] = {0xd61f0120, 0xd65f0120, 0x97ff7fee}; /* BR/RET x9, BL 0x1ffc0 */
	c64_engine *e = PROGRAM(words);
	C64_REQUIRE(e);
	uint64_t pc[5];
	for (unsigned i = 0; i < C64_COUNT(pc); ++i) {
		pc[i] = ((i << RV_CHAIN_SET_BITS) | (0x7ff0u ^ i)) << 2;
		C64_REQUIRE(rv_chain_slot(pc[i]) == rv_chain_slot(pc[0]));
		c64_guest_range page = {{pc[i] & ~UINT64_C(4095)}, {4096}};
		C64_REQUIRE(c64_vm_map(e->vm, page, 7) == C64_OK);
		for (unsigned n = 0; n <= i; ++n)
			C64_REQUIRE(write_word(e, pc[i] + n * 4, 0x91000400));
		C64_REQUIRE(write_word(e, pc[i] + (i + 1) * 4, 0xd4000001));
	}
	C64_REQUIRE(native(e, true, C64_VA_BIASED));
	c64_jit *j = e->jit;
	size_t slot = rv_chain_slot(pc[0]);
	for (unsigned i = 0; i < 5; ++i) {
		e->context = (c64_guest_context){.pc = {0x40000}, .x = {[9] = pc[i]}};
		C64_CHECK(run(e, i + 3).kind == C64_EXIT_SYSCALL && e->context.x[0] == i + 1);
		C64_CHECK(j->table[slot].pc == pc[i]);
	}
	C64_CHECK(!rv_chain_find(j->table, pc[0]) && (j->table_pages[7] >> 63));
	for (unsigned w = 0; w < 4; ++w) {
		C64_CHECK(j->table[slot + w].pc == pc[4 - w] && rv_chain_meta(j->table)[slot + w].count == 6 - w);
		for (unsigned k = 0; k < 2; ++k) {
			e->context = (c64_guest_context){.pc = {0x40000 + 4 * k}, .x = {[9] = pc[4 - w]}};
			c64_report_view r = run(e, 7 - w);
			C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 7 - w && e->context.x[0] == 5 - w);
		}
	}
	C64_CHECK(j->stats.chain_hits >= 8 && j->stats.chain_misses >= 5);
	c64_jit_block *call;
	C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x40008}, false, &call) == C64_OK && call->rx.link_count);
	c64_jit_block *callee = c64_jit_resident(j, pc[0]);
	C64_CHECK(callee && call->rx.links[0].entry == callee->rx.base);
	c64_engine_destroy(e);
}
static void deep_calls(void) {
	c64_test_begin("recursive BLR with normal unwind and longjmp-style restoration of SP and PC");
	/* BL recurse. Each level saves LR on the guest stack. At the leaf,
		x2 selects normal return or the saved outer context in x12/x11. */
	const uint32_t words[] = {0x94000002, 0xd4000001, 0xf1000400, 0x540000a0, 0xf81f0ffe, 0xd63f0120,
								0xf84107fe, 0xd65f03c0, 0xb5000042, 0xd65f03c0, 0x9100019f, 0xd65f0160};
	for (unsigned mode = 0; mode < 4; ++mode) {
		c64_engine *ref = PROGRAM(words), *e;
		C64_REQUIRE(ref && data_page(ref));
		C64_REQUIRE(c64_engine_clone(ref, &e) == C64_OK && native(e, mode < 2, C64_VA_PORTABLE));
		e->jit->keep_async_irq = mode == 3;
		c64_budget budget = {mode == 0, 2000};
		for (unsigned pass = 0; pass < 4; ++pass) {
			e->context = ref->context = (c64_guest_context){.pc = {0x40000}, .sp = 0x21000,
				.x = {[0] = 160, [2] = pass >= 2, [9] = 0x40008, [11] = 0x40004, [12] = 0x21000}};
			e->jit->stats = (c64_jit_stats){0};
			c64_report_view a = c64_engine_run(ref, budget), b = c64_engine_run(e, budget);
			C64_CHECK(a.kind == C64_EXIT_SYSCALL && b.kind == a.kind && b.origin_pc.value == a.origin_pc.value);
			C64_CHECK(e->jit->async_irq == (mode == 3));
			C64_CHECK(!memcmp(&ref->context, &e->context, sizeof(e->context)));
			C64_CHECK(!memcmp(c64_page_data(ref->vm, ref->vm->pages[0]), c64_page_data(e->vm, e->vm->pages[0]), 4096));
			C64_CHECK(!e->jit->exact || oracle_same_boundary(ref, e, a, b));
			const c64_jit_stats *s = &e->jit->stats;
			if (e->jit->exact && pass == 1)
				C64_CHECK(s->ras_overflows == 1 && s->ras_hits == 96 && s->ras_underflows == 64);
			C64_CHECK(!e->jit->exact || pass != 3 || s->ras_mismatches == 1);
		}
		dispose_pair(e, ref);
	}
}
static void virtual_calls(void) {
	c64_test_begin("100000 virtual targets tail-call one leaf and unwind through BLR and BL");
	const uint32_t code[] = {
		0x94000008, 0x91001129, 0xf1000421, 0x54ffffa1, 0xd4000001, /* loop over x9 */
		0x91000400, 0xd65f03c0, 0, 0xaa1e03f3, 0xd63f0120, 0xd65f0260};
	enum { targets = 100000, base = 0x100000, bytes = (4 * targets + 4095) & ~4095 };
	c64_engine *e = PROGRAM(code);
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{base}, {bytes}}, 7) == C64_OK);
	uint8_t page[4096];
	for (unsigned i = 0; i < sizeof(page); i += 4)
		c64_store_le32(page + i, 0xd61f0140); /* br x10 */
	for (unsigned i = 0; i < bytes; i += sizeof(page))
		C64_REQUIRE(c64_vm_write(e->vm, base + i, page, sizeof(page), nullptr) == C64_OK);
	C64_REQUIRE(native(e, true, C64_VA_PORTABLE));
	for (unsigned pass = 0; pass < 2; ++pass) {
		e->context = (c64_guest_context){.pc = {0x40000}, .x = {[1] = targets, [9] = base, [10] = 0x40014}};
		e->jit->stats = (c64_jit_stats){0};
		c64_report_view r = run(e, 10 * targets + 1);
		const c64_jit_stats *s = &e->jit->stats;
		C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 10 * targets + 1 &&
					e->context.x[0] == targets && e->context.x[9] == base + 4 * targets);
		if (pass)
			C64_CHECK(!s->compiled_blocks && s->chain_misses < 100 && s->ras_underflows < 200 &&
						s->trampoline_calls < 100 && s->ras_hits > 199800);
	}
	c64_engine_destroy(e);
}
static void flag_fusion_and_unguard(void) {
	c64_test_begin("fused CMP/CCMP ladders, SIMD-interleaved side exits, and negative-index unguard match interpreter");
	/* 1. CMP + B.EQ + LDR + CSEL eq + CCMP (fb_taken=false and true) + B.NE/B.EQ */
	const uint32_t ccmp_prog[] = {0x6b01001f, 0x540000c0, 0xb9400043, 0x1a840065, 0x7100001f,
								0xfa401824, 0x54000041, 0x910004a5, 0xd4000001};
	const uint64_t cases[][3] = {{0, 0, 7}, {1, 0, 7}, {0, 2, 7}, {3, 4, 7}};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		c64_engine *ref = PROGRAM(ccmp_prog), *jit;
		C64_REQUIRE(ref && data_page(ref) && write_word(ref, 0x20000, 42));
		ref->context = (c64_guest_context){.pc = {0x40000}, .x = {cases[i][0], cases[i][1], 0x20000, 0, cases[i][2]}};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, false, C64_VA_BIASED));
		C64_CHECK(same_run(ref, jit, (c64_budget){0}));
		dispose_pair(jit, ref);
	}
	/* 2. Negative 64-bit index loop triggers auto-unguard cleanly. */
	const uint32_t neg_loop[] = {0xd2800000, 0x78e06822, 0x0b020063, 0xd1000800, 0xb100281f, 0x54ffff81, 0xd4000001};
	c64_engine *ref = PROGRAM(neg_loop), *jit = nullptr;
	C64_REQUIRE(ref && data_page(ref));
	for (unsigned k = 1; k < 16; k += 2)
		C64_REQUIRE(write_word(ref, 0x20020 + (k - 1) * 2, k | ((k + 1) << 16)));
	ref->context.x[1] = 0x20030;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, false, C64_VA_BIASED));
	c64_report_view a = run(ref, 0), b = run(jit, 0);
	C64_CHECK(b.kind == a.kind && jit->context.pc.value == ref->context.pc.value &&
				jit->context.x[0] == ref->context.x[0] && jit->context.x[3] == ref->context.x[3] &&
				jit->context.nzcv == ref->context.nzcv);
	dispose_pair(jit, ref);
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
	e->context.fpcr = 1u << 22; /* Non-RN RMode forces the FPCR cold path. */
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
			c64_report_view r = run(e, 3);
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
			C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && (e->context.fpsr & 1u));
			b = c64_jit_find(e, (c64_guest_pc){base}, nullptr);
			C64_CHECK(b && b->rx.base && !b->guard_fails && !b->unguarded && (b->key.flags & C64_GUARD));
		}
	} else {
		c64_test_begin("guard demotion survives eviction and data unmap, and expires on rebind");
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
		C64_CHECK(b->unguarded && !(b->key.flags & guards));
		c64_jit_rebind(e, j);
		c64_chain_discard_slab(j, b);
		C64_REQUIRE(c64_jit_lookup(e, bad, false, &b) == C64_OK && b->rx.base);
		C64_CHECK(!b->unguarded && (b->key.flags & guards) == enabled);
	}
	c64_engine_destroy(e);
}
static void exclusive_mixed_paths(void) {
	c64_test_begin("exclusive monitor survives helper calls and store-commit boundaries");
	/* LDAXR, CMP, B.NE, STXR, CBNZ, SVC. The second case exits between LDAXR and STXR. */
	const uint32_t cas[] = {0x885ffc40, 0x6b10001f, 0x54000061, 0x88117c41, 0x35ffff91, 0xd4000001};
	const uint32_t split[] = {0xb9000464, 0x885ffc40, 0x88117c41, 0xd4000001};
	for (unsigned i = 0; i < 2; ++i) {
		uint32_t before = i ? 7 : 0x12345678, after = i ? 9 : 0x55aa1122;
		c64_engine *e = i ? PROGRAM(split) : PROGRAM(cas);
		C64_REQUIRE(e && data_page(e) && write_word(e, 0x20000, before) && native(e, false, C64_VA_BIASED));
		e->context.x[1] = after;
		e->context.x[2] = 0x20000;
		if (i) {
			e->context.x[3] = 0x20000;
			e->context.x[4] = 99;
			C64_CHECK(run(e, 2).kind == C64_EXIT_LIMIT && e->context.pc.value == 0x40008 &&
						e->reservation.size == 4);
		} else {
			c64_jit_unguard(e, 0x40000);
			e->reservation.value = 0xdeadbeef;
			e->context.x[16] = before;
		}
		C64_CHECK(run(e, i ? 10 : 100).kind == C64_EXIT_SYSCALL && e->context.x[0] == before && !e->context.x[17]);
		uint8_t buf[4];
		C64_CHECK(c64_vm_read(e->vm, 0x20000, buf, 4, nullptr) == C64_OK && c64_load_le32(buf) == after);
		c64_engine_destroy(e);
	}
	/* TBI0-tagged LDXRB/STXRB matches untagged exclusive_address; bit-55-set address does not. */
	{
		const uint32_t tbi[] = {0x085f7c40u, 0x08117c41u, 0xd4000001u}; /* ldxrb w0,[x2]; stxrb w17,w1,[x2]; svc */
		c64_engine *e = PROGRAM(tbi);
		C64_REQUIRE(e && data_page(e) && write_word(e, 0x20000, 0x11223344u) && native(e, false, C64_VA_BIASED));
		e->context.x[1] = 0x7au;
		e->context.x[2] = UINT64_C(0x8000000000020001);
		e->context.x[17] = 99u;
		C64_CHECK(run(e, 16).kind == C64_EXIT_SYSCALL && e->context.x[0] == 0x33u && !e->context.x[17]);
		uint8_t buf[4] = {0};
		C64_CHECK(c64_vm_read(e->vm, 0x20000, buf, 4, nullptr) == C64_OK && buf[1] == 0x7au);
		/* Now seed a valid monitor at 0x20001, then attempt STXRB with bit 55 set: must return status=1. */
		e->context.pc.value = 0x40004;
		e->reservation.size = 1;
		e->reservation.value = 0x7au;
		e->reservation.epoch = e->vm->mutation;
		e->context.exclusive_address = 0x20001;
		e->context.x[1] = 0x55u;
		e->context.x[2] = UINT64_C(0x0080000000020001);
		e->context.x[17] = 0u;
		C64_CHECK(run(e, 16).kind == C64_EXIT_SYSCALL && e->context.x[17] == 1u);
		C64_CHECK(c64_vm_read(e->vm, 0x20000, buf, 4, nullptr) == C64_OK && buf[1] == 0x7au);
		c64_engine_destroy(e);
	}
}
static uint64_t host_callback_driver(uint64_t (*cb)(uint64_t, uint64_t), uint64_t a, uint64_t b) {
	return cb ? cb(a, b) + 100u : 0u;
}
static bool invoke(c64_engine *e, uint64_t pc, uint64_t x0, uint64_t x1, uint64_t expected) {
	e->context.pc.value = 0x40000;
	e->context.x[9] = pc;
	e->context.x[0] = x0;
	e->context.x[1] = x1;
	return run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == expected;
}
static void pic_calls(void) {
	c64_test_begin("BLR fills both PIC slots, freezes replacements, and invalidates cached code");
	const uint32_t code[] = {0xd63f0120, 0xd4000001, 0x91000400, 0xd65f03c0, 0x91000800,
							0xd65f03c0, 0x91000c00, 0xd65f03c0};
	c64_engine *e = PROGRAM(code);
	C64_REQUIRE(e && native(e, false, C64_VA_PORTABLE));
	for (unsigned i = 0; i < 32; ++i)
		C64_CHECK(invoke(e, 0x40008 + i % 3 * 8, 0, 0, i % 3 + 1));
	C64_REQUIRE(e->jit->pic_log_len == 1 && e->jit->pic_log[0]->count == 8);
	C64_REQUIRE(write_word(e, 0x40008, 0x91002000));
	C64_CHECK(invoke(e, 0x40008, 0, 0, 8));
	e->context.pc.value = 0x40000;
	e->context.x[9] = 1;
	C64_CHECK(run(e, 0).kind == C64_EXIT_FAULT && e->context.pc.value == 1);
	c64_engine_destroy(e);
}
static void thunk_and_callback_paths(void) {
	c64_test_begin("libc/libm thunks, dynamic stubs and reverse callbacks");
	/* BLR x9, SVC, three thunk stubs and a guest ADD/RET callback. */
	const uint32_t prog[] = {0xd63f0120, 0xd4000001, [16] = 0xd65f03c0, [18] = 0xd65f03c0,
							[20] = 0xd65f03c0, [32] = 0x8b010000, 0xd65f03c0};
	c64_engine *e = PROGRAM(prog);
	C64_REQUIRE(e && data_page(e) && native(e, false, C64_VA_BIASED));
	e->vm->wall_clock = true;
	const char str[] = "alpha-beta-alpha", needle[] = "beta";
	C64_REQUIRE(c64_vm_write(e->vm, 0x20000, str, sizeof(str), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(e->vm, 0x20100, needle, sizeof(needle), nullptr) == C64_OK);
	c64_vm_register_thunk_pc(e->vm, 0x40040, C64_LIBC_STRCPY, false);
	c64_vm_register_thunk_pc(e->vm, 0x40048, C64_LIBC_STRSTR, false);
	c64_vm_register_thunk_pc(e->vm, 0x40050, C64_LIBM_POW, false);
	C64_CHECK(invoke(e, 0x40040, 0x20200, 0x20000, 0x20200));
	char copied[sizeof(str)];
	C64_REQUIRE(c64_vm_read(e->vm, 0x20200, copied, sizeof(str), nullptr) == C64_OK);
	C64_CHECK(!memcmp(copied, str, sizeof(str)) && invoke(e, 0x40048, 0x20200, 0x20100, 0x20206));
	double d0 = 2.0, d1 = 10.0;
	memcpy(&e->context.v[0], &d0, sizeof(d0));
	memcpy(&e->context.v[1], &d1, sizeof(d1));
	e->context.pc.value = 0x40000;
	e->context.x[9] = 0x40050;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
	memcpy(&d0, &e->context.v[0], sizeof(d0));
	C64_CHECK(fabs(d0 - 1024.0) < 1e-9);
	c64_guest_range range = {{C64_THUNK_STUB_BASE}, {C64_THUNK_STUB_SIZE}};
	C64_REQUIRE(c64_vm_map(e->vm, range, 3) == C64_OK);
	uint32_t page[C64_PAGE_SIZE / 4] = {0xd4200000};
	for (size_t i = 1; i < C64_COUNT(page); ++i)
		page[i] = 0xd65f03c0;
	C64_REQUIRE(c64_vm_write(e->vm, C64_THUNK_STUB_BASE, page, sizeof(page), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(e->vm, range, 5) == C64_OK);
	static const c64_host_sym_desc cb = {"host_callback_driver", "l:cll", nullptr, false};
	void *sym = nullptr;
	uint64_t (*drv)(uint64_t (*)(uint64_t, uint64_t), uint64_t, uint64_t) = host_callback_driver;
	memcpy(&sym, &drv, sizeof(sym));
	uint64_t stub = c64_thunk_alloc_dynamic_stub(e->vm, sym, &cb);
	C64_REQUIRE(stub >= C64_THUNK_STUB_FIRST);
	e->context.sp = 0x20f00;
	e->context.x[2] = 25;
	C64_CHECK(invoke(e, stub, 0x40080, 17, 142));
	c64_engine_destroy(e);
}
static void rebind_exec_attribution_and_memory_stats(void) {
	c64_test_begin("exec rebind reactivates code, attributes recompiles and accounts memory");
	const uint32_t prog[][2] = {{0xd2800160, 0xd4000001}, {0xd28002c0, 0xd4000001}, {0xd2800420, 0xd4000001}};
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	c64_jit *j = nullptr;
	size_t count, bytes;
	for (unsigned i = 0; i < 4; ++i) {
		c64_engine *e = PROGRAM(prog[i / 2]);
		C64_REQUIRE(e);
		if (i == 0) {
			C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK && e->jit);
			j = e->jit;
		} else if (i == 3) {
			__atomic_store_n(&e->vm->threaded, true, __ATOMIC_RELEASE);
			c64_jit_rebind(e, j);
			j->open_budget = false;
			j->flags &= ~(unsigned)C64_OPEN_BUDGET;
		} else {
			if (i == 2)
				C64_REQUIRE(c64_vm_write(e->vm, 0x40020, prog[2], sizeof(prog[2]), nullptr) == C64_OK);
			j->stats = (c64_jit_stats){0};
			j->reactivated_blocks = j->recompile_cold = j->recompile_source = j->recompile_epoch = 0;
			c64_jit_rebind_exec(e, j, false);
		}
		C64_CHECK(run(e, i == 3 ? 16 : 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == (i < 2 ? 11u : 22u));
		if (!i) {
			C64_CHECK(j->recompile_cold && !j->recompile_source && !j->recompile_epoch);
			C64_CHECK(c64_jit_memory_bytes(j) >= sizeof(*j) + RV_CHAIN_TOTAL_BYTES);
			c64_memo_stats(&count, &bytes);
			c64_arena_pool_stats(&count, &bytes);
			C64_CHECK((count == 0) == (bytes == 0));
		} else if (i == 1)
			C64_CHECK(j->reactivated_blocks && !j->stats.compile_requests);
		else if (i == 2) {
			C64_CHECK(j->recompile_source == 1 && !j->recompile_cold && !j->recompile_epoch);
			e->context.pc.value = 0x40020;
			C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 33);
			C64_CHECK(j->recompile_cold == 1 && j->recompile_source == 1);
		} else
			C64_CHECK(j->recompile_epoch);
		C64_CHECK(j->stats.compile_requests == j->recompile_cold + j->recompile_source + j->recompile_epoch);
		if (i != 3)
			e->jit = nullptr; /* Release the old aperture before opening the next. */
		c64_engine_destroy(e);
	}
	(void)c64_arena_pool_trim(0);
	c64_arena_pool_stats(&count, &bytes);
	C64_CHECK(!count && !bytes);
}

static void rebind_plt_target(void) {
	c64_test_begin("exec rebind follows the new read-only GOT slot under identical PLT code");
	/* adrp x16, 0x20000; ldr x17, [x16, #8]; add x16, x16, #8; br x17 */
	const uint32_t prog[] = {0x90ffff10, 0xf9400611, 0x91002210, 0xd61f0220,
							[16] = 0xd2800160, 0xd4000001, [20] = 0xd28002c0, 0xd4000001};
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	c64_jit *j = nullptr;
	for (unsigned i = 0; i < 3; ++i) {
		c64_engine *e = PROGRAM(prog);
		uint64_t target = i == 1 ? 0x40050 : 0x40040;
		C64_REQUIRE(e && data_page(e));
		C64_REQUIRE(c64_vm_write(e->vm, 0x20008, &target, sizeof(target), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x20000}, {4096}}, 1) == C64_OK);
		C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x40000}, {4096}}, 5) == C64_OK);
		if (!i) {
			C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK && e->jit);
			j = e->jit;
		} else if (i == 1) {
			c64_jit_rebind_exec(e, j, true);
		} else {
			/* The executable page may even survive the address space transfer. */
			c64_exec_preserve preserved = {.exec_ranges = {{0x40, 0x40}}, .exec_count = 1};
			c64_direct_open(e->vm, cfg.va_mode);
			c64_jit_rebind_exec_preserved(e, j, false, &preserved);
		}
		C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
		C64_CHECK(e->context.x[0] == (i == 1 ? 22u : 11u));
		C64_CHECK(e->context.x[16] == 0x20008 && e->context.x[17] == target);
		if (i < 2)
			e->jit = nullptr;
		c64_engine_destroy(e);
	}
}

static void rebind_allocator_cache(void) {
	c64_test_begin("exec and warm rebind forget all cached guest allocator pointers");
	const uint32_t prog[] = {0xd4000001};
	c64_engine *e = PROGRAM(prog);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_BIASED;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.cache_mode = C64_CACHE_OFF;
	C64_REQUIRE(e && c64_engine_configure(e, &cfg) == C64_OK && e->jit);
	c64_jit *j = e->jit;
	const c64_exec_preserve preserved = {.exec_ranges = {{0x40, 0x40}}, .exec_count = 1};
	uint64_t bits = 1;
	c64_gm_fast_cache previous = {.head = {0x600000040}, .count = {1}, .magic = 42, .slab_bits = &bits};
	for (unsigned mode = 0; mode < 3; ++mode) {
		/* The host allocator can recycle the same address for a new heap. */
		j->gm_owner = &previous;
		j->gm_cache = previous;
		if (!mode)
			c64_jit_rebind_exec(e, j, true);
		else if (mode == 1)
			c64_jit_rebind_exec_preserved(e, j, false, &preserved);
		else
			c64_jit_rebind(e, j);
		C64_CHECK(!j->gm_owner && !j->gm_cache.head[0] && !j->gm_cache.count[0] &&
					!j->gm_cache.magic && !j->gm_cache.slab_bits);
	}
	c64_engine_destroy(e);
}

static void *thread_call(void *arg) {
	for (unsigned i = 0; i < 32; ++i)
		if (!invoke(arg, 0x40044, 0, 0, 11))
			return arg;
	return nullptr;
}
static void shared_rx_direct_jal_patching(void) {
	c64_test_begin("two engines share RX with private chain tables across invalidation and prefork");
	/* BLR x9 and BL both enter the tail branch to the leaf at 0x40050. */
	const uint32_t prog[] = {0xd63f0120, 0xd4000001, [4] = 0xd2800000, 0x9400000c, 0x14000012,
		[17] = 0xd61f0140, [20] = 0x91002c00, 0xd65f03c0, [24] = 0xf1000400, 0x54000060,
		0x91000c00, 0xd4000001, 0xd2801400, 0xd4000001};
	c64_engine *e = PROGRAM(prog), *peer;
	c64_guest_range range = {{0x40000}, {4096}};
	C64_REQUIRE(e && c64_vm_protect(e->vm, range, 5) == C64_OK);
	e->vm->pages[0]->static_code = true;
	e->context.x[10] = 0x40050;
	C64_REQUIRE(native(e, false, C64_VA_PORTABLE) && c64_engine_attach_thread(e, &peer) == C64_OK);
	C64_REQUIRE(e->jit->shared && e->jit->shared == peer->jit->shared && e->jit->table != peer->jit->table);
	pthread_t worker;
	void *result;
	C64_REQUIRE(!pthread_create(&worker, nullptr, thread_call, peer));
	C64_CHECK(!thread_call(e));
	C64_REQUIRE(!pthread_join(worker, &result) && !result);
	const c64_chain_entry *a0 = rv_chain_find(e->jit->table, 0x40000),
						*b0 = rv_chain_find(peer->jit->table, 0x40000);
	C64_CHECK(a0 && b0 && a0->entry == b0->entry &&
			c64_shared_rx_contains(e->jit->shared, (uintptr_t)a0->entry));
	/* Either thread may reach 0x40044 purely via 0x40000's shared monomorphic PIC without
		installing a private L1 entry; any installed L1 entries must share the same RX block. */
	const c64_chain_entry *a = rv_chain_find(e->jit->table, 0x40044),
						*b = rv_chain_find(peer->jit->table, 0x40044);
	C64_CHECK((a || b) && (!a || !b || a->entry == b->entry) &&
			c64_shared_rx_contains(e->jit->shared, (uintptr_t)(a ? a->entry : b->entry)));
	for (unsigned pass = 0; pass < 5; ++pass) {
		if (pass == 2) {
			C64_REQUIRE(c64_vm_protect(e->vm, range, 7) == C64_OK && write_word(e, 0x40050, 0x9100dc00));
			C64_REQUIRE(c64_vm_protect(e->vm, range, 5) == C64_OK);
			e->vm->pages[0]->static_code = true;
		}
		if (pass == 4)
			c64_shared_rx_prefork(e->jit->shared);
		e->context.pc.value = 0x40010;
		C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == (pass < 2 ? 13u : 57u));
		c64_shared_rx_flush_global(e->jit->shared);
	}
	C64_CHECK(invoke(peer, 0x40044, 0, 0, 55));
	dispose_pair(peer, e);
}
static void shared_rx_unguard_and_surgical_inval(void) {
	c64_test_begin("shared_rx unguard preserves peers, reuses blocks, and tracks superseded pages");
	/* 0x40000: ldr x0, [x1]; add x0, x0, #1; svc #0. 0x40010: mov x0, #42; svc #0. */
	const uint32_t prog[] = {0xf9400020, 0x91000400, 0xd4000001, 0xd503201f, 0xd2800540, 0xd4000001};
	const uint64_t dyn_pc = 0x50000, low = 0x20000, high = C64_APERTURE + 0x10000;
	c64_engine *e = PROGRAM(prog), *peer1, *peer2;
	c64_guest_range code_range = {{0x40000}, {4096}};
	C64_REQUIRE(e && c64_vm_protect(e->vm, code_range, 5) == C64_OK);
	e->vm->pages[0]->static_code = true;
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{dyn_pc}, {4096}}, 7) == C64_OK &&
				write_word(e, dyn_pc, 0xd28000e0) && write_word(e, dyn_pc + 4, 0xd4000001));
	uint8_t val_lo[8], val_hi[8];
	c64_store_le64(val_lo, 100);
	c64_store_le64(val_hi, 200);
	C64_REQUIRE(data_page(e) && c64_vm_map(e->vm, (c64_guest_range){{high}, {4096}}, 3) == C64_OK &&
				c64_vm_write(e->vm, low, val_lo, 8, nullptr) == C64_OK &&
				c64_vm_write(e->vm, high, val_hi, 8, nullptr) == C64_OK);
	C64_REQUIRE(native(e, false, C64_VA_BIASED) && c64_engine_attach_thread(e, &peer1) == C64_OK &&
				c64_engine_attach_thread(e, &peer2) == C64_OK);
	C64_REQUIRE((e->jit->flags & C64_GUARD) && e->jit->shared &&
				e->jit->shared == peer1->jit->shared && e->jit->shared == peer2->jit->shared);
	c64_engine *all[3] = {e, peer1, peer2};
	for (unsigned k = 0; k < 3; ++k) {
		all[k]->context.pc.value = 0x40000;
		all[k]->context.x[1] = low;
		C64_CHECK(run(all[k], 0).kind == C64_EXIT_SYSCALL && all[k]->context.x[0] == 101);
		all[k]->context.pc.value = 0x40010;
		C64_CHECK(run(all[k], 0).kind == C64_EXIT_SYSCALL && all[k]->context.x[0] == 42);
		all[k]->context.pc.value = dyn_pc;
		C64_CHECK(run(all[k], 0).kind == C64_EXIT_SYSCALL && all[k]->context.x[0] == 7);
	}
	c64_jit_block *b0 = c64_jit_find(e, (c64_guest_pc){0x40000}, nullptr);
	C64_REQUIRE(b0 && b0->shared && !b0->unguarded && (b0->key.flags & C64_GUARD));
	uint64_t inval0 = c64_shared_rx_inval_epoch(e->jit->shared);
	const c64_chain_entry *p1_keep = rv_chain_find(peer1->jit->table, 0x40010);
	const c64_chain_entry *p2_old = rv_chain_find(peer2->jit->table, 0x40000);
	C64_REQUIRE(p1_keep && p1_keep->entry && p2_old && p2_old->entry);
	void *p1_keep_entry = p1_keep->entry, *p2_old_entry = p2_old->entry;
	/* Unguard 0x40000 on e with stale code_epoch + mapping_epoch: must still compile
		an unguarded block, retain guard history across mmap/code_epoch, and NOT bump
		inval_epoch or wipe peer tables. */
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{0x60000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(write_word(e, dyn_pc, 0xd2800100)); /* mov x0, #8 (bumps code_epoch) */
	C64_REQUIRE(e->jit->code_epoch != __atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE));
	for (unsigned pass = 0; pass < 2; ++pass) {
		e->context.pc.value = 0x40000;
		e->context.x[1] = high;
		C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 201);
		if (pass == 0)
			C64_REQUIRE(write_word(e, dyn_pc, 0xd28000e0)); /* stale code_epoch again */
	}
	c64_jit_block *eu = c64_jit_find(e, (c64_guest_pc){0x40000}, nullptr);
	C64_REQUIRE(eu && eu->shared && eu->unguarded && !(eu->key.flags & C64_GUARD));
	/* Guard replay must not compile throwaway suffix blocks at pc+4. */
	C64_CHECK(!c64_jit_find(e, (c64_guest_pc){0x40004}, nullptr));
	C64_REQUIRE(c64_vm_unmap(e->vm, (c64_guest_range){{0x60000}, {4096}}) == C64_OK);
	C64_CHECK(!(c64_jit_pc_flags(e, 0x40000) & (C64_GUARD | C64_INDEX_GUARD)));
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) == inval0);
	p1_keep = rv_chain_find(peer1->jit->table, 0x40010);
	p2_old = rv_chain_find(peer2->jit->table, 0x40000);
	C64_CHECK(p1_keep && p1_keep->entry == p1_keep_entry && p2_old && p2_old->entry == p2_old_entry);
	/* peer1 hitting high-VA reuses e's unguarded shared block with zero recompile or inval_epoch bump. */
	uint64_t comp_before = peer1->jit->stats.compile_requests;
	for (unsigned pass = 0; pass < 2; ++pass) {
		peer1->context.pc.value = 0x40000;
		peer1->context.x[1] = high;
		C64_CHECK(run(peer1, 0).kind == C64_EXIT_SYSCALL && peer1->context.x[0] == 201);
	}
	c64_jit_block *p1u = c64_jit_find(peer1, (c64_guest_pc){0x40000}, nullptr);
	C64_CHECK(p1u && p1u->shared && p1u->unguarded && p1u->rx.base == eu->rx.base);
	C64_CHECK(peer1->jit->stats.compile_requests == comp_before);
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) == inval0);
	/* Surgical dynamic code_epoch invalidation preserves shared_rx inval_epoch and peer1's table. */
	C64_REQUIRE(write_word(e, dyn_pc, 0xd2800120)); /* mov x0, #9 */
	peer1->context.pc.value = dyn_pc;
	C64_CHECK(run(peer1, 0).kind == C64_EXIT_SYSCALL && peer1->context.x[0] == 9);
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) == inval0);
	p1_keep = rv_chain_find(peer1->jit->table, 0x40010);
	C64_CHECK(p1_keep && p1_keep->entry == p1_keep_entry);
	/* Wrapping the code_inval ring with dynamic bumps must NOT kill live static shared_rx blocks. */
	for (unsigned w = 0; w < C64_CODE_INVAL_SLOTS + 16u; ++w)
		c64_vm_bump_code_epoch(e->vm, dyn_pc / C64_PAGE_SIZE, dyn_pc / C64_PAGE_SIZE);
	c64_shared_rx_sync(e->jit->shared, e->vm);
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) == inval0);
	c64_jit_block wrap_blk = {0};
	uint64_t g0 = c64_vm_page_generation(e->vm, 0x40000);
	C64_CHECK(c64_shared_rx_lookup(e, (c64_guest_pc){0x40000}, g0,
									e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD),
									&wrap_blk) &&
				wrap_blk.unguarded && wrap_blk.rx.base == eu->rx.base);
	/* Architectural code rewrite on 0x40000/0x40010 still invalidates superseded guarded entries,
		even when a superseded block (0x40010) has no live unguarded replacement in shared_rx. */
	c64_shared_rx_invalidate_pc(e->jit->shared, 0x40010);
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) == inval0);
	C64_REQUIRE(c64_vm_protect(e->vm, code_range, 7) == C64_OK &&
				write_word(e, 0x40004, 0x91001400) && /* add x0, x0, #5 */
				write_word(e, 0x40010, 0xd2800c60) && /* mov x0, #99 */
				c64_vm_protect(e->vm, code_range, 5) == C64_OK);
	e->vm->pages[0]->static_code = true;
	peer2->context.pc.value = 0x40000;
	peer2->context.x[1] = low;
	C64_CHECK(run(peer2, 0).kind == C64_EXIT_SYSCALL && peer2->context.x[0] == 105);
	peer2->context.pc.value = 0x40010;
	C64_CHECK(run(peer2, 0).kind == C64_EXIT_SYSCALL && peer2->context.x[0] == 99);
	C64_CHECK(c64_shared_rx_inval_epoch(e->jit->shared) > inval0);
	c64_engine_destroy(peer2);
	dispose_pair(peer1, e);
}
static void non_arena_links_never_dangle(void) {
	c64_test_begin("non-arena callers never retain direct links or PIC entries past target retirement");
	/* 0x40000: cbnz x2, 0x40010; svc #0; 0x40008: br x1; nop; 0x40010: mov x0, #7; svc #0 */
	const uint32_t prog[] = {0xb5000082, 0xd4000001, 0xd61f0020, 0xd503201f, 0xd28000e0, 0xd4000001};
	c64_engine *e = PROGRAM(prog);
	C64_REQUIRE(e && native(e, false, C64_VA_BIASED));
	/* Compile and publish target 0x40010 first inside an arena. */
	e->context.pc.value = 0x40010;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 7);
	/* Exhaust arena slots so subsequent callers fall back to standalone non-arena slabs. */
	c64_rx_arena *saved_arena = e->jit->arena;
	unsigned saved_cap = e->jit->arena_slot_cap;
	e->jit->arena = nullptr;
	e->jit->arena_slot_cap = 0;
	e->context.pc.value = 0x40000;
	e->context.x[2] = 1;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 7);
	c64_jit_block *caller = c64_jit_find(e, (c64_guest_pc){0x40000}, nullptr);
	C64_CHECK(caller && caller->rx.link_count > 0);
	if (caller) {
		for (unsigned k = 0; k < caller->rx.link_count; ++k) {
			const c64_bound_link *l = &caller->rx.links[k];
			C64_CHECK(l->arena_id == C64_LINK_NO_ARENA);
			C64_CHECK(l->entry == l->miss && l->count == UINT64_MAX);
		}
	}
	/* Indirect branch caller in a non-arena slab must freeze its PIC cell. */
	e->context.pc.value = 0x40008;
	e->context.x[1] = 0x40010;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 7);
	c64_jit_block *ind = c64_jit_find(e, (c64_guest_pc){0x40008}, nullptr);
	C64_CHECK(ind != nullptr);
	if (ind) {
		for (unsigned k = 0; k < ind->rx.link_count; ++k) {
			const c64_bound_link *l = &ind->rx.links[k];
			if (l->meta & C64_LINK_IS_PIC) {
				void *empty = e->jit->trampoline.base
								? (uint8_t *)e->jit->trampoline.base + e->jit->ras_offset +
									((l->meta & C64_LINK_IS_CALL) ? RV_PIC_CALL_EMPTY : 0)
								: nullptr;
				C64_CHECK(l->arena_id == C64_LINK_NO_ARENA && l->count == 8 && l->entry == empty);
			}
		}
	}
	e->jit->arena = saved_arena;
	e->jit->arena_slot_cap = saved_cap;
	/* Rewrite target 0x40010 to return 99 and verify non-arena callers pick up the new code. */
	C64_CHECK(write_word(e, 0x40010, 0xd2800c60)); /* mov x0, #99 */
	e->context.pc.value = 0x40000;
	e->context.x[2] = 1;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 99);
	e->context.pc.value = 0x40008;
	e->context.x[1] = 0x40010;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 99);
	c64_engine_destroy(e);
}
static void loop_const_deferred_compare_branch(void) {
	c64_test_begin("hoisted loop constant works with deferred compare side exits");
	/* B.eq and B.hi compare x0 with 0x12345678 using one hoisted constant. */
	const uint32_t prog[] = {0xd28acf02, 0xf2a24682, 0xeb02001f, 0x54000100, 0x54000128,
		0x91000400, 0xf1000421, 0x54ffff41, 0xd2800023, 0xd4000001, 0xd503201f,
		0xd2800043, 0xd4000001, 0xd2800063, 0xd4000001};
	const uint64_t starts[] = {0x12345675, 0x12345670, 0x12345690};
	for (unsigned k = 0; k < C64_COUNT(starts); ++k) {
		c64_engine *ref = PROGRAM(prog), *jit;
		C64_REQUIRE(ref);
		ref->context = (c64_guest_context){.pc = {0x40000}, .x = {starts[k], 4}};
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && native(jit, false, C64_VA_AUTO));
		C64_CHECK(run(ref, 0).kind == C64_EXIT_SYSCALL && run(jit, 0).kind == C64_EXIT_SYSCALL);
		C64_CHECK(!memcmp(ref->context.x, jit->context.x, sizeof(ref->context.x)));
		dispose_pair(ref, jit);
	}
}
static void compact_jit_metadata_and_chain_meta(void) {
	c64_test_begin("compact JIT metadata layouts, mode packing, and 32-bit link refs");
	C64_CHECK(sizeof(c64_chain_entry) == 16 && sizeof(c64_chain_meta) == 2);
	C64_CHECK(sizeof(c64_bound_link) == 64 && sizeof(c64_jit_block) == 112);
	C64_CHECK(sizeof(c64_fault_map) == 16 && sizeof(c64_fault_state) == 32);
	C64_CHECK(RV_CHAIN_TABLE_BYTES == (2u << 20) && RV_CHAIN_WAYS == 4 && RV_CHAIN_PAGE_WORDS == 8);
	for (unsigned bit = 1; bit; bit <<= 1) {
		if (!(C64_MODE_MASK & bit))
			continue;
		uint32_t packed = c64_link_pack_mode(bit);
		C64_CHECK(packed && packed <= C64_LINK_MODE_MASK && c64_link_unpack_mode(packed) == bit);
	}
	uint32_t full = c64_link_pack_mode(C64_MODE_MASK);
	C64_CHECK(full <= C64_LINK_MODE_MASK && c64_link_unpack_mode(full) == C64_MODE_MASK);
	const uint16_t arenas[] = {0, 1, 31, 511, 1039};
	const uint32_t cells[] = {0, 1, 4095, 8191, 0xfffffu};
	for (size_t i = 0; i < C64_COUNT(arenas); ++i)
		for (size_t k = 0; k < C64_COUNT(cells); ++k) {
			uint32_t ref = c64_link_make_ref(arenas[i], cells[k]);
			C64_CHECK(ref != 0 && !(ref & C64_LINK_PREV_HEAD));
			C64_CHECK(c64_link_ref_arena(ref) == arenas[i] && c64_link_ref_cell(ref) == cells[k]);
		}
}

static void unguarded_chained_loop_fault(void) {
	c64_test_begin("chained caller targets replaced unguarded block on Direct-VA fault");
	/* 0x40000: subs x7, x7, #1; b.ne 0x40010; svc #0; nop
		0x40010: str w7, [x4, w3, uxtw #2]; b 0x40000 */
	const uint32_t prog[] = {0xf10004e7, 0x54000061, 0xd4000001, 0xd503201f, 0xb8235887, 0x17fffffb};
	const uint64_t low = 0x20000, high = C64_APERTURE + 0x20000, unmapped = 0x20000000;
	c64_engine *e = PROGRAM(prog);
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{low}, {4096}}, 3) == C64_OK &&
				c64_vm_map(e->vm, (c64_guest_range){{high}, {4096}}, 3) == C64_OK);
	__atomic_store_n(&e->vm->threaded, true, __ATOMIC_RELEASE);
	C64_REQUIRE(native(e, false, C64_VA_AUTO));
	/* Compile 0x40000 and 0x40010 in separate slabs, then execute the patched A->B->A chain. */
	e->context = (c64_guest_context){.pc = {0x40000}, .x = {[3] = 0, [4] = low, [7] = 1}};
	C64_REQUIRE(run(e, 16).kind == C64_EXIT_SYSCALL);
	e->context = (c64_guest_context){.pc = {0x40000}, .x = {[3] = 0, [4] = low, [7] = 4}};
	C64_REQUIRE(run(e, 32).kind == C64_EXIT_SYSCALL);
	/* Trigger guard demotion on 0x40010 twice so its slab is discarded and replaced. */
	for (unsigned k = 0; k < 2; ++k) {
		e->context = (c64_guest_context){.pc = {0x40000}, .x = {[3] = 0, [4] = high, [7] = 2}};
		C64_REQUIRE(run(e, 32).kind == C64_EXIT_SYSCALL);
	}
	c64_jit_block *b = c64_jit_find(e, (c64_guest_pc){0x40010}, nullptr);
	if (e->jit->flags & C64_GUARD)
		C64_CHECK(b && b->unguarded);
	/* Re-enter via 0x40000 and fault inside the replaced 0x40010 block; must not jump to the
		discarded slab (which would miss c64_chain_fault_map and crash the host). */
	e->context = (c64_guest_context){.pc = {0x40000}, .x = {[3] = 0, [4] = unmapped, [7] = 2}};
	c64_report_view v = run(e, 32);
	C64_CHECK(v.kind == C64_EXIT_FAULT && v.fault.access == C64_ACCESS_WRITE &&
			v.fault.address.value == unmapped);
	c64_engine_destroy(e);
}

static void chain_source_skips_stale_mode_block(void) {
	c64_test_begin("c64_chain_source skips stale-mode local slot and resolves shared_rx block");
	/* 0x40000: br x10. 0x40010: fadd s0, s0, s1; svc #0. */
	const uint32_t prog[] = {0xd61f0140, 0xd503201f, 0xd503201f, 0xd503201f, 0x1e212800, 0xd4000001};
	c64_engine *e = PROGRAM(prog), *peer;
	c64_guest_range code_range = {{0x40000}, {4096}};
	C64_REQUIRE(e && c64_vm_protect(e->vm, code_range, 5) == C64_OK);
	e->vm->pages[0]->static_code = true;
	e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(native(e, false, C64_VA_PORTABLE) && c64_engine_attach_thread(e, &peer) == C64_OK);
	e->jit->desktop = true;
	peer->jit->desktop = true;
	/* Populate e's local slot at 0x40010 under strict FP (fast_fp=0), then flip mode to fast_fp=1
		and compile 0x40010 + 0x40000 on peer so shared_rx holds the fast_fp=1 blocks. */
	__atomic_store_n(&e->vm->strict_fp_budget, 2048u, __ATOMIC_RELEASE);
	e->context.pc.value = 0x40010;
	C64_REQUIRE(run(e, 0).kind == C64_EXIT_SYSCALL);
	__atomic_store_n(&e->vm->strict_fp_budget, 0u, __ATOMIC_RELEASE);
	peer->context.pc.value = 0x40010;
	C64_REQUIRE(run(peer, 0).kind == C64_EXIT_SYSCALL);
	peer->context.pc.value = 0x40000;
	peer->context.x[10] = 0x40010;
	C64_REQUIRE(run(peer, 0).kind == C64_EXIT_SYSCALL);
	c64_shared_rx_flush_global(e->jit->shared);
	/* Sync e into fast_fp=1 without replacing e's local slot at 0x40010, then enter 0x40000
		so e chains into peer's fast_fp=1 shared block at 0x40010 and exits on svc #0. */
	e->context.pc.value = 0x40000;
	e->context.x[10] = 0x40010;
	c64_report_view v = run(e, 0);
	C64_CHECK(v.kind == C64_EXIT_SYSCALL);
	c64_jit_block *src = c64_chain_source(e->jit, 0x40010);
	C64_CHECK(src && (src->key.flags & C64_FAST_FP) == (e->jit->flags & C64_FAST_FP));
	dispose_pair(peer, e);
}

static void fenv_save_restore_preserves_fast_fp(void) {
	c64_test_begin("fegetenv/fesetenv preserve fast-FP while standalone FPSR access triggers strict FP");
	const uint32_t prog[] = {
		/* 0x40000: fegetenv pair (mrs fpcr + mrs fpsr) */
		0xd53b4400u, /* mrs x0, fpcr */
		0xd53b4421u, /* mrs x1, fpsr */
		/* 0x40008: fesetenv pair (msr fpcr + ldr w1,[x2,#4] + msr fpsr) */
		0xd51b4404u, /* msr fpcr, x4 */
		0xb9400445u, /* ldr w5, [x2, #4] */
		0xd51b4425u, /* msr fpsr, x5 */
		/* glibc libm SET_RESTORE_ROUND / fesetenv pair (16-byte gap) */
		0xd51b4404u, /* msr fpcr, x4 */
		0xd503201fu, /* nop */
		0xd503201fu, /* nop */
		0xb9400445u, /* ldr w5, [x2, #4] */
		0xd51b4425u, /* msr fpsr, x5 */
		0xd4000001u, /* svc #0 (check budget == 0) */
		/* Standalone fetestexcept (mrs fpsr) across svc boundary */
		0xd503201fu, /* nop */
		0xd53b4426u, /* mrs x6, fpsr */
		0xd4000001u, /* svc #0 (check budget > 0) */
		/* Standalone msr fpsr immediately after msr fpcr + svc must trigger */
		0xd51b4404u, /* msr fpcr, x4 */
		0xd4000001u, /* svc #0 (boundary) */
		0xd51b4427u, /* msr fpsr, x7 */
		0xd4000001u, /* svc #0 (check budget > 0) */
	};
	c64_engine *e = PROGRAM(prog);
	C64_REQUIRE(e);
	c64_guest_range data = {{0x50000}, {4096}};
	C64_REQUIRE(c64_vm_map(e->vm, data, C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
	uint32_t saved_fpsr = 0x10u;
	C64_REQUIRE(c64_vm_write(e->vm, 0x50004, &saved_fpsr, sizeof(saved_fpsr), nullptr) == C64_OK);
	e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	e->context.fpcr = 0;
	e->context.fpsr = 0x01u;
	e->context.x[2] = 0x50000;
	e->context.x[4] = 0x01000000u; /* FZ */
	e->context.x[7] = 0x04u;
	if (c64_native_available()) {
		C64_REQUIRE(native(e, false, C64_VA_PORTABLE));
		e->jit->desktop = true;
	}
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
	C64_CHECK(e->context.x[0] == 0 && e->context.x[1] == 0x01u);
	C64_CHECK(e->context.fpcr == 0x01000000u && e->context.fpsr == 0x10u);
	C64_CHECK(__atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_ACQUIRE) == 0u);
	if (c64_native_available())
		C64_CHECK((e->jit->flags & C64_FAST_FP) != 0 && (e->jit->flags & C64_FP_FZ) == 0);
	/* Standalone mrs fpsr must trigger strict_fp_budget. */
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
	C64_CHECK(e->context.x[6] == 0x10u);
	C64_CHECK(__atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_ACQUIRE) != 0u);
	/* Reset budget and verify standalone msr fpsr across svc boundary still triggers. */
	__atomic_store_n(&e->vm->strict_fp_budget, 0u, __ATOMIC_RELEASE);
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
	C64_CHECK(__atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_ACQUIRE) == 0u);
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL);
	C64_CHECK(e->context.fpsr == 0x04u);
	C64_CHECK(__atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_ACQUIRE) != 0u);
	c64_engine_destroy(e);
}

static bool has_czero_eqz(const c64_artifact *a) {
	for (uint32_t j = 0; j < a->word_count; ++j) {
		rv_decoded d = {0};
		if (rv_decode_isa(a->words[j], C64_SCALAR_ISA, &d) && d.opcode == RV_OP &&
			a->words[j] == rv_scalar(RV_CZERO_EQZ, d.rd, d.rs1, d.rs2))
			return true;
	}
	return false;
}

static void zicond_zext32_mask_not_peeled(void) {
	c64_test_begin("Zicond czero.eqz does not peel 32-bit zero-extend on 64-bit AND");
	const uint32_t and64_zext32[] = {
		0x937becc2u, /* sbfx x2, x6, #59, #1 */
		0x1382033au, /* extr w26, w25, w2, #0 (zext32) */
		0x8a1a0020u, /* and x0, x1, x26 (must zero upper 32 bits of x1) */
		0xd4200000u, /* brk #0 */
	};
	const uint32_t tbz_zext32[] = {
		0x937becc2u, /* sbfx x2, x6, #59, #1 */
		0x1382033au, /* extr w26, w25, w2, #0 (zext32 -> bit 39 is 0) */
		0xb638005au, /* tbz x26, #39, #8 */
		0xd280003du, /* movz x29, #1 (must be skipped) */
		0xd4200000u, /* brk #0 */
	};
	const uint32_t and32_zext32[] = {
		0x937becc2u, /* sbfx x2, x6, #59, #1 */
		0x1382033au, /* extr w26, w25, w2, #0 */
		0x0a1a0020u, /* and w0, w1, w26 (32-bit AND may still fold) */
		0xd4200000u, /* brk #0 */
	};
	const uint32_t and64_direct[] = {
		0x937becc2u, /* sbfx x2, x6, #59, #1 */
		0x8a020020u, /* and x0, x1, x2 (64-bit mask may still fold) */
		0xd4200000u, /* brk #0 */
	};
	const struct {
		const uint32_t *words;
		unsigned count;
		bool expect_czero;
	} cases[] = {
		{and64_zext32, 3, false},
		{tbz_zext32, 3, false},
		{and32_zext32, 3, true},
		{and64_direct, 2, true},
	};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.abi = C64_NATIVE_ABI,
								.pc = {0x40000},
								.mapping_epoch = 1,
								.generation = 1,
								.count = cases[i].count,
								.flags = C64_CHAIN | C64_ZBA | C64_ZBB | C64_ZBS | C64_ZICOND}};
		memcpy(r.key.source, cases[i].words, cases[i].count * sizeof(uint32_t));
		c64_artifact a = {0};
		c64_guest_pc next[2];
		unsigned n = 0;
		C64_REQUIRE(c64_jit_compile(&r, &a, next, &n) == C64_OK &&
					c64_artifact_validate(&a) == C64_OK);
		C64_CHECK(has_czero_eqz(&a) == cases[i].expect_czero);
	}
	if (!c64_native_available())
		return;
	const struct {
		const uint32_t *words;
		unsigned count;
	} exec_cases[] = {
		{and64_zext32, C64_COUNT(and64_zext32)},
		{tbz_zext32, C64_COUNT(tbz_zext32)},
		{and32_zext32, C64_COUNT(and32_zext32)},
		{and64_direct, C64_COUNT(and64_direct)},
	};
	for (unsigned i = 0; i < C64_COUNT(exec_cases); ++i) {
		c64_engine *ref = c64_test_chain_program(0x40000, exec_cases[i].words, exec_cases[i].count);
		c64_engine *jit = c64_test_chain_program(0x40000, exec_cases[i].words, exec_cases[i].count);
		C64_REQUIRE(ref && jit && native(jit, false, C64_VA_PORTABLE));
		ref->context.x[1] = jit->context.x[1] = UINT64_C(0xdeadbeef12345678);
		ref->context.x[6] = jit->context.x[6] = UINT64_C(1) << 59;
		ref->context.x[29] = jit->context.x[29] = 0;
		C64_CHECK(same_run(ref, jit, (c64_budget){true, 32}));
		dispose_pair(ref, jit);
	}
}

static void rvv_unaligned_vseg_portable_safe(void) {
	c64_test_begin("RVV segmented ld2/st2 guards element alignment even without C64_STRICT_ALIGN");
	const uint32_t ld2_prog[] = {
		0x0c408804u, /* ld2 {v4.2s, v5.2s}, [x0] */
		0xd4200000u, /* brk #0 */
	};
	const uint32_t st2_prog[] = {
		0x0c008804u, /* st2 {v4.2s, v5.2s}, [x0] */
		0xd4200000u, /* brk #0 */
	};
	const uint32_t *progs[2] = {ld2_prog, st2_prog};
	for (unsigned p = 0; p < 2; ++p) {
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.abi = C64_NATIVE_ABI,
								.pc = {0x40000},
								.mapping_epoch = 1,
								.generation = 1,
								.count = 1,
								.flags = C64_CHAIN | C64_RVV}};
		r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		memcpy(r.key.source, progs[p], sizeof(uint32_t));
		c64_artifact a = {0};
		c64_guest_pc next[2];
		unsigned n = 0;
		C64_REQUIRE(c64_jit_compile(&r, &a, next, &n) == C64_OK &&
					c64_artifact_validate(&a) == C64_OK);
		uint32_t guard_a0 = rv_i(RV_IMM, R_T0, 7, R_A0, 3);
		uint32_t guard_a1 = rv_i(RV_IMM, R_T0, 7, R_A1, 3);
		bool saw_guard = false, saw_vseg = false;
		for (uint32_t j = 0; j < a.word_count; ++j) {
			if (a.words[j] == guard_a0 || a.words[j] == guard_a1)
				saw_guard = true;
			if (a.words[j] == rv_vseg(p != 0, 2, 4, 4, R_A0)) {
				C64_CHECK(saw_guard);
				saw_vseg = true;
			}
		}
		C64_CHECK(saw_guard && saw_vseg);
	}
	if (!c64_native_available())
		return;
	const c64_va_mode modes[2] = {C64_VA_PORTABLE, C64_VA_BIASED};
	for (unsigned p = 0; p < 2; ++p) {
		for (unsigned m = 0; m < 2; ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, progs[p], 2);
			c64_engine *jit = c64_test_chain_program(0x40000, progs[p], 2);
			C64_REQUIRE(ref && jit && data_page(ref) && data_page(jit));
			ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			jit->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
			C64_REQUIRE(native(jit, false, modes[m]));
			uint8_t buf[32];
			for (unsigned b = 0; b < sizeof(buf); ++b)
				buf[b] = (uint8_t)(0x10u + b);
			C64_REQUIRE(c64_vm_write(ref->vm, 0x20000, buf, sizeof(buf), nullptr) == C64_OK);
			C64_REQUIRE(c64_vm_write(jit->vm, 0x20000, buf, sizeof(buf), nullptr) == C64_OK);
			ref->context.x[0] = jit->context.x[0] = 0x20001;
			ref->context.v[4] = jit->context.v[4] =
				(c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
			ref->context.v[5] = jit->context.v[5] =
				(c64_vector128){UINT64_C(0xfedcba9876543210), UINT64_C(0x0123456789abcdef)};
			C64_CHECK(same_run(ref, jit, (c64_budget){true, 16}));
			uint8_t rmem[32] = {0}, jmem[32] = {0};
			C64_REQUIRE(c64_vm_read(ref->vm, 0x20000, rmem, sizeof(rmem), nullptr) == C64_OK);
			C64_REQUIRE(c64_vm_read(jit->vm, 0x20000, jmem, sizeof(jmem), nullptr) == C64_OK);
			C64_CHECK(memcmp(rmem, jmem, sizeof(rmem)) == 0);
			dispose_pair(ref, jit);
		}
	}
}

static void guarded_lazy_plt_and_shared_pic(void) {
	c64_test_begin("guarded writable lazy-PLT follows GOT updates and faults when unmapped");
	/* adrp x16, 0x20000; ldr x17, [x16, #8]; add x16, x16, #8; br x17 */
	const uint32_t plt[] = {0x90ffff10, 0xf9400611, 0x91002210, 0xd61f0220,
							[16] = 0xd2800160, 0xd4000001, [20] = 0xd28002c0, 0xd4000001};
	c64_engine *e = PROGRAM(plt);
	C64_REQUIRE(e && data_page(e));
	uint64_t t1 = 0x40040, t2 = 0x40050;
	C64_REQUIRE(c64_vm_write(e->vm, 0x20008, &t1, sizeof(t1), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x40000}, {4096}}, 5) == C64_OK);
	C64_REQUIRE(native(e, false, C64_VA_PORTABLE));
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 11u);
	C64_CHECK(e->context.x[16] == 0x20008 && e->context.x[17] == t1);
	C64_REQUIRE(c64_vm_write(e->vm, 0x20008, &t2, sizeof(t2), nullptr) == C64_OK);
	e->context.pc.value = 0x40000;
	C64_CHECK(run(e, 0).kind == C64_EXIT_SYSCALL && e->context.x[0] == 22u);
	C64_CHECK(e->context.x[16] == 0x20008 && e->context.x[17] == t2);
	C64_REQUIRE(c64_vm_unmap(e->vm, (c64_guest_range){{0x20000}, {4096}}) == C64_OK);
	e->context.pc.value = 0x40000;
	C64_CHECK(run(e, 0).kind == C64_EXIT_FAULT);
	c64_engine_destroy(e);

	c64_test_begin("shared_rx monomorphic PIC fills after compile, falls back, and invalidates");
	/* 0x40000: br x10; 0x40040: mov x0, #11; svc #0; 0x40050: mov x0, #22; svc #0 */
	const uint32_t pic[] = {0xd61f0140, [16] = 0xd2800160, 0xd4000001,
							[20] = 0xd28002c0, 0xd4000001};
	c64_engine *p0 = PROGRAM(pic), *p1 = nullptr;
	c64_guest_range range = {{0x40000}, {4096}};
	C64_REQUIRE(p0 && c64_vm_protect(p0->vm, range, 5) == C64_OK);
	p0->vm->pages[0]->static_code = true;
	C64_REQUIRE(native(p0, false, C64_VA_PORTABLE) && c64_engine_attach_thread(p0, &p1) == C64_OK);
	for (unsigned k = 0; k < 3; ++k) {
		p0->context.pc.value = 0x40000;
		p0->context.x[10] = 0x40040;
		C64_CHECK(run(p0, 0).kind == C64_EXIT_SYSCALL && p0->context.x[0] == 11u);
	}
	/* Second target populates slot 2 of the 2-entry lock-free shared PIC; alternate both
		targets across threads, then invalidate each slot and confirm unpatching. */
	for (unsigned k = 0; k < 4; ++k) {
		c64_engine *cur = (k & 1u) ? p0 : p1;
		uint64_t tgt = (k & 1u) ? 0x40040u : 0x40050u;
		uint64_t expect = (k & 1u) ? 11u : 22u;
		cur->context.pc.value = 0x40000;
		cur->context.x[10] = tgt;
		C64_CHECK(run(cur, 0).kind == C64_EXIT_SYSCALL && cur->context.x[0] == expect);
	}
	/* Invalidate cached slot 1 (0x40040 -> #33) and slot 2 (0x40050 -> #44) and confirm PIC unpatches. */
	C64_REQUIRE(c64_vm_protect(p0->vm, range, 7) == C64_OK &&
				write_word(p0, 0x40040, 0xd2800420) && write_word(p0, 0x40050, 0xd2800580));
	C64_REQUIRE(c64_vm_protect(p0->vm, range, 5) == C64_OK);
	p0->vm->pages[0]->static_code = true;
	p0->context.pc.value = 0x40000;
	p0->context.x[10] = 0x40040;
	C64_CHECK(run(p0, 0).kind == C64_EXIT_SYSCALL && p0->context.x[0] == 33u);
	p1->context.pc.value = 0x40000;
	p1->context.x[10] = 0x40050;
	C64_CHECK(run(p1, 0).kind == C64_EXIT_SYSCALL && p1->context.x[0] == 44u);
	dispose_pair(p1, p0);
}

void c64_test_chain(void) {
	layout();
	compact_jit_metadata_and_chain_meta();
	fenv_save_restore_preserves_fast_fp();
	zicond_zext32_mask_not_peeled();
	rvv_unaligned_vseg_portable_safe();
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
	integer_edges();
	indirect_collision();
	deep_calls();
	virtual_calls();
	flag_fusion_and_unguard();
	if (c64_host_capabilities().vlenb)
		guard_training(true);
	guard_training(false);
	exclusive_mixed_paths();
	pic_calls();
	thunk_and_callback_paths();
	rebind_exec_attribution_and_memory_stats();
	rebind_plt_target();
	rebind_allocator_cache();
	shared_rx_direct_jal_patching();
	shared_rx_unguard_and_surgical_inval();
	guarded_lazy_plt_and_shared_pic();
	non_arena_links_never_dangle();
	loop_const_deferred_compare_branch();
	unguarded_chained_loop_fault();
	chain_source_skips_stale_mode_block();
}
