#define _POSIX_C_SOURCE 200809L
#include "runtime/jit/jit.h"
#include "runtime/jit/arena.h"
#include "compile/backend/rv64/rv64.h"
#include "compile/pipeline/pipeline.h"
#include "core/base/endian.h"
#include "test.h"
#include "runtime/executor/executor.h"
#include "core/base/digest.h"
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include "runtime/aot/aot.h"
#include "compile/pool/compiler.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	pthread_mutex_t lock;
	pthread_cond_t ready;
	bool release;
	unsigned entered;
} gate;
static c64_status gated(void *opaque, const c64_frozen *r, c64_artifact *a) {
	gate *g = opaque;
	pthread_mutex_lock(&g->lock);
	++g->entered;
	pthread_cond_broadcast(&g->ready);
	while (!g->release)
		pthread_cond_wait(&g->ready, &g->lock);
	pthread_mutex_unlock(&g->lock);
	return c64_compile_local(r, a);
}
static void await_count(gate *g, unsigned n) {
	pthread_mutex_lock(&g->lock);
	while (g->entered < n)
		pthread_cond_wait(&g->ready, &g->lock);
	pthread_mutex_unlock(&g->lock);
}
static c64_frozen example(void) {
	c64_frozen r = {.profile = c64_profile_default(),
					.key = {.pc = {0x40000},
							.abi = C64_NATIVE_ABI,
							.mapping_epoch = 23,
							.generation = 11,
							.count = 2,
							.source = {0x91000400, 0xd4000001}}};
	if (c64_profile_identity(&r.profile, &r.key.profile) != C64_OK)
		abort();
	return r;
}
static void scheduler(void) {
	c64_test_begin("priority promotion, reserved demand worker, cancellation, rejoin and bounded tickets");
	gate g = {.lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
	c64_run_config cfg = c64_run_config_default();
	cfg.compiler_workers = 2;
	c64_pool *p;
	C64_REQUIRE(c64_pool_create(&cfg, C64_POOL_MIXED, gated, &g, &p) == C64_OK);
	c64_frozen r = example();
	c64_ticket *first, *low, *urgent, *joined;
	const c64_artifact *a;
	C64_REQUIRE(c64_submit(p, &r, C64_P3, &first) == C64_OK);
	await_count(&g, 1);
	C64_CHECK(c64_ticket_wait(first, 0, &a) == C64_ERR_TIMEOUT);
	c64_ticket_cancel(first);
	C64_CHECK(c64_ticket_wait(first, -1, &a) == C64_ERR_CANCELLED);
	C64_REQUIRE(c64_submit(p, &r, C64_P1, &joined) == C64_OK);
	r.key.pc.value += 8;
	C64_REQUIRE(c64_submit(p, &r, C64_P3, &low) == C64_OK);
	C64_CHECK(c64_ticket_wait(low, 2, &a) == C64_ERR_TIMEOUT);
	C64_REQUIRE(c64_submit(p, &r, C64_P0, &urgent) == C64_OK);
	await_count(&g, 2);
	c64_test_begin("4096 distinct in-flight keys and 16384 total ticket handles");
	c64_ticket **held = calloc(C64_COMPILER_TICKETS, sizeof(*held));
	C64_REQUIRE(held);
	unsigned n = 0;
	for (; n < C64_COMPILER_KEYS - 2; ++n) {
		r.key.pc.value += 8;
		C64_REQUIRE(c64_submit(p, &r, C64_P2, &held[n]) == C64_OK);
	}
	r.key.pc.value += 8;
	c64_ticket *extra;
	C64_CHECK(c64_submit(p, &r, C64_P0, &extra) == C64_ERR_CAPACITY);
	r.key.pc.value -= 8;
	for (; n < C64_COMPILER_TICKETS - 4; ++n)
		C64_REQUIRE(c64_submit(p, &r, C64_P3, &held[n]) == C64_OK);
	C64_CHECK(c64_submit(p, &r, C64_P0, &extra) == C64_ERR_CAPACITY);
	while (n)
		c64_ticket_release(held[--n]);
	free(held);
	pthread_mutex_lock(&g.lock);
	g.release = true;
	pthread_cond_broadcast(&g.ready);
	pthread_mutex_unlock(&g.lock);
	C64_CHECK(c64_ticket_wait(urgent, -1, &a) == C64_OK);
	const c64_artifact *b;
	C64_CHECK(c64_ticket_wait(low, -1, &b) == C64_OK && a == b);
	C64_CHECK(c64_ticket_wait(joined, -1, &a) == C64_OK);
	c64_pool_close(p);
	C64_CHECK(c64_ticket_wait(urgent, 0, &b) == C64_OK && g.entered == 2);
	c64_ticket_release(first);
	c64_ticket_release(joined);
	c64_ticket_release(low);
	c64_ticket_release(urgent);
	/* A dedicated planner must be able to start both P3 jobs before either
		completes, even with only two workers. Keep the wait bounded. */
	g.entered = 0;
	g.release = false;
	C64_REQUIRE(c64_pool_create(&cfg, C64_POOL_PLANNER, gated, &g, &p) == C64_OK);
	C64_REQUIRE(c64_submit(p, &r, C64_P3, &first) == C64_OK);
	r.key.pc.value += 8;
	C64_REQUIRE(c64_submit(p, &r, C64_P3, &low) == C64_OK);
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += 5;
	pthread_mutex_lock(&g.lock);
	while (g.entered < 2 && !pthread_cond_timedwait(&g.ready, &g.lock, &until)) {
	}
	C64_CHECK(g.entered == 2);
	g.release = true;
	pthread_cond_broadcast(&g.ready);
	pthread_mutex_unlock(&g.lock);
	C64_CHECK(c64_ticket_wait(first, -1, &a) == C64_OK);
	C64_CHECK(c64_ticket_wait(low, -1, &a) == C64_OK);
	c64_ticket_release(first);
	c64_ticket_release(low);
	c64_pool_close(p);
	pthread_cond_destroy(&g.ready);
	pthread_mutex_destroy(&g.lock);
}
static void stale(void) {
	c64_test_begin("completion after mapping change is rejected before RX publication");
	uint32_t words[] = {0x91000400, 0xd4000001};
	c64_engine *e = c64_test_chain_program(0x40000, words, 2);
	C64_REQUIRE(e);
	c64_run_config cfg = c64_run_config_default();
	cfg.compiler_workers = 2;
	cfg.engine = C64_ENGINE_JIT;
	cfg.pretranslate = C64_PRETRANSLATE_OFF;
	C64_REQUIRE(c64_engine_configure(e, &cfg) == C64_OK);
	c64_frozen r;
	C64_REQUIRE(c64_jit_freeze(e, e->context.pc, &r) == C64_OK);
	c64_ticket *t;
	C64_REQUIRE(c64_submit(e->jit->backend->pool, &r, C64_P0, &t) == C64_OK);
	C64_REQUIRE(c64_vm_map(e->vm, (c64_guest_range){{0x70000}, {4096}}, 3) == C64_OK);
	const c64_artifact *a;
	c64_jit_block block = {0};
	C64_REQUIRE(c64_ticket_wait(t, -1, &a) == C64_OK);
	C64_CHECK(c64_jit_install(e, &r, a, &block) == C64_ERR_FORMAT && !block.rx.base);
	const char *worker = getenv("CRAFT64_STALE_WORKER");
	if (worker) {
		c64_worker w = {.path = worker, .fd = -1};
		c64_artifact received;
		C64_REQUIRE(c64_worker_compile(&w, &r, &received) == C64_OK);
		c64_worker_close(&w);
		C64_CHECK(!memcmp(a->digest.bytes, received.digest.bytes, 32));
		C64_CHECK(c64_jit_install(e, &r, &received, &block) == C64_ERR_FORMAT && !block.rx.base);
		char path[] = "/tmp/craft64-lease-XXXXXX";
		C64_REQUIRE(mkdtemp(path));
		cfg.cache_directory = path;
		cfg.cache_mode = C64_CACHE_DIRECTORY;
		c64_storage disk;
		c64_storage_open(&disk, &cfg);
		C64_REQUIRE(c64_pack_put(&disk, &r.key, a));
		c64_storage_close(&disk);
		c64_storage_open(&disk, &cfg);
		C64_REQUIRE(c64_pack_get(&disk, &r, &received));
		C64_CHECK(c64_install_cached(e, &r, &received, &block) == C64_ERR_FORMAT && !block.rx.base);
		c64_digest id;
		char name[80];
		C64_REQUIRE(c64_pack_id(&r.key, &id));
		c64_digest_hex(&id, name);
		strcpy(name + 64, ".c64pack");
		C64_CHECK(!unlinkat(disk.dir, name, 0) && !unlinkat(disk.dir, ".c64-key-v1", 0));
		c64_storage_close(&disk);
		C64_CHECK(!rmdir(path));
	}
	c64_ticket_release(t);
	c64_engine_destroy(e);
}
typedef struct {
	c64_pool *pool;
	unsigned seed;
	bool ok;
} client;
static void *client_work(void *opaque) {
	client *c = opaque;
	c64_frozen r = example();
	c->ok = true;
	for (unsigned i = 0; i < 32 && c->ok; ++i) {
		r.key.pc.value = 0x40000 + 8 * ((i + c->seed) % 4);
		c64_ticket *t, *other;
		c64_priority priority = (c64_priority)((i + c->seed) % 4);
		if (c64_submit(c->pool, &r, priority, &t) != C64_OK) {
			c->ok = false;
			break;
		}
		c64_ticket_cancel(t);
		c->ok = c64_submit(c->pool, &r, C64_P0, &other) == C64_OK;
		if (c->ok) {
			const c64_artifact *a;
			c->ok = c64_ticket_wait(other, 10000, &a) == C64_OK && a->key.pc.value == r.key.pc.value;
			c64_ticket_release(other);
		}
		c64_ticket_release(t);
	}
	return nullptr;
}
static void concurrent(void) {
	c64_test_begin("eight concurrent submitting, cancelling and rejoining clients");
	c64_run_config cfg = c64_run_config_default();
	cfg.compiler_workers = 4;
	c64_pool *pool;
	C64_REQUIRE(c64_pool_open(&cfg, &pool) == C64_OK);
	client clients[8];
	pthread_t threads[8];
	for (unsigned i = 0; i < 8; ++i) {
		clients[i] = (client){pool, i, false};
		C64_REQUIRE(!pthread_create(&threads[i], nullptr, client_work, &clients[i]));
	}
	for (unsigned i = 0; i < 8; ++i) {
		C64_REQUIRE(!pthread_join(threads[i], nullptr));
		C64_CHECK(clients[i].ok);
	}
	c64_pool_close(pool);
}
typedef struct {
	const c64_frozen *base_r;
	const c64_artifact *base_a;
	unsigned tid;
	bool ok;
} shm_worker_arg;

static void *shm_stress_worker(void *opaque) {
	shm_worker_arg *w = opaque;
	w->ok = true;
	for (unsigned i = 0; i < 64u; ++i) {
		c64_frozen req = *w->base_r;
		c64_artifact art = *w->base_a;
		uint64_t pc = 0x40000000u + (uint64_t)((i + w->tid * 16u) & 63u) * 4u;
		req.key.pc.value = pc;
		art.key.pc.value = pc;
		if (!c64_shm_put(&req.key, &art)) {
			w->ok = false;
			return nullptr;
		}
		c64_frozen lookup = req;
		c64_artifact got = {0};
		if (!c64_shm_get(&lookup, &got) || got.word_count != art.word_count ||
			memcmp(got.words, art.words, (size_t)art.word_count * sizeof(got.words[0])) != 0) {
			w->ok = false;
			return nullptr;
		}
	}
	return nullptr;
}

static void test_shm_cache(const c64_frozen *base_r, const c64_artifact *base_a) {
	char shm_dir[] = "/tmp/craft64-shm-test-XXXXXX";
	if (!mkdtemp(shm_dir))
		return;
	(void)chmod(shm_dir, 0700);
	c64_test_begin("shared shm cache round-trip, cross-process sharing, and concurrent access");
	C64_REQUIRE(c64_shm_open_dir(shm_dir, UINT64_C(8) << 20));
	C64_CHECK(c64_shm_active());

	c64_frozen trace = example();
	trace.key.flags = C64_CHAIN | C64_OPEN_BUDGET;
	trace.key.source[1] = 0xf9400064; /* ldr x4,[x3] after a write to x0 */
	c64_artifact compiled, loaded;
	C64_REQUIRE(c64_compile_local(&trace, &compiled) == C64_OK);
	C64_REQUIRE(c64_shm_put(&trace.key, &compiled) && c64_shm_get(&trace, &loaded));
	C64_CHECK(!memcmp(loaded.host, compiled.host, sizeof(loaded.host)));
	c64_fault_map map;
	C64_REQUIRE(c64_fault_map_build(&loaded, 0x80000, &map) == C64_OK && map.count == 1);
	C64_CHECK(map.table && !memcmp(map.table->host, compiled.host, sizeof(map.table->host)));
	c64_fault_map_destroy(&map);

	c64_frozen r1 = *base_r;
	c64_artifact a1 = *base_a;
	r1.key.pc.value = 0x40001000u;
	a1.key.pc.value = 0x40001000u;
	C64_CHECK(!c64_shm_exists(&r1.key));
	C64_REQUIRE(c64_shm_put(&r1.key, &a1));
	C64_CHECK(c64_shm_exists(&r1.key));
	c64_frozen q1 = r1;
	c64_artifact g1 = {0};
	C64_REQUIRE(c64_shm_get(&q1, &g1));
	C64_CHECK(g1.word_count == a1.word_count &&
				g1.reloc_count == a1.reloc_count &&
				g1.deopt_count == a1.deopt_count &&
				g1.link_count == a1.link_count &&
				memcmp(g1.words, a1.words, (size_t)a1.word_count * sizeof(g1.words[0])) == 0 &&
				memcmp(g1.relocs, a1.relocs, (size_t)a1.reloc_count * sizeof(g1.relocs[0])) == 0 &&
				memcmp(g1.deopts, a1.deopts, (size_t)a1.deopt_count * sizeof(g1.deopts[0])) == 0 &&
				memcmp(g1.links, a1.links, (size_t)a1.link_count * sizeof(g1.links[0])) == 0);

	/* Cross-process sharing: child reads parent entry and publishes a new entry. */
	c64_frozen r2 = *base_r;
	c64_artifact a2 = *base_a;
	r2.key.pc.value = 0x40002000u;
	a2.key.pc.value = 0x40002000u;
	pid_t pid = fork();
	C64_REQUIRE(pid >= 0);
	if (pid == 0) {
		c64_shm_close();
		int rc = 1;
		if (c64_shm_open_dir(shm_dir, UINT64_C(8) << 20)) {
			c64_frozen cq = r1;
			c64_artifact cg = {0};
			if (c64_shm_get(&cq, &cg) && cg.word_count == a1.word_count &&
				c64_shm_put(&r2.key, &a2))
				rc = 0;
			c64_shm_close();
		}
		_exit(rc);
	}
	int status = 0;
	C64_REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	c64_frozen q2 = r2;
	c64_artifact g2 = {0};
	C64_REQUIRE(c64_shm_get(&q2, &g2));
	C64_CHECK(g2.word_count == a2.word_count &&
				memcmp(g2.words, a2.words, (size_t)a2.word_count * sizeof(g2.words[0])) == 0);

	/* Multi-threaded lock-free stress (validated under TSan). */
	pthread_t th[4];
	shm_worker_arg args[4];
	for (unsigned i = 0; i < 4u; ++i) {
		args[i] = (shm_worker_arg){base_r, base_a, i, false};
		C64_REQUIRE(pthread_create(&th[i], nullptr, shm_stress_worker, &args[i]) == 0);
	}
	for (unsigned i = 0; i < 4u; ++i) {
		pthread_join(th[i], nullptr);
		C64_CHECK(args[i].ok);
	}
	/* Persistent single-file read-only mmap AOT bundle round-trip and validation. */
	char bundle_path[256];
	snprintf(bundle_path, sizeof(bundle_path), "%s/aot-test.c64b", shm_dir);
	C64_REQUIRE(c64_shm_save_bundle(bundle_path));
	c64_shm_close();
	C64_CHECK(!c64_shm_active());
	C64_REQUIRE(c64_shm_open_bundle(bundle_path));
	C64_CHECK(c64_shm_active());
	C64_CHECK(c64_shm_exists(&r1.key));
	C64_CHECK(c64_shm_exists(&r2.key));
	c64_frozen bq1 = r1;
	c64_artifact bg1 = {0};
	C64_REQUIRE(c64_shm_lookup(&bq1, &bg1) == C64_CACHE_HIT);
	C64_CHECK(bg1.word_count == a1.word_count &&
				memcmp(bg1.words, a1.words, (size_t)a1.word_count * sizeof(bg1.words[0])) == 0);
	c64_shm_close_bundle();
	C64_CHECK(!c64_shm_active());
	int bfd = open(bundle_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	C64_REQUIRE(bfd >= 0);
	uint8_t b0 = 0;
	C64_REQUIRE(pread(bfd, &b0, 1, 0) == 1);
	b0 ^= 0xff;
	C64_REQUIRE(pwrite(bfd, &b0, 1, 0) == 1);
	close(bfd);
	C64_CHECK(!c64_shm_open_bundle(bundle_path));
	C64_CHECK(!c64_shm_active());
	/* Reject insecure (0777) explicit cache dir and report owner_or_mode on stderr. */
	char bad_dir[] = "/tmp/craft64-shm-bad-XXXXXX";
	if (mkdtemp(bad_dir)) {
		C64_REQUIRE(chmod(bad_dir, 0777) == 0);
		int errp[2];
		C64_REQUIRE(pipe(errp) == 0);
		pid_t bpid = fork();
		C64_REQUIRE(bpid >= 0);
		if (bpid == 0) {
			close(errp[0]);
			(void)dup2(errp[1], STDERR_FILENO);
			close(errp[1]);
			c64_shm_close();
			bool opened = c64_shm_open_dir(bad_dir, UINT64_C(8) << 20);
			fflush(stderr);
			_exit(opened ? 1 : 0);
		}
		close(errp[1]);
		char diag[512] = {0};
		ssize_t dn = read(errp[0], diag, sizeof(diag) - 1);
		close(errp[0]);
		int bst = 0;
		C64_REQUIRE(waitpid(bpid, &bst, 0) == bpid && WIFEXITED(bst) && WEXITSTATUS(bst) == 0);
		C64_CHECK(dn > 0 && strstr(diag, "shm_cache skipped") != nullptr &&
					strstr(diag, "reason=owner_or_mode") != nullptr);
		(void)rmdir(bad_dir);
	}
	/* Clean up temporary test directory. */
	DIR *d = opendir(shm_dir);
	if (d) {
		int dfd = dirfd(d);
		struct dirent *ent;
		while ((ent = readdir(d))) {
			if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
				(void)unlinkat(dfd, ent->d_name, 0);
		}
		closedir(d);
	}
	(void)rmdir(shm_dir);
}

static void memory_bundle(void) {
	c64_test_begin("only permanently invalid members are skipped on later bundle lookups");
	c64_frozen r = example();
	c64_record records[2];
	uint8_t wire[2][C64_ART_WIRE_MAX];
	c64_artifact a;
	for (unsigned i = 0; i < 2; ++i) {
		r.key.pc.value = 0x40000 + 4 * i;
		records[i] = (c64_record){.pc = r.key.pc.value, .data = wire[i]};
		C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK);
		C64_REQUIRE(c64_artifact_encode(&a, wire[i], sizeof(wire[i]), &records[i].size) == C64_OK);
	}
	wire[1][0] ^= 1;
	c64_storage disk = {.dir = -1};
	c64_bundle b;
	C64_REQUIRE(c64_bundle_build(&b, &disk, &r.key.image, records, 2) && b.heap);
	C64_CHECK(c64_bundle_get(&b, &disk, &r, &a) == C64_CACHE_REJECT);
	C64_CHECK(!c64_bundle_find(&b, r.key.pc.value).size);
	C64_CHECK(c64_bundle_get(&b, &disk, &r, &a) == C64_CACHE_MISS);
	r.key.pc.value = records[0].pc;
	r.key.source[0] ^= 1;
	C64_CHECK(c64_bundle_get(&b, &disk, &r, &a) == C64_CACHE_REJECT);
	r.key.source[0] ^= 1;
	++r.key.mapping_epoch;
	C64_CHECK(c64_bundle_get(&b, &disk, &r, &a) == C64_CACHE_HIT &&
				a.key.mapping_epoch == r.key.mapping_epoch);
	c64_bundle_close(&b);
}

static void aot_executor(void) {
	c64_test_begin("forked AOT executors start with no threads and open external workers on demand");
	const uint32_t svc = 0xd4000001;
	c64_engine *e = c64_test_chain_program(0x40000, &svc, 1);
	C64_REQUIRE(e);
	c64_run_config cfg = c64_run_config_default();
	cfg.pretranslate = C64_PRETRANSLATE_AOT;
	cfg.executor = C64_EXECUTOR_PROCESS;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.compiler_workers = 4;
	c64_digest image = {0};
	C64_REQUIRE(c64_jit_enable(e, &cfg, &image) == C64_OK);
	C64_CHECK(!e->jit->backend->pool && !e->jit->backend->demand_worker.path);
	cfg.compiler = C64_COMPILER_PROCESS;
	C64_REQUIRE(c64_jit_enable(e, &cfg, &image) == C64_OK);
	C64_CHECK(!e->jit->backend->pool && e->jit->backend->demand_worker.path &&
				e->jit->backend->demand_worker.fd < 0);
	c64_engine_destroy(e);
}

static void worker_counters(void) {
	c64_test_begin("returning a JIT to the pool drains deltas once and keeps residency separate");
	c64_jit worker = {.stats = {.compile_requests = 3, .pack_hits = 1, .resident_blocks = 9}};
	worker.cache_stats.source[C64_MEMO] = (c64_cache_counts){4, 0, 1};
	c64_jit_totals sum = {.jit = {.resident_blocks = 2}};
	c64_jit_drain_counters(&sum, &worker);
	c64_jit_drain_counters(&sum, &worker);
	C64_CHECK(sum.jit.compile_requests == 3 && sum.jit.pack_hits == 1 && sum.jit.resident_blocks == 2);
	C64_CHECK(sum.cache.source[C64_MEMO].lookups == 4 && !worker.cache_stats.source[C64_MEMO].installs);
	worker.stats.pack_hits = 2;
	worker.cache_stats.source[C64_SHM] = (c64_cache_counts){3, 1, 2};
	c64_jit_drain_counters(&sum, &worker);
	C64_CHECK(sum.jit.pack_hits == 3 && sum.cache.source[C64_SHM].rejects == 1 &&
				sum.cache.source[C64_SHM].installs == 2 && sum.cache.source[C64_MEMO].installs == 1);
}

static void integer_artifacts(void) {
	c64_test_begin("integer hot code stays within word budgets on GC, RVA22 and RVA23");
	static const struct {
		uint32_t words[3];
		unsigned count, max_hot[3], links, max_bytes[3];
	} cases[] = {
		{{0xeb01001f, 0x9a9fa7e2}, 2, {8, 8, 8}, 1, {32, 32, 32}}, /* CMP, CSET LT */
		{{0xf100001f, 0x9a9f1062}, 2, {10, 10, 8}, 1, {40, 40, 32}}, /* CMP #0, CSEL NE */
		{{0xeb01001f, 0xfa401840, 0x9a9fa7e3}, 3, {21, 20, 20}, 1, {68, 68, 68}}, /* CCMP #0, CSET LT */
		{{0xeb01001f, 0xfa431040, 0x54000080}, 3, {16, 16, 16}, 2, {60, 60, 60}}, /* CCMP, B.EQ */
		{{0xb3607c02}, 1, {6, 5, 5}, 1, {24, 20, 20}}, /* BFI X2,X0,#32,#32 */
		{{0x9ac10802}, 1, {6, 6, 5}, 1, {24, 24, 20}}, /* UDIV X2,X0,X1 */
		{{0xdac00802}, 1, {21, 5, 5}, 1, {64, 20, 20}}, /* REV32 X2,X0 */
		{{0xdac00002}, 1, {51, 31, 31}, 1, {152, 96, 96}}, /* RBIT X2,X0 */
	};
	const unsigned isa[] = {0, C64_ZBA | C64_ZBB | C64_ZBS, C64_SCALAR_ISA};
	for (unsigned k = 0; k < C64_COUNT(isa); ++k) {
		c64_frozen r = example();
		r.key.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | isa[k];
		for (unsigned i = 0; i < C64_COUNT(cases); ++i) {
			r.key.count = cases[i].count;
			memcpy(r.key.source, cases[i].words, sizeof(cases[i].words));
			c64_artifact a;
			C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
			C64_CHECK(a.cold_offset && a.cold_offset <= 4 * cases[i].max_hot[k]);
			C64_CHECK(a.link_count == cases[i].links);
#if C64_NATIVE
			uint16_t comp[C64_CODE_WORDS], offsets[C64_CODE_WORDS + 1];
			C64_REQUIRE(c64_rvc_plan_artifact(&a, true, comp, offsets) > 0);
			C64_CHECK(offsets[a.cold_offset / 4] <= cases[i].max_bytes[k]);
#endif
		}
	}
}

#if C64_NATIVE
static void compressed_offsets(void) {
	c64_test_begin("compressed branch, link and split fault offsets agree with emitted bytes");
	c64_frozen r = example();
	r.key.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | C64_SCALAR_ISA;
	const uint32_t words[] = {0x91000400, 0xf9400064, 0xeb01001f, 0xfa431040, 0x54000080};
	r.key.count = C64_COUNT(words);
	memcpy(r.key.source, words, sizeof(words));
	c64_artifact a;
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && a.cold_offset && a.link_count == 2);
	uint16_t comp[C64_CODE_WORDS], offsets[C64_CODE_WORDS + 1];
	uint8_t bytes[4 * C64_CODE_WORDS];
	uint32_t n = c64_rvc_plan_artifact(&a, true, comp, offsets);
	uint32_t split = a.cold_offset / 4, cold = offsets[split];
	C64_REQUIRE(n == offsets[a.word_count] && n <= sizeof(bytes) && !(cold & 3) && cold < n);
	rv_rvc_emit(a.words, 0, split, comp, offsets, bytes);
	rv_rvc_emit(a.words, split, a.word_count, comp, offsets, bytes + cold);
	uint32_t pos = 0;
	for (uint32_t i = 0; i < a.word_count; ++i) {
		if (offsets[i] == pos + 2u) {
			C64_CHECK(c64_load_le16(bytes + pos) == 0x0001u);
			pos += 2;
		}
		C64_REQUIRE(offsets[i] == pos);
		if (comp[i]) {
			C64_CHECK(c64_load_le16(bytes + pos) == rv_try_compress(a.words[i]));
			pos += 2;
		} else {
			C64_CHECK(c64_load_le32(bytes + pos) == a.words[i]);
			pos += 4;
		}
	}
	C64_CHECK(n == ((pos + 3u) & ~3u));
	for (unsigned i = 0; i < a.reloc_count; ++i) {
		c64_reloc rel = a.relocs[i];
		C64_CHECK(!comp[rel.offset / 4] && offsets[rel.target / 4] < n);
	}
	for (unsigned i = 0; i < a.link_count; ++i) {
		unsigned jump = a.links[i].jump / 4;
		C64_CHECK(!comp[jump] && !(offsets[jump] & 3));
	}
	c64_fault_map map;
	C64_REQUIRE(c64_fault_map_build_mapped(&a, 0x10000, 0x30000, cold, offsets, nullptr, false,
											&map) == C64_OK);
	C64_REQUIRE(map.count == 1);
	const c64_deopt *d = &a.deopts[0];
	const c64_fault_state *point = c64_fault_find(&map, 0x10000u + offsets[d->offset / 4]);
	C64_REQUIRE(point && point->instruction == 1 && point->encoding == words[1]);
	C64_CHECK(c64_fault_recovery_pc(&map, point) == 0x30000u + offsets[d->recovery / 4] - cold);
	c64_fault_map_destroy(&map);
}
#endif

static unsigned count_aperture_srli(const c64_artifact *a) {
	unsigned n = 0, limit = a->cold_offset ? a->cold_offset / 4u : a->word_count;
	for (unsigned i = 0; i < limit; ++i) {
		uint32_t w = a->words[i];
		if ((w & 0x7fu) == 0x13u && ((w >> 12) & 7u) == 5u && ((w >> 26) == 0u) &&
			((w >> 20) & 63u) == 35u)
			++n;
	}
	return n;
}

static void spec_opt_codegen_tests(void) {
	c64_test_begin("Tier-1 baseline lowering, entry pointer guard hoisting and RVC");
	c64_frozen r = example();
	r.key.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD |
				C64_SCALAR_ISA;
	r.baseline = true;
	r.tier_up_mode = 3;
	const uint32_t bl_words[] = {
		0x93407c02u, /* sxtw x2, w0 */
		0x53007c23u, /* uxtw w3, w1 */
		0x93401c04u, /* sxtb x4, w0 */
		0x53003c25u, /* uxth w5, w1 */
		0xf9400002u, /* ldr x2, [x0] */
		0xf9400023u, /* ldr x3, [x1] */
		0x8b030042u, /* add x2, x2, x3 */
		0xf9000002u, /* str x2, [x0] */
	};
	r.key.count = C64_COUNT(bl_words);
	memcpy(r.key.source, bl_words, sizeof(bl_words));
	c64_decoded bl_dec[C64_COUNT(bl_words)];
	for (unsigned i = 0; i < C64_COUNT(bl_words); ++i)
		C64_REQUIRE(c64_decode((c64_guest_pc){r.key.pc.value + 4u * i}, bl_words[i], &r.profile,
								&bl_dec[i]) == C64_DECODED);
	r.predecoded = bl_dec;
	c64_artifact a = {0};
	c64_guest_pc succ[2] = {0};
	unsigned sc = 0;
	C64_REQUIRE(c64_jit_lower(&r, &a, succ, &sc, false) == C64_OK);
	C64_CHECK(a.is_baseline == 1);
	C64_CHECK(a.deopt_count == 3);
	C64_CHECK(count_aperture_srli(&a) == 1);
#if C64_NATIVE
	uint16_t comp[C64_CODE_WORDS], offsets[C64_CODE_WORDS + 1];
	uint32_t n = c64_rvc_plan_artifact(&a, true, comp, offsets);
	C64_REQUIRE(n > 0 && a.cold_offset > 0);
	C64_CHECK(offsets[a.cold_offset / 4u] < a.cold_offset);
	c64_fault_map fmap;
	C64_REQUIRE(c64_fault_map_build_mapped(&a, 0x10000, 0x30000, offsets[a.cold_offset / 4u],
											offsets, nullptr, false, &fmap) == C64_OK);
	C64_CHECK(fmap.count == 3);
	c64_fault_map_destroy(&fmap);
#endif
	c64_test_begin("async-irq compact direct JAL links and permanent a7 hi_win pinning");
	r = example();
	r.key.flags = C64_CHAIN | C64_ASYNC_IRQ | C64_DIRECT_VA | C64_FAST_STORES | C64_HI_VA |
				C64_ZBA | C64_ZBB | C64_ZBS | C64_ZICOND;
	const uint32_t async_words[] = {
		0xf9400002u, /* ldr x2, [x0] */
		0xf1000442u, /* subs x2, x2, #1 */
		0x54000060u, /* b.eq +12 */
	};
	r.key.count = C64_COUNT(async_words);
	memcpy(r.key.source, async_words, sizeof(async_words));
	memset(&a, 0, sizeof(a));
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && a.link_count == 2u);
	for (unsigned i = 0; i < a.link_count; ++i)
		C64_CHECK(!rv_link_inline(&a, a.links[i]));
	for (unsigned g = 0; g < 32u; ++g)
		C64_CHECK(a.host[g] != 17u); /* R_A7 stays pinned to hi_win_bias */
	c64_test_begin("Zbb CPOP vector popcount fusion");
	r = example();
	r.profile.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	r.key.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | C64_RVV | C64_SCALAR_ISA;
	const uint32_t cpop_words[] = {
		0x9e670000u, /* fmov d0, x0 */
		0x0e205800u, /* cnt v0.8b, v0.8b */
		0x0e31b800u, /* addv b0, v0.8b */
		0x0e013c00u, /* umov w0, v0.b[0] */
	};
	r.key.count = C64_COUNT(cpop_words);
	memcpy(r.key.source, cpop_words, sizeof(cpop_words));
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	bool saw_cpop = false;
	for (unsigned i = 0; i < a.cold_offset / 4u; ++i)
		if ((a.words[i] & 0xfff0707fu) == 0x60201013u)
			saw_cpop = true;
	C64_CHECK(saw_cpop);
	c64_test_begin("AND-mask pointer guard elision and 12-bit base folding");
	r = example();
	r.key.flags = C64_CHAIN | C64_OPEN_BUDGET | C64_DIRECT_VA | C64_GUARD | C64_SCALAR_ISA;
	const uint32_t mask_words[] = {
		0xf9400002u, /* ldr x2, [x0] */
		0x9274cc03u, /* and x3, x0, #~0xfff */
		0xf9400064u, /* ldr x4, [x3] */
	};
	r.key.count = C64_COUNT(mask_words);
	memcpy(r.key.source, mask_words, sizeof(mask_words));
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	C64_CHECK(count_aperture_srli(&a) == 1);
	const uint32_t fold_words[] = {
		0x90000001u, /* adrp x1, #0 */
		0x91040021u, /* add x1, x1, #0x100 */
		0x8b000c22u, /* add x2, x1, x0, lsl #3 */
		0xf9400843u, /* ldr x3, [x2, #16] */
		0xf9400c44u, /* ldr x4, [x2, #24] */
	};
	r.key.count = C64_COUNT(fold_words);
	memcpy(r.key.source, fold_words, sizeof(fold_words));
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && c64_artifact_validate(&a) == C64_OK);
	C64_CHECK(count_aperture_srli(&a) == 1);
}

void c64_test_compiler(void) {
	integer_artifacts();
	spec_opt_codegen_tests();
#if C64_NATIVE
	compressed_offsets();
#endif
	worker_counters();
	memory_bundle();
	scheduler();
	concurrent();
	if (c64_native_available()) {
		aot_executor();
		stale();
	}
}

void c64_test_worker(const char *path, const char *wrapper, const char *self) {
	c64_test_begin("sealed worker artifacts match local compilation before and after worker replacement");
	c64_frozen r = example();
	c64_artifact local, result;
	c64_worker w = {.fd = -1, .path = path};
	C64_REQUIRE(c64_compile_local(&r, &local) == C64_OK);
	C64_REQUIRE(c64_worker_compile(&w, &r, &result) == C64_OK);
	C64_CHECK(!memcmp(local.digest.bytes, result.digest.bytes, 32));
	C64_REQUIRE(kill(w.pid, SIGKILL) == 0);
	C64_CHECK(c64_worker_compile(&w, &r, &result) != C64_OK && w.fd < 0 && !w.pid);
	C64_REQUIRE(c64_worker_compile(&w, &r, &result) == C64_OK);
	C64_CHECK(!memcmp(local.digest.bytes, result.digest.bytes, 32));
	c64_worker_close(&w);
	c64_test_begin("stopped worker is timed out, reaped and replaced");
	w.path = wrapper;
	C64_CHECK(c64_worker_compile(&w, &r, &result) != C64_OK && w.fd < 0 && !w.pid);
	C64_REQUIRE(c64_worker_compile(&w, &r, &result) == C64_OK);
	C64_CHECK(!memcmp(local.digest.bytes, result.digest.bytes, 32));
	c64_worker_close(&w);
	c64_test_begin("clean-exec supervisor handshake binds generation and child process");
	char *args[] = {(char *)self, "--boot-probe", nullptr};
	int status = -1;
	C64_CHECK(c64_supervise(self, args, 42, &status) && status == 23);
	C64_CHECK(!c64_supervise(self, args, 43, &status));
}
typedef struct {
	const char *path;
	unsigned index;
	bool ok;
} writer;
static void *cache_writer(void *opaque) {
	writer *w = opaque;
	c64_run_config cfg = c64_run_config_default();
	cfg.cache_mode = C64_CACHE_DIRECTORY;
	cfg.cache_directory = w->path;
	cfg.cache_bytes = 256 * 1024;
	c64_storage disk;
	c64_storage_open(&disk, &cfg);
	c64_frozen r = example();
	w->ok = disk.dir >= 0;
	for (unsigned i = 0; w->ok && i < 20; ++i) {
		r.key.pc.value = 0x40000 + 8 * ((i + w->index) % 12);
		c64_artifact a, copy;
		w->ok = c64_compile_local(&r, &a) == C64_OK && c64_pack_put(&disk, &r.key, &a) &&
				c64_pack_get(&disk, &r, &copy) && !memcmp(a.digest.bytes, copy.digest.bytes, 32);
	}
	c64_storage_close(&disk);
	return nullptr;
}
void c64_test_cache_directory(const char *directory) {
	c64_test_begin("concurrent publication, immutable readers and private cache key initialization");
	pthread_t threads[16];
	writer writers[16];
	for (unsigned i = 0; i < 16; ++i) {
		writers[i] = (writer){directory, i, false};
		C64_REQUIRE(!pthread_create(&threads[i], nullptr, cache_writer, &writers[i]));
	}
	for (unsigned i = 0; i < 16; ++i) {
		C64_REQUIRE(!pthread_join(threads[i], nullptr));
		C64_CHECK(writers[i].ok);
	}
	c64_test_begin("source validation, cross-image rebinding, malformed and versioned packs");
	c64_frozen r = example();
	c64_run_config cfg = c64_run_config_default();
	cfg.cache_mode = C64_CACHE_DIRECTORY;
	cfg.cache_directory = directory;
	c64_storage disk;
	c64_storage_open(&disk, &cfg);
	c64_artifact a, copy;
	C64_REQUIRE(c64_compile_local(&r, &a) == C64_OK && c64_pack_get(&disk, &r, &copy));
	r.key.image.bytes[0] = 22;
	++r.key.mapping_epoch;
	C64_CHECK(c64_pack_get(&disk, &r, &copy) && copy.key.image.bytes[0] == 22 &&
				copy.key.mapping_epoch == 24);
	++r.key.source[0];
	C64_CHECK(!c64_pack_get(&disk, &r, &copy));
	--r.key.source[0];
	c64_test_begin("signed prefix records preserve the requested suffix and executed instruction count");
	c64_frozen full = r, prefix = r;
	full.key.flags |= C64_DEAD_NEXT;
	prefix.key.count = 1;
	c64_artifact shortened;
	C64_REQUIRE(c64_compile_local(&prefix, &shortened) == C64_OK);
	C64_REQUIRE(c64_pack_put(&disk, &full.key, &shortened));
	c64_frozen changed = full;
	++changed.key.source[1];
	C64_CHECK(!c64_pack_get(&disk, &changed, &copy) && changed.key.count == 2);
	C64_REQUIRE(c64_pack_get(&disk, &full, &copy));
	C64_CHECK(full.key.count == 1 && full.key.flags == prefix.key.flags &&
				!memcmp(shortened.digest.bytes, copy.digest.bytes, 32));
	c64_digest id;
	C64_REQUIRE(c64_pack_id(&r.key, &id));
	char name[80];
	c64_digest_hex(&id, name);
	strcpy(name + 64, ".c64pack");
	unsigned offsets[] = {8, 16, 48, 120};
	for (unsigned i = 0; i < C64_COUNT(offsets); ++i) {
		int fd = openat(disk.dir, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
		uint8_t byte;
		C64_REQUIRE(fd >= 0 && pread(fd, &byte, 1, offsets[i]) == 1);
		byte ^= 0x80;
		C64_REQUIRE(pwrite(fd, &byte, 1, offsets[i]) == 1);
		close(fd);
		C64_CHECK(!c64_pack_get(&disk, &r, &copy));
		C64_REQUIRE(c64_pack_put(&disk, &r.key, &a) && c64_pack_get(&disk, &r, &copy));
	}
	c64_storage_close(&disk);
	c64_test_begin("shrinking allocation budget prunes oldest owned files on open");
	cfg.cache_bytes = 4096;
	c64_storage_open(&disk, &cfg);
	C64_CHECK(disk.dir >= 0 && disk.used <= 4096);
	c64_storage_close(&disk);
	test_shm_cache(&r, &a);
}
