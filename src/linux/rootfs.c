#define _GNU_SOURCE
#include "linux/personality.h"
#include "executor/executor.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif

int c64_guest_errno(int value) {
    switch (value) {
    case EEXIST: return C64_EEXIST;
    case ENOSPC: return C64_ENOSPC;
    case EROFS: return C64_EROFS;
    case ESPIPE: return C64_ESPIPE;
    case EFBIG: return C64_EFBIG;
    case EINTR: return C64_EINTR;
    case ENOENT:
        return C64_ENOENT;
    case ENOTDIR:
        return C64_ENOTDIR;
    case EISDIR:
        return C64_EISDIR;
    case EACCES:
    case EPERM:
    case EXDEV:
        return C64_EACCES;
    case EINVAL:
        return C64_EINVAL;
    case EAGAIN:
        return C64_EAGAIN;
    case ENOMEM:
        return C64_ENOMEM;
    case ELOOP:
        return C64_ELOOP;
    case EBADF:
        return C64_EBADF;
    case EMFILE:
    case ENFILE:
        return C64_EMFILE;
    case ENAMETOOLONG:
        return C64_ENAMETOOLONG;
    case EOVERFLOW:
        return C64_EOVERFLOW;
    default:
        return C64_EIO;
    }
}

int c64_root_open(const char *path) {
    return open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
}

int c64_guest_path(c64_vm *vm, uint64_t address, char out[C64_PATH_LIMIT]) {
    for (size_t i = 0; i < C64_PATH_LIMIT;) {
        size_t n = C64_PAGE_SIZE - (size_t)(address % C64_PAGE_SIZE);
        if (n > C64_PATH_LIMIT - i)
            n = C64_PATH_LIMIT - i;
        if (c64_exec_read(vm, address, out + i, n, nullptr) != C64_OK)
            return C64_EFAULT;
        if (memchr(out + i, 0, n))
            return 0;
        address += n;
        i += n;
    }
    return C64_ENAMETOOLONG;
}

static int fail(int error) {
    errno = error;
    return -1;
}

/* Resolve link text as guest path components. Every open disallows following
   links, and parent traversal uses the pinned directory stack. Replacing a
   directory or link between observations cannot redirect an open to a host path. */
static int walk(int root, const char *path, int flags) {
    char pending[C64_PATH_LIMIT], link[C64_PATH_LIMIT];
    int dirs[C64_PATH_LIMIT / 2 + 1];
    dirs[0] = root;
    size_t depth = 0;
    unsigned links = 0;
    strcpy(pending, path);
    char *part = pending;
    int result = -1;
    for (;;) {
        while (*part == '/')
            ++part;
        if (!*part) {
            result = fcntl(dirs[depth], F_DUPFD_CLOEXEC, 0);
            break;
        }
        char *end = part + strcspn(part, "/");
        bool directory = *end == '/';
        char *rest = end + (size_t)directory;
        *end = 0;
        if (strcmp(part, ".") == 0) {
            part = rest;
            continue;
        }
        if (strcmp(part, "..") == 0) {
            if (!depth) {
                errno = EACCES;
                break;
            }
            close(dirs[depth--]);
            part = rest;
            continue;
        }
        int fd = openat(dirs[depth], part, flags | O_NOFOLLOW | (directory ? O_DIRECTORY : 0));
        if (fd >= 0) {
            if (!directory) {
                result = fd;
                break;
            }
            if (depth + 1 == sizeof(dirs) / sizeof(dirs[0])) {
                close(fd);
                errno = ENAMETOOLONG;
                break;
            }
            dirs[++depth] = fd;
            part = rest;
            continue;
        }
        int error = errno;
        if ((!directory && (flags & O_NOFOLLOW)) || (error != ELOOP && error != ENOTDIR))
            break;
        ssize_t size = readlinkat(dirs[depth], part, link, sizeof(link));
        if (size < 0) {
            errno = error;
            break;
        }
        if (++links > 40) {
            errno = ELOOP;
            break;
        }
        size_t n = (size_t)size, left = strlen(rest) + 1;
        if (n + (size_t)directory + left > sizeof(pending)) {
            errno = ENAMETOOLONG;
            break;
        }
        if (n && link[0] == '/')
            while (depth)
                close(dirs[depth--]);
        memmove(pending + n + (size_t)directory, rest, left);
        memcpy(pending, link, n);
        if (directory)
            pending[n] = '/';
        part = pending;
    }
    int error = errno;
    while (depth)
        close(dirs[depth--]);
    errno = error;
    return result;
}

int c64_root_file(int root, const char *path, unsigned guest_flags) {
    if (root < 0 || !path || !*path)
        return fail(ENOENT);
    if (strnlen(path, C64_PATH_LIMIT) == C64_PATH_LIMIT)
        return fail(ENAMETOOLONG);
    for (const char *s = path; *s;) {
        s += strspn(s, "/");
        size_t n = strcspn(s, "/");
        if (n == 2 && s[0] == '.' && s[1] == '.')
            return fail(EACCES);
        s += n;
    }
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
    if (guest_flags & C64_O_DIRECTORY)
        flags |= O_DIRECTORY;
    if (guest_flags & C64_O_NOFOLLOW)
        flags |= O_NOFOLLOW;
#ifdef O_PATH
    if (guest_flags & C64_STAT_LINK)
        flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
#endif
    int fd;
#if defined(__linux__) && defined(SYS_openat2)
    struct open_how how = {.flags = (unsigned)flags,
                           .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_SYMLINKS};
    fd = (int)syscall(SYS_openat2, root, path, &how, sizeof(how));
    if (fd < 0 && (errno == ENOSYS || errno == EINVAL || errno == ELOOP))
        fd = walk(root, path, flags);
#else
    fd = walk(root, path, flags);
#endif
    if (fd >= 0) {
        struct stat st;
        int rc = fstat(fd, &st);
        if (rc < 0 || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) &&
                       !((guest_flags & C64_STAT_LINK) && S_ISLNK(st.st_mode)))) {
            int error = rc < 0 ? errno : EACCES;
            close(fd);
            return fail(error);
        }
    }
    return fd;
}
