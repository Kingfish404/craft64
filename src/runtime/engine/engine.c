#include "core/base/checked.h"
#include "runtime/engine/engine.h"
#include "runtime/interpreter/interpreter.h"
#include "runtime/jit/hi_tlb.h"
#include "runtime/jit/jit.h"
#include <stdlib.h>
#include <string.h>

static c64_engine *allocate_engine(void) {
	c64_engine *e = aligned_alloc(alignof(c64_engine), sizeof(c64_engine));
	if (e) {
		*e = (c64_engine){0};
		c64_jit_bind_exec_hooks(&e->exec, e);
	}
	return e;
}

c64_status c64_engine_create(const c64_guest_profile *profile, c64_engine **out) {
	if (!out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_status st = c64_profile_validate(profile);
	if (st != C64_OK)
		return st;
	c64_engine *e = allocate_engine();
	if (!e)
		return C64_ERR_NOMEM;
	e->profile = *profile;
	st = c64_vm_create(profile->va_bits, &e->vm);
	if (st != C64_OK) {
		free(e);
		return st;
	}
	e->reservation.address = &e->context.exclusive_address;
	e->vm->monitor = &e->reservation;
	*out = e;
	return C64_OK;
}

c64_status c64_engine_clone(const c64_engine *src, c64_engine **out) {
	if (!src || !out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_engine *e = allocate_engine();
	if (!e)
		return C64_ERR_NOMEM;
	e->context = src->context;
	e->profile = src->profile;
	e->virtual_counter = src->virtual_counter;
	e->wall_clock_counter = src->wall_clock_counter;
	e->reservation = src->reservation;
	e->reservation.address = &e->context.exclusive_address;
	e->exited = src->exited;
	e->exit_code = src->exit_code;
	e->zva_bytes = src->zva_bytes;
	e->dit = src->dit;
	memcpy(e->sve_p, src->sve_p, sizeof(e->sve_p));
	e->sve_ffr = src->sve_ffr;
	c64_status st = c64_vm_clone(src->vm, &e->vm);
	if (st != C64_OK) {
		free(e);
		return st;
	}
	e->vm->monitor = &e->reservation;
	if (src->jit) {
		c64_run_config cfg = c64_run_config_default();
		cfg.engine = C64_ENGINE_JIT;
		cfg.pretranslate = C64_PRETRANSLATE_OFF;
		cfg.va_mode = src->jit->va_mode;
		cfg.jit_stats = src->jit->exact;
		st = c64_jit_enable(e, &cfg, &src->jit->image);
		if (st != C64_OK) {
			c64_engine_destroy(e);
			return st;
		}
	}
	*out = e;
	return C64_OK;
}

c64_status c64_engine_create_thread_with_jit(c64_engine *parent, struct c64_jit *pooled,
											c64_engine **out) {
	if (!parent || !out)
		return C64_ERR_ARGUMENT;
	*out = nullptr;
	c64_engine *e = allocate_engine();
	if (!e)
		return C64_ERR_NOMEM;
	e->context = parent->context;
	e->profile = parent->profile;
	e->wall_clock_counter = parent->wall_clock_counter;
	e->vm = parent->vm;
	e->zva_bytes = parent->zva_bytes;
	e->dit = parent->dit;
	memcpy(e->sve_p, parent->sve_p, sizeof(e->sve_p));
	e->sve_ffr = parent->sve_ffr;
	e->shared_vm = true;
	e->reservation.address = &e->context.exclusive_address;
	if (parent->jit) {
		if (pooled) {
			e->jit = pooled;
		} else {
			c64_status st = c64_jit_enable_thread(e, parent->jit);
			if (st != C64_OK) {
				free(e);
				return st;
			}
		}
	}
	*out = e;
	return C64_OK;
}

c64_status c64_engine_attach_thread(c64_engine *parent, c64_engine **out) {
	if (!parent || !out)
		return C64_ERR_ARGUMENT;
	__atomic_store_n(&parent->vm->threaded, true, __ATOMIC_RELEASE);
	if (parent->jit)
		__atomic_store_n(&parent->vm->jit_multi, true, __ATOMIC_RELEASE);
	return c64_engine_create_thread_with_jit(parent, nullptr, out);
}

void c64_engine_destroy(c64_engine *e) {
	if (e) {
		/* A thread engine owns its JIT and borrows the process VM. */
		c64_jit_destroy(e->jit);
		c64_interp_cache_destroy(e->interp_cache);
		if (!e->shared_vm)
			c64_vm_destroy(e->vm);
		free(e);
	}
}

void c64_engine_reset_interp_cache(c64_engine *e) {
	if (e)
		c64_interp_cache_reset(e->interp_cache);
}

c64_vm *c64_engine_memory(c64_engine *e) {
	return e->vm;
}

c64_guest_context *c64_engine_context(c64_engine *e) {
	return &e->context;
}

c64_status c64_engine_set_zva(c64_engine *e, unsigned size) {
	if (!e || (size && (size < 4 || size > 2048 || !c64_is_power_of_two(size))))
		return C64_ERR_ARGUMENT;
	e->zva_bytes = size;
	return C64_OK;
}

void c64_engine_process_exit(c64_engine *e, uint8_t status) {
	c64_clear_monitor(e);
	e->exited = true;
	e->exit_code = status;
}

c64_jit_stats c64_engine_jit_stats(const c64_engine *e) {
	return c64_jit_collect_stats(e ? e->jit : nullptr);
}

c64_jit_totals c64_engine_totals(const c64_engine *e) {
	c64_jit_totals totals = {.jit = c64_engine_jit_stats(e)};
	if (e && e->jit)
		totals.cache = e->jit->cache_stats;
	return totals;
}

c64_status c64_engine_configure(c64_engine *e, const c64_run_config *config) {
	return c64_jit_enable(e, config, nullptr);
}

c64_report_view c64_engine_step(c64_engine *e) {
	if (e && e->jit && !e->exited)
		return c64_jit_dispatch(e, 1, false);
	return c64_interp_step(e);
}

c64_report_view c64_engine_run(c64_engine *e, c64_budget budget) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	uint64_t retired = 0;
	while (!budget.present || retired < budget.instructions) {
		/* Leave promptly when a host signal or scheduling slice requests an interrupt. */
		if (c64_interrupt_pending())
			break;
		uint64_t remaining = budget.present ? budget.instructions - retired : UINT64_MAX;
		c64_report_view exit =
			e->jit && !e->exited ? c64_jit_dispatch(e, remaining, !budget.present)
			: !e->exited ? c64_interp_run(e, remaining)
			: c64_interp_step(e);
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

void c64_engine_hi_tlb_fill(c64_native_frame *f, uint64_t page_num, const uint8_t *host_page,
							bool writable) {
	if (!f || !f->jit || !f->vm || !host_page)
		return;
	c64_jit *j = f->jit;
	const c64_vm *vm = f->vm;
	if (j->exact || c64_vm_in_aperture(vm, page_num))
		return;
	bool fast = (j->flags & C64_FAST_STORES) != 0;
	unsigned flags = C64_HI_READ | ((writable && fast) ? C64_HI_FAST_WRITE : 0u);
	c64_hi_tlb_fill_host(j, vm, page_num, host_page, fast, flags);
	if (j->hi_tlb)
		f->hi_tlb = j->hi_tlb;
}
