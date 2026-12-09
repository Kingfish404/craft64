#define _POSIX_C_SOURCE 200809L
#include "linux/personality.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *skip_dots(const char *path) {
    for (;;) {
        path += strspn(path, "/");
        if (path[0] != '.' || path[1] != '/')
            return path;
        path += 2;
    }
}

const c64_mount *c64_mount_lookup(c64_process *p, uint64_t dirfd, const char **path, int *directory) {
    if (!**path)
        return nullptr;
    if (**path != '/' && (uint32_t)dirfd != (uint32_t)C64_AT_FDCWD) {
        c64_file *f = c64_fd_get(p, dirfd);
        struct stat dir, root;
        if (!f || f->host < 0 || fstat(f->host, &dir) || !S_ISDIR(dir.st_mode))
            return nullptr;
        if (f->mount) {
            *directory = f->host;
            return f->mount;
        }
        if (p->root < 0 || fstat(p->root, &root) || dir.st_dev != root.st_dev || dir.st_ino != root.st_ino)
            return nullptr;
    }
    const char *component = skip_dots(*path);
    size_t n = strcspn(component, "/");
    for (size_t i = 0; i < p->extensions->mount_count; ++i) {
        const c64_mount *mount = &p->extensions->mounts[i];
        if (strlen(mount->name) == n && !memcmp(mount->name, component, n)) {
            const char *tail = skip_dots(component + n);
            *path = *tail ? tail : ".";
            return mount;
        }
    }
    return nullptr;
}

int c64_mount_open(const c64_mount *mount, c64_process *p, int directory, const char *path, unsigned flags) {
    for (const char *s = path; *s;) {
        s += strspn(s, "/");
        size_t n = strcspn(s, "/");
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            errno = EACCES;
            return -1;
        }
        s += n;
    }
    int fd = mount->open(mount->opaque, p, directory, path, flags);
    if (fd < 0)
        return -1;
    struct stat st;
    int error = 0;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || fstat(fd, &st))
        error = errno;
    else if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
        error = EACCES;
    else if ((flags & C64_O_DIRECTORY) && !S_ISDIR(st.st_mode))
        error = ENOTDIR;
    if (!error)
        return fd;
    close(fd);
    errno = error;
    return -1;
}
