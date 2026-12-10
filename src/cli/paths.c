#define _POSIX_C_SOURCE 200809L
#include "cli/options.h"
#include "base/format.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool private_directory(const struct stat *st) {
    return S_ISDIR(st->st_mode) && st->st_uid == geteuid() && (st->st_mode & 0777) == 0700;
}

static bool writable_directory(const char *path) {
    return faccessat(AT_FDCWD, path, W_OK | X_OK, AT_EACCESS) == 0;
}

/* The launch configuration records a candidate only. The storage owner must
   revalidate the directory it actually opens, including after creation. */
static bool cache_candidate(c64_cli_options *options, const char *parent, const char *leaf) {
    if (!c64_format(options->default_cache, sizeof(options->default_cache), "%s/%s", parent, leaf))
        return false;
    struct stat st;
    if (lstat(options->default_cache, &st) == 0)
        return private_directory(&st) && writable_directory(options->default_cache);
    return errno == ENOENT && writable_directory(parent);
}

void c64_cli_default_cache(c64_cli_options *options, const char *runtime) {
    struct stat st;
    if (runtime != nullptr && runtime[0] == '/' && lstat(runtime, &st) == 0 &&
        private_directory(&st) && cache_candidate(options, runtime, "craft64-cache")) {
        options->run.cache_directory = options->default_cache;
        return;
    }

    char leaf[64];
    if (c64_format(leaf, sizeof(leaf), "craft64-cache-%" PRIuMAX, (uintmax_t)geteuid()) &&
        cache_candidate(options, "/tmp", leaf)) {
        options->run.cache_directory = options->default_cache;
        return;
    }
    options->run.cache_mode = C64_CACHE_OFF;
    options->run.cache_directory = nullptr;
}

bool c64_cli_default_worker(c64_cli_options *options, const char *launcher) {
    char *path = options->default_worker;
    const size_t capacity = sizeof(options->default_worker);
    static const char worker[] = "craft64-compiler-worker";
    /* Linux gives the executable path even when the launcher was found on PATH. */
    const ssize_t count = readlink("/proc/self/exe", path, capacity);
    if (count > 0 && (size_t)count < capacity) {
        path[count] = '\0';
    } else {
        if (launcher == nullptr || strlen(launcher) >= capacity) return false;
        strcpy(path, launcher);
    }
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) return false;
    const size_t prefix = (size_t)(slash - path) + 1;
    if (sizeof(worker) > capacity - prefix) return false;
    memcpy(path + prefix, worker, sizeof(worker));
    options->run.compiler_worker = path;
    return true;
}

static bool has_aarch64_loader(const char *root) {
    char probe[4096];
    const char *sep = strcmp(root, "/") == 0 ? "" : "/";
    if (!c64_format(probe, sizeof(probe), "%s%slib/ld-linux-aarch64.so.1", root, sep))
        return false;
    struct stat st;
    return stat(probe, &st) == 0 && S_ISREG(st.st_mode) && access(probe, R_OK) == 0;
}

static bool try_rootfs(c64_cli_options *options, const char *candidate) {
    if (!has_aarch64_loader(candidate))
        return false;
    if (!c64_format(options->default_rootfs, sizeof(options->default_rootfs), "%s", candidate))
        return false;
    options->image.rootfs = options->default_rootfs;
    return true;
}

bool c64_cli_default_rootfs(c64_cli_options *options, const char *launcher) {
    char exe[4096];
    const ssize_t count = readlink("/proc/self/exe", exe, sizeof(exe));
    if (count > 0 && (size_t)count < sizeof(exe)) {
        exe[count] = '\0';
    } else if (launcher != nullptr && strlen(launcher) < sizeof(exe)) {
        strcpy(exe, launcher);
    } else {
        exe[0] = '\0';
    }
    char *slash = strrchr(exe, '/');
    if (slash != nullptr) {
        *slash = '\0';
        static const char *const relative[] = {"../share/craft64/rootfs", "../rootfs"};
        for (size_t i = 0; i < sizeof(relative) / sizeof(relative[0]); ++i) {
            char candidate[4096];
            if (c64_format(candidate, sizeof(candidate), "%s/%s", exe[0] ? exe : "/", relative[i]) &&
                try_rootfs(options, candidate))
                return true;
        }
    }
    const char *xdg_data = getenv("XDG_DATA_HOME");
    if (xdg_data != nullptr && xdg_data[0] == '/') {
        char candidate[4096];
        if (c64_format(candidate, sizeof(candidate), "%s/craft64/rootfs", xdg_data) &&
            try_rootfs(options, candidate))
            return true;
    }
    const char *home = getenv("HOME");
    if (home != nullptr && home[0] == '/') {
        static const char *const user_paths[] = {".local/share/craft64/rootfs",
                                                 "Applications/desktop-rootfs"};
        for (size_t i = 0; i < sizeof(user_paths) / sizeof(user_paths[0]); ++i) {
            char candidate[4096];
            if (c64_format(candidate, sizeof(candidate), "%s/%s", home, user_paths[i]) &&
                try_rootfs(options, candidate))
                return true;
        }
    }
    static const char *const standard[] = {
        "/usr/share/craft64/rootfs",
        "/usr/local/share/craft64/rootfs",
        "/usr/aarch64-linux-gnu",
        "/"
    };
    for (size_t i = 0; i < sizeof(standard) / sizeof(standard[0]); ++i) {
        if (try_rootfs(options, standard[i]))
            return true;
    }
    return false;
}
