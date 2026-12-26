#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* A dynamically linked guest exercises the allocator thunks. Keep a sibling's
	cache populated while the calling thread creates a short-lived child. */
enum { COUNT = 200, SIZE = 368 };
static int ready[2], resume[2];
static pthread_barrier_t barrier;
static alignas(16) char child_stack[65536];

static int child(void *arg) {
	(void)arg;
	return 0;
}

static void *worker(void *arg) {
	unsigned *slots[COUNT];
	for (unsigned i = 0; i < COUNT; ++i) {
		slots[i] = malloc(SIZE);
		if (!slots[i])
			_exit(10);
	}
	for (unsigned i = 0; i < COUNT; ++i)
		free(slots[i]);
	char ch;
	if (write(ready[1], "r", 1) != 1)
		_exit(11);
	if (arg)
		pthread_barrier_wait(&barrier);
	else if (read(resume[0], &ch, 1) != 1)
		_exit(12);
	/* The parent must still own each chunk exactly once. */
	for (unsigned i = 0; i < COUNT; ++i) {
		slots[i] = malloc(SIZE);
		if (!slots[i])
			_exit(13);
		*slots[i] = 0x12300000u + i;
	}
	for (unsigned i = 0; i < COUNT; ++i)
		if (*slots[i] != 0x12300000u + i)
			_exit(14);
	for (unsigned i = 0; i < COUNT; ++i)
		free(slots[i]);
	return NULL;
}

int main(int argc, char **argv) {
	if (argc != 2)
		return 1;
	if (!strcmp(argv[1], "exec")) {
		execl(argv[0], argv[0], "futex", (char *)NULL);
		return 7;
	}
	int use_futex = !strcmp(argv[1], "futex");
	int flags = !strcmp(argv[1], "fork") ? SIGCHLD : CLONE_VM | CLONE_VFORK | SIGCHLD;
	pthread_t thread;
	if (pipe(ready) || pipe(resume) || pthread_barrier_init(&barrier, NULL, 2) ||
		pthread_create(&thread, NULL, worker, use_futex ? &barrier : NULL))
		return 2;
	char ch;
	if (read(ready[0], &ch, 1) != 1)
		return 3;
	if (use_futex)
		usleep(20000); /* Allow the waiter to sleep on the original mapping. */
	pid_t pid = clone(child, child_stack + sizeof(child_stack), flags, NULL);
	int status;
	if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
		return 4;
	if (use_futex)
		pthread_barrier_wait(&barrier);
	else if (write(resume[1], "w", 1) != 1)
		return 5;
	if (pthread_join(thread, NULL))
		return 6;
	pthread_barrier_destroy(&barrier);
	printf("Desktop %s preserved sibling allocations and wakeups\n", argv[1]);
	return 0;
}
