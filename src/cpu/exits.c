#include "cpu/session.h"

c64_exit_kind c64_memory_exit(c64_status status) {
    return status == C64_ERR_PERMISSION || status == C64_ERR_NOT_FOUND || status == C64_ERR_ALIGNMENT
               ? C64_EXIT_FAULT
               : C64_EXIT_INTERNAL;
}

c64_report_view c64_instruction_exit(c64_report_view exit, c64_guest_pc pc, uint32_t word) {
    exit.has_instruction = true;
    exit.origin_pc = pc;
    exit.encoding = word;
    return exit;
}

c64_report_view c64_boundary(c64_engine *e, c64_exit_kind kind, uint64_t retired) {
    if (kind == C64_EXIT_BREAKPOINT || kind == C64_EXIT_EXCEPTION || kind == C64_EXIT_FAULT || kind == C64_EXIT_SYSCALL)
        c64_clear_monitor(e);
    return (c64_report_view){
        .pc = e->context.pc, .kind = kind, .instructions = retired, .process_status = e->exit_code};
}
