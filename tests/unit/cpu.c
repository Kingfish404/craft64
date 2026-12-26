#include "isa/aarch64/exec/exec.h"
#include "compile/frontend/aarch64/lift.h"
#include "runtime/interpreter/interpreter.h"
#include "test.h"
#include "../oracle/oracle.h"
#include "compile/backend/rv64/rv64.h"
#include "runtime/state/session.h"
#include "core/base/endian.h"
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include "runtime/jit/jit.h"
#include <string.h>

/* Join each input to the production classifier and its independent expected
	observation. One line per word preserves multi-instruction fault cases. */
int c64_dump_evidence(void) {
	FILE *file = fopen("tests/oracle/corpus.tsv", "r");
	if (!file)
		return 1;
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	puts("layer\tcase\tword_index\tencoding\tscalar_id\thelper_form\tlowering\tir_tags\tterminator\tobservation_sha256");
	oracle_case test;
	int parsed;
	while ((parsed = oracle_next(file, nullptr, &test)) > 0) {
		for (unsigned i = 0; i < test.count; ++i) {
			uint8_t bytes[8192];
			c64_arena arena = {.base = bytes, .capacity = sizeof(bytes)};
			c64_translation t;
			printf("D%u\t%s\t%u\t%08x\t", test.layer, test.name, i, test.words[i]);
			c64_status st = c64_lift_word((c64_guest_pc){ORACLE_ENTRY + 4u * i},
											test.words[i], &profile, &arena, &t);
			if (st != C64_OK) {
				printf("-\t-\tdecode exit\t-\t-");
			} else if (t.is_helper) {
				printf("-\t%s\t%s\t-\t-", c64_helper_name(t.helper.id),
						rv_vector_form(&t.helper) ? "RVV eligible / GC helper" : "helper");
			} else {
				const c64_ir *u = &t.ir;
				printf("%u\t-\tscalar IR\t", (unsigned)u->origins[0].opcode);
				for (uint32_t j = 0; j < u->count; ++j)
					printf("%s%u", j ? "," : "", (unsigned)u->ops[j].tag);
				printf("\t%u", (unsigned)u->term.tag);
			}
			printf("\t%s\n", test.layer ? test.digest : "-");
		}
	}
	fclose(file);
	return parsed < 0 || ferror(stdout);
}

static c64_engine *machine(const uint32_t *words, size_t count) {
	c64_engine *e = nullptr;
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return nullptr;
	if (c64_vm_map(e->vm, (c64_guest_range){{0x1000}, {4096}}, 7) ||
		c64_vm_map(e->vm, (c64_guest_range){{0x2000}, {4096}}, 3))
		goto fail;
	for (size_t i = 0; i < count; ++i) {
		uint8_t bytes[4];
		c64_store_le32(bytes, words[i]);
		if (c64_vm_write(e->vm, 0x1000 + i * 4, bytes, 4, nullptr))
			goto fail;
	}
	e->context.pc.value = 0x1000;
	return e;
fail:
	c64_engine_destroy(e);
	return nullptr;
}
static c64_report_view at(c64_engine *e, unsigned index) {
	e->context.pc.value = 0x1000 + 4u * index;
	return c64_engine_step(e);
}

static void budgets(void) {
	c64_test_begin("exact budgets, old LR capture, syscall immediate and persistent process exit");
	const uint32_t words[] = {0xd63f03c0, 0xd4002461, 0x91000400, 0xd65f03c0};
	c64_engine *e = machine(words, C64_COUNT(words));
	C64_REQUIRE(e != nullptr);
	e->context.x[30] = 0x1008;
	c64_report_view r = c64_engine_run(e, (c64_budget){true, 0});
	C64_CHECK(r.kind == C64_EXIT_LIMIT && r.instructions == 0 && r.pc.value == 0x1000 &&
				e->context.x[30] == 0x1008);
	r = c64_engine_step(e);
	C64_CHECK(r.kind == C64_EXIT_BRANCH && r.pc.value == 0x1008 && e->context.x[30] == 0x1004);
	r = c64_engine_run(e, (c64_budget){true, 2});
	C64_CHECK(r.kind == C64_EXIT_LIMIT && r.instructions == 2 && r.pc.value == 0x1004 &&
				e->context.x[0] == 1);
	r = c64_engine_run(e, (c64_budget){true, 1});
	C64_CHECK(r.kind == C64_EXIT_SYSCALL && r.instructions == 1 && r.pc.value == 0x1008 &&
				r.svc_immediate == 0x123);
	C64_CHECK(r.has_instruction && r.origin_pc.value == 0x1004 && r.encoding == words[1]);
	c64_engine_process_exit(e, 42);
	r = c64_engine_run(e, (c64_budget){0});
	C64_CHECK(r.kind == C64_EXIT_PROCESS && !r.instructions && r.process_status == 42);
	c64_engine_destroy(e);
}

static void pair_faults(void) {
	c64_test_begin("second integer transfer commits first load or store and defers base writeback");
	const uint32_t words[] = {0x28c10440, 0x28810440, 0x68c10440, 0xacc10440, 0xac810440};
	c64_engine *e = machine(words, C64_COUNT(words));
	C64_REQUIRE(e != nullptr);
	uint8_t bytes[16] = {0};
	c64_store_le32(bytes, 0x80000001);
	C64_REQUIRE(c64_vm_write(e->vm, 0x2ffc, bytes, 4, nullptr) == C64_OK);
	e->context.x[2] = 0x2ffc;
	e->context.x[0] = 0x8888;
	e->context.x[1] = 0x9999;
	c64_report_view r = at(e, 0);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.instructions == 0 && r.pc.value == 0x1000 &&
				r.fault.address.value == 0x3000 && e->context.x[2] == 0x2ffc);
	C64_CHECK(e->context.x[0] == 0x80000001 && e->context.x[1] == 0x9999);
	r = at(e, 2);
	C64_CHECK(r.kind == C64_EXIT_FAULT && e->context.x[0] == UINT64_C(0xffffffff80000001) &&
				e->context.x[1] == 0x9999 && e->context.x[2] == 0x2ffc);
	e->context.x[0] = 42;
	r = at(e, 1);
	C64_CHECK(r.kind == C64_EXIT_FAULT && e->context.x[2] == 0x2ffc);
	C64_CHECK(c64_vm_read(e->vm, 0x2ffc, bytes, 4, nullptr) == C64_OK && c64_load_le32(bytes) == 42);
	c64_test_begin("SIMD pair faults leave all 32 vector bytes and writeback intact");
	e->context.x[2] = 0x2ff0;
	e->context.v[0] = (c64_vector128){123, 456};
	e->context.v[1] = (c64_vector128){789, 345};
	c64_vector128 saved[2] = {e->context.v[0], e->context.v[1]};
	r = at(e, 3);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.fault.size.value == 32 &&
				!memcmp(saved, e->context.v, sizeof(saved)));
	C64_CHECK(e->context.x[2] == 0x2ff0);
	uint8_t old[16];
	C64_REQUIRE(c64_vm_read(e->vm, 0x2ff0, old, 16, nullptr) == C64_OK);
	r = at(e, 4);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.fault.address.value == 0x3000 && e->context.x[2] == 0x2ff0);
	C64_CHECK(c64_vm_read(e->vm, 0x2ff0, bytes, 16, nullptr) == C64_OK && !memcmp(bytes, old, 16));
	c64_engine_destroy(e);
}

static void atomics(void) {
	c64_test_begin(
		"exclusive monitor survives snapshots and rejects mismatched width, address and epoch");
	const uint32_t words[] = {0x885f7c20, 0x88027c23, 0xc8027c23, 0xd5033f5f, 0xb9000023, 0xd4000001,
								0x885f7fe0, 0x88027fff, 0x88a27c23, 0x88dffc24, 0x889ffc23};
	c64_engine *e = machine(words, C64_COUNT(words)), *copy = nullptr;
	C64_REQUIRE(e != nullptr);
	e->context.x[1] = 0x2000;
	e->context.x[3] = UINT64_C(0xdeadbeef01020304);
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && e->context.x[0] == 0 && e->reservation.size == 4);
	C64_REQUIRE(c64_engine_clone(e, &copy) == C64_OK);
	C64_CHECK(at(e, 2).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	C64_CHECK(at(copy, 1).kind == C64_EXIT_BLOCK && copy->context.x[2] == 0);
	uint8_t bytes[8];
	C64_CHECK(c64_vm_read(copy->vm, 0x2000, bytes, 8, nullptr) == C64_OK &&
				c64_load_le64(bytes) == 0x01020304);
	C64_CHECK(c64_vm_read(e->vm, 0x2000, bytes, 8, nullptr) == C64_OK && c64_load_le64(bytes) == 0);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK);
	e->context.x[1] += 4;
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	e->context.x[1] -= 4;
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && at(e, 3).kind == C64_EXIT_BLOCK);
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && at(e, 4).kind == C64_EXIT_BLOCK);
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK &&
				c64_vm_write(e->vm, 0x2002, bytes, 1, nullptr) == C64_OK);
	C64_CHECK(e->context.exclusive_address == 0 && !e->reservation.size);
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && at(e, 5).kind == C64_EXIT_SYSCALL);
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK && e->context.x[2] == 1);
	e->context.sp = 0x2000;
	C64_CHECK(at(e, 6).kind == C64_EXIT_BLOCK && at(e, 7).kind == C64_EXIT_BLOCK &&
				e->context.x[2] == 0);
	e->context.x[2] = UINT64_C(0xeeeeeeee00000000);
	C64_CHECK(at(e, 8).kind == C64_EXIT_BLOCK && e->context.x[2] == 0);
	C64_CHECK(at(e, 9).kind == C64_EXIT_BLOCK && e->context.x[4] == 0x01020304);
	C64_CHECK(c64_vm_protect(e->vm, (c64_guest_range){{0x2000}, {4096}}, 1) == C64_OK);
	e->context.x[2] = 99;
	c64_report_view r = at(e, 8);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.fault.access == C64_ACCESS_WRITE && e->context.x[2] == 99);
	C64_CHECK(at(e, 10).kind == C64_EXIT_FAULT);
	e->context.x[1] = 0x2001;
	C64_CHECK(at(e, 0).fault.kind == C64_FAULT_ALIGNMENT && !e->reservation.size);
	c64_engine_destroy(e);
	c64_engine_destroy(copy);
}

static void threaded_word_cas(void) {
	c64_test_begin("threaded CAS compares W registers and returns a zero-extended word");
	const uint32_t ops[] = {0x88a27c23, 0x88a2fc23, 0x88e27c23, 0x88e2fc23, 0x885f7c20, 0x88027c23};
	c64_engine *e = machine(ops, C64_COUNT(ops));
	C64_REQUIRE(e);
	__atomic_store_n(&e->vm->threaded, true, __ATOMIC_RELEASE);
	e->context.x[1] = 0x2000;
	e->context.x[3] = UINT64_C(0xfedcba9812345678);
	for (unsigned i = 0; i < 4; ++i) {
		uint32_t word = (i & 1u) ? 0xfe5b5ea9u : 0x123456u;
		uint8_t bytes[8];
		c64_store_le32(bytes, word);
		c64_store_le32(bytes + 4, 0x1234abcd);
		C64_REQUIRE(c64_vm_write(e->vm, 0x2000, bytes, 8, nullptr) == C64_OK);
		e->context.x[2] = word ^ 1u;
		/* First mismatch reads the expected word for the next attempt. */
		C64_REQUIRE(at(e, i).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.x[2] == word);
		C64_REQUIRE(c64_vm_read(e->vm, 0x2000, bytes, 8, nullptr) == C64_OK);
		C64_CHECK(c64_load_le32(bytes) == word);
		if (i >= 2)
			e->context.x[2] |= UINT64_C(0xabcdef0100000000);
		C64_REQUIRE(at(e, i).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.x[2] == word);
		C64_REQUIRE(c64_vm_read(e->vm, 0x2000, bytes, 8, nullptr) == C64_OK);
		C64_CHECK(c64_load_le64(bytes) == UINT64_C(0x1234abcd12345678));
	}
	uint8_t high[4];
	c64_store_le32(high, 0x80000000);
	C64_REQUIRE(c64_vm_write(e->vm, 0x2000, high, 4, nullptr) == C64_OK);
	C64_REQUIRE(at(e, 4).kind == C64_EXIT_BLOCK && e->context.x[0] == 0x80000000);
	C64_REQUIRE(at(e, 5).kind == C64_EXIT_BLOCK && e->context.x[2] == 0);
	C64_REQUIRE(c64_vm_read(e->vm, 0x2000, high, 4, nullptr) == C64_OK);
	C64_CHECK(c64_load_le32(high) == 0x12345678);
	c64_engine_destroy(e);
}

static void system_and_cache(void) {
	c64_test_begin("ZVA profile, system hints, stale executable bytes and feature boundaries");
	const uint32_t words[] = {0xd53b00e0, 0xd50b7421, 0xd503201f, 0xd503203f, 0xd503205f,
								0xd503207f, 0xd503209f, 0x91000400, 0x1e622820, 0};
	c64_engine *e = machine(words, C64_COUNT(words));
	C64_REQUIRE(e != nullptr);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && e->context.x[0] == 0x10);
	C64_CHECK(at(e, 1).kind == C64_EXIT_EXCEPTION);
	C64_CHECK(c64_engine_set_zva(e, 48) == C64_ERR_ARGUMENT && c64_engine_set_zva(e, 64) == C64_OK);
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && e->context.x[0] == 4);
	uint8_t bytes[66];
	memset(bytes, 0x5a, sizeof(bytes));
	C64_REQUIRE(c64_vm_write(e->vm, 0x203f, bytes, sizeof(bytes), nullptr) == C64_OK);
	e->context.x[1] = 0x207f;
	C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK);
	C64_REQUIRE(c64_vm_read(e->vm, 0x203f, bytes, sizeof(bytes), nullptr) == C64_OK);
	C64_CHECK(bytes[0] == 0x5a && bytes[65] == 0x5a);
	for (unsigned i = 1; i <= 64; ++i)
		C64_CHECK(bytes[i] == 0);
	for (unsigned i = 2; i <= 6; ++i)
		C64_CHECK(at(e, i).kind == C64_EXIT_BLOCK);
	e->context.x[0] = 1;
	C64_CHECK(at(e, 7).kind == C64_EXIT_BLOCK && e->context.x[0] == 2);
	c64_store_le32(bytes, 0x91000800);
	C64_CHECK(c64_vm_write(e->vm, 0x101c, bytes, 4, nullptr) == C64_OK);
	C64_CHECK(at(e, 7).kind == C64_EXIT_BLOCK && e->context.x[0] == 4);
	C64_CHECK(at(e, 9).kind == C64_EXIT_EXCEPTION);
	e->profile = c64_profile_default();
	C64_CHECK(at(e, 8).kind == C64_EXIT_UNSUPPORTED);
	c64_engine_destroy(e);
}

static void classifier(void) {
	c64_test_begin("helper effect contracts and reserved encodings");
	c64_helper h;
	C64_REQUIRE(c64_helper_classify(0xc8e1ffe0, &h) && h.id == C64_H_CAS && h.size == 8);
	C64_CHECK(h.effects.read_gpr == 0x80000003 && h.effects.write_gpr == 2);
	C64_CHECK((h.effects.read_state & C64_H_MEM) &&
				(h.effects.write_state & (C64_H_MEM | C64_H_ORDER | C64_H_MONITOR)) ==
					(C64_H_MEM | C64_H_ORDER | C64_H_MONITOR));
	C64_CHECK(c64_helper_verify(&h));
	h.effects.write_gpr = 0;
	C64_CHECK(!c64_helper_verify(&h));
	C64_REQUIRE(c64_helper_classify(0x4cdfa3ff, &h));
	C64_CHECK(h.effects.write_vec == 0x80000001 && h.effects.write_gpr == 0x80000000 && h.count == 2);
	C64_REQUIRE(c64_helper_classify(0x4e22cc20, &h));
	C64_CHECK(h.effects.read_vec == 7 && h.effects.write_vec == 1 &&
				(h.effects.write_state & C64_H_FPSR));
	C64_REQUIRE(c64_helper_classify(0x4f005420, &h) && h.id == C64_H_ORR_IMM && h.size == 4);
	C64_CHECK(c64_helper_classify(0x4e030c20, &h) && h.id == C64_H_DUP && h.size == 1);
	const uint32_t invalid[] = {0x4ee29c20, 0x4e100c20, 0x0f405420, 0x4ef1b820, 0x085f7820,
								0x3ce20820, 0xec400420, 0x1ea22820, 0x1e180020, 0x4c417000};
	for (size_t i = 0; i < C64_COUNT(invalid); ++i)
		C64_CHECK(!c64_helper_classify(invalid[i], &h));
}

static void snapshots(void) {
	c64_test_begin("cloned canonical state and cache permissions are independent");
	const uint32_t words[] = {0xb4000041, 0x54000040, 0x14000002};
	c64_engine *e = machine(words, C64_COUNT(words)), *clone = nullptr;
	C64_REQUIRE(e != nullptr);
	c64_guest_context *c = &e->context;
	for (unsigned r = 0; r < 31; ++r)
		c->x[r] = UINT64_C(0xfedc000000000000) + r;
	for (unsigned r = 0; r < 32; ++r)
		c->v[r] = (c64_vector128){r + 71, ~(uint64_t)r};
	c->nzcv = 0x80000000;
	c->sp = 0x2800;
	c->fpcr = 0x400000;
	c->fpsr = 0x91;
	c->tpidr_el0 = 1234;
	c->pending_signals = 15;
	c->fp_mode_epoch = 9;
	c->invalidation_epoch = 7;
	C64_REQUIRE(c64_engine_clone(e, &clone) == C64_OK);
	uint8_t original[C64_CONTEXT_WIRE_SIZE], copy[C64_CONTEXT_WIRE_SIZE];
	C64_CHECK(c64_context_encode(c, original, sizeof(original)) == C64_OK &&
				c64_context_encode(&clone->context, copy, sizeof(copy)) == C64_OK &&
				!memcmp(original, copy, sizeof(copy)));
	C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK && at(e, 1).kind == C64_EXIT_BLOCK &&
				at(e, 2).kind == C64_EXIT_BRANCH);
	clone->context.x[1] = 0;
	C64_CHECK(at(clone, 0).kind == C64_EXIT_BRANCH && clone->context.pc.value == 0x1008);
	clone->context.nzcv = 0x40000000;
	C64_CHECK(at(clone, 1).kind == C64_EXIT_BRANCH);
	C64_CHECK(c->x[1] != 0 && c->nzcv == 0x80000000);
	C64_REQUIRE(c64_vm_protect(clone->vm, (c64_guest_range){{0x1000}, {4096}}, 1) == C64_OK);
	c64_report_view r = at(clone, 2);
	C64_CHECK(r.kind == C64_EXIT_FAULT && r.fault.access == C64_ACCESS_FETCH && !r.has_instruction);
	C64_CHECK(at(e, 2).kind == C64_EXIT_BRANCH);
	c64_engine_destroy(clone);
	c64_engine_destroy(e);
}

static void corpus(void) {
	c64_test_begin("frozen architectural observation corpus is present");
	FILE *file = fopen("tests/oracle/corpus.tsv", "r");
	C64_REQUIRE(file != nullptr);
	bool covered[C64_HELPER_COUNT] = {false};
	unsigned q = 0, alias = 0, native = 0, boundaries = 0;
	int parsed;
	oracle_case test;
	while ((parsed = oracle_next(file, nullptr, &test)) > 0) {
		if (!test.layer)
			continue;
		c64_test_begin(test.name);
		oracle_image image;
		observation actual;
		char digest[65];
		if (!c64_test_check(oracle_initial(&test, &image), "initial state", __FILE__, __LINE__))
			continue;
		if (!c64_test_check(oracle_observe(&image, &actual), "fetched execution", __FILE__, __LINE__))
			continue;
		C64_CHECK(oracle_digest(&actual, digest) && !strcmp(digest, test.digest));
		if (c64_native_available()) {
			observation generated;
			C64_CHECK(oracle_observe_mode(&image, &generated, C64_ENGINE_JIT, &boundaries) &&
						!memcmp(&actual, &generated, sizeof(actual)));
			++native;
		}
		if (!strncmp(test.name, "q.", 2)) {
			if (strstr(test.name, ".alias"))
				++alias;
			else
				++q;
		}
		for (unsigned i = 0; i < test.count; ++i) {
			c64_helper h;
			if (c64_helper_classify(test.words[i], &h)) {
				C64_CHECK(c64_helper_verify(&h));
				covered[h.id] = true;
			}
		}
	}
	fclose(file);
	if (native)
		printf("RV64 interpreter/JIT comparisons: %u observations, %u instruction boundaries\n", native, boundaries);
	c64_test_begin("complete helper catalogue and Q lane coverage");
	C64_CHECK(parsed == 0 && q == 73 && alias == 73);
	unsigned count = 0;
	for (unsigned i = 0; i < C64_HELPER_COUNT; ++i) {
		C64_CHECK(covered[i]);
		count += covered[i] ? 1u : 0u;
	}
	printf("Helper coverage: %u/%u registry entries, %u Q arrangements plus %u overlap cases\n", count,
			(unsigned)C64_HELPER_COUNT, q, alias);
}

static bool observe_open_jit(const oracle_image *image, observation *out, bool *used_baseline) {
	const observation *s = &image->initial;
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_engine *e = nullptr;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return false;
	bool ok = false;
	c64_vm *vm = c64_engine_memory(e);
	c64_guest_range code = {{ORACLE_CODE}, {4096}}, data = {{ORACLE_DATA}, {8192}},
					guard = {{ORACLE_DATA + 4096}, {4096}};
	if (c64_engine_set_zva(e, image->zva_bytes) || c64_vm_map(vm, code, 7) || c64_vm_map(vm, data, 3))
		goto done;
	uint8_t bytes[4096];
	for (size_t i = 0; i < 4096; i += 4)
		c64_store_le32(bytes + i, ORACLE_STOP);
	for (size_t i = 0; i < image->count; ++i)
		c64_store_le32(bytes + 0x400 + 4 * i, image->words[i]);
	if (c64_vm_write(vm, ORACLE_CODE, bytes, 4096, nullptr) ||
		c64_vm_write(vm, ORACLE_DATA, s->memory, 8192, nullptr) || c64_vm_protect(vm, guard, 1) ||
		c64_vm_protect(vm, code, 5))
		goto done;
	c64_guest_context *c = c64_engine_context(e);
	memcpy(c->x, s->x, sizeof(c->x));
	memcpy(c->v, s->v, sizeof(c->v));
	c->pc.value = s->pc;
	c->sp = s->sp;
	c->tpidr_el0 = s->tls;
	c->nzcv = s->nzcv;
	c->fpcr = s->fpcr;
	c->fpsr = s->fpsr;
	c64_run_config config = c64_run_config_default();
	config.engine = C64_ENGINE_JIT;
	config.va_mode = C64_VA_AUTO;
	config.pretranslate = C64_PRETRANSLATE_OFF;
	config.cache_mode = C64_CACHE_OFF;
	config.compiler_workers = 1;
	config.budget.present = false;
	if (c64_engine_configure(e, &config) != C64_OK)
		goto done;
	if (e->jit) {
		e->jit->exact = false;
		e->jit->cold_threshold = 0;
	}
	*out = (observation){0};
	for (unsigned i = 0;; ++i) {
		uint32_t w;
		if (!c64_vm_fetch(vm, c->pc.value, &w, nullptr) && w == ORACLE_STOP)
			break;
		if (i >= 64)
			goto done;
		c64_report_view exit = c64_engine_run(e, (c64_budget){0});
		if (exit.kind == C64_EXIT_BRANCH || exit.kind == C64_EXIT_BLOCK)
			continue;
		if (exit.kind == C64_EXIT_SYSCALL && !exit.svc_immediate && c->x[8] == 63 && !c->x[0] &&
			!c->x[2] && exit.origin_pc.value == ORACLE_ENTRY)
			break;
		if (exit.kind == C64_EXIT_BREAKPOINT) {
			if (!c64_vm_fetch(vm, exit.origin_pc.value, &w, nullptr) && w == ORACLE_STOP)
				break;
			out->stop = OBS_BREAKPOINT;
			out->fault_address = exit.origin_pc.value;
		} else if (exit.kind == C64_EXIT_EXCEPTION)
			out->stop = OBS_ILLEGAL;
		else if (exit.kind == C64_EXIT_FAULT) {
			out->stop = exit.fault.kind == C64_FAULT_UNMAPPED     ? OBS_UNMAPPED
						: exit.fault.kind == C64_FAULT_PROTECTION ? OBS_PROTECTION
																	: OBS_ALIGNMENT;
			out->fault_address = exit.fault.address.value;
		} else
			goto done;
		break;
	}
	if (used_baseline && e->jit) {
		c64_jit_block *blk = c64_jit_find(e, (c64_guest_pc){ORACLE_ENTRY}, nullptr);
		*used_baseline = blk && blk->baseline != 0;
	}
	memcpy(out->x, c->x, sizeof(c->x));
	memcpy(out->v, c->v, sizeof(c->v));
	out->sp = c->sp;
	out->pc = c->pc.value;
	out->tls = c->tpidr_el0;
	out->nzcv = c->nzcv;
	out->fpcr = c->fpcr;
	out->fpsr = c->fpsr;
	ok = c64_vm_read(vm, ORACLE_DATA, out->memory, 8192, nullptr) == C64_OK;
done:
	c64_engine_destroy(e);
	return ok;
}

static void baseline_corpus_parity(void) {
	if (!c64_native_available())
		return;
	const char *bl = getenv("CRAFT64_BASELINE");
	if (!bl || bl[0] != '2')
		return;
	c64_test_begin("Tier-1 baseline JIT matches interpreter on oracle corpus");
	FILE *file = fopen("tests/oracle/corpus.tsv", "r");
	C64_REQUIRE(file != nullptr);
	oracle_case test;
	unsigned checked = 0, bl_hits = 0, fails = 0;
	while (oracle_next(file, nullptr, &test) > 0) {
		if (!test.layer)
			continue;
		oracle_image image;
		observation expected, actual;
		if (!oracle_initial(&test, &image) || !oracle_observe(&image, &expected))
			continue;
		bool used_bl = false;
		bool ok = observe_open_jit(&image, &actual, &used_bl);
		if (used_bl)
			++bl_hits;
		if (!ok || memcmp(&expected, &actual, sizeof(expected))) {
			if (fails < 20) {
				fprintf(stderr, "BASELINE MISMATCH %s (used_bl=%d ok=%d):\n", test.name, used_bl, ok);
				oracle_compare(test.name, &expected, &actual);
			}
			++fails;
		}
		++checked;
	}
	fclose(file);
	printf("Baseline corpus check: %u checked, %u baseline-compiled, %u mismatches\n",
			checked, bl_hits, fails);
	C64_CHECK(bl_hits > 0 && fails == 0);
}

void c64_test_cpu(void) {
	budgets();
	pair_faults();
	atomics();
	threaded_word_cas();
	system_and_cache();
	classifier();
	snapshots();
	corpus();
	baseline_corpus_parity();
	c64_test_begin("guest FP preserves host rounding mode and exceptions");
	fenv_t env;
	fegetenv(&env);
	fesetround(FE_DOWNWARD);
	feclearexcept(FE_ALL_EXCEPT);
	feraiseexcept(FE_INEXACT);
	c64_guest_context c = {0};
	C64_CHECK(c64_fp_arithmetic(&c, C64_H_FDIV, 8, UINT64_C(0x3ff0000000000000), 0, 0) ==
				UINT64_C(0x7ff0000000000000));
	C64_CHECK(c.fpsr == 2 && fegetround() == FE_DOWNWARD && fetestexcept(FE_ALL_EXCEPT) == FE_INEXACT);
	fesetenv(&env);

	c64_test_begin("FP across-lanes and pairwise min/max reductions (FMINV/FMAXV/FMINP/FMAXP)");
	{
		c64_helper h;
		C64_CHECK(!c64_helper_classify(0x7eb0d800u, &h)); /* invalid */
		C64_CHECK(!c64_helper_classify(0x6e70f800u, &h)); /* invalid .2d fmaxv */
		C64_CHECK(!c64_helper_classify(0x6e30d800u, &h)); /* invalid */
		C64_CHECK(!c64_helper_classify(0x6e30e800u, &h)); /* invalid */

		const uint32_t prog[] = {
			0x6eb0f8e0u, /* fminv s0, v7.4s */
			0x6e30f8e1u, /* fmaxv s1, v7.4s */
			0x6eb0c8e2u, /* fminnmv s2, v7.4s */
			0x6e30c8e3u, /* fmaxnmv s3, v7.4s */
			0x7eb0f8e4u, /* fminp s4, v7.2s */
			0x7e30f8e5u, /* fmaxp s5, v7.2s */
			0x6ea6f4e6u, /* fminp v6.4s, v7.4s, v6.4s */
			0x6e26f4e8u, /* fmaxp v8.4s, v7.4s, v6.4s */
			0xd4000001u, /* svc #0 */
		};
		c64_engine *e = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
		C64_REQUIRE(e);
		e->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		/* v7.4s = [-2.0f, 3.5f, 1.0f, -0.5f], v6.4s = [4.0f, 2.0f, -5.0f, 0.25f] */
		e->context.v[7] = (c64_vector128){UINT64_C(0x40600000c0000000), UINT64_C(0xbf0000003f800000)};
		e->context.v[6] = (c64_vector128){UINT64_C(0x4000000040800000), UINT64_C(0x3e800000c0a00000)};
		c64_report_view v = c64_engine_run(e, (c64_budget){true, C64_COUNT(prog)});
		C64_CHECK(v.kind == C64_EXIT_SYSCALL);
		C64_CHECK(e->context.v[0].lo == 0xc0000000u && e->context.v[0].hi == 0); /* -2.0f */
		C64_CHECK(e->context.v[1].lo == 0x40600000u && e->context.v[1].hi == 0); /* 3.5f */
		C64_CHECK(e->context.v[2].lo == 0xc0000000u && e->context.v[2].hi == 0); /* -2.0f */
		C64_CHECK(e->context.v[3].lo == 0x40600000u && e->context.v[3].hi == 0); /* 3.5f */
		C64_CHECK(e->context.v[4].lo == 0xc0000000u && e->context.v[4].hi == 0); /* min(-2.0f, 3.5f) */
		C64_CHECK(e->context.v[5].lo == 0x40600000u && e->context.v[5].hi == 0); /* max(-2.0f, 3.5f) */
		/* v6 = fminp(v7, v6_orig) = [-2.0f, -0.5f, 2.0f, -5.0f] */
		C64_CHECK(e->context.v[6].lo == UINT64_C(0xbf000000c0000000));
		C64_CHECK(e->context.v[6].hi == UINT64_C(0xc0a0000040000000));
		/* v8 = fmaxp(v7, v6_new) = [3.5f, 1.0f, -0.5f, 2.0f] */
		C64_CHECK(e->context.v[8].lo == UINT64_C(0x3f80000040600000));
		C64_CHECK(e->context.v[8].hi == UINT64_C(0x40000000bf000000));
		c64_engine_destroy(e);
	}
	{
		c64_test_begin("advertised AT_HWCAP/AT_HWCAP2 ISA parity guard");
		/* Representative encodings covering every advertised extension and every
			previously-missing EL0 family (scalar ASIMD, BASE uxtx/ldtr, MOPS N/T,
			SVE FP16/BF16/pred/trig, SVE2 widening/narrowing/complex/indexed/FP). */
		static const uint32_t words[] = {
			0x0b226461u, /* add w1, w3, w2, uxtx #1 */
			0xf8401861u, /* ldtr x1, [x3, #1] */
			0xf8001862u, /* sttr x2, [x3, #1] */
			0x7e7f2fdeu, /* uqsub h30, h30, h31 */
			0x5e214820u, /* sqxtn b0, h1 */
			0x7f189420u, /* uqshrn b0, h1, #8 */
			0x5e62b420u, /* sqdmulh h0, h1, h2 */
			0x5ee24420u, /* sshl d0, d1, d2 */
			0x6e605820u, /* rbit v0.16b, v1.16b */
			0x6e229c20u, /* pmul v0.16b, v1.16b, v2.16b */
			0x5e62d020u, /* sqdmull s0, h1, h2 */
			0x5e62dc20u, /* fmulx s0, s1, s2 */
			0x5ee1f820u, /* frecpx s0, s1 */
			0x7e616820u, /* fcvtxn s0, d1 */
			0x4ea1c820u, /* urecpe v0.4s, v1.4s */
			0x6e21e820u, /* frint32z v0.4s, v1.4s */
			0x4e030c20u, /* dup v0.16b, w1 (non-pow2 imm5) */
			0x19c21461u, /* setpt [x1]!, x3!, x2 */
			0x1d025461u, /* cpypwtwn [x1]!, [x2]!, x3! */
			0x25a10810u, /* whilehi p0.s, w0, w1 */
			0x24a10400u, /* cmphs p0.s, p1/z, z0.s, #4 */
			0x25e12010u, /* ctermne x0, x1 */
			0x04e2a820u, /* adr z0.d, [z1.d, z2.d, lsl #2] */
			0x04a0b820u, /* fexpa z0.s, z1.s */
			0x64e24820u, /* bfmlalb z0.s, z1.h, z2.h[1] */
			0x65938020u, /* ftmad z0.s, z0.s, z1.s, #3 */
			0x65402461u, /* faddv h1, p1, z3.h */
			0x64690061u, /* fmla z1.h, z3.h, z1.h[5] */
			0x655aa461u, /* fcvtzs z1.h, p1/m, z3.h */
			0x650aa461u, /* fcvtx z1.s, p1/m, z3.d */
			0x651ca461u, /* flogb z1.s, p1/m, z3.s */
			0x64a94861u, /* fmlalb z1.s, z3.h, z1.h[3] */
			0x04468521u, /* sqshl z1.s, p1/m, z1.s, #9 */
			0x449c8441u, /* suqadd z1.s, p1/m, z1.s, z2.s */
			0x45a26061u, /* addhnb z1.h, z3.s, z2.s */
			0x45692861u, /* sqrshrnb z1.s, z3.d, #23 */
			0x4549a061u, /* sshllb z1.d, z3.s, #9 */
			0x4580dc41u, /* cadd z1.s, z1.s, z2.s, #270 */
			0x44821461u, /* cdot z1.s, z3.b, z2.b, #90 */
			0x44ba7c61u, /* sqrdcmlah z1.h, z3.h, z2.h[3], #270 */
			0x44ba2861u, /* sqdmlalb z1.s, z3.h, z2.h[7] */
			0x4480a461u, /* urecpe z1.s, p1/m, z3.s */
		};
		const c64_guest_profile p = c64_profile_default();
		for (size_t i = 0; i < C64_COUNT(words); ++i) {
			c64_decoded d;
			c64_helper h;
			bool ok = c64_decode((c64_guest_pc){0x1000}, words[i], &p, &d) == C64_DECODED ||
					c64_helper_classify(words[i], &h);
			C64_CHECK(ok);
		}
	}
	{
		c64_test_begin("ISA audit regressions: FP16 FCMA, SVE-FP16, SVE2 narrow/carry/ldnt1, over-broad masks");
		/* Reject previously over-broad unallocated encodings. */
		const uint32_t bad[] = {
			0x2f821061u, /* unallocated FCMLA_ELEM Q=0 size=10 */
			0x0fc2e061u, /* unallocated SDOT_ELEM size=11 */
			0x04e28061u, /* unallocated SVE wide ASR size=11 */
			0x45684061u, /* unallocated SVE2 SQXTNB tsize=101 */
			0x4562ec42u, /* unimplemented SVE_AES2 previously swallowed by SSRA/SRI */
		};
		const c64_guest_profile prof = c64_profile_default();
		for (size_t i = 0; i < C64_COUNT(bad); ++i) {
			c64_decoded d;
			c64_helper h;
			C64_CHECK(c64_decode((c64_guest_pc){0x1000}, bad[i], &prof, &d) != C64_DECODED);
			C64_CHECK(!c64_helper_classify(bad[i], &h));
		}
		/* Execute key newly fixed instructions and verify bit-exact outputs. */
		const uint32_t prog[] = {
			0x2e42e461u, /* 0: fcadd v1.4h, v3.4h, v2.4h, #90 */
			0x2f421061u, /* 1: fcmla v1.4h, v3.4h, v2.h[0], #0 */
			0x0551c021u, /* 2: fcpy z1.h, p1/m, #2.125 */
			0x65498441u, /* 3: fscale z1.h, p1/m, z1.h, z2.h */
			0x0460b861u, /* 4: fexpa z1.h, z3.h */
			0x65518041u, /* 5: ftmad z1.h, z1.h, z2.h, #1 */
			0x65420c61u, /* 6: ftsmul z1.h, z3.h, z2.h */
			0x0462b061u, /* 7: ftssel z1.h, z3.h, z2.h */
			0x05702061u, /* 8: dup z1.q, z3.q[1] */
			0x05302061u, /* 9: dup z1.q, z3.q[0] */
			0x85c10461u, /* 10: prfb pldl1strm, p1, [x3, #1, mul vl] */
			0x45426061u, /* 11: sqdmullb z1.h, z3.b, z2.b */
			0x45604061u, /* 12: sqxtnb z1.s, z3.d */
			0x4542d061u, /* 13: adclb z1.d, z3.d, z2.d */
			0xe5022461u, /* 14: stnt1w {z1.d}, p1, [z3.d, x2] */
			0xc502c464u, /* 15: ldnt1w {z4.d}, p1/z, [z3.d, x2] */
		};
		c64_engine *e = machine(prog, C64_COUNT(prog));
		C64_REQUIRE(e != nullptr);
		e->exec.sve_p[1] = 0xffffu;
		/* 0: FCADD .4h #90: (1.0 + 2.0i) + i*(3.0 + 4.0i) = (-3.0, 5.0) */
		e->context.v[3] = (c64_vector128){0x40003c00u, 0}; /* (1.0, 2.0) */
		e->context.v[2] = (c64_vector128){0x44004200u, 0}; /* (3.0, 4.0) */
		C64_CHECK(at(e, 0).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffffffu) == 0x4500c200u); /* (-3.0, 5.0) */
		/* 1: FCMLA .4h elem #0: acc(1.0, 2.0) + 1.0*(3.0, 4.0) = (4.0, 6.0) */
		e->context.v[1] = (c64_vector128){0x40003c00u, 0};
		e->context.v[3] = (c64_vector128){0x3c003c00u, 0};
		e->context.v[2] = (c64_vector128){0x44004200u, 0};
		C64_CHECK(at(e, 1).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffffffu) == 0x46004400u); /* (4.0, 6.0) */
		/* 2: FCPY z1.h, p1/m, #2.125 (0x4040) */
		e->context.v[1] = (c64_vector128){0, 0};
		C64_CHECK(at(e, 2).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0x4040u);
		/* 3: FSCALE z1.h: 1.5 (0x3e00) * 2^2 = 6.0 (0x4600) */
		e->context.v[1] = (c64_vector128){0x3e00u, 0};
		e->context.v[2] = (c64_vector128){2u, 0};
		C64_CHECK(at(e, 3).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0x4600u);
		/* 4: FEXPA z1.h: exp=15, idx=1 -> (15<<10)|0x016 = 0x3c16 */
		e->context.v[3] = (c64_vector128){(15u << 5) | 1u, 0};
		C64_CHECK(at(e, 4).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0x3c16u);
		/* 5..7: FTMAD / FTSMUL / FTSSEL .h */
		e->context.v[1] = (c64_vector128){0x3c00u, 0};
		e->context.v[2] = (c64_vector128){0x3c00u, 0}; /* +1.0 -> sin coeff[1] = 0xb155 */
		C64_CHECK(at(e, 5).kind == C64_EXIT_BLOCK);
		e->context.v[3] = (c64_vector128){0x4000u, 0}; /* 2.0 -> 2*2 = 4.0 (0x4400) */
		e->context.v[2] = (c64_vector128){1u, 0};      /* odd -> negate -> -4.0 (0xc400) */
		C64_CHECK(at(e, 6).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0xc400u);
		e->context.v[2] = (c64_vector128){3u, 0};      /* bit0=1 (1.0), bit1=1 (neg) -> -1.0 (0xbc00) */
		C64_CHECK(at(e, 7).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0xbc00u);
		/* 8..9: DUP z1.q, z3.q[1] (zero at VL=128) & z3.q[0] (copy) */
		e->context.v[3] = (c64_vector128){UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
		C64_CHECK(at(e, 8).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.v[1].lo == 0 && e->context.v[1].hi == 0);
		C64_CHECK(at(e, 9).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.v[1].lo == e->context.v[3].lo && e->context.v[1].hi == e->context.v[3].hi);
		/* 10: PRFB on unmapped address 0 -> clean NOP */
		e->context.x[3] = 0;
		C64_CHECK(at(e, 10).kind == C64_EXIT_BLOCK);
		/* 11: SQDMULLB z1.h, z3.b, z2.b: (-128)*(-128)*2 saturates to 0x7fff */
		e->context.v[3] = (c64_vector128){0x0080u, 0};
		e->context.v[2] = (c64_vector128){0x0080u, 0};
		C64_CHECK(at(e, 11).kind == C64_EXIT_BLOCK);
		C64_CHECK((e->context.v[1].lo & 0xffffu) == 0x7fffu);
		/* 12: SQXTNB z1.s, z3.d: INT64_MAX -> INT32_MAX, INT64_MIN -> INT32_MIN */
		e->context.v[3] = (c64_vector128){(uint64_t)INT64_MAX, (uint64_t)INT64_MIN};
		C64_CHECK(at(e, 12).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.v[1].lo == 0x7fffffffu && e->context.v[1].hi == 0x80000000u);
		/* 13: ADCLB z1.d, z3.d, z2.d: UINT64_MAX + 5 + carry(1) -> sum=5, cout=1 */
		e->context.v[1] = (c64_vector128){UINT64_MAX, 0};
		e->context.v[3] = (c64_vector128){5u, 0};
		e->context.v[2] = (c64_vector128){0u, 1u};
		C64_CHECK(at(e, 13).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.v[1].lo == 5u && e->context.v[1].hi == 1u);
		/* 14..15: SVE2 STNT1W / LDNT1W vector+scalar round-trip */
		e->context.v[1] = (c64_vector128){UINT64_C(0xdeadbeef), UINT64_C(0xcafebabe)};
		e->context.v[3] = (c64_vector128){0x2100u, 0x2120u};
		e->context.x[2] = 0x10u;
		C64_CHECK(at(e, 14).kind == C64_EXIT_BLOCK);
		e->context.v[4] = (c64_vector128){0, 0};
		C64_CHECK(at(e, 15).kind == C64_EXIT_BLOCK);
		C64_CHECK(e->context.v[4].lo == UINT64_C(0xdeadbeef) &&
				e->context.v[4].hi == UINT64_C(0xcafebabe));
		c64_engine_destroy(e);
	}
}

int c64_check_isa_words(void) {
	const c64_guest_profile p = c64_profile_default();
	unsigned word;
	int missing = 0;
	while (scanf("%x", &word) == 1) {
		c64_decoded d;
		c64_helper h;
		int ok = (c64_decode((c64_guest_pc){0x1000}, (uint32_t)word, &p, &d) == C64_DECODED) ||
				c64_helper_classify((uint32_t)word, &h);
		printf("%08x %d\n", word, ok);
		if (!ok)
			++missing;
	}
	return missing ? 1 : 0;
}

/* Deep per-word ISA audit: verifies full lift (decode/classify + helper_verify
	+ scalar IR verify) AND sandboxed execution of helpers to catch hidden
	C64_EXIT_UNSUPPORTED paths inside exec/ handlers. */
int c64_audit_isa_words(void) {
	c64_guest_profile profile = c64_profile_default();
	profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_engine *e = nullptr;
	if (c64_engine_create(&profile, &e) != C64_OK)
		return 2;
	if (c64_vm_map(e->vm, (c64_guest_range){{0x1000}, {4096}}, 7) != C64_OK ||
		c64_vm_map(e->vm, (c64_guest_range){{0x10000}, {65536}}, 3) != C64_OK) {
		c64_engine_destroy(e);
		return 2;
	}
	unsigned raw = 0;
	int issues = 0;
	while (scanf("%x", &raw) == 1) {
		uint32_t word = (uint32_t)raw;
		uint8_t bytes[8192];
		c64_arena arena = {.base = bytes, .capacity = sizeof(bytes)};
		c64_translation t;
		c64_status st = c64_lift_word((c64_guest_pc){0x1000}, word, &profile, &arena, &t);
		if (st != C64_OK) {
			c64_decoded d;
			c64_helper h;
			c64_decode_status ds = c64_trace_decode((c64_guest_pc){0x1000}, word, &profile, &d);
			bool hc = c64_helper_classify(word, &h);
			if (ds == C64_DECODE_UNSUPPORTED_FEATURE)
				printf("%08x FEATURE_REJECT %s\n", word, d.info ? d.info->name : "-");
			else if (ds == C64_DECODED)
				printf("%08x LIFT_FAIL %s\n", word, d.info ? d.info->name : "-");
			else if (hc && !c64_helper_verify(&h))
				printf("%08x VERIFY_FAIL %s\n", word, c64_helper_name(h.id));
			else if (hc)
				printf("%08x LIFT_HELPER_FAIL %s\n", word, c64_helper_name(h.id));
			else
				printf("%08x UNDECODED -\n", word);
			++issues;
			continue;
		}
		if (!t.is_helper) {
			const c64_opcode_info *info = c64_opcode_metadata(t.ir.origins[0].opcode);
			const char *opname = info ? info->name : "?";
			if (c64_ir_verify(&t.ir) != C64_VERIFY_OK) {
				printf("%08x IR_INVALID %s\n", word, opname);
				++issues;
			} else {
				printf("%08x OK_SCALAR %s\n", word, opname);
			}
			continue;
		}
		memset(&e->context, 0, sizeof(e->context));
		e->context.pc.value = 0x1000;
		e->context.sp = 0x18000;
		unsigned rn_bits = (word >> 5) & 31u;
		if (t.helper.id == C64_H_MOPS_CPY || t.helper.id == C64_H_MOPS_SET) {
			if (t.helper.rd < 31u)
				e->context.x[t.helper.rd] = 0x18000;
			if (t.helper.rm < 31u)
				e->context.x[t.helper.rm] = 0x18100;
			if (t.helper.rn < 31u)
				e->context.x[t.helper.rn] = 16;
		} else {
			if (t.helper.rn < 31u)
				e->context.x[t.helper.rn] = 0x18000;
			if (rn_bits < 31u)
				e->context.x[rn_bits] = 0x18000;
		}
		for (unsigned i = 0; i < 16u; ++i)
			e->exec.sve_p[i] = 0xffffu;
		e->exec.sve_ffr = 0xffffu;
		e->exec.reservation.address = &e->context.exclusive_address;
		e->exec.reservation.size = 0;
		c64_fault fault = {0};
		c64_exit_kind kind = c64_helper_execute_verified(&e->exec, &t.helper, &fault);
		const char *hname = c64_helper_name(t.helper.id);
		if (kind == C64_EXIT_UNSUPPORTED) {
			printf("%08x EXEC_UNSUPPORTED %s\n", word, hname);
			++issues;
		} else if (kind == C64_EXIT_INTERNAL) {
			printf("%08x EXEC_INTERNAL %s\n", word, hname);
			++issues;
		} else {
			printf("%08x OK_HELPER %s %u\n", word, hname, (unsigned)kind);
		}
	}
	c64_engine_destroy(e);
	return issues ? 1 : 0;
}
