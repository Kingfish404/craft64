#include "test.h"
#include "../oracle/oracle.h"
#include "runtime/jit/hi_tlb.h"
#include "compile/backend/rv64/rv64.h"
#include "core/base/endian.h"
#include <stdio.h>
#include <string.h>
#include <threads.h>
#include <stdatomic.h>
#include <stdlib.h>

static c64_engine *program(const uint32_t *words, unsigned n) {
	c64_engine *e = nullptr;
	c64_guest_profile profile = c64_profile_default();
	if (c64_engine_create(&profile, &e) != C64_OK)
		return nullptr;
	uint8_t code[C64_PAGE_SIZE] = {0};
	for (unsigned i = 0; i < n; ++i)
		c64_store_le32(code + 4 * i, words[i]);
	if (c64_vm_map(e->vm, (c64_guest_range){{0x1000}, {4096}}, 7) != C64_OK ||
		c64_vm_write(e->vm, 0x1000, code, sizeof(code), nullptr) != C64_OK ||
		c64_vm_map(e->vm, (c64_guest_range){{0x2000}, {4096}}, 3) != C64_OK) {
		c64_engine_destroy(e);
		return nullptr;
	}
	e->context.pc.value = 0x1000;
	e->context.sp = 0x2800;
	for (unsigned i = 0; i < 32; ++i)
		e->context.v[i] = (c64_vector128){i, ~(uint64_t)i};
	return e;
}
static bool enable(c64_engine *e, bool exact, c64_pretranslate_mode mode) {
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = exact;
	cfg.pretranslate = mode;
	return c64_engine_configure(e, &cfg) == C64_OK;
}
static void budgets(void) {
	c64_test_begin("native prefixes 0 through N+1, SVC and serialized guest state at each boundary");
	const uint32_t words[] = {0x91000400, 0xb100041f, 0xd503201f, 0x54000040,
								0x91000800, 0xf9000060, 0xf9400061, 0xd4002461};
	c64_engine *initial = program(words, C64_COUNT(words));
	C64_REQUIRE(initial);
	initial->context.x[3] = 0x2400;
	for (unsigned mode = 0; mode < 2; ++mode) {
		for (unsigned n = 0; n <= C64_COUNT(words) + 1; ++n) {
			c64_engine *interp, *jit;
			C64_REQUIRE(c64_engine_clone(initial, &interp) == C64_OK &&
						c64_engine_clone(initial, &jit) == C64_OK);
			C64_REQUIRE(enable(jit, mode != 0, mode ? C64_PRETRANSLATE_ENTRY : C64_PRETRANSLATE_OFF));
			c64_budget budget = {true, n};
			c64_report_view a = c64_engine_run(interp, budget), b = c64_engine_run(jit, budget);
			C64_CHECK(oracle_same_boundary(interp, jit, a, b));
			if (mode) {
				c64_jit_stats s = c64_engine_jit_stats(jit);
				C64_CHECK(s.native_instructions == a.instructions && !s.fallbacks &&
							s.pretranslated_blocks > 0);
			}
			c64_engine_destroy(interp);
			c64_engine_destroy(jit);
		}
	}
	c64_engine *jit;
	C64_REQUIRE(c64_engine_clone(initial, &jit) == C64_OK && enable(jit, true, C64_PRETRANSLATE_OFF));
	for (unsigned i = 0; i < C64_COUNT(words); ++i) {
		c64_report_view a = c64_engine_step(initial), b = c64_engine_step(jit);
		C64_CHECK(oracle_same_boundary(initial, jit, a, b));
	}
	c64_engine_destroy(initial);
	c64_engine_destroy(jit);
}

static void unsigned_load_boundaries(void) {
	c64_test_begin("unsigned load remains observable before signed add on fault and budget exits");
	const uint32_t loads[] = {0x39400041, 0x79400041, 0xb9400041}; /* ldr{b,h,} w1,[x2] */
	const uint32_t adds[] = {0x8b218801, 0x8b21a801, 0x8b21c801}; /* add x1,x0,w1,sxt{b,h,w} #2 */
	enum { FIRST_FAULT, BUDGET, SECOND_FAULT, SUCCESS };
	for (unsigned i = 0; i < C64_COUNT(loads); ++i) {
		uint32_t sign = UINT32_C(1) << ((8u << i) - 1);
		const uint32_t words[] = {loads[i], 0xf9400064, adds[i], 0xd4000001};
		for (uint32_t value = sign - 1; value <= sign; ++value) {
			for (unsigned stop = FIRST_FAULT; stop <= SUCCESS; ++stop) {
				c64_engine *interp = program(words, C64_COUNT(words)), *jit;
				C64_REQUIRE(interp);
				interp->context.x[0] = 0x1234;
				interp->context.x[1] = UINT64_MAX;
				interp->context.x[2] = stop == FIRST_FAULT ? 0x3000 : 0x2000;
				interp->context.x[3] = stop == SECOND_FAULT ? 0x3000 : 0x2008;
				uint8_t bytes[4];
				c64_store_le32(bytes, value);
				C64_REQUIRE(c64_vm_write(interp->vm, 0x2000, bytes, sizeof(bytes), nullptr) == C64_OK);
				C64_REQUIRE(c64_engine_clone(interp, &jit) == C64_OK);
				C64_REQUIRE(enable(jit, false, C64_PRETRANSLATE_OFF));
				c64_budget budget = {stop == BUDGET, 1};
				c64_report_view a = c64_engine_run(interp, budget), b = c64_engine_run(jit, budget);
				C64_CHECK(oracle_same_boundary(interp, jit, a, b));
				if (stop == SECOND_FAULT || stop == BUDGET)
					C64_CHECK(jit->context.x[1] == value && b.pc.value == 0x1004);
				c64_engine_destroy(interp);
				c64_engine_destroy(jit);
			}
		}
	}
}

static void high_tlb_lifetime(void) {
	c64_test_begin("lazy TLB allocation, access mode changes and same-address remapping");
	const uint32_t svc = 0xd4000001;
	c64_engine *e = program(&svc, 1);
	C64_REQUIRE(e);
	const uint64_t hi = C64_APERTURE + (C64_HI_TLB_SIZE - 1u) * C64_PAGE_SIZE;
	c64_guest_range page = {{hi}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map(e->vm, page, 3) == C64_OK);
	c64_jit j = {.flags = C64_FAST_STORES};
	c64_native_frame f = {.vm = e->vm, .jit = &j};
	const unsigned load = 8 | (1u << 8);
	C64_CHECK(!c64_native_memory(&f, 0x2000, 0, load) && !j.hi_tlb);
	j.exact = true;
	f.exact = 1;
	C64_CHECK(!c64_native_memory(&f, hi, 0, load) && !j.hi_tlb);
	j.exact = false;
	f.exact = 0;
	C64_REQUIRE(c64_native_vector_address(&f, hi, 16) && f.hi_tlb && f.hi_tlb == j.hi_tlb);
	c64_hi_tlb_entry *entry = &j.hi_tlb[C64_HI_TLB_SIZE - 1];
	C64_CHECK((entry->tag & 3) == 3 && j.hi_tlb_dirty == (UINT64_C(1) << 63));
	j.flags = 0;
	c64_hi_tlb_sync(&j, e->vm->hi_tlb_epoch, false);
	C64_CHECK(!entry->tag && !j.hi_tlb_dirty);
	C64_CHECK(!c64_native_memory(&f, hi, 0, load) && (entry->tag & 3) == 1);
	c64_guest_range lo_page = {{0x40000}, {C64_PAGE_SIZE}};
	C64_REQUIRE(c64_vm_map(e->vm, lo_page, 3) == C64_OK && c64_vm_unmap(e->vm, lo_page) == C64_OK);
	c64_hi_tlb_sync(&j, e->vm->hi_tlb_epoch, false);
	C64_CHECK((entry->tag & 3) == 1 && j.hi_tlb_dirty == (UINT64_C(1) << 63));
	C64_REQUIRE(c64_vm_unmap(e->vm, page) == C64_OK && c64_vm_map(e->vm, page, 3) == C64_OK);
	uint8_t byte = 73;
	C64_REQUIRE(c64_vm_write(e->vm, hi, &byte, 1, nullptr) == C64_OK);
	C64_CHECK(c64_native_memory(&f, hi, 0, load) == byte && j.hi_tlb_mapping_epoch == e->vm->hi_tlb_epoch);
	C64_CHECK(*(const uint8_t *)(entry->host + hi) == byte);
	c64_hi_tlb_reset(&j, UINT64_MAX, false);
	C64_REQUIRE(c64_vm_protect(e->vm, page, C64_PERM_READ) == C64_OK);
	c64_hi_tlb_sync(&j, e->vm->hi_tlb_epoch, false);
	C64_CHECK(!j.hi_tlb_dirty && !entry->tag && j.hi_tlb_mapping_epoch == e->vm->hi_tlb_epoch);
	C64_CHECK(!c64_native_vector_address(&f, hi, 256 | 16));
	free(j.hi_tlb);
	c64_engine_destroy(e);
}

static void high_tlb_widths(void) {
	c64_test_begin("high VA scalar TLB widths, final bytes, cross-page fault and read-only remap");
	const uint64_t hi = C64_APERTURE + 0x20000;
	const uint32_t words[] = {
		0xf9400022, /* ldr x2,[x1] */
		0x39000023, 0x39400024, /* strb/ldrb */
		0x79000023, 0x79400025, /* strh/ldrh */
		0xb9000023, 0xb9400026, /* str/ldr w */
		0xf9000023, 0xf9400027, /* str/ldr x */
		0x39400108, /* ldrb w8,[x8] */
		0xf940012a, /* ldr x10,[x9] */
	};
	c64_engine *e = program(words, C64_COUNT(words));
	C64_REQUIRE(e);
	c64_guest_range page = {{hi}, {4096}};
	C64_REQUIRE(c64_vm_map(e->vm, page, 3) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_NO_GUARD;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	C64_CHECK(!e->jit->hi_tlb);
	e->context.x[1] = hi + 4088;
	e->context.x[3] = UINT64_C(0x88776655fedcba98);
	e->context.x[8] = hi + 4095;
	e->context.x[9] = hi + 4089;
	c64_report_view v = c64_engine_run(e, (c64_budget){false, 0});
	C64_CHECK(v.kind == C64_EXIT_FAULT && v.pc.value == 0x1028 && v.fault.address.value == hi + 4096);
	C64_CHECK(e->jit->hi_tlb && e->jit->hi_tlb_dirty);
	C64_CHECK(e->context.x[4] == 0x98 && e->context.x[5] == 0xba98 &&
				e->context.x[6] == 0xfedcba98 && e->context.x[7] == e->context.x[3] &&
				e->context.x[8] == 0x88);
	C64_REQUIRE(c64_vm_protect(e->vm, page, C64_PERM_READ) == C64_OK);
	e->context.pc.value = 0x1000;
	e->context.x[3] = 0;
	v = c64_engine_run(e, (c64_budget){false, 0});
	C64_CHECK(v.kind == C64_EXIT_FAULT && v.pc.value == 0x1004 && v.fault.access == C64_ACCESS_WRITE);
	C64_CHECK(e->context.x[2] == UINT64_C(0x88776655fedcba98));
	c64_engine_destroy(e);
}

static void high_tlb_signed_and_reservation(void) {
	c64_test_begin("high VA inline TLB signed loads and active reservation clearing");
	const uint64_t hi = C64_APERTURE + 0x30000;
	const uint64_t lo = 0x20000;
	const uint32_t words[] = {
		0x39800024, /* ldrsb x4, [x1] */
		0x39c00025, /* ldrsb w5, [x1] */
		0x79800026, /* ldrsh x6, [x1] */
		0x79c00027, /* ldrsh w7, [x1] */
		0xb9800028, /* ldrsw x8, [x1] */
		0x885f7c49, /* ldxr w9, [x2] */
		0xb9000823, /* str w3, [x1, #8] */
		0x880a7c43, /* stxr w10, w3, [x2] */
		0xd4000001, /* svc #0 */
	};
	c64_engine *e = program(words, C64_COUNT(words));
	C64_REQUIRE(e);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{hi}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{lo}, {4096}}, 3) == C64_OK);
	uint8_t init_hi[16] = {0x98, 0xba, 0xdc, 0xfe, 0x55, 0x66, 0x77, 0x88};
	uint8_t init_lo[8] = {0x2a, 0x00, 0x00, 0x00};
	const uint64_t hi_off = 0x308; /* Non-zero bits [11:8] exercise hi_tlb index masking. */
	C64_REQUIRE(c64_vm_write(e->vm, hi + hi_off, init_hi, sizeof(init_hi), nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_write(e->vm, lo, init_lo, sizeof(init_lo), nullptr) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = C64_VA_NO_GUARD;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	/* Run twice: pass 0 fills hi_tlb, pass 1 exercises inline hi_tlb hits. */
	for (unsigned pass = 0; pass < 2; ++pass) {
		e->context.pc.value = 0x1000;
		e->context.x[1] = hi + hi_off;
		e->context.x[2] = lo;
		e->context.x[3] = 0x12345678u + pass;
		e->context.x[10] = 0;
		c64_report_view v = c64_engine_run(e, (c64_budget){false, 0});
		C64_CHECK(v.kind == C64_EXIT_SYSCALL);
		C64_CHECK(e->context.x[4] == UINT64_C(0xffffffffffffff98));
		C64_CHECK(e->context.x[5] == UINT64_C(0x00000000ffffff98));
		C64_CHECK(e->context.x[6] == UINT64_C(0xffffffffffffba98));
		C64_CHECK(e->context.x[7] == UINT64_C(0x00000000ffffba98));
		C64_CHECK(e->context.x[8] == UINT64_C(0xfffffffffedcba98));
		C64_CHECK(e->context.x[9] == 0x2a);
		/* The high-VA store cleared the active reservation so stxr must fail (1). */
		C64_CHECK(e->context.x[10] == 1);
		uint8_t got[4] = {0};
		C64_REQUIRE(c64_vm_read(e->vm, hi + hi_off + 8, got, sizeof(got), nullptr) == C64_OK);
		C64_CHECK(c64_load_le32(got) == 0x12345678u + pass);
	}
	c64_engine_destroy(e);
}

static void pair_faults(void) {
	for (unsigned load = 0; load <= 1; ++load) {
		c64_test_begin(load ? "native LDP successor faults after committing the first register"
							: "native STP successor faults after committing the first store");
		/* B .+8; skipped ADD; ADD X6,X6,#1; LDP/STP X0,X1,[X2],#16 */
		uint32_t words[] = {0x14000002, 0x910004a5, 0x910004c6, load ? 0xa8c10440 : 0xa8810440};
		c64_engine *ref = program(words, C64_COUNT(words)), *jit;
		C64_REQUIRE(ref);
		const uint8_t old[8] = {3, 5, 7, 9, 11, 13, 15, 17};
		ref->context.x[0] = 0xabcd;
		ref->context.x[1] = 0x1234;
		ref->context.x[2] = 0x2ff8;
		C64_REQUIRE(c64_vm_write(ref->vm, 0x2ff8, old, 8, nullptr) == C64_OK);
		C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK && enable(jit, true, C64_PRETRANSLATE_ENTRY));
		c64_report_view a = c64_engine_run(ref, (c64_budget){true, 5});
		c64_report_view b = c64_engine_run(jit, (c64_budget){true, 5});
		C64_CHECK(oracle_same_boundary(ref, jit, a, b));
		C64_CHECK(b.kind == C64_EXIT_FAULT && b.instructions == 2 && b.pc.value == 0x100c &&
					b.encoding == words[3] && b.fault.address.value == 0x3000 && b.fault.size.value == 8);
		C64_CHECK(jit->context.x[6] == 1 && jit->context.x[2] == 0x2ff8 && jit->context.x[1] == 0x1234);
		uint8_t result[8];
		C64_CHECK(c64_vm_read(jit->vm, 0x2ff8, result, 8, nullptr) == C64_OK);
		C64_CHECK(load ? jit->context.x[0] == c64_load_le64(old) : c64_load_le64(result) == 0xabcd);
		c64_jit_stats s = c64_engine_jit_stats(jit);
		C64_CHECK(s.executed_blocks == 1 && s.native_instructions == 2 && !s.fallbacks &&
					s.direct_loads + s.direct_stores + s.direct_slow + s.tlb_hits + s.tlb_misses == 2 &&
					s.native_faults == 1);
		c64_engine_destroy(jit);
		c64_engine_destroy(ref);
	}
}

static void invalidation(void) {
	c64_test_begin(
		"native guest store invalidates the pretranslated successor and stale frozen request");
	const uint32_t words[] = {0xb9000041, 0x91000400, 0xd4000001}; /* STR W1,[X2]; ADD; SVC */
	c64_engine *e = program(words, C64_COUNT(words));
	C64_REQUIRE(e);
	e->context.x[1] = 0x91001c00; /* ADD X0,X0,#7 */
	e->context.x[2] = 0x1004;
	C64_REQUIRE(enable(e, true, C64_PRETRANSLATE_ENTRY));
	c64_frozen snapshot;
	c64_artifact a;
	c64_guest_pc successors[2];
	unsigned count;
	c64_jit_block *old_successor;
	C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x1004}, true, &old_successor) == C64_OK);
	C64_REQUIRE(c64_jit_freeze(e, (c64_guest_pc){0x1004}, &snapshot) == C64_OK);
	C64_REQUIRE(c64_jit_compile(&snapshot, &a, successors, &count) == C64_OK);
	c64_report_view r = c64_engine_run(e, (c64_budget){true, 3});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 3 && e->context.x[0] == 7);
	c64_jit_block block = {0};
	C64_CHECK(c64_jit_install(e, &snapshot, &a, &block) == C64_ERR_FORMAT && !block.rx.base);
	C64_CHECK(e->jit->stats.invalidations && e->jit->stats.direct_slow + e->jit->stats.tlb_misses == 1);
	C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x1000}, {4096}}, 1) == C64_OK);
	e->context.pc.value = 0x1004;
	r = c64_engine_step(e);
	C64_CHECK(r.kind == C64_EXIT_FAULT && !r.has_instruction && r.instructions == 0 &&
				r.fault.access == C64_ACCESS_FETCH);
	c64_engine_destroy(e);

	c64_test_begin("helper-only negative cache invalidates when replaced by scalar code");
	uint32_t helper = 0xd51b4420; /* MSR FPSR,X0 */
	e = program(&helper, 1);
	C64_REQUIRE(e && enable(e, true, C64_PRETRANSLATE_OFF));
	e->context.x[0] = 91;
	for (unsigned i = 0; i < 2; ++i) {
		e->context.pc.value = 0x1000;
		e->context.fpsr = 0;
		C64_CHECK(c64_engine_step(e).instructions == 1 && e->context.fpsr == 91);
	}
	C64_CHECK(e->jit->stats.fallbacks == 2 && e->jit->stats.negative_hits == 1 &&
				e->jit->stats.unsupported_blocks == 1 && e->jit->stats.instruction_helper_calls == 2);
	uint8_t bytes[4];
	c64_store_le32(bytes, 0x91000400);
	C64_REQUIRE(c64_vm_write(e->vm, 0x1000, bytes, 4, nullptr) == C64_OK);
	e->context.pc.value = 0x1000;
	C64_CHECK(c64_engine_step(e).instructions == 1 && e->context.x[0] == 92 &&
				e->jit->stats.compiled_blocks == 1);
	c64_engine_destroy(e);

	c64_test_begin("paired store of non-core registers to executable page commits both halves");
	/* STP X12, X13, [X2]; ADD X0, X0, #1; ADD X0, X0, #1; ADD X0, X0, #1; ADD X0, X0, #1; SVC */
	const uint32_t pair_words[] = {
		0xa900344c, 0x91000400, 0x91000400, 0x91000400, 0x91000400, 0xd4000001
	};
	e = program(pair_words, C64_COUNT(pair_words));
	C64_REQUIRE(e);
	/* Replace the four ADD #1 instructions with ADD #2, #3, #4, #5 via a single 16-byte STP. */
	e->context.x[12] = (uint64_t)0x91000800u | ((uint64_t)0x91000c00u << 32);
	e->context.x[13] = (uint64_t)0x91001000u | ((uint64_t)0x91001400u << 32);
	e->context.x[2] = 0x1004;
	C64_REQUIRE(enable(e, true, C64_PRETRANSLATE_OFF));
	r = c64_engine_run(e, (c64_budget){true, 6});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 6 && e->context.x[0] == 14 &&
				e->context.x[12] == ((uint64_t)0x91000800u | ((uint64_t)0x91000c00u << 32)) &&
				e->context.x[13] == ((uint64_t)0x91001000u | ((uint64_t)0x91001400u << 32)));
	c64_engine_destroy(e);
}

static void tlb(void) {
	c64_test_begin("checked native TLB hit, cross-page slow path and mapping permission changes");
	const uint32_t words[] = {0xf9400040, 0xf9000041}; /* LDR X0,[X2]; STR X1,[X2] */
	c64_engine *e = program(words, 2);
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.jit_stats = true;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	cfg.va_mode = C64_VA_PORTABLE;
	C64_REQUIRE(e && c64_engine_configure(e, &cfg) == C64_OK);
	e->context.x[2] = 0x2100;
	e->context.x[1] = UINT64_MAX;
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{0x3000}, {4096}}, 3) == C64_OK);
	for (unsigned i = 0; i < 2; ++i) {
		e->context.pc.value = 0x1000;
		C64_CHECK(c64_engine_run(e, (c64_budget){true, 2}).kind == C64_EXIT_LIMIT);
	}
	C64_CHECK(e->jit->stats.tlb_misses == 1 && e->jit->stats.tlb_hits == 3 &&
				e->context.x[0] == UINT64_MAX);
	e->context.x[2] = 0x2ffd;
	e->context.pc.value = 0x1004;
	C64_CHECK(c64_engine_step(e).kind == C64_EXIT_BLOCK && e->jit->stats.tlb_misses == 2);
	C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x3000}, {4096}}, 1) == C64_OK);
	e->context.pc.value = 0x1004;
	e->context.x[1] = 0;
	c64_report_view r = c64_engine_step(e);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.fault.address.value == 0x3000 && r.instructions == 0);
	uint8_t buf[8];
	C64_CHECK(c64_vm_read(e->vm, 0x2ffd, buf, 8, nullptr) == C64_OK &&
				c64_load_le64(buf) == UINT64_MAX);
	C64_REQUIRE(c64_vm_protect(e->vm, (c64_guest_range){{0x2000}, {4096}}, C64_PERM_WRITE) == C64_OK);
	e->context.pc.value = 0x1000;
	e->context.x[2] = 0x2100;
	C64_CHECK(c64_engine_step(e).fault.kind == C64_FAULT_PROTECTION);
	c64_engine_destroy(e);
}

/* The exact aperture leaves the first 64 KiB unmapped. A host that permits
	mappings there cannot guarantee the guard, even when the range is free. */
static bool host_guards_low_addresses(void) {
	FILE *f = fopen("/proc/sys/vm/mmap_min_addr", "r");
	if (!f)
		return false;
	unsigned long minimum;
	bool guarded = fscanf(f, "%lu", &minimum) == 1 && minimum >= C64_APERTURE_HEAD;
	fclose(f);
	return guarded;
}

static void aperture(c64_va_mode mode, bool map_low) {
	const char *names[] = {"auto", "exact VA pair fault with dirty fixed and borrowed registers",
							"biased VA pair fault with dirty fixed and borrowed registers",
							"unguarded VA pair fault", "portable pair fault with resident state"};
	c64_test_begin(map_low ? "exact VA fallback preserves pair faults with a low guest page" : names[mode]);
	uint32_t words[20];
	const unsigned core[] = {0, 1, 2, 3, 4, 31, 19, 20, 21, 22, 23, 30};
	unsigned n = 0;
	for (unsigned i = 0; i < C64_COUNT(core); ++i) {
		unsigned g = core[i];
		words[n++] = 0x91000400u | (g << 5) | g;
	}
	words[n++] = 0x14000001;
	const unsigned loop_regs[] = {8, 9, 5, 6};
	for (unsigned i = 0; i < C64_COUNT(loop_regs); ++i) {
		unsigned g = loop_regs[i];
		words[n++] = 0x91000400u | (g << 5) | g;
	}
	words[n++] = 0xa8c10440; /* LDP X0,X1,[X2],#16 */
	words[n++] = 0x17fffffb;
	c64_engine *ref = c64_test_chain_program(0x41000 - 13 * 4, words, n), *jit;
	C64_REQUIRE(ref);
	if (map_low)
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{4096}, {4096}}, C64_PERM_READ) == C64_OK);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {8192}}, 3) == C64_OK);
	uint8_t data[8];
	c64_store_le64(data, 0xfeedbeef);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50ff8, data, 8, nullptr) == C64_OK);
	C64_REQUIRE(c64_vm_protect(ref->vm, (c64_guest_range){{0x51000}, {4096}}, 0) == C64_OK);
	for (unsigned g = 0; g < 31; ++g)
		ref->context.x[g] = UINT64_C(0x123400000000) + g;
	ref->context.sp = 0x12345678;
	ref->context.x[2] = 0x50ff7;
	C64_REQUIRE(c64_engine_clone(ref, &jit) == C64_OK);
	c64_run_config cfg = c64_run_config_default();
	cfg.va_mode = mode;
	cfg.jit_stats = true;
	cfg.engine = C64_ENGINE_JIT;
	C64_REQUIRE(c64_engine_configure(jit, &cfg) == C64_OK);
	unsigned flags = jit->jit->flags;
	bool portable = mode == C64_VA_PORTABLE ||
					(mode == C64_VA_EXACT && (map_low || !host_guards_low_addresses()));
	if (portable)
		C64_CHECK(!(flags & C64_DIRECT_VA));
	else {
		C64_REQUIRE(flags & C64_DIRECT_VA);
		C64_CHECK(((flags & C64_BIASED) != 0) == (mode != C64_VA_EXACT));
		C64_CHECK(((flags & C64_GUARD) != 0) == (mode != C64_VA_NO_GUARD));
	}
	c64_jit_block *target;
	C64_REQUIRE(c64_jit_lookup(jit, (c64_guest_pc){0x41000}, false, &target) == C64_OK);
	unsigned residents = 0, borrowed = 0;
	C64_REQUIRE(target->faults.table != nullptr);
	for (unsigned g = 0; g < 32; ++g) {
		residents += target->faults.table->host[g] != 0;
		borrowed += rv_core[g] != 0 && !target->faults.table->host[g];
	}
	C64_CHECK(residents == 15 && borrowed > 0);
	c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
	c64_report_view b = c64_engine_run(jit, (c64_budget){true, 32});
	C64_CHECK(oracle_same_boundary(ref, jit, a, b));
	C64_CHECK(b.kind == C64_EXIT_FAULT && b.fault.kind == C64_FAULT_PROTECTION &&
				b.fault.address.value == 0x51000 && b.instructions == 17 &&
				jit->context.x[0] == 0xfeedbeef && jit->context.x[2] == 0x50ff8);
	C64_CHECK(jit->jit->stats.chain_hits &&
				jit->jit->stats.direct_faults == (portable ? 0u : 1u));
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
}

static void stale_base(void) {
	c64_test_begin("base overwrite, signed drift and a later mapping outside the aperture");
	/* LDR X0,[X2,#8]; MOV X2,X3; LDR X1,[X2,#8]; SVC */
	const uint32_t words[] = {0xf9400440, 0xaa0303e2, 0xf9400441, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40000, words, C64_COUNT(words));
	C64_REQUIRE(e && c64_vm_map(e->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(enable(e, true, C64_PRETRANSLATE_ENTRY));
	e->context.x[2] = 0x50000;
	e->context.x[3] = C64_APERTURE - 8;
	c64_report_view v = c64_engine_run(e, (c64_budget){true, 4});
	C64_CHECK(v.kind == C64_EXIT_FAULT && v.instructions == 2 && v.fault.address.value == C64_APERTURE);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{C64_APERTURE}, {4096}}, 3) == C64_OK);
	uint8_t bytes[8];
	c64_store_le64(bytes, 0x12345);
	C64_REQUIRE(c64_vm_write(e->vm, C64_APERTURE, bytes, 8, nullptr) == C64_OK);
	e->context.pc.value = 0x40000;
	e->context.x[2] = 0x50000;
	v = c64_engine_run(e, (c64_budget){true, 4});
	C64_CHECK(v.kind == C64_EXIT_SYSCALL && e->context.x[1] == 0x12345 &&
				e->vm->direct.mapping != nullptr);
	c64_engine_destroy(e);
}
static void signed_pair(void) {
	c64_test_begin(
		"signed pair loads coalesce both destinations and preserve the second fault frontier");
	const uint32_t words[] = {0x68c10440, 0xd4000001};
	c64_engine *ref = c64_test_chain_program(0x40000, words, 2);
	C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	uint8_t bytes[4];
	c64_store_le32(bytes, 0x80000001);
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50ffc, bytes, 4, nullptr) == C64_OK);
	for (unsigned i = 0; i < 2; ++i) {
		c64_engine *e;
		C64_REQUIRE(c64_engine_clone(ref, &e) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = i ? C64_VA_PORTABLE : C64_VA_BIASED;
		C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
		c64_jit_block *b;
		C64_REQUIRE(c64_jit_lookup(e, (c64_guest_pc){0x40000}, false, &b) == C64_OK &&
					b->faults.count == 2);
		for (unsigned g = 0; g < 2; ++g) {
			const uint8_t *pc =
				(const uint8_t *)c64_fault_host_pc(&b->faults, &b->faults.table->points[g]);
			uint16_t h0 = (uint16_t)((uint16_t)pc[0] | ((uint16_t)pc[1] << 8));
			uint32_t insn = 0;
			bool ok = (h0 & 3u) == 3u ? (insn = c64_load_le32(pc), true) : rv_expand_compressed(h0, &insn);
			rv_decoded d;
			C64_CHECK(ok && rv_decode(insn, &d) && d.opcode == RV_LOAD && d.f3 == 2 && d.rd == rv_core[g]);
		}
		c64_guest_context state = {.pc = {0x40000}};
		state.x[1] = UINT64_C(0x5555555555555555);
		state.x[2] = 0x50ffc;
		ref->context = e->context = state;
		c64_report_view a = c64_engine_run(ref, (c64_budget){true, 2});
		c64_report_view v = c64_engine_run(e, (c64_budget){true, 2});
		C64_CHECK(oracle_same_boundary(ref, e, a, v));
		C64_CHECK(v.kind == C64_EXIT_FAULT && !v.instructions && e->context.x[1] == state.x[1] &&
					e->context.x[0] == UINT64_C(0xffffffff80000001) && e->context.x[2] == state.x[2]);
		c64_engine_destroy(e);
	}
	c64_engine_destroy(ref);
}

static void indexed_bounds(void) {
	c64_test_begin("signed and unsigned scaled indices and loads straddling the aperture end");
	const uint32_t words[] = {0xf8635840, 0xd4000001, 0xf863d840, 0xd4000001, 0xf9400040, 0xd4000001};
	c64_engine *ref = c64_test_chain_program(0x40000, words, C64_COUNT(words));
	C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{C64_APERTURE - 4096}, {4096}}, 3) == C64_OK);
	uint8_t bytes[8];
	c64_store_le64(bytes, UINT64_C(0x9988aabb77665544));
	C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, bytes, 8, nullptr) == C64_OK);
	const uint64_t addresses[] = {0x50000, 0x50008, 0, C64_APERTURE - 3, 0x4fff8};
	const uint64_t indices[] = {UINT32_MAX, UINT64_MAX, UINT64_MAX, 0, UINT64_C(0x1234567800000001)};
	const uint64_t pcs[] = {0x40000, 0x40008, 0x40008, 0x40010, 0x40000};
	for (unsigned m = C64_VA_EXACT; m <= C64_VA_PORTABLE; ++m) {
		c64_engine *e;
		C64_REQUIRE(c64_engine_clone(ref, &e) == C64_OK);
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.va_mode = (c64_va_mode)m;
		C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
		for (unsigned i = 0; i < C64_COUNT(pcs); ++i) {
			c64_guest_context state = {.pc = {pcs[i]}};
			state.x[0] = 7;
			state.x[2] = addresses[i];
			state.x[3] = indices[i];
			e->context = ref->context = state;
			c64_report_view a = c64_engine_run(ref, (c64_budget){true, 2});
			c64_report_view b = c64_engine_run(e, (c64_budget){true, 2});
			C64_CHECK(oracle_same_boundary(ref, e, a, b));
			if (i == 1 || i == 4)
				C64_CHECK(b.kind == C64_EXIT_SYSCALL && e->context.x[0] == c64_load_le64(bytes));
			else
				C64_CHECK(b.kind == C64_EXIT_FAULT && !b.instructions && e->context.x[0] == 7);
		}
		c64_engine_destroy(e);
	}
	c64_engine_destroy(ref);
}
typedef struct {
	c64_engine *e;
	atomic_bool *start;
	uint64_t canary;
} fault_thread;
static int thread_fault(void *ptr) {
	fault_thread *arg = ptr;
	while (!atomic_load_explicit(arg->start, memory_order_acquire))
		thrd_yield();
	for (unsigned i = 0; i < 32; ++i) {
		c64_engine *e = arg->e;
		e->context.pc.value = 0x40000;
		e->context.x[23] = arg->canary;
		c64_report_view v = c64_engine_run(e, (c64_budget){true, 3});
		if (v.kind != C64_EXIT_FAULT || v.instructions != 1 ||
			v.fault.address.value != e->context.x[1] || v.pc.value != 0x40004 ||
			e->context.x[23] != arg->canary + 1)
			return 1;
	}
	return 0;
}
static void concurrent_faults(void) {
	c64_test_begin("simultaneous fault projections use each execution thread's resident layout");
	const uint32_t words[] = {0x910006f7, 0xf9400020, 0xd4000001};
	atomic_bool start = false;
	fault_thread args[2];
	thrd_t threads[2];
	for (unsigned i = 0; i < 2; ++i) {
		c64_engine *e = c64_test_chain_program(0x40000, words, 3);
		C64_REQUIRE(e);
		e->context.x[1] = 0x50000 + 4096 * i;
		c64_run_config cfg = c64_run_config_default();
		cfg.va_mode = C64_VA_BIASED;
		cfg.engine = C64_ENGINE_JIT;
		cfg.jit_stats = true;
		C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
		args[i] = (fault_thread){e, &start, UINT64_C(0x5129000) * i};
	}
	unsigned started = 0;
	while (started < 2 && thrd_create(&threads[started], thread_fault, &args[started]) == thrd_success)
		++started;
	atomic_store_explicit(&start, true, memory_order_release);
	C64_CHECK(started == 2);
	for (unsigned i = 0; i < started; ++i) {
		int result;
		C64_CHECK(thrd_join(threads[i], &result) == thrd_success && !result &&
					args[i].e->jit->stats.direct_faults == 32);
	}
	for (unsigned i = 0; i < 2; ++i)
		c64_engine_destroy(args[i].e);
}
void c64_test_fault(void) {
	high_tlb_lifetime();
	if (!c64_native_available())
		return;
	budgets();
	unsigned_load_boundaries();
	pair_faults();
	high_tlb_widths();
	high_tlb_signed_and_reservation();
	invalidation();
	tlb();
	for (unsigned m = C64_VA_EXACT; m <= C64_VA_PORTABLE; ++m)
		aperture((c64_va_mode)m, false);
	aperture(C64_VA_EXACT, true);
	stale_base();
	signed_pair();
	indexed_bounds();
	concurrent_faults();
}
