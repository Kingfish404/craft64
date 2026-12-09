#ifndef C64_WIRE_H
#define C64_WIRE_H
#include "craft64/engine.h"
#include <sys/types.h>

enum { C64_PACKET_MAX = 65536, C64_CONTROL_BYTES = 48, C64_IPC_TIMEOUT = 30000 };
typedef enum { C64_BOOT = 1, C64_COMPILE, C64_MAP, C64_BUFFER, C64_RUN, C64_FINALIZE } c64_channel;
typedef struct {
    c64_channel channel;
    unsigned op;
    uint64_t generation, id;
    c64_status status;
    bool reply;
} c64_control;
void c64_control_encode(const c64_control *c, size_t size, uint8_t out[static C64_CONTROL_BYTES]);
bool c64_control_decode(const uint8_t in[static C64_CONTROL_BYTES], c64_control *c, size_t *size);
bool c64_ipc_pair(int fd[2], bool stream);
bool c64_send(int fd, const c64_control *control, c64_byte_span data, int right, int timeout);
bool c64_receive(int fd, c64_control *control, uint8_t *data, size_t capacity, size_t *length, int *right,
                 int timeout);
int c64_payload_seal(c64_byte_span data);
void *c64_payload_map(int fd, size_t length);
bool c64_child_channel(int channel);
void c64_child_reap(pid_t pid, bool terminate);
bool c64_spawn_channel(const char *path, char *const argv[], int channel, pid_t *pid);

enum { C64_EVENT_BYTES = 64, C64_RUN_BYTES = C64_EVENT_BYTES + C64_CONTEXT_WIRE_SIZE };
bool c64_event_encode(c64_report_view event, const c64_guest_context *ctx, uint8_t *data);
bool c64_event_decode(c64_byte_span bytes, c64_report_view *event, c64_guest_context *ctx);
bool c64_run_encode(c64_budget budget, const c64_guest_context *ctx, uint8_t *data);
bool c64_run_decode(c64_byte_span bytes, c64_budget *budget, c64_guest_context *ctx);
size_t c64_stats_encode(const c64_jit_stats *stats, uint8_t *data);
bool c64_stats_decode(c64_byte_span bytes, c64_jit_stats *stats);
#endif
