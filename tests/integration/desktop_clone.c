#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdalign.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static alignas(16) unsigned char child_stack[65536];

static int child(void *arg) {
	(void)arg;
	/* Cross the fork cold threshold in a block unique to the child. */
	for (unsigned i = 0; i < 64; ++i)
		if (getpid() <= 0)
			return 1;
	return umask(0077) != 0022 || chdir("..") != 0;
}

int main(int argc, char **argv) {
	if (argc != 2)
		return 1;
	int flags = SIGCHLD;
	if (!strcmp(argv[1], "clone"))
		flags = 0; /* A zero exit signal forces raw clone instead of fork. */
	else if (!strcmp(argv[1], "clone-fs"))
		flags |= CLONE_FS;
	else if (!strcmp(argv[1], "vfork-fs"))
		flags |= CLONE_FS | CLONE_VM | CLONE_VFORK;
	else if (strcmp(argv[1], "fork"))
		return 2;

	struct stat expected, actual;
	int shared = flags & CLONE_FS;
	if (stat(shared ? ".." : ".", &expected))
		return 3;
	mode_t saved = umask(0022);
	pid_t pid = clone(child, child_stack + sizeof(child_stack), flags, NULL);
	if (pid == -1 && errno == EINVAL && flags != SIGCHLD)
		return 77;
	int status;
	if (pid < 0 || waitpid(pid, &status, flags ? 0 : __WCLONE) != pid || status)
		return 4;
	if (umask(saved) != (shared ? 0077 : 0022) || stat(".", &actual) ||
		actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino)
		return 5;
	printf("Desktop %s child compilation and filesystem state passed\n", argv[1]);
	return 0;
}
