#include "isa/aarch64/exec/exec.h"
#include "compile/frontend/aarch64/lift.h"
#include "core/base/endian.h"
#include "runtime/interpreter/interpreter.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
	c64_guest_pc pc;
	uint64_t generation;
	uint32_t word;
	c64_translation translation;
	alignas(c64_ir_op) uint8_t storage[24 * (sizeof(c64_ir_op) + sizeof(uint32_t)) + 64];
} c64_cached_instruction;

struct c64_interp_cache {
	c64_cached_instruction slots[16];
};

void c64_interp_cache_destroy(struct c64_interp_cache *cache) {
	free(cache);
}

void c64_interp_cache_reset(struct c64_interp_cache *cache) {
	if (cache)
		memset(cache, 0, sizeof(*cache));
}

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

c64_exit_kind c64_execute_helper_fast(c64_engine *e, const c64_helper *helper, c64_fault *fault) {
	c64_exit_kind kind = c64_helper_execute_verified(&e->exec, helper, fault);
	if (kind == C64_EXIT_BLOCK)
		e->context.pc.value += 4;
	return kind;
}

c64_report_view c64_execute_helper(c64_engine *e, const c64_helper *helper) {
	c64_guest_pc pc = e->context.pc;
	c64_fault fault = {0};
	c64_exit_kind kind = c64_helper_execute_verified(&e->exec, helper, &fault);
	if (kind == C64_EXIT_BLOCK)
		e->context.pc.value += 4;
	c64_report_view exit =
		c64_boundary(e, kind, (kind == C64_EXIT_BLOCK || kind == C64_EXIT_BRANCH) ? 1u : 0u);
	exit.fault = fault;
	return c64_instruction_exit(exit, pc, helper->word);
}

void c64_interp_set_fp_caps(bool rvv, bool zvfh) {
	c64_fp_set_caps(rvv, zvfh);
}

void c64_interp_crypto(c64_engine *e, uint32_t word, c64_helper_id id) {
	c64_helper h = {
		.id = id,
		.word = word,
		.rd = (uint8_t)(word & 31u),
		.rn = (uint8_t)((word >> 5) & 31u),
		.rm = (uint8_t)((word >> 16) & 31u),
	};
	(void)c64_crypto(&e->exec, &h, nullptr);
}

c64_report_view c64_interp_step(c64_engine *e) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	c64_guest_pc pc = e->context.pc;
	if (e->vm->wall_clock && e->vm->libc_thunk_count > 0) {
		bool is_ifunc = false;
		const c64_thunk_hooks *th = __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE);
		uint16_t tk = c64_thunk_lookup(th, e->vm, pc.value, &is_ifunc);
		bool host = tk >= C64_THUNK_HOST_BASE;
		bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
					(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
		bool math_ok = math && th && th->native_libc && e->context.fpcr == 0 && !c64_vm_strict_fp(e->vm);
		if (!is_ifunc && (host || math_ok)) {
			c64_native_frame nf = {
				.ctx = &e->context,
				.vm = e->vm,
				.bias = e->vm->direct.bias,
				.reservation = &e->reservation,
			};
			const uint64_t *x = e->context.x;
			uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
								: th->native_libc(&nf, x[0], x[1], x[2], tk);
			if (hit) {
				if (host || tk < C64_LIBM_FIRST)
					c64_vm_mutated(e->vm);
				e->context.pc.value = e->context.x[30];
				return c64_boundary(e, C64_EXIT_BRANCH, 1u);
			}
		}
	}
	c64_fault fault = {0};
	uint32_t word;
	if (c64_vm_fetch(e->vm, pc.value, &word, &fault) != C64_OK) {
		c64_report_view exit = c64_boundary(e, C64_EXIT_FAULT, 0);
		exit.fault = fault;
		return exit;
	}
	if (!e->interp_cache) {
		e->interp_cache = aligned_alloc(alignof(struct c64_interp_cache),
										sizeof(struct c64_interp_cache));
		if (!e->interp_cache)
			return c64_boundary(e, C64_EXIT_INTERNAL, 0);
		*e->interp_cache = (struct c64_interp_cache){0};
	}
	c64_cached_instruction *slot = &e->interp_cache->slots[(pc.value >> 2) % 16];
	uint64_t generation = c64_vm_page_generation(e->vm, pc.value);
	if (slot->generation != generation || slot->pc.value != pc.value || slot->word != word) {
		c64_arena arena = {.base = slot->storage, .capacity = sizeof(slot->storage)};
		slot->generation = 0;
		c64_status st = c64_lift_word(pc, word, &e->profile, &arena, &slot->translation);
		if (st != C64_OK) {
			c64_exit_kind kind = st == C64_ERR_FORMAT        ? C64_EXIT_EXCEPTION
								: st == C64_ERR_UNSUPPORTED ? C64_EXIT_UNSUPPORTED
															: C64_EXIT_INTERNAL;
			return c64_instruction_exit(c64_boundary(e, kind, 0), pc, word);
		}
		slot->generation = generation;
		slot->pc = pc;
		slot->word = word;
	}
	if (!slot->translation.is_helper)
		return c64_interpret_verified(e, &slot->translation.ir, nullptr, (c64_budget){0});
	return c64_execute_helper(e, &slot->translation.helper);
}
