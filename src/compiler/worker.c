#define _POSIX_C_SOURCE 200809L
#include "compiler/compiler.h"
#include "ipc/wire.h"
#include "base/endian.h"
#include "base/digest.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static bool spawn(c64_worker *w) {
    int pair[2];
    if (!c64_ipc_pair(pair, false))
        return false;
    char *args[] = {(char *)w->path, nullptr};
    bool ok = c64_spawn_channel(w->path, args, pair[1], &w->pid);
    close(pair[1]);
    if (!ok)
        close(pair[0]);
    else {
        w->fd = pair[0];
        w->id = 0;
    }
    return ok;
}
void c64_worker_close(c64_worker *w) {
    if (w->fd >= 0)
        close(w->fd);
    c64_child_reap(w->pid, true);
    w->pid = 0;
    w->fd = -1;
}
c64_status c64_worker_compile(c64_worker *w, const c64_frozen *r, c64_artifact *a) {
    if (w->fd < 0 && !spawn(w))
        return C64_ERR_INTERNAL;
    uint8_t request[C64_FROZEN_MAX];
#ifdef __linux__
    uint8_t response[40];
    const unsigned op = 1;
#else
    uint8_t response[C64_ART_WIRE_MAX];
    const unsigned op = 2;
#endif
    size_t len = c64_freeze_encode(r, request), n;
    c64_control c = {C64_COMPILE, op, (uint64_t)w->pid, ++w->id, C64_OK, false}, reply;
    int fd = -1;
    int timeout = C64_IPC_TIMEOUT;
    const char *test = getenv("CRAFT64_TEST_WORKER_TIMEOUT_MS");
    if (test) {
        char *end;
        unsigned long value = strtoul(test, &end, 10);
        if (*test && !*end && value && value < (unsigned)timeout)
            timeout = (int)value;
    }
    if (!len || !c64_send(w->fd, &c, (c64_byte_span){request, len}, -1, timeout) ||
        !c64_receive(w->fd, &reply, response, sizeof(response), &n, &fd, timeout)) {
        c64_status st = errno == ETIMEDOUT ? C64_ERR_TIMEOUT : C64_ERR_INTERNAL;
        c64_worker_close(w);
        return st;
    }
    bool ok = reply.reply && reply.channel == c.channel && reply.id == c.id && reply.op == c.op &&
              reply.generation == c.generation;
    if (ok && reply.status && !n && fd < 0)
        return reply.status;
    c64_byte_span wire = {0};
#ifdef __linux__
    if (ok && !reply.status && n == sizeof(response) && fd >= 0) {
        uint64_t size = c64_load_le64(response);
        if (size && size <= C64_ART_WIRE_MAX) {
            wire.data = c64_payload_map(fd, (size_t)size);
            wire.size = (size_t)size;
            c64_digest digest;
            ok = wire.data && c64_identity("compiler.reply", 1, wire, &digest) == C64_OK &&
                 !memcmp(digest.bytes, response + 8, 32);
        }
    }
#else
    if (ok && !reply.status && fd < 0)
        wire = (c64_byte_span){response, n};
#endif
    if (fd >= 0)
        close(fd);
    c64_digest id;
    ok = ok && wire.data && c64_artifact_decode(wire, a) == C64_OK &&
         c64_block_identity(&r->key, &id) == C64_OK && !memcmp(id.bytes, a->identity.bytes, 32);
#ifdef __linux__
    if (wire.data)
        munmap((void *)wire.data, wire.size);
#endif
    if (ok)
        return C64_OK;
    c64_worker_close(w);
    return C64_ERR_FORMAT;
}

int c64_worker_serve(int fd) {
    uint64_t id = 0;
    for (;;) {
        c64_control c;
        uint8_t request[C64_FROZEN_MAX], result[C64_ART_WIRE_MAX];
#ifdef __linux__
        uint8_t response[40];
        const unsigned op = 1;
#else
        const unsigned op = 2;
#endif
        size_t n, size = 0;
        if (!c64_receive(fd, &c, request, sizeof(request), &n, nullptr, -1))
            return 0;
        c64_frozen r;
        if (c.channel != C64_COMPILE || c.reply || c.op != op || c.id != ++id ||
            c.generation != (uint64_t)getpid() || !c64_freeze_decode((c64_byte_span){request, n}, &r))
            return 125;
        c64_artifact a;
        c.status = c64_compile_local(&r, &a);
        if (c.status == C64_OK)
            c.status = c64_artifact_encode(&a, result, sizeof(result), &size);
        c.reply = true;
        int right = -1;
        c64_byte_span payload = {0};
#ifdef __linux__
        c64_digest digest;
        if (c.status == C64_OK) {
            c64_byte_span bytes = {result, size};
            right = c64_payload_seal(bytes);
            if (right < 0 || c64_identity("compiler.reply", 1, bytes, &digest) != C64_OK)
                c.status = C64_ERR_INTERNAL;
            else {
                c64_store_le64(response, size);
                memcpy(response + 8, digest.bytes, 32);
                payload = (c64_byte_span){response, sizeof(response)};
            }
        }
#else
        if (c.status == C64_OK)
            payload = (c64_byte_span){result, size};
#endif
        bool ok = c64_send(fd, &c, payload, c.status ? -1 : right, C64_IPC_TIMEOUT);
        if (right >= 0)
            close(right);
        if (!ok)
            return 125;
    }
}
