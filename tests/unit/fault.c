#include "test.h"
#include "../oracle/oracle.h"
#include "jit/frontend.h"
#include "base/endian.h"
#include <string.h>
#include <threads.h>
#include <stdatomic.h>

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
static void zero_branch_provenance(void) {
    c64_test_begin("zero-target indirect branch provenance survives a scheduling boundary");
    const uint32_t words[] = {0xd61f0000}; /* BR X0 */
    for (unsigned jit = 0; jit < 2; ++jit) {
        c64_engine *e = program(words, C64_COUNT(words));
        C64_REQUIRE(e);
        if (jit)
            C64_REQUIRE(enable(e, false, C64_PRETRANSLATE_OFF));
        c64_report_view slice = c64_engine_run(e, (c64_budget){true, 1});
        C64_CHECK(slice.kind == C64_EXIT_LIMIT && slice.instructions == 1 &&
                  e->context.pc.value == 0);
        c64_report_view fault = c64_engine_run(e, (c64_budget){true, 1});
        C64_CHECK(fault.kind == C64_EXIT_FAULT && fault.instructions == 0 && fault.pc.value == 0 &&
                  fault.has_instruction && fault.origin_pc.value == 0x1000 &&
                  fault.encoding == words[0] && fault.fault.address.value == 0);
        c64_engine_destroy(e);
    }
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
    uint32_t helper = 0xd53b4420; /* MRS X0,FPSR */
    e = program(&helper, 1);
    C64_REQUIRE(e && enable(e, true, C64_PRETRANSLATE_OFF));
    e->context.fpsr = 91;
    for (unsigned i = 0; i < 2; ++i) {
        e->context.pc.value = 0x1000;
        C64_CHECK(c64_engine_step(e).instructions == 1 && e->context.x[0] == 91);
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
static void aperture(c64_va_mode mode) {
    const char *names[] = {"auto", "exact VA pair fault with dirty fixed and borrowed registers",
                           "biased VA pair fault with dirty fixed and borrowed registers",
                           "unguarded VA pair fault", "portable pair fault with resident state"};
    c64_test_begin(names[mode]);
    uint32_t words[20];
    const unsigned core[] = {0, 1, 2, 3, 4, 31, 19, 20, 21, 22, 23, 30};
    unsigned n = 0;
    for (unsigned i = 0; i < C64_COUNT(core); ++i) {
        unsigned g = core[i];
        words[n++] = 0x91000400u | (g << 5) | g;
    }
    words[n++] = 0x14000001;
    for (unsigned g = 5; g <= 8; ++g)
        words[n++] = 0x91000400u | (g << 5) | g;
    words[n++] = 0xa8c10440; /* LDP X0,X1,[X2],#16 */
    words[n++] = 0x17fffffb;
    c64_engine *ref = c64_test_chain_program(0x41000 - 13 * 4, words, n), *jit;
    C64_REQUIRE(ref);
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
    if (mode == C64_VA_PORTABLE)
        C64_CHECK(!(flags & C64_DIRECT_VA));
    else {
        C64_REQUIRE(flags & C64_DIRECT_VA);
        C64_CHECK(((flags & C64_BIASED) != 0) == (mode != C64_VA_EXACT));
        C64_CHECK(((flags & C64_GUARD) != 0) == (mode != C64_VA_NO_GUARD));
    }
    c64_jit_block *target;
    C64_REQUIRE(c64_jit_lookup(jit, (c64_guest_pc){0x41000}, false, &target) == C64_OK);
    unsigned residents = 0, borrowed = 0;
    for (unsigned g = 0; g < 32; ++g) {
        residents += target->faults.host[g] != 0;
        borrowed += rv_core[g] != 0 && !target->faults.host[g];
    }
    C64_CHECK(residents == 15 && borrowed > 0);
    c64_report_view a = c64_engine_run(ref, (c64_budget){true, 32});
    c64_report_view b = c64_engine_run(jit, (c64_budget){true, 32});
    C64_CHECK(oracle_same_boundary(ref, jit, a, b));
    C64_CHECK(b.kind == C64_EXIT_FAULT && b.fault.kind == C64_FAULT_PROTECTION &&
              b.fault.address.value == 0x51000 && b.instructions == 17 &&
              jit->context.x[0] == 0xfeedbeef && jit->context.x[2] == 0x50ff8);
    C64_CHECK(jit->jit->stats.chain_hits &&
              jit->jit->stats.direct_faults == (mode == C64_VA_PORTABLE ? 0u : 1u));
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
            rv_decoded d;
            C64_CHECK(rv_decode(c64_load_le32((const uint8_t *)b->faults.points[g].host_pc), &d) &&
                      d.opcode == RV_LOAD && d.f3 == 2 && d.rd == rv_core[g]);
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
    if (!c64_native_available())
        return;
    zero_branch_provenance();
    budgets();
    pair_faults();
    invalidation();
    tlb();
    for (unsigned m = C64_VA_EXACT; m <= C64_VA_PORTABLE; ++m)
        aperture((c64_va_mode)m);
    stale_base();
    signed_pair();
    indexed_bounds();
    concurrent_faults();
}
