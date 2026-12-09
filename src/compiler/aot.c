#define _POSIX_C_SOURCE 200809L
#include "compiler/storage.h"
#include "base/digest.h"
#include "base/endian.h"
#include <stdlib.h>
#include <string.h>

enum { VISITED = 8192, WAVE = 16 };
typedef struct {
    uint64_t pcs[VISITED];
    uint16_t slots[2 * VISITED]; /* Queue indices plus one, zero denotes an empty slot. */
    unsigned count;
} plan_queue;

static void enqueue(plan_queue *q, uint64_t pc) {
    if ((pc & 3) || q->count == VISITED)
        return;
    uint64_t hash = (pc >> 2) * UINT64_C(0x9e3779b97f4a7c15);
    unsigned slot = (unsigned)(hash >> 50);
    while (q->slots[slot]) {
        if (q->pcs[q->slots[slot] - 1] == pc)
            return;
        slot = (slot + 1) % (2 * VISITED);
    }
    q->pcs[q->count] = pc;
    q->slots[slot] = (uint16_t)++q->count;
}
static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
c64_status c64_aot_prepare(c64_engine *e, const uint64_t *roots, size_t count) {
    if (!e->jit || !e->jit->backend->aot)
        return C64_OK;
    c64_backend *be = e->jit->backend;
    c64_jit_stats *stats = &e->jit->stats;
    uint64_t started = now();
    plan_queue queue = {0};
    unsigned pos = 0, used = 0, submitted = 0;
    enqueue(&queue, e->context.pc.value);
    for (size_t i = 0; i < count && queue.count < VISITED; ++i)
        enqueue(&queue, roots[i]);
    c64_sha256 hash;
    c64_sha256_init(&hash);
    uint8_t meta[80] = {0};
    memcpy(meta, e->jit->image.bytes, 32);
    memcpy(meta + 32, e->jit->profile.bytes, 32);
    c64_store_le32(meta + 64, e->jit->flags);
    c64_store_le32(meta + 68, C64_NATIVE_ABI);
    c64_store_le32(meta + 72, e->jit->exact);
    c64_store_le32(meta + 76, queue.count);
    if (c64_sha256_update(&hash, (c64_byte_span){meta, sizeof(meta)}) != C64_OK)
        return C64_ERR_INTERNAL;
    for (unsigned i = 0; i < queue.count; ++i) {
        uint8_t pc[8];
        c64_store_le64(pc, queue.pcs[i]);
        if (c64_sha256_update(&hash, (c64_byte_span){pc, 8}) != C64_OK)
            return C64_ERR_INTERNAL;
    }
    c64_digest plan;
    c64_sha256_final(&hash, &plan);
    if (c64_bundle_open(&be->bundle, &be->disk, &plan)) {
        ++stats->aot_index_hits;
        stats->aot_prepare_ns = now() - started;
        return C64_OK;
    }
    c64_record *records = calloc(C64_AOT_LIMIT, sizeof(*records));
    if (!records)
        return C64_ERR_NOMEM;
    c64_status status = C64_OK;
    while (pos < queue.count && submitted < C64_AOT_LIMIT && status == C64_OK) {
        c64_ticket *tickets[WAVE];
        unsigned jobs = 0;
        while (pos < queue.count && jobs < WAVE && submitted < C64_AOT_LIMIT) {
            c64_guest_pc pc = {queue.pcs[pos++]};
            c64_frozen r;
            c64_status st = c64_jit_freeze(e, pc, &r);
            if (st == C64_ERR_UNSUPPORTED) {
                c64_helper h;
                if (c64_helper_classify(r.key.source[0], &h))
                    enqueue(&queue, pc.value + 4);
                continue;
            }
            if (st != C64_OK)
                continue;
            c64_cfg_node node = {.pc = pc};
            c64_jit_discover(&r, &node);
            for (unsigned k = 0; k < node.count; ++k)
                enqueue(&queue, node.successor[k].value);
            if ((r.key.source[r.key.count - 1] & UINT32_C(0xffe0001f)) == UINT32_C(0xd4000001))
                enqueue(&queue, c64_key_pc(&r.key, r.key.count - 1).value + 4);
            status = c64_submit(be->pool, &r, C64_P3, &tickets[jobs]);
            if (status != C64_OK)
                break;
            ++jobs;
            ++submitted;
        }
        for (unsigned i = 0; i < jobs; ++i) {
            const c64_artifact *a;
            c64_status st = c64_ticket_wait(tickets[i], -1, &a);
            if (st == C64_OK && be->process && !c64_baseline_matches(a))
                st = C64_ERR_FORMAT;
            if (st == C64_OK) {
                uint8_t bytes[C64_ART_WIRE_MAX];
                size_t length;
                st = c64_artifact_encode(a, bytes, sizeof(bytes), &length);
                if (st == C64_OK) {
                    uint8_t *data = malloc(length);
                    if (data) {
                        memcpy(data, bytes, length);
                        records[used++] = (c64_record){a->key.pc.value, data, length};
                    } else
                        st = C64_ERR_NOMEM;
                }
            }
            if (st != C64_OK && st != C64_ERR_CAPACITY && st != C64_ERR_UNSUPPORTED)
                status = st;
            c64_ticket_release(tickets[i]);
        }
    }
    stats->aot_requests += submitted;
    stats->compile_requests += submitted;
    if (status == C64_OK && used)
        c64_bundle_build(&be->bundle, &be->disk, &plan, records, used);
    for (unsigned i = 0; i < used; ++i)
        free(records[i].data);
    free(records);
    stats->aot_prepare_ns = now() - started;
    return status;
}
