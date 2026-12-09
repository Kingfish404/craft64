#ifndef C64_LINUX_EXTENSIONS_H
#define C64_LINUX_EXTENSIONS_H
#include "craft64/types.h"

typedef struct c64_process c64_process;
typedef struct {
    uint64_t number;
    int64_t (*call)(void *opaque, c64_process *process, const uint64_t args[6]);
    void *opaque;
} c64_syscall_extension;

/* Read-only top-level mount. Open receives a relative guest path and a
   borrowed directory descriptor (-1 for the mount root). Return an owned
   descriptor for a regular file or directory, or -1 with host errno set. */
typedef struct {
    const char *name;
    int (*open)(void *opaque, c64_process *process, int directory, const char *path, unsigned flags);
    void *opaque;
} c64_mount;
typedef struct c64_linux_extensions {
    const c64_syscall_extension *syscalls;
    size_t syscall_count;
    const c64_mount *mounts;
    size_t mount_count;
} c64_linux_extensions;

bool c64_linux_extensions_valid(const c64_linux_extensions *extensions);
#endif
