#define _GNU_SOURCE
#include "linux/calls.h"
#include "executor/executor.h"
#include "base/endian.h"
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#ifdef __linux__
#include <sys/vfs.h>
#include <sys/sysmacros.h>
#else
#include <sys/mount.h>
#endif

static int stat_record(int host, bool pipe, uint8_t data[128]) {
    if (host < 0) {
        c64_store_le32(data + 16, pipe ? 0010600u : 0020666u);
        c64_store_le32(data + 20, 1);
        c64_store_le32(data + 56, C64_PAGE_SIZE);
    } else {
        struct stat st;
        if (fstat(host, &st) < 0)
            return -c64_guest_errno(errno);
        c64_store_le64(data, (uint64_t)st.st_dev);
        c64_store_le64(data + 8, st.st_ino);
        c64_store_le32(data + 16, st.st_mode);
        uint64_t links = st.st_nlink;
        c64_store_le32(data + 20, links > UINT32_MAX ? UINT32_MAX : (uint32_t)links);
        c64_store_le32(data + 24, st.st_uid);
        c64_store_le32(data + 28, st.st_gid);
        c64_store_le64(data + 32, (uint64_t)st.st_rdev);
        c64_store_le64(data + 48, (uint64_t)st.st_size);
        uint64_t block_size = (uint64_t)st.st_blksize;
        c64_store_le32(data + 56, block_size > UINT32_MAX ? UINT32_MAX : (uint32_t)block_size);
        c64_store_le64(data + 64, (uint64_t)st.st_blocks);
#ifdef __APPLE__
        const struct timespec times[] = {st.st_atimespec, st.st_mtimespec, st.st_ctimespec};
#else
        const struct timespec times[] = {st.st_atim, st.st_mtim, st.st_ctim};
#endif
        for (size_t i = 0; i < 3; ++i) {
            c64_store_le64(data + 72 + i * 16, (uint64_t)times[i].tv_sec);
            c64_store_le64(data + 80 + i * 16, (uint64_t)times[i].tv_nsec);
        }
    }
    return 0;
}

int64_t c64_fd_metadata(c64_process *p, int host, bool pipe, uint64_t address, bool extended) {
    uint8_t data[128] = {0};
    int error = stat_record(host, pipe, data);
    if (error)
        return error;
#ifdef __linux__
    if (p->desktop && host >= 0 && S_ISDIR(c64_load_le32(data + 16)) && c64_load_le32(data + 20) > 3) {
        struct stat task;
        if (stat("/proc/self/task", &task) == 0 && c64_load_le64(data) == (uint64_t)task.st_dev &&
            c64_load_le64(data + 8) == task.st_ino) {
            pthread_mutex_lock(&p->thread_lock);
            unsigned lt = __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED);
            uint32_t threads = lt ? (uint32_t)lt : 1u;
            pthread_mutex_unlock(&p->thread_lock);
            c64_store_le32(data + 20, 2u + threads);
        }
    }
#endif
    if (!extended)
        return c64_copyout(p, address, data, sizeof(data));
    uint8_t x[256] = {0};
    c64_store_le32(x, 0x7ff);
    memcpy(x + 4, data + 56, 4);
    memcpy(x + 16, data + 20, 12);
    memcpy(x + 28, data + 16, 2);
    memcpy(x + 32, data + 8, 8);
    memcpy(x + 40, data + 48, 8);
    memcpy(x + 48, data + 64, 8);
    memcpy(x + 64, data + 72, 12);
    memcpy(x + 96, data + 104, 12);
    memcpy(x + 112, data + 88, 12);
    dev_t dev = (dev_t)c64_load_le64(data), rdev = (dev_t)c64_load_le64(data + 32);
    c64_store_le32(x + 128, (uint32_t)major(rdev));
    c64_store_le32(x + 132, (uint32_t)minor(rdev));
    c64_store_le32(x + 136, (uint32_t)major(dev));
    c64_store_le32(x + 140, (uint32_t)minor(dev));
    return c64_copyout(p, address, x, sizeof(x));
}

int64_t c64_stat(c64_process *p, uint64_t fd, uint64_t address) {
    c64_file *f = c64_fd_get(p, fd);
    return f ? c64_fd_metadata(p, f->host, f->pipe != nullptr, address, false) : -C64_EBADF;
}

static int64_t stat_at(c64_process *p, uint64_t dirfd, uint64_t pathname, uint64_t flags,
                       uint64_t out, bool extended) {
    uint64_t allowed = extended ? UINT64_C(0x7900) : UINT64_C(0x1900);
    if ((flags & ~allowed) || (flags & 0x6000) == 0x6000)
        return -C64_EINVAL;
    char path[C64_PATH_LIMIT];
    int error = c64_guest_path(p->vm, pathname, path);
    if (error)
        return -error;
    if (!path[0] && (flags & 0x1000)) {
        c64_file *f = c64_fd_get(p, dirfd);
        if (f)
            return c64_fd_metadata(p, f->host, f->pipe != nullptr, out, extended);
        if ((uint32_t)dirfd != (uint32_t)C64_AT_FDCWD || p->root < 0)
            return -C64_EBADF;
        return c64_fd_metadata(p, p->root, false, out, extended);
    }
    int fd = c64_path_open(p, dirfd, path, flags & 0x100 ? C64_STAT_LINK | C64_O_NOFOLLOW : 0, nullptr, nullptr);
    if (fd < 0)
        return -c64_guest_errno(errno);
    int64_t result = c64_fd_metadata(p, fd, false, out, extended);
    close(fd);
    return result;
}

int64_t c64_fstatat(c64_process *p, const uint64_t a[6]) {
    return stat_at(p, a[0], a[1], a[3], a[2], false);
}

int64_t c64_statx(c64_process *p, const uint64_t a[6]) {
    if (a[3] & UINT64_C(0x80000000))
        return -C64_EINVAL;
    return stat_at(p, a[0], a[1], a[2], a[4], true);
}

int64_t c64_fd_filesystem(c64_process *p, int host, uint64_t address) {
    struct statfs st;
    if (fstatfs(host, &st) < 0)
        return -c64_guest_errno(errno);
    uint8_t b[120] = {0};
    c64_store_le64(b, (uint64_t)st.f_type);
    c64_store_le64(b + 8, (uint64_t)st.f_bsize);
    c64_store_le64(b + 16, (uint64_t)st.f_blocks);
    c64_store_le64(b + 24, (uint64_t)st.f_bfree);
    c64_store_le64(b + 32, (uint64_t)st.f_bavail);
    c64_store_le64(b + 40, (uint64_t)st.f_files);
    c64_store_le64(b + 48, (uint64_t)st.f_ffree);
#ifdef __linux__
    c64_store_le32(b + 56, (uint32_t)st.f_fsid.__val[0]);
    c64_store_le32(b + 60, (uint32_t)st.f_fsid.__val[1]);
    c64_store_le64(b + 64, (uint64_t)st.f_namelen);
    c64_store_le64(b + 72, (uint64_t)st.f_frsize);
    c64_store_le64(b + 80, (uint64_t)st.f_flags);
#else
    c64_store_le64(b + 64, 255);
    c64_store_le64(b + 72, (uint64_t)st.f_bsize);
#endif
    return c64_copyout(p, address, b, sizeof(b));
}

int64_t c64_statfs(c64_process *p, const uint64_t a[6]) {
    char path[C64_PATH_LIMIT];
    int error = c64_guest_path(p->vm, a[0], path);
    if (error)
        return -error;
    int host = c64_path_open(p, C64_AT_FDCWD, path, 0, nullptr, nullptr);
    if (host < 0)
        return -c64_guest_errno(errno);
    int64_t result = c64_fd_filesystem(p, host, a[1]);
    close(host);
    return result;
}

int64_t c64_fstatfs(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f)
        return -C64_EBADF;
    if (f->host >= 0)
        return c64_fd_filesystem(p, f->host, a[1]);
    uint8_t data[120] = {0};
    c64_store_le64(data, f->pipe ? 0x50495045u : 0x01021994u); /* pipefs or tmpfs */
    c64_store_le64(data + 8, C64_PAGE_SIZE);
    c64_store_le64(data + 64, 255);
    c64_store_le64(data + 72, C64_PAGE_SIZE);
    return c64_copyout(p, a[1], data, sizeof(data));
}
