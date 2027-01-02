#include "compile/frontend/aarch64/lift.h"
#include "runtime/interpreter/interpreter.h"
#include "test.h"
#include "runtime/jit/jit.h"
#include "compile/backend/rv64/emitter.h"
#include "core/base/endian.h"
#include <stdio.h>
#include <stdlib.h>
#include "core/host/linux/host.h"
#include <string.h>

typedef struct {
	c64_native_frame frame;
	c64_engine *engine;
	alignas(16) uint8_t stack[2048];
} model_space;

static bool inside(uint64_t addr, unsigned size, const void *base, size_t n) {
	return size <= n && addr - (uintptr_t)base <= n - size;
}
static bool model_memory(void *opaque, uint64_t addr, unsigned size, bool write, uint64_t *value) {
	model_space *s = opaque;
	c64_engine *e = s->engine;
#if UINTPTR_MAX < UINT64_MAX
	if (!write && size == 8) {
		if (addr == (uintptr_t)&s->frame.ctx) {
			*value = (uintptr_t)s->frame.ctx;
			return true;
		}
		if (addr == (uintptr_t)&s->frame.vm) {
			*value = (uintptr_t)s->frame.vm;
			return true;
		}
		if (addr == (uintptr_t)&s->frame.slow) {
			uintptr_t helper;
			memcpy(&helper, &s->frame.slow, sizeof(helper));
			*value = helper;
			return true;
		}
		if (addr == (uintptr_t)&e->vm->monitor) {
			*value = (uintptr_t)e->vm->monitor;
			return true;
		}
		for (unsigned i = 0; i < 64; ++i)
			if (addr == (uintptr_t)&e->vm->tlb[i].page) {
				*value = (uintptr_t)e->vm->tlb[i].page;
				return true;
			}
	}
#endif
	bool allowed = inside(addr, size, s->stack, sizeof(s->stack)) ||
					inside(addr, size, &s->frame, sizeof(s->frame)) ||
					inside(addr, size, &e->context, sizeof(e->context)) ||
					inside(addr, size, &e->reservation, sizeof(e->reservation)) ||
					inside(addr, size, e->vm, sizeof(*e->vm));
	for (size_t i = 0; !allowed && i < e->vm->count; ++i)
		allowed = inside(addr, size, e->vm->pages[i],
						e->vm->pages[i]->shared_host ? sizeof(c64_page) : C64_PAGE_FULL_SIZE);
	if (!allowed)
		return false;
	uint8_t bytes[8] = {0};
	if (write) {
		c64_store_le64(bytes, *value);
		memcpy((void *)(uintptr_t)addr, bytes, size);
	} else {
		memcpy(bytes, (const void *)(uintptr_t)addr, size);
		*value = c64_load_le64(bytes);
	}
	return true;
}
static bool model_run(c64_engine *e, const c64_artifact *a, uint64_t budget, uint64_t *result) {
	model_space s = {.engine = e,
					.frame = {.ctx = &e->context, .vm = e->vm, .slow = c64_native_memory}};
	rv_model m = {.opaque = &s, .memory = model_memory, .pc = 0x10000};
	const uint64_t caller = 0x1000;
	for (unsigned i = 1; i < 32; ++i)
		m.x[i] = UINT64_C(0xa5a5000000000000) + i;
	m.x[R_SP] = (uintptr_t)(s.stack + sizeof(s.stack));
	m.x[R_RA] = caller;
	m.x[R_A0] = (uintptr_t)&s.frame;
	m.x[R_A1] = budget;
	uint64_t initial[32];
	uintptr_t helper;
	static_assert(sizeof(helper) == sizeof(s.frame.slow));
	memcpy(&helper, &s.frame.slow, sizeof(helper));
	memcpy(initial, m.x, sizeof(initial));
	uint32_t words[C64_CODE_WORDS];
	memcpy(words, a->words, 4 * a->word_count);
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		const c64_reloc *r = &a->relocs[i];
		if (!c64_relocate_word(words[r->offset / 4], r, &words[r->offset / 4]))
			return false;
	}
	for (unsigned steps = 0; steps < 20000 && m.pc != caller; ++steps) {
		if (m.pc == (helper & ~UINT64_C(1))) {
			if (m.x[R_A0] != (uintptr_t)&s.frame || (m.x[R_SP] & 15))
				return false;
			uint64_t v = c64_native_memory(&s.frame, m.x[R_A1], m.x[R_A2], m.x[R_A3]);
			m.pc = m.x[R_RA];
			for (unsigned i = R_A0; i <= R_A7; ++i)
				m.x[i] = UINT64_MAX;
			m.x[R_A0] = v;
			m.x[R_T0] = m.x[R_T1] = m.x[R_T2] = m.x[R_T3] = m.x[R_T4] = m.x[R_T5] = m.x[R_T6] =
				UINT64_MAX;
			continue;
		}
		uint64_t offset = m.pc - 0x10000;
		if (offset % 4 || offset / 4 >= a->word_count || !rv_model_step(&m, words[offset / 4]))
			return false;
	}
	if (m.pc != caller || m.x[R_SP] != initial[R_SP] || m.x[8] != initial[8] || m.x[9] != initial[9])
		return false;
	for (unsigned i = 18; i <= 27; ++i)
		if (m.x[i] != initial[i])
			return false;
	*result = m.x[R_A0];
	return true;
}

static void formats(void) {
	c64_test_begin("RV64GC integer, floating point, branch, memory and fence instruction formats");
	C64_CHECK(rv_r(RV_OP, 10, 0, 11, 12, 0) == 0x00c58533);
	C64_CHECK(rv_i(RV_LOAD, 10, 3, 11, -8) == 0xff85b503);
	C64_CHECK(rv_s(RV_STORE, 3, 11, 10, -8) == 0xfea5bc23);
	C64_CHECK(rv_r(RV_FP, 10, 0, 11, 12, 1) == 0x02c58553); /* fadd.d fa0,fa1,fa2,rne */
	C64_CHECK(rv_r4(RV_MADD, 10, 0, 11, 12, 13, 1) == 0x6ac58543);
	C64_CHECK(rv_i(RV_FLOAD, 10, 3, 11, 0) == 0x0005b507);
	C64_CHECK(rv_s(RV_FSTORE, 2, 11, 10, 0) == 0x00a5a027);
	C64_CHECK(rv_fence(3, 3) == 0x0330000f && rv_fence_tso() == 0x8330000f);
	C64_CHECK(rv_u(RV_AUIPC, 4, 0xfffff) == 0xfffff217);
	int deltas[] = {-1048576, -4096, -2048, -2, 0, 2, 2046, 4094, 1048574};
	for (unsigned i = 0; i < C64_COUNT(deltas); ++i) {
		int n = deltas[i];
		rv_decoded d;
		C64_CHECK(rv_decode(rv_j(1, n), &d) && d.imm == n && d.rd == 1);
		if (n >= -4096 && n <= 4094)
			C64_CHECK(rv_decode(rv_b(5, 6, 7, n), &d) && d.imm == n && d.f3 == 5 && d.rs1 == 6 &&
						d.rs2 == 7);
		else
			C64_CHECK(!rv_b(5, 6, 7, n));
	}
	C64_CHECK(!rv_j(32, 0) && !rv_j(0, 1) && !rv_j(1, 1048576) && !rv_b(2, 0, 0, 0));
	C64_CHECK(!rv_i(RV_LOAD, 0, 3, 32, 0) && !rv_i(RV_IMM, 1, 0, 0, 2048) &&
				!rv_s(RV_STORE, 3, 1, 0, -2049));
	const uint32_t other[] = {0x60051513, 0x20b52533, 0x48b51533, 0x0eb55533, 0x02000057, 0xffffffff};
	for (unsigned i = 0; i < C64_COUNT(other); ++i)
		C64_CHECK(!rv_decode(other[i], nullptr));
	const uint32_t fp[] = {0x02c58553, 0x6ac58543, 0x0005b507, 0x00a5a027, 0x58008053, 0xc200f053};
	for (unsigned i = 0; i < C64_COUNT(fp); ++i)
		C64_CHECK(rv_decode(fp[i], nullptr));
}

static void compressed(void) {
	c64_test_begin("all RV64 compressed instruction forms against assembled halfwords");
	/* The columns use the assembler's destination/store register, base or
		second operand, and immediate. Rows follow the architectural quadrants. */
	static const struct {
		unsigned r, s;
		int imm;
		uint16_t half;
	} forms[] = {
		{10, 0, 1020, 0x1fe8}, {10, 11, 248, 0x3de8}, {10, 11, 124, 0x5de8}, {10, 11, 248, 0x7de8},
		{10, 11, 248, 0xbde8}, {10, 11, 124, 0xdde8}, {10, 11, 248, 0xfde8}, {0, 0, 0, 0x0001},
		{10, 0, -32, 0x1501},  {10, 0, 31, 0x257d},   {10, 0, -13, 0x554d},  {2, 0, -512, 0x7101},
		{10, 0, -1, 0x757d},   {10, 0, 63, 0x917d},   {10, 0, 37, 0x9515},   {10, 0, -20, 0x9931},
		{10, 11, 0, 0x8d0d},   {10, 11, 0, 0x8d2d},   {10, 11, 0, 0x8d4d},   {10, 11, 0, 0x8d6d},
		{10, 11, 0, 0x9d0d},   {10, 11, 0, 0x9d2d},   {0, 0, -70, 0xbf6d},   {10, 0, 142, 0xc559},
		{10, 0, -106, 0xf959}, {10, 0, 63, 0x157e},   {10, 0, 504, 0x357e},  {10, 0, 252, 0x557e},
		{10, 0, 504, 0x757e},  {10, 0, 0, 0x8502},    {10, 11, 0, 0x852e},   {0, 0, 0, 0x9002},
		{10, 0, 0, 0x9502},    {10, 11, 0, 0x952e},   {10, 0, 504, 0xbfaa},  {10, 0, 252, 0xdfaa},
		{10, 0, 504, 0xffaa}};
	static_assert(C64_COUNT(forms) == RV_C_SDSP + 1);
	for (unsigned i = 0; i < C64_COUNT(forms); ++i) {
		C64_CHECK(rv_compressed((rv_c_op)i, forms[i].r, forms[i].s, forms[i].imm) == forms[i].half);
		uint32_t word;
		rv_decoded d;
		C64_REQUIRE(rv_expand_compressed(forms[i].half, &word) && rv_decode(word, &d));
		if (i <= RV_C_SD || (i >= RV_C_J && i <= RV_C_BNEZ) || (i >= RV_C_FLDSP && i <= RV_C_LDSP) ||
			i >= RV_C_FSDSP)
			C64_CHECK(d.imm == forms[i].imm);
	}
	C64_CHECK(!rv_compressed(RV_C_ADDI4SPN, 8, 0, 0) && !rv_compressed(RV_C_J, 0, 0, 2048));
	uint32_t word;
	C64_CHECK(!rv_expand_compressed(0, &word) && !rv_expand_compressed(0x8002, &word));
	rv_model m = {.pc = 4096};
	m.x[10] = 0x8000;
	C64_CHECK(rv_model_step(&m, 0x9502) && m.pc == 0x8000 && m.x[1] == 4098);
	C64_CHECK(rv_model_step(&m, 0xbf6d) && m.pc == 0x8000 - 70);
}
static void floating_encodings(void) {
	c64_test_begin("F/D, atomic, CSR and instruction-fence encodings against GNU as");
	static const struct {
		rv_fp_family op;
		unsigned fmt, f3, b;
		uint32_t word;
	} cases[] = {{RV_FADD, 0, 1, 12, 0x00c59553},         {RV_FSUB, 1, 0, 12, 0x0ac58553},
				{RV_FMUL, 1, 2, 12, 0x12c5a553},         {RV_FDIV, 0, 3, 12, 0x18c5b553},
				{RV_FSQRT, 1, 4, 0, 0x5a05c553},         {RV_FSGNJ, 1, 2, 12, 0x22c5a553},
				{RV_FMINMAX, 0, 1, 12, 0x28c59553},      {RV_FCVT_FLOAT, 1, 0, 0, 0x42058553},
				{RV_FCOMPARE, 1, 2, 12, 0xa2c5a553},     {RV_FCVT_TO_INT, 1, 1, 3, 0xc2359553},
				{RV_FCVT_FROM_INT, 0, 4, 1, 0xd015c553}, {RV_FMOVE_TO_INT, 1, 0, 0, 0xe2058553},
				{RV_FMOVE_TO_INT, 0, 1, 0, 0xe0059553},  {RV_FMOVE_FROM_INT, 1, 0, 0, 0xf2058553}};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		C64_CHECK(rv_float(cases[i].op, cases[i].fmt, cases[i].f3, 10, 11, cases[i].b) ==
					cases[i].word);
		C64_CHECK(rv_decode(cases[i].word, nullptr));
	}
	C64_CHECK(rv_atomic(10, 3, 11, 0, 2, true, false) == 0x1405b52f);
	C64_CHECK(rv_atomic(10, 2, 11, 12, 3, false, true) == 0x1ac5a52f);
	C64_CHECK(rv_csr(10, 1, 11, 3) == 0x00359573 && rv_fence_i() == 0x100f);
	C64_CHECK(!rv_float(RV_FSQRT, 1, 7, 0, 0, 3) && !rv_float(RV_FSUB, 0, 5, 1, 2, 3));
	C64_CHECK(!rv_atomic(1, 2, 3, 1, 2, false, false) && !rv_r4(RV_MSUB, 0, 6, 0, 1, 2, 1));
}

static void materialization(void) {
	c64_test_begin("RV64 immediate materialization agrees with the independent integer model");
	uint64_t edges[] = {0, 1, 2047, 2048, 4095, UINT64_MAX, UINT64_MAX - 2048, UINT32_MAX,
						INT32_MAX, UINT64_C(0xffffffff80000000), UINT64_C(0x8000000000000000), INT64_MAX};
	uint64_t seed = 1;
	for (unsigned i = 0; i < 1024; ++i) {
		seed = seed * UINT64_C(6364136223846793005) + 1;
		uint64_t v = i < C64_COUNT(edges) ? edges[i] : seed;
		c64_artifact a = {0};
		rv_emitter e = {.art = &a};
		rv_li(&e, 5, v);
		rv_model model = {0};
		C64_REQUIRE(e.status == C64_OK && a.word_count <= 12);
		for (unsigned j = 0; j < a.word_count; ++j)
			C64_REQUIRE(rv_model_step(&model, a.words[j]));
		C64_CHECK(model.x[5] == v);
	}
}

static bool clone_jit(const c64_engine *ref, c64_engine **jit, c64_va_mode mode,
						c64_pretranslate_mode pretranslate, bool stats) {
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = C64_ENGINE_JIT;
	cfg.va_mode = mode;
	cfg.pretranslate = pretranslate;
	cfg.jit_stats = stats;
	return c64_engine_clone(ref, jit) == C64_OK && c64_engine_configure(*jit, &cfg) == C64_OK;
}

static void scalar_case(c64_engine *e, uint32_t word, bool tags[28], bool terms[7]) {
	c64_guest_pc pc = {0x1000};
	c64_decoded d;
	C64_REQUIRE(c64_jit_decode(pc, word, &e->profile, &d));
	e->context = (c64_guest_context){.pc = pc, .sp = 0x2420, .nzcv = 0x90000000};
	for (unsigned i = 0; i < 31; ++i)
		e->context.x[i] = UINT64_C(0xf13578569e3779b9) * (i + 1);
	for (unsigned i = 0; i < 32; ++i)
		e->context.v[i] = (c64_vector128){~(uint64_t)i, i};
	if (d.info->effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)) {
		*c64_base_reg(&e->context, d.rn.index) = 0x2420;
		if (d.rm.role == C64_REG_GPR)
			e->context.x[d.rm.index] = 0;
	}
	uint8_t bytes[4];
	c64_store_le32(bytes, word);
	C64_REQUIRE(c64_vm_write(e->vm, pc.value, bytes, 4, nullptr) == C64_OK);
	alignas(c64_ir_op) uint8_t buf[4096];
	c64_arena arena = {.base = buf, .capacity = sizeof(buf)};
	c64_ir ir;
	C64_REQUIRE(c64_lift(&d, &arena, &ir) == C64_OK);
	c64_artifact a = {.key = {.abi = C64_NATIVE_ABI,
								.pc = pc,
								.count = 1,
								.generation = 1,
								.mapping_epoch = 1,
								.exact = 1,
								.source = {word}}};
	C64_REQUIRE(c64_profile_identity(&e->profile, &a.key.profile) == C64_OK);
	C64_REQUIRE(rv_compile(&ir, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	c64_engine *copy;
	C64_REQUIRE(c64_engine_clone(e, &copy) == C64_OK);
	(void)c64_translate_page(copy->vm, 2); /* Exercise the generated in-page memory path. */
	c64_engine *native = nullptr;
	if (c64_native_available())
		C64_REQUIRE(clone_jit(e, &native, C64_VA_AUTO, C64_PRETRANSLATE_OFF, true));
	c64_report_view ref = c64_engine_step(e);
	uint64_t result = 0;
	bool ok = model_run(copy, &a, 1, &result);
	C64_CHECK(ok);
	if (ok) {
		c64_exit_kind kind = (c64_exit_kind)(result & 255);
		(void)c64_boundary(copy, kind, (result >> 8) & 255);
		C64_CHECK(kind == ref.kind && ((result >> 8) & 255) == ref.instructions);
		C64_CHECK(!memcmp(&e->context, &copy->context, sizeof(e->context)));
		C64_CHECK(!memcmp(e->vm->pages[1]->data, copy->vm->pages[1]->data, C64_PAGE_SIZE));
		C64_CHECK(e->vm->mutation == copy->vm->mutation);
		for (unsigned i = 0; i < ir.count; ++i)
			tags[ir.ops[i].tag] = true;
		terms[ir.term.tag] = true;
	}
	if (native) {
		c64_report_view v = c64_engine_step(native);
		C64_CHECK(v.kind == ref.kind && v.instructions == ref.instructions && v.encoding == word);
		C64_CHECK(!memcmp(&native->context, &e->context, sizeof(e->context)));
		C64_CHECK(!memcmp(c64_page_data(native->vm, native->vm->pages[1]), e->vm->pages[1]->data,
							C64_PAGE_SIZE));
		C64_CHECK(native->jit->stats.executed_blocks == 1 && !native->jit->stats.fallbacks);
		c64_engine_destroy(native);
	}
	c64_engine_destroy(copy);
}

static void inventory(void) {
	c64_guest_profile p = c64_profile_default();
	c64_engine *e;
	c64_test_begin("portable RV64 block model and calling convention");
	C64_REQUIRE(c64_engine_create(&p, &e) == C64_OK);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{0x1000}, {4096}}, 7) == C64_OK);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{0x2000}, {4096}}, 3) == C64_OK);
	bool tags[28] = {false}, terms[7] = {false};
	for (unsigned id = 1; id <= C64_OPCODE_COUNT; ++id) {
		c64_test_begin(c64_opcode_metadata((c64_opcode)id)->name);
		scalar_case(e, c64_scalar_fixture(id), tags, terms);
	}
	c64_test_begin("RV64 model executed every semantic operation and terminator");
	for (unsigned i = 1; i <= 27; ++i)
		C64_CHECK(tags[i]);
	for (unsigned i = 1; i <= 6; ++i)
		C64_CHECK(terms[i]);
	c64_engine_destroy(e);
}
static void predicates(void) {
	c64_test_begin("RV64 predicate truth table for all 16 conditions and NZCV masks");
	c64_artifact a = {0};
	c64_engine e = {0};
	c64_vm vm = {0};
	e.vm = &vm;
	model_space space = {.engine = &e};
	for (unsigned c = 0; c < 16; ++c) {
		a.word_count = 0;
		rv_emitter emit = {.art = &a};
		rv_predicate(&emit, (c64_condition)c);
		for (unsigned flags = 0; flags < 16; ++flags) {
			e.context.nzcv = flags << 28;
			rv_model m = {.memory = model_memory, .opaque = &space};
			m.x[R_CTX] = (uintptr_t)&e.context;
			for (uint32_t i = 0; i < a.word_count; ++i)
				C64_REQUIRE(rv_model_step(&m, a.words[i]));
			C64_CHECK(m.x[R_A5] == (unsigned)c64_condition_holds((c64_condition)c, e.context.nzcv));
		}
	}
}

static void flag_edges(void) {
	c64_test_begin("native NZCV carry, borrow and signed overflow at both operand widths");
	c64_engine engine = {0};
	c64_vm vm = {0};
	engine.vm = &vm;
	model_space space = {.engine = &engine};
	for (unsigned width = 32; width <= 64; width += 32) {
		uint64_t sign = UINT64_C(1) << (width - 1), mask = c64_low_mask(width);
		const struct {
			uint64_t a, b;
			bool subtract;
			unsigned flags;
		} cases[] = {{0, 0, false, 4},          {mask, 1, false, 6},  {sign - 1, 1, false, 9},
					{sign, sign, false, 7},    {0, 1, true, 8},      {sign, 1, true, 3},
					{sign - 1, mask, true, 9}, {mask, mask, true, 6}};
		for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
			c64_artifact a = {0};
			a.word_count = 0;
			rv_emitter emit = {.art = &a};
			c64_ir_op op = {.tag = C64_IR_FLAGS,
							.type = width == 32 ? C64_I32 : C64_I64,
							.mode = cases[i].subtract};
			rv_flags(&emit, &op, R_T0, R_T1, R_T2);
			rv_model m = {.memory = model_memory, .opaque = &space};
			m.x[R_CTX] = (uintptr_t)&engine.context;
			m.x[R_T0] = cases[i].a;
			m.x[R_T1] = cases[i].b;
			m.x[R_T2] = (cases[i].subtract ? cases[i].a - cases[i].b : cases[i].a + cases[i].b) & mask;
			for (uint32_t j = 0; j < a.word_count; ++j)
				C64_REQUIRE(rv_model_step(&m, a.words[j]));
			C64_CHECK(engine.context.nzcv == cases[i].flags << 28);
		}
	}
}

static void spill_across_call(void) {
	c64_test_begin("live SSA spills and callee-saved locations survive the cold memory call");
	c64_guest_profile profile = c64_profile_default();
	c64_engine *ref, *copy;
	C64_REQUIRE(c64_engine_create(&profile, &ref) == C64_OK);
	C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x2000}, {4096}}, 3) == C64_OK);
	uint8_t payload[] = {1, 2, 3, 4, 5, 6, 7, 8};
	C64_REQUIRE(c64_vm_write(ref->vm, 0x2001, payload, 8, nullptr) == C64_OK);
	ref->context.pc.value = 0x1000;
	for (unsigned i = 0; i < 31; ++i)
		ref->context.x[i] = i * 100u;
	ref->context.x[2] = 0x2001;
	C64_REQUIRE(c64_engine_clone(ref, &copy) == C64_OK);
	c64_ir u;
	c64_builder builder;
	alignas(c64_ir_op) uint8_t storage[8192];
	c64_arena arena = {.base = storage, .capacity = sizeof(storage)};
	C64_REQUIRE(c64_ir_begin(&builder, &u, &arena, ref->context.pc, 1, 64) == C64_OK);
	u.origins[0] = (c64_origin){u.entry, 0xf9400040, C64_OP_LDR};
	c64_value values[16];
	for (unsigned i = 0; i < 16; ++i)
		values[i] = c64_ir_emit(&builder,
								(c64_ir_op){.tag = C64_IR_IMPORT, .type = C64_I64, .reg = (uint8_t)i});
	c64_value addr =
		c64_ir_emit(&builder, (c64_ir_op){.tag = C64_IR_ADDRESS, .type = C64_ADDRESS, .a = values[2]});
	c64_value sum = c64_ir_emit(&builder, (c64_ir_op){.tag = C64_IR_LOAD,
														.type = C64_I64,
														.a = addr,
														.size = 8,
														.alignment = 1,
														.access = C64_ACCESS_READ});
	for (unsigned i = 0; i < 16; ++i)
		sum = c64_lift_binary(&builder, C64_IR_ADD, C64_I64, sum, values[i]);
	c64_ir_emit(&builder, (c64_ir_op){.tag = C64_IR_WRITE, .type = C64_I64, .reg = 0, .a = sum});
	C64_REQUIRE(c64_ir_end(&builder, (c64_terminator){.tag = C64_FALLTHROUGH, .next = {0x1004}}) ==
				C64_OK);
	c64_artifact a = {.key = {.abi = C64_NATIVE_ABI,
								.count = 1,
								.pc = u.entry,
								.mapping_epoch = 1,
								.generation = 1,
								.source = {0xf9400040}}};
	size_t emark = 0;
	rv_emitter *allocation = rv_emitter_alloc(&u, &a, &emark);
	C64_REQUIRE(allocation != nullptr);
	rv_allocate(allocation, &u);
	C64_REQUIRE(allocation->status == C64_OK && allocation->spills >= 8 &&
				allocation->frame_bytes % 16 == 0);
	rv_emitter_free(allocation, emark);
	C64_REQUIRE(rv_compile(&u, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	c64_report_view v = c64_interpret(ref, &u, &arena, (c64_budget){true, 1});
	uint64_t result;
	C64_CHECK(model_run(copy, &a, 1, &result) && result == 256 && v.kind == C64_EXIT_BLOCK);
	C64_CHECK(!memcmp(&ref->context, &copy->context, sizeof(ref->context)));
	c64_engine_destroy(ref);
	c64_engine_destroy(copy);
}

static c64_exit_kind compare_runs(c64_engine *ref, c64_engine *jit, uint64_t limit) {
	c64_budget budget = {true, limit};
	c64_report_view rr = c64_engine_run(ref, budget);
	c64_report_view jr = c64_engine_run(jit, budget);
	C64_CHECK(rr.kind == jr.kind && rr.pc.value == jr.pc.value);
	return rr.kind;
}

/* Three rounds of eight products, with both halves live during reduction.
	The loop uses x0..x19, two repeated masks and two isolated ADCs. */
static unsigned ntt_trace(uint32_t *w) {
	unsigned n = 0;
	for (unsigned round = 0; round < 3; ++round) {
		for (unsigned i = 0; i < 8; ++i)
			w[n++] = 0x9b087c00u + i * 0x10021u; /* mul xi, xi, x(8+i) */
		for (unsigned i = 0; i < 8; ++i)
			w[n++] = 0x8b100108u + i * 33u; /* add x(8+i), x(8+i), x16 */
		for (unsigned i = 0; i < (round == 2 ? 8u : 7u); ++i) {
			w[n++] = 0xd35efc11u + i * 32u; /* lsr x17, xi, #30 */
			w[n++] = 0x8b110108u + i * 33u; /* add x(8+i), x(8+i), x17 */
		}
		for (unsigned i = 0; i < (round == 2 ? 7u : 6u); ++i)
			w[n++] = (round == 1 ? 0x92407400u : 0x9240f400u) + i * 33u; /* and, 30 or 62 bits */
		for (unsigned i = 0; i < 4; ++i) {
			if (i < 3 || round < 2)
				w[n++] = 0xab080000u + i * 0x10021u; /* adds xi, xi, x(8+i) */
			if (i < 3) {
				w[n++] = 0x9a9f37f2u; /* cset x18, cs */
				w[n++] = 0x8b120084u + i * 33u; /* add x(4+i), x(4+i), x18 */
			} else if (round < 2)
				w[n++] = 0x9a0f00e7u; /* adc x7, x7, x15 */
			w[n++] = 0xcb040108u + i * 0x10021u; /* sub x(8+i), x(8+i), x(4+i) */
		}
	}
	w[n++] = 0xd1000673u; /* sub x19, x19, #1 */
	w[n] = 0xb5000013u | (((0u - n) & 0x7ffffu) << 5); /* cbnz x19, loop */
	return n + 1;
}

static void integer_pressure(void) {
	c64_test_begin("high-pressure integer loop reuses pinned GPRs without losing flags or fault state");
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI, .pc = {0x40000}, .mapping_epoch = 1, .generation = 1,
							.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_FAST_STORES | C64_DIRECT_VA |
									C64_GUARD | C64_SCALAR_ISA}};
	uint32_t *w = r.key.source;
	r.key.count = ntt_trace(w);
	C64_REQUIRE(r.key.count == 156);
	c64_artifact a = {0};
	c64_guest_pc next[2];
	unsigned count;
	C64_REQUIRE(c64_jit_compile(&r, &a, next, &count) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	unsigned reloads = 0, spills = 0;
	for (uint32_t i = 0; i < a.word_count; ++i) {
		uint32_t op = a.words[i] & 0xfff0707fu;
		reloads += op == 0xe2000053u; /* fmv.x.d */
		spills += op == 0xf2000053u; /* fmv.d.x */
	}
	/* Formerly 188 reloads and 90 spills in 794 words. */
	C64_CHECK(reloads <= 40 && spills <= 20 && a.word_count <= 600);
	if (!c64_native_available())
		return;
	w[r.key.count] = 0xd4000001u; /* svc #0 */
	for (unsigned pass = 0; pass < 7; ++pass) {
		/* Replace the second round's first CSET immediately after ADDS. */
		bool fault = pass == 4 || pass == 5, exact = pass == 1 || pass == 5;
		if (pass == 6) {
			w[88] = 0xf8008759u; /* str x25, [x26], #8 */
			w[151] = 0x8b1a0000u; /* add x0, x0, x26 keeps writeback live */
		} else if (fault)
			w[88] = 0xf9400292u; /* ldr x18, [x20] */
		else if (pass >= 2)
			w[88] = 0xb5000014u | ((r.key.count - 88) << 5); /* cbnz x20, svc */
		c64_engine *ref = c64_test_chain_program(0x40000, w, r.key.count + 1), *jit;
		C64_REQUIRE(ref);
		for (unsigned i = 0; i < 19; ++i)
			ref->context.x[i] = UINT64_C(0x9e3779b97f4a7c15) * (i + 1 + pass);
		ref->context.x[19] = 3;
		ref->context.x[20] = pass == 2 ? 0 : 0x50000;
		ref->context.x[25] = 0xd4000001u; /* Replace the next instruction with SVC. */
		ref->context.x[26] = 0x40000 + 89 * 4;
		c64_va_mode mode = exact ? C64_VA_PORTABLE : C64_VA_AUTO;
		C64_REQUIRE(clone_jit(ref, &jit, mode, C64_PRETRANSLATE_OFF, exact));
		c64_report_view rr = c64_engine_run(ref, (c64_budget){true, 1024});
		c64_report_view jr = c64_engine_run(jit, (c64_budget){exact, 1024});
		C64_CHECK(rr.kind == (fault ? C64_EXIT_FAULT : C64_EXIT_SYSCALL) && jr.kind == rr.kind);
		C64_CHECK(rr.origin_pc.value == jr.origin_pc.value && rr.encoding == jr.encoding);
		C64_CHECK(!memcmp(&ref->context, &jit->context, sizeof(ref->context)));
		if (fault)
			C64_CHECK(jr.fault.address.value == 0x50000 && jr.fault.access == C64_ACCESS_READ);
		if (exact)
			C64_CHECK(rr.instructions == jr.instructions && jit->jit->stats.native_instructions ==
						rr.instructions && !jit->jit->stats.fallbacks);
		c64_engine_destroy(jit);
		c64_engine_destroy(ref);
	}
}

static void scalar_extensions(void) {
	c64_test_begin("scalar extension encodings, feature isolation and execution on the selected CPU");
	static const struct {
		uint32_t word;
		unsigned operand, isa;
	} vectors[] = {
		{0x20c5a533u, 12, C64_ZBA}, {0x20c5c533u, 12, C64_ZBA}, /* sh1add, sh2add */
		{0x20c5e533u, 12, C64_ZBA}, {0x08c5853bu, 12, C64_ZBA}, /* sh3add, add.uw */
		{0x0a55951bu, 37, C64_ZBA}, {0x40c5f533u, 12, C64_ZBB}, /* slli.uw, andn */
		{0x40c5e533u, 12, C64_ZBB}, {0x40c5c533u, 12, C64_ZBB}, /* orn, xnor */
		{0x60059513u, 0, C64_ZBB}, {0x6005951bu, 0, C64_ZBB}, /* clz, clzw */
		{0x60159513u, 0, C64_ZBB}, {0x6015951bu, 0, C64_ZBB}, /* ctz, ctzw */
		{0x60259513u, 0, C64_ZBB}, {0x6025951bu, 0, C64_ZBB}, /* cpop, cpopw */
		{0x0ac5c533u, 12, C64_ZBB}, {0x0ac5e533u, 12, C64_ZBB}, /* min, max */
		{0x0ac5d533u, 12, C64_ZBB}, {0x0ac5f533u, 12, C64_ZBB}, /* minu, maxu */
		{0x60459513u, 0, C64_ZBB}, {0x60559513u, 0, C64_ZBB}, /* sext.b, sext.h */
		{0x0805c53bu, 0, C64_ZBB}, {0x60c59533u, 12, C64_ZBB}, /* zext.h, rol */
		{0x60c5d533u, 12, C64_ZBB}, {0x60c5953bu, 12, C64_ZBB}, /* ror, rolw */
		{0x60c5d53bu, 12, C64_ZBB}, {0x6255d513u, 37, C64_ZBB}, /* rorw, rori */
		{0x60d5d51bu, 13, C64_ZBB}, {0x6b85d513u, 0, C64_ZBB}, /* roriw, rev8 */
		{0x28c59533u, 12, C64_ZBS}, {0x48c59533u, 12, C64_ZBS}, /* bset, bclr */
		{0x68c59533u, 12, C64_ZBS}, {0x48c5d533u, 12, C64_ZBS}, /* binv, bext */
		{0x2a559513u, 37, C64_ZBS}, {0x4a559513u, 37, C64_ZBS}, /* bseti, bclri */
		{0x6a559513u, 37, C64_ZBS}, {0x4a55d513u, 37, C64_ZBS}, /* binvi, bexti */
		{0x0ec5d533u, 12, C64_ZICOND}, {0x0ec5f533u, 12, C64_ZICOND}, /* czero.eqz, czero.nez */
		{0x20c5a53bu, 12, C64_ZBA}, {0x20c5c53bu, 12, C64_ZBA}, /* sh1add.uw, sh2add.uw */
		{0x20c5e53bu, 12, C64_ZBA}, /* sh3add.uw */
	};
	static_assert(C64_COUNT(vectors) == RV_SCALAR_COUNT);
	unsigned isa = c64_host_capabilities().scalar_isa;
	const char *override = getenv("CRAFT64_TEST_ISA");
	if (c64_native_available() && override)
		C64_CHECK(isa == (!strcmp(override, "rva23") ? C64_SCALAR_ISA
							: !strcmp(override, "rva22") ? (C64_ZBA | C64_ZBB | C64_ZBS)
														: 0u));
	const uint64_t inputs[] = {0, 1, UINT64_MAX, UINT64_C(0x8000000180000000),
								UINT64_C(0x123456789abcdef0)};
	for (unsigned i = 0; i < C64_COUNT(vectors); ++i) {
		uint32_t w = rv_scalar((rv_scalar_op)i, R_A0, R_A1, vectors[i].operand);
		C64_CHECK(w == vectors[i].word && !rv_decode(w, nullptr));
		C64_CHECK(rv_decode_isa(w, vectors[i].isa, nullptr) &&
					!rv_decode_isa(w, C64_SCALAR_ISA ^ vectors[i].isa, nullptr));
		c64_executable rx = {0};
		uint64_t (*fn)(uint64_t, uint64_t) = nullptr;
		if (c64_native_available() && (isa & vectors[i].isa)) {
			uint32_t insns[] = {rv_i(RV_IMM, R_A2, 0, R_A1, 0), rv_i(RV_IMM, R_A1, 0, R_A0, 0), w,
								rv_i(RV_JALR, 0, 0, R_RA, 0)};
			C64_REQUIRE(c64_publish_words(insns, C64_COUNT(insns), &rx) == C64_OK);
			memcpy(&fn, &rx.base, sizeof(fn));
		}
		for (unsigned x = 0; x < C64_COUNT(inputs); ++x)
			for (unsigned y = 0; y < C64_COUNT(inputs); ++y) {
				rv_model m = {0};
				m.x[R_A1] = inputs[x];
				m.x[R_A2] = inputs[y];
				C64_REQUIRE(rv_model_step(&m, w));
				if (fn)
					C64_CHECK(fn(inputs[x], inputs[y]) == m.x[R_A0]);
			}
		c64_unpublish(&rx);
	}
	C64_CHECK(!rv_scalar(RV_BEXTI, 1, 2, 64) && !rv_scalar(RV_RORIW, 1, 2, 32) &&
				!rv_scalar(RV_CLZ, 1, 2, 1) && !rv_scalar(RV_MIN, 32, 2, 1));
	if (c64_native_available())
		printf("RV64 ISA mask probed 0x%x, selected 0x%x\n", c64_host_capabilities().probed_isa, isa);
}

static void selected_idioms(void) {
	c64_test_begin("guest scalar idioms select the native extension and still verify in GC mode");
	static const uint32_t source[] = {
		0x8b020420, 0x8b020820, 0x8b020c20, 0x8b224020, /* shifted and UXTW ADD */
		0xd37b7c20, 0x8a220020, 0xaa220020, 0xca220020, /* UBFIZ, BIC, ORN, EON */
		0xdac00023, 0xdac01060, 0x5ac00023, 0x5ac01060, /* RBIT + CLZ, X and W */
		0xeb02003f, 0x9a82b020, 0x9a82a020, /* CMP, CSEL LT/GE */
		0x6b02003f, 0x1a823020, 0x1a822020, /* CMP, CSEL CC/CS */
		0xcb0203e2, 0x9ac22c20, 0x9ac22423, 0x92400060, /* NEG + ROR, LSRV + AND */
		0xd2800023, 0x9ac22064, 0xaa040020, 0x8a240020, 0xca040020, /* variable bit masks */
		0xb2600020, 0x925ff820, 0xd2600020, 0xd3618420, /* single-bit immediates */
		0x9a820020, 0x9a820420, 0xda820020, 0xda820420, /* CSEL, CSINC, CSINV, CSNEG */
		/* Parallel popcount, ending in a multiply and shift. */
		0xd341fc22, 0x9200f042, 0xcb020021, 0xd342fc22, 0x9200e442, 0x9200e421,
		0x8b020021, 0x8b411021, 0x9200cc21, 0xb200c3e2, 0x9b027c21, 0xd378fc20,
	};
	static const struct {
		unsigned start, length;
		rv_scalar_op op;
	} cases[] = {
		{0, 1, RV_SH1ADD},     {1, 1, RV_SH2ADD},     {2, 1, RV_SH3ADD},     {3, 1, RV_ADD_UW},
		{4, 1, RV_SLLI_UW},    {5, 1, RV_ANDN},       {6, 1, RV_ORN},        {7, 1, RV_XNOR},
		{8, 2, RV_CTZ},        {10, 2, RV_CTZW},      {12, 2, RV_MIN},       {12, 3, RV_MAX},
		{15, 2, RV_MINU},      {15, 3, RV_MAXU},      {18, 2, RV_ROL},       {20, 2, RV_BEXT},
		{22, 3, RV_BSET},      {22, 4, RV_BCLR},      {22, 5, RV_BINV},      {27, 1, RV_BSETI},
		{28, 1, RV_BCLRI},     {29, 1, RV_BINVI},     {30, 1, RV_BEXTI},     {31, 1, RV_CZERO_EQZ},
		{32, 1, RV_CZERO_NEZ}, {33, 1, RV_CZERO_EQZ}, {34, 1, RV_CZERO_NEZ}, {35, 12, RV_CPOP}};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i)
		for (unsigned tier = 0; tier < 2; ++tier) {
			c64_frozen r = {.profile = c64_profile_default(),
							.key = {.abi = C64_NATIVE_ABI,
									.pc = {0x10000},
									.mapping_epoch = 1,
									.generation = 1,
									.count = cases[i].length,
									.flags = C64_CHAIN | (tier ? C64_SCALAR_ISA : 0)}};
			memcpy(r.key.source, source + cases[i].start, cases[i].length * 4);
			c64_artifact a = {0};
			c64_guest_pc next[2];
			unsigned count;
			C64_REQUIRE(c64_jit_compile(&r, &a, next, &count) == C64_OK &&
						c64_artifact_validate(&a) == C64_OK);
			bool found = false;
			for (uint32_t j = 0; j < a.word_count; ++j) {
				uint32_t w = a.words[j];
				if (!tier)
					C64_CHECK(rv_decode(w, nullptr));
				for (unsigned n = 0; n < 64; ++n)
					found |= w == rv_scalar(cases[i].op, w >> 7 & 31, w >> 15 & 31, n);
			}
			if (found != (tier != 0))
				fprintf(stderr, "scalar idiom %u, expected operation %u\n", i, cases[i].op);
			C64_CHECK(found == (tier != 0));
		}
}

static void helper_flag_before_edge_flags(void) {
	if (!c64_native_available())
		return;
	c64_test_begin("ADCS/MSR NZCV/FCMP before deferred SUBS preserves edge_flags");
	const uint32_t pre_ops[3] = {
		0xba0a02c0u, /* adcs x0, x22, x10 */
		0xd51b4200u, /* msr nzcv, x0 */
		0x1e612000u, /* fcmp d0, d1 */
	};
	for (unsigned k = 0; k < 3; ++k) {
		const uint32_t prog[] = {
			0xd2800067u, /* mov x7, #3 */
			0xea000001u, /* ands x1, x0, x0 (flag-killing loop target) */
			0x5400006bu, /* b.lt +12 */
			0xd503201fu, /* nop */
			0xd503201fu, /* nop */
			pre_ops[k],  /* helper writing NZCV + flag_kind=PACKED */
			0xf10004e7u, /* subs x7, x7, #1 (deferred flag_op!) */
			0x54ffff41u, /* b.ne -24 (taken to ands -> C64_DEAD_TAKEN!) */
			0x52800022u, /* mov w2, #1 */
			0xd4200000u, /* brk #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[0] = 0;
		ref->context.x[10] = 1;
		ref->context.x[22] = 2;
		ref->context.v[0].lo = UINT64_C(0x3ff0000000000000);
		ref->context.v[1].lo = UINT64_C(0x4000000000000000);
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_BIASED, C64_PRETRANSLATE_OFF, false));
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		C64_CHECK(compare_runs(ref, jit, 256) == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.nzcv == 0x60000000u && jit->context.nzcv == ref->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* Also verify MSR NZCV / ADCS / FCMP between elided SUBS and CBNZ side-exit is not clobbered. */
	{
		const uint32_t prog[] = {
			0xd2800047u, /* mov x7, #2 */
			0xf10004e7u, /* subs x7, x7, #1 (elided flag_mode==2 before msr nzcv) */
			0x54ffffe1u, /* b.ne -4 */
			0xd51b4201u, /* msr nzcv, x1 (kills subs flags!) */
			0x35000043u, /* cbnz w3, +8 (side exit must NOT defer dead subs!) */
			0xd503201fu, /* nop */
			0xd4200000u, /* brk #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.x[1] = 0xe0000000u;
		ref->context.x[3] = 1;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		C64_CHECK(compare_runs(ref, jit, 256) == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.nzcv == 0xe0000000u && jit->context.nzcv == 0xe0000000u);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* Verify Zicond sel_fold zero-extends UXTW delta and ASYNC_IRQ never mutates R_T3. */
	{
		const uint32_t prog[] = {
			0x54000044u, /* b.mi +8 (if-converted into C64_IR_SELECT with p->imm=1) */
			0xcb214084u, /* sub x4, x4, w1, uxtw (sel_fold delta is I32 import) */
			0xd503201fu, /* nop */
			0xd4200000u, /* brk #0 */
		};
		c64_frozen r = {.profile = c64_profile_default(),
						.key = {.abi = C64_NATIVE_ABI,
								.pc = {0x40000},
								.mapping_epoch = 1,
								.generation = 1,
								.count = 3,
								.flags = C64_CHAIN | C64_ZBA | C64_ZBB | C64_ZBS | C64_ZICOND |
										C64_ASYNC_IRQ | C64_FAST_STORES}};
		memcpy(r.key.source, prog, 12);
		c64_artifact a = {0};
		c64_guest_pc next[2];
		unsigned count;
		C64_REQUIRE(c64_jit_compile(&r, &a, next, &count) == C64_OK &&
					c64_artifact_validate(&a) == C64_OK);
		bool touched_t3 = false;
		for (uint32_t j = 0; j < a.word_count; ++j) {
			rv_decoded d = {0};
			if (rv_decode_isa(a.words[j], C64_SCALAR_ISA, &d) && d.rd == R_T3 &&
				(d.opcode == RV_OP || d.opcode == RV_IMM))
				touched_t3 = true;
		}
		C64_CHECK(!touched_t3);
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->context.x[1] = UINT64_C(0xba6c4dbc99f10e7a);
		ref->context.x[4] = UINT64_C(0x0000000000050e00);
		ref->context.nzcv = 0;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_BIASED, C64_PRETRANSLATE_OFF, false));
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		jit->jit->keep_async_irq = true;
		jit->jit->async_irq = true;
		c64_report_view r0 = c64_engine_run(ref, (c64_budget){true, 16});
		c64_report_view j0 = c64_engine_run(jit, (c64_budget){false, 0});
		C64_CHECK(r0.kind == C64_EXIT_BREAKPOINT && j0.kind == C64_EXIT_BREAKPOINT);
		C64_CHECK(jit->context.x[4] == ref->context.x[4]);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* Verify iteration-0 fault before a deferred-zext W write preserves upper 32 bits. */
	{
		const uint32_t prog[] = {
			0xd2800067u, /* mov x7, #3 */
			0x3861788fu, /* ldrb w15, [x4, x1, lsl #0] (faults on iter 0) */
			0x128fcfb3u, /* movn w19, #0x7e7d (32-bit write AFTER memory op) */
			0xf10004e7u, /* subs x7, x7, #1 */
			0x54ffffa1u, /* b.ne -12 */
			0xd4200000u, /* brk #0 */
		};
		const c64_va_mode modes[2] = {C64_VA_AUTO, C64_VA_PORTABLE};
		for (unsigned m = 0; m < 2; ++m) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->context.x[4] = UINT64_C(0x76053f621a051463);
			ref->context.x[1] = 0;
			ref->context.x[19] = UINT64_C(0xd8edf18d8ad977e3);
			C64_REQUIRE(clone_jit(ref, &jit, modes[m], C64_PRETRANSLATE_OFF, false));
			__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
			C64_CHECK(compare_runs(ref, jit, 16) == C64_EXIT_FAULT);
			C64_CHECK(jit->context.x[19] == UINT64_C(0xd8edf18d8ad977e3));
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* Verify 64-bit SBFX/UBFX reading bit 32+ (imms >= 32) forces 32-bit producers
		to zero-extend before the bitfield extract (e.g. ASR W followed by SBFX #0, #33). */
	{
		const uint32_t progs[2][3] = {
			{
				0x1ad3285du, /* asr w29, w2, w19 */
				0x934083bdu, /* sbfx x29, x29, #0, #33 (immr=0, imms=32) */
				0xd4200000u, /* brk #0 */
			},
			{
				0x1ad3285du, /* asr w29, w2, w19 */
				0xd34083bdu, /* ubfx x29, x29, #0, #33 (immr=0, imms=32) */
				0xd4200000u, /* brk #0 */
			},
		};
		for (unsigned p = 0; p < 2; ++p) {
			c64_engine *ref = c64_test_chain_program(0x40000, progs[p], 3), *jit;
			C64_REQUIRE(ref);
			ref->context.x[2] = UINT64_C(0x00000000f6253fb6);
			ref->context.x[19] = 0;
			ref->context.x[29] = UINT64_C(0xffffffffffffffff);
			C64_REQUIRE(clone_jit(ref, &jit, C64_VA_PORTABLE, C64_PRETRANSLATE_OFF, false));
			C64_CHECK(compare_runs(ref, jit, 16) == C64_EXIT_BREAKPOINT);
			C64_CHECK(ref->context.x[29] == UINT64_C(0x00000000f6253fb6));
			C64_CHECK(jit->context.x[29] == ref->context.x[29]);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
	/* Verify a constant-elided B.cond side-exit does not let the next B.cond
		skip loading the immediate RHS into t1 (stale movk mask in t1). */
	{
		const uint32_t prog[] = {
			0x5042e75eu, /* adr x30, +0x85cea */
			0xb116c3d0u, /* adds x16, x30, #0x5b0 */
			0x7280d2a1u, /* movk w1, #0x695 (clobbers t1 with 0xffff0000) */
			0x5400008du, /* b.le +16 (constant-elided: not taken) */
			0x5400004cu, /* b.gt +8  (must reload -0x5b0 into t1 and branch!) */
			0x6b836957u, /* subs w23, w10, w3, asr #26 (must be skipped) */
			0xd4200000u, /* brk #0 */
		};
		c64_engine *ref = c64_test_chain_program(0x4002c, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->context.x[1] = UINT64_C(0x12345678);
		ref->context.x[3] = UINT64_C(0x80000000);
		ref->context.x[10] = UINT64_C(0xc0dcf21b);
		ref->context.x[23] = UINT64_C(0x1eeb14091535ed16);
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_PORTABLE, C64_PRETRANSLATE_OFF, false));
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);
		C64_CHECK(compare_runs(ref, jit, 16) == C64_EXIT_BREAKPOINT);
		C64_CHECK(jit->context.x[23] == ref->context.x[23]);
		C64_CHECK(jit->context.nzcv == ref->context.nzcv);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void vector_across_portable_slow_and_ivau(void) {
	c64_test_begin("live RVV vectors survive portable slow-path memory and IC IVAU helpers");
	if (!c64_native_available() || !c64_host_capabilities().vlenb)
		return;
	for (unsigned ic = 0; ic < 2; ++ic) {
		/* ADD v0.4s, LDR x2 across a page or IC IVAU, ADD v2.4s, BRK. */
		const uint32_t prog[] = {0x4ea18400, ic ? 0xd50b7520u : 0xf9400002u, 0x4ea18402, 0xd4200000};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		if (ic) {
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x52000}, {4096}}, 5) == C64_OK);
			ref->context.x[0] = 0x52000;
			ref->context.v[0] = (c64_vector128){UINT64_C(0x0000000500000006), UINT64_C(0x0000000700000008)};
			ref->context.v[1] = (c64_vector128){UINT64_C(0x0000002000000020), UINT64_C(0x0000002000000020)};
		} else {
			C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {8192}}, 3) == C64_OK);
			uint64_t val = UINT64_C(0x1122334455667788);
			C64_REQUIRE(c64_vm_write(ref->vm, 0x50ffc, &val, sizeof(val), nullptr) == C64_OK);
			ref->context.x[0] = 0x50ffc;
			ref->context.v[0] = (c64_vector128){UINT64_C(0x0000000200000001), UINT64_C(0x0000000400000003)};
			ref->context.v[1] = (c64_vector128){UINT64_C(0x0000001000000010), UINT64_C(0x0000001000000010)};
		}
		C64_REQUIRE(clone_jit(ref, &jit, ic ? C64_VA_BIASED : C64_VA_PORTABLE, C64_PRETRANSLATE_OFF, false));
		C64_CHECK(compare_runs(ref, jit, 16) == C64_EXIT_BREAKPOINT);
		C64_CHECK(!memcmp(&jit->context, &ref->context, sizeof(ref->context)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void rvv_to_scalar_fp_fflags_drain(void) {
	c64_test_begin("RVV FP to scalar FP transition drains fflags before scalar FP op");
	const uint32_t prog[] = {
		0x6e61d823u, /* ucvtf v3.2d, v1.2d (inexact uint64 -> double) */
		0x1f061087u, /* fmadd s7, s4, s6, s4 (exact) */
		0xd53b443du, /* mrs x29, fpsr */
		0xd4200000u, /* brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_frozen fr = {0};
	c64_jit dummy = {.flags = C64_CHAIN | C64_RVV};
	ref->jit = &dummy;
	C64_REQUIRE(c64_jit_freeze(ref, (c64_guest_pc){0x40000}, &fr) == C64_OK);
	ref->jit = nullptr;
	c64_artifact *art = calloc(1, sizeof(*art));
	C64_REQUIRE(art);
	c64_guest_pc succ[2];
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&fr, art, succ, &sc) == C64_OK);
	bool saw_vfcvt = false, saw_drain = false, saw_fmadd_after_drain = false;
	for (uint32_t i = 0; i < art->word_count; ++i) {
		uint32_t w = art->words[i];
		if ((w & 0x7fu) == 0x57u && ((w >> 12) & 7u) == 1u && ((w >> 26) & 63u) == 18u)
			saw_vfcvt = true;
		else if (saw_vfcvt && w == 0x00102073u) /* frflags zero */
			saw_drain = true;
		else if (saw_drain && (w & 0x7fu) == 0x43u) /* fmadd.s */
			saw_fmadd_after_drain = true;
	}
	C64_CHECK(saw_vfcvt && saw_drain && saw_fmadd_after_drain);
	free(art);
	if (c64_native_available() && c64_host_capabilities().vlenb) {
		ref->context.v[1] = (c64_vector128){UINT64_C(0xfb694ec1e49180ff), UINT64_C(0x7f8000006fe16bff)};
		ref->context.v[4] = (c64_vector128){UINT64_C(0x6b3849e375495b30), 0};
		ref->context.v[6] = (c64_vector128){0, 0};
		c64_engine *jit = nullptr;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_PORTABLE, C64_PRETRANSLATE_OFF, false));
		C64_CHECK(compare_runs(ref, jit, 16) == C64_EXIT_BREAKPOINT);
		C64_CHECK(ref->context.fpsr == 0x10u && jit->context.fpsr == 0x10u);
		C64_CHECK(jit->context.x[29] == ref->context.x[29]);
		c64_engine_destroy(jit);
	}
	c64_engine_destroy(ref);
}

static void edge_flags_dead_select_preserves_operands(void) {
	c64_test_begin("edge-deferred flags with dead SELECT consumer keeps operands live");
	const uint32_t prog[] = {
		0x2b2143bfu, /* 0x40000: cmn w29, w1, uxtw */
		0xda9e57bfu, /* 0x40004: csneg xzr, x29, x30, pl (dead SELECT consumer) */
		0xb4000080u, /* 0x40008: cbz x0, +16 -> 0x40018 (target kills flags -> C64_DEAD_TAKEN) */
		0x1adf529du, /* 0x4000c: crc32cb w29, w20, wzr (stops trace before sbc) */
		0xda0500c7u, /* 0x40010: sbc x7, x6, x5 (observes carry from cmn) */
		0xd4200000u, /* 0x40014: brk #0 */
		0x2b020020u, /* 0x40018: adds w0, w1, w2 */
		0xd4200000u, /* 0x4001c: brk #0 */
	};
	c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog));
	C64_REQUIRE(ref);
	c64_frozen fr = {0};
	c64_jit dummy = {.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_ZBA | C64_DEAD_TAKEN};
	ref->jit = &dummy;
	C64_REQUIRE(c64_jit_freeze(ref, (c64_guest_pc){0x40000}, &fr) == C64_OK);
	ref->jit = nullptr;
	fr.key.flags |= C64_DEAD_TAKEN;
	C64_CHECK(fr.key.count == 3u);
	c64_artifact *art = calloc(1, sizeof(*art));
	C64_REQUIRE(art);
	c64_guest_pc succ[2];
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&fr, art, succ, &sc) == C64_OK);
	bool saw_left_store = false, saw_right_store = false;
	for (uint32_t i = 0; i < art->word_count; ++i) {
		rv_decoded d;
		if (!rv_decode_isa(art->words[i], fr.key.flags, &d) || d.opcode != RV_STORE ||
			d.f3 != 3 || d.rs1 != R_FRAME)
			continue;
		bool left = d.imm == offsetof(c64_native_frame, flag_left);
		bool right = d.imm == offsetof(c64_native_frame, flag_right);
		if (left || right)
			C64_CHECK(d.rs2 != 0);
		saw_left_store |= left;
		saw_right_store |= right;
	}
	C64_CHECK(saw_left_store && saw_right_store);
	free(art);
	if (c64_native_available()) {
		c64_engine *jit = nullptr;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_PORTABLE, C64_PRETRANSLATE_OFF, false));
		for (unsigned pass = 0; pass < 4u; ++pass) {
			bool threaded = pass >= 2u;
			__atomic_store_n(&ref->vm->threaded, threaded, __ATOMIC_RELEASE);
			__atomic_store_n(&jit->vm->threaded, threaded, __ATOMIC_RELEASE);
			for (unsigned branch = 0; branch < 2u; ++branch) {
				c64_guest_context *rc = c64_engine_context(ref);
				memset(rc, 0, sizeof(*rc));
				rc->pc.value = 0x40000;
				rc->x[0] = branch;
				rc->x[1] = UINT64_C(0x2687ede591b26a88);
				rc->x[5] = UINT64_C(0xa210f8d442e8687f);
				rc->x[6] = UINT64_C(0x7f6e97c4d191fb42);
				rc->x[29] = UINT64_C(0x00000000ffffffff);
				*c64_engine_context(jit) = *rc;
				C64_CHECK(compare_runs(ref, jit, 32) == C64_EXIT_BREAKPOINT);
				C64_CHECK(jit->context.x[7] == ref->context.x[7]);
				C64_CHECK(jit->context.nzcv == ref->context.nzcv);
			}
		}
		c64_engine_destroy(jit);
	}
	c64_engine_destroy(ref);
}

static void rvc_compress_roundtrip(void) {
	c64_test_begin("rv_try_compress round-trips every compressible RV64GC form and rejects non-C ops");
	const uint32_t compressible[] = {
		rv_i(RV_IMM, 0, 0, 0, 0), rv_i(RV_IMM, 10, 0, 0, -17), /* c.nop, c.li */
		rv_i(RV_IMM, 10, 0, 10, 15), rv_i(RV_IMM, R_SP, 0, R_SP, -64), /* c.addi, c.addi16sp */
		rv_i(RV_IMM, R_SP, 0, R_SP, 12), rv_i(RV_IMM, 11, 0, R_SP, 128), /* c.addi sp, c.addi4spn */
		rv_i(RV_IMM, 12, 0, 20, 0), rv_i(RV_IMM, 15, 1, 15, 7), /* c.mv from addi 0, c.slli */
		rv_i(RV_IMM, 10, 5, 10, 9), rv_i(RV_IMM, 11, 5, 11, 1024 + 5), /* c.srli, c.srai */
		rv_i(RV_IMM, 12, 7, 12, -16), rv_i(RV_IMMW, 14, 0, 14, 0), /* c.andi, c.addiw (sext.w) */
		rv_i(RV_IMMW, 14, 0, 14, -5), rv_u(RV_LUI, 10, 0xfffff), /* c.addiw, c.lui -1 */
		rv_u(RV_LUI, 10, 17), rv_r(RV_OP, 19, 0, 0, 21, 0), /* c.lui +17, c.mv */
		rv_r(RV_OP, 19, 0, 19, 21, 0), rv_r(RV_OP, 19, 0, 21, 19, 0), /* c.add, c.add commuted */
		rv_r(RV_OP, 10, 0, 10, 11, 32), rv_r(RV_OP, 10, 4, 11, 10, 0), /* c.sub, c.xor commuted */
		rv_r(RV_OP, 10, 6, 10, 12, 0), rv_r(RV_OP, 10, 7, 13, 10, 0), /* c.or, c.and commuted */
		rv_r(RV_OPW, 10, 0, 10, 11, 0), rv_r(RV_OPW, 10, 0, 10, 11, 32), /* c.addw, c.subw */
		rv_i(RV_LOAD, 10, 2, 9, 40), rv_i(RV_LOAD, 10, 3, 9, 248), /* c.lw, c.ld */
		rv_i(RV_LOAD, 20, 2, R_SP, 64), rv_i(RV_LOAD, 20, 3, R_SP, 128), /* c.lwsp, c.ldsp */
		rv_s(RV_STORE, 2, 9, 10, 40), rv_s(RV_STORE, 3, 9, 10, 248), /* c.sw, c.sd */
		rv_s(RV_STORE, 2, R_SP, 20, 64), rv_s(RV_STORE, 3, R_SP, 20, 128), /* c.swsp, c.sdsp */
		rv_i(RV_FLOAD, 10, 3, 9, 64), rv_i(RV_FLOAD, 20, 3, R_SP, 64), /* c.fld, c.fldsp */
		rv_s(RV_FSTORE, 3, 9, 10, 64), rv_s(RV_FSTORE, 3, R_SP, 20, 64), /* c.fsd, c.fsdsp */
		rv_i(RV_JALR, 0, 0, R_RA, 0), rv_i(RV_JALR, R_RA, 0, R_T0, 0), /* c.jr, c.jalr */
	};
	for (size_t i = 0; i < C64_COUNT(compressible); ++i) {
		uint16_t h = rv_try_compress(compressible[i]);
		C64_CHECK(h != 0u);
		uint32_t exp = 0;
		C64_CHECK(rv_expand_compressed(h, &exp));
		rv_decoded orig = {0}, got = {0};
		C64_CHECK(rv_decode(compressible[i], &orig) && rv_decode(exp, &got));
		C64_CHECK(got.rd == orig.rd);
	}
	/* Must NOT compress: HINTs, Zbb/Zbs shifts, RVV loads/stores, branches/JAL, AUIPC. */
	const uint32_t reject[] = {
		rv_i(RV_IMM, 10, 0, 10, 0), rv_i(RV_IMM, 10, 1, 10, 0), rv_i(RV_IMM, 10, 5, 10, 0), /* HINTs */
		rv_scalar(RV_CLZ, 10, 10, 0), /* Zbb clz (shares RV_IMM f3=1) */
		rv_scalar(RV_BEXTI, 10, 10, 3), /* Zbs bexti (shares RV_IMM f3=5) */
		rv_scalar(RV_REV8, 10, 10, 0), /* Zbb rev8 (shares RV_IMM f3=5) */
		rv_vmem(false, 8, 10, 9), rv_vmem(true, 8, 10, 9), /* RVV memory */
		rv_u(RV_AUIPC, R_T1, 0), /* AUIPC link anchor */
		rv_b(0, 10, 0, 16), rv_j(0, 16), /* Keep reloc range. */
		rv_r(RV_OP, 10, 0, 10, 11, 1), rv_i(RV_LOAD, 10, 6, 9, 8), /* mul (M ext f7=1), lwu (not in RVC) */
	};
	for (size_t i = 0; i < C64_COUNT(reject); ++i)
		C64_CHECK(rv_try_compress(reject[i]) == 0u);

	/* RVV instructions must remain 4-byte aligned even after odd compressed scalar runs. */
	const uint32_t rvv_seq[] = {
		rv_i(RV_IMM, 10, 0, 10, 1),    /* compressible c.addi */
		rv_vmem(false, 8, 5, 10),      /* vle64.v -> must align to 4B */
		rv_i(RV_IMM, 10, 0, 10, 1),    /* compressible c.addi */
		0xc1717057u,                   /* vsetivli -> must align to 4B */
		0xce0122d7u,                   /* vwsub.vv -> stays 4B aligned */
		rv_i(RV_IMM, 11, 0, 11, 2),    /* compressible c.addi */
		rv_vmem(true, 8, 5, 11),       /* vse64.v -> must align to 4B */
		rv_i(RV_JALR, 0, 0, R_RA, 0),  /* compressible c.jr ra */
	};
	uint16_t comp[C64_COUNT(rvv_seq)] = {0};
	uint16_t off_map[C64_COUNT(rvv_seq) + 1] = {0};
	uint32_t total = rv_rvc_plan(rvv_seq, (uint32_t)C64_COUNT(rvv_seq), nullptr, nullptr, comp, off_map);
	C64_CHECK((total & 3u) == 0u);
	C64_CHECK((off_map[1] & 3u) == 0u);
	C64_CHECK((off_map[3] & 3u) == 0u);
	C64_CHECK((off_map[4] & 3u) == 0u);
	C64_CHECK((off_map[6] & 3u) == 0u);
	C64_CHECK(comp[0] == 0u && comp[2] == 0u && comp[5] == 0u);
	C64_CHECK(comp[7] != 0u);
	uint8_t emitted[64] = {0};
	rv_rvc_emit(rvv_seq, 0, (uint32_t)C64_COUNT(rvv_seq), comp, off_map, emitted);
	uint32_t got_w = 0;
	memcpy(&got_w, emitted + off_map[4], 4u);
	C64_CHECK(got_w == 0xce0122d7u);
}

static void opt11a_inline_helpers(void) {
	if (!c64_native_available())
		return;
	c64_test_begin("inlined VCLZ/CLS, FJCVTZS, VLDR_LITERAL and 1B/2B LSE atomics match interpreter");
	/* 1. VCLZ & CLS across 8/16/32-bit lanes and 8B/16B, including v0 source/dest aliasing. */
	{
		const uint32_t prog[] = {
			0x2e204801, 0x6e604802, 0x6ea04803, /* CLZ 8B/8H/4S */
			0x4e204804, 0x4e604805, 0x4ea04806, /* CLS 16B/8H/4S */
			0x6e204800, 0xd4000001, /* CLZ v0.16b, v0.16b, then SVC */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.v[0] = (c64_vector128){UINT64_C(0x00017f80fffe0080), UINT64_C(0x800000007fffffff)};
		ref->context.v[1] = (c64_vector128){UINT64_C(0xdeadbeefdeadbeef), UINT64_C(0x1122334455667788)};
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
		compare_runs(ref, jit, 32);
		for (unsigned v = 0; v <= 6; ++v)
			C64_CHECK(ref->context.v[v].lo == jit->context.v[v].lo &&
						ref->context.v[v].hi == jit->context.v[v].hi);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 2. FJCVTZS across +0.0, -0.0, subnormals, fractions, ints, INT32_MIN, out-of-range, Inf, NaN. */
	{
		const uint32_t prog[] = {0x1e7e0000u, 0xd4000001u}; /* fjcvtzs w0, d0; svc #0 */
		const uint64_t vals[] = {
			0, UINT64_C(1) << 63, 1, (UINT64_C(1) << 63) + 1, /* signed zeros and subnormals */
			0x3fe0000000000000, 0xbfe0000000000000, 0x4045000000000000, 0xc045400000000000,
			0xc1e0000000000000, 0x41dfffffffc00000, 0xc1e0000000100000, 0x41e0000000000000,
			0x4340000000000001, 0x7ff0000000000000, 0x7ff8000000000000, /* >2^52, Inf, qNaN */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
		for (size_t k = 0; k < C64_COUNT(vals); ++k) {
			c64_guest_context st = {.pc = {0x40000}};
			st.x[0] = UINT64_C(0xdeadbeef12345678);
			st.v[0].lo = vals[k];
			ref->context = jit->context = st;
			compare_runs(ref, jit, 8);
			C64_CHECK(ref->context.x[0] == jit->context.x[0]);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv &&
						ref->context.fpsr == jit->context.fpsr);
		}
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 3. VLDR_LITERAL (S, D, Q). */
	{
		const uint32_t prog[] = {
			0x1c000080u, /* ldr s0, +16 (at +16) */
			0x5c0000a1u, /* ldr d1, +20 (at +24) */
			0x9c0000c2u, /* ldr q2, +24 (at +32) */
			0xd4000001u, /* svc #0 */
			0x11223344u, 0x55667788u,
			0xaabbccddu, 0xeeff0011u,
			0x01020304u, 0x05060708u, 0x090a0b0cu, 0x0d0e0f10u,
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		ref->context.v[0] = (c64_vector128){UINT64_C(0xffffffffffffffff), UINT64_C(0xffffffffffffffff)};
		ref->context.v[1] = (c64_vector128){UINT64_C(0xffffffffffffffff), UINT64_C(0xffffffffffffffff)};
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
		compare_runs(ref, jit, 16);
		for (unsigned v = 0; v < 3; ++v)
			C64_CHECK(ref->context.v[v].lo == jit->context.v[v].lo &&
						ref->context.v[v].hi == jit->context.v[v].hi);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 4. 1B and 2B LSE atomics across all subword offsets + carry isolation + CAS match/mismatch. */
	{
		const uint32_t ops[] = {
			/* LDADD, LDCLR, LDEOR, LDSET, SWP and CAS for bytes, then halfwords. */
			0x38e20020, 0x38e21020, 0x38e22020, 0x38e23020, 0x38e28020, 0x08e2fc20,
			0x78e20020, 0x78e21020, 0x78e22020, 0x78e23020, 0x78e28020, 0x48e2fc20,
		};
		for (size_t oi = 0; oi < C64_COUNT(ops); ++oi) {
			uint32_t prog[2] = {ops[oi], 0xd4000001u};
			c64_engine *ref = c64_test_chain_program(0x40000, prog, 2), *jit;
			C64_REQUIRE(ref && c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
			ref->profile.features |= C64_FEATURE_BASE;
			C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
			unsigned step = oi < 6 ? 1u : 2u;
			for (unsigned off = 0; off < 4; off += step) {
				for (unsigned trial = 0; trial < 2; ++trial) {
					uint8_t init[4] = {0xff, 0xaa, 0x55, 0xfe};
					C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, init, 4, nullptr) == C64_OK);
					C64_REQUIRE(c64_vm_write(jit->vm, 0x50000, init, 4, nullptr) == C64_OK);
					c64_guest_context st = {.pc = {0x40000}};
					st.x[1] = 0x50000u + off;
					st.x[2] = trial == 0 ? (step == 1 ? init[off] : (uint64_t)init[off] | ((uint64_t)init[off + 1] << 8))
										: UINT64_C(0x12340003);
					st.x[0] = UINT64_C(0xdeadbeef000037c5);
					ref->context = jit->context = st;
					compare_runs(ref, jit, 8);
					uint8_t rmem[4] = {0}, jmem[4] = {0};
					C64_REQUIRE(c64_vm_read(ref->vm, 0x50000, rmem, 4, nullptr) == C64_OK);
					C64_REQUIRE(c64_vm_read(jit->vm, 0x50000, jmem, 4, nullptr) == C64_OK);
					C64_CHECK(ref->context.x[0] == jit->context.x[0] &&
								ref->context.x[2] == jit->context.x[2] && !memcmp(rmem, jmem, 4));
				}
			}
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
}

static bool fp_compile(c64_artifact *a, const uint32_t *words, unsigned n) {
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.abi = C64_NATIVE_ABI, .pc = {0x4125b0}, .mapping_epoch = 1,
							.generation = 1, .count = n, .flags = C64_CHAIN | C64_SCALAR_ISA | C64_RVV |
								C64_DIRECT_VA | C64_OPEN_BUDGET | C64_FAST_STORES | C64_GUARD | C64_INDEX_GUARD}};
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	memcpy(r.key.source, words, n * sizeof(*words));
	c64_guest_pc next[2];
	unsigned count;
	return c64_profile_identity(&r.profile, &r.key.profile) == C64_OK &&
			c64_jit_compile(&r, a, next, &count) == C64_OK && c64_artifact_validate(a) == C64_OK;
}

static void fp_parity(c64_engine *ref, c64_va_mode mode, unsigned fault_pc, bool rejected) {
	c64_engine *jit;
	c64_guest_pc pc = ref->context.pc;
	ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	C64_REQUIRE(clone_jit(ref, &jit, mode, C64_PRETRANSLATE_OFF, false));
	c64_report_view rr = c64_engine_run(ref, (c64_budget){true, 256});
	c64_report_view jr = c64_engine_run(jit, (c64_budget){0});
	C64_CHECK(rr.kind == (fault_pc ? C64_EXIT_FAULT : C64_EXIT_SYSCALL) && jr.kind == rr.kind);
	C64_CHECK(!memcmp(&ref->context, &jit->context, sizeof(ref->context)));
	if (fault_pc)
		C64_CHECK(jr.origin_pc.value == fault_pc && rr.origin_pc.value == fault_pc &&
					jr.encoding == rr.encoding && jr.fault.address.value == rr.fault.address.value &&
					jr.fault.kind == rr.fault.kind && jr.fault.access == C64_ACCESS_READ);
	c64_jit_block *b = c64_jit_find(jit, pc, nullptr);
	C64_CHECK(b && b->rx.base && (b->key.flags & C64_RVV) && (b->key.flags & C64_DIRECT_VA));
	if (b && pc.value == 0x4125b0) {
		C64_CHECK(b->key.count == 7 && (b->unguarded || (b->key.flags & C64_INDEX_GUARD)));
		C64_CHECK((b->unguarded || b->guard_fails) == rejected);
	} else if (b)
		C64_CHECK(b->key.count >= 72);
	c64_engine_destroy(jit);
	c64_engine_destroy(ref);
}

static void scalar_fp_pressure(void) {
	c64_test_begin("24 and 28 live FP registers survive slow memory, faults and NaN replay");
	for (unsigned live = 24; live <= 28; live += 4) {
		uint32_t words[3 * 28 + 2];
		unsigned n = 3 * live;
		for (unsigned i = 0; i < n; ++i)
			words[i] = 0x1e602800u + (i % live) * 0x10021u; /* fadd dq, dq, dq */
		c64_artifact a = {0};
		C64_REQUIRE(fp_compile(&a, words, n));
		unsigned loads = 0, stores = 0, regs = 0;
		for (unsigned i = 0; i < a.cold_offset / 4; ++i) {
			rv_decoded d;
			if (!rv_decode_isa(a.words[i], a.key.flags, &d) || d.rs1 != R_T6 || d.f3 != 3)
				continue;
			if (d.opcode == RV_FLOAD) {
				++loads;
				regs |= rv_v_bit(d.rd);
			}
			stores += d.opcode == RV_FSTORE;
		}
		/* Previously 44/72 and 68/84. Only the initial reads and final writes remain. */
		C64_CHECK(loads == live && stores == live && (unsigned)__builtin_popcount(regs) == live);
		C64_CHECK(!(regs & 0xe0000001u) && (live != 28 || regs == 0x1ffffffeu));
		if (!c64_native_available() || !c64_host_capabilities().vlenb)
			continue;
		words[n++] = 0xd4000001u;
		for (unsigned pass = 0; pass < 5; ++pass) {
			if (pass == 2) {
				memmove(words + live + 1, words + live, (n - live) * sizeof(*words));
				words[live] = 0xf9400001u; /* ldr x1, [x0] with all accumulators live */
				++n;
			} else if (pass == 4)
				words[live] = 0xd50b7520u; /* IC IVAU cold call rejoins the FP block */
			c64_engine *ref = c64_test_chain_program(0x40000, words, n);
			C64_REQUIRE(ref);
			for (unsigned q = 0; q < live; ++q)
				ref->context.v[q] = (c64_vector128){UINT64_C(0x3ff0000000000000) + q, UINT64_MAX};
			if (pass == 1)
				ref->context.v[live - 1].lo = UINT64_C(0x7ff0000000001234);
			uint64_t addr = pass == 4 ? 0x50000 : C64_APERTURE + 0x50000, value = UINT64_C(0xabcdef0012345678);
			ref->context.x[0] = addr;
			if (pass == 2 || pass == 4) {
				C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{addr}, {4096}}, 3) == C64_OK);
				C64_REQUIRE(c64_vm_write(ref->vm, addr, &value, 8, nullptr) == C64_OK);
			}
			fp_parity(ref, pass == 4 ? C64_VA_BIASED : C64_VA_NO_GUARD, pass == 3 ? 0x40000 + live * 4 : 0, false);
		}
	}
}

static void indexed_dot_product(void) {
	c64_test_begin("Marian F32 dot product bounds, wrapped indices and precise load faults");
	uint32_t words[] = {0xbd400021, 0xbc60db62, 0x11000400, 0x91001021,
						0x1f010040, 0x6b05001f, 0x54ffff41, 0xd4000001};
	c64_artifact a = {0};
	for (unsigned form = 0; form < 2; ++form) {
		words[1] = form ? 0xbc605b62 : 0xbc60db62; /* UXTW / SXTW #2 */
		C64_REQUIRE(fp_compile(&a, words, 7));
		unsigned begin = 0, end = 0, scaled = 0;
		for (unsigned i = 0; i < a.reloc_count; ++i) {
			c64_reloc b = a.relocs[i];
			if (b.kind == C64_RELOC_BRANCH && b.offset < a.cold_offset && b.target < b.offset &&
				(a.words[b.offset / 4] >> 12 & 7u) == 1) {
				begin = b.target / 4;
				end = b.offset / 4 + 1;
			}
		}
		C64_REQUIRE(end > begin && end - begin <= 17);
		for (unsigned i = begin; i < end; ++i) {
			uint32_t w = a.words[i];
			scaled += w == rv_scalar(RV_SH2ADD, R_A0, a.host[0], a.host[27]);
			C64_CHECK((w & 127) != RV_FSTORE && (w & 127) != RV_STORE);
		}
		C64_CHECK(scaled == 1);
	}
	if (!c64_native_available() || !c64_host_capabilities().vlenb)
		return;
	const uint32_t sx = 0xbc60db62, ux = 0xbc605b62;
	const struct {
		uint64_t index, limit;
		unsigned base, fault;
		bool reject;
		uint32_t load, step;
		c64_condition cond;
	} cases[] = {
		{0, 4, 0x50004, 0, false, sx, 1, C64_NE},
		{0, 3, 0x50ffc, 0x4125b4, true, sx, 1, C64_NE}, /* iteration two */
		{0, 3, 0x51000, 0x4125b4, true, sx, 1, C64_NE}, /* iteration one */
		{0, 2, 0x50004, 0x4125b0, true, sx, 1, C64_NE}, /* first load on iteration two */
		{3, 2, 0x50004, 0, true, sx, 1, C64_CC},
		{UINT32_MAX, 1, 0x50004, 0, true, sx, 1, C64_NE}, /* W wrap */
		{INT32_MAX, 1, 0x50004, 0x4125b4, true, sx, 1, C64_NE},
		{INT32_MAX, INT32_MAX, 0x50004, 0x4125b4, true, sx, 1, C64_NE},
		{INT32_MAX, 0x80000000u, 0x50004, 0, true, sx, 1, C64_NE},
		{UINT64_C(1) << 32, 2, 0x50004, 0, true, sx, 1, C64_NE},
		{0, (UINT64_C(1) << 32) + 2, 0x50004, 0, true, sx, 1, C64_NE},
		{0, 4, 0x50004, 0, false, ux, 2, C64_NE},
		{0, 3, 0x50004, 0, false, ux, 1, C64_MI}, /* UXTW without a limit proof */
		{0, 3, 0x50ffc, 0x4125b4, true, sx, 2, C64_NE}, /* step misses limit */
		{0, 3, 0x50004, 0, false, sx, 2, C64_LT},
		{0, 3, 0x50004, 0, false, sx, 2, C64_CC},
		{0, 2, 0x50010, 0, false, sx, 1, C64_NE}, /* signaling NaN on iteration two */
	};
	for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
		words[1] = cases[i].load;
		words[2] = 0x11000000u | (cases[i].step << 10);
		words[6] = 0x54ffff40u | cases[i].cond;
		c64_engine *ref = c64_test_chain_program(0x4125b0, words, C64_COUNT(words));
		C64_REQUIRE(ref);
		const uint32_t data[] = {0x3f800001, 0x40400000, 0x3f000000, 0x40000000, 0x40800000, 0x7f800123};
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {4096}}, 3) == C64_OK);
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{UINT64_C(0x200050000)}, {4096}}, 3) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, data, sizeof(data), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50ffc, data, 4, nullptr) == C64_OK); /* inexact before fault */
		ref->context.x[0] = cases[i].index;
		ref->context.x[1] = cases[i].fault == 0x4125b0 ? 0x50ffc : 0x50000;
		ref->context.x[5] = cases[i].limit;
		ref->context.x[27] = cases[i].base;
		ref->context.nzcv = 0x90000000u;
		ref->context.v[0].lo = 0x3f800000u;
		ref->context.v[2].lo = 0x41200000u;
		fp_parity(ref, C64_VA_BIASED, cases[i].fault, cases[i].reject);
	}
}

static void opt15_fp_and_licm(void) {
	if (!c64_native_available())
		return;
	c64_test_begin("OPT-15 dynamic v8..v31 FP cache, loop FP pinning and self-loop LICM match interpreter");
	/* 1. Scalar FP self-loop using v8..v18 (both pinned accumulator d8/d9 and RO invariant d18). */
	{
		const uint32_t prog[] = {
			0xfc408410, 0xfc408431, /* post-index LDR d16/d17 */
			0x1f512208, 0x1e722929, /* FMADD d8, FADD d9 */
			0xf1000442, 0x54ffff61, 0xd4000001, /* SUBS x2, B.NE, SVC */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {C64_PAGE_SIZE}},
								C64_PERM_READ | C64_PERM_WRITE) == C64_OK);
		double a[8] = {1.5, -2.25, 3.0, 0.5, 4.125, -1.75, 2.5, 6.0};
		double b[8] = {2.0, 4.0, -1.5, 8.0, 0.25, 3.5, -2.0, 1.25};
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, a, sizeof(a), nullptr) == C64_OK);
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50080, b, sizeof(b), nullptr) == C64_OK);
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
		for (unsigned tc = 0; tc < 2; ++tc) {
			c64_guest_context st = {.pc = {0x40000}, .x = {tc ? 0x51000u : 0x50000u, 0x50080, 8}};
			st.v[8].lo = UINT64_C(0x4024000000000000); /* 10.0 */
			st.v[9].lo = UINT64_C(0xc00c000000000000); /* -3.5 */
			st.v[18].lo = UINT64_C(0x3fe8000000000000); /* 0.75 */
			if (tc) /* Preserve nonzero upper bits on a first-iteration fault. */
				st.v[8].hi = UINT64_C(0x1122334455667788);
			ref->context = jit->context = st;
			compare_runs(ref, jit, 256);
			C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
			C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		}
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 2. Self-loop LICM hoisting 64-bit constant materialization. */
	{
		const uint32_t prog[] = {
			0xd28acf04, 0xf2a24684, 0xf2d579a4, /* materialize 0xabcd12345678 in x4 */
			0xca040000, 0x8b010000, /* EOR x0,x0,x4 and ADD x0,x0,x1 */
			0xf1000442, 0x54ffff41, 0xd4000001, /* SUBS x2, B.NE, SVC */
		};
		c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
		C64_REQUIRE(ref);
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_ENTRY, false));
		c64_guest_context st = {.pc = {0x40000}};
		st.x[0] = UINT64_C(0x0123456789abcdef);
		st.x[1] = UINT64_C(0x13579bdf2468ace0);
		st.x[2] = 64u;
		ref->context = jit->context = st;
		compare_runs(ref, jit, 1024);
		C64_CHECK(ref->context.x[0] == jit->context.x[0] &&
					ref->context.x[4] == jit->context.x[4] &&
					ref->context.x[2] == jit->context.x[2]);
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void rvv_vset_vxsat_and_checked_gpr(void) {
	c64_test_begin("RVV narrow pairs, deferred vxsat/vxrm, and vector checked_gpr reuse");
	if (!c64_native_available() || !c64_host_capabilities().vlenb)
		return;
	/* 1. Straight-line xtn/xtn2, sqxtn/sqxtn2, sqxtun/sqxtun2 with and without saturation. */
	const uint32_t narrow_prog[] = {
		0x0e212802u, /* xtn v2.8b, v0.8h */
		0x4e212822u, /* xtn2 v2.16b, v1.8h */
		0x0e214803u, /* sqxtn v3.8b, v0.8h */
		0x4e214823u, /* sqxtn2 v3.16b, v1.8h */
		0x2e212804u, /* sqxtun v4.8b, v0.8h */
		0x6e212824u, /* sqxtun2 v4.16b, v1.8h */
		0xd4000001u, /* svc #0 */
	};
	for (unsigned mode = 0; mode < 3; ++mode) {
		c64_engine *ref = c64_test_chain_program(0x40000, narrow_prog, C64_COUNT(narrow_prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		if (mode == 0) {
			/* No saturation: values in [0, 127]. */
			ref->context.v[0] = (c64_vector128){UINT64_C(0x0010002000300040), UINT64_C(0x000100020003007f)};
			ref->context.v[1] = (c64_vector128){UINT64_C(0x0005000600070008), UINT64_C(0x005000600070007e)};
		} else if (mode == 1) {
			/* Signed overflow in sqxtn (> 127) sets FPSR.QC. */
			ref->context.v[0] = (c64_vector128){UINT64_C(0x0010009000300040), UINT64_C(0x0001000200030004)};
			ref->context.v[1] = (c64_vector128){UINT64_C(0x0005000600070008), UINT64_C(0x0009000a000b000c)};
		} else {
			/* Negative lane (-5) in sqxtun2 triggers extra!=0 vxsat path without signed overflow. */
			ref->context.v[0] = (c64_vector128){UINT64_C(0x0001000200030004), UINT64_C(0x0005000600070008)};
			ref->context.v[1] = (c64_vector128){UINT64_C(0xfffb000600070008), UINT64_C(0x0009000a000b000c)};
		}
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
		compare_runs(ref, jit, 32);
		C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
	/* 2. Self-loop with loop_defers_vxsat + consecutive 128b [x0, #0/#16] checked_gpr reuse. */
	const uint32_t loop_prog[] = {
		0x3dc00000u, /* ldr q0, [x0, #0] */
		0x3dc00401u, /* ldr q1, [x0, #16] */
		0x6e200ca5u, /* uqadd v5.16b, v5.16b, v0.16b */
		0x0e214826u, /* sqxtn v6.8b, v1.8h */
		0x4e214826u, /* sqxtn2 v6.16b, v1.8h */
		0xf1000442u, /* subs x2, x2, #1 */
		0x54ffff41u, /* b.ne -24 */
		0xd4000001u, /* svc #0 */
	};
	for (unsigned sat = 0; sat < 2; ++sat) {
		c64_engine *ref = c64_test_chain_program(0x40000, loop_prog, C64_COUNT(loop_prog)), *jit;
		C64_REQUIRE(ref);
		ref->profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
		C64_REQUIRE(c64_vm_map(ref->vm, (c64_guest_range){{0x50000}, {C64_PAGE_SIZE}}, 3) == C64_OK);
		uint8_t buf[32] = {0};
		for (unsigned k = 0; k < 16; ++k)
			buf[k] = sat ? 0x60u : 0x05u;
		for (unsigned k = 0; k < 8; ++k) {
			buf[16 + 2 * k] = sat ? 0x90u : 0x20u;
			buf[16 + 2 * k + 1] = 0x00u;
		}
		C64_REQUIRE(c64_vm_write(ref->vm, 0x50000, buf, sizeof(buf), nullptr) == C64_OK);
		ref->context.x[0] = 0x50000;
		ref->context.x[2] = 6;
		C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
		compare_runs(ref, jit, 256);
		C64_CHECK(ref->context.fpsr == jit->context.fpsr);
		C64_CHECK(((jit->context.fpsr >> 27) & 1u) == sat);
		C64_CHECK(!memcmp(ref->context.v, jit->context.v, sizeof(ref->context.v)));
		c64_engine_destroy(ref);
		c64_engine_destroy(jit);
	}
}

static void strict_align_written_sp_fp_load(void) {
	c64_test_begin("C64_STRICT_ALIGN keeps alignment check on SP-based FP load after scalar SP write");
	c64_frozen req = {
		.key = {.abi = C64_NATIVE_ABI,
				.flags = C64_CHAIN | C64_DIRECT_VA | C64_GUARD | C64_STRICT_ALIGN,
				.count = 2,
				.pc = {0x40000},
				.mapping_epoch = 1,
				.generation = 1,
				.source = {0x910007ffu, 0x7d400fe0u}},
		.profile = c64_profile_default(),
	};
	req.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	c64_artifact a = {0};
	c64_guest_pc succ[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&req, &a, succ, &sc) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	bool saw_align_check = false, saw_lhu_6 = false;
	for (uint32_t i = 0; i < a.word_count; ++i) {
		uint32_t w = a.words[i];
		unsigned op = w & 127u, f3 = (w >> 12) & 7u;
		if (op == RV_IMM && f3 == 7u && (w >> 20) == 1u)
			saw_align_check = true;
		if (op == RV_LOAD && f3 == 5u && (w >> 20) == 6u) {
			C64_CHECK(saw_align_check);
			saw_lhu_6 = true;
			break;
		}
	}
	C64_CHECK(saw_lhu_6);
}

static void cmn_adds_adc_fusion(void) {
	c64_test_begin("CMN/ADDS/SUBS + ADC/SBC/ADCS carry fusion emits compact code and matches interpreter");
	c64_frozen req = {
		.key = {.abi = C64_NATIVE_ABI,
				.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_FAST_STORES | C64_DIRECT_VA |
						C64_GUARD | C64_SCALAR_ISA,
				.count = 3,
				.pc = {0x40000},
				.mapping_epoch = 1,
				.generation = 1,
				.source = {0xab01001fu, /* cmn x0, x1 */
							0x9a030042u, /* adc x2, x2, x3 */
							0xeb05009fu}}, /* cmp x4, x5 */
		.profile = c64_profile_default(),
	};
	c64_artifact a = {0};
	c64_guest_pc succ[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&req, &a, succ, &sc) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	/* Fused CMN + ADC + CMP must not branch or unpack flags into NZCV. */
	unsigned branches = 0;
	for (uint32_t i = 0; i < a.word_count; ++i)
		branches += (a.words[i] & 127u) == RV_BRANCH;
	C64_CHECK(branches == 0 && a.word_count <= 24);
	if (!c64_native_available())
		return;
	static const uint32_t progs[][4] = {
		{0xab01001fu, 0x9a030042u, 0xeb05009fu, 0xd4000001u}, /* cmn + adc + cmp */
		{0xab010000u, 0x9a030042u, 0xeb05009fu, 0xd4000001u}, /* adds x0,x0,x1 + adc + cmp */
		{0xeb010000u, 0xda030042u, 0xeb05009fu, 0xd4000001u}, /* subs x0,x0,x1 + sbc + cmp */
		{0x2b010000u, 0x1a030042u, 0xeb05009fu, 0xd4000001u}, /* adds w0,w0,w1 + adc w + cmp */
		{0xab010000u, 0xba030042u, 0xeb05009fu, 0xd4000001u}, /* adds + adcs (dead flags) + cmp */
		{0xab010000u, 0xba030042u, 0xd4000001u, 0xd4000001u}, /* adds + adcs (live flags) */
	};
	static const uint64_t vals[] = {
		0, 1, 0x7fffffffu, 0x80000000u, 0xffffffffu, UINT64_C(0x7fffffffffffffff),
		UINT64_C(0x8000000000000000), UINT64_MAX};
	for (unsigned p = 0; p < C64_COUNT(progs); ++p) {
		unsigned n = p == 5 ? 3u : 4u;
		for (unsigned ia = 0; ia < C64_COUNT(vals); ++ia) {
			for (unsigned ib = 0; ib < C64_COUNT(vals); ++ib) {
				c64_engine *ref = c64_test_chain_program(0x40000, progs[p], n), *jit;
				C64_REQUIRE(ref);
				ref->context.x[0] = vals[ia];
				ref->context.x[1] = vals[ib];
				ref->context.x[2] = vals[(ia + 3u) % C64_COUNT(vals)];
				ref->context.x[3] = vals[(ib + 5u) % C64_COUNT(vals)];
				ref->context.x[4] = vals[ia];
				ref->context.x[5] = vals[ib];
				C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
				compare_runs(ref, jit, 32);
				C64_CHECK(ref->context.nzcv == jit->context.nzcv);
				for (unsigned g = 0; g < 6; ++g)
					C64_CHECK(ref->context.x[g] == jit->context.x[g]);
				c64_engine_destroy(ref);
				c64_engine_destroy(jit);
			}
		}
	}
}

static void cmp_ccmp_select_fusion(void) {
	c64_test_begin("CMP + CCMP + CSET/CSEL fuses branchlessly for both fallback polarities");
	static const uint32_t prog[] = {
		0xeb01007fu, /* cmp x3, x1 */
		0xfa420080u, /* ccmp x4, x2, #0x0, eq */
		0x1a9f97e5u, /* cset w5, hi (fb=false) */
		0x9a898107u, /* csel x7, x8, x9, hi (fb=false) */
		0xeb01007fu, /* cmp x3, x1 */
		0xfa419000u, /* ccmp x0, x1, #0x0, ls */
		0x1a9f87e6u, /* cset w6, ls (fb=true) */
		0x9a89910au, /* csel x10, x8, x9, ls (fb=true) */
		0xeb05009fu, /* cmp x4, x5 (kills flags) */
		0xd4000001u, /* svc #0 */
	};
	c64_frozen req = {
		.key = {.abi = C64_NATIVE_ABI,
				.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_FAST_STORES | C64_DIRECT_VA |
						C64_GUARD | C64_SCALAR_ISA,
				.count = C64_COUNT(prog) - 1u,
				.pc = {0x40000},
				.mapping_epoch = 1,
				.generation = 1},
		.profile = c64_profile_default(),
	};
	memcpy(req.key.source, prog, (C64_COUNT(prog) - 1u) * sizeof(uint32_t));
	c64_artifact a = {0};
	c64_guest_pc succ[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&req, &a, succ, &sc) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	unsigned branches = 0;
	for (uint32_t i = 0; i < a.word_count; ++i)
		branches += (a.words[i] & 127u) == RV_BRANCH;
	C64_CHECK(branches == 0);
	if (!c64_native_available())
		return;
	static const uint64_t vals[] = {0, 1, 7, 42, UINT64_C(0x8000000000000000), UINT64_MAX};
	for (unsigned i0 = 0; i0 < 3; ++i0) {
		for (unsigned i1 = 0; i1 < 3; ++i1) {
			for (unsigned i2 = 0; i2 < 3; ++i2) {
				c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
				C64_REQUIRE(ref);
				ref->context.x[0] = vals[i0 * 2u];
				ref->context.x[1] = vals[2];
				ref->context.x[2] = vals[3];
				ref->context.x[3] = vals[i1 * 2u];
				ref->context.x[4] = vals[i2 * 2u + 1u];
				ref->context.x[8] = UINT64_C(0x1111222233334444);
				ref->context.x[9] = UINT64_C(0x5555666677778888);
				C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
				compare_runs(ref, jit, 32);
				C64_CHECK(ref->context.nzcv == jit->context.nzcv);
				C64_CHECK(ref->context.x[5] == jit->context.x[5]);
				C64_CHECK(ref->context.x[6] == jit->context.x[6]);
				C64_CHECK(ref->context.x[7] == jit->context.x[7]);
				C64_CHECK(ref->context.x[10] == jit->context.x[10]);
				c64_engine_destroy(ref);
				c64_engine_destroy(jit);
			}
		}
	}
}

static void cross_block_add_carry_entry(void) {
	c64_test_begin("cross-block deferred ADDS carry resolves inline in CSET/CSEL/ADC without RV_RESOLVE_FLAGS");
	/* Block 1 (0x40000): adds x0, x0, x1; b 0x4000c
		Block 2 (0x4000c): cset x6, cs; cset x7, cc; csel x8, x2, x3, cs; adc x9, x4, x5; adds x10, x0, x1; svc #0 */
	static const uint32_t prog[] = {
		0xab010000u, /* 0x40000: adds x0, x0, x1 */
		0x14000002u, /* 0x40004: b 0x4000c */
		0xd503201fu, /* 0x40008: nop */
		0x9a9f37e6u, /* 0x4000c: cset x6, cs */
		0x9a9f27e7u, /* 0x40010: cset x7, cc */
		0x9a832048u, /* 0x40014: csel x8, x2, x3, cs */
		0x9a050089u, /* 0x40018: adc x9, x4, x5 */
		0xab01000au, /* 0x4001c: adds x10, x0, x1 */
		0xd4000001u, /* 0x40020: svc #0 */
	};
	/* Verify Block 2 compiles without an unconditional entry JALR to RV_RESOLVE_FLAGS. */
	c64_frozen req = {
		.key = {.abi = C64_NATIVE_ABI,
				.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_FAST_STORES | C64_DIRECT_VA |
						C64_GUARD | C64_SCALAR_ISA,
				.count = 5,
				.pc = {0x4000c},
				.mapping_epoch = 1,
				.generation = 1},
		.profile = c64_profile_default(),
	};
	memcpy(req.key.source, prog + 3, 5 * sizeof(uint32_t));
	c64_artifact a = {0};
	c64_guest_pc succ[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_compile(&req, &a, succ, &sc) == C64_OK);
	C64_REQUIRE(c64_artifact_validate(&a) == C64_OK);
	/* Entry must not emit RV_RESOLVE_FLAGS (-28) in the first 6 words. */
	for (uint32_t i = 0; i < a.word_count && i < 6u; ++i)
		C64_CHECK(!((a.words[i] & 127u) == RV_JALR &&
					((int32_t)a.words[i] >> 20) == RV_RESOLVE_FLAGS));
	if (!c64_native_available())
		return;
	static const uint64_t vals[] = {
		0, 1, UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000), UINT64_MAX};
	for (unsigned ia = 0; ia < C64_COUNT(vals); ++ia) {
		for (unsigned ib = 0; ib < C64_COUNT(vals); ++ib) {
			c64_engine *ref = c64_test_chain_program(0x40000, prog, C64_COUNT(prog)), *jit;
			C64_REQUIRE(ref);
			ref->context.x[0] = vals[ia];
			ref->context.x[1] = vals[ib];
			ref->context.x[2] = UINT64_C(0xaaaaaaaaaaaaaaaa);
			ref->context.x[3] = UINT64_C(0x5555555555555555);
			ref->context.x[4] = vals[(ia + 2u) % C64_COUNT(vals)];
			ref->context.x[5] = vals[(ib + 1u) % C64_COUNT(vals)];
			C64_REQUIRE(clone_jit(ref, &jit, C64_VA_AUTO, C64_PRETRANSLATE_OFF, false));
			compare_runs(ref, jit, 32);
			C64_CHECK(ref->context.nzcv == jit->context.nzcv);
			for (unsigned g = 0; g <= 10u; ++g)
				C64_CHECK(ref->context.x[g] == jit->context.x[g]);
			c64_engine_destroy(ref);
			c64_engine_destroy(jit);
		}
	}
}

void c64_test_rv64(void) {
	formats();
	scalar_extensions();
	selected_idioms();
	compressed();
	rvc_compress_roundtrip();
	opt11a_inline_helpers();
	opt15_fp_and_licm();
	floating_encodings();
	materialization();
	predicates();
	flag_edges();
	spill_across_call();
	integer_pressure();
	scalar_fp_pressure();
	indexed_dot_product();
	inventory();
	helper_flag_before_edge_flags();
	vector_across_portable_slow_and_ivau();
	rvv_to_scalar_fp_fflags_drain();
	edge_flags_dead_select_preserves_operands();
	rvv_vset_vxsat_and_checked_gpr();
	strict_align_written_sp_fp_load();
	cmn_adds_adc_fusion();
	cmp_ccmp_select_fusion();
	cross_block_add_carry_entry();
}
