#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#include "base/endian.h"
#include "elf/elf.h"
#ifdef __linux__
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/openat2.h>
#include <linux/random.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

enum { arm_direct = 0x10000, arm_special = 0x3c000 };
int c64_open_flags(unsigned flags) {
    int host = (int)(flags & ~(unsigned)arm_special);
    if (flags & C64_O_DIRECTORY)
        host |= O_DIRECTORY;
    if (flags & C64_O_NOFOLLOW)
        host |= O_NOFOLLOW;
    if (flags & arm_direct)
        host |= O_DIRECT;
    return host;
}

unsigned c64_guest_flags(int flags) {
    /* F_GETFL reports the kernel's large-file bit even with 64-bit libc. */
    unsigned guest = (unsigned)flags & ~(unsigned)arm_special;
    if (flags & O_DIRECTORY)
        guest |= C64_O_DIRECTORY;
    if (flags & O_NOFOLLOW)
        guest |= C64_O_NOFOLLOW;
    if (flags & O_DIRECT)
        guest |= arm_direct;
    unsigned kernel_largefile = (unsigned)arm_special & ~(unsigned)(O_DIRECT | O_DIRECTORY | O_NOFOLLOW);
    if ((unsigned)flags & kernel_largefile)
        guest |= C64_O_LARGEFILE;
    return guest;
}

static bool rootfs_fallback_allowed(const char *path) {
    static const char *const host_only[] = {"/proc", "/sys", "/dev",     "/tmp",     "/run",
                                            "/home", "/root", "/var/run", "/var/tmp", "/mnt",
                                            "/media"};
    for (size_t i = 0; i < sizeof(host_only) / sizeof(*host_only); ++i) {
        size_t n = strlen(host_only[i]);
        if (!strncmp(path, host_only[i], n) && (!path[n] || path[n] == '/'))
            return false;
    }
    return true;
}

static bool overlay(const char *path) {
    static const char *const roots[] = {"/lib",         "/lib64",     "/usr/lib", "/usr/share",
                                        "/usr/libexec", "/etc/fonts", "/etc/ssl"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
        size_t n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && (!path[n] || path[n] == '/'))
            return true;
    }
    return !strncmp(path, "/etc/ld.so", 10);
}

static bool self_maps(const char *path) {
    if (path[0] != '/' || path[1] != 'p' || strncmp(path, "/proc/", 6) != 0)
        return false;
    if (!strcmp(path, "/proc/self/maps") || !strcmp(path, "/proc/thread-self/maps"))
        return true;
    char name[64];
    snprintf(name, sizeof(name), "/proc/%d/maps", getpid());
    return !strcmp(path, name);
}

static void maps_line(FILE *f, uint64_t start, uint64_t end, unsigned perm, bool shared,
                      const char *name) {
    fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c 00000000 00:00 0", start, end,
            perm & C64_PERM_READ ? 'r' : '-', perm & C64_PERM_WRITE ? 'w' : '-',
            perm & C64_PERM_EXEC ? 'x' : '-', shared ? 's' : 'p');
    fprintf(f, name ? "%*s%s\n" : "\n", name ? 8 : 0, "", name ? name : "");
}

/* The host file describes the launcher. Describe the guest address space:
   committed pages from the VM in address order, merged by protection, and
   untouched PROT_NONE reservations. glibc consults this to locate the main
   stack and to check that format strings are read-only. */
static int guest_maps(c64_process *p) {
    int fd = memfd_create("maps", MFD_CLOEXEC);
    if (fd < 0)
        return -errno;
    FILE *f = fdopen(dup(fd), "w");
    if (!f) {
        close(fd);
        return -ENOMEM;
    }
    c64_vm *vm = p->vm;
    c64_vm_rdlock(vm);
    size_t i = 0, s = 0;
    while (i < vm->count || s < p->sparse_count) {
        uint64_t page = i < vm->count ? vm->pages[i]->number * C64_PAGE_SIZE : UINT64_MAX;
        if (s < p->sparse_count && p->sparse[s].start < page) {
            maps_line(f, p->sparse[s].start, p->sparse[s].end, p->sparse[s].perm, false, nullptr);
            ++s;
            continue;
        }
        const c64_page *first = vm->pages[i];
        bool shared = first->shared_host != nullptr && !first->private_file;
        size_t j = i + 1;
        while (j < vm->count && vm->pages[j]->number == first->number + (j - i) &&
               vm->pages[j]->permissions == first->permissions &&
               (vm->pages[j]->shared_host != nullptr && !vm->pages[j]->private_file) == shared)
            ++j;
        uint64_t start = page, end = (first->number + (j - i)) * C64_PAGE_SIZE;
        const char *name = nullptr;
        if (start < p->brk && end > p->heap_floor && start >= p->heap_floor)
            name = "[heap]";
        else if (end == C64_STACK_TOP)
            name = "[stack]";
        else if (start == C64_VDSO_BASE && end == C64_VDSO_BASE + C64_PAGE_SIZE)
            name = "[vdso]";
        maps_line(f, start, end, first->permissions, shared, name);
        i = j;
    }
    c64_vm_rdunlock(vm);
    bool ok = fflush(f) == 0;
    fclose(f);
    if (!ok) {
        close(fd);
        return -EIO;
    }
    (void)lseek(fd, 0, SEEK_SET);
    return fd;
}

static bool parse_decimal_pid(const char *s, size_t len, pid_t *out) {
    if (!len || len > 10 || *s < '1' || *s > '9')
        return false;
    unsigned long v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10u + (unsigned long)(s[i] - '0');
    }
    if (!v || v > (unsigned long)INT_MAX)
        return false;
    *out = (pid_t)v;
    return true;
}

static bool parse_proc_leaf(c64_desktop_call *c, uint64_t dir, const char *path, const char *leaf,
                            pid_t *pid_out, bool *is_self) {
    size_t leaf_len = strlen(leaf);
    if (!strncmp(path, "/proc/", 6)) {
        const char *rest = path + 6;
        if (!strncmp(rest, "self/", 5) && !strcmp(rest + 5, leaf)) {
            *pid_out = getpid();
            *is_self = true;
            return true;
        }
        if (!strncmp(rest, "thread-self/", 12) && !strcmp(rest + 12, leaf)) {
            *pid_out = getpid();
            *is_self = true;
            return true;
        }
        const char *slash = strchr(rest, '/');
        if (!slash || strcmp(slash + 1, leaf) != 0)
            return false;
        pid_t pid;
        if (!parse_decimal_pid(rest, (size_t)(slash - rest), &pid))
            return false;
        *pid_out = pid;
        *is_self = pid == getpid();
        return true;
    }
    if (strcmp(path, leaf) != 0 || (int)dir == AT_FDCWD)
        return false;
    int hdir = c64_desktop_fd(c, dir);
    if (hdir < 0)
        return false;
    char link[64], target[C64_PATH_LIMIT];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", hdir);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n <= 6 || strncmp(target, "/proc/", 6) != 0)
        return false;
    target[n] = 0;
    const char *spec = target + 6;
    if (strchr(spec, '/'))
        return false;
    if (!strcmp(spec, "self") || !strcmp(spec, "thread-self")) {
        *pid_out = getpid();
        *is_self = true;
        return true;
    }
    pid_t pid;
    if (!parse_decimal_pid(spec, strlen(spec), &pid))
        return false;
    (void)leaf_len;
    *pid_out = pid;
    *is_self = pid == getpid();
    return true;
}

static bool is_launcher_pid(pid_t pid) {
    if (pid == getpid())
        return true;
    char exe[64];
    snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)pid);
    struct stat self_st, other_st;
    return stat("/proc/self/exe", &self_st) == 0 && stat(exe, &other_st) == 0 &&
           self_st.st_dev == other_st.st_dev && self_st.st_ino == other_st.st_ino;
}

static bool launcher_option_takes_arg(const char *opt) {
    static const char *const valued[] = {
        "--engine",
        "--rootfs",
        "--argv0",
        "--max-instructions",
        "--jit-pretranslate",
        "--compiler",
        "--compiler-workers",
        "--compiler-worker",
        "--executor",
        "--artifact-cache",
        "--loader-repeat",
        "--craft64-internal-image-fd",
        "--craft64-internal-launcher",
        "--craft64-internal-executor-control-fd",
        "--craft64-internal-executor-generation",
    };
    for (size_t i = 0; i < sizeof(valued) / sizeof(*valued); ++i)
        if (!strcmp(opt, valued[i]))
            return true;
    return false;
}

static bool extract_guest_cmdline(const c64_process *p, pid_t pid, char **out_buf, size_t *out_len,
                                  char exe_out[C64_PATH_LIMIT]) {
    bool launcher = is_launcher_pid(pid);
    if (!launcher && !p->launcher_path)
        return false;
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/%d/cmdline", (int)pid);
    int fd = open(proc, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t cap = 4096, used = 0;
    char *raw = malloc(cap);
    if (!raw) {
        close(fd);
        return false;
    }
    for (;;) {
        if (used + 1 >= cap) {
            if (cap >= 262144u)
                break;
            size_t next = cap * 2u;
            char *grown = realloc(raw, next);
            if (!grown) {
                free(raw);
                close(fd);
                return false;
            }
            raw = grown;
            cap = next;
        }
        ssize_t n = read(fd, raw + used, cap - used - 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    close(fd);
    if (!used) {
        free(raw);
        return false;
    }
    while (used > 1 && raw[used - 1] == 0 && raw[used - 2] == 0)
        --used;
    raw[used] = 0;
    size_t tok_cap = 32, ntok = 0;
    const char **toks = malloc(tok_cap * sizeof(*toks));
    if (!toks) {
        free(raw);
        return false;
    }
    for (size_t pos = 0; pos < used;) {
        if (ntok == tok_cap) {
            tok_cap *= 2u;
            const char **grown = realloc(toks, tok_cap * sizeof(*grown));
            if (!grown) {
                free(toks);
                free(raw);
                return false;
            }
            toks = grown;
        }
        toks[ntok++] = raw + pos;
        pos += strlen(raw + pos) + 1;
    }
    size_t start = 1;
    if (p->launcher_path) {
        const char *base = strrchr(p->launcher_path, '/');
        base = base ? base + 1 : p->launcher_path;
        bool found = false;
        for (size_t k = 0; k + 1 < ntok; ++k) {
            if ((!strcmp(toks[k], p->launcher_path) || !strcmp(toks[k], base)) &&
                !strcmp(toks[k + 1], "--desktop")) {
                start = k + 1;
                found = true;
                break;
            }
        }
        if (!found && !launcher) {
            free(toks);
            free(raw);
            return false;
        }
    }
    const char *argv0 = nullptr;
    size_t guest = ntok;
    for (size_t i = start; i < ntok; ++i) {
        if (!strcmp(toks[i], "--cmdline-fd") && i + 1 < ntok) {
            char *end = nullptr;
            long cfd = strtol(toks[i + 1], &end, 10);
            if (end && !*end && cfd >= 0 && cfd < 65536) {
                char fdpath[64];
                snprintf(fdpath, sizeof(fdpath), "/proc/%d/fd/%ld", (int)pid, cfd);
                int rfd = open(fdpath, O_RDONLY | O_CLOEXEC);
                if (rfd >= 0) {
                    size_t ncap = 4096, nused = 0;
                    char *nraw = malloc(ncap);
                    if (nraw) {
                        for (;;) {
                            if (nused + 1 >= ncap) {
                                if (ncap >= 262144u)
                                    break;
                                char *grown = realloc(nraw, ncap * 2u);
                                if (!grown) {
                                    free(nraw);
                                    nraw = nullptr;
                                    break;
                                }
                                nraw = grown;
                                ncap *= 2u;
                            }
                            ssize_t nr = read(rfd, nraw + nused, ncap - nused - 1);
                            if (nr < 0 && errno == EINTR)
                                continue;
                            if (nr <= 0)
                                break;
                            nused += (size_t)nr;
                        }
                    }
                    close(rfd);
                    if (nraw && nused) {
                        nraw[nused] = 0;
                        free(raw);
                        raw = nraw;
                        used = nused;
                        ntok = 0;
                        for (size_t pos = 0; pos < used;) {
                            if (ntok == tok_cap) {
                                tok_cap *= 2u;
                                const char **grown = realloc(toks, tok_cap * sizeof(*grown));
                                if (!grown) {
                                    free(toks);
                                    free(raw);
                                    return false;
                                }
                                toks = grown;
                            }
                            toks[ntok++] = raw + pos;
                            pos += strlen(raw + pos) + 1;
                        }
                        argv0 = nullptr;
                        guest = ntok;
                        start = 0;
                        i = 0;
                        if (ntok >= 2 && !strcmp(toks[1], "--desktop"))
                            i = 1;
                        continue;
                    }
                    free(nraw);
                }
            }
            break;
        }
        if (!strcmp(toks[i], "--")) {
            guest = i + 1;
            break;
        }
        if (!strcmp(toks[i], "--argv0") && i + 1 < ntok) {
            argv0 = toks[++i];
            continue;
        }
        if (launcher_option_takes_arg(toks[i]) && i + 1 < ntok) {
            ++i;
            continue;
        }
        if (toks[i][0] != '-') {
            guest = i;
            break;
        }
    }
    if (guest >= ntok || !toks[guest][0]) {
        free(toks);
        free(raw);
        return false;
    }
    bool ok = true;
    if (exe_out) {
        char candidate[C64_PATH_LIMIT];
        const char *prog = toks[guest];
        if (prog[0] != '/') {
            char cwd_link[64], cwd[C64_PATH_LIMIT];
            snprintf(cwd_link, sizeof(cwd_link), "/proc/%d/cwd", (int)pid);
            ssize_t cn = readlink(cwd_link, cwd, sizeof(cwd) - 1);
            if (cn > 0) {
                cwd[cn] = 0;
                int wn = snprintf(candidate, sizeof(candidate), "%s/%s", cwd, prog);
                if (wn > 0 && (size_t)wn < sizeof(candidate))
                    prog = candidate;
            }
        }
        char resolved[PATH_MAX];
        const char *chosen = realpath(prog, resolved) ? resolved : prog;
        size_t len = strlen(chosen);
        if (len >= C64_PATH_LIMIT)
            ok = false;
        else
            memcpy(exe_out, chosen, len + 1);
    }
    if (ok && out_buf && out_len) {
        const char *first = argv0 ? argv0 : toks[guest];
        size_t total = strlen(first) + 1;
        for (size_t i = guest + 1; i < ntok; ++i)
            total += strlen(toks[i]) + 1;
        char *buf = malloc(total);
        if (!buf) {
            ok = false;
        } else {
            size_t off = strlen(first) + 1;
            memcpy(buf, first, off);
            for (size_t i = guest + 1; i < ntok; ++i) {
                size_t l = strlen(toks[i]) + 1;
                memcpy(buf + off, toks[i], l);
                off += l;
            }
            *out_buf = buf;
            *out_len = total;
        }
    }
    free(toks);
    free(raw);
    return ok;
}

static int guest_cmdline_fd(const c64_process *p, pid_t pid) {
    char *buf = nullptr;
    size_t len = 0;
    if (!extract_guest_cmdline(p, pid, &buf, &len, nullptr))
        return -1;
    int fd = memfd_create("cmdline", MFD_CLOEXEC);
    if (fd < 0) {
        free(buf);
        return -1;
    }
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, buf + written, len - written);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            free(buf);
            return -1;
        }
        written += (size_t)n;
    }
    free(buf);
    (void)lseek(fd, 0, SEEK_SET);
    return fd;
}

/* procfs exposes descriptor numbers in the calling task's guest table. Keep
   the target file pinned until the enclosing syscall finishes. */
static int proc_fd_path(c64_desktop_call *c, uint64_t dir, char path[C64_PATH_LIMIT]) {
    const char *name = nullptr;
    if (path[0] == '/') {
        if (path[1] == 'p' && !strncmp(path, "/proc/", 6)) {
            if (!strncmp(path, "/proc/self/fd/", 14))
                name = path + 14;
            else {
                char prefix[64];
                int plen = snprintf(prefix, sizeof(prefix), "/proc/%d/fd/", getpid());
                if (plen > 0 && !strncmp(path, prefix, (size_t)plen))
                    name = path + plen;
            }
        } else if (path[1] == 'd' && !strncmp(path, "/dev/fd/", 8)) {
            name = path + 8;
        }
        if (!name)
            return 0;
    } else if (path[0] >= '0' && path[0] <= '9' && dir < C64_FD_LIMIT) {
        pthread_mutex_lock(&c->p->fd_lock);
        c64_file *file = c64_fd_get(c->p, dir);
        bool is_proc = file && file->proc_fd_dir;
        pthread_mutex_unlock(&c->p->fd_lock);
        if (!is_proc)
            return 0;
        name = path;
    } else
        return 0;
    char *end;
    if (*name < '0' || *name > '9')
        return 0;
    unsigned long guest = strtoul(name, &end, 10);
    if ((*end && *end != '/') || (*name == '0' && end - name > 1))
        return -ENOENT;
    int fd = c64_desktop_fd(c, guest);
    if (fd < 0)
        return -ENOENT;
    char buf[C64_PATH_LIMIT];
    int n = snprintf(buf, sizeof(buf), "/proc/self/fd/%d%s", fd, end);
    if (n < 0 || (size_t)n >= sizeof(buf))
        return -ENAMETOOLONG;
    memcpy(path, buf, (size_t)n + 1);
    return 0;
}

int c64_desktop_path(c64_desktop_call *c, uint64_t dir, uint64_t address, bool follow, char path[C64_PATH_LIMIT]) {
    c64_process *p = c->p;
    int err = c64_guest_path(p->vm, address, path);
    if (err)
        return -err;
    pid_t proc_pid = 0;
    bool proc_self = false;
    if (follow && parse_proc_leaf(c, dir, path, "exe", &proc_pid, &proc_self)) {
        if (proc_self && p->exe_fd >= 0) {
            snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", p->exe_fd);
            return 0;
        }
        if (!proc_self) {
            char exe[C64_PATH_LIMIT];
            if (extract_guest_cmdline(p, proc_pid, nullptr, nullptr, exe)) {
                memcpy(path, exe, strlen(exe) + 1);
                return 0;
            }
        }
    }
    if (c->scratch_fd < 0 && parse_proc_leaf(c, dir, path, "cmdline", &proc_pid, &proc_self)) {
        int fd = guest_cmdline_fd(p, proc_pid);
        if (fd >= 0) {
            c->scratch_fd = fd;
            snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
            return 0;
        }
    }
    if (self_maps(path) && c->scratch_fd < 0) {
        int fd = guest_maps(p);
        if (fd < 0)
            return fd;
        c->scratch_fd = fd;
        snprintf(path, C64_PATH_LIMIT, "/proc/self/fd/%d", fd);
        return 0;
    }
    if (!p->rootfs_path)
        return proc_fd_path(c, dir, path);
    bool in_overlay = overlay(path) &&
        !(!strncmp(path, "/etc/ld.so", 10) && access("/run/host/container-manager", F_OK) == 0);
    if (!in_overlay) {
        int rc = proc_fd_path(c, dir, path);
        if (rc != 0 || path[0] != '/' || !rootfs_fallback_allowed(path))
            return rc;
        struct stat hst;
        if (lstat(path, &hst) == 0)
            return 0;
        char candidate[C64_PATH_LIMIT];
        int n = snprintf(candidate, sizeof(candidate), "%s%s", p->rootfs_path, path);
        if (n > 0 && n < (int)sizeof(candidate) && lstat(candidate, &hst) == 0)
            memcpy(path, candidate, (size_t)n + 1);
        return 0;
    }
    struct open_how how = {.flags = O_PATH | O_CLOEXEC | (follow ? 0u : O_NOFOLLOW),
                           .resolve = RESOLVE_IN_ROOT};
    int fd = (int)syscall(SYS_openat2, p->root, path, &how, sizeof(how));
    if (fd < 0 && errno == ENOSYS)
        fd = c64_root_file(p->root, path, follow ? 0 : C64_STAT_LINK | C64_O_NOFOLLOW);
    if (fd >= 0) {
        char proc[64];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(proc, path, C64_PATH_LIMIT);
        err = errno;
        close(fd);
        if (n < 0)
            return -err;
        if (n == C64_PATH_LIMIT)
            return -ENAMETOOLONG;
        path[n] = 0;
    } else {
        char candidate[C64_PATH_LIMIT];
        int n = snprintf(candidate, sizeof(candidate), "%s%s", p->rootfs_path, path);
        if (n < 0 || n >= (int)sizeof(candidate))
            return -ENAMETOOLONG;
        struct stat st;
        if (lstat(candidate, &st) == 0)
            memcpy(path, candidate, (size_t)n + 1);
    }
    return 0;
}

int c64_desktop_dir(c64_desktop_call *call, uint64_t guest, const char *path) {
    return *path == '/' || (int)guest == AT_FDCWD ? AT_FDCWD : c64_desktop_fd(call, guest);
}

static int64_t path_call(c64_desktop_call *c, uint64_t nr, const uint64_t a[6]) {
    c64_process *p = c->p;
    char path[C64_PATH_LIMIT], other[C64_PATH_LIMIT];
    bool at = nr != 43 && nr != 45 && nr != 49;
    bool follow = !(nr == 34 || nr == 35 || nr == 36 || nr == 38 || nr == 78 || nr == 276 ||
                    (nr == 37 && !(a[4] & AT_SYMLINK_FOLLOW)) ||
                    ((nr == 79 || nr == 88 || nr == 439) && (a[3] & AT_SYMLINK_NOFOLLOW)) ||
                    (nr == 54 && (a[4] & AT_SYMLINK_NOFOLLOW)) ||
                    (nr == 291 && (a[2] & AT_SYMLINK_NOFOLLOW)) || (nr == 56 && (a[2] & C64_O_NOFOLLOW)));
    if (nr == 88 && !a[1]) {
        struct timespec times[2];
        if (a[2] && !c64_desktop_read(p, a[2], times, sizeof(times)))
            return -EFAULT;
        return c64_host_result(
            syscall(SYS_utimensat, c64_desktop_fd(c, a[0]), nullptr, a[2] ? times : nullptr, a[3]));
    }
    int err =
        nr == 36 ? -c64_guest_path(p->vm, a[0], path) : c64_desktop_path(c, at ? a[0] : C64_AT_FDCWD, a[at ? 1 : 0], follow, path);
    if (err)
        return err;
    int dir = at && nr != 36 ? c64_desktop_dir(c, a[0], path) : AT_FDCWD;
    if (nr == 36 || nr == 37 || nr == 38 || nr == 276) {
        err = c64_desktop_path(c, a[nr == 36 ? 1 : 2], a[nr == 36 ? 2 : 3], false, other);
        if (err)
            return err;
        int dst = c64_desktop_dir(c, a[nr == 36 ? 1 : 2], other);
        if (nr == 36)
            return c64_host_result(symlinkat(path, dst, other));
        if (nr == 37)
            return c64_host_result(linkat(dir, path, dst, other, (int)a[4]));
        return c64_host_result(syscall(SYS_renameat2, dir, path, dst, other, nr == 38 ? 0 : a[4]));
    }
    switch (nr) {
    case 33:
        return c64_host_result(mknodat(dir, path, (mode_t)a[2], (dev_t)a[3]));
    case 34:
        return c64_host_result(mkdirat(dir, path, (mode_t)a[2]));
    case 35:
        return c64_host_result(unlinkat(dir, path, (int)a[2]));
    case 291: {
        struct statx record;
        static_assert(sizeof(record) == 256);
        if (statx(dir, path, (int)a[2], (unsigned)a[3], &record) < 0)
            return -errno;
        if (S_ISDIR(record.stx_mode) && record.stx_nlink > 3) {
            struct stat task;
            if (stat("/proc/self/task", &task) == 0 && record.stx_ino == task.st_ino &&
                makedev(record.stx_dev_major, record.stx_dev_minor) == task.st_dev) {
                pthread_mutex_lock(&p->thread_lock);
                unsigned lt = __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED);
                uint32_t threads = lt ? (uint32_t)lt : 1u;
                pthread_mutex_unlock(&p->thread_lock);
                record.stx_nlink = 2u + threads;
            }
        }
        return c64_copyout(p, a[4], &record, sizeof(record));
    }
    case 43:
    case 79: {
        if (nr == 79 && (a[3] & ~(uint64_t)(AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW)))
            return -EINVAL;
        bool empty = nr == 79 && !*path && (a[3] & AT_EMPTY_PATH);
        if (empty && dir != AT_FDCWD)
            return dir < 0 ? -EBADF : c64_fd_metadata(p, dir, false, a[2], false);
        int fd = openat(dir, empty ? "." : path, O_PATH | O_CLOEXEC | (follow ? 0 : O_NOFOLLOW));
        if (fd < 0)
            return -errno;
        int64_t ret =
            nr == 43 ? c64_fd_filesystem(p, fd, a[1]) : c64_fd_metadata(p, fd, false, a[2], false);
        close(fd);
        return ret;
    }
    case 45:
        return c64_host_result(truncate(path, (off_t)a[1]));
    case 48:
    case 439:
        return c64_host_result(faccessat(dir, path, (int)a[2], nr == 439 ? (int)a[3] : 0));
    case 49:
        return c64_host_result(chdir(path));
    case 53:
        return c64_host_result(fchmodat(dir, path, (mode_t)a[2], 0));
    case 54:
        return c64_host_result(fchownat(dir, path, (uid_t)a[2], (gid_t)a[3], (int)a[4]));
    case 56:
        return c64_desktop_install(
            p, openat(dir, path, c64_open_flags((unsigned)a[2]) | O_CLOEXEC, (mode_t)a[3]),
            (a[2] & C64_O_CLOEXEC) != 0, 0);
    case 78: {
        if (!a[3])
            return -EINVAL;
        size_t size = a[3] < sizeof(other) ? (size_t)a[3] : sizeof(other);
        ssize_t n;
        pid_t proc_pid = 0;
        bool proc_self = false;
        char exe[C64_PATH_LIMIT];
        if (parse_proc_leaf(c, a[0], path, "exe", &proc_pid, &proc_self)) {
            if (proc_self && p->exe_path) {
                n = (ssize_t)strnlen(p->exe_path, size);
                memcpy(other, p->exe_path, (size_t)n);
            } else if (!proc_self && extract_guest_cmdline(p, proc_pid, nullptr, nullptr, exe)) {
                n = (ssize_t)strnlen(exe, size);
                memcpy(other, exe, (size_t)n);
            } else {
                n = readlinkat(dir, path, other, size);
            }
        } else {
            n = readlinkat(dir, path, other, size);
        }
        return n < 0 ? -errno : c64_copyout(p, a[2], other, (size_t)n) ? -EFAULT : n;
    }
    case 88: {
        struct timespec times[2];
        if (a[2] && !c64_desktop_read(p, a[2], times, sizeof(times)))
            return -EFAULT;
        return c64_host_result(utimensat(dir, path, a[2] ? times : nullptr, (int)a[3]));
    }
    default:
        return -ENOSYS;
    }
}

static int64_t proc_fd_entries(c64_process *p, int fd, uint64_t out, size_t capacity) {
    off_t pos = lseek(fd, 0, SEEK_CUR);
    if (pos < 0)
        return -errno;
    uint8_t buf[8192] = {0};
    size_t used = 0;
    if (capacity > sizeof(buf))
        capacity = sizeof(buf);
    while (pos < C64_FD_LIMIT + 2) {
        char name[16];
        if (pos < 2)
            strcpy(name, pos ? ".." : ".");
        else {
            if (!c64_fd_get(p, (uint64_t)(pos - 2))) {
                ++pos;
                continue;
            }
            snprintf(name, sizeof(name), "%u", (unsigned)(pos - 2));
        }
        size_t len = strlen(name) + 1, rec = (19 + len + 7) & ~(size_t)7;
        if (rec > capacity - used) {
            if (!used)
                return -EINVAL;
            break;
        }
        uint8_t *entry = buf + used;
        c64_store_le64(entry, (uint64_t)pos + 1);
        c64_store_le64(entry + 8, (uint64_t)pos + 1);
        c64_store_le16(entry + 16, (uint16_t)rec);
        entry[18] = pos < 2 ? DT_DIR : DT_LNK;
        memcpy(entry + 19, name, len);
        used += rec;
        ++pos;
    }
    if (used && c64_copyout(p, out, buf, used))
        return -EFAULT;
    return lseek(fd, pos, SEEK_SET) < 0 ? -errno : (int64_t)used;
}

static int64_t control(c64_desktop_call *c, int fd, const uint64_t a[6]) {
    int cmd = (int)a[1];
    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_GETFD:
    case F_SETFD: {
        pthread_mutex_lock(&c->p->fd_lock);
        int64_t ret = c64_fcntl(c->p, a);
        pthread_mutex_unlock(&c->p->fd_lock);
        return ret;
    }
    case F_GETFL: {
        int flags = fcntl(fd, cmd);
        return flags < 0 ? -errno : (int64_t)c64_guest_flags(flags);
    }
    case F_SETFL:
        return c64_host_result(fcntl(fd, cmd, c64_open_flags((unsigned)a[2])));
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW: {
        struct flock lock;
        static_assert(sizeof(lock) == 32);
        if (!c64_desktop_read(c->p, a[2], &lock, sizeof(lock)))
            return -EFAULT;
        if (fcntl(fd, cmd, &lock) < 0)
            return -errno;
        return cmd == F_GETLK || cmd == F_OFD_GETLK ? c64_copyout(c->p, a[2], &lock, sizeof(lock)) : 0;
    }
    case F_SETOWN_EX:
    case F_GETOWN_EX:
    case F_GET_RW_HINT:
    case F_SET_RW_HINT:
    case F_GET_FILE_RW_HINT:
    case F_SET_FILE_RW_HINT: {
        uint64_t data = 0;
        bool set = cmd == F_SETOWN_EX || cmd == F_SET_RW_HINT || cmd == F_SET_FILE_RW_HINT;
        if (set && !c64_desktop_read(c->p, a[2], &data, sizeof(data)))
            return -EFAULT;
        if (fcntl(fd, cmd, &data) < 0)
            return -errno;
        return set ? 0 : c64_copyout(c->p, a[2], &data, sizeof(data));
    }
    case F_GETOWN:
    case F_SETOWN:
    case F_GETSIG:
    case F_SETSIG:
    case F_SETLEASE:
    case F_GETLEASE:
    case F_NOTIFY:
    case F_SETPIPE_SZ:
    case F_GETPIPE_SZ:
    case F_ADD_SEALS:
    case F_GET_SEALS:
        return c64_host_result(syscall(SYS_fcntl, fd, cmd, a[2]));
    default:
        return -EINVAL;
    }
}

static int64_t identity(c64_process *p, uint64_t nr, const uint64_t a[6], bool *handled) {
    switch (nr) {
    case 101:
    case 115: {
        unsigned i = nr == 101 ? 0 : 2;
        struct timespec req, rem = {0};
        if (!c64_desktop_read(p, a[i], &req, sizeof(req)))
            return -EFAULT;
        int err = clock_nanosleep(nr == 101 ? CLOCK_MONOTONIC : (clockid_t)a[0], nr == 101 ? 0 : (int)a[1],
                                  &req, &rem);
        if (err == EINTR && a[i + 1] && (nr == 101 || !(a[1] & TIMER_ABSTIME)) &&
            c64_copyout(p, a[i + 1], &rem, sizeof(rem)))
            return -EFAULT;
        return -err;
    }
    case 113:
    case 114: {
        if (p->services.clock && nr == 113)
            return c64_clock_gettime(p, a);
        struct timespec ts;
        int rc = nr == 113 ? clock_gettime((clockid_t)a[0], &ts) : clock_getres((clockid_t)a[0], &ts);
        if (rc < 0)
            return -errno;
        return nr == 114 && !a[1] ? 0 : c64_copyout(p, a[1], &ts, sizeof(ts));
    }
    case 90: {
        struct __user_cap_header_struct h;
        struct __user_cap_data_struct data[2] = {0};
        if (!c64_desktop_read(p, a[0], &h, sizeof(h)))
            return -EFAULT;
        int64_t ret = c64_host_result(syscall(SYS_capget, &h, a[1] ? data : nullptr));
        if (ret == -EINVAL && c64_copyout(p, a[0], &h, sizeof(h)))
            return -EFAULT;
        size_t size = h.version == _LINUX_CAPABILITY_VERSION_1 ? sizeof(data[0]) : sizeof(data);
        return ret || !a[1] ? ret : c64_copyout(p, a[1], data, size);
    }
    case 91: {
        struct __user_cap_header_struct h;
        struct __user_cap_data_struct data[2] = {0};
        if (!c64_desktop_read(p, a[0], &h, sizeof(h)))
            return -EFAULT;
        size_t size = h.version == _LINUX_CAPABILITY_VERSION_1 ? sizeof(data[0]) : sizeof(data);
        if (a[1] && !c64_desktop_read(p, a[1], data, size))
            return -EFAULT;
        int64_t ret = c64_host_result(syscall(SYS_capset, &h, a[1] ? data : nullptr));
        if (ret == -EINVAL && c64_copyout(p, a[0], &h, sizeof(h)))
            return -EFAULT;
        return ret;
    }
    case 97: {
        uint64_t flags = a[0];
        const uint64_t allowed_ns = CLONE_FS | CLONE_SYSVSEM | CLONE_FILES |
                                    CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET |
                                    CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWCGROUP;
        if (flags & ~allowed_ns)
            return -EPERM;
        return c64_host_result(unshare((int)flags));
    }
    case 118:
    case 119: {
        struct sched_param param;
        static_assert(sizeof(param) == 4);
        if (!c64_desktop_read(p, a[nr == 118 ? 1 : 2], &param, sizeof(param)))
            return -EFAULT;
        return c64_host_result(nr == 118 ? syscall(SYS_sched_setparam, (pid_t)a[0], &param)
                                         : syscall(SYS_sched_setscheduler, (pid_t)a[0], (int)a[1], &param));
    }
    case 120:
        return c64_host_result(syscall(SYS_sched_getscheduler, (pid_t)a[0]));
    case 121: {
        struct sched_param param = {0};
        if (syscall(SYS_sched_getparam, (pid_t)a[0], &param) < 0)
            return -errno;
        return c64_copyout(p, a[1], &param, sizeof(param));
    }
    case 122: {
        if (a[1] > 65536)
            return -EINVAL;
        size_t n = (size_t)a[1];
        alignas(8) uint8_t sbuf[256];
        void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
        if (!buf)
            return -ENOMEM;
        int64_t ret = n && !c64_desktop_read(p, a[2], buf, n)
                          ? -EFAULT
                          : c64_host_result(syscall(SYS_sched_setaffinity, a[0], n, buf));
        if (buf != (void *)sbuf)
            free(buf);
        return ret;
    }
    case 123:
    case 158: {
        if (a[nr == 123 ? 1 : 0] > 65536)
            return -EINVAL;
        size_t n = nr == 123 ? (size_t)a[1] : (size_t)a[0] * sizeof(gid_t);
        alignas(8) uint8_t sbuf[256];
        void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
        if (!buf)
            return -ENOMEM;
        long rc = nr == 123 ? syscall(SYS_sched_getaffinity, a[0], n, buf) : getgroups((int)a[0], buf);
        int64_t ret = c64_host_result(rc);
        if (rc > 0 && n &&
            c64_copyout(p, a[nr == 123 ? 2 : 1], buf, (size_t)rc * (nr == 123 ? 1 : sizeof(gid_t))))
            ret = -EFAULT;
        if (buf != (void *)sbuf)
            free(buf);
        return ret;
    }
    case 124:
        return c64_host_result(sched_yield());
    case 125:
        return c64_host_result(sched_get_priority_max((int)a[0]));
    case 126:
        return c64_host_result(sched_get_priority_min((int)a[0]));
    case 127: {
        struct timespec ts = {0};
        if (sched_rr_get_interval((pid_t)a[0], &ts) < 0)
            return -errno;
        return c64_copyout(p, a[1], &ts, sizeof(ts));
    }
    case 140:
        return c64_host_result(syscall(SYS_setpriority, a[0], a[1], a[2]));
    case 141:
        return c64_host_result(syscall(SYS_getpriority, a[0], a[1]));
    case 167:
        switch (a[0]) {
        case PR_SET_NAME: {
            char name[16] = {0};
            for (unsigned i = 0; i < sizeof(name) - 1; ++i) {
                if (a[1] > UINT64_MAX - i || !c64_desktop_read(p, a[1] + i, name + i, 1))
                    return -EFAULT;
                if (!name[i])
                    break;
            }
            if (prctl(PR_SET_NAME, name, 0, 0, 0) < 0)
                return -errno;
            if (!c64_current_thread || c64_current_thread->tid == getpid()) {
                pthread_mutex_lock(&p->thread_lock);
                memcpy(p->name, name, sizeof(p->name));
                pthread_mutex_unlock(&p->thread_lock);
            }
            return 0;
        }
        case PR_GET_NAME: {
            char name[16] = {0};
            if (prctl(PR_GET_NAME, name, 0, 0, 0) < 0)
                return -errno;
            return c64_copyout(p, a[1], name, sizeof(name));
        }
        case PR_GET_PDEATHSIG:
        case PR_GET_CHILD_SUBREAPER: {
            int val = 0;
            if (prctl((int)a[0], &val, 0, 0, 0) < 0)
                return -errno;
            return c64_copyout(p, a[1], &val, sizeof(val));
        }
        case 51: /* PR_SVE_GET_VL */
            return 16;
        case 50: { /* PR_SVE_SET_VL */
            uint64_t vl = a[1] & 0xffffu;
            uint64_t flags = a[1] & ~UINT64_C(0xffff);
            if ((flags & ~UINT64_C(0x70000)) || vl < 16 || (vl & 15))
                return -EINVAL;
            return 16;
        }
        case 56: /* PR_GET_TAGGED_ADDR_CTRL */
            return 0;
        case 55: /* PR_SET_TAGGED_ADDR_CTRL */
            return a[1] == 0 ? 0 : -EINVAL;
        case 40: { /* PR_GET_TID_ADDRESS */
            uint64_t addr = c64_current_thread ? c64_current_thread->clear_child_tid : 0;
            return c64_copyout(p, a[1], &addr, sizeof(addr));
        }
        case PR_GET_SECCOMP:
        case 0x53564d41: /* PR_SET_VMA: guest VMA naming annotation */
            return 0;
        case PR_SET_DUMPABLE:
        case PR_SET_PDEATHSIG:
        case PR_GET_KEEPCAPS:
        case PR_SET_KEEPCAPS:
        case PR_CAPBSET_READ:
        case PR_CAPBSET_DROP:
        case PR_CAP_AMBIENT:
        case PR_GET_SECUREBITS:
        case PR_SET_SECUREBITS:
        case PR_GET_DUMPABLE:
        case PR_SET_TIMERSLACK:
        case PR_GET_TIMERSLACK:
        case PR_SET_CHILD_SUBREAPER:
        case PR_SET_PTRACER:
        case PR_SET_NO_NEW_PRIVS:
        case PR_GET_NO_NEW_PRIVS:
        case PR_SET_THP_DISABLE:
        case PR_GET_THP_DISABLE:
        case 33: /* PR_MCE_KILL */
        case 34: /* PR_MCE_KILL_GET */
        case 52: /* PR_GET_SPECULATION_CTRL */
        case 53: /* PR_SET_SPECULATION_CTRL */
        case 57: /* PR_SET_IO_FLUSHER */
        case 58: /* PR_GET_IO_FLUSHER */
        case 65: /* PR_SET_MDWE */
        case 66: /* PR_GET_MDWE */
            return c64_host_result(prctl((int)a[0], a[1], a[2], a[3], a[4]));
        default:
            *handled = false;
            return 0;
        }
    case 143:
        return c64_host_result(syscall(SYS_setregid, (gid_t)a[0], (gid_t)a[1]));
    case 144:
        return c64_host_result(syscall(SYS_setgid, (gid_t)a[0]));
    case 145:
        return c64_host_result(syscall(SYS_setreuid, (uid_t)a[0], (uid_t)a[1]));
    case 146:
        return c64_host_result(syscall(SYS_setuid, (uid_t)a[0]));
    case 147:
        return c64_host_result(syscall(SYS_setresuid, (uid_t)a[0], (uid_t)a[1], (uid_t)a[2]));
    case 149:
        return c64_host_result(syscall(SYS_setresgid, (gid_t)a[0], (gid_t)a[1], (gid_t)a[2]));
    case 151:
        return c64_host_result(syscall(SYS_setfsuid, (uid_t)a[0]));
    case 152:
        return c64_host_result(syscall(SYS_setfsgid, (gid_t)a[0]));
    case 159: {
        if (a[0] > 65536)
            return -EINVAL;
        size_t n = (size_t)a[0];
        gid_t sgids[64];
        gid_t *gids = n <= 64 ? sgids : malloc(n * sizeof(*gids));
        if (n && !gids)
            return -ENOMEM;
        int64_t ret = n && !c64_desktop_read(p, a[1], gids, n * sizeof(*gids))
                          ? -EFAULT
                          : c64_host_result(syscall(SYS_setgroups, n, gids));
        if (gids != sgids)
            free(gids);
        return ret;
    }
    case 161:
    case 162: {
        if (a[1] > 256)
            return -EINVAL;
        char buf[256];
        if (a[1] && !c64_desktop_read(p, a[0], buf, (size_t)a[1]))
            return -EFAULT;
        return c64_host_result(nr == 161 ? sethostname(buf, (size_t)a[1])
                                         : setdomainname(buf, (size_t)a[1]));
    }
    case 148:
    case 150: {
        unsigned ids[3];
        if (syscall(nr == 148 ? SYS_getresuid : SYS_getresgid, ids, ids + 1, ids + 2) < 0)
            return -errno;
        for (unsigned i = 0; i < 3; ++i)
            if (c64_copyout(p, a[i], ids + i, 4))
                return -EFAULT;
        return 0;
    }
    case 153: { /* times */
        struct tms t = {0};
        static_assert(sizeof(t) == 32);
        clock_t rc = times(&t);
        if (rc == (clock_t)-1)
            return -errno;
        if (a[0] && c64_copyout(p, a[0], &t, sizeof(t)))
            return -EFAULT;
        return (int64_t)rc;
    }
    case 154:
        return c64_host_result(setpgid((pid_t)a[0], (pid_t)a[1]));
    case 155:
        return c64_host_result(getpgid((pid_t)a[0]));
    case 156:
        return c64_host_result(getsid((pid_t)a[0]));
    case 157:
        return c64_host_result(setsid());
    case 160: {
        struct utsname uts;
        static_assert(sizeof(uts) == 6 * 65);
        if (uname(&uts) < 0)
            return -errno;
        memset(uts.machine, 0, sizeof(uts.machine));
        memcpy(uts.machine, "aarch64", sizeof("aarch64"));
        return c64_copyout(p, a[0], &uts, sizeof(uts));
    }
    case 30: /* ioprio_set */
        return c64_host_result(syscall(SYS_ioprio_set, (int)a[0], (int)a[1], (int)a[2]));
    case 31: /* ioprio_get */
        return c64_host_result(syscall(SYS_ioprio_get, (int)a[0], (int)a[1]));
    case 163: /* getrlimit */
    case 164: /* setrlimit */ {
        uint64_t lim[2];
        if (nr == 164 && !c64_desktop_read(p, a[1], lim, sizeof(lim)))
            return -EFAULT;
        if (syscall(SYS_prlimit64, 0, a[0], nr == 164 ? lim : nullptr,
                    nr == 163 ? lim : nullptr) < 0)
            return -errno;
        return nr == 163 ? c64_copyout(p, a[1], lim, sizeof(lim)) : 0;
    }
    case 274: /* sched_setattr */
    case 275: /* sched_getattr */ {
#if defined(SYS_sched_setattr) && defined(SYS_sched_getattr)
        uint32_t sz = nr == 275 ? (uint32_t)a[2] : 0;
        if (nr == 274) {
            if (!c64_desktop_read(p, a[1], &sz, sizeof(sz)))
                return -EFAULT;
        }
        if (sz < 48 || sz > 256)
            return -EINVAL;
        alignas(8) uint8_t buf[256] = {0};
        if (nr == 274 && !c64_desktop_read(p, a[1], buf, sz))
            return -EFAULT;
        long rc = nr == 274 ? syscall(SYS_sched_setattr, (pid_t)a[0], buf, (unsigned)a[2])
                            : syscall(SYS_sched_getattr, (pid_t)a[0], buf, sz, (unsigned)a[3]);
        if (rc < 0)
            return -errno;
        return nr == 275 ? c64_copyout(p, a[1], buf, sz) : 0;
#else
        return -ENOSYS;
#endif
    }
    case 165: { /* getrusage */
        struct rusage ru = {0};
        static_assert(sizeof(ru) == 144);
        if (getrusage((int)a[0], &ru) < 0)
            return -errno;
        return c64_copyout(p, a[1], &ru, sizeof(ru));
    }
    case 166:
        return umask((mode_t)a[0]);
    case 168: { /* getcpu */
        unsigned cpu = 0, node = 0;
        if (syscall(SYS_getcpu, a[0] ? &cpu : nullptr, a[1] ? &node : nullptr, nullptr) < 0)
            return -errno;
        if ((a[0] && c64_copyout(p, a[0], &cpu, sizeof(cpu))) ||
            (a[1] && c64_copyout(p, a[1], &node, sizeof(node))))
            return -EFAULT;
        return 0;
    }
    case 283: /* membarrier */
#ifdef SYS_membarrier
        return c64_host_result(syscall(SYS_membarrier, (int)a[0], (unsigned)a[1], (int)a[2]));
#else
        return -ENOSYS;
#endif
    case 81: /* sync */
        sync();
        return 0;
    case 172:
        return getpid();
    case 173:
        return getppid();
    case 174:
        return getuid();
    case 175:
        return geteuid();
    case 176:
        return getgid();
    case 177:
        return getegid();
    case 178:
        return syscall(SYS_gettid);
    case 179: {
        struct sysinfo info = {0};
        static_assert(sizeof(info) == 112 && offsetof(struct sysinfo, mem_unit) == 104);
        if (sysinfo(&info) < 0)
            return -errno;
        return c64_copyout(p, a[0], &info, sizeof(info));
    }
    case 261: {
        uint64_t next[2], old[2];
        if (a[2] && !c64_desktop_read(p, a[2], next, sizeof(next)))
            return -EFAULT;
        if (syscall(SYS_prlimit64, a[0], a[1], a[2] ? next : nullptr, a[3] ? old : nullptr) < 0)
            return -errno;
        return a[3] ? c64_copyout(p, a[3], old, sizeof(old)) : 0;
    }
    default:
        *handled = false;
        return 0;
    }
}

int64_t c64_desktop_vfs(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
    c64_process *p = c->p;
    int fd;
    switch (nr) {
    case 223:
        return -posix_fadvise(c64_desktop_fd(c, a[0]), (off_t)a[1], (off_t)a[2], (int)a[3]);
    case 26:
        if (a[0] & ~(uint64_t)(IN_CLOEXEC | IN_NONBLOCK))
            return -EINVAL;
        return c64_desktop_install(p, inotify_init1((int)a[0] | IN_CLOEXEC), (a[0] & IN_CLOEXEC) != 0, 0);
    case 27: {
        char path[C64_PATH_LIMIT];
        int error = c64_desktop_path(c, C64_AT_FDCWD, a[1], !(a[2] & IN_DONT_FOLLOW), path);
        if (error)
            return error;
        return c64_host_result(inotify_add_watch(c64_desktop_fd(c, a[0]), path, (uint32_t)a[2]));
    }
    case 28:
        return c64_host_result(inotify_rm_watch(c64_desktop_fd(c, a[0]), (int)a[1]));
    case 17: {
        char path[C64_PATH_LIMIT];
        if (!getcwd(path, sizeof(path)))
            return -errno;
        size_t n = strlen(path) + 1;
        return n > a[1] ? -ERANGE : c64_copyout(p, a[0], path, n) ? -EFAULT : (int64_t)n;
    }
    case 39: {
        char target[C64_PATH_LIMIT];
        int err = c64_guest_path(p->vm, a[0], target);
        if (err)
            return -err;
        err = proc_fd_path(c, C64_AT_FDCWD, target);
        return err ? err : c64_host_result(umount2(target, (int)a[1]));
    }
    case 40: {
        char src[C64_PATH_LIMIT], dst[C64_PATH_LIMIT], fstype[C64_PATH_LIMIT], data[C64_PATH_LIMIT];
        const char *sp = nullptr, *fp = nullptr, *dp = nullptr;
        if (a[0]) {
            int err = c64_guest_path(p->vm, a[0], src);
            if (err)
                return -err;
            err = proc_fd_path(c, C64_AT_FDCWD, src);
            if (err)
                return err;
            sp = src;
        }
        int err = c64_guest_path(p->vm, a[1], dst);
        if (err)
            return -err;
        err = proc_fd_path(c, C64_AT_FDCWD, dst);
        if (err)
            return err;
        if (a[2]) {
            err = c64_guest_path(p->vm, a[2], fstype);
            if (err)
                return -err;
            fp = fstype;
        }
        if (a[4]) {
            err = c64_guest_path(p->vm, a[4], data);
            if (err)
                return -err;
            dp = data;
        }
        return c64_host_result(mount(sp, dst, fp, (unsigned long)a[3], dp));
    }
    case 41: {
        char new_root[C64_PATH_LIMIT], put_old[C64_PATH_LIMIT];
        int err = c64_guest_path(p->vm, a[0], new_root);
        if (err)
            return -err;
        err = proc_fd_path(c, C64_AT_FDCWD, new_root);
        if (err)
            return err;
        err = c64_guest_path(p->vm, a[1], put_old);
        if (err)
            return -err;
        err = proc_fd_path(c, C64_AT_FDCWD, put_old);
        return err ? err : c64_host_result(syscall(SYS_pivot_root, new_root, put_old));
    }
    case 51: {
        char dir[C64_PATH_LIMIT];
        int err = c64_guest_path(p->vm, a[0], dir);
        if (err)
            return -err;
        err = proc_fd_path(c, C64_AT_FDCWD, dir);
        return err ? err : c64_host_result(chroot(dir));
    }
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16: { /* xattr family: [l|f]{set,get,list,remove}xattr */
        bool by_fd = nr == 7 || nr == 10 || nr == 13 || nr == 16;
        bool follow = nr == 5 || nr == 8 || nr == 11 || nr == 14;
        char path[C64_PATH_LIMIT];
        int xfd = -1;
        if (by_fd) {
            xfd = c64_desktop_fd(c, a[0]);
            if (xfd < 0)
                return -EBADF;
        } else {
            int err = c64_desktop_path(c, C64_AT_FDCWD, a[0], follow, path);
            if (err)
                return err;
        }
        if (nr >= 11 && nr <= 13) { /* listxattr */
            size_t sz = a[2] > 65536 ? 65536 : (size_t)a[2];
            char sbuf[512];
            char *buf = sz ? (sz <= sizeof(sbuf) ? sbuf : malloc(sz)) : nullptr;
            if (sz && !buf)
                return -ENOMEM;
            ssize_t rc = nr == 11 ? listxattr(path, buf, sz)
                       : nr == 12 ? llistxattr(path, buf, sz)
                                  : flistxattr(xfd, buf, sz);
            int64_t ret = c64_host_result(rc);
            if (rc > 0 && sz && c64_copyout(p, a[1], buf, (size_t)rc))
                ret = -EFAULT;
            if (buf && buf != sbuf)
                free(buf);
            return ret;
        }
        char name[C64_PATH_LIMIT];
        int nerr = c64_guest_path(p->vm, a[1], name);
        if (nerr)
            return -nerr;
        if (nr >= 14) /* removexattr */
            return c64_host_result(nr == 14 ? removexattr(path, name)
                                   : nr == 15 ? lremovexattr(path, name)
                                              : fremovexattr(xfd, name));
        if (nr <= 7) { /* setxattr */
            if (a[3] > 65536)
                return -E2BIG;
            size_t sz = (size_t)a[3];
            uint8_t sbuf[512];
            void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
            if (sz && !buf)
                return -ENOMEM;
            int64_t ret = sz && !c64_desktop_read(p, a[2], buf, sz)
                              ? -EFAULT
                              : c64_host_result(nr == 5 ? setxattr(path, name, buf, sz, (int)a[4])
                                                : nr == 6 ? lsetxattr(path, name, buf, sz, (int)a[4])
                                                          : fsetxattr(xfd, name, buf, sz, (int)a[4]));
            if (buf && buf != (void *)sbuf)
                free(buf);
            return ret;
        }
        /* getxattr */
        size_t sz = a[3] > 65536 ? 65536 : (size_t)a[3];
        uint8_t sbuf[512];
        void *buf = sz ? (sz <= sizeof(sbuf) ? (void *)sbuf : malloc(sz)) : nullptr;
        if (sz && !buf)
            return -ENOMEM;
        ssize_t rc = nr == 8 ? getxattr(path, name, buf, sz)
                   : nr == 9 ? lgetxattr(path, name, buf, sz)
                             : fgetxattr(xfd, name, buf, sz);
        int64_t ret = c64_host_result(rc);
        if (rc > 0 && sz && c64_copyout(p, a[2], buf, (size_t)rc))
            ret = -EFAULT;
        if (buf && buf != (void *)sbuf)
            free(buf);
        return ret;
    }
    case 434: /* pidfd_open */ {
#ifdef SYS_pidfd_open
        int pfd = (int)syscall(SYS_pidfd_open, (pid_t)a[0], (unsigned)a[1]);
        return c64_desktop_install(p, pfd, true, 0);
#else
        return -ENOSYS;
#endif
    }
    case 424: /* pidfd_send_signal */ {
#ifdef SYS_pidfd_send_signal
        int pfd = c64_desktop_fd(c, a[0]);
        if (pfd < 0)
            return -EBADF;
        siginfo_t info;
        if (a[2] && !c64_desktop_read(p, a[2], &info, sizeof(info)))
            return -EFAULT;
        return c64_host_result(
            syscall(SYS_pidfd_send_signal, pfd, (int)a[1], a[2] ? &info : nullptr, (unsigned)a[3]));
#else
        return -ENOSYS;
#endif
    }
    case 438: /* pidfd_getfd */ {
#ifdef SYS_pidfd_getfd
        int pfd = c64_desktop_fd(c, a[0]);
        if (pfd < 0)
            return -EBADF;
        int nfd = (int)syscall(SYS_pidfd_getfd, pfd, (int)a[1], (unsigned)a[2]);
        return c64_desktop_install(p, nfd, true, 0);
#else
        return -ENOSYS;
#endif
    }
    case 452: /* fchmodat2 */ {
#ifdef SYS_fchmodat2
        char path[C64_PATH_LIMIT];
        int err = c64_desktop_path(c, a[0], a[1], !(a[3] & AT_SYMLINK_NOFOLLOW), path);
        if (err)
            return err;
        int dir = c64_desktop_dir(c, a[0], path);
        return c64_host_result(syscall(SYS_fchmodat2, dir, path, (mode_t)a[2], (int)a[3]));
#else
        return -ENOSYS;
#endif
    }
    case 102: { /* getitimer */
        struct itimerval cur = {0};
        if (syscall(SYS_getitimer, (int)a[0], &cur) < 0)
            return -errno;
        return c64_copyout(p, a[1], &cur, sizeof(cur));
    }
    case 103: { /* setitimer */
        struct itimerval next = {0}, old = {0};
        if (a[1] && !c64_desktop_read(p, a[1], &next, sizeof(next)))
            return -EFAULT;
        if (syscall(SYS_setitimer, (int)a[0], a[1] ? &next : nullptr, a[2] ? &old : nullptr) < 0)
            return -errno;
        return a[2] ? c64_copyout(p, a[2], &old, sizeof(old)) : 0;
    }
    case 107: { /* timer_create */
        struct sigevent sev = {0};
        if (a[1]) {
            if (!c64_desktop_read(p, a[1], &sev, sizeof(sev)))
                return -EFAULT;
            if (sev.sigev_notify == SIGEV_THREAD)
                return -ENOSYS;
        }
        int tid = 0;
        long rc = syscall(SYS_timer_create, (clockid_t)a[0], a[1] ? &sev : nullptr, &tid);
        if (rc < 0)
            return -errno;
        return c64_copyout(p, a[2], &tid, sizeof(tid));
    }
    case 108: { /* timer_gettime */
        struct itimerspec cur = {0};
        if (syscall(SYS_timer_gettime, (int)a[0], &cur) < 0)
            return -errno;
        return c64_copyout(p, a[1], &cur, sizeof(cur));
    }
    case 109: /* timer_getoverrun */
        return c64_host_result(syscall(SYS_timer_getoverrun, (int)a[0]));
    case 110: { /* timer_settime */
        struct itimerspec next = {0}, old = {0};
        if (!c64_desktop_read(p, a[2], &next, sizeof(next)))
            return -EFAULT;
        if (syscall(SYS_timer_settime, (int)a[0], (int)a[1], &next, a[3] ? &old : nullptr) < 0)
            return -errno;
        return a[3] ? c64_copyout(p, a[3], &old, sizeof(old)) : 0;
    }
    case 111: /* timer_delete */
        return c64_host_result(syscall(SYS_timer_delete, (int)a[0]));
    case 235: /* mbind */
    case 237: /* set_mempolicy */
    case 450: /* set_mempolicy_home_node */
        return 0;
    case 236: { /* get_mempolicy */
        int mode = 0;
        if (a[0] && c64_copyout(p, a[0], &mode, sizeof(mode)))
            return -EFAULT;
        if (a[1] && a[2]) {
            uint64_t mask = 1;
            size_t bytes = (size_t)((a[2] + 63u) / 64u) * 8u;
            if (bytes > 128)
                bytes = 128;
            uint8_t zero[128] = {0};
            memcpy(zero, &mask, sizeof(mask));
            if (c64_copyout(p, a[1], zero, bytes))
                return -EFAULT;
        }
        return 0;
    }
    case 277: { /* seccomp */
        unsigned op = (unsigned)a[0];
        if (op == 2) { /* SECCOMP_GET_ACTION_AVAIL */
            uint32_t act = 0;
            if (!c64_desktop_read(p, a[2], &act, sizeof(act)))
                return -EFAULT;
            return c64_host_result(syscall(SYS_seccomp, op, (unsigned)a[1], &act));
        }
        if (op == 3) { /* SECCOMP_GET_NOTIF_SIZES */
            uint16_t sizes[3] = {0};
            if (syscall(SYS_seccomp, op, (unsigned)a[1], sizes) < 0)
                return -errno;
            return c64_copyout(p, a[2], sizes, sizeof(sizes));
        }
        /* Guest BPF filters inspect AArch64 syscall numbers / AUDIT_ARCH_AARCH64;
           installing them on an RV64 host kernel would SIGSYS the runtime. */
        return -ENOSYS;
    }
    case 444: { /* landlock_create_ruleset */
#ifdef SYS_landlock_create_ruleset
        uint8_t attr[64] = {0};
        size_t sz = (size_t)a[1];
        if (a[0] && (sz == 0 || sz > sizeof(attr)))
            return -EINVAL;
        if (a[0] && !c64_desktop_read(p, a[0], attr, sz))
            return -EFAULT;
        long rc = syscall(SYS_landlock_create_ruleset, a[0] ? attr : nullptr, sz, (uint32_t)a[2]);
        if (rc < 0)
            return -errno;
        if (!a[0] && (a[2] & 1u)) /* LANDLOCK_CREATE_RULESET_VERSION */
            return (int64_t)rc;
        return c64_desktop_install(p, (int)rc, true, 0);
#else
        return -ENOSYS;
#endif
    }
    case 445: { /* landlock_add_rule */
#ifdef SYS_landlock_add_rule
        int rfd = c64_desktop_fd(c, a[0]);
        if (rfd < 0)
            return -EBADF;
        uint32_t rule_type = (uint32_t)a[1];
        if (rule_type == 1) { /* LANDLOCK_RULE_PATH_BENEATH */
            struct {
                uint64_t allowed_access;
                int32_t parent_fd;
            } __attribute__((packed)) attr = {0};
            if (!c64_desktop_read(p, a[2], &attr, sizeof(attr)))
                return -EFAULT;
            int host_pfd = c64_desktop_fd(c, (uint64_t)(unsigned)attr.parent_fd);
            if (host_pfd < 0)
                return -EBADF;
            attr.parent_fd = host_pfd;
            return c64_host_result(
                syscall(SYS_landlock_add_rule, rfd, rule_type, &attr, (uint32_t)a[3]));
        }
        if (rule_type == 2) { /* LANDLOCK_RULE_NET_PORT */
            struct {
                uint64_t allowed_access;
                uint64_t port;
            } attr = {0};
            if (!c64_desktop_read(p, a[2], &attr, sizeof(attr)))
                return -EFAULT;
            return c64_host_result(
                syscall(SYS_landlock_add_rule, rfd, rule_type, &attr, (uint32_t)a[3]));
        }
        return -EINVAL;
#else
        return -ENOSYS;
#endif
    }
    case 446: /* landlock_restrict_self */ {
#ifdef SYS_landlock_restrict_self
        int rfd = c64_desktop_fd(c, a[0]);
        if (rfd < 0)
            return -EBADF;
        return c64_host_result(syscall(SYS_landlock_restrict_self, rfd, (uint32_t)a[1]));
#else
        return -ENOSYS;
#endif
    }
    case 437: { /* openat2 */
#ifdef SYS_openat2
        if (a[3] < sizeof(struct open_how) || a[3] > C64_PAGE_SIZE)
            return -EINVAL;
        struct open_how how = {0};
        if (!c64_desktop_read(p, a[2], &how, sizeof(how)))
            return -EFAULT;
        if (a[3] > sizeof(how)) {
            uint8_t extra[64];
            size_t rem = (size_t)(a[3] - sizeof(how)), off = sizeof(how);
            while (rem) {
                size_t chunk = rem < sizeof(extra) ? rem : sizeof(extra);
                if (!c64_desktop_read(p, a[2] + off, extra, chunk))
                    return -EFAULT;
                for (size_t i = 0; i < chunk; ++i)
                    if (extra[i])
                        return -E2BIG;
                off += chunk;
                rem -= chunk;
            }
        }
        if (how.flags > UINT32_MAX)
            return -EINVAL;
        char path[C64_PATH_LIMIT];
        int dir;
        if ((int)a[0] != AT_FDCWD && (how.resolve & (RESOLVE_IN_ROOT | RESOLVE_BENEATH))) {
            int err = c64_guest_path(p->vm, a[1], path);
            if (err)
                return -err;
            dir = c64_desktop_fd(c, a[0]);
            if (dir < 0)
                return -EBADF;
        } else {
            bool follow = !(how.flags & C64_O_NOFOLLOW) && !(how.resolve & RESOLVE_NO_SYMLINKS);
            int err = c64_desktop_path(c, a[0], a[1], follow, path);
            if (err)
                return err;
            dir = c64_desktop_dir(c, a[0], path);
        }
        struct open_how host_how = {
            .flags = (uint64_t)(unsigned)c64_open_flags((unsigned)how.flags) | O_CLOEXEC,
            .mode = how.mode,
            .resolve = how.resolve,
        };
        int open_fd = (int)syscall(SYS_openat2, dir, path, &host_how, sizeof(host_how));
        return c64_desktop_install(p, open_fd, (how.flags & C64_O_CLOEXEC) != 0, 0);
#else
        return -ENOSYS;
#endif
    }
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 43:
    case 45:
    case 48:
    case 49:
    case 53:
    case 54:
    case 56:
    case 78:
    case 79:
    case 88:
    case 276:
    case 291:
    case 439:
        return path_call(c, nr, a);
    case 25:
    case 29:
    case 32:
    case 46:
    case 47:
    case 50:
    case 52:
    case 55:
    case 61:
    case 62:
    case 82:
    case 83:
    case 84:
    case 213:
    case 267:
    case 268:
        fd = c64_desktop_fd(c, a[0]);
        break;
    case 227: /* msync */
        if ((a[0] & (C64_PAGE_SIZE - 1)) || (a[2] & ~(uint64_t)(MS_ASYNC | MS_SYNC | MS_INVALIDATE)))
            return -EINVAL;
        return 0;
    case 228: /* mlock */
    case 229: /* munlock */
    case 230: /* mlockall */
    case 231: /* munlockall */
    case 284: /* mlock2 */
        return 0;
    case 232: /* mincore */ {
        if ((a[0] & (C64_PAGE_SIZE - 1)) || a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
            return -EINVAL;
        uint64_t pages = (a[1] + C64_PAGE_SIZE - 1) / C64_PAGE_SIZE;
        if (!pages)
            return 0;
        if (pages > 1048576 || a[0] >= p->vm->limit || pages * C64_PAGE_SIZE > p->vm->limit - a[0])
            return -ENOMEM;
        uint8_t *vec = calloc((size_t)pages, 1);
        if (!vec)
            return -ENOMEM;
        c64_vm_rdlock(p->vm);
        uint64_t first_pg = a[0] / C64_PAGE_SIZE;
        bool ok = true;
        for (uint64_t k = 0; k < pages; ++k) {
            uint64_t pg = first_pg + k;
            if (c64_translate_page(p->vm, pg)) {
                vec[k] = 1;
            } else {
                uint64_t va = pg * C64_PAGE_SIZE;
                size_t si = c64_sparse_next(p, va);
                if (si < p->sparse_count && p->sparse[si].start <= va)
                    vec[k] = 0;
                else {
                    ok = false;
                    break;
                }
            }
        }
        c64_vm_rdunlock(p->vm);
        int64_t ret = ok ? (c64_copyout(p, a[2], vec, (size_t)pages) ? -EFAULT : 0) : -ENOMEM;
        free(vec);
        return ret;
    }
    case 214:
    case 215:
    case 216:
    case 222:
    case 226:
    case 233: {
        if (nr == 233 && !(a[0] % C64_PAGE_SIZE) && a[1] <= UINT64_MAX - (C64_PAGE_SIZE - 1)) {
            uint64_t msize = (a[1] + (C64_PAGE_SIZE - 1)) & ~UINT64_C(4095);
            bool advisory = a[2] <= 3 || a[2] == 8 || (a[2] >= 10 && a[2] <= 25);
            if ((advisory || a[2] == 4) &&
                c64_vm_madvise_fast(p->vm, (c64_guest_range){{a[0]}, {msize}}, advisory) == C64_OK)
                return 0;
        }
        bool need_fd = nr == 222 && !(a[3] & 0x20u); /* File-backed mmap only. */
        c64_gate_exclusive(p);
        if (need_fd)
            pthread_mutex_lock(&p->fd_lock);
        int64_t ret;
        if (nr == 214)
            ret = c64_brk(p, a[0]);
        else if (nr == 216)
            ret = c64_mremap(p, a);
        else if (nr == 222)
            ret = c64_mmap(p, a);
        else if (nr == 233)
            ret = c64_madvise(p, a);
        else
            ret = c64_page_call(p, a, nr == 226);
        if (need_fd)
            pthread_mutex_unlock(&p->fd_lock);
        c64_gate_release(p);
        return ret;
    }
    default:
        return identity(p, nr, a, handled);
    }
    switch (nr) {
    case 25:
        return control(c, fd, a);
    case 29: {
        /* Linux sys_ioctl takes unsigned int cmd; musl sign-extends bit-31 _IOR/_IOWR opcodes. */
        unsigned long op = (uint32_t)a[1];
        if (op == SIOCGIFCONF) {
            struct ifconf ifc;
            static_assert(sizeof(ifc) == 16);
            if (!c64_desktop_read(p, a[2], &ifc, sizeof(ifc)))
                return -EFAULT;
            uint64_t guest_buf = (uint64_t)(uintptr_t)ifc.ifc_buf;
            if (guest_buf == 0) {
                struct ifconf host_ifc = {.ifc_len = 0, .ifc_buf = nullptr};
                if (ioctl(fd, op, &host_ifc) < 0)
                    return -errno;
                ifc.ifc_len = host_ifc.ifc_len;
                return c64_copyout(p, a[2], &ifc, sizeof(ifc));
            }
            if (ifc.ifc_len < 0)
                return -EINVAL;
            size_t cap = (size_t)ifc.ifc_len;
            if (cap > (1u << 20))
                cap = 1u << 20;
            char dummy = 0;
            char *buf = cap ? malloc(cap) : &dummy;
            if (cap && !buf)
                return -ENOMEM;
            struct ifconf host_ifc = {.ifc_len = (int)cap, .ifc_buf = buf};
            int rc = ioctl(fd, op, &host_ifc);
            int err = errno;
            if (rc < 0) {
                if (cap)
                    free(buf);
                return -err;
            }
            int64_t out = 0;
            size_t copy_n = host_ifc.ifc_len > 0 ? (size_t)host_ifc.ifc_len : 0;
            if (copy_n > cap)
                copy_n = cap;
            if (copy_n > 0)
                out = c64_copyout(p, guest_buf, buf, copy_n);
            if (cap)
                free(buf);
            if (out < 0)
                return out;
            ifc.ifc_len = (int)copy_n;
            return c64_copyout(p, a[2], &ifc, sizeof(ifc));
        }
        if (op == SIOCGIFNAME || op == SIOCGIFINDEX || op == SIOCGIFFLAGS || op == SIOCGIFMTU ||
            op == SIOCGIFADDR || op == SIOCGIFDSTADDR || op == SIOCGIFBRDADDR ||
            op == SIOCGIFNETMASK || op == SIOCGIFHWADDR || op == SIOCGIFMETRIC ||
            op == SIOCGIFTXQLEN) {
            struct ifreq req;
            static_assert(sizeof(req) == 40);
            if (!c64_desktop_read(p, a[2], &req, sizeof(req)))
                return -EFAULT;
            if (ioctl(fd, op, &req) < 0)
                return -errno;
            return c64_copyout(p, a[2], &req, sizeof(req));
        }
        if (op == FIOCLEX || op == FIONCLEX) {
            pthread_mutex_lock(&p->fd_lock);
            c64_fd_slot *slot = a[0] < C64_FD_LIMIT ? &c64_fd_slots(p)[a[0]] : nullptr;
            int64_t ret = -EBADF;
            if (slot && slot->file) {
                slot->cloexec = op == FIOCLEX;
                ret = 0;
            }
            pthread_mutex_unlock(&p->fd_lock);
            return ret;
        }
#ifdef TIOCGPTPEER
        if (op == TIOCGPTPEER) {
            int flags = c64_open_flags((unsigned)a[2]);
            int peer = ioctl(fd, TIOCGPTPEER, flags | O_CLOEXEC);
            if (peer < 0)
                return -errno;
            int guest_fd = c64_desktop_install(p, peer, (a[2] & C64_O_CLOEXEC) != 0, 0);
            if (guest_fd < 0) {
                close(peer);
                return guest_fd;
            }
            return guest_fd;
        }
#endif
#ifdef FICLONE
        if (op == FICLONE) {
            int src = c64_desktop_fd(c, a[2]);
            if (src < 0)
                return -EBADF;
            return c64_host_result(ioctl(fd, FICLONE, src));
        }
#endif
#ifdef FICLONERANGE
        if (op == FICLONERANGE) {
            struct file_clone_range r = {0};
            if (!c64_desktop_read(p, a[2], &r, sizeof(r)))
                return -EFAULT;
            int src = c64_desktop_fd(c, (uint64_t)r.src_fd);
            if (src < 0)
                return -EBADF;
            r.src_fd = src;
            return c64_host_result(ioctl(fd, FICLONERANGE, &r));
        }
#endif
        if (op == TIOCSCTTY || op == TIOCNOTTY || op == TCFLSH || op == TCSBRK ||
            op == TCSBRKP || op == TCXONC || op == TIOCEXCL || op == TIOCNXCL)
            return c64_host_result(ioctl(fd, op, (unsigned long)a[2]));
        /* Generic ioctl transfer table for flat ABI-identical structs (AArch64 == RV64). */
        static const unsigned long C64_TCGETS2 = 0x802c542aUL;
        static const unsigned long C64_TCSETS2 = 0x402c542bUL;
        static const unsigned long C64_TCSETSW2 = 0x402c542cUL;
        static const unsigned long C64_TCSETSF2 = 0x402c542dUL;
        static const unsigned long C64_DMA_BUF_SYNC = 0x40086200UL;
        static const unsigned long C64_SIOCGSTAMP = 0x8906UL;
        bool write_in = op == FIONBIO || op == TCSETS || op == TCSETSW || op == TCSETSF ||
                        op == C64_TCSETS2 || op == C64_TCSETSW2 || op == C64_TCSETSF2 ||
                        op == TIOCSPGRP || op == TIOCSWINSZ || op == TIOCSPTLCK ||
                        op == TIOCPKT || op == TIOCSETD || op == TIOCMSET || op == TIOCMBIC ||
                        op == TIOCMBIS || op == TIOCSSOFTCAR || op == TIOCSTI ||
                        op == C64_DMA_BUF_SYNC
#ifdef FS_IOC_SETFLAGS
                        || op == FS_IOC_SETFLAGS
#endif
            ;
        size_t n = (op == C64_TCGETS2 || op == C64_TCSETS2 || op == C64_TCSETSW2 ||
                    op == C64_TCSETSF2) ? 44u
                 : (op == TCGETS || op == TCSETS || op == TCSETSW || op == TCSETSF) ? 36u
                 : (op == C64_SIOCGSTAMP) ? 16u
                 : (op == TIOCGWINSZ || op == TIOCSWINSZ || op == C64_DMA_BUF_SYNC ||
                    op == BLKGETSIZE64 || op == BLKGETSIZE) ? 8u
                 : (op == TIOCSTI) ? 1u
                 : 4u;
        if (op != FIONREAD && op != FIONBIO && op != TIOCGWINSZ && op != TIOCSWINSZ &&
            op != TCGETS && op != TCSETS && op != TCSETSW && op != TCSETSF &&
            op != C64_TCGETS2 && op != C64_TCSETS2 && op != C64_TCSETSW2 && op != C64_TCSETSF2 &&
            op != TIOCGPGRP && op != TIOCSPGRP && op != TIOCGPTN && op != TIOCSPTLCK &&
            op != TIOCGSID && op != TIOCOUTQ && op != TIOCPKT && op != TIOCGETD &&
            op != TIOCSETD && op != TIOCMGET && op != TIOCMSET && op != TIOCMBIC &&
            op != TIOCMBIS && op != TIOCGSOFTCAR && op != TIOCSSOFTCAR && op != TIOCSTI &&
            op != BLKGETSIZE64 && op != BLKGETSIZE && op != BLKSSZGET && op != BLKBSZGET &&
            op != BLKPBSZGET && op != BLKIOMIN && op != BLKIOOPT && op != FIGETBSZ &&
            op != RNDGETENTCNT && op != C64_SIOCGSTAMP && op != C64_DMA_BUF_SYNC
#ifdef TIOCGPKT
            && op != TIOCGPKT
#endif
#ifdef FS_IOC_GETFLAGS
            && op != FS_IOC_GETFLAGS
#endif
#ifdef FS_IOC_SETFLAGS
            && op != FS_IOC_SETFLAGS
#endif
            )
            return -ENOTTY;
        alignas(8) char buf[48];
        if (write_in && !c64_desktop_read(p, a[2], buf, n))
            return -EFAULT;
        if (ioctl(fd, op, buf) < 0)
            return -errno;
        return write_in ? 0 : c64_copyout(p, a[2], buf, n);
    }
    case 32:
        return c64_host_result(flock(fd, (int)a[1]));
    case 46:
        return c64_host_result(ftruncate(fd, (off_t)a[1]));
    case 47:
        return c64_host_result(fallocate(fd, (int)a[1], (off_t)a[2], (off_t)a[3]));
    case 50:
        return c64_host_result(fchdir(fd));
    case 52:
        return c64_host_result(fchmod(fd, (mode_t)a[1]));
    case 55:
        return c64_host_result(fchown(fd, (uid_t)a[1], (gid_t)a[2]));
    case 61: {
        if (fd >= 0 && c->files[c->count - 1]->proc_fd_dir) {
            pthread_mutex_lock(&p->fd_lock);
            int64_t ret = proc_fd_entries(p, fd, a[1], a[2]);
            pthread_mutex_unlock(&p->fd_lock);
            return ret;
        }
        size_t n = a[2] > C64_IO_LIMIT ? C64_IO_LIMIT : (size_t)a[2];
        alignas(8) uint8_t sbuf[4096];
        void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
        if (!buf)
            return -ENOMEM;
        long rc = syscall(SYS_getdents64, fd, buf, n);
        int64_t ret = c64_host_result(rc);
        if (rc > 0 && c64_copyout(p, a[1], buf, (size_t)rc))
            ret = -EFAULT;
        if (buf != (void *)sbuf)
            free(buf);
        return ret;
    }
    case 82:
        return c64_host_result(fsync(fd));
    case 83:
        return c64_host_result(fdatasync(fd));
    case 84:
        return c64_host_result(sync_file_range(fd, (off_t)a[1], (off_t)a[2], (unsigned)a[3]));
    case 213:
        return c64_host_result(readahead(fd, (off_t)a[1], (size_t)a[2]));
    case 267:
        return c64_host_result(syncfs(fd));
    case 268:
        return c64_host_result(setns(fd, (int)a[1]));
    default:
        return c64_host_result(lseek(fd, (off_t)a[1], (int)a[2]));
    }
}
#endif
