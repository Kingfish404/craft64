#define _GNU_SOURCE
#include "../concurrency/bench.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define STATIC_SITES 512u
#define SLOT_STRIDE 16u

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE MAP_FIXED
#endif

static uint64_t splitmix64(uint64_t x) {
	x += UINT64_C(0x9e3779b97f4a7c15);
	x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

#define SITE_CASE(n) \
	case (n): { \
		uint64_t v = slot[(n) & 7u]; \
		v = (v + UINT64_C(0x9e3779b97f4a7c15) * ((uint64_t)(n) + 1u)) ^ (acc >> (((n) & 3u) + 1u)); \
		slot[(n) & 7u] = v; \
		acc = (acc + v) ^ ((uint64_t)(n) * UINT64_C(0xbf58476d1ce4e5b9)); \
		break; \
	}

#define SITE_8(b) \
	SITE_CASE((b) + 0u) SITE_CASE((b) + 1u) SITE_CASE((b) + 2u) SITE_CASE((b) + 3u) \
	SITE_CASE((b) + 4u) SITE_CASE((b) + 5u) SITE_CASE((b) + 6u) SITE_CASE((b) + 7u)

#define SITE_64(b) \
	SITE_8((b) + 0u) SITE_8((b) + 8u) SITE_8((b) + 16u) SITE_8((b) + 24u) \
	SITE_8((b) + 32u) SITE_8((b) + 40u) SITE_8((b) + 48u) SITE_8((b) + 56u)

/* 512 distinct static basic blocks that each load/store through `slot` and
	branch directly to a conditional store before returning, ensuring every site
	is shared_rx-eligible and guarded on low-VA before unguarding on high-VA. */
static __attribute__((noinline)) uint64_t static_site_step(unsigned idx, uint64_t *slot, uint64_t acc) {
	switch (idx & (STATIC_SITES - 1u)) {
		SITE_64(0u)
		SITE_64(64u)
		SITE_64(128u)
		SITE_64(192u)
		SITE_64(256u)
		SITE_64(320u)
		SITE_64(384u)
		SITE_64(448u)
	default:
		break;
	}
	if (acc & 1u)
		slot[8] = acc ^ UINT64_C(0x94d049bb133111eb);
	return acc ^ slot[8];
}

typedef uint64_t (*stub_fn)(uint64_t, uint64_t);

static uint64_t call_resident(const void *pool, unsigned idx, uint64_t x, uint64_t salt) {
#if defined(__aarch64__)
	const unsigned char *base = pool;
	stub_fn fn;
	const void *addr = base + (size_t)idx * 16u;
	memcpy(&fn, &addr, sizeof(fn));
	return fn(x, salt);
#else
	(void)pool;
	uint64_t imm = (idx & 0xfffu) | 1u;
	return (x + imm) ^ salt;
#endif
}

static uint64_t run_dynamic_patch(void *dyn_page, size_t page_size, unsigned tid, unsigned iter,
								uint64_t x, uint64_t salt) {
	uint32_t imm = ((iter * 17u + tid * 31u) & 0xfffu) | 1u;
#if defined(__aarch64__)
	if (mprotect(dyn_page, page_size, PROT_READ | PROT_WRITE) != 0)
		system_error("mprotect RW");
	uint32_t *code = dyn_page;
	code[0] = 0x91000000u | (imm << 10); /* add x0, x0, #imm */
	code[1] = 0xca010000u;               /* eor x0, x0, x1 */
	code[2] = 0xd65f03c0u;               /* ret */
	code[3] = 0xd503201fu;               /* nop */
	if (mprotect(dyn_page, page_size, PROT_READ | PROT_EXEC) != 0)
		system_error("mprotect RX");
	__builtin___clear_cache((char *)dyn_page, (char *)dyn_page + 16);
	stub_fn fn;
	memcpy(&fn, &dyn_page, sizeof(fn));
	return fn(x, salt);
#else
	(void)dyn_page;
	(void)page_size;
	return (x + (uint64_t)imm) ^ salt;
#endif
}

static long current_minflt(void) {
	struct rusage ru;
	if (getrusage(RUSAGE_SELF, &ru) != 0)
		system_error("getrusage");
	return ru.ru_minflt;
}

static void checked(int rc, const char *operation) {
	if (rc) {
		fprintf(stderr, "%s: %s\n", operation, strerror(rc));
		exit(EXIT_FAILURE);
	}
}

struct bench_ctx {
	unsigned threads;
	unsigned resident;
	unsigned unguard_rounds;
	unsigned epoch_iters;
	unsigned steady_iters;
	size_t page_size;
	void *resident_pool;
	uint64_t *low_slots;
	uint64_t *high_slots;
	pthread_barrier_t barrier;
};

struct worker_state {
	struct bench_ctx *ctx;
	unsigned tid;
	void *dyn_page;
	uint64_t unguard_chk;
	uint64_t epoch_chk;
	uint64_t steady_chk;
};

static void sync_barrier(pthread_barrier_t *b) {
	int rc = pthread_barrier_wait(b);
	if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
		checked(rc, "pthread_barrier_wait");
}

static void *worker_main(void *arg) {
	struct worker_state *w = arg;
	struct bench_ctx *c = w->ctx;
	uint64_t *low = c->low_slots + (size_t)w->tid * SLOT_STRIDE;
	uint64_t *high = c->high_slots + (size_t)w->tid * SLOT_STRIDE;
	uint64_t salt = splitmix64((uint64_t)w->tid + 1u);
	uint64_t acc = splitmix64((uint64_t)w->tid + 0x100u);

	/* Warmup: populate per-thread resident private blocks and guarded shared_rx sites. */
	for (unsigned i = 0; i < c->resident; ++i)
		acc = call_resident(c->resident_pool, i, acc, salt);
	for (unsigned s = 0; s < STATIC_SITES; ++s)
		acc = static_site_step(s, low, acc);

	/* Phase 1: high-frequency unguard across all 512 static sites on high-VA while
		interleaving calls to resident private blocks. */
	sync_barrier(&c->barrier);
	uint64_t u_acc = acc;
	unsigned r_mask = c->resident - 1u;
	bool r_pow2 = (c->resident & r_mask) == 0u;
	for (unsigned r = 0; r < c->unguard_rounds; ++r) {
		for (unsigned s = 0; s < STATIC_SITES; ++s) {
			unsigned site = (s + w->tid * 37u + r * 13u) & (STATIC_SITES - 1u);
			u_acc = static_site_step(site, high, u_acc);
			unsigned ri = r * STATIC_SITES + s + w->tid;
			ri = r_pow2 ? (ri & r_mask) : (ri % c->resident);
			u_acc = call_resident(c->resident_pool, ri, u_acc, salt);
		}
	}
	w->unguard_chk = u_acc;
	sync_barrier(&c->barrier);

	/* Phase 2: concurrent surgical code_epoch invalidations alongside shared_rx
		and resident private block execution. */
	sync_barrier(&c->barrier);
	uint64_t e_acc = u_acc;
	for (unsigned k = 0; k < c->epoch_iters; ++k) {
		e_acc = run_dynamic_patch(w->dyn_page, c->page_size, w->tid, k, e_acc, salt);
		for (unsigned j = 0; j < 32u; ++j) {
			unsigned site = (k * 32u + j + w->tid * 19u) & (STATIC_SITES - 1u);
			e_acc = static_site_step(site, high, e_acc);
			unsigned ri = k * 32u + j + w->tid * 7u;
			ri = r_pow2 ? (ri & r_mask) : (ri % c->resident);
			e_acc = call_resident(c->resident_pool, ri, e_acc, salt);
		}
	}
	w->epoch_chk = e_acc;
	sync_barrier(&c->barrier);

	/* Phase 3: steady-state post-churn throughput on unguarded shared_rx + resident blocks. */
	sync_barrier(&c->barrier);
	uint64_t s_acc = e_acc;
	unsigned iters = (c->steady_iters + c->threads - 1u) / c->threads;
	for (unsigned i = 0; i < iters; ++i) {
		unsigned site = (i * 13u + w->tid * 29u) & (STATIC_SITES - 1u);
		s_acc = static_site_step(site, high, s_acc);
		unsigned ri = i + w->tid * 11u;
		ri = r_pow2 ? (ri & r_mask) : (ri % c->resident);
		s_acc = call_resident(c->resident_pool, ri, s_acc, salt);
	}
	w->steady_chk = s_acc;
	sync_barrier(&c->barrier);
	return NULL;
}

static uint64_t *map_high_va(size_t bytes) {
	static const uintptr_t candidates[] = {
		(uintptr_t)UINT64_C(0x1000000000),
		(uintptr_t)UINT64_C(0x1400000000),
		(uintptr_t)UINT64_C(0x1800000000),
		(uintptr_t)UINT64_C(0x2000000000),
		(uintptr_t)UINT64_C(0x2800000000),
	};
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
		void *p = mmap((void *)candidates[i], bytes, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED)
			return p;
	}
	void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		system_error("mmap high_slots");
	return p;
}

static void *build_resident_pool(unsigned resident, size_t page_size, size_t *out_bytes) {
	size_t bytes = ((size_t)resident * 16u + page_size - 1u) & ~(page_size - 1u);
	*out_bytes = bytes;
#if defined(__aarch64__)
	void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		system_error("mmap resident_pool");
	uint32_t *code = p;
	for (unsigned i = 0; i < resident; ++i) {
		uint32_t imm = (i & 0xfffu) | 1u;
		code[i * 4u + 0u] = 0x91000000u | (imm << 10); /* add x0, x0, #imm */
		code[i * 4u + 1u] = 0xca010000u;               /* eor x0, x0, x1 */
		code[i * 4u + 2u] = 0xd65f03c0u;               /* ret */
		code[i * 4u + 3u] = 0xd503201fu;               /* nop */
	}
	if (mprotect(p, bytes, PROT_READ | PROT_EXEC) != 0)
		system_error("mprotect resident_pool RX");
	__builtin___clear_cache((char *)p, (char *)p + bytes);
	return p;
#else
	return NULL;
#endif
}

int main(int argc, char **argv) {
	if (argc > 6)
		fail("usage: shared_rx [threads [resident_blocks [unguard_rounds [epoch_iters [steady_iters]]]]]");
	unsigned threads = argc > 1 ? argument(argv[1]) : 4u;
	unsigned resident = argc > 2 ? argument(argv[2]) : 4096u;
	unsigned unguard_rounds = argc > 3 ? argument(argv[3]) : 8u;
	unsigned epoch_iters = argc > 4 ? argument(argv[4]) : 120u;
	unsigned steady_iters = argc > 5 ? argument(argv[5]) : 400000u;
	if (threads > 64u)
		fail("threads must be <= 64");

	long ps = sysconf(_SC_PAGESIZE);
	if (ps <= 0)
		system_error("sysconf(_SC_PAGESIZE)");
	size_t page_size = (size_t)ps;

	size_t slot_bytes = (((size_t)threads * SLOT_STRIDE * sizeof(uint64_t)) + page_size - 1u) & ~(page_size - 1u);
	uint64_t *low_slots = mmap(NULL, slot_bytes, PROT_READ | PROT_WRITE,
								MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (low_slots == MAP_FAILED)
		system_error("mmap low_slots");
	uint64_t *high_slots = map_high_va(slot_bytes);
	for (unsigned t = 0; t < threads; ++t) {
		for (unsigned j = 0; j < SLOT_STRIDE; ++j) {
			uint64_t seed = splitmix64((uint64_t)t * 64u + j + 1u);
			low_slots[(size_t)t * SLOT_STRIDE + j] = seed;
			high_slots[(size_t)t * SLOT_STRIDE + j] = seed ^ UINT64_C(0xa5a5a5a55a5a5a5a);
		}
	}

	size_t pool_bytes = 0;
	void *pool = build_resident_pool(resident, page_size, &pool_bytes);

	struct bench_ctx ctx = {
		.threads = threads,
		.resident = resident,
		.unguard_rounds = unguard_rounds,
		.epoch_iters = epoch_iters,
		.steady_iters = steady_iters,
		.page_size = page_size,
		.resident_pool = pool,
		.low_slots = low_slots,
		.high_slots = high_slots,
	};
	checked(pthread_barrier_init(&ctx.barrier, NULL, threads + 1u), "pthread_barrier_init");

	pthread_t *ids = calloc(threads, sizeof(*ids));
	struct worker_state *workers = calloc(threads, sizeof(*workers));
	if (!ids || !workers)
		system_error("calloc");

	for (unsigned t = 0; t < threads; ++t) {
		workers[t].ctx = &ctx;
		workers[t].tid = t;
		workers[t].dyn_page = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
									MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (workers[t].dyn_page == MAP_FAILED)
			system_error("mmap dyn_page");
		checked(pthread_create(&ids[t], NULL, worker_main, &workers[t]), "pthread_create");
	}

	/* Phase 1: unguard churn */
	long mf0 = current_minflt();
	uint64_t t0 = now_ns();
	sync_barrier(&ctx.barrier);
	sync_barrier(&ctx.barrier);
	double unguard_ms = elapsed_ms(t0);
	long unguard_mf = current_minflt() - mf0;

	/* Phase 2: surgical code_epoch invalidation */
	mf0 = current_minflt();
	t0 = now_ns();
	sync_barrier(&ctx.barrier);
	sync_barrier(&ctx.barrier);
	double epoch_ms = elapsed_ms(t0);
	long epoch_mf = current_minflt() - mf0;

	/* Phase 3: steady-state post-churn */
	mf0 = current_minflt();
	t0 = now_ns();
	sync_barrier(&ctx.barrier);
	sync_barrier(&ctx.barrier);
	double steady_ms = elapsed_ms(t0);
	long steady_mf = current_minflt() - mf0;

	uint64_t unguard_chk = 0, epoch_chk = 0, steady_chk = 0;
	for (unsigned t = 0; t < threads; ++t) {
		checked(pthread_join(ids[t], NULL), "pthread_join");
		unguard_chk ^= workers[t].unguard_chk;
		epoch_chk ^= workers[t].epoch_chk;
		steady_chk ^= workers[t].steady_chk;
		munmap(workers[t].dyn_page, page_size);
	}

	double unguard_ops = (double)threads * (double)unguard_rounds * (double)STATIC_SITES;
	double epoch_ops = (double)threads * (double)epoch_iters;
	unsigned per_thread_steady = (steady_iters + threads - 1u) / threads;
	double steady_ops = (double)threads * (double)per_thread_steady;

	printf("threads=%u resident=%u sites=%u unguard_ms=%.6f unguard_kops=%.6f minflt=%ld checksum=%016" PRIx64 "\n",
			threads, resident, STATIC_SITES, unguard_ms, unguard_ops / unguard_ms, unguard_mf, unguard_chk);
	printf("epoch_ms=%.6f epoch_kops=%.6f minflt=%ld checksum=%016" PRIx64 "\n",
			epoch_ms, epoch_ops / epoch_ms, epoch_mf, epoch_chk);
	printf("steady_ms=%.6f steady_mops=%.6f minflt=%ld checksum=%016" PRIx64 "\n",
			steady_ms, steady_ops / (steady_ms * 1000.0), steady_mf, steady_chk);

	checked(pthread_barrier_destroy(&ctx.barrier), "pthread_barrier_destroy");
	free(workers);
	free(ids);
	if (pool)
		munmap(pool, pool_bytes);
	munmap(high_slots, slot_bytes);
	munmap(low_slots, slot_bytes);
	return 0;
}
