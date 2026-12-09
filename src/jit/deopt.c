#include "jit/frontend.h"

void c64_jit_project(c64_guest_context *ctx, const c64_fault_map *map, const c64_fault_state *point,
                     const uint64_t host[static 32]) {
    /* Vector emission commits dirty Q registers before a faultable scalar
       access. The canonical 16-byte images survive a signal at any SEW. */
    for (unsigned g = 0; g < 31; ++g)
        if (map->host[g])
            ctx->x[g] = host[map->host[g]];
    if (map->host[31])
        ctx->sp = host[map->host[31]];
    ctx->pc = point->guest_pc;
}

c64_report_view c64_jit_recover(c64_engine *e, const c64_jit_block *b, const c64_native_frame *f,
                                uint64_t result) {
    uint64_t index = result >> 16;
    unsigned retired = (unsigned)(result >> 8) & 255;
    if (index >= b->faults.count || f->status == C64_OK)
        return c64_boundary(e, C64_EXIT_INTERNAL, 0);
    const c64_fault_state *point = &b->faults.points[index];
    if (point->instruction != retired)
        return c64_boundary(e, C64_EXIT_INTERNAL, 0);
    e->context.pc = point->guest_pc;
    c64_report_view v = c64_boundary(e, c64_memory_exit(f->status), retired);
    v.fault = f->fault;
    return c64_instruction_exit(v, point->guest_pc, point->encoding);
}
