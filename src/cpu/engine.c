#include "jit/frontend.h"
#include "loader/host_thunk.h"
#include <string.h>

c64_run_config c64_run_config_default(void) {
	return (c64_run_config){
		.engine = C64_ENGINE_AUTO, .compiler = C64_COMPILER_LOCAL,
		.executor = C64_EXECUTOR_LOCAL, .pretranslate = C64_PRETRANSLATE_ENTRY,
		.cache_mode = C64_CACHE_DEFAULT, .cache_bytes = UINT64_C(268435456), .loader_repeat = 1
	};
}

uint32_t c64_worker_count(c64_pretranslate_mode mode, uint32_t available) {
	if (available == 0) return 1;
	if (mode == C64_PRETRANSLATE_AOT) return available < 8 ? available : 8;
	if (available <= 3) return 1;
	return available < 6 ? available - 2 : 4;
}

c64_status c64_run_config_validate(const c64_run_config *config) {
	if (config == nullptr || (unsigned)config->va_mode > C64_VA_PORTABLE ||
		(unsigned)config->engine > C64_ENGINE_JIT ||
		(unsigned)config->compiler > C64_COMPILER_PROCESS ||
		(unsigned)config->executor > C64_EXECUTOR_PROCESS ||
		(unsigned)config->pretranslate > C64_PRETRANSLATE_AOT ||
		(unsigned)config->cache_mode > C64_CACHE_DIRECTORY || config->compiler_workers > 64 ||
		config->loader_repeat == 0)
		return C64_ERR_ARGUMENT;
	if (config->compiler_worker != nullptr &&
		(config->compiler != C64_COMPILER_PROCESS || *config->compiler_worker == '\0'))
		return C64_ERR_ARGUMENT;
	if (config->cache_mode == C64_CACHE_DIRECTORY &&
		(config->cache_directory == nullptr || *config->cache_directory == '\0'))
		return C64_ERR_ARGUMENT;
	return C64_OK;
}

c64_status c64_engine_configure(c64_engine *e, const c64_run_config *config) {
	return c64_jit_enable(e, config, nullptr);
}

c64_report_view c64_engine_step(c64_engine *e) {
	if (e && e->jit && !e->exited)
		return c64_jit_dispatch(e, 1, false);
	return c64_interp_step(e);
}

c64_report_view c64_interp_step(c64_engine *e) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	c64_guest_pc pc = e->context.pc;
	if (e->vm->wall_clock && e->vm->libc_thunk_count > 0) {
		bool is_ifunc = false;
		uint16_t tk = c64_vm_lookup_libc_thunk(e->vm, pc.value, &is_ifunc);
		if (tk >= C64_THUNK_HOST_BASE && !is_ifunc) {
			c64_native_frame nf = {
				.ctx = &e->context,
				.vm = e->vm,
				.bias = e->vm->direct.bias,
			};
			if (c64_host_thunk_dispatch(&nf, tk)) {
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
	c64_cached_instruction *slot = &e->cache[(pc.value >> 2) % 16];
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

c64_report_view c64_execute_helper(c64_engine *e, const c64_helper *helper) {
	c64_guest_pc pc = e->context.pc;
	c64_fault fault = {0};
	c64_exit_kind kind = c64_helper_execute_verified(e, helper, &fault);
	if (kind == C64_EXIT_BLOCK)
		e->context.pc.value += 4;
	c64_report_view exit =
		c64_boundary(e, kind, (kind == C64_EXIT_BLOCK || kind == C64_EXIT_BRANCH) ? 1u : 0u);
	exit.fault = fault;
	return c64_instruction_exit(exit, pc, helper->word);
}

c64_report_view c64_engine_run(c64_engine *e, c64_budget budget) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	uint64_t retired = 0;
	while (!budget.present || retired < budget.instructions) {
		/* A budgeted run is a scheduling slice of a guest thread. */
		if (budget.present && c64_interrupt_pending())
			break;
		uint64_t remaining = budget.present ? budget.instructions - retired : UINT64_MAX;
		c64_report_view exit =
			e->jit && !e->exited ? c64_jit_dispatch(e, remaining, !budget.present) : c64_interp_step(e);
		retired += exit.instructions;
		if (exit.kind != C64_EXIT_BLOCK && exit.kind != C64_EXIT_BRANCH) {
			exit.instructions = retired;
			return exit;
		}
	}
	return c64_boundary(e, e->exited ? C64_EXIT_PROCESS : C64_EXIT_LIMIT, retired);
}

c64_status c64_engine_call(c64_engine *e, c64_guest_pc target, c64_call_frame *frame,
							c64_report_view *out_exit) {
	if (!e || !frame || (target.value & 3u) || (frame->sentinel_pc & 3u) ||
		!frame->sentinel_pc || (frame->stack_bytes && !frame->stack_args))
		return C64_ERR_ARGUMENT;
	c64_guest_context saved_ctx = e->context;
	c64_reservation saved_res = e->reservation;
	uint64_t saved_sp = saved_ctx.sp;
	uint64_t padded = (frame->stack_bytes + 15u) & ~UINT64_C(15);
	uint64_t call_sp = (saved_sp & ~UINT64_C(15));
	if (call_sp < padded + 128u)
		return C64_ERR_OVERFLOW;
	call_sp -= padded + 128u;
	if (frame->stack_bytes) {
		c64_status wst =
			c64_vm_write(e->vm, call_sp, frame->stack_args, frame->stack_bytes, nullptr);
		if (wst != C64_OK)
			return wst;
	}
	for (unsigned i = 0; i < 9; ++i)
		e->context.x[i] = frame->x[i];
	for (unsigned i = 0; i < 8; ++i)
		e->context.v[i] = frame->v[i];
	e->context.sp = call_sp;
	e->context.x[30] = frame->sentinel_pc;
	e->context.pc = target;
	c64_clear_monitor(e);
	uint64_t total_retired = 0;
	c64_budget rem = frame->budget;
	c64_report_view last = c64_boundary(e, C64_EXIT_BLOCK, 0);
	for (;;) {
		last = c64_engine_run(e, rem);
		total_retired += last.instructions;
		if (rem.present)
			rem.instructions = rem.instructions > last.instructions
								? rem.instructions - last.instructions
								: 0;
		if (e->context.pc.value == frame->sentinel_pc ||
			(last.kind == C64_EXIT_BREAKPOINT && last.origin_pc.value == frame->sentinel_pc)) {
			last.kind = C64_EXIT_BLOCK;
			break;
		}
		if (frame->on_exit && frame->on_exit(frame->opaque, e, &last)) {
			if (e->exited)
				break;
			if (rem.present && rem.instructions == 0) {
				last = c64_boundary(e, C64_EXIT_LIMIT, total_retired);
				break;
			}
			continue;
		}
		break;
	}
	last.instructions = total_retired;
	for (unsigned i = 0; i < 9; ++i)
		frame->x[i] = e->context.x[i];
	for (unsigned i = 0; i < 8; ++i)
		frame->v[i] = e->context.v[i];
	e->context = saved_ctx;
	e->reservation = saved_res;
	e->reservation.address = &e->context.exclusive_address;
	if (out_exit)
		*out_exit = last;
	return C64_OK;
}
