#ifndef C64_FORMAL_STRESS_H
#define C64_FORMAL_STRESS_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* GenMC explores one finite execution. Native threads rendezvous before
	each fresh instance, never between publication and observation. */
#ifdef __GENMC__
enum { ROUNDS = 1 };
#else
#include <stdio.h>
enum { ROUNDS = 8192 };
static pthread_barrier_t start;
#endif

static void step(unsigned round, unsigned actor);
static void check_final(unsigned round);

static void *worker(void *arg) {
	unsigned actor = *(unsigned *)arg;
	for (unsigned i = 0; i < ROUNDS; ++i) {
#ifndef __GENMC__
		int rc = pthread_barrier_wait(&start);
		assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
#endif
		step(i, actor);
	}
	return NULL;
}

static int exercise(unsigned count) {
	static unsigned actors[] = {0, 1, 2};
	pthread_t threads[2];
	assert(count == 2 || count == 3);
#ifndef __GENMC__
	assert(pthread_barrier_init(&start, NULL, count) == 0);
#endif
	for (unsigned i = 0; i < count - 1; ++i)
		assert(pthread_create(&threads[i], NULL, worker, &actors[i]) == 0);
	worker(&actors[count - 1]);
	for (unsigned i = 0; i < count - 1; ++i)
		assert(pthread_join(threads[i], NULL) == 0);
	for (unsigned i = 0; i < ROUNDS; ++i)
		check_final(i);
#ifndef __GENMC__
	assert(pthread_barrier_destroy(&start) == 0);
	printf("passed %u rounds with %u threads\n", (unsigned)ROUNDS, count);
#endif
	return 0;
}
#endif
