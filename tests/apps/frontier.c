#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t delivered;
static void observe(int sig) { delivered = sig; }
static void *worker(void *arg) { return arg; }

int main(void) {
    pthread_t thread;
    int token = 1;
    int rc = pthread_create(&thread, NULL, worker, &token);
    void *result = NULL;
    if (!rc && (pthread_join(thread, &result) || result != &token))
        return 1;
    printf("pthread_create=%d\n", rc);
    /* SIGCHLD-only clone has fork semantics and a separate address space. */
    long child = syscall(SYS_clone, (unsigned long)SIGCHLD, 0L, 0L, 0L, 0L);
    if (!child)
        _exit(0);
    int err = child < 0 ? errno : 0;
    if (child > 0 && waitpid((pid_t)child, &rc, 0) != child)
        return 2;
    printf("clone=%d\n", err);
    struct sigaction action = {.sa_handler = observe};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL))
        return 3;
    rc = raise(SIGUSR1);
    printf("signal=%d delivered=%d\n", rc ? errno : 0, (int)delivered);
    delivered = 0;
    if (sigaction(SIGALRM, &action, NULL))
        return 4;
    struct itimerval timer = {.it_value = {.tv_usec = 1000}};
    rc = setitimer(ITIMER_REAL, &timer, NULL);
    err = rc ? errno : 0;
    const struct timespec tick = {.tv_nsec = 1000000};
    for (unsigned i = 0; !err && !delivered && i < 1000; ++i)
        nanosleep(&tick, NULL);
    printf("timer=%d delivered=%d\n", err, (int)delivered);
    pid_t pid = fork();
    if (!pid)
        _exit(0);
    err = pid < 0 ? errno : 0;
    if (pid > 0 && waitpid(pid, &rc, 0) != pid)
        return 4;
    printf("fork=%d\n", err);
    char *args[] = {(char *)"missing", NULL};
    execve("/craft64-absent-executable", args, args + 1);
    printf("execve=%d\n", errno);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    printf("socket=%d\n", fd < 0 ? errno : 0);
    if (fd >= 0)
        close(fd);
    return 0;
}
