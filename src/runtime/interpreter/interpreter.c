#include "isa/aarch64/exec/exec.h"
#include "compile/frontend/aarch64/lift.h"
#include "core/base/endian.h"
#include "runtime/interpreter/internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
	c64_guest_pc pc;
	uint64_t generation;
	uint32_t word;
	c64_translation translation;
	alignas(c64_ir_op) uint8_t storage[24 * (sizeof(c64_ir_op) + sizeof(uint32_t)) + 64];
} c64_cached_instruction;

enum { C64_INTERP_CACHE_SLOTS = 1024 };

struct c64_interp_cache {
	c64_cached_instruction slots[C64_INTERP_CACHE_SLOTS];
};

void c64_interp_cache_destroy(struct c64_interp_cache *cache) {
	free(cache);
}

void c64_interp_cache_reset(struct c64_interp_cache *cache) {
	if (!cache)
		return;
	for (unsigned i = 0; i < C64_INTERP_CACHE_SLOTS; ++i)
		cache->slots[i].generation = 0;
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
			bool aligned = p->alignment <= 1u || (a & (p->alignment - 1u)) == 0;
			if (aligned && p->tag == C64_IR_LOAD && c64_interp_direct_load(e->vm, a, p->size, bytes)) {
				result = c64_load_le64(bytes);
				break;
			}
			if (aligned && p->tag == C64_IR_STORE) {
				c64_store_le64(bytes, b);
				if (c64_interp_direct_store(e, a, p->size, bytes))
					break;
			}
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

static c64_report_view interp_step_with_slot(c64_engine *e, c64_guest_pc pc, uint32_t word,
											uint64_t generation, c64_cached_instruction *slot) {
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

static c64_report_view interp_step_uncached(c64_engine *e, c64_guest_pc pc, uint32_t word) {
	c64_cached_instruction slot = {0};
	return interp_step_with_slot(e, pc, word, 1u, &slot);
}

c64_report_view c64_interp_step(c64_engine *e) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	c64_guest_pc pc = e->context.pc;
	if (e->vm->wall_clock && __atomic_load_n(&e->vm->libc_thunk_count, __ATOMIC_ACQUIRE) > 0) {
		bool is_ifunc = false;
		const c64_thunk_hooks *th = __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE);
		uint16_t tk = c64_thunk_lookup(th, e->vm, pc.value, &is_ifunc);
		bool host = tk >= C64_THUNK_HOST_BASE;
		bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
					(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
		bool math_ok = math && th && th->native_libc &&
						(e->context.fpcr & ~UINT32_C(0x03000000)) == 0 && !c64_vm_strict_fp(e->vm);
		if (!is_ifunc && (host || math_ok)) {
			c64_native_frame nf = {
				.ctx = &e->context,
				.vm = e->vm,
				.bias = e->vm->direct.bias,
				.reservation = &e->reservation,
				.thunk_ret = e->context.x[0],
			};
			const uint64_t *x = e->context.x;
			uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
								: th->native_libc(&nf, x[0], x[1], x[2], tk);
			if (hit == 2u)
				return c64_boundary(e, C64_EXIT_LIMIT, 0u);
			if (hit) {
				if (!host && !(tk >= C64_LIBM_FIRST && tk <= C64_LIBM_LAST))
					e->context.x[0] = nf.thunk_ret;
				if (host || tk < C64_LIBM_FIRST ||
					(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R))
					c64_vm_mutated(e->vm);
				e->context.pc.value = e->context.x[30];
				return c64_boundary(e, C64_EXIT_BRANCH, 1u);
			}
		}
	}
	c64_fault fault = {0};
	uint32_t word;
	uint64_t generation = 0;
	const c64_vm *vm = e->vm;
	if (vm->direct.mapping && vm->direct.permissions && vm->direct.generations &&
		(pc.value & 3u) == 0 && pc.value < c64_vm_aperture(vm) &&
		(__atomic_load_n(&vm->direct.permissions[pc.value >> 12], __ATOMIC_ACQUIRE) &
		(C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) == (C64_PERM_EXEC | C64_PERM_READ)) {
		if (__builtin_expect(__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE), 0))
			word = __atomic_load_n((const uint32_t *)(vm->direct.bias + pc.value), __ATOMIC_RELAXED);
		else
			memcpy(&word, (const void *)(vm->direct.bias + pc.value), sizeof(word));
		c64_exit_kind fkind = C64_EXIT_BLOCK;
		if (c64_interp_fast_scalar(e, pc.value, word, &fkind))
			return c64_instruction_exit(c64_boundary(e, fkind, 1u), pc, word);
		generation = __atomic_load_n(&vm->direct.generations[pc.value >> 12], __ATOMIC_ACQUIRE);
	} else {
		if (c64_vm_fetch(e->vm, pc.value, &word, &fault) != C64_OK) {
			c64_report_view exit = c64_boundary(e, C64_EXIT_FAULT, 0);
			exit.fault = fault;
			return exit;
		}
		generation = c64_vm_page_generation(e->vm, pc.value);
	}
	if (!e->interp_cache) {
		static_assert(alignof(struct c64_interp_cache) <= alignof(max_align_t));
		e->interp_cache = calloc(1, sizeof(struct c64_interp_cache));
		if (!e->interp_cache)
			return c64_boundary(e, C64_EXIT_INTERNAL, 0);
	}
	c64_cached_instruction *slot =
		&e->interp_cache->slots[(pc.value >> 2) & (C64_INTERP_CACHE_SLOTS - 1u)];
	return interp_step_with_slot(e, pc, word, generation, slot);
}

c64_report_view c64_interp_run(c64_engine *e, uint64_t limit) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	if (!limit)
		return c64_boundary(e, C64_EXIT_LIMIT, 0);
	c64_vm *vm = e->vm;
	if (limit == 1u || !vm->direct.mapping || !vm->direct.permissions)
		return c64_interp_step(e);
	const c64_thunk_hooks *th = nullptr;
	bool check_thunks = vm->wall_clock && __atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE) > 0;
	if (check_thunks)
		th = __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE);
	uint64_t ap = c64_vm_aperture(vm);
	const uint8_t *perms = vm->direct.permissions;
	const uint64_t *gens = vm->direct.generations;
	uintptr_t bias = vm->direct.bias;
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	uint64_t map_epoch = __atomic_load_n(&vm->mapping_epoch, __ATOMIC_ACQUIRE);
	uint64_t cached_pg = UINT64_MAX;
	uint64_t retired = 0;
	bool check_entry_thunk = check_thunks;

	while (retired < limit) {
		if (retired && (retired & 63u) == 0) {
			if (c64_interrupt_pending())
				return c64_boundary(e, C64_EXIT_LIMIT, retired);
			if (threaded) {
				uint64_t cur_epoch = __atomic_load_n(&vm->mapping_epoch, __ATOMIC_ACQUIRE);
				if (cur_epoch != map_epoch) {
					if (!vm->direct.mapping || !vm->direct.permissions)
						return c64_boundary(e, C64_EXIT_BLOCK, retired);
					map_epoch = cur_epoch;
					ap = c64_vm_aperture(vm);
					perms = vm->direct.permissions;
					gens = vm->direct.generations;
					bias = vm->direct.bias;
					cached_pg = UINT64_MAX;
				}
			}
			uint32_t sfp = __atomic_load_n(&vm->strict_fp_budget, __ATOMIC_RELAXED);
			if (sfp) {
				uint32_t next = sfp > 64u ? sfp - 64u : 0u;
				__atomic_compare_exchange_n(&vm->strict_fp_budget, &sfp, next, true,
											__ATOMIC_RELAXED, __ATOMIC_RELAXED);
			}
		}
		uint64_t pc = e->context.pc.value;
		if (check_entry_thunk) {
			check_entry_thunk = false;
			uint64_t bh1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
			uint64_t bh2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
			unsigned bt1 = (unsigned)(bh1 & 511u), bt2 = (unsigned)(bh2 & 511u);
			bool maybe_thunk =
				((__atomic_load_n(&vm->thunk_bloom[bt1 >> 6], __ATOMIC_RELAXED) >> (bt1 & 63u)) & 1u) &&
				((__atomic_load_n(&vm->thunk_bloom[bt2 >> 6], __ATOMIC_RELAXED) >> (bt2 & 63u)) & 1u);
			bool is_ifunc = false;
			uint16_t tk = maybe_thunk ? c64_thunk_lookup(th, vm, pc, &is_ifunc) : 0u;
			if (tk && is_ifunc && th) {
				uint64_t ret_pc = e->context.x[30];
				uint64_t rem = limit - retired;
				unsigned cap = rem < 4096u ? (unsigned)rem : 4096u;
				c64_report_view iv = c64_interp_run_until(e, ret_pc, cap);
				retired += iv.instructions;
				if (iv.kind != C64_EXIT_BLOCK && iv.kind != C64_EXIT_BRANCH) {
					iv.instructions = retired;
					return iv;
				}
				if (e->context.pc.value == ret_pc)
					c64_thunk_resolve_ifunc(th, vm, pc, e->context.x[0]);
				else if (cap == 4096u)
					c64_thunk_resolve_ifunc(th, vm, pc, 0);
				if (e->exited)
					return c64_boundary(e, C64_EXIT_PROCESS, retired);
				if (!vm->direct.mapping || !vm->direct.permissions)
					return c64_boundary(e, C64_EXIT_BLOCK, retired);
				cached_pg = UINT64_MAX;
				continue;
			}
			if (tk && !is_ifunc && th) {
				bool host = tk >= C64_THUNK_HOST_BASE;
				bool libc_str = tk < C64_LIBM_FIRST;
				bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
				bool can_run = host ||
								(th->native_libc &&
								(libc_str ||
								(math && (e->context.fpcr & ~UINT32_C(0x03000000)) == 0 &&
									!c64_vm_strict_fp(vm))));
				if (can_run) {
					c64_native_frame nf = {
						.ctx = &e->context,
						.vm = vm,
						.bias = bias,
						.reservation = &e->reservation,
						.thunk_ret = e->context.x[0],
					};
					const uint64_t *x = e->context.x;
					uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
										: th->native_libc(&nf, x[0], x[1], x[2], tk);
					if (hit == 2u)
						return c64_boundary(e, C64_EXIT_LIMIT, retired);
					if (hit) {
						if (!host && !(tk >= C64_LIBM_FIRST && tk <= C64_LIBM_LAST))
							e->context.x[0] = nf.thunk_ret;
						if (host || tk < C64_LIBM_FIRST ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R))
							c64_vm_mutated(vm);
						e->context.pc.value = e->context.x[30];
						++retired;
						if (e->exited)
							return c64_boundary(e, C64_EXIT_PROCESS, retired);
						if (host) {
							uint64_t cur_epoch = __atomic_load_n(&vm->mapping_epoch, __ATOMIC_ACQUIRE);
							if (cur_epoch != map_epoch || !vm->direct.mapping ||
								!vm->direct.permissions) {
								if (!vm->direct.mapping || !vm->direct.permissions)
									return c64_boundary(e, C64_EXIT_BRANCH, retired);
								map_epoch = cur_epoch;
								ap = c64_vm_aperture(vm);
								perms = vm->direct.permissions;
								gens = vm->direct.generations;
								bias = vm->direct.bias;
								cached_pg = UINT64_MAX;
							}
						}
						continue;
					}
				}
			}
		}
		if ((pc & 3u) != 0 || pc >= ap) {
			if (retired)
				return c64_boundary(e, C64_EXIT_BLOCK, retired);
			return c64_interp_step(e);
		}
		uint64_t pg = pc >> 12;
		if (pg != cached_pg) {
			uint8_t perm = threaded ? __atomic_load_n(&perms[pg], __ATOMIC_ACQUIRE) : perms[pg];
			if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
				(C64_PERM_EXEC | C64_PERM_READ)) {
				if (retired)
					return c64_boundary(e, C64_EXIT_BLOCK, retired);
				return c64_interp_step(e);
			}
			cached_pg = pg;
		}
		uint32_t word;
		if (__builtin_expect(threaded, 0))
			word = __atomic_load_n((const uint32_t *)(bias + pc), __ATOMIC_RELAXED);
		else
			memcpy(&word, (const void *)(bias + pc), sizeof(word));
		if ((word & 0xffe0001fu) == 0xd4000001u) { /* SVC #imm16 */
			e->context.pc.value = pc + 4u;
			c64_report_view exit = c64_boundary(e, C64_EXIT_SYSCALL, retired + 1u);
			exit.svc_immediate = (uint16_t)((word >> 5) & 0xffffu);
			return c64_instruction_exit(exit, (c64_guest_pc){pc}, word);
		}
		c64_exit_kind kind = C64_EXIT_BLOCK;
		if (c64_interp_fast_scalar(e, pc, word, &kind) ||
			c64_interp_fast_fp(e, pc, word, &kind)) {
			++retired;
		} else {
			if (!e->interp_cache) {
				static_assert(alignof(struct c64_interp_cache) <= alignof(max_align_t));
				e->interp_cache = calloc(1, sizeof(struct c64_interp_cache));
				if (!e->interp_cache)
					return c64_boundary(e, C64_EXIT_INTERNAL, retired);
			}
			uint64_t gen = gens ? (threaded ? __atomic_load_n(&gens[pg], __ATOMIC_ACQUIRE)
											: gens[pg])
								: c64_vm_page_generation(vm, pc);
			c64_cached_instruction *slot =
				&e->interp_cache->slots[(pc >> 2) & (C64_INTERP_CACHE_SLOTS - 1u)];
			c64_report_view v = interp_step_with_slot(e, (c64_guest_pc){pc}, word, gen, slot);
			retired += v.instructions;
			if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
				v.instructions = retired;
				return v;
			}
			kind = v.kind;
			if (e->exited)
				return c64_boundary(e, C64_EXIT_PROCESS, retired);
			if (!vm->direct.mapping || !vm->direct.permissions)
				return c64_boundary(e, kind, retired);
			uint64_t cur_epoch = __atomic_load_n(&vm->mapping_epoch, __ATOMIC_ACQUIRE);
			if (cur_epoch != map_epoch) {
				map_epoch = cur_epoch;
				ap = c64_vm_aperture(vm);
				perms = vm->direct.permissions;
				gens = vm->direct.generations;
				bias = vm->direct.bias;
				cached_pg = UINT64_MAX;
			}
			if (!check_thunks && vm->wall_clock &&
				__atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE) > 0) {
				check_thunks = true;
				th = __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE);
			}
		}
		if (kind == C64_EXIT_BRANCH && check_thunks &&
			((word & 0x7c000000u) == 0x14000000u || (word & 0xff9ffc1fu) == 0xd61f0000u))
			check_entry_thunk = true;
	}
	return c64_boundary(e, C64_EXIT_LIMIT, retired);
}

static bool interp_table_hit(const c64_chain_entry *table, uint64_t pc) {
	if (!table)
		return false;
	const c64_chain_entry *set = &table[rv_chain_slot(pc)];
	for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w)
		if (set[w].pc == pc && set[w].entry)
			return true;
	return false;
}

static inline c64_report_view cold_tier_finish(c64_engine *e, bool threaded, c64_report_view v) {
	e->interp_fast_stores = false;
	if (e->interp_had_store) {
		e->interp_had_store = false;
		if (__builtin_expect(threaded, 0))
			(void)__atomic_add_fetch(&e->vm->mutation, 1u, __ATOMIC_RELEASE);
		else
			++e->vm->mutation;
	}
	return v;
}

c64_report_view c64_interp_run_cold_tier(c64_engine *e, unsigned max_steps,
										const c64_chain_entry *table, uint8_t *cold_counts,
										unsigned cold_mask, unsigned hot_threshold,
										bool *promote_out) {
	if (promote_out)
		*promote_out = false;
	if (!e || !max_steps)
		return c64_boundary(e, C64_EXIT_BLOCK, 0);
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	const c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions)
		return c64_interp_step(e);
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_RELAXED);
	const c64_thunk_hooks *th = nullptr;
	bool check_thunks = vm->wall_clock &&
						(__builtin_expect(threaded, 0)
							? __atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE)
							: __atomic_load_n(&vm->libc_thunk_count, __ATOMIC_RELAXED)) > 0;
	if (check_thunks)
		th = __builtin_expect(threaded, 0)
				? __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE)
				: __atomic_load_n(&vm->thunk_hooks, __ATOMIC_RELAXED);
	uint64_t ap = c64_vm_aperture(vm);
	const uint8_t *perms = vm->direct.permissions;
	uintptr_t bias = vm->direct.bias;
	uint64_t entry_pc = e->context.pc.value;
	uint64_t cached_pg = UINT64_MAX;
	uint64_t retired = 0;
	unsigned backedges = 0;
	bool check_entry_thunk = check_thunks;
	e->interp_fast_stores = true;
	e->interp_had_store = false;
	while (retired < max_steps) {
		if (retired && (retired & 63u) == 0 && c64_interrupt_pending())
			return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BLOCK, retired));
		uint64_t pc = e->context.pc.value;
		if (check_entry_thunk) {
			check_entry_thunk = false;
			uint64_t bh1 = (pc >> 2) ^ (pc >> 14) ^ (pc >> 26);
			uint64_t bh2 = (pc >> 5) ^ (pc >> 17) ^ (pc >> 29);
			unsigned bt1 = (unsigned)(bh1 & 511u), bt2 = (unsigned)(bh2 & 511u);
			bool maybe_thunk =
				((__atomic_load_n(&vm->thunk_bloom[bt1 >> 6], __ATOMIC_RELAXED) >> (bt1 & 63u)) & 1u) &&
				((__atomic_load_n(&vm->thunk_bloom[bt2 >> 6], __ATOMIC_RELAXED) >> (bt2 & 63u)) & 1u);
			bool is_ifunc = false;
			uint16_t tk = maybe_thunk ? c64_thunk_lookup(th, vm, pc, &is_ifunc) : 0u;
			if (tk && is_ifunc && retired > 0)
				return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BRANCH, retired));
			if (tk && !is_ifunc && th) {
				bool host = tk >= C64_THUNK_HOST_BASE;
				bool libc_str = tk < C64_LIBM_FIRST;
				bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
				bool can_run = host ||
								(th->native_libc &&
								(libc_str ||
								(math && (e->context.fpcr & ~UINT32_C(0x03000000)) == 0 &&
									!c64_vm_strict_fp(vm))));
				if (can_run) {
					c64_native_frame nf = {
						.ctx = &e->context,
						.vm = e->vm,
						.bias = bias,
						.reservation = &e->reservation,
						.thunk_ret = e->context.x[0],
					};
					const uint64_t *x = e->context.x;
					uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
										: th->native_libc(&nf, x[0], x[1], x[2], tk);
					if (hit == 2u)
						return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_LIMIT, retired));
					if (hit) {
						if (!host && !(tk >= C64_LIBM_FIRST && tk <= C64_LIBM_LAST))
							e->context.x[0] = nf.thunk_ret;
						if (host || tk < C64_LIBM_FIRST ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R))
							c64_vm_mutated(e->vm);
						uint64_t ret_pc = e->context.x[30];
						e->context.pc.value = ret_pc;
						++retired;
						bool check_ret_tbl = true;
						if (cold_counts && hot_threshold > 0 && hot_threshold <= 0x7fu) {
							unsigned rslot = (unsigned)(((ret_pc >> 2) ^ (ret_pc >> 14) ^
														(ret_pc >> 22)) &
														cold_mask);
							check_ret_tbl = (cold_counts[rslot] & 0x80u) != 0;
						}
						if (check_ret_tbl && interp_table_hit(table, ret_pc))
							return cold_tier_finish(e, threaded,
													c64_boundary(e, C64_EXIT_BRANCH, retired));
						continue;
					}
				}
			}
		}
		uint64_t pg = pc >> 12;
		if (__builtin_expect(pg != cached_pg || (pc & 3u) != 0, 0)) {
			if ((pc & 3u) != 0 || pc >= ap) {
				c64_report_view out = retired ? c64_boundary(e, C64_EXIT_BLOCK, retired)
											: c64_interp_step(e);
				return cold_tier_finish(e, threaded, out);
			}
			uint8_t perm = threaded ? __atomic_load_n(&perms[pg], __ATOMIC_ACQUIRE) : perms[pg];
			if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
				(C64_PERM_EXEC | C64_PERM_READ)) {
				c64_report_view out = retired ? c64_boundary(e, C64_EXIT_BLOCK, retired)
											: c64_interp_step(e);
				return cold_tier_finish(e, threaded, out);
			}
			cached_pg = pg;
		}
		uint32_t word;
		if (__builtin_expect(threaded, 0))
			word = __atomic_load_n((const uint32_t *)(bias + pc), __ATOMIC_RELAXED);
		else
			memcpy(&word, (const void *)(bias + pc), sizeof(word));
		c64_exit_kind kind = C64_EXIT_BLOCK;
		if (!c64_interp_fast_scalar(e, pc, word, &kind) &&
			(((word >> 25) & 7u) != 7u || !c64_interp_fast_fp(e, pc, word, &kind))) {
			if ((word & 0xffe0001fu) == 0xd4000001u) { /* SVC #imm16 */
				e->context.pc.value = pc + 4u;
				c64_report_view exit = c64_boundary(e, C64_EXIT_SYSCALL, retired + 1u);
				exit.svc_immediate = (uint16_t)((word >> 5) & 0xffffu);
				return cold_tier_finish(e, threaded,
										c64_instruction_exit(exit, (c64_guest_pc){pc}, word));
			}
			/* FP/SIMD instructions (compute op0==x111 or FP/SIMD ld/st V==1) are much
				slower in the scalar interpreter than in RVV/FP JIT: promote at block entry
				(or arm entry_pc for immediate full-block compile on the very next entry). */
			bool is_fp_simd = ((word >> 25) & 7u) == 7u ||
							(((word >> 25) & 5u) == 4u && ((word >> 26) & 1u) != 0);
			if (cold_counts && hot_threshold > 0 && is_fp_simd) {
				unsigned eslot =
					(unsigned)(((entry_pc >> 2) ^ (entry_pc >> 14) ^ (entry_pc >> 22)) & cold_mask);
				if (hot_threshold <= 0x7fu)
					cold_counts[eslot] =
						(uint8_t)((cold_counts[eslot] & 0x80u) | (hot_threshold & 0x7fu));
				else
					cold_counts[eslot] = (uint8_t)hot_threshold;
				if (pc == entry_pc) {
					if (promote_out)
						*promote_out = true;
					return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BLOCK, retired));
				}
			}
			c64_report_view v = e->interp_cache ? c64_interp_step(e)
												: interp_step_uncached(e, (c64_guest_pc){pc}, word);
			retired += v.instructions;
			if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
				v.instructions = retired;
				return cold_tier_finish(e, threaded, v);
			}
			kind = v.kind;
		} else {
			++retired;
		}
		if (kind == C64_EXIT_BRANCH) {
			uint64_t next_pc = e->context.pc.value;
			entry_pc = next_pc;
			if (cold_counts && hot_threshold > 0 && hot_threshold <= 0x7fu) {
				unsigned slot =
					(unsigned)(((next_pc >> 2) ^ (next_pc >> 14) ^ (next_pc >> 22)) & cold_mask);
				uint8_t cur = cold_counts[slot];
				if (__builtin_expect((cur & 0x80u) != 0, 0) && interp_table_hit(table, next_pc))
					return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BRANCH, retired));
				if (check_thunks && ((word & 0x7c000000u) == 0x14000000u ||
									(word & 0xff9ffc1fu) == 0xd61f0000u))
					check_entry_thunk = true;
				bool is_loop_back = (next_pc <= pc) && ((word & 0xfc000000u) != 0x94000000u) &&
									((word & 0xfffffc1fu) != 0xd65f0000u);
				unsigned step = is_loop_back ? (hot_threshold >= 64u ? 8u : 4u) : 1u;
				unsigned hits = (unsigned)(cur & 0x7fu) + step;
				if (hits >= hot_threshold) {
					cold_counts[slot] = (uint8_t)((cur & 0x80u) | hot_threshold);
					if (promote_out)
						*promote_out = true;
					return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BRANCH, retired));
				}
				cold_counts[slot] = (uint8_t)((cur & 0x80u) | hits);
			} else {
				if (interp_table_hit(table, next_pc))
					return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BRANCH, retired));
				if (check_thunks && ((word & 0x7c000000u) == 0x14000000u ||
									(word & 0xff9ffc1fu) == 0xd61f0000u))
					check_entry_thunk = true;
				if (cold_counts && hot_threshold > 0) {
					bool is_loop_back = (next_pc <= pc) && ((word & 0xfc000000u) != 0x94000000u) &&
										((word & 0xfffffc1fu) != 0xd65f0000u);
					unsigned step = is_loop_back ? (hot_threshold >= 64u ? 8u : 4u) : 1u;
					unsigned slot =
						(unsigned)(((next_pc >> 2) ^ (next_pc >> 14) ^ (next_pc >> 22)) &
									cold_mask);
					unsigned hits = (unsigned)cold_counts[slot] + step;
					if (hits >= hot_threshold) {
						cold_counts[slot] = (uint8_t)hot_threshold;
						if (promote_out)
							*promote_out = true;
						return cold_tier_finish(e, threaded,
												c64_boundary(e, C64_EXIT_BRANCH, retired));
					}
					cold_counts[slot] = (uint8_t)hits;
				} else if (next_pc <= pc && ++backedges >= 4u) {
					return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BRANCH, retired));
				}
			}
		}
	}
	return cold_tier_finish(e, threaded, c64_boundary(e, C64_EXIT_BLOCK, retired));
}

c64_report_view c64_interp_run_cold_ex(c64_engine *e, unsigned max_steps,
									const c64_chain_entry *table) {
	return c64_interp_run_cold_tier(e, max_steps, table, nullptr, 0, 0, nullptr);
}

c64_report_view c64_interp_run_cold(c64_engine *e, unsigned max_steps) {
	return c64_interp_run_cold_ex(e, max_steps, nullptr);
}

c64_report_view c64_interp_run_until(c64_engine *e, uint64_t stop_pc, unsigned max_steps) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions) {
		uint64_t retired = 0;
		for (unsigned step = 0; step < max_steps; ++step) {
			c64_report_view v = c64_interp_step(e);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
		}
		return c64_boundary(e, C64_EXIT_BLOCK, retired);
	}
	uint64_t ap = c64_vm_aperture(vm);
	const uint8_t *perms = vm->direct.permissions;
	uintptr_t bias = vm->direct.bias;
	uint64_t cached_pg = UINT64_MAX;
	uint64_t retired = 0;
	while (retired < max_steps) {
		uint64_t pc = e->context.pc.value;
		if (pc == stop_pc)
			return c64_boundary(e, C64_EXIT_BRANCH, retired);
		if ((pc & 3u) != 0 || pc >= ap) {
			c64_report_view v = c64_interp_step(e);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
			continue;
		}
		uint64_t pg = pc >> 12;
		if (pg != cached_pg) {
			uint8_t perm = __atomic_load_n(&perms[pg], __ATOMIC_ACQUIRE);
			if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
				(C64_PERM_EXEC | C64_PERM_READ)) {
				c64_report_view v = c64_interp_step(e);
				retired += v.instructions;
				if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
					e->context.pc.value == stop_pc) {
					v.instructions = retired;
					return v;
				}
				continue;
			}
			cached_pg = pg;
		}
		uint32_t word = __atomic_load_n((const uint32_t *)(bias + pc), __ATOMIC_RELAXED);
		c64_exit_kind kind = C64_EXIT_BLOCK;
		if (!c64_interp_fast_scalar(e, pc, word, &kind) &&
			!c64_interp_fast_fp(e, pc, word, &kind)) {
			c64_report_view v = e->interp_cache ? c64_interp_step(e)
												: interp_step_uncached(e, (c64_guest_pc){pc}, word);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
		} else {
			++retired;
			if (e->context.pc.value == stop_pc)
				return c64_boundary(e, kind, retired);
		}
	}
	return c64_boundary(e, C64_EXIT_BLOCK, retired);
}
