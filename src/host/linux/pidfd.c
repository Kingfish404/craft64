#define _GNU_SOURCE
#include "ipc/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <stdlib.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
bool c64_child_channel(int channel) {
    if (channel != 3 && dup2(channel, 3) < 0)
        return false;
    if (fcntl(3, F_SETFD, FD_CLOEXEC))
        return false;
#if defined(SYS_close_range)
    if (!syscall(SYS_close_range, 4u, ~0u, 0u))
        return true;
#endif
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    closefrom(4);
    return true;
#endif
#endif
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0)
        return false;
    for (int fd = 4; fd < limit; ++fd)
        close(fd);
    return true;
}
bool c64_spawn_channel(const char *path, char *const argv[], int channel, pid_t *pid) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions))
        return false;
    int err = posix_spawn_file_actions_adddup2(&actions, channel, 3);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    if (!err)
        err = posix_spawn_file_actions_addclosefrom_np(&actions, 4);
#endif
#endif
    size_t n = 0;
    while (environ[n])
        ++n;
    char **env = calloc(n + 2, sizeof(*env));
    if (!env)
        err = ENOMEM;
    if (!err) {
        size_t kept = 0;
        for (size_t i = 0; i < n; ++i)
            if (strncmp(environ[i], "CRAFT64_COMPILER_FD=", 20))
                env[kept++] = environ[i];
        env[kept] = "CRAFT64_COMPILER_FD=3";
        err = posix_spawnp(pid, path, &actions, nullptr, argv, env);
    }
    free(env);
    posix_spawn_file_actions_destroy(&actions);
    return !err;
}
void c64_child_reap(pid_t pid, bool terminate) {
    if (pid <= 0)
        return;
    if (terminate) {
        bool sent = false;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
        int fd = (int)syscall(SYS_pidfd_open, pid, 0);
        if (fd >= 0) {
            sent = syscall(SYS_pidfd_send_signal, fd, SIGKILL, nullptr, 0) == 0;
            close(fd);
        }
#endif
        if (!sent)
            kill(pid, SIGKILL);
    }
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
}
