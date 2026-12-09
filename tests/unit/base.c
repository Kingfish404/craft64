#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "host/linux/host.h"
#include "craft64/craft64.h"
#include "base/arena.h"
#include "base/checked.h"
#include "base/digest.h"
#include "base/endian.h"
#include "cli/options.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void types_and_arithmetic(void) {
    c64_test_begin("typed ranges and status codes");
    static_assert(sizeof(c64_guest_address) == 8 && sizeof(c64_guest_pc) == 8);
    static_assert(sizeof(c64_byte_count) == 8 && sizeof(c64_page_number) == 8);
    static_assert(sizeof(c64_slot) == 4 && sizeof(c64_code_offset) == 4);
    c64_guest_range range;
    C64_CHECK(c64_range_make((c64_guest_address){UINT64_MAX}, (c64_byte_count){0}, &range) == C64_OK);
    C64_CHECK(c64_range_make((c64_guest_address){1}, (c64_byte_count){UINT64_MAX}, &range) == C64_ERR_OVERFLOW);
    C64_CHECK(range.start.value == UINT64_MAX && range.size.value == 0);
    C64_CHECK(c64_range_make((c64_guest_address){0}, (c64_byte_count){1}, nullptr) == C64_ERR_ARGUMENT);
    C64_CHECK(c64_page_of((c64_guest_address){4095}).value == 0);
    C64_CHECK(c64_page_of((c64_guest_address){4096}).value == 1);
    for (unsigned i = 0; i <= C64_ERR_INTERNAL; ++i)
        C64_CHECK(strcmp(c64_status_string((c64_status)i), "unknown_status") != 0);
    C64_CHECK(strcmp(c64_status_string((c64_status)99), "unknown_status") == 0);

    c64_test_begin("checked arithmetic boundaries");
    uint64_t value = 123;
    C64_CHECK(!c64_add_u64(UINT64_MAX, 1, &value) && value == 123);
    C64_CHECK(c64_add_u64(UINT64_MAX - 1, 1, &value) && value == UINT64_MAX);
    C64_CHECK(c64_mul_u64(UINT64_MAX, 0, &value) && value == 0);
    C64_CHECK(c64_mul_u64(UINT64_MAX, 1, &value) && value == UINT64_MAX);
    C64_CHECK(!c64_mul_u64(UINT64_MAX / 2 + 1, 2, &value) && value == UINT64_MAX);
    size_t bytes = 17;
    C64_CHECK(!c64_add_size(1, SIZE_MAX, &bytes) && bytes == 17);
    C64_CHECK(c64_add_size(0, SIZE_MAX, &bytes) && bytes == SIZE_MAX);
    C64_CHECK(!c64_mul_size(2, SIZE_MAX, &bytes) && bytes == SIZE_MAX);
    C64_CHECK(c64_mul_size(0, SIZE_MAX, &bytes) && bytes == 0);
    C64_CHECK(!c64_align_size(SIZE_MAX, 64, &bytes) && bytes == 0);
    C64_CHECK(!c64_align_size(32, 0, &bytes) && !c64_align_size(32, 3, &bytes));
    C64_CHECK(c64_align_size(65, 64, &bytes) && bytes == 128);
    C64_CHECK(c64_align_size(128, 64, &bytes) && bytes == 128);
}

static void endian_and_arena(void) {
    c64_test_begin("unaligned little-endian reads and writes");
    uint8_t data[10] = {0};
    c64_store_le64(data + 1, UINT64_C(0x0123456789abcdef));
    const uint8_t expected[] = {0, 0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01, 0};
    C64_CHECK(memcmp(expected, data, sizeof(data)) == 0);
    C64_CHECK(c64_load_le16(data + 1) == 0xcdef);
    C64_CHECK(c64_load_le32(data + 2) == 0x6789abcd);
    C64_CHECK(c64_load_le64(data + 1) == UINT64_C(0x0123456789abcdef));
    c64_store_le32(data + 2, 0x87654321);
    c64_store_le16(data + 6, 0xfedc);
    C64_CHECK(c64_load_le64(data + 1) == UINT64_C(0x01fedc87654321ef));

    c64_test_begin("arena alignment, marks, exhaustion and reuse");
    alignas(64) uint8_t storage[257];
    c64_arena arena;
    C64_CHECK(c64_arena_init(&arena, nullptr, 1) == C64_ERR_ARGUMENT);
    C64_CHECK(c64_arena_init(&arena, nullptr, 0) == C64_OK);
    C64_CHECK(c64_arena_alloc(&arena, 1, 1, 1) == nullptr);
    C64_REQUIRE(c64_arena_init(&arena, storage + 1, 255) == C64_OK);
    C64_CHECK(c64_arena_alloc(&arena, 3, 5, 1) == storage + 1);
    const size_t mark = c64_arena_mark(&arena);
    for (size_t alignment = 1; alignment <= 128; alignment *= 2) {
        uint8_t *p = c64_arena_alloc(&arena, 1, 9, alignment);
        C64_REQUIRE(p != nullptr);
        C64_CHECK((uintptr_t)p % alignment == 0 && p >= storage + 16 && p + 9 <= storage + 256);
        memset(p, 0xf0, 9);
        C64_CHECK(c64_arena_rewind(&arena, mark));
    }
    C64_CHECK(!c64_arena_rewind(&arena, mark + 1));
    C64_CHECK(c64_arena_alloc(&arena, SIZE_MAX, 2, 1) == nullptr);
    C64_CHECK(c64_arena_alloc(&arena, 1, SIZE_MAX, 64) == nullptr);
    C64_CHECK(c64_arena_alloc(&arena, 0, 1, 1) == nullptr);
    C64_CHECK(c64_arena_alloc(&arena, 1, 0, 1) == nullptr);
    C64_CHECK(c64_arena_alloc(&arena, 1, 1, 3) == nullptr);
    C64_CHECK(c64_arena_alloc(&arena, 1, 1, 0) == nullptr);
    C64_CHECK(c64_arena_mark(&arena) == mark);
    c64_arena_reset(&arena);
    C64_CHECK(c64_arena_alloc(&arena, 255, 1, 1) == storage + 1);
    C64_CHECK(c64_arena_alloc(&arena, 1, 1, 1) == nullptr && arena.used == 255);
}

static bool digest_matches(const c64_digest *digest, const char *expected) {
    char hex[65];
    c64_digest_hex(digest, hex);
    return strcmp(hex, expected) == 0;
}

static void hashing(void) {
    static const struct { const char *input, *digest; } vectors[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
        { "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
          "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1" }
    };
    c64_digest digest;
    c64_sha256 hash;
    for (size_t i = 0; i < C64_COUNT(vectors); ++i) {
        c64_test_begin("SHA-256 NIST short and multiblock vector");
        const c64_byte_span span = { (const uint8_t *)vectors[i].input, strlen(vectors[i].input) };
        C64_REQUIRE(c64_sha256_bytes(span, &digest) == C64_OK);
        C64_CHECK(digest_matches(&digest, vectors[i].digest));
        c64_sha256_init(&hash);
        for (size_t j = 0; j < span.size; ++j)
            C64_CHECK(c64_sha256_update(&hash, (c64_byte_span){span.data + j, 1}) == C64_OK);
        c64_sha256_final(&hash, &digest);
        C64_CHECK(digest_matches(&digest, vectors[i].digest));
    }
    c64_test_begin("SHA-256 NIST million-a vector");
    uint8_t chunk[1000];
    memset(chunk, 'a', sizeof(chunk));
    c64_sha256_init(&hash);
    for (size_t i = 0; i < 1000; ++i)
        C64_CHECK(c64_sha256_update(&hash, (c64_byte_span){chunk, sizeof(chunk)}) == C64_OK);
    c64_sha256_final(&hash, &digest);
    C64_CHECK(digest_matches(&digest, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));

    c64_test_begin("SHA-256 padding boundaries and length overflow");
    static const struct { size_t length; const char *digest; } boundaries[] = {
        {55, "463eb28e72f82e0a96c0a4cc53690c571281131f672aa229e0d45ae59b598b59"},
        {56, "da2ae4d6b36748f2a318f23e7ab1dfdf45acdc9d049bd80e59de82a60895f562"},
        {63, "29af2686fd53374a36b0846694cc342177e428d1647515f078784d69cdb9e488"},
        {64, "fdeab9acf3710362bd2658cdc9a29e8f9c757fcf9811603a8c447cd1d9151108"},
        {65, "4bfd2c8b6f1eec7a2afeb48b934ee4b2694182027e6d0fc075074f2fabb31781"}
    };
    for (size_t i = 0; i < 65; ++i) chunk[i] = (uint8_t)i;
    for (size_t i = 0; i < C64_COUNT(boundaries); ++i) {
        C64_CHECK(c64_sha256_bytes((c64_byte_span){chunk, boundaries[i].length}, &digest) == C64_OK);
        C64_CHECK(digest_matches(&digest, boundaries[i].digest));
    }
    hash.byte_count = UINT64_MAX / 8;
    C64_CHECK(c64_sha256_update(&hash, (c64_byte_span){chunk, 1}) == C64_ERR_OVERFLOW);
    C64_CHECK(c64_sha256_update(&hash, (c64_byte_span){nullptr, 1}) == C64_ERR_ARGUMENT);
    C64_CHECK(c64_sha256_update(&hash, (c64_byte_span){nullptr, 0}) == C64_OK);

    c64_test_begin("framed SHA-256 identities");
    const c64_byte_span abc = {(const uint8_t *)"abc", 3};
    C64_REQUIRE(c64_identity("unit", 2, abc, &digest) == C64_OK);
    C64_CHECK(digest_matches(&digest, "8f1d175819385870dfca67f7007c665614cd296187484c6f90663a079905acc2"));
    c64_digest other;
    C64_CHECK(c64_identity("unita", 2, (c64_byte_span){abc.data + 1, 2}, &other) == C64_OK);
    C64_CHECK(memcmp(&other, &digest, sizeof(other)) != 0);
    C64_CHECK(c64_identity("unit", 3, abc, &other) == C64_OK);
    C64_CHECK(memcmp(&other, &digest, sizeof(other)) != 0);
    C64_CHECK(c64_identity("", 2, abc, &other) == C64_ERR_ARGUMENT);
    C64_CHECK(c64_identity("unit", 2, (c64_byte_span){nullptr, 1}, &other) == C64_ERR_ARGUMENT);
}

static void profiles(void) {
    c64_test_begin("guest profile identity and validation");
    c64_guest_profile p = c64_profile_default();
    C64_CHECK(p.schema == 1 && p.features == C64_FEATURE_BASE && p.va_bits == 48);
    C64_CHECK(p.arch == C64_ARCH_AARCH64 && p.byte_order == C64_LITTLE_ENDIAN && p.page_size == 4096);
    c64_digest baseline, other;
    C64_REQUIRE(c64_profile_identity(&p, &baseline) == C64_OK);
    C64_CHECK(digest_matches(&baseline, "309d88cd731e630c19c04a16b1d2d67bbd9671b7986fee51b99d1b905fb413fe"));
    p.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
    C64_CHECK(c64_profile_supports(&p, C64_FEATURE_FP | C64_FEATURE_NEON));
    C64_CHECK(c64_profile_identity(&p, &other) == C64_OK && memcmp(&other, &baseline, sizeof(other)) != 0);
    p = c64_profile_default();
    for (unsigned va = 38; va <= 53; ++va) {
        p.va_bits = (uint8_t)va;
        C64_CHECK((c64_profile_validate(&p) == C64_OK) == (va >= 39 && va <= 52));
    }
    p = c64_profile_default();
    p.features = C64_FEATURE_FP;
    C64_CHECK(c64_profile_validate(&p) == C64_ERR_ARGUMENT);
    p.features = 9;
    C64_CHECK(c64_profile_validate(&p) == C64_ERR_UNSUPPORTED);
    p = c64_profile_default(); p.schema++;
    C64_CHECK(c64_profile_identity(&p, &other) == C64_ERR_UNSUPPORTED);
    p = c64_profile_default(); p.page_size = 16384;
    C64_CHECK(c64_profile_validate(&p) == C64_ERR_UNSUPPORTED);
    p = c64_profile_default(); p.byte_order = (c64_byte_order)2;
    C64_CHECK(c64_profile_validate(&p) == C64_ERR_UNSUPPORTED);
    p = c64_profile_default(); p.arch = (c64_guest_arch)0;
    C64_CHECK(c64_profile_validate(&p) == C64_ERR_UNSUPPORTED);
    C64_CHECK(c64_profile_validate(nullptr) == C64_ERR_ARGUMENT);
}

static void contexts(void) {
    c64_test_begin("canonical context layout and little-endian record");
    static_assert(alignof(c64_guest_context) == 64 && sizeof(c64_guest_context) == 832);
    static_assert(offsetof(c64_guest_context, v[31].hi) == 776);
    static_assert(offsetof(c64_guest_context, x[30]) == 240);
    c64_guest_context ctx, decoded;
    C64_REQUIRE(c64_context_init(&ctx, (c64_guest_pc){0x1234}) == C64_OK);
    C64_CHECK((uintptr_t)&ctx % 64 == 0 && ctx.pc.value == 0x1234 && ctx.nzcv == 0);
    for (size_t i = 0; i < 31; ++i) {
        C64_CHECK(ctx.x[i] == 0);
        ctx.x[i] = UINT64_C(0xffeeddaa77660000) + i;
    }
    for (size_t i = 0; i < 32; ++i) {
        C64_CHECK(ctx.v[i].lo == 0 && ctx.v[i].hi == 0);
        ctx.v[i] = (c64_vector128){UINT64_MAX - i, UINT64_C(0x0102030405060708) + i};
    }
    ctx.sp = 0x6789; ctx.nzcv = 0xb0000000;
    ctx.fpcr = 0x00c00000; ctx.fpsr = 0x08000001; ctx.tpidr_el0 = 0xaabbccdd;
    ctx.pending_signals = 3; ctx.exclusive_address = 0x4321;
    ctx.fp_mode_epoch = 45; ctx.invalidation_epoch = 67;
    uint8_t wire[C64_CONTEXT_WIRE_SIZE + 2];
    memset(wire, 0xac, sizeof(wire));
    uint8_t *p = wire + 1;
    C64_CHECK(c64_context_encode(&ctx, p, C64_CONTEXT_WIRE_SIZE - 1) == C64_ERR_CAPACITY && p[0] == 0xac);
    C64_REQUIRE(c64_context_encode(&ctx, p, C64_CONTEXT_WIRE_SIZE) == C64_OK);
    C64_CHECK(wire[0] == 0xac && wire[sizeof(wire) - 1] == 0xac);
    C64_CHECK(memcmp(p, "C64VCTX", 8) == 0 && c64_load_le64(p + 8) == 1);
    C64_CHECK(c64_load_le64(p + 16) == ctx.x[0] && c64_load_le64(p + 256) == ctx.x[30]);
    C64_CHECK(c64_load_le64(p + 264) == ctx.sp && c64_load_le64(p + 272) == ctx.pc.value);
    C64_CHECK(c64_load_le64(p + 280) == 0xb);
    for (size_t i = 0; i < 32; ++i) {
        C64_CHECK(c64_load_le64(p + 288 + 16 * i) == ctx.v[i].lo);
        C64_CHECK(c64_load_le64(p + 296 + 16 * i) == ctx.v[i].hi);
    }
    C64_CHECK(c64_load_le32(p + 800) == ctx.fpcr && c64_load_le32(p + 804) == ctx.fpsr);
    C64_CHECK(c64_load_le64(p + 808) == ctx.tpidr_el0 && c64_load_le64(p + 816) == ctx.pending_signals);
    C64_CHECK(c64_load_le64(p + 824) == ctx.exclusive_address && c64_load_le64(p + 832) == 45);
    C64_CHECK(c64_load_le64(p + 840) == 67);
    const c64_byte_span record = {p, C64_CONTEXT_WIRE_SIZE};
    C64_REQUIRE(c64_context_decode(record, &decoded) == C64_OK);
    uint8_t roundtrip[C64_CONTEXT_WIRE_SIZE];
    C64_REQUIRE(c64_context_encode(&decoded, roundtrip, sizeof(roundtrip)) == C64_OK);
    C64_CHECK(memcmp(roundtrip, p, sizeof(roundtrip)) == 0);

    c64_test_begin("context rejection preserves last valid state");
    decoded.x[0] = 12345;
    static const size_t corrupt[] = {0, 7, 8, 9, 10, 15, 280, 281, 287};
    for (size_t i = 0; i < C64_COUNT(corrupt); ++i) {
        p[corrupt[i]] ^= 0x80;
        C64_CHECK(c64_context_decode(record, &decoded) != C64_OK && decoded.x[0] == 12345);
        p[corrupt[i]] ^= 0x80;
    }
    for (size_t i = 0; i < record.size; ++i)
        C64_CHECK(c64_context_decode((c64_byte_span){p, i}, &decoded) == C64_ERR_FORMAT);
    C64_CHECK(c64_context_decode((c64_byte_span){p, record.size + 1}, &decoded) == C64_ERR_FORMAT);
    p[272] |= 1;
    C64_CHECK(c64_context_decode(record, &decoded) == C64_ERR_ALIGNMENT && decoded.x[0] == 12345);
    C64_CHECK(c64_context_init(&ctx, (c64_guest_pc){3}) == C64_ERR_ALIGNMENT && ctx.pc.value == 0x1234);
    ctx.nzcv |= 1;
    C64_CHECK(c64_context_validate(&ctx) == C64_ERR_FORMAT);
    C64_CHECK(c64_context_encode(&ctx, roundtrip, sizeof(roundtrip)) == C64_ERR_FORMAT);
}

static void cli_options(void) {
    c64_test_begin("CLI defaults, worker sizing and guest argument boundary");
    c64_cli_options options;
    char *args[] = {"craft64", "guest", "--help", "--compiler", "process", "--", ""};
    C64_REQUIRE(c64_cli_parse((int)C64_COUNT(args), args, nullptr, 32, &options) == 0);
    C64_CHECK(options.image.argc == 6 && options.image.argv == args + 1);
    C64_CHECK(options.run.engine == C64_ENGINE_AUTO && !options.run.budget.present);
    C64_CHECK(options.run.compiler == C64_COMPILER_LOCAL && options.run.executor == C64_EXECUTOR_LOCAL);
    C64_CHECK(options.run.pretranslate == C64_PRETRANSLATE_ENTRY && options.run.compiler_workers == 4);
    C64_CHECK(options.run.loader_repeat == 1 && options.run.cache_mode != C64_CACHE_DIRECTORY);
    C64_CHECK(options.run.cache_bytes == 268435456 && !options.run.jit_stats && !options.run.loader_timing);
    for (uint32_t i = 0; i <= 16; ++i) {
        uint32_t normal = i <= 3 ? 1 : i - 2;
        if (normal > 4) normal = 4;
        C64_CHECK(c64_worker_count(C64_PRETRANSLATE_OFF, i) == normal);
        C64_CHECK(c64_worker_count(C64_PRETRANSLATE_AOT, i) == (i == 0 ? 1 : i > 8 ? 8 : i));
    }

    c64_test_begin("CLI values, repeated flags, explicit delimiter and environment precedence");
    char *all[] = {
        "craft64", "--compiler-worker", "worker", "--compiler", "process", "--executor", "process",
        "--engine", "jit", "--engine", "interp", "--loader-repeat", "0003", "--rootfs", "my root",
        "--compiler-workers", "64", "--jit-stats", "--loader-timing", "--jit-pretranslate", "aot",
        "--max-instructions", "0", "--artifact-cache", "off", "--", "--guest", "--executor", "local"
    };
    char *env[] = {"CRAFT64_ARTIFACT_CACHE=other", "CRAFT64_ARTIFACT_CACHE_BYTES=0", "CRAFT64_COMPILER_FD=0",
        "CRAFT64_SYSCALL_TRACE=", "CRAFT64_TEST_WORKER=test-worker", "CRAFT64_JIT_PERF_MAP=0",
        "CRAFT64_JIT_PERF_DUMP=", "CRAFT64_JIT_REGION_DIAGNOSTICS=", "CRAFT64_JIT_HOT_MESH_DIAGNOSTICS=1",
        "XDG_RUNTIME_DIR=/runtime", nullptr};
    C64_REQUIRE(c64_cli_parse((int)C64_COUNT(all), all, env, 1, &options) == 0);
    C64_CHECK(options.run.compiler == C64_COMPILER_PROCESS && options.run.executor == C64_EXECUTOR_PROCESS);
    C64_CHECK(strcmp(options.run.compiler_worker, "worker") == 0 && options.run.compiler_workers == 64);
    C64_CHECK(options.run.engine == C64_ENGINE_INTERP && options.run.pretranslate == C64_PRETRANSLATE_AOT);
    C64_CHECK(options.run.jit_stats && options.run.loader_timing && options.run.loader_repeat == 3);
    C64_CHECK(options.run.budget.present && options.run.budget.instructions == 0);
    C64_CHECK(options.run.cache_mode == C64_CACHE_OFF && options.run.cache_directory == nullptr);
    C64_CHECK(options.run.cache_bytes == 0 && options.default_cache[0] == '\0');
    C64_CHECK(options.run.syscall_trace && options.run.hot_mesh_diagnostics && options.run.region_diagnostics);
    C64_CHECK(options.run.perf_map && options.run.perf_dump && options.compiler_fd == 0);
    C64_CHECK(strcmp(options.test_worker, "test-worker") == 0);
    C64_CHECK(strcmp(options.image.rootfs, "my root") == 0 && options.image.argc == 3);
    C64_CHECK(options.image.argv == all + C64_COUNT(all) - 3 && options.image.envp != env);
    size_t kept = 0;
    for (size_t i = 0; env[i] != nullptr; ++i) {
        if (i != 2 && i != 4) C64_CHECK(options.image.envp[kept++] == env[i]);
    }
    C64_CHECK(options.image.envp[kept] == nullptr);
    c64_cli_options_destroy(&options);
    char *cache[] = {"craft64", "--artifact-cache", "cli-cache", "guest"};
    C64_REQUIRE(c64_cli_parse(4, cache, env, 1, &options) == 0);
    C64_CHECK(strcmp(options.run.cache_directory, "cli-cache") == 0);
    c64_cli_options_destroy(&options);
    C64_REQUIRE(c64_cli_parse(2, args, env, 1, &options) == 0);
    C64_CHECK(options.run.cache_mode == C64_CACHE_DIRECTORY && strcmp(options.run.cache_directory, "other") == 0);
    c64_cli_options_destroy(&options);

    c64_test_begin("CLI environment defaults, invalid budget fallback and presence switches");
    char *defaults[] = {"XDG_RUNTIME_DIR=/test-run", "CRAFT64_ARTIFACT_CACHE_BYTES=+1",
                        "CRAFT64_JIT_PERF_DUMP=1", nullptr};
    C64_REQUIRE(c64_cli_parse(2, args, defaults, 1, &options) == 0);
    C64_CHECK(options.run.cache_mode != C64_CACHE_DIRECTORY);
    C64_CHECK(options.run.cache_bytes == 268435456 && !options.run.perf_dump && !options.run.syscall_trace);
    char *empty[] = {"CRAFT64_ARTIFACT_CACHE=", "CRAFT64_ARTIFACT_CACHE_BYTES=18446744073709551615", nullptr};
    C64_REQUIRE(c64_cli_parse(2, args, empty, 1, &options) == 0);
    C64_CHECK(options.run.cache_mode == C64_CACHE_OFF && options.run.cache_bytes == UINT64_MAX);
    empty[0] = "CRAFT64_ARTIFACT_CACHE=off";
    empty[1] = "CRAFT64_ARTIFACT_CACHE_BYTES=18446744073709551616";
    C64_REQUIRE(c64_cli_parse(2, args, empty, 1, &options) == 0);
    C64_CHECK(options.run.cache_mode == C64_CACHE_OFF && options.run.cache_bytes == 268435456);
    char *invalid_fd[] = {"CRAFT64_COMPILER_FD=-1", nullptr};
    C64_CHECK(c64_cli_parse(2, args, invalid_fd, 1, &options) == 2);
    char *help[] = {"craft64", "--help"};
    C64_CHECK(c64_cli_parse(2, help, invalid_fd, 1, &options) == 0 && options.action == C64_CLI_HELP);
    help[1] = "--version";
    C64_CHECK(c64_cli_parse(2, help, nullptr, 1, &options) == 0 && options.action == C64_CLI_VERSION);

    c64_test_begin("CLI invalid values, missing parameters and private session pairing");
    static const struct { char *flag, *bad; } bad_values[] = {
        {"--engine","auto "}, {"--compiler","thread"}, {"--executor","remote"}, {"--jit-pretranslate","on"},
        {"--compiler-workers","0"}, {"--compiler-workers","65"}, {"--compiler-workers","2.5"},
        {"--loader-repeat","0"}, {"--max-instructions",""}, {"--max-instructions","-1"},
        {"--max-instructions","+1"}, {"--max-instructions"," 2"}, {"--max-instructions","0xff"},
        {"--max-instructions","18446744073709551616"}, {"--rootfs",""}, {"--compiler-worker",""},
        {"--craft64-internal-executor-control-fd","2147483648"}, {"--craft64-internal-executor-generation","0"}
    };
    for (size_t i = 0; i < C64_COUNT(bad_values); ++i) {
        char *bad[] = {"craft64", bad_values[i].flag, bad_values[i].bad, "guest"};
        C64_CHECK(c64_cli_parse(4, bad, nullptr, 8, &options) == 2 && options.error != nullptr);
        C64_CHECK(c64_cli_parse(2, bad, nullptr, 8, &options) == 2 && options.error_option == bad[1]);
    }
    char *private_args[] = {"craft64", "--craft64-internal-executor-control-fd", "0",
        "--craft64-internal-executor-generation", "18446744073709551615", "--executor", "local", "guest"};
    C64_REQUIRE(c64_cli_parse(8, private_args, nullptr, 8, &options) == 0);
    C64_CHECK(options.executor_fd == 0 && options.executor_generation == UINT64_MAX);
    private_args[6] = "process";
    C64_CHECK(c64_cli_parse(8, private_args, nullptr, 8, &options) == 125);
    private_args[3] = "guest";
    C64_CHECK(c64_cli_parse(4, private_args, nullptr, 8, &options) == 2);
    private_args[1] = "--craft64-internal-executor-generation"; private_args[2] = "1";
    C64_CHECK(c64_cli_parse(4, private_args, nullptr, 8, &options) == 2);
    char *limit[] = {"craft64", "--max-instructions", "18446744073709551615", "guest"};
    C64_CHECK(c64_cli_parse(4, limit, nullptr, 0, &options) == 0 && options.run.budget.instructions == UINT64_MAX);
    char *worker[] = {"craft64", "--compiler-worker", "explicit", "guest"};
    C64_CHECK(c64_cli_parse(4, worker, nullptr, 1, &options) == 2);
    char *missing[] = {"craft64", "--"};
    C64_CHECK(c64_cli_parse(2, missing, nullptr, 1, &options) == 2);
}

static void loader_contract(void) {
    c64_test_begin("public launch configuration and typed engine exit");
    c64_run_config run = c64_run_config_default();
    char *argv[] = {"nonexistent-image", nullptr};
    c64_image_config image = {.argc = 1, .argv = argv};
    c64_loader *loader;
    C64_CHECK(c64_loader_prepare(&image, &run, &loader) == C64_ERR_NOT_FOUND && loader == nullptr);
    run.engine = C64_ENGINE_JIT;
    C64_CHECK(c64_loader_prepare(&image, &run, &loader) == (c64_native_available() ? C64_ERR_NOT_FOUND : C64_ERR_ENGINE_UNAVAILABLE) && loader == nullptr);
    c64_loader_destroy(loader);
    run.executor = (c64_executor_mode)99;
    C64_CHECK(c64_loader_prepare(&image, &run, &loader) == C64_ERR_ARGUMENT);
    run = c64_run_config_default(); run.loader_repeat = 0;
    C64_CHECK(c64_run_config_validate(&run) == C64_ERR_ARGUMENT);
    run = c64_run_config_default(); run.cache_mode = C64_CACHE_DIRECTORY;
    C64_CHECK(c64_run_config_validate(&run) == C64_ERR_ARGUMENT);
    C64_CHECK(c64_loader_prepare(nullptr, &run, &loader) == C64_ERR_ARGUMENT);
}

static void cli_paths(void) {
    c64_test_begin("private cache directory selection, fallback and worker sibling");
    char parent[] = "/tmp/craft64-unit-XXXXXX";
    C64_REQUIRE(mkdtemp(parent) != nullptr);
    char assignment[96], candidate[96], fallback[96];
    (void)snprintf(assignment, sizeof(assignment), "XDG_RUNTIME_DIR=%s", parent);
    (void)snprintf(candidate, sizeof(candidate), "%s/craft64-cache", parent);
    (void)snprintf(fallback, sizeof(fallback), "/tmp/craft64-cache-%ju", (uintmax_t)geteuid());
    char *env[] = {assignment, nullptr};
    char *args[] = {"./craft64", "--compiler", "process", "guest"};
    c64_cli_options o;
    C64_REQUIRE(c64_cli_parse(4, args, env, 8, &o) == 0);
    C64_CHECK(o.run.cache_mode == C64_CACHE_DEFAULT && strcmp(o.run.cache_directory, candidate) == 0);
    C64_CHECK(access(candidate, F_OK) != 0);
    const char *name = strrchr(o.run.compiler_worker, '/');
    C64_CHECK(name != nullptr && strcmp(name + 1, "craft64-compiler-worker") == 0);
    c64_cli_options_destroy(&o);
    C64_CHECK(mkdir(candidate, 0700) == 0);
    C64_REQUIRE(c64_cli_parse(4, args, env, 8, &o) == 0);
    C64_CHECK(strcmp(o.run.cache_directory, candidate) == 0);
    c64_cli_options_destroy(&o);
    C64_CHECK(chmod(candidate, 0755) == 0);
    C64_REQUIRE(c64_cli_parse(4, args, env, 8, &o) == 0);
    C64_CHECK(o.run.cache_mode == C64_CACHE_OFF || strcmp(o.run.cache_directory, fallback) == 0);
    c64_cli_options_destroy(&o);
    C64_CHECK(rmdir(candidate) == 0 && symlink(parent, candidate) == 0);
    C64_REQUIRE(c64_cli_parse(4, args, env, 8, &o) == 0);
    C64_CHECK(o.run.cache_mode == C64_CACHE_OFF || strcmp(o.run.cache_directory, fallback) == 0);
    c64_cli_options_destroy(&o);
    C64_CHECK(unlink(candidate) == 0 && rmdir(parent) == 0);
}

static void image_hash(void) {
    c64_test_begin("framed image hash across independent byte spans");
    static uint8_t data[131333];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = (uint8_t)(i * 7u + i / 23u);
    c64_byte_span parts[] = {{data, 33}, {nullptr, 0}, {data + 33, sizeof(data) - 33}};
    c64_digest digest, accelerated;
    C64_REQUIRE(c64_sha256_bytes((c64_byte_span){data, sizeof(data)}, &digest) == C64_OK);
    if (c64_host_sha256(parts, C64_COUNT(parts), &accelerated))
        C64_CHECK(!memcmp(digest.bytes, accelerated.bytes, 32));
}
void c64_test_base(void) {
    types_and_arithmetic();
    endian_and_arena();
    hashing();
    image_hash();
    profiles();
    contexts();
    cli_options();
    cli_paths();
    loader_contract();
}
