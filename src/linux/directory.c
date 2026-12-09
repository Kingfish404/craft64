#define _GNU_SOURCE
#include "linux/calls.h"
#include "base/endian.h"
#include "executor/executor.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int64_t c64_getdents64(c64_process *p, const uint64_t a[6]) {
    c64_file *f = c64_fd_get(p, a[0]);
    if (!f)
        return -C64_EBADF;
    if (f->host < 0)
        return -C64_ENOTDIR;
    if (a[2] < 24 || a[2] > C64_IO_LIMIT)
        return -C64_EINVAL;
    size_t cap = (size_t)a[2];
    /* One bounded batch, retaining a non-fitting entry for the next call. */
    if (cap > 32768)
        cap = 32768;
    if (c64_exec_probe(p->vm, a[1], cap, C64_ACCESS_WRITE, 1, nullptr) != C64_OK)
        return -C64_EFAULT;
    if (!f->directory) {
        int copy = openat(f->host, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (copy < 0)
            return -c64_guest_errno(errno);
        f->directory = fdopendir(copy);
        if (!f->directory) {
            int error = errno;
            close(copy);
            return -c64_guest_errno(error);
        }
    }
    uint8_t buf[32768] = {0};
    size_t used = 0;
    while (used < cap) {
        errno = 0;
        struct dirent *entry = f->pending ? f->pending : readdir(f->directory);
        f->pending = entry;
        const char *name;
        uint64_t inode;
        unsigned type;
        if (entry) {
            name = entry->d_name;
            inode = entry->d_ino;
            type = entry->d_type;
        } else {
            if (errno) {
                if (!used)
                    return -c64_guest_errno(errno);
                break;
            }
            if (!f->scratch_dir || !p->scratch)
                break;
            while (f->scratch_cursor < C64_SCRATCH_LIMIT && !p->scratch[f->scratch_cursor].name[0])
                ++f->scratch_cursor;
            if (f->scratch_cursor == C64_SCRATCH_LIMIT)
                break;
            c64_scratch *file = &p->scratch[f->scratch_cursor];
            struct stat st;
            if (fstat(file->host, &st) < 0)
                return -c64_guest_errno(errno);
            name = file->name;
            inode = st.st_ino;
            type = DT_REG;
        }
        size_t len = strlen(name) + 1, rec = (19 + len + 7) & ~(size_t)7;
        if (rec > cap - used) {
            if (!used)
                return -C64_EINVAL;
            break;
        }
        uint8_t *d = buf + used;
        c64_store_le64(d, inode);
        c64_store_le64(d + 8, ++f->offset);
        c64_store_le16(d + 16, (uint16_t)rec);
        d[18] = (uint8_t)type;
        memcpy(d + 19, name, len);
        used += rec;
        if (!entry)
            ++f->scratch_cursor;
        f->pending = nullptr;
    }
    return c64_copyout(p, a[1], buf, used) ? -C64_EFAULT : (int64_t)used;
}
