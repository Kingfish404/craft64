#ifndef C64_LOADER_H
#define C64_LOADER_H

#include "craft64/engine.h"
#include "craft64/thunk.h"

typedef struct c64_loader c64_loader;

typedef struct {
    const char *rootfs;
    size_t argc;
    char *const *argv;               /* argv[0] is the guest program path. */
    char *const *envp;               /* Null or a null-terminated vector. */
    /* Optional explicit byte vectors. program selects the host ELF separately
       from guest argv[0]. Byte vectors replace their C string counterparts.
       When use_program_fd is true, program_fd provides an already-opened host
       descriptor for the main ELF (such as Linux binfmt_misc AT_EXECFD). */
    const char *program;
    bool use_program_fd;
    int program_fd;
    const c64_byte_span *argument_bytes;
    const c64_byte_span *environment_bytes;
    size_t environment_count;
    /* Optional immutable registrations. The caller retains both tables, their
       entries, strings and callback state until the last loader run finishes. */
    const c64_thunk_table *thunks;
    const struct c64_linux_extensions *linux_extensions;
} c64_image_config;

/* Prepare borrows the configuration for the duration of the call. On failure
   the output handle is null. The prepared image owns its initial memory. */
[[nodiscard]] c64_status c64_loader_prepare(const c64_image_config *image,
                                             const c64_run_config *run, c64_loader **out);
/* Each run starts a fresh task and returns an independently owned report. */
[[nodiscard]] c64_status c64_loader_run(const c64_loader *loader, c64_run_report **out);
/* Image metadata is borrowed until destroy. PC candidates are sorted and unique.
   Executable ranges cover the initially executable pages of each load segment. */
const c64_guest_range *c64_loader_executable_ranges(const c64_loader *loader, size_t *count);
const uint64_t *c64_loader_functions(const c64_loader *loader, size_t *count);
const c64_digest *c64_loader_identity(const c64_loader *loader);
void c64_loader_destroy(c64_loader *loader);

#endif
