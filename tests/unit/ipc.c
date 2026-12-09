#define _GNU_SOURCE
#include "test.h"
#include "executor/executor.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static void framing(bool stream) {
    c64_test_begin(stream ? "stream framing and descriptor ownership"
                          : "packet framing and descriptor ownership");
    int pair[2], right;
    C64_REQUIRE(c64_ipc_pair(pair, stream));
    uint8_t body[13] = "sealed bytes", output[13];
    c64_control c = {C64_COMPILE, 1, 7, 3, C64_OK, true}, reply;
    size_t n;
#ifdef __linux__
    int payload = c64_payload_seal((c64_byte_span){body, sizeof(body)});
    C64_REQUIRE(payload >= 0);
    C64_CHECK(pwrite(payload, body, 1, 0) == -1 && ftruncate(payload, 27) == -1);
#else
    int payload = open("/dev/null", O_RDONLY | O_CLOEXEC);
    C64_REQUIRE(payload >= 0);
#endif
    C64_REQUIRE(c64_send(pair[0], &c, (c64_byte_span){body, sizeof(body)}, payload, 1000));
    C64_REQUIRE(c64_receive(pair[1], &reply, output, sizeof(output), &n, &right, 1000));
    C64_REQUIRE(right >= 0 && (fcntl(right, F_GETFD) & FD_CLOEXEC));
    C64_CHECK(n == sizeof(body) && !memcmp(body, output, n) && reply.channel == c.channel && reply.reply &&
              reply.id == 3 && reply.generation == 7);
#ifdef __linux__
    void *mapped = c64_payload_map(right, n);
    C64_REQUIRE(mapped);
    C64_CHECK(!memcmp(mapped, body, n) && !c64_payload_map(right, n + 1));
    munmap(mapped, n);
    int unsealed = memfd_create("craft64-test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    C64_REQUIRE(unsealed >= 0 && write(unsealed, body, sizeof(body)) == (ssize_t)sizeof(body));
    C64_CHECK(!c64_payload_map(unsealed, n));
    C64_REQUIRE(!fcntl(unsealed, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK));
    C64_CHECK(!c64_payload_map(unsealed, n));
    close(unsealed);
#endif
    close(right);
    uint8_t header[C64_CONTROL_BYTES];
    c64_control_encode(&c, 0, header);
    struct iovec iov = {header, sizeof(header)};
    alignas(struct cmsghdr) char rights[CMSG_SPACE(2 * sizeof(int))] = {0};
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = rights, .msg_controllen = sizeof(rights)};
    struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(2 * sizeof(int));
    int excess[2] = {payload, payload};
    memcpy(CMSG_DATA(h), excess, sizeof(excess));
    C64_REQUIRE(sendmsg(pair[0], &msg, 0) == (ssize_t)sizeof(header));
    C64_CHECK(!c64_receive(pair[1], &reply, output, sizeof(output), &n, &right, 1000) && right == -1);
    C64_REQUIRE(c64_send(pair[0], &c, (c64_byte_span){0}, payload, 1000));
    C64_CHECK(!c64_receive(pair[1], &reply, output, sizeof(output), &n, nullptr, 1000));
    close(payload);
    c64_control_encode(&c, 12, header);
    C64_REQUIRE(write(pair[0], header, sizeof(header)) == sizeof(header));
    close(pair[0]);
    C64_CHECK(!c64_receive(pair[1], &reply, output, sizeof(output), &n, &right, 1000));
    close(pair[1]);
}
static void codecs(void) {
    c64_test_begin("run event, canonical context and finalize wire validation");
    c64_guest_context ctx = {.pc = {0x40008}, .v = {[31] = {UINT64_MAX, 33}}, .nzcv = 0xb0000000}, decoded;
    c64_report_view event = {.pc = ctx.pc,
                             .origin_pc = {0x40004},
                             .kind = C64_EXIT_SYSCALL,
                             .svc_immediate = 3,
                             .instructions = 17,
                             .encoding = 0xd4000061,
                             .has_instruction = true},
                    v;
    uint8_t bytes[C64_RUN_BYTES];
    c64_budget budget;
    C64_REQUIRE(c64_run_encode((c64_budget){true, 22}, &ctx, bytes));
    C64_REQUIRE(c64_run_decode((c64_byte_span){bytes, 16 + C64_CONTEXT_WIRE_SIZE}, &budget, &decoded));
    C64_CHECK(budget.present && budget.instructions == 22 && decoded.v[31].hi == 33);
    C64_REQUIRE(c64_event_encode(event, &ctx, bytes));
    C64_REQUIRE(c64_event_decode((c64_byte_span){bytes, sizeof(bytes)}, &v, &decoded));
    C64_CHECK(v.instructions == 17 && v.kind == event.kind && v.svc_immediate == 3 && v.has_instruction);
    bytes[55] = 1;
    C64_CHECK(!c64_event_decode((c64_byte_span){bytes, sizeof(bytes)}, &v, &decoded));
    c64_jit_stats stats = {.aot_installs = 17, .cache_hits = 19, .vector_configs = 3, .compiled_blocks = 9},
                  after;
    size_t n = c64_stats_encode(&stats, bytes);
    C64_REQUIRE(c64_stats_decode((c64_byte_span){bytes, n}, &after));
    C64_CHECK(!memcmp(&stats, &after, sizeof(stats)));
    bytes[12]++;
    C64_CHECK(!c64_stats_decode((c64_byte_span){bytes, n}, &after));
}
static void poison(unsigned variant) {
    const char *cases[] = {"wrong reply id", "stale generation", "malformed payload",
                           "disconnect",     "timeout",          "over-budget retirement"};
    c64_test_begin(cases[variant]);
    int pair[2];
    C64_REQUIRE(c64_ipc_pair(pair, false));
    c64_remote r = {.fd = pair[0], .timeout = 25, .generation = 9, .id = 4};
    uint32_t word = 0xd4000001;
    c64_engine *e = c64_test_chain_program(0x40000, &word, 1);
    C64_REQUIRE(e);
    c64_guest_context before = e->context, changed = before;
    changed.x[5] = 13;
    c64_report_view event = {
        .pc = changed.pc, .instructions = variant == 5 ? 3 : 1, .kind = C64_EXIT_SYSCALL};
    uint8_t bytes[C64_RUN_BYTES];
    C64_REQUIRE(c64_event_encode(event, &changed, bytes));
    if (variant == 2)
        bytes[56] = 1;
    c64_control answer = {C64_RUN, 1, variant == 1 ? 10 : 9, variant == 0 ? 6 : 5, C64_OK, true};
    if (variant < 3 || variant == 5)
        C64_REQUIRE(c64_send(pair[1], &answer, (c64_byte_span){bytes, sizeof(bytes)}, -1, 1000));
    if (variant == 3)
        close(pair[1]);
    C64_CHECK(c64_remote_run(&r, e, (c64_budget){true, 2}).kind == C64_EXIT_INTERNAL && r.poisoned &&
              r.fd < 0);
    C64_CHECK(!memcmp(&before, &e->context, sizeof(before)));
    c64_jit_stats stats;
    C64_CHECK(c64_remote_finalize(&r, &stats) != C64_OK && r.poisoned);
    if (variant != 3)
        close(pair[1]);
    c64_remote_close(&r);
    c64_engine_destroy(e);
}
static void session(bool stale) {
    c64_test_begin(stale ? "stale executor mapping epoch poisons session"
                         : "post-fork map, run and finalize");
    uint32_t words[] = {0x91000400, 0xd4000001};
    c64_engine *e = c64_test_chain_program(0x40000, words, 2);
    C64_REQUIRE(e);
    c64_remote r;
    c64_run_config cfg = c64_run_config_default();
    cfg.engine = C64_ENGINE_INTERP;
    C64_REQUIRE(c64_executor_start(&r, e, &cfg, nullptr, nullptr) == C64_OK);
    c64_guest_range region = {{0x56000}, {4096}};
    if (stale) {
        C64_CHECK(c64_remote_map(&r, C64_MAP_NEW, region, 3, e->vm->mapping_epoch + 1) != C64_OK &&
                  r.poisoned);
    } else {
        C64_REQUIRE(c64_exec_map(e->vm, region, 3) == C64_OK);
        uint64_t data = UINT64_C(0x0807060504030201), result = 0;
        C64_REQUIRE(c64_exec_write(e->vm, region.start.value, &data, 8, nullptr) == C64_OK);
        C64_CHECK(c64_exec_read(e->vm, region.start.value, &result, 8, nullptr) == C64_OK &&
                  result == data);
        c64_report_view v = c64_remote_run(&r, e, (c64_budget){true, 3});
        C64_CHECK(v.kind == C64_EXIT_SYSCALL && v.instructions == 2 && e->context.x[0] == 1);
        c64_jit_stats stats;
        C64_CHECK(c64_remote_finalize(&r, &stats) == C64_OK && r.finalized && !stats.compiled_blocks);
    }
    c64_remote_close(&r);
    c64_engine_destroy(e);
}
void c64_test_ipc(void) {
    framing(false);
    framing(true);
    codecs();
    for (unsigned i = 0; i < 6; ++i)
        poison(i);
    session(false);
    session(true);
}
