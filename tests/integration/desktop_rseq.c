#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/rseq.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t delivered;
static _Atomic unsigned entered;
static pthread_t target;

static void handler(int sig) {
	delivered = sig;
}

static void *worker(void *arg) {
	if (arg) {
		while (!atomic_load_explicit(&entered, memory_order_acquire))
			sched_yield();
		assert(pthread_kill(target, SIGUSR1) == 0);
	}
	return NULL;
}

int main(int argc, char **argv) {
	assert(argc == 2);
	int send = !strcmp(argv[1], "signal");
	assert(send || !strcmp(argv[1], "slice"));
	struct sigaction action = {.sa_handler = handler};
	sigemptyset(&action.sa_mask);
	assert(sigaction(SIGUSR1, &action, NULL) == 0);
	target = pthread_self();
	pthread_t thread;
	assert(pthread_create(&thread, NULL, worker, send ? &target : NULL) == 0);
	if (!send)
		assert(pthread_join(thread, NULL) == 0);

	struct rseq *area = (struct rseq *)((char *)__builtin_thread_pointer() + __rseq_offset);
	assert(__rseq_size && area->cpu_id < (uint32_t)INT32_MAX);
	assert(syscall(SYS_rseq, area, sizeof(*area), 0, RSEQ_SIG) == -1 && errno == EBUSY);
	struct rseq_cs cs = {0};
	unsigned aborted;
	/* A joined guest can still have a host worker finishing teardown. The
		slice test requests a finite budget explicitly. The unbounded JIT test
		sends a directed signal only after the critical section is published.
		Returning to the interrupted loop instead of the abort IP must fail. */
	__asm__ volatile(
		"adr x9, 1f\n"
		"adr x10, 3f\n"
		"sub x10, x10, x9\n"
		"stp x9, x10, [%[cs], #8]\n"
		"adr x9, 4f\n"
		"str x9, [%[cs], #24]\n"
		"mov w9, #1\n"
		"1: str %[cs], [%[area], #8]\n"
		"stlr w9, [%[entered]]\n"
		"2: ldr w9, [%[delivered]]\n"
		"cbz w9, 2b\n"
		"3: mov %w[out], #0\n"
		"b 5f\n"
		".word 0xd428bc00\n"
		"4: mov %w[out], #1\n"
		"5:" : [out] "=r"(aborted) : [cs] "r"(&cs), [area] "r"(area),
			[entered] "r"(&entered), [delivered] "r"(&delivered) : "x9", "x10", "memory");
	assert(aborted && area->rseq_cs == 0);
	if (send) {
		/* A finite interpreter slice may end just before the release store. */
		atomic_store_explicit(&entered, 1, memory_order_release);
		assert(pthread_join(thread, NULL) == 0);
		assert(delivered == SIGUSR1);
	} else {
		assert(!delivered);
	}
	printf("Desktop rseq %s abort and descriptor clearing passed\n", argv[1]);
	return 0;
}
