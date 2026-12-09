#define _POSIX_C_SOURCE 200809L
#include "../concurrency/bench.h"
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

struct shard {
    uint64_t begin, end, checksum;
    unsigned atomic_iters;
};

static _Atomic uint64_t total;
static pthread_barrier_t start_line;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static uint64_t counter;

static void checked(int rc, const char *operation) {
    if (rc) {
        fprintf(stderr, "%s: %s\n", operation, strerror(rc));
        exit(EXIT_FAILURE);
    }
}

static void ready(void) {
    int rc = pthread_barrier_wait(&start_line);
    if (rc != PTHREAD_BARRIER_SERIAL_THREAD)
        checked(rc, "pthread_barrier_wait");
}

static uint64_t splitmix64(uint64_t index) {
    uint64_t z = (index + 1) * UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static void *compute(void *arg) {
    struct shard *s = arg;
    uint64_t sum = 0;
    ready();
    for (uint64_t i = s->begin; i < s->end; ++i)
        sum ^= splitmix64(i);
    s->checksum = sum;
    return NULL;
}

static void *atomics(void *arg) {
    struct shard *s = arg;
    ready();
    for (unsigned i = 0; i < s->atomic_iters; ++i) {
        if (i % 2 == 0)
            atomic_fetch_add_explicit(&total, 1, memory_order_relaxed);
        else {
            uint64_t old = atomic_load_explicit(&total, memory_order_relaxed);
            while (!atomic_compare_exchange_weak_explicit(&total, &old, old + 1,
                                                          memory_order_relaxed, memory_order_relaxed)) {
                /* The failed exchange reloads old. */
            }
        }
    }
    return NULL;
}

struct player {
    unsigned turn, rounds;
};

static void *pingpong(void *arg) {
    const struct player *p = arg;
    for (unsigned i = 0; i < p->rounds; ++i) {
        checked(pthread_mutex_lock(&mutex), "pthread_mutex_lock");
        while (counter % 2 != p->turn)
            checked(pthread_cond_wait(&changed, &mutex), "pthread_cond_wait");
        ++counter;
        checked(pthread_cond_signal(&changed), "pthread_cond_signal");
        checked(pthread_mutex_unlock(&mutex), "pthread_mutex_unlock");
    }
    return NULL;
}

static double run_shards(unsigned n, pthread_t *ids, struct shard *shards, void *(*work)(void *)) {
    checked(pthread_barrier_init(&start_line, NULL, n + 1), "pthread_barrier_init");
    for (unsigned i = 0; i < n; ++i)
        checked(pthread_create(&ids[i], NULL, work, &shards[i]), "pthread_create");
    uint64_t start = now_ns();
    ready();
    for (unsigned i = 0; i < n; ++i)
        checked(pthread_join(ids[i], NULL), "pthread_join");
    double ms = elapsed_ms(start);
    checked(pthread_barrier_destroy(&start_line), "pthread_barrier_destroy");
    return ms;
}

int main(int argc, char **argv) {
    if (argc > 5)
        fail("usage: mt [threads [work_iters [atomic_iters [pingpong_iters]]]]");
    unsigned n = argc > 1 ? argument(argv[1]) : 4;
    unsigned work = argc > 2 ? argument(argv[2]) : 2000000;
    unsigned increments = argc > 3 ? argument(argv[3]) : 200000;
    unsigned rounds = argc > 4 ? argument(argv[4]) : 5000;
    if (n == UINT32_MAX)
        fail("too many threads for start barrier");
    pthread_t *ids = calloc(n, sizeof(*ids));
    struct shard *shards = calloc(n, sizeof(*shards));
    if (!ids || !shards)
        system_error("calloc");
    for (uint64_t i = 0; i < n; ++i)
        shards[i] = (struct shard){work * i / n, work * (i + 1) / n, 0, increments};

    double ms = run_shards(n, ids, shards, compute);
    uint64_t sum = 0, reference = 0;
    for (unsigned i = 0; i < n; ++i)
        sum ^= shards[i].checksum;
    for (unsigned i = 0; i < work; ++i)
        reference ^= splitmix64(i);
    if (sum != reference)
        fail("compute checksum mismatch");
    printf("threads=%u compute_ms=%.6f compute_mops=%.6f checksum=%016" PRIx64 "\n",
           n, ms, work / (ms * 1000), sum);

    ms = run_shards(n, ids, shards, atomics);
    uint64_t count = atomic_load_explicit(&total, memory_order_relaxed);
    if (count != (uint64_t)n * increments)
        fail("atomic total mismatch");
    printf("atomic_ms=%.6f atomic_mops=%.6f total=%" PRIu64 "\n", ms, (double)count / (ms * 1000), count);
    free(shards);
    free(ids);

    pthread_t pair[2];
    struct player players[2] = {{0, rounds}, {1, rounds}};
    uint64_t start = now_ns();
    for (unsigned i = 0; i < 2; ++i)
        checked(pthread_create(&pair[i], NULL, pingpong, &players[i]), "pthread_create");
    for (unsigned i = 0; i < 2; ++i)
        checked(pthread_join(pair[i], NULL), "pthread_join");
    ms = elapsed_ms(start);
    if (counter != (uint64_t)2 * rounds)
        fail("ping-pong counter mismatch");
    printf("pingpong_ms=%.6f pingpong_kops=%.6f counter=%" PRIu64 "\n", ms, (double)counter / ms, counter);
    return 0;
}
