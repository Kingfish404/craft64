#define _POSIX_C_SOURCE 200809L
#include "runtime/aot/aot.h"
#include "compile/pool/compiler.h"
#include "runtime/jit/jit.h"
#include "core/base/digest.h"
#include "core/base/monotonic.h"
#include "core/base/endian.h"
#include <stdlib.h>
#include <string.h>

enum { VISITED = 8192, WINDOW = 16, HOT_SPAN = 4096 };
typedef struct {
	uint64_t pcs[VISITED];
	uint16_t slots[2 * VISITED]; /* Queue indices plus one, zero denotes an empty slot. */
	uint16_t hot[VISITED];       /* LIFO stack of intra-region trace indices (0-based into pcs). */
	uint8_t dispatched[VISITED]; /* 1 once popped for freeze/submit. */
	unsigned count;
	unsigned hot_top;
	unsigned cold_pos;
} plan_queue;

static bool enqueue_ex(plan_queue *q, uint64_t pc, bool prefer_hot) {
	if ((pc & 3) || q->count == VISITED)
		return false;
	uint64_t hash = (pc >> 2) * UINT64_C(0x9e3779b97f4a7c15);
	unsigned slot = (unsigned)(hash >> 50);
	while (q->slots[slot]) {
		if (q->pcs[q->slots[slot] - 1] == pc)
			return false;
		slot = (slot + 1) % (2 * VISITED);
	}
	unsigned idx = q->count++;
	q->pcs[idx] = pc;
	q->slots[slot] = (uint16_t)(idx + 1u);
	if (prefer_hot && q->hot_top < VISITED)
		q->hot[q->hot_top++] = (uint16_t)idx;
	return true;
}

static void enqueue(plan_queue *q, uint64_t pc) {
	(void)enqueue_ex(q, pc, false);
}

static bool dequeue_next(plan_queue *q, uint64_t *out_pc) {
	while (q->hot_top > 0u) {
		unsigned idx = q->hot[--q->hot_top];
		if (!q->dispatched[idx]) {
			q->dispatched[idx] = 1;
			*out_pc = q->pcs[idx];
			return true;
		}
	}
	while (q->cold_pos < q->count) {
		unsigned idx = q->cold_pos++;
		if (!q->dispatched[idx]) {
			q->dispatched[idx] = 1;
			*out_pc = q->pcs[idx];
			return true;
		}
	}
	return false;
}

static bool is_local_trace_edge(uint64_t from_pc, uint64_t to_pc) {
	uint64_t delta = to_pc >= from_pc ? (to_pc - from_pc) : (from_pc - to_pc);
	return delta <= HOT_SPAN;
}
typedef struct {
	c64_record *records;
	unsigned used;
} plan_output;

/* Each distinct PC submits at most one job. Slots are private until all
	tickets drain and the pool joins. The bundle sorts records by PC. */
static c64_status compile_record(void *opaque, const c64_frozen *r, c64_artifact *a) {
	plan_output *output = opaque;
	c64_guest_pc successors[2];
	unsigned count;
	c64_status st = c64_jit_lower(r, a, successors, &count, false);
	if (st != C64_OK)
		return st;
	c64_record rec = {.pc = a->key.pc.value};
	st = c64_artifact_encode_local(a, &rec.data, &rec.size);
	if (st == C64_OK) {
		unsigned slot = __atomic_fetch_add(&output->used, 1u, __ATOMIC_RELAXED);
		output->records[slot] = rec;
	}
	return st;
}

static c64_status collect_record(plan_output *output, const c64_artifact *a, bool process) {
	if (process && !c64_baseline_matches(a))
		return C64_ERR_FORMAT;
	uint8_t bytes[C64_ART_WIRE_MAX];
	size_t length;
	c64_status st = c64_artifact_encode(a, bytes, sizeof(bytes), &length);
	if (st != C64_OK)
		return st;
	uint8_t *data = malloc(length);
	if (!data)
		return C64_ERR_NOMEM;
	memcpy(data, bytes, length);
	output->records[output->used++] = (c64_record){a->key.pc.value, data, length};
	return C64_OK;
}

c64_status c64_aot_prepare(c64_engine *e, const c64_run_config *run, const uint64_t *roots, size_t count) {
	if (!e->jit || run->pretranslate != C64_PRETRANSLATE_AOT)
		return C64_OK;
	c64_backend *be = e->jit->backend;
	c64_jit_stats *stats = &e->jit->stats;
	uint64_t started = c64_monotonic_ns();
	plan_queue queue = {0};
	unsigned submitted = 0, collected = 0;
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
		stats->aot_prepare_ns = c64_monotonic_ns() - started;
		return C64_OK;
	}
	c64_record *records = calloc(C64_AOT_LIMIT, sizeof(*records));
	if (!records)
		return C64_ERR_NOMEM;
	/* Only the cold planner needs parallelism for a local loader. An executor
		borrowing this bundle should not start another pool after fork. */
	plan_output output = {.records = records};
	c64_pool *pool = be->pool;
	bool local = !pool && !be->process;
	c64_status status = C64_OK;
	if (!pool)
		status = c64_pool_create(run, C64_POOL_PLANNER, local ? compile_record : nullptr, &output, &pool);
	/* Refill after each completion instead of stalling all workers on the
		slowest member of a wave. Drain outstanding tickets even on error. */
	c64_ticket *tickets[WINDOW];
	for (;;) {
		uint64_t next_pc = 0;
		while (status == C64_OK && submitted < C64_AOT_LIMIT &&
				submitted - collected < WINDOW && dequeue_next(&queue, &next_pc)) {
			c64_guest_pc pc = {next_pc};
			c64_frozen r;
			c64_status st = c64_jit_freeze(e, pc, &r);
			if (st == C64_ERR_UNSUPPORTED) {
				c64_helper h;
				if (c64_helper_classify(r.key.source[0], &h))
					(void)enqueue_ex(&queue, pc.value + 4, true);
				continue;
			}
			if (st != C64_OK)
				continue;
			c64_cfg_node node = {.pc = pc};
			c64_jit_discover(&r, &node);
			uint32_t last_word = r.key.source[r.key.count - 1];
			bool is_call = (last_word & UINT32_C(0xfc000000)) == UINT32_C(0x94000000);
			/* Push taken/branch target before fallthrough on the LIFO hot stack so
				straight-line local traces and tight loops stay contiguous under C64_AOT_LIMIT,
				while distant BL callees queue into the cold FIFO tier. */
			for (unsigned k = 0; k < node.count; ++k) {
				uint64_t succ = node.successor[k].value;
				bool hot_edge = is_call ? (k == 1u) : is_local_trace_edge(pc.value, succ);
				(void)enqueue_ex(&queue, succ, hot_edge);
			}
			if ((last_word & UINT32_C(0xffe0001f)) == UINT32_C(0xd4000001))
				(void)enqueue_ex(&queue, c64_key_pc(&r.key, r.key.count - 1).value + 4, true);
			/* Keep AOT requests portable and byte-identical between local and
				process compiler pools (matching c64_freeze_encode). */
			r = (c64_frozen){.key = r.key, .profile = r.profile};
			status = c64_submit(pool, &r, C64_P3, &tickets[submitted % WINDOW]);
			if (status == C64_OK)
				++submitted;
		}
		if (collected == submitted)
			break;
		c64_ticket *ticket = tickets[collected++ % WINDOW];
		const c64_artifact *a;
		c64_status st = c64_ticket_wait(ticket, -1, &a);
		if (st == C64_OK && !local)
			st = collect_record(&output, a, be->process);
		if (status == C64_OK && st != C64_OK && st != C64_ERR_CAPACITY && st != C64_ERR_UNSUPPORTED)
			status = st;
		c64_ticket_release(ticket);
	}
	if (pool != be->pool)
		c64_pool_close(pool);
	unsigned used = output.used;
	stats->aot_requests += submitted;
	stats->compile_requests += submitted;
	if (status == C64_OK && used)
		c64_bundle_build(&be->bundle, &be->disk, &plan, records, used);
	for (unsigned i = 0; i < used; ++i)
		free(records[i].data);
	free(records);
	stats->aot_prepare_ns = c64_monotonic_ns() - started;
	return status;
}
