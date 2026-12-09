#ifndef C64_EXECUTOR_H
#define C64_EXECUTOR_H
#include "ipc/wire.h"
#include "compiler/storage.h"

typedef struct c64_remote {
    int fd, timeout;
    pid_t pid;
    uint64_t generation, id;
    bool poisoned, finalized;
} c64_remote;
enum { C64_MAP_NEW = 1, C64_MAP_PROTECT, C64_MAP_REMOVE, C64_MAP_STAGE, C64_MAP_COMMIT, C64_MAP_ABORT };
enum { C64_BUF_READ = 1, C64_BUF_WRITE, C64_BUF_PROBE, C64_BUF_STAGE, C64_BUF_FETCH };
enum { C64_BUF_HEADER = 24, C64_BUF_CHUNK = C64_PACKET_MAX - C64_BUF_HEADER, C64_MAP_BYTES = 32 };

c64_status c64_executor_start(c64_remote *r, c64_engine *e, const c64_run_config *cfg,
                              const c64_digest *image, const c64_bundle *bundle);
int c64_executor_serve(int fd, uint64_t generation, c64_engine *e);
void c64_remote_close(c64_remote *r);
c64_status c64_remote_poison(c64_remote *r);
c64_status c64_exchange(c64_remote *r, c64_channel channel, unsigned op, c64_byte_span request,
                        uint8_t *reply, size_t capacity, size_t *length);
c64_report_view c64_remote_run(c64_remote *r, c64_engine *e, c64_budget budget);
c64_status c64_remote_finalize(c64_remote *r, c64_jit_stats *stats);
c64_status c64_remote_map(c64_remote *r, unsigned op, c64_guest_range range, unsigned perms,
                          uint64_t epoch);
c64_status c64_remote_buffer(c64_remote *r, unsigned op, uint64_t addr, void *data, size_t size,
                             c64_access access, unsigned alignment, c64_fault *fault);
bool c64_serve_map(c64_engine *e, c64_vm **stage, unsigned op, c64_byte_span request, c64_status *st);
bool c64_serve_buffer(c64_vm *vm, c64_vm *stage, unsigned op, c64_byte_span request, uint8_t *reply,
                      size_t *n, c64_status *st);
c64_status c64_exec_map(c64_vm *vm, c64_guest_range range, unsigned perm);
c64_status c64_exec_protect(c64_vm *vm, c64_guest_range range, unsigned perm);
c64_status c64_exec_unmap(c64_vm *vm, c64_guest_range range);
c64_status c64_exec_install(c64_vm *vm, c64_vm *staged, bool replace);
c64_status c64_exec_read(c64_vm *vm, uint64_t address, void *data, size_t size, c64_fault *fault);
c64_status c64_exec_write(c64_vm *vm, uint64_t address, const void *data, size_t size, c64_fault *fault);
c64_status c64_exec_probe(c64_vm *vm, uint64_t address, size_t size, c64_access access, unsigned alignment,
                          c64_fault *fault);
bool c64_exec_boot(int fd, uint64_t generation);
bool c64_supervise(const char *path, char *const argv[], uint64_t generation, int *status);
#endif
