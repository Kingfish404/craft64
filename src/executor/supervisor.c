#include "executor/executor.h"
#include "base/endian.h"
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

bool c64_exec_boot(int fd, uint64_t generation) {
    uint8_t pid[8];
    c64_store_le64(pid, (uint64_t)getpid());
    c64_control boot = {C64_BOOT, 2, generation, 1, C64_OK, false}, ack;
    size_t n;
    bool ok = c64_send(fd, &boot, (c64_byte_span){pid, 8}, -1, 5000) &&
              c64_receive(fd, &ack, nullptr, 0, &n, nullptr, 5000) && ack.reply &&
              ack.channel == C64_BOOT && ack.op == 2 && ack.id == 1 && ack.generation == generation &&
              !ack.status;
    close(fd);
    return ok;
}
bool c64_supervise(const char *path, char *const argv[], uint64_t generation, int *status) {
    int pair[2];
    if (!generation || !c64_ipc_pair(pair, false))
        return false;
    pid_t pid = 0;
    bool ok = c64_spawn_channel(path, argv, pair[1], &pid);
    close(pair[1]);
    c64_control boot;
    size_t n;
    uint8_t bytes[8];
    ok = ok && c64_receive(pair[0], &boot, bytes, 8, &n, nullptr, 5000) && boot.channel == C64_BOOT &&
         boot.op == 2 && boot.id == 1 && !boot.reply && boot.generation == generation && n == 8 &&
         c64_load_le64(bytes) == (uint64_t)pid;
    if (ok) {
        boot.reply = true;
        ok = c64_send(pair[0], &boot, (c64_byte_span){0}, -1, 5000);
    }
    close(pair[0]);
    if (!ok) {
        c64_child_reap(pid, true);
        return false;
    }
    int child;
    while (waitpid(pid, &child, 0) < 0)
        if (errno != EINTR)
            return false;
    *status = WIFEXITED(child) ? WEXITSTATUS(child) : 128 + WTERMSIG(child);
    return true;
}
