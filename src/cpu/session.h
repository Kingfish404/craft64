#ifndef C64_SESSION_H
#define C64_SESSION_H
#include "aarch64/lift.h"
#include "vm/vm.h"

typedef struct {
    c64_guest_pc pc;
    uint64_t generation;
    uint32_t word;
    c64_translation translation;
    alignas(c64_ir_op) uint8_t storage[24 * (sizeof(c64_ir_op) + sizeof(uint32_t)) + 64];
} c64_cached_instruction;

struct c64_engine {
    c64_guest_context context;
    c64_vm *vm;
    struct c64_jit *jit;
    c64_guest_profile profile;
    c64_reservation reservation;
    unsigned zva_bytes;
    uint64_t virtual_counter;
    bool exited;
    bool shared_vm;
    bool wall_clock_counter;
    uint8_t exit_code;
    bool (*fast_syscall)(void *opaque, c64_engine *e, uint16_t svc);
    void *fast_syscall_opaque;
    bool fast_syscall_yield;
    bool dit;
    uint16_t sve_p[16];
    uint16_t sve_ffr;
    c64_cached_instruction cache[16];
};
c64_status c64_engine_create_thread(c64_engine *parent, c64_engine **out);
c64_status c64_engine_create_thread_with_jit(c64_engine *parent, struct c64_jit *pooled,
                                             c64_engine **out);
/* A per-thread request, raised from a signal handler, to end the current
   budgeted run at the next instruction boundary the run loop observes. */
bool c64_interrupt_pending(void);
void c64_interrupt_clear(void);
c64_report_view c64_execute_helper(c64_engine *e, const c64_helper *helper);
c64_report_view c64_interp_step(c64_engine *e);
void c64_clear_monitor(c64_engine *engine);
c64_exit_kind c64_memory_exit(c64_status status);
c64_report_view c64_boundary(c64_engine *engine, c64_exit_kind kind, uint64_t retired);
c64_report_view c64_instruction_exit(c64_report_view exit, c64_guest_pc pc, uint32_t word);
c64_report_view c64_interpret(c64_engine *engine, const c64_ir *unit, c64_arena *scratch,
                              c64_budget budget);
c64_report_view c64_interpret_verified(c64_engine *engine, const c64_ir *unit, c64_arena *scratch,
                                       c64_budget budget);
#endif
