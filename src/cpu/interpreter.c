#include "cpu/session.h"
#include "base/endian.h"

static c64_report_view execute(c64_engine *e, const c64_ir *u, uint64_t *values, uint64_t limit) {
    c64_guest_context *c = &e->context;
    c64_fault fault = {0};
    for (uint32_t i = 0; i < u->count; ++i) {
        const c64_ir_op *p = &u->ops[i];
        if (p->origin >= limit)
            break;
        c->pc = u->origins[p->origin].pc;
        uint64_t a = p->a ? values[p->a - 1] : 0, b = p->b ? values[p->b - 1] : 0;
        uint64_t result = 0;
        switch (p->tag) {
        case C64_IR_IMPORT: result = *c64_base_reg(c, p->reg); break;
        case C64_IR_WRITE: *c64_base_reg(c, p->reg) = a; break;
        case C64_IR_FLAGS:
        case C64_IR_COND_FLAGS:
            if (p->tag == C64_IR_FLAGS || c64_condition_holds(p->condition, c->nzcv))
                c->nzcv = c64_ir_flags(a, b, values[p->c - 1], p->type, p->mode != 0);
            else
                c->nzcv = (uint32_t)p->fallback << 28;
            break;
        case C64_IR_LOGIC_FLAGS: c->nzcv = c64_ir_flags(a, 0, a, p->type, false); break;
        case C64_IR_LOAD:
        case C64_IR_STORE: {
            uint8_t bytes[8] = {0};
            c64_status st = C64_OK;
            if (p->alignment > 1)
                st = c64_vm_probe(e->vm, a, p->size, p->access, p->alignment, &fault);
            if (st == C64_OK && p->tag == C64_IR_LOAD) {
                st = c64_vm_read(e->vm, a, bytes, p->size, &fault);
                result = c64_load_le64(bytes);
            } else if (st == C64_OK) {
                c64_store_le64(bytes, b);
                st = c64_vm_write(e->vm, a, bytes, p->size, &fault);
            }
            if (st != C64_OK) {
                c64_report_view exit = c64_boundary(e, c64_memory_exit(st), p->origin);
                exit.fault = fault;
                return c64_instruction_exit(exit, c->pc, u->origins[p->origin].word);
            }
            break;
        }
        default: result = c64_ir_evaluate(p, a, b, c->nzcv); break;
        }
        if (p->dst)
            values[p->dst - 1] = p->type == C64_I32 ? (uint32_t)result : result;
    }
    if (limit < u->instructions) {
        c->pc = u->origins[limit].pc;
        return c64_boundary(e, C64_EXIT_LIMIT, limit);
    }
    const c64_terminator *t = &u->term;
    c64_exit_kind kind = C64_EXIT_BRANCH;
    c->pc = t->next;
    switch (t->tag) {
    case C64_FALLTHROUGH: kind = C64_EXIT_BLOCK; break;
    case C64_DIRECT: c->pc = t->target; break;
    case C64_INDIRECT: c->pc.value = values[t->value - 1]; break;
    case C64_COMPARE_ZERO:
        if ((values[t->value - 1] != 0) == t->nonzero)
            c->pc = t->target;
        else
            kind = C64_EXIT_BLOCK;
        break;
    case C64_CONDITIONAL:
        if (c64_condition_holds(t->condition, c->nzcv))
            c->pc = t->target;
        else
            kind = C64_EXIT_BLOCK;
        break;
    case C64_SYSCALL: kind = C64_EXIT_SYSCALL; break;
    }
    c64_report_view exit = c64_boundary(e, kind, u->instructions);
    exit.svc_immediate = t->svc;
    return c64_instruction_exit(exit, u->origins[t->origin].pc, u->origins[t->origin].word);
}

c64_report_view c64_interpret_verified(c64_engine *e, const c64_ir *u, c64_arena *scratch,
                                       c64_budget budget) {
    if (u->vector_prefix || e->context.pc.value != u->entry.value)
        return c64_boundary(e, C64_EXIT_INTERNAL, 0);
    if (budget.present && !budget.instructions)
        return c64_boundary(e, C64_EXIT_LIMIT, 0);
    uint64_t local[64], *values = local;
    size_t mark = scratch ? scratch->used : 0;
    if (u->values > 64) {
        values = c64_arena_alloc(scratch, u->values, sizeof(*values), alignof(uint64_t));
        if (!values)
            return c64_boundary(e, C64_EXIT_INTERNAL, 0);
    }
    c64_report_view exit = execute(e, u, values, budget.present ? budget.instructions : UINT64_MAX);
    if (scratch)
        scratch->used = mark;
    return exit;
}

c64_report_view c64_interpret(c64_engine *e, const c64_ir *u, c64_arena *scratch, c64_budget budget) {
    if (c64_ir_verify(u) != C64_VERIFY_OK)
        return c64_boundary(e, C64_EXIT_INTERNAL, 0);
    return c64_interpret_verified(e, u, scratch, budget);
}
