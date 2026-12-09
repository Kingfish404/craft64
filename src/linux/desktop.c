#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
#ifdef __linux__
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool c64_desktop_crash_trace(void) {
    const char *path = getenv("CRAFT64_CRASH_LOG");
    const char *trace = getenv("CRAFT64_TRACE_CRASH");
    return (path && path[0]) || (trace && trace[0] && trace[0] != '0');
}

void c64_desktop_crash_log(const char *format, ...) {
    const char *path = getenv("CRAFT64_CRASH_LOG");
    char line[4096];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length <= 0)
        return;
    size_t bytes = (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1;

    bool stderr_fallback = !path || !path[0];
    int fd = stderr_fallback ? STDERR_FILENO : open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        fd = STDERR_FILENO;
        stderr_fallback = true;
    }
    ssize_t written = write(fd, line, bytes);
    (void)written;
    if (!stderr_fallback)
        close(fd);
}

static bool directory_has_library(const char *directory, size_t length, const char *name) {
    char candidate[C64_PATH_LIMIT];
    int n = snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length, directory, name);
    if (n < 0 || (size_t)n >= sizeof(candidate))
        return false;
    struct stat info;
    return stat(candidate, &info) == 0 && S_ISREG(info.st_mode);
}

static bool library_available(c64_process *p, const char *path, const char *name) {
    static const char *const rootfs_dirs[] = {
        "lib/aarch64-linux-gnu", "usr/lib/aarch64-linux-gnu", "lib", "usr/lib",
        "usr/local/lib/aarch64-linux-gnu", "usr/local/lib",
    };
    struct stat info;
    if (stat(path, &info) == 0 && S_ISREG(info.st_mode))
        return true;

    if (p && p->rootfs_path) {
        char candidate[C64_PATH_LIMIT];
        int n = snprintf(candidate, sizeof(candidate), "%s%s", p->rootfs_path, path);
        if (n >= 0 && (size_t)n < sizeof(candidate) && stat(candidate, &info) == 0 &&
            S_ISREG(info.st_mode))
            return true;
        for (size_t i = 0; i < sizeof(rootfs_dirs) / sizeof(rootfs_dirs[0]); ++i) {
            n = snprintf(candidate, sizeof(candidate), "%s/%s", p->rootfs_path, rootfs_dirs[i]);
            if (n >= 0 && (size_t)n < sizeof(candidate) &&
                directory_has_library(candidate, (size_t)n, name))
                return true;
        }
    }

    const char *library_path = getenv("LD_LIBRARY_PATH");
    while (library_path && *library_path) {
        const char *end = strchr(library_path, ':');
        size_t length = end ? (size_t)(end - library_path) : strlen(library_path);
        if (length && directory_has_library(library_path, length, name))
            return true;
        if (!end)
            break;
        library_path = end + 1;
    }

    if (p && p->exe_path) {
        const char *slash = strrchr(p->exe_path, '/');
        size_t length = slash ? (size_t)(slash - p->exe_path) : 0;
        if (length && directory_has_library(p->exe_path, length, name))
            return true;
        if (length) {
            char directory[C64_PATH_LIMIT];
            int n = snprintf(directory, sizeof(directory), "%.*s/lib", (int)length, p->exe_path);
            if (n >= 0 && (size_t)n < sizeof(directory) &&
                directory_has_library(directory, (size_t)n, name))
                return true;
        }
    }
    return false;
}

void c64_desktop_missing_library(c64_process *p, const char *path, int error) {
    int saved_errno = errno;
    const char *trace = getenv("CRAFT64_TRACE_MISSING_LIBS");
    if (!trace || !trace[0] || trace[0] == '0' || error != ENOENT || !path) {
        errno = saved_errno;
        return;
    }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const char *suffix = strstr(name, ".so");
    if (strncmp(name, "lib", 3) != 0 || !suffix ||
        (suffix[3] && suffix[3] != '.')) {
        errno = saved_errno;
        return;
    }
    if (library_available(p, path, name)) {
        errno = saved_errno;
        return;
    }
    c64_thread *thread = c64_current_thread;
    c64_desktop_crash_log(
        "craft64-loader: pid=%d tid=%d missing_shared_object path=%s exe=%s\n",
        (int)getpid(), thread ? thread->tid : 0, path,
        p && p->exe_path ? p->exe_path : "?");
    errno = saved_errno;
}

/* File-table users and open-file references are protected by fd_lock. */
c64_fd_table *c64_fd_table_copy(c64_fd_table *source) {
    c64_fd_table *copy = malloc(sizeof(*copy));
    if (copy) {
        *copy = *source;
        copy->users = 1;
        for (unsigned i = 0; i < C64_FD_LIMIT; ++i)
            if (copy->slots[i].file)
                __atomic_add_fetch(&copy->slots[i].file->refs, 1, __ATOMIC_RELAXED);
    }
    return copy;
}

void c64_fd_table_release(c64_process *p, c64_fd_table *table) {
    if (--table->users)
        return;
    for (unsigned i = 0; i < C64_FD_LIMIT; ++i) {
        if (table->slots[i].file)
            c64_file_release(p, table->slots[i].file);
        table->slots[i] = (c64_fd_slot){0};
    }
    if (table != &p->fd_table)
        free(table);
}

int c64_desktop_errno(int err) {
    return err > 0 && err < 256 ? err : C64_EIO;
}

int64_t c64_host_result(long result) {
    return result == -1 ? -c64_desktop_errno(errno) : result;
}

bool c64_desktop_read(c64_process *p, uint64_t address, void *out, size_t size) {
    c64_status st = c64_vm_read(p->vm, address, out, size, nullptr);
    if (st == C64_ERR_NOT_FOUND && p->desktop && p->sparse_count &&
        c64_sparse_materialize_range(p, address, size, C64_ACCESS_READ))
        st = c64_vm_read(p->vm, address, out, size, nullptr);
    return st == C64_OK;
}

int c64_desktop_fd(c64_desktop_call *call, uint64_t guest) {
    pthread_mutex_lock(&call->p->fd_lock);
    c64_file *file = c64_fd_get(call->p, guest);
    int host = -1;
    if (file && file->host >= 0 && call->count < C64_FD_LIMIT) {
        host = file->host;
        __atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
        if (!call->count && c64_current_thread && c64_current_thread->process == call->p)
            __atomic_store_n(&c64_current_thread->active_call, call, __ATOMIC_RELEASE);
        call->files[call->count++] = file;
    }
    pthread_mutex_unlock(&call->p->fd_lock);
    return host;
}

static pthread_once_t proc_fd_once = PTHREAD_ONCE_INIT;
static struct stat proc_fd_stat;
static bool proc_fd_stat_ok;

static void init_proc_fd_stat(void) {
    proc_fd_stat_ok = stat("/proc/self/fd", &proc_fd_stat) == 0;
}

int c64_desktop_install_locked(c64_process *p, int fd, bool cloexec, unsigned minimum) {
    if (fd < 0)
        return -c64_desktop_errno(errno);
    c64_file *file = calloc(1, sizeof(*file));
    int result = -ENOMEM;
    if (file) {
        struct stat st;
        file->kind =
            fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) ? C64_REGULAR : C64_HOST_FD;
        if (file->kind == C64_REGULAR && S_ISDIR(st.st_mode)) {
            pthread_once(&proc_fd_once, init_proc_fd_stat);
            file->proc_fd_dir =
                proc_fd_stat_ok && proc_fd_stat.st_dev == st.st_dev && proc_fd_stat.st_ino == st.st_ino;
        }
        file->host = fd;
        file->flags = c64_guest_flags(fcntl(fd, F_GETFL));
        result = c64_fd_install(p, file, minimum, cloexec);
    }
    if (result < 0) {
        free(file);
        close(fd);
    }
    return result;
}

int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum) {
    if (fd < 0)
        return -c64_desktop_errno(errno);
    pthread_mutex_lock(&p->fd_lock);
    int slot = c64_desktop_install_locked(p, fd, cloexec, minimum);
    pthread_mutex_unlock(&p->fd_lock);
    return slot;
}

int64_t c64_desktop_syscall(c64_process *p, uint64_t number, const uint64_t a[6], bool *handled) {
    c64_desktop_call call;
    call.p = p;
    call.count = 0;
    call.scratch_fd = -1;
    static c64_desktop_handler *const handlers[] = {c64_desktop_task, c64_desktop_signal, c64_desktop_vfs,
                                                    c64_desktop_ipc, c64_desktop_shm, c64_desktop_exec};
    c64_thread *t = c64_current_thread;
    int64_t result = 0;
    for (unsigned i = 0; i < sizeof(handlers) / sizeof(*handlers); ++i) {
        *handled = true;
        result = handlers[i](&call, number, a, handled);
        if (*handled)
            break;
    }
    if (call.count) {
        if (t && t->process == p)
            __atomic_store_n(&t->active_call, nullptr, __ATOMIC_RELEASE);
        while (call.count)
            c64_file_release(p, call.files[--call.count]);
    }
    if (call.scratch_fd >= 0)
        close(call.scratch_fd);
    return result;
}
#else
int c64_desktop_install(c64_process *p, int fd, bool cloexec, unsigned minimum) {
    (void)p;
    (void)fd;
    (void)cloexec;
    (void)minimum;
    return -C64_ENOSYS;
}
int64_t c64_desktop_syscall(c64_process *p, uint64_t nr, const uint64_t a[6], bool *handled) {
    (void)p;
    (void)nr;
    (void)a;
    *handled = true;
    return -C64_ENOSYS;
}
c64_report_view c64_desktop_run(c64_process *p, c64_budget budget) {
    (void)p;
    (void)budget;
    return (c64_report_view){.kind = C64_EXIT_INTERNAL};
}
#endif
