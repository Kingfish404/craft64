#define _POSIX_C_SOURCE 200809L
#include "linux/calls.h"
#include "base/endian.h"
#include "executor/executor.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int64_t c64_getcwd(c64_process *p, const uint64_t a[6]) {
    if (a[1] < 2)
        return -C64_ERANGE;
    return c64_copyout(p, a[0], "/", 2) ? -C64_EFAULT : 2;
}

int64_t c64_readlinkat(c64_process *p, const uint64_t a[6]) {
    char path[C64_PATH_LIMIT];
    int err = c64_guest_path(p->vm, a[1], path);
    if (err)
        return -err;
    if ((int64_t)a[3] <= 0)
        return -C64_EINVAL;
    if (!strcmp(path, "/proc/self/exe") || !strcmp(path, "/proc/1/exe")) {
        if (!p->exe_path)
            return -C64_ENOENT;
        size_t len = strlen(p->exe_path);
        if (len > a[3])
            len = (size_t)a[3];
        return c64_copyout(p, a[2], p->exe_path, len) ? -C64_EFAULT : (int64_t)len;
    }
    int fd = c64_path_open(p, a[0], path, C64_O_NOFOLLOW | C64_STAT_LINK, nullptr, nullptr);
    if (fd < 0)
        return -c64_guest_errno(errno);
    close(fd);
    return -C64_EINVAL;
}

int64_t c64_dup(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    return f ? c64_fd_install(p, f, 0, false) : -C64_EBADF;
}

int64_t c64_dup3(c64_process *p, const uint64_t a[6]) {
    if (a[0] == a[1] || (a[2] & ~(uint64_t)C64_O_CLOEXEC))
        return -C64_EINVAL;
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f || a[1] >= C64_FD_LIMIT)
        return -C64_EBADF;
    if (c64_fd_slots(p)[a[1]].file)
        (void)c64_fd_close(p, a[1]);
    return c64_fd_install(p, f, (unsigned)a[1], a[2] != 0);
}

int64_t c64_fcntl(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f)
        return -C64_EBADF;
    const unsigned mutable = 0x400u | C64_O_NONBLOCK;
    switch (a[1]) {
    case 0:
    case 1030:
        return a[2] < C64_FD_LIMIT ? c64_fd_install(p, f, (unsigned)a[2], a[1] == 1030) : -C64_EINVAL;
    case 1: return c64_fd_slots(p)[a[0]].cloexec;
    case 2: c64_fd_slots(p)[a[0]].cloexec = (a[2] & 1) != 0; return 0;
    case 3: return f->flags;
    case 4:
        if (a[2] & ~(uint64_t)(mutable | f->flags | 3u))
            return -C64_EINVAL;
        f->flags = (f->flags & ~mutable) | ((unsigned)a[2] & mutable);
        return 0;
    default: return -C64_EINVAL;
    }
}

int64_t c64_pipe2(c64_process *p, const uint64_t a[6]) {
    if (a[1] & ~(uint64_t)(C64_O_NONBLOCK | C64_O_CLOEXEC))
        return -C64_EINVAL;
    c64_pipe *pipe = calloc(1, sizeof(*pipe));
    if (!pipe)
        return -C64_ENOMEM;
    int fds[2] = {-1, -1};
    int error = C64_ENOMEM;
    uint8_t pair[8];
    for (unsigned i = 0; i < 2; ++i) {
        c64_file *f = calloc(1, sizeof(*f));
        if (!f)
            goto fail;
        *f = (c64_file){.host = -1, .pipe = pipe, .kind = i ? C64_PIPE_W : C64_PIPE_R,
                        .flags = ((unsigned)a[1] & C64_O_NONBLOCK) | i};
        fds[i] = c64_fd_install(p, f, 0, (a[1] & C64_O_CLOEXEC) != 0);
        if (fds[i] < 0) {
            free(f);
            error = C64_EMFILE;
            goto fail;
        }
        ++pipe->ends;
        c64_store_le32(pair + 4 * i, (uint32_t)fds[i]);
    }
    if (!c64_copyout(p, a[0], pair, sizeof(pair)))
        return 0;
    error = C64_EFAULT;
fail:
    if (fds[0] < 0)
        free(pipe);
    for (unsigned i = 0; i < 2; ++i)
        if (fds[i] >= 0)
            (void)c64_fd_close(p, (unsigned)fds[i]);
    return -error;
}

int64_t c64_lseek(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f)
        return -C64_EBADF;
    if (f->host < 0)
        return -C64_ESPIPE;
    if (f->directory) {
        if (a[1] || a[2])
            return -C64_EINVAL;
        rewinddir(f->directory);
        f->pending = nullptr;
        f->scratch_cursor = 0;
    }
    uint64_t base = 0;
    if (a[2] == 1)
        base = f->offset;
    else if (a[2] == 2) {
        struct stat st;
        if (fstat(f->host, &st) < 0)
            return -c64_guest_errno(errno);
        base = (uint64_t)st.st_size;
    } else if (a[2])
        return -C64_EINVAL;
    if (a[1] > INT64_MAX ? -a[1] > base : a[1] > INT64_MAX - base)
        return -C64_EINVAL;
    f->offset = base + a[1];
    return (int64_t)f->offset;
}

int64_t c64_ftruncate(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f)
        return -C64_EBADF;
    if (f->host < 0 || !(f->flags & 3) || a[1] > INT64_MAX)
        return -C64_EINVAL;
    if (a[1] > C64_IO_LIMIT)
        return -C64_EFBIG;
    return ftruncate(f->host, (off_t)a[1]) == 0 ? 0 : -c64_guest_errno(errno);
}

static int64_t sync_file(c64_process *p, uint64_t fd, bool data) {
    c64_file *f = c64_fd_get(p, fd);
    if (!f)
        return -C64_EBADF;
    if (f->host < 0)
        return -C64_EINVAL;
#ifdef __linux__
    if (data)
        return fdatasync(f->host) == 0 ? 0 : -c64_guest_errno(errno);
#else
    (void)data;
#endif
    return fsync(f->host) == 0 ? 0 : -c64_guest_errno(errno);
}
int64_t c64_fsync(c64_process *p, const uint64_t a[6]) { return sync_file(p, a[0], false); }
int64_t c64_fdatasync(c64_process *p, const uint64_t a[6]) { return sync_file(p, a[0], true); }
int64_t c64_ioctl(c64_process *p, const uint64_t a[6]) {
    return c64_fd_get(p, a[0]) ? -C64_ENOTTY : -C64_EBADF;
}
