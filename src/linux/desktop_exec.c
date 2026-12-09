#define _GNU_SOURCE
#include "linux/desktop.h"
#ifdef __linux__
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    char **v;
    size_t count;
} strings;

static void free_strings(strings *s) {
    for (size_t i = 0; i < s->count; ++i)
        free(s->v[i]);
    free(s->v);
}

static int read_strings(c64_process *p, uint64_t address, strings *out) {
    size_t cap = 16, bytes = 0;
    out->v = calloc(cap, sizeof(*out->v));
    if (!out->v)
        return -ENOMEM;
    for (; address; address += 8) {
        uint64_t ptr;
        if (!c64_desktop_read(p, address, &ptr, sizeof(ptr)))
            return -EFAULT;
        if (!ptr)
            break;
        if (out->count + 1 == cap) {
            cap *= 2;
            char **v = realloc(out->v, cap * sizeof(*v));
            if (!v)
                return -ENOMEM;
            out->v = v;
        }
        size_t n = 0;
        char *str = nullptr;
        do {
            size_t chunk = C64_PAGE_SIZE - ptr % C64_PAGE_SIZE;
            if (n + chunk > 131072 || bytes > 2097152) {
                free(str);
                return -E2BIG;
            }
            char *buf = realloc(str, n + chunk);
            if (!buf) {
                free(str);
                return -ENOMEM;
            }
            str = buf;
            if (!c64_desktop_read(p, ptr, str + n, chunk)) {
                free(str);
                return -EFAULT;
            }
            if (memchr(str + n, 0, chunk))
                break;
            ptr += chunk;
            n += chunk;
        } while (true);
        bytes += strlen(str) + 1;
        out->v[out->count++] = str;
    }
    out->v[out->count] = nullptr;
    return 0;
}

/* Stage original targets outside the set of destination descriptors. Cycles are
   read from these copies. A failed exec restores every modified descriptor. */
static int remap_exec(c64_fd_slot *slots, const char *program, char *const argv[], char *const env[],
                      int image_fd, char *image_number, int launcher_fd) {
    struct {
        int saved, flags, source;
        bool changed;
    } map[C64_FD_LIMIT];
    int ret = 0;
    for (int i = 0; i < C64_FD_LIMIT; ++i) {
        c64_fd_slot slot = slots[i];
        int src = slot.file && !slot.cloexec ? slot.file->host : -1;
        if (slot.file && !slot.cloexec && src < 0)
            src = slot.file->kind == C64_OUTPUT ? 1 : slot.file->kind == C64_ERROR ? 2 : -1;
        map[i].source = src;
        map[i].flags = fcntl(i, F_GETFD);
        map[i].changed = false;
        map[i].saved = -1;
    }
    int extra = -1;
    if (image_fd >= 0) {
        for (int i = 3; i < C64_FD_LIMIT; ++i)
            if (map[i].source < 0) {
                extra = i;
                break;
            }
        if (extra < 0)
            ret = -EMFILE;
        else {
            map[extra].source = image_fd;
            if (image_number)
                snprintf(image_number, 16, "%d", extra);
        }
    }
    for (int i = 0; !ret && i < C64_FD_LIMIT; ++i) {
        if (map[i].source >= 0 && map[i].source != i && map[i].flags >= 0) {
            int minimum = 3;
            for (;;) {
                int copy = fcntl(i, F_DUPFD_CLOEXEC, minimum);
                if (copy < 0 || copy >= C64_FD_LIMIT || map[copy].source < 0) {
                    map[i].saved = copy;
                    break;
                }
                close(copy);
                minimum = copy + 1;
            }
            if (map[i].saved < 0) {
                ret = -errno;
                break;
            }
        }
    }
    for (int i = 0; !ret && i < C64_FD_LIMIT; ++i) {
        int src = map[i].source;
        if (src < 0 && map[i].flags < 0)
            continue;
        if (src < 0 || src == i) {
            int flags = src < 0 ? FD_CLOEXEC : 0;
            if (flags == map[i].flags)
                continue;
            if (fcntl(i, F_SETFD, flags) < 0)
                ret = -errno;
        } else {
            if (src < C64_FD_LIMIT && map[src].saved >= 0)
                src = map[src].saved;
            if (dup2(src, i) < 0)
                ret = -errno;
        }
        map[i].changed = ret == 0;
    }
    if (!ret) {
        if (program) {
            execve(program, argv, env);
            if (launcher_fd >= 0 && (errno == ENOENT || errno == EACCES))
                (void)syscall(SYS_execveat, launcher_fd, "", argv, env, AT_EMPTY_PATH);
#if defined(__riscv) && __riscv_xlen == 64
            if (launcher_fd >= 0 && (errno == ENOENT || errno == EACCES)) {
                const char *ldso = nullptr;
                if (access("/run/host/lib/ld-linux-riscv64-lp64d.so.1", X_OK) == 0)
                    ldso = "/run/host/lib/ld-linux-riscv64-lp64d.so.1";
                else if (access("/run/host/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1", X_OK) == 0)
                    ldso = "/run/host/usr/lib/riscv64-linux-gnu/ld-linux-riscv64-lp64d.so.1";
                if (ldso) {
                    size_t argc = 0;
                    while (argv[argc])
                        ++argc;
                    char **lv = calloc(argc + 9, sizeof(*lv));
                    if (lv) {
                        char fd_prog[64];
                        const char *target_prog = program;
                        bool uncloexec = false;
                        if (access(program, R_OK) != 0) {
                            if (fcntl(launcher_fd, F_SETFD, 0) == 0) {
                                uncloexec = true;
                                snprintf(fd_prog, sizeof(fd_prog), "/proc/self/fd/%d", launcher_fd);
                                target_prog = fd_prog;
                            }
                        }
                        size_t k = 0;
                        lv[k++] = (char *)ldso;
                        lv[k++] = "--library-path";
                        lv[k++] = "/run/host/usr/lib/riscv64-linux-gnu:/run/host/lib/riscv64-linux-gnu";
                        if (argc) {
                            lv[k++] = "--argv0";
                            lv[k++] = argv[0];
                        }
                        lv[k++] = (char *)target_prog;
                        lv[k++] = "--craft64-internal-launcher";
                        lv[k++] = (char *)program;
                        for (size_t j = 1; j < argc; ++j)
                            lv[k++] = argv[j];
                        execve(ldso, lv, env);
                        if (uncloexec)
                            (void)fcntl(launcher_fd, F_SETFD, FD_CLOEXEC);
                        free(lv);
                    }
                }
            }
#endif
        } else if (fcntl(extra, F_SETFD, FD_CLOEXEC) == 0)
            (void)syscall(SYS_execveat, extra, "", argv, env, AT_EMPTY_PATH);
        ret = -errno;
    }
    for (unsigned i = 0; i < C64_FD_LIMIT; ++i) {
        if (map[i].changed) {
            if (map[i].flags < 0)
                close((int)i);
            else {
                if (map[i].saved >= 0)
                    (void)dup2(map[i].saved, (int)i);
                (void)fcntl((int)i, F_SETFD, map[i].flags);
            }
        }
        if (map[i].saved >= 0)
            close(map[i].saved);
    }
    return ret;
}

typedef struct {
    c64_process *p;
    const char *program;
    char *const *argv, *const *env;
    c64_fd_slot *slots;
    int image_fd, launcher_fd, result;
    char *image_number;
} exec_request;

static void *exec_thread(void *opaque) {
    exec_request *r = opaque;
    /* Other threads may be entering host syscalls using retained descriptors.
       Remap an independent kernel descriptor table. If exec fails, the host
       drops that table when this helper returns. */
    pthread_mutex_lock(&r->p->fd_lock);
    int err = (int)syscall(SYS_close_range, 0u, UINT_MAX, CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC);
    if (err < 0)
        r->result = -errno;
    else
        r->result = remap_exec(r->slots, r->program, r->argv, r->env, r->image_fd, r->image_number,
                               r->launcher_fd);
    pthread_mutex_unlock(&r->p->fd_lock);
    return nullptr;
}

static int execute(c64_process *p, const char *program, char *const argv[], char *const env[], int image_fd,
                   char *image_number, int launcher_fd) {
    pthread_mutex_lock(&p->thread_lock);
    bool multiple = p->live_threads > 1;
    pthread_mutex_unlock(&p->thread_lock);
    if (multiple) {
        exec_request r = {p, program, argv, env, c64_fd_slots(p), image_fd, launcher_fd, 0, image_number};
        pthread_t helper;
        int err = pthread_create(&helper, nullptr, exec_thread, &r);
        if (err)
            return -err;
        pthread_join(helper, nullptr);
        return r.result;
    }
    pthread_mutex_lock(&p->fd_lock);
    int result = remap_exec(c64_fd_slots(p), program, argv, env, image_fd, image_number, launcher_fd);
    pthread_mutex_unlock(&p->fd_lock);
    return result;
}

static bool is_arm64_elf_fd(int fd) {
    uint8_t header[20];
    return pread(fd, header, sizeof(header), 0) == sizeof(header) && !memcmp(header, ELFMAG, SELFMAG) &&
           header[EI_CLASS] == ELFCLASS64 && header[18] == EM_AARCH64 && header[19] == 0;
}

static bool is_bin_path(const char *path) {
    return !strncmp(path, "/bin/", 5) || !strncmp(path, "/usr/bin/", 9);
}

static int open_rootfs_arm64(const c64_process *p, const char *guest_path,
                             char resolved[C64_PATH_LIMIT]) {
    if (!p->rootfs_path || p->root < 0 || !is_bin_path(guest_path) ||
        access(p->rootfs_path, R_OK | X_OK) != 0)
        return -1;
    int fd = -1;
#ifdef RESOLVE_IN_ROOT
    struct open_how how = {.flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK, .resolve = RESOLVE_IN_ROOT};
    fd = (int)syscall(SYS_openat2, p->root, guest_path, &how, sizeof(how));
    if (fd < 0 && errno == ENOSYS)
        fd = c64_root_file(p->root, guest_path, 0);
#else
    fd = c64_root_file(p->root, guest_path, 0);
#endif
    if (fd < 0)
        return -1;
    if (!is_arm64_elf_fd(fd)) {
        close(fd);
        return -1;
    }
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc, resolved, C64_PATH_LIMIT - 1);
    if (n <= 0 || (size_t)n >= C64_PATH_LIMIT) {
        close(fd);
        return -1;
    }
    resolved[n] = 0;
    return fd;
}

static bool parse_shebang(int fd, char interp[256], char interp_arg[256]) {
    char buf[256];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 2 || buf[0] != '#' || buf[1] != '!')
        return false;
    buf[n] = 0;
    char *nl = strchr(buf, '\n');
    if (nl)
        *nl = 0;
    size_t len = strlen(buf);
    if (len && buf[len - 1] == '\r')
        buf[--len] = 0;
    char *s = buf + 2;
    while (*s == ' ' || *s == '\t')
        ++s;
    if (!*s)
        return false;
    char *end = s;
    while (*end && *end != ' ' && *end != '\t')
        ++end;
    size_t ilen = (size_t)(end - s);
    if (!ilen || ilen >= 256)
        return false;
    memcpy(interp, s, ilen);
    interp[ilen] = 0;
    s = end;
    while (*s == ' ' || *s == '\t')
        ++s;
    char *oend = s + strlen(s);
    while (oend > s && (oend[-1] == ' ' || oend[-1] == '\t'))
        --oend;
    size_t olen = (size_t)(oend - s);
    if (olen >= 256)
        olen = 255;
    memcpy(interp_arg, s, olen);
    interp_arg[olen] = 0;
    return true;
}

static int64_t exec_call(c64_desktop_call *c, const uint64_t a[6], bool at) {
    c64_process *p = c->p;
    unsigned i = at ? 1 : 0;
    char orig_path[C64_PATH_LIMIT], path[C64_PATH_LIMIT];
    if (at && (a[4] & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)))
        return -EINVAL;
    int err = c64_guest_path(p->vm, a[i], orig_path);
    if (err)
        return -err;
    err = c64_desktop_path(c, at ? a[0] : C64_AT_FDCWD, a[i], !at || !(a[4] & AT_SYMLINK_NOFOLLOW), path);
    if (err)
        return err;
    int fd = -1;
    bool arm = false;
    if (!at && is_bin_path(path)) {
        char rootfs_resolved[C64_PATH_LIMIT];
        fd = open_rootfs_arm64(p, path, rootfs_resolved);
        if (fd >= 0) {
            memcpy(path, rootfs_resolved, strlen(rootfs_resolved) + 1);
            arm = true;
        }
    }
    if (fd < 0) {
        int dir = at ? c64_desktop_dir(c, a[0], path) : AT_FDCWD;
        fd = at && !*path && (a[4] & AT_EMPTY_PATH)
                 ? fcntl(dir, F_DUPFD_CLOEXEC, 3)
                 : openat(dir, path,
                          O_RDONLY | O_CLOEXEC | O_NONBLOCK |
                              (at && (a[4] & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0));
        if (fd < 0)
            return -errno;
    }
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    if ((fcntl(fd, F_GETFL) & O_PATH) != 0) {
        int readable = open(proc, O_RDONLY | O_CLOEXEC);
        if (readable >= 0) {
            close(fd);
            fd = readable;
            snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
        }
    }
    ssize_t n = readlink(proc, path, sizeof(path));
    if (!arm)
        arm = is_arm64_elf_fd(fd);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        close(fd);
        return -ENOENT;
    }
    path[n] = 0;
    struct stat opened, named;
    bool by_fd = at || stat(path, &named) < 0 || fstat(fd, &opened) < 0 || named.st_dev != opened.st_dev ||
                 named.st_ino != opened.st_ino;
    if (faccessat(AT_FDCWD, proc, X_OK, AT_EACCESS) < 0) {
        err = -errno;
        close(fd);
        return err;
    }
    bool shebang_arm = false;
    char interp[256] = {0}, interp_arg[256] = {0}, interp_path[C64_PATH_LIMIT] = {0};
    if (!arm && !by_fd && parse_shebang(fd, interp, interp_arg)) {
        int ifd = open_rootfs_arm64(p, interp, interp_path);
        if (ifd >= 0) {
            close(ifd);
            shebang_arm = true;
        } else if (interp[0] == '/') {
            ifd = open(interp, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            if (ifd >= 0) {
                if (is_arm64_elf_fd(ifd)) {
                    memcpy(interp_path, interp, strlen(interp) + 1);
                    shebang_arm = true;
                }
                close(ifd);
            }
        }
    }
    strings args = {0}, env = {0};
    err = read_strings(p, a[i + 1], &args);
    if (!err)
        err = read_strings(p, a[i + 2], &env);
    if (!err && (arm || shebang_arm)) {
        char **v = calloc(args.count + 16, sizeof(*v));
        if (!p->launcher_path && p->launcher_fd < 0)
            err = -ENOENT;
        else if (!v)
            err = -ENOMEM;
        else {
            size_t k = 0;
            const char *lpath = p->launcher_path ? p->launcher_path : "craft64";
            const char *base = strrchr(lpath, '/');
            v[k++] = (char *)(base ? base + 1 : lpath);
            v[k++] = "--desktop";
            if (p->run.cache_mode != C64_CACHE_DEFAULT) {
                v[k++] = "--artifact-cache";
                v[k++] = p->run.cache_mode == C64_CACHE_OFF ? "off" : (char *)p->run.cache_directory;
            }
            if (p->rootfs_path && access(p->rootfs_path, R_OK | X_OK) == 0) {
                v[k++] = "--rootfs";
                v[k++] = (char *)p->rootfs_path;
            }
            char number[16];
            if (arm && by_fd) {
                v[k++] = "--craft64-internal-image-fd";
                v[k++] = number;
            }
            if (shebang_arm) {
                v[k++] = "--argv0";
                v[k++] = interp;
                v[k++] = "--";
                v[k++] = interp_path;
                if (interp_arg[0])
                    v[k++] = interp_arg;
                v[k++] = orig_path[0] ? orig_path : path;
                for (size_t j = 1; j < args.count; ++j)
                    v[k++] = args.v[j];
                err = execute(p, p->launcher_path, v, env.v, -1, nullptr, p->launcher_fd);
            } else {
                v[k++] = "--argv0";
                v[k++] = args.count ? args.v[0] : path;
                v[k++] = "--";
                v[k++] = path;
                for (size_t j = 1; j < args.count; ++j)
                    v[k++] = args.v[j];
                err = execute(p, p->launcher_path, v, env.v, by_fd ? fd : -1, number, p->launcher_fd);
            }
        }
        free(v);
    } else if (!err)
        err = execute(p, by_fd ? nullptr : path, args.v, env.v, by_fd ? fd : -1, nullptr, -1);
    close(fd);
    free_strings(&args);
    free_strings(&env);
    return err;
}

int64_t c64_desktop_exec(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
    struct rusage usage = {0};
    switch (nr) {
    case 221:
    case 281:
        return exec_call(c, a, nr == 281);
    case 129:
        return c64_host_result(kill((pid_t)a[0], (int)a[1]));
    case 260: {
        int status = 0;
        int64_t pid;
        C64_RETRY_INTR(pid, c->p, wait4((pid_t)a[0], &status, (int)a[2], &usage));
        if (pid > 0 && ((a[1] && c64_copyout(c->p, a[1], &status, sizeof(status))) ||
                        (a[3] && c64_copyout(c->p, a[3], &usage, sizeof(usage)))))
            return -EFAULT;
        return pid;
    }
    case 95: {
        siginfo_t si = {0};
        int64_t ret;
        C64_RETRY_INTR(ret, c->p, syscall(SYS_waitid, a[0], a[1], &si, a[3], &usage));
        if (ret < 0)
            return ret;
        if ((a[2] && c64_copyout(c->p, a[2], &si, sizeof(si))) ||
            (a[4] && c64_copyout(c->p, a[4], &usage, sizeof(usage))))
            return -EFAULT;
        return 0;
    }
    default:
        *handled = false;
        return 0;
    }
}
#endif
