#define _GNU_SOURCE
#include "linux/calls.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { ROOTED_PATH, SCRATCH_FILE, SCRATCH_DIRECTORY };

/* Only single-component names in /tmp can acquire writable backing.
   The host inode has no directory entry. A new run gets an empty namespace. */
static int scratch_name(const char *path, const char **leaf) {
    while (*path == '/' || (path[0] == '.' && path[1] == '/'))
        path += *path == '/' ? 1 : 2;
    if (!strcmp(path, "tmp"))
        return SCRATCH_DIRECTORY;
    if (strncmp(path, "tmp/", 4))
        return ROOTED_PATH;
    path += 4;
    while (*path == '/' || (path[0] == '.' && path[1] == '/'))
        path += *path == '/' ? 1 : 2;
    if (!*path || !strcmp(path, "."))
        return SCRATCH_DIRECTORY;
    if (strchr(path, '/') || !strcmp(path, ".."))
        return ROOTED_PATH;
    *leaf = path;
    return SCRATCH_FILE;
}

static int scratch_lookup(c64_process *p, const char *name) {
    if (p->scratch)
        for (int i = 0; i < C64_SCRATCH_LIMIT; ++i)
            if (p->scratch[i].name[0] && !strcmp(p->scratch[i].name, name))
                return i;
    return -1;
}

static int failed(int error) { errno = error; return -1; }

static int location(c64_process *p, uint64_t dirfd, const char *path, int *root, const char **leaf) {
    *root = p->root;
    if (path[0] == '/' || (uint32_t)dirfd == (uint32_t)C64_AT_FDCWD)
        return scratch_name(path, leaf);
    c64_file *f = c64_fd_get(p, dirfd);
    if (!f)
        return failed(EBADF);
    if (f->host < 0)
        return failed(ENOTDIR);
    struct stat st;
    if (fstat(f->host, &st) < 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return failed(ENOTDIR);
    *root = f->host;
    if (f->scratch_dir) {
        while (path[0] == '.' && path[1] == '/') {
            path += 2;
            path += strspn(path, "/");
            if (!*path)
                return SCRATCH_DIRECTORY;
        }
        if (!strcmp(path, "."))
            return SCRATCH_DIRECTORY;
        if (*path && !strchr(path, '/') && strcmp(path, "..")) {
            *leaf = path;
            return SCRATCH_FILE;
        }
    }
    return ROOTED_PATH;
}

int c64_path_open(c64_process *p, uint64_t dirfd, const char *path, unsigned flags, c64_file *opened, bool *writable) {
    const unsigned regular = C64_O_LARGEFILE | C64_O_CLOEXEC | C64_O_NONBLOCK |
                             C64_O_DIRECTORY | C64_O_NOFOLLOW | C64_STAT_LINK;
    const unsigned create = 64, excl = 128, trunc = 512, append = 1024;
    if ((flags & ~(regular | 3u | create | excl | trunc | append)) || (flags & 3) == 3)
        return failed(EACCES);
    if (p->exe_fd >= 0 && (!strcmp(path, "/proc/self/exe") || !strcmp(path, "/proc/1/exe"))) {
        if (flags & ~regular)
            return failed(EROFS);
        if (writable)
            *writable = false;
        return fcntl(p->exe_fd, F_DUPFD_CLOEXEC, 0);
    }
    if (p->extensions && p->extensions->mount_count) {
        int directory = -1;
        const char *relative = path;
        const c64_mount *mount = c64_mount_lookup(p, dirfd, &relative, &directory);
        if (mount) {
            if (writable)
                *writable = false;
            if (flags & ~regular)
                return failed(EROFS);
            int fd = c64_mount_open(mount, p, directory, relative, flags);
            if (fd >= 0 && opened)
                opened->mount = mount;
            return fd;
        }
    }
    const char *leaf = nullptr;
    int root;
    int kind = location(p, dirfd, path, &root, &leaf);
    if (kind < 0)
        return -1;
    if (opened)
        opened->scratch_dir = kind == SCRATCH_DIRECTORY;
    bool write_open = (flags & (3u | create | trunc | append)) != 0;
    int slot = kind == SCRATCH_FILE ? scratch_lookup(p, leaf) : -1;
    if (writable)
        *writable = slot >= 0 || kind == SCRATCH_DIRECTORY;
    if (slot >= 0) {
        if ((flags & (create | excl)) == (create | excl))
            return failed(EEXIST);
        if (flags & C64_O_DIRECTORY)
            return failed(ENOTDIR);
        if ((flags & trunc) && !(flags & 3))
            return failed(EACCES);
        int copy = fcntl(p->scratch[slot].host, F_DUPFD_CLOEXEC, 0);
        if (copy >= 0 && (flags & trunc) && ftruncate(copy, 0) < 0) {
            int error = errno;
            close(copy);
            return failed(error);
        }
        return copy;
    }
    if (!write_open)
        return c64_root_file(root, path, flags);
    if (kind != SCRATCH_FILE || !(flags & create) || (flags & C64_O_DIRECTORY))
        return failed(EACCES);
    if (strlen(leaf) >= sizeof(p->scratch[0].name))
        return failed(ENAMETOOLONG);
    /* Require a real staged tmp directory. Never modify a supplied inode. */
    int tmp = c64_root_file(p->root, "/tmp", C64_O_DIRECTORY | C64_O_NOFOLLOW);
    if (tmp < 0)
        return -1;
    int existing = c64_root_file(tmp, leaf, C64_O_NOFOLLOW);
    if (existing >= 0 || errno != ENOENT) {
        if (existing >= 0)
            close(existing);
        close(tmp);
        return failed(flags & excl ? EEXIST : EACCES);
    }
    if (!p->scratch)
        p->scratch = calloc(C64_SCRATCH_LIMIT, sizeof(*p->scratch));
    if (!p->scratch) {
        close(tmp);
        return failed(ENOMEM);
    }
    for (slot = 0; slot < C64_SCRATCH_LIMIT && p->scratch[slot].name[0]; ++slot) {}
    if (slot == C64_SCRATCH_LIMIT) {
        close(tmp);
        return failed(ENOSPC);
    }
#ifdef O_TMPFILE
    int host = openat(tmp, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
#else
    int host = failed(EROFS);
#endif
    int error = errno;
    close(tmp);
    if (host < 0)
        return failed(error);
    int copy = fcntl(host, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        error = errno;
        close(host);
        return failed(error);
    }
    strcpy(p->scratch[slot].name, leaf);
    p->scratch[slot].host = host;
    return copy;
}

int64_t c64_unlinkat(c64_process *p, const uint64_t a[6]) {
    if (a[2] != 0 && a[2] != 0x200)
        return -C64_EINVAL;
    char path[C64_PATH_LIMIT];
    int err = c64_guest_path(p->vm, a[1], path);
    if (err)
        return -err;
    const char *leaf = nullptr;
    int root;
    int kind = location(p, a[0], path, &root, &leaf);
    if (kind < 0)
        return -c64_guest_errno(errno);
    if (kind != SCRATCH_FILE)
        return -C64_EROFS;
    int slot = scratch_lookup(p, leaf);
    if (slot < 0)
        return -C64_EROFS;
    if (a[2])
        return -C64_ENOTDIR;
    close(p->scratch[slot].host);
    p->scratch[slot].name[0] = 0;
    return 0;
}
