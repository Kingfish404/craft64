#include "jit/rv64/emitter.h"
#include "jit/hi_tlb.h"
#include "vm/vm.h"
#include "base/endian.h"
#include "base/checked.h"
#include <string.h>

static_assert(sizeof(c64_tlb_entry) == 16 && offsetof(c64_tlb_entry, epoch) == 8);
static_assert(offsetof(c64_vm, mapping_epoch) == 24 && offsetof(c64_vm, mutation) == 32 &&
				offsetof(c64_vm, monitor) == 40 && offsetof(c64_vm, tlb) == 48);
static_assert(offsetof(c64_page, number) == 0 && offsetof(c64_page, generation) == 8 &&
				offsetof(c64_page, permissions) == 16 && offsetof(c64_page, data) < 2048);
static_assert(offsetof(c64_reservation, size) == 16);
static_assert(sizeof(((c64_vm *)0)->tlb) / sizeof(c64_tlb_entry) == 64);

/* Generated direct stores stamp page versions from a per-call store clock.
	With one guest thread the clock is committed back so the next call and the
	single-thread exclusive monitor continue from it. Parallel guest threads
	each run a private clock and must not move the shared one backwards or
	clear another thread's monitor. Only code pages and aliased pages have
	version observers, and generated code never writes those directly: their
	versions advance through atomic checked stores and mapping stamps. */
void c64_native_commit_stores(c64_native_frame *f) {
	if (!__atomic_load_n(&f->vm->threaded, __ATOMIC_ACQUIRE) && f->vm->mutation != f->mutation) {
		f->vm->mutation = f->mutation;
		if (f->vm->monitor && f->vm->monitor->size && f->vm->monitor->epoch != f->mutation)
			c64_reservation_clear(f->vm->monitor);
	}
}

static inline uint64_t load_le_sized(const uint8_t *p, unsigned size) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	switch (size) {
	case 1:
		return p[0];
	case 2: {
		uint16_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	case 4: {
		uint32_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	default: {
		uint64_t v;
		memcpy(&v, p, sizeof(v));
		return v;
	}
	}
#else
	switch (size) {
	case 1:
		return p[0];
	case 2:
		return c64_load_le16(p);
	case 4:
		return c64_load_le32(p);
	default:
		return c64_load_le64(p);
	}
#endif
}

static inline void store_le_sized(uint8_t *p, uint64_t value, unsigned size) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	switch (size) {
	case 1:
		p[0] = (uint8_t)value;
		return;
	case 2: {
		uint16_t v = (uint16_t)value;
		memcpy(p, &v, sizeof(v));
		return;
	}
	case 4: {
		uint32_t v = (uint32_t)value;
		memcpy(p, &v, sizeof(v));
		return;
	}
	default:
		memcpy(p, &value, sizeof(value));
		return;
	}
#else
	switch (size) {
	case 1:
		p[0] = (uint8_t)value;
		return;
	case 2:
		c64_store_le16(p, (uint16_t)value);
		return;
	case 4:
		c64_store_le32(p, (uint32_t)value);
		return;
	default:
		c64_store_le64(p, value);
		return;
	}
#endif
}

static bool page_has_translated_code(const c64_page *page) {
	if (!page)
		return false;
	const c64_page *p = page;
	do {
		if ((p->permissions & C64_PERM_EXEC) && __atomic_load_n(&p->translated, __ATOMIC_ACQUIRE))
			return true;
		p = p->alias_next;
	} while (p && p != page);
	return false;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static uint64_t native_memory_slow(c64_native_frame *f, uint64_t address, uint64_t value,
									unsigned size, unsigned alignment, bool store, bool threaded) {
	uint64_t prev_mutation = f->mutation;
	uint8_t bytes[8] = {0};
	if (f->vm->direct.mapping && !threaded)
		c64_native_commit_stores(f);
	if (f->exact & 1u) {
		if (f->vm->direct.mapping)
			++f->direct_slow;
		else
			++f->misses;
	}
	if (alignment > 1)
		f->status = c64_vm_probe(f->vm, address, size, store ? C64_ACCESS_WRITE : C64_ACCESS_READ,
								alignment, &f->fault);
	if (f->status != C64_OK)
		return 0;
	if (store) {
		c64_store_le64(bytes, value);
		c64_page *page = c64_translate_page(f->vm, address / C64_PAGE_SIZE);
		if (page_has_translated_code(page))
			f->stop = 1;
		if ((address % C64_PAGE_SIZE) + size > C64_PAGE_SIZE) {
			page = c64_translate_page(f->vm, (address + size - 1) / C64_PAGE_SIZE);
			if (page_has_translated_code(page))
				f->stop = 1;
		}
		f->status = c64_vm_write(f->vm, address, bytes, size, &f->fault);
		if (!threaded && f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
	} else
		f->status = c64_vm_read(f->vm, address, bytes, size, &f->fault);
	f->mutation = __atomic_load_n(&f->vm->mutation, __ATOMIC_RELAXED);
	if (!store && f->reservation) {
		c64_reservation *r = (c64_reservation *)f->reservation;
		if (r->size && r->epoch == prev_mutation)
			r->epoch = f->mutation;
	}
	return c64_load_le64(bytes);
}

uint64_t c64_native_memory(c64_native_frame *f, uint64_t address, uint64_t value, uint64_t desc) {
	unsigned size = (unsigned)desc & 255, alignment = (unsigned)(desc >> 8) & 255;
	bool store = (desc >> 16) != 0;
	if (!c64_is_power_of_two(size) || size > 8 || !c64_is_power_of_two(alignment) ||
		(desc >> 16) > 1) {
		f->status = C64_ERR_FORMAT;
		return 0;
	}
	bool threaded = __atomic_load_n(&f->vm->threaded, __ATOMIC_RELAXED);
	uint64_t off = address & (C64_PAGE_SIZE - 1);
	if (!(f->exact & 1u) && off + size <= C64_PAGE_SIZE && (alignment <= 1 || !(address & (alignment - 1)))) {
		uint64_t vpn = address >> 12;
		c64_page *page = c64_translate_page(f->vm, vpn);
		if (page) {
			unsigned tlb_flags = c64_hi_tlb_access(f->jit, f->vm, page, threaded);
			uint8_t *host_page = c64_page_data(f->vm, page);
			if (f->jit)
				f->hi_tlb = f->jit->hi_tlb;
			if (!store && (tlb_flags & C64_HI_READ))
				return load_le_sized(host_page + off, size);
			if (store && (tlb_flags & C64_HI_FAST_WRITE)) {
				store_le_sized(host_page + off, value, size);
				if (!threaded) {
					c64_reservation *r = (c64_reservation *)f->reservation;
					if (r && (r->size || *r->address))
						c64_reservation_clear(r);
				}
				return 0;
			}
		}
	}
	return native_memory_slow(f, address, value, size, alignment, store, threaded);
}

static void load64(rv_emitter *e, unsigned rd, unsigned base, int off) {
	rv_put(e, rv_i(RV_LOAD, rd, 3, base, off));
}
static void store64(rv_emitter *e, unsigned value, unsigned base, int off) {
	rv_put(e, rv_s(RV_STORE, 3, base, value, off));
}

/* Direct pages deny writes to executable storage. Only a successful native
	store advances the generation, and only the checked path can set stop.
	Keep the helper and recovery sequences off the fall-through load/store path. */
static void direct_access(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b) {
	c64_artifact *art = e->art;
	if (e->cold_count == C64_FAULTS || art->deopt_count == C64_DEOPTS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t op = (uint32_t)(p - e->unit->ops);
	struct rv_cold_access *c = &e->cold[e->cold_count++];
	*c = (struct rv_cold_access){.op = op,
								.bail = UINT32_MAX,
								.q_dirty = e->q_dirty,
								.q_loaded = e->q_loaded,
								.f_dirty = e->f_dirty,
								.f_double = e->f_double,
								.q_size = (uint8_t)e->q_size,
								.flush_fflags = e->fflags_pending || e->loop_defers_fflags};
	c->point = art->deopt_count++;
	c->fault = e->faults++;
	bool store = p->tag == C64_IR_STORE;
	bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !art->key.exact;
	unsigned width = p->size == 8 ? 3u : p->size == 4 ? 2u : p->size == 2 ? 1u : 0u;
	int disp = e->const_mem_active ? e->const_mem_disp : e->displacement[op];
	unsigned effective = a;
	bool guard_window = rv_has(e, C64_GUARD);
	c64_value addr_val = e->address_base[op] ? e->address_base[op] : p->a;
	bool explicit_align = p->alignment > 1 && !e->aligned[op] && !e->const_mem_active;
	bool page_cross = store && !skip_gen && !explicit_align && p->size > 1 && !e->aligned[op];
	bool need_effective = (!e->guarded[op] && !guard_window) || explicit_align || page_cross ||
							(store && !skip_gen);
	if (disp && need_effective) {
		rv_addi(e, R_A0, a, disp);
		effective = R_A0;
	}
	if (!e->guarded[op] && !(guard_window && e->checked_val[addr_val - 1])) {
		rv_shift_i(e, R_A4, guard_window ? a : effective, C64_APERTURE_BITS, C64_SHIFT_LSR);
		bool bail_on_high = guard_window && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) &&
							!art->key.exact && p->origin > 0;
		if (bail_on_high) {
			for (uint32_t m = op; m-- && e->unit->ops[m].origin == p->origin;)
				if (e->unit->ops[m].tag == C64_IR_WRITE || e->unit->ops[m].tag == C64_IR_LOAD ||
					e->unit->ops[m].tag == C64_IR_STORE)
					bail_on_high = false;
		}
		if (bail_on_high) {
			c->bail = rv_edge(e, rv_b(1, R_A4, 0, 0));
			e->checked_val[addr_val - 1] = true;
			const c64_ir *u = e->unit;
			uint32_t def_idx = u->definitions[addr_val - 1];
			const c64_ir_op *def = &u->ops[def_idx];
			if (def->tag == C64_IR_IMPORT && def->type == C64_I64) {
				bool alive = true;
				for (uint32_t m = def_idx + 1; m < op; ++m)
					if (u->ops[m].tag == C64_IR_WRITE && !e->dead_write[m] &&
						u->ops[m].reg == def->reg)
						alive = false;
				for (uint32_t o = def->origin + 1; o < p->origin && alive; ++o) {
					c64_helper h;
					if (u->origins[o].opcode == C64_OP_SIMD &&
						(!c64_helper_classify(u->origins[o].word, &h) ||
						(h.effects.write_gpr & (UINT32_C(1) << def->reg))))
						alive = false;
				}
				if (alive)
					e->checked_gpr |= UINT32_C(1) << def->reg;
			}
			for (uint32_t m = op; m--;) {
				if (u->ops[m].tag == C64_IR_WRITE && !e->dead_write[m] &&
					u->ops[m].type == C64_I64 && u->ops[m].a == addr_val) {
					unsigned g = u->ops[m].reg;
					bool alive = true;
					for (uint32_t k = m + 1; k < op; ++k)
						if (u->ops[k].tag == C64_IR_WRITE && !e->dead_write[k] &&
							u->ops[k].reg == g)
							alive = false;
					for (uint32_t o = u->ops[m].origin + 1; o < p->origin && alive; ++o) {
						c64_helper h;
						if (u->origins[o].opcode == C64_OP_SIMD &&
							(!c64_helper_classify(u->origins[o].word, &h) ||
							(h.effects.write_gpr & (UINT32_C(1) << g))))
							alive = false;
					}
					if (alive)
						e->checked_gpr |= UINT32_C(1) << g;
				}
			}
		} else {
			c->slow[c->count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		}
		if (p->size > 1 && !rv_has(e, C64_GUARD)) {
			rv_addi(e, R_A4, effective, p->size - 1);
			rv_shift_i(e, R_A4, R_A4, C64_APERTURE_BITS, C64_SHIFT_LSR);
			c->slow[c->count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		}
	}
	if (explicit_align) {
		rv_put(e, rv_i(RV_IMM, R_A4, 7, effective, (int)p->alignment - 1));
		c->slow[c->count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
	} else if (page_cross) {
		/* Unaligned stores stay on the native fast path unless they cross a 4 KiB
			page boundary (bit 12 differs between first and last byte). */
		rv_addi(e, R_A4, effective, (int)p->size - 1);
		rv_alu(e, R_A4, 4, R_A4, effective, 0);
		if (rv_has(e, C64_ZBS))
			rv_put(e, rv_scalar(RV_BEXTI, R_A4, R_A4, 12));
		else
			rv_shift_i(e, R_A4, R_A4, 12, C64_SHIFT_LSR);
		c->slow[c->count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
	}
	if (store && rv_has(e, C64_OPEN_BUDGET) && !skip_gen)
		c->slow[c->count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
	unsigned base = a;
	if (rv_has(e, C64_BIASED)) {
		load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, bias));
		rv_alu(e, R_A4, 0, R_A4, a, 0);
		base = R_A4;
	}
	c64_deopt *point = &art->deopts[c->point];
	unsigned element = c->point && point[-1].reason == C64_DEOPT_MEMORY &&
						point[-1].instruction == p->origin;
	*point = (c64_deopt){.offset = rv_offset(e), .instruction = p->origin, .element = element,
						.access = p->access, .size = p->size, .reason = C64_DEOPT_MEMORY,
						.resume = C64_RESUME_GUEST_FAULT,
						.frontier = element ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
	if (store) {
		rv_put(e, rv_s(RV_STORE, width, base, b, disp));
		if (!skip_gen) {
			rv_shift_i(e, R_A4, effective, 12, C64_SHIFT_LSR);
			unsigned table = e->generation_reg;
			if (!table) {
				table = R_A0;
				load64(e, table, R_FRAME, offsetof(c64_native_frame, generations));
			}
			if (rv_has(e, C64_ZBA))
				rv_put(e, rv_scalar(RV_SH3ADD, R_A0, R_A4, table));
			else {
				rv_shift_i(e, R_A4, R_A4, 3, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 0, table, R_A4, 0);
			}
			store64(e, R_T4, R_A0, 0);
		}
		if (!e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
	} else {
		unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
		rv_put(e, rv_i(RV_LOAD, rd, width == 3 || e->signed_load[op] ? width : width + 4, base, disp));
	}
	rv_count(e, store ? offsetof(c64_native_frame, direct_stores) : offsetof(c64_native_frame, direct_loads));
	c->resume = rv_offset(e);
}

static bool reg_live_at(const rv_emitter *e, uint32_t op_idx, unsigned reg) {
	if (reg == e->generation_reg || reg == e->loop_flag_sreg || reg == e->page_base_reg)
		return true;
	const c64_ir *u = e->unit;
	for (uint32_t v = 0; v < u->values; ++v) {
		if (e->locations[v] != (int)reg || e->omit[v])
			continue;
		if (u->definitions[v] < op_idx && e->last[v] >= op_idx)
			return true;
	}
	return false;
}

/* Inline per-thread hi_tlb fast path for high-VA scalar accesses. Specializes
	load/store direction, width, signedness and register bindings at compile
	time, avoiding indirect trampoline calls and frame spills on hit. */
static bool emit_inline_hi_tlb(rv_emitter *e, const struct rv_cold_access *c, bool save_a4) {
	const c64_ir_op *p = &e->unit->ops[c->op];
	if (!e->chain || e->art->key.exact || !rv_has(e, C64_HI_VA) || e->stride_proven ||
		p->alignment != 1 || e->cold_count > 32 || e->art->word_count >= C64_CODE_WORDS - 256 ||
		e->art->reloc_count >= C64_RELOCS - 32)
		return false;
	bool store = p->tag == C64_IR_STORE;
	unsigned width = p->size == 8 ? 3u : p->size == 4 ? 2u : p->size == 2 ? 1u : 0u;
	bool save_a3 = reg_live_at(e, c->op, R_A3);
	c64_value base = e->address_base[c->op];
	c64_value addr_val = base ? base : p->a;
	int aloc = e->locations[addr_val - 1];
	int disp = e->displacement[c->op];
	unsigned addr_reg = R_A0;
	if (aloc > 0 && !disp && aloc != (int)R_A0 && aloc != (int)R_A3 && aloc != (int)R_A4 &&
		aloc != (int)R_T0) {
		addr_reg = (unsigned)aloc;
	} else {
		unsigned a = rv_input(e, addr_val, R_A0);
		if (a != R_A0 || disp)
			rv_addi(e, R_A0, a, disp);
	}
	if (save_a3)
		store64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
	uint32_t miss[8];
	unsigned nm = 0;
	if (p->size > 1 && !e->aligned[c->op]) {
		rv_addi(e, R_T0, addr_reg, (int)p->size - 1);
		rv_alu(e, R_T0, 4, R_T0, addr_reg, 0);
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
		miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, hi_tlb));
	miss[nm++] = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_shift_i(e, R_A3, addr_reg, 12, C64_SHIFT_LSR);
	rv_shift_i(e, R_T0, R_A3, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
	rv_shift_i(e, R_T0, R_T0, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
	rv_alu(e, R_A4, 0, R_A4, R_T0, 0);
	load64(e, R_T0, R_A4, offsetof(c64_hi_tlb_entry, tag));
	rv_shift_i(e, R_A3, R_A3, 2, C64_SHIFT_LSL);
	rv_put(e, rv_i(RV_IMM, R_A3, 6, R_A3, 3));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, store ? 1 : 2));
	miss[nm++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
	if (store) {
		load64(e, R_T0, R_FRAME, offsetof(c64_native_frame, reservation));
		uint32_t no_res = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, R_T0, (int)offsetof(c64_reservation, size)));
		miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		load64(e, R_T0, rv_ctx(e), offsetof(c64_guest_context, exclusive_address));
		miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_bind(e, no_res, rv_offset(e));
	}
	load64(e, R_T0, R_A4, offsetof(c64_hi_tlb_entry, host));
	rv_alu(e, R_T0, 0, R_T0, addr_reg, 0);
	if (store) {
		int bloc = e->locations[p->b - 1];
		unsigned val_reg;
		if (save_a4 && bloc == (int)R_A4) {
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
			val_reg = R_A4;
		} else if (save_a3 && bloc == (int)R_A3) {
			load64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
			val_reg = R_A3;
		} else if (bloc <= 0) {
			val_reg = rv_input(e, p->b, R_A4);
		} else {
			val_reg = (unsigned)bloc;
		}
		rv_put(e, rv_s(RV_STORE, width, R_T0, val_reg, 0));
		if (save_a3 && val_reg != R_A3)
			load64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
		if (save_a4 && val_reg != R_A4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
	} else {
		unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
		rv_put(e, rv_i(RV_LOAD, rd, width == 3 || e->signed_load[c->op] ? width : width + 4, R_T0, 0));
		if (save_a3 && rd != R_A3)
			load64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
		if (save_a4 && rd != R_A4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
	}
	rv_bind(e, rv_edge(e, rv_j(0, 0)), c->resume);
	uint32_t slow = rv_offset(e);
	for (unsigned k = 0; k < nm; ++k)
		rv_bind(e, miss[k], slow);
	if (save_a3)
		load64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
	if (save_a4)
		load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
	return true;
}

static void emit_slow_call(rv_emitter *e, uint32_t op_idx) {
	const c64_ir_op *p = &e->unit->ops[op_idx];
	store64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
	c64_value base = e->address_base[op_idx];
	unsigned a = rv_input(e, base ? base : p->a, R_A0);
	if (a != R_A0 || e->displacement[op_idx])
		rv_addi(e, R_A0, a, e->displacement[op_idx]);
	unsigned b = rv_input(e, p->b, R_A4);
	rv_move(e, R_A4, b);
	bool store = p->tag == C64_IR_STORE;
	rv_li(e, R_A3, p->size | (uint64_t)p->alignment << 8 | (uint64_t)store << 16);
	load64(e, R_T0, R_FRAME, offsetof(c64_native_frame, memory_slow));
	rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, 0));
	load64(e, R_A3, R_FRAME, offsetof(c64_native_frame, thunk_ret));
}

void rv_memory_cold(rv_emitter *e) {
	for (uint32_t i = 0; i < e->cold_count; ++i) {
		const struct rv_cold_access *c = &e->cold[i];
		const c64_ir_op *p = &e->unit->ops[c->op];
		c64_deopt *point = &e->art->deopts[c->point];
		point->slow = rv_offset(e);
		for (unsigned j = 0; j < c->count; ++j)
			rv_bind(e, c->slow[j], point->slow);
		bool save_a4 = !e->unit->vector_prefix && reg_live_at(e, c->op, R_A4);
		if (save_a4)
			store64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
		bool store = p->tag == C64_IR_STORE;
		(void)emit_inline_hi_tlb(e, c, save_a4);
		uint32_t out_of_aperture = UINT32_MAX;
		if (e->stride_proven) {
			c64_value base = e->address_base[c->op];
			unsigned a = rv_input(e, base ? base : p->a, R_A0);
			if (a != R_A0 || e->displacement[c->op])
				rv_addi(e, R_A0, a, e->displacement[c->op]);
			rv_shift_i(e, R_T0, R_A0, C64_APERTURE_BITS, C64_SHIFT_LSR);
			out_of_aperture = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if (c->q_dirty)
			rv_vector_cold_store(e, c->q_dirty);
		emit_slow_call(e, c->op);
		uint32_t ok = rv_edge(e, rv_b(0, R_A4, 0, 0));
		if (save_a4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
		point->recovery = rv_offset(e);
		rv_li(e, R_A0, C64_EXIT_FAULT | (uint64_t)p->origin << 8 | (uint64_t)c->fault << 16);
		rv_chain_fault(e, p, 0, c->f_dirty, c->f_double, c->flush_fflags);
		rv_bind(e, ok, rv_offset(e));
		if (c->commit) {
			/* Complete the remaining element (for paired stores) and straight-line
				base writeback on an executable-page write before refetching. */
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, stop));
			uint32_t clean = rv_edge(e, rv_b(0, R_A4, 0, 0));
			if (save_a4)
				load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
			uint32_t wb_start = c->resume;
			if (c->pair_second) {
				const struct rv_cold_access *c2 = &e->cold[c->pair_second];
				const c64_ir_op *p2 = &e->unit->ops[c2->op];
				emit_slow_call(e, c2->op);
				uint32_t ok2 = rv_edge(e, rv_b(0, R_A4, 0, 0));
				if (save_a4)
					load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
				rv_li(e, R_A0, C64_EXIT_FAULT | (uint64_t)p2->origin << 8 | (uint64_t)c2->fault << 16);
				rv_chain_fault(e, p2, 0, c2->f_dirty, c2->f_double, c2->flush_fflags);
				rv_bind(e, ok2, rv_offset(e));
				if (save_a4)
					load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
				wb_start = c2->resume;
			}
			for (uint32_t off = wb_start; off < c->commit; off += 4)
				rv_put(e, e->art->words[off / 4]);
			uint32_t next_op = c->op + 1;
			while (next_op < e->unit->count && e->unit->ops[next_op].origin == p->origin)
				++next_op;
			rv_fault_zext(e, next_op);
			rv_fault_defer_flags(e, c->op);
			rv_fault_const_writes(e, next_op);
			rv_vector_cold_state(e, 0, c->f_dirty, c->f_double, c->flush_fflags);
			rv_capsule_transfer(e, false);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - p->origin - 1));
			rv_li(e, R_A1, e->unit->origins[p->origin].pc.value + 4);
			rv_li(e, R_A2, e->unit->entry.value);
			rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)(p->origin + 1) << 8);
			rv_chain_return(e);
			rv_bind(e, clean, rv_offset(e));
		}
		if (c->q_loaded)
			rv_vector_cold_reload(e, c->q_loaded, c->q_size);
		else if (c->q_size)
			rv_put(e, rv_vset(c->q_size));
		if (save_a4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
		if (!store) {
			unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
			if (e->signed_load[c->op])
				rv_extend(e, rd, R_A0, 8u * p->size, true);
			else
				rv_move(e, rd, R_A0);
		}
		rv_bind(e, rv_edge(e, rv_j(0, 0)), c->resume);
		if (out_of_aperture != UINT32_MAX) {
			rv_bind(e, out_of_aperture, rv_offset(e));
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_chain_fault(e, p, c->q_dirty, c->f_dirty, c->f_double, c->flush_fflags);
		}
		if (c->bail != UINT32_MAX) {
			rv_bind(e, c->bail, rv_offset(e));
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_chain_fault(e, p, c->q_dirty, c->f_dirty, c->f_double, c->flush_fflags);
		}
	}
}

void rv_memory(rv_emitter *e, const c64_ir_op *p, unsigned a, unsigned b) {
	if (rv_has(e, C64_DIRECT_VA)) {
		direct_access(e, p, a, b);
		return;
	}
	c64_artifact *art = e->art;
	if (art->deopt_count == C64_DEOPTS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t index = art->deopt_count++, fault = e->faults++;
	c64_deopt *point = &art->deopts[index];
	bool store = p->tag == C64_IR_STORE;
	unsigned f = p->size == 8 ? 3u : p->size == 4 ? 2u : p->size == 2 ? 1u : 0u;
	bool sign = e->signed_load[p - e->unit->ops];
	unsigned load_f = f == 3 || sign ? f : f + 4;
	unsigned align = p->alignment > p->size ? p->alignment : p->size;
	uint32_t slow[10], n = 0;
	rv_move(e, R_A1, a);
	if (store)
		rv_move(e, R_A2, b);
	if (align > 1) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, (int)align - 1));
		slow[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	unsigned vmreg = e->chain ? R_A0 : R_T3;
	unsigned monitor = e->chain ? R_A4 : R_A5;
	unsigned generation = e->chain ? R_A3 : R_A6;
	unsigned output =
		!store && e->chain && e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
	load64(e, vmreg, R_FRAME, offsetof(c64_native_frame, vm));
	rv_shift_i(e, R_T0, R_A1, 12, C64_SHIFT_LSR);
	rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 63));
	rv_shift_i(e, R_T1, R_T1, 4, C64_SHIFT_LSL);
	rv_alu(e, R_T1, 0, R_T1, vmreg, 0);
	load64(e, R_A3, R_T1, offsetof(c64_vm, tlb) + offsetof(c64_tlb_entry, epoch));
	load64(e, R_A4, vmreg, offsetof(c64_vm, mapping_epoch));
	slow[n++] = rv_edge(e, rv_b(1, R_A3, R_A4, 0));
	load64(e, R_T2, R_T1, offsetof(c64_vm, tlb) + offsetof(c64_tlb_entry, page));
	slow[n++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
	load64(e, R_A3, R_T2, offsetof(c64_page, number));
	slow[n++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 6, R_T2, offsetof(c64_page, permissions)));
	if (store) {
		rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A3, C64_PERM_WRITE | C64_PERM_EXEC));
		rv_li(e, R_A4, C64_PERM_WRITE);
		slow[n++] = rv_edge(e, rv_b(1, R_A3, R_A4, 0));
		load64(e, monitor, vmreg, offsetof(c64_vm, monitor));
		slow[n++] = rv_edge(e, rv_b(0, monitor, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_A4, 6, monitor, offsetof(c64_reservation, size)));
		slow[n++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		load64(e, generation, vmreg, offsetof(c64_vm, mutation));
		rv_addi(e, generation, generation, 1);
		slow[n++] = rv_edge(e, rv_b(0, generation, 0, 0));
	} else {
		rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A3, C64_PERM_READ));
		slow[n++] = rv_edge(e, rv_b(0, R_A3, 0, 0));
	}
	rv_extend(e, R_A4, R_A1, 12, false);
	rv_alu(e, R_A4, 0, R_T2, R_A4, 0);
	unsigned element = index && art->deopts[index - 1].reason == C64_DEOPT_MEMORY &&
								art->deopts[index - 1].instruction == p->origin
							? 1u
							: 0u;
	*point = (c64_deopt){.offset = rv_offset(e),
						.instruction = p->origin,
						.access = p->access,
						.size = p->size,
						.element = element,
						.reason = C64_DEOPT_MEMORY,
						.resume = C64_RESUME_GUEST_FAULT,
						.frontier = element ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
	if (store) {
		rv_put(e, rv_s(RV_STORE, f, R_A4, R_A2, offsetof(c64_page, data)));
		store64(e, generation, vmreg, offsetof(c64_vm, mutation));
		store64(e, generation, R_T2, offsetof(c64_page, generation));
		store64(e, 0, rv_ctx(e), offsetof(c64_guest_context, exclusive_address));
	} else
		rv_put(e, rv_i(RV_LOAD, output, load_f, R_A4, offsetof(c64_page, data)));
	rv_count(e, offsetof(c64_native_frame, hits));
	uint32_t done = rv_edge(e, rv_j(0, 0));
	for (uint32_t i = 0; i < n; ++i)
		rv_bind(e, slow[i], rv_offset(e));
	point->slow = rv_offset(e);
	bool flush_fflags = e->fflags_pending || e->loop_defers_fflags;
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double, flush_fflags);
	rv_call_preserve(e, false);
	rv_move(e, R_A0, R_FRAME);
	rv_li(e, R_A3, (uint64_t)p->size | (uint64_t)p->alignment << 8 | (uint64_t)store << 16);
	load64(e, R_T0, R_FRAME, offsetof(c64_native_frame, slow));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	rv_call_preserve(e, true);
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, R_FRAME, offsetof(c64_native_frame, status)));
	uint32_t ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
	point->recovery = rv_offset(e);
	rv_li(e, R_A0, C64_EXIT_FAULT | (uint64_t)p->origin << 8 | (uint64_t)fault << 16);
	if (e->chain)
		rv_chain_fault(e, p, 0, 0, 0, false);
	else
		rv_leave(e);
	rv_bind(e, ok, rv_offset(e));
	if (e->q_loaded)
		rv_vector_cold_reload(e, e->q_loaded, (uint8_t)e->q_size);
	else if (e->q_size)
		rv_put(e, rv_vset(e->q_size));
	for (unsigned q = 0; q < 8; ++q)
		if (e->f_loaded & (1u << q)) {
			bool dbl = (e->f_double & (1u << q)) != 0;
			rv_put(e, rv_i(RV_FLOAD, 10u + q, dbl ? 3u : 2u, rv_ctx(e),
						(int)(offsetof(c64_guest_context, v) + q * sizeof(c64_vector128))));
		}
	if (sign)
		rv_extend(e, output, R_A0, 8u * p->size, true);
	else if (!store)
		rv_move(e, output, R_A0);
	rv_bind(e, done, rv_offset(e));
}
