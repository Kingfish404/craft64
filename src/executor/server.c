#include "executor/executor.h"

int c64_executor_serve(int fd, uint64_t generation, c64_engine *e) {
    uint8_t request[C64_PACKET_MAX], reply[C64_PACKET_MAX];
    c64_vm *stage = nullptr;
    uint64_t id = 1;
    int result = 125;
    for (;;) {
        c64_control c;
        size_t n, size = 0;
        if (!c64_receive(fd, &c, request, sizeof(request), &n, nullptr, -1) || c.generation != generation ||
            c.reply || id == UINT64_MAX || c.id != ++id)
            break;
        c64_byte_span req = {request, n};
        bool valid = true;
        if (c.channel == C64_MAP)
            valid = c64_serve_map(e, &stage, c.op, req, &c.status);
        else if (c.channel == C64_BUFFER)
            valid = c64_serve_buffer(e->vm, stage, c.op, req, reply, &size, &c.status);
        else if (stage || c.op != 1)
            break;
        else if (c.channel == C64_RUN) {
            c64_budget budget;
            if (!c64_run_decode(req, &budget, &e->context))
                break;
            c64_report_view v = c64_engine_run(e, budget);
            valid = c64_event_encode(v, &e->context, reply);
            size = C64_RUN_BYTES;
        } else if (c.channel == C64_FINALIZE && !n) {
            c64_jit_stats stats = c64_engine_jit_stats(e);
            size = c64_stats_encode(&stats, reply);
        } else
            break;
        c.reply = true;
        if (!valid || !c64_send(fd, &c, (c64_byte_span){reply, size}, -1, C64_IPC_TIMEOUT))
            break;
        if (c.channel == C64_FINALIZE) {
            result = 0;
            break;
        }
    }
    c64_vm_destroy(stage);
    return result;
}
