#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"
#include "core/base/checked.h"

static_assert(sizeof(c64_tlb_entry) == 16 && offsetof(c64_tlb_entry, epoch) == 8);
static_assert(offsetof(c64_vm_hot, mapping_epoch) == 24 && offsetof(c64_vm_hot, mutation) == 32 &&
				offsetof(c64_vm_hot, monitor) == 40 && offsetof(c64_vm_hot, tlb) == 48);
static_assert(offsetof(c64_page, number) == 0 && offsetof(c64_page, generation) == 8 &&
				offsetof(c64_page, permissions) == 16 && offsetof(c64_page, data) < 2048);
static_assert(offsetof(c64_reservation, size) == 16);
static_assert(sizeof(((c64_vm_hot *)0)->tlb) / sizeof(c64_tlb_entry) == 64);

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
	if (e->cold_count == C64_FAULTS || e->faults == C64_FAULTS || art->deopt_count == C64_DEOPTS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t op = (uint32_t)(p - e->unit->ops);
	struct rv_cold_access *c = &e->cold[e->cold_count++];
	*c = (struct rv_cold_access){.op = op,
								.bail = UINT32_MAX,
								.misalign = UINT32_MAX,
								.q_dirty = e->q_dirty,
								.q_loaded = e->q_loaded,
								.f_dirty = e->f_dirty,
								.f_double = e->f_double,
								.q_size = (uint8_t)e->q_size,
								.vxrm_mode = e->vxrm_mode,
								.vset_word = e->vset_word,
								.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
								.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat};
	c->point = art->deopt_count++;
	c->fault = e->faults++;
	bool store = p->tag == C64_IR_STORE;
	bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !art->key.exact;
	unsigned width = p->size == 8 ? 3u : p->size == 4 ? 2u : p->size == 2 ? 1u : 0u;
	int disp = e->const_mem_active ? e->const_mem_disp : e->displacement[op];
	unsigned effective = a;
	bool guard_window = rv_has(e, C64_GUARD);
	c64_value addr_val = e->address_base[op] ? e->address_base[op] : p->a;
	bool addr_checked = guard_window && e->checked_val[addr_val - 1];
	if (guard_window && !e->guarded[op] && !addr_checked) {
		const c64_ir *u = e->unit;
		const c64_ir_op *adef = &u->ops[u->definitions[addr_val - 1]];
		if (adef->tag == C64_IR_AND && adef->a && adef->b) {
			const c64_ir_op *bdef = &u->ops[u->definitions[adef->b - 1]];
			if (e->checked_val[adef->a - 1] ||
				(bdef->tag == C64_IR_CONST && (bdef->imm >> rv_aperture_bits(e)) == 0))
				addr_checked = true;
		}
	}
	bool use_hi_win = !e->guarded[op] && !addr_checked &&
					rv_has(e, C64_HI_VA) && rv_has(e, C64_FAST_STORES) && !art->key.exact &&
					!(rv_has(e, C64_WIDE_APERTURE) && !rv_has(e, C64_BIASED));
	bool explicit_align = p->alignment > 1 && !e->aligned[op] && !e->const_mem_active;
	bool strict_align =
		rv_has(e, C64_STRICT_ALIGN) && p->size > 1 && !e->aligned[op] && !e->const_mem_active &&
		!explicit_align;
	bool need_eff_align = strict_align && ((disp & ((int)p->size - 1)) != 0);
	bool page_cross = store && !skip_gen && !explicit_align && p->size > 1 && !e->aligned[op];
	bool need_effective = (!e->guarded[op] && !guard_window && !use_hi_win) || explicit_align ||
							need_eff_align || page_cross || (store && !skip_gen);
	if (use_hi_win) {
		if (a == R_A0) {
			rv_move(e, R_T0, R_A0);
			e->t0_hi_live = false;
			a = R_T0;
			if (store && b == R_A0)
				b = R_T0;
		} else if (store && b == R_A0) {
			rv_move(e, R_T1, R_A0);
			b = R_T1;
		}
		e->a0_val = 0;
		effective = a;
	}
	if (disp && need_effective) {
		rv_addi(e, R_A0, a, disp);
		effective = R_A0;
	}
	if (!e->guarded[op] && !addr_checked && !use_hi_win) {
		rv_shift_i(e, R_A4, guard_window ? a : effective, rv_aperture_bits(e), C64_SHIFT_LSR);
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
			if (def->tag == C64_IR_AND && def->a && def->b) {
				const c64_ir_op *bdef = &u->ops[u->definitions[def->b - 1]];
				uint64_t hi_mask = UINT64_MAX << rv_aperture_bits(e);
				if (bdef->tag == C64_IR_CONST && (bdef->imm & hi_mask) == hi_mask)
					e->checked_val[def->a - 1] = true;
			}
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
			c->may_be_high = true;
		}
		if (p->size > 1 && !rv_has(e, C64_GUARD)) {
			rv_addi(e, R_A4, effective, p->size - 1);
			rv_shift_i(e, R_A4, R_A4, rv_aperture_bits(e), C64_SHIFT_LSR);
			c->slow[c->count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
			c->may_be_high = true;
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
	if (strict_align) {
		unsigned chk = need_eff_align ? effective : a;
		rv_put(e, rv_i(RV_IMM, R_A4, 7, chk, (int)p->size - 1));
		c->misalign = rv_edge(e, rv_b(1, R_A4, 0, 0));
	}
	unsigned base = a;
	if (use_hi_win) {
		uint8_t base_gpr = 32;
		if (!e->const_mem_active && addr_val) {
			const c64_ir_op *adef = &e->unit->ops[e->unit->definitions[addr_val - 1]];
			if (adef->tag == C64_IR_IMPORT && adef->type == C64_I64 &&
				e->gpr_val[adef->reg] == addr_val)
				base_gpr = (uint8_t)adef->reg;
		}
		unsigned hit = 2u;
		if (!e->const_mem_active && disp >= 0) {
			for (unsigned k = 0; k < 2u; ++k) {
				if (e->hi_win_cache_reg[k] &&
					((addr_val && addr_val == e->hi_win_cached_val[k]) ||
					(base_gpr < 32 && base_gpr == e->hi_win_cached_gpr[k]))) {
					hit = k;
					break;
				}
			}
		}
		if (hit < 2u) {
			base = e->hi_win_cache_reg[hit];
			e->hi_win_cache_lru = (uint8_t)(hit ^ 1u);
		} else {
			unsigned tbl = e->hi_win_reg;
			rv_shift_i(e, R_A4, a, C64_HI_WIN_SHIFT, C64_SHIFT_LSR);
			rv_shift_i(e, R_A0, R_A4, C64_HI_WIN_BITS, C64_SHIFT_LSR);
			c->slow[c->count++] = rv_edge(e, rv_b(1, R_A0, 0, 0));
			if (!tbl) {
				load64(e, R_A0, R_FRAME, RV_HI_WIN_OFF);
				tbl = R_A0;
			}
			if (rv_has(e, C64_ZBA))
				rv_put(e, rv_scalar(RV_SH3ADD, R_A0, R_A4, tbl));
			else {
				rv_shift_i(e, R_A4, R_A4, 3, C64_SHIFT_LSL);
				rv_alu(e, R_A0, 0, tbl, R_A4, 0);
			}
			load64(e, R_A4, R_A0, 0);
			if (e->hi_win_cache_reg[0] && !e->const_mem_active && addr_val) {
				unsigned slot = e->hi_win_cache_reg[1] ? e->hi_win_cache_lru : 0u;
				rv_alu(e, e->hi_win_cache_reg[slot], 0, a, R_A4, 0);
				base = e->hi_win_cache_reg[slot];
				e->hi_win_cached_val[slot] = addr_val;
				e->hi_win_cached_gpr[slot] = base_gpr;
				e->hi_win_cache_lru = (uint8_t)(slot ^ 1u);
				c->clear_hi_win_cache = (uint8_t)(slot + 1u);
			} else {
				rv_alu(e, R_A4, 0, a, R_A4, 0);
				base = R_A4;
			}
		}
	} else if (rv_has(e, C64_BIASED)) {
		if (e->bias_reg) {
			rv_alu(e, R_A4, 0, e->bias_reg, a, 0);
		} else {
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, bias));
			rv_alu(e, R_A4, 0, R_A4, a, 0);
		}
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
	if (reg == e->generation_reg || reg == e->bias_reg || reg == e->hi_win_reg ||
		reg == e->hi_win_cache_reg[0] || reg == e->hi_win_cache_reg[1] ||
		reg == e->loop_flag_sreg || reg == e->page_base_reg)
		return true;
	for (unsigned k = 0; k < e->loop_const_count; ++k)
		if (reg == e->loop_const[k].reg)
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
		p->alignment != 1 || e->art->word_count >= C64_CODE_WORDS - 160 ||
		e->art->reloc_count >= C64_RELOCS - 24)
		return false;
	bool store = p->tag == C64_IR_STORE;
	unsigned width = p->size == 8 ? 3u : p->size == 4 ? 2u : p->size == 2 ? 1u : 0u;
	c64_value base = e->address_base[c->op];
	c64_value addr_val = base ? base : p->a;
	int aloc = e->locations[addr_val - 1];
	int disp = e->displacement[c->op];
	unsigned addr_reg = R_A0;
	if (aloc > 0 && !disp && aloc != (int)R_A0 && aloc != (int)R_A4 && aloc != (int)R_T0 &&
		aloc != (int)R_T1) {
		addr_reg = (unsigned)aloc;
	} else {
		unsigned a = rv_input(e, addr_val, R_A0);
		if (a != R_A0 || disp)
			rv_addi(e, R_A0, a, disp);
	}
	uint32_t miss[8];
	unsigned nm = 0;
	if (p->size > 1 && !e->aligned[c->op]) {
		if (rv_has(e, C64_STRICT_ALIGN)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, addr_reg, (int)p->size - 1));
			miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		rv_addi(e, R_T0, addr_reg, (int)p->size - 1);
		rv_alu(e, R_T0, 4, R_T0, addr_reg, 0);
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
		miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, hi_tlb));
	miss[nm++] = rv_edge(e, rv_b(0, R_A4, 0, 0));
	rv_shift_i(e, R_T1, addr_reg, 12, C64_SHIFT_LSR);
	rv_shift_i(e, R_T0, R_T1, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
	rv_shift_i(e, R_T0, R_T0, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
	rv_alu(e, R_A4, 0, R_A4, R_T0, 0);
	load64(e, R_T0, R_A4, offsetof(c64_hi_tlb_entry, tag));
	rv_shift_i(e, R_T1, R_T1, C64_HI_TAG_SHIFT, C64_SHIFT_LSL);
	rv_put(e, rv_i(RV_IMM, R_T1, 6, R_T1, store ? C64_HI_FAST_WRITE : C64_HI_READ));
	rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, ~(store ? C64_HI_READ : C64_HI_FAST_WRITE)));
	miss[nm++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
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
		} else if (bloc <= 0) {
			val_reg = rv_input(e, p->b, R_A4);
		} else {
			val_reg = (unsigned)bloc;
		}
		rv_put(e, rv_s(RV_STORE, width, R_T0, val_reg, 0));
		if (save_a4 && val_reg != R_A4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
	} else {
		unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
		rv_put(e, rv_i(RV_LOAD, rd, width == 3 || e->signed_load[c->op] ? width : width + 4, R_T0, 0));
		if (save_a4 && rd != R_A4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
	}
	rv_bind(e, rv_edge(e, rv_j(0, 0)), c->resume);
	uint32_t slow = rv_offset(e);
	for (unsigned k = 0; k < nm; ++k)
		rv_bind(e, miss[k], slow);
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

/* Out-of-line byte-wise Direct-VA handler for unaligned accesses on hosts where
	hardware misaligned loads/stores trap to M-mode firmware. Verifies aperture,
	single-page containment, and direct.permissions[] before touching memory so
	the byte sequence cannot fault and needs no extra deopt points. */
static void emit_inline_strict_align(rv_emitter *e, const struct rv_cold_access *c,
									uint32_t *miss_out, unsigned *miss_count_out) {
	*miss_count_out = 0;
	const c64_ir_op *p = &e->unit->ops[c->op];
	bool store = p->tag == C64_IR_STORE;
	bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
	if (e->art->key.exact || (store && !skip_gen) || p->alignment > 1 ||
		e->art->word_count >= C64_CODE_WORDS - 80 || e->art->reloc_count >= C64_RELOCS - 16) {
		miss_out[(*miss_count_out)++] = c->misalign;
		return;
	}
	rv_bind(e, c->misalign, rv_offset(e));
	c64_value base = e->address_base[c->op];
	unsigned a = rv_input(e, base ? base : p->a, R_T1);
	if (a != R_T1 || e->displacement[c->op])
		rv_addi(e, R_T1, a, e->displacement[c->op]);
	/* Verify in-aperture and single-page containment. */
	rv_shift_i(e, R_T0, R_T1, rv_aperture_bits(e), C64_SHIFT_LSR);
	miss_out[(*miss_count_out)++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	rv_addi(e, R_T0, R_T1, (int)p->size - 1);
	rv_alu(e, R_T0, 4, R_T0, R_T1, 0);
	if (rv_has(e, C64_ZBS))
		rv_put(e, rv_scalar(RV_BEXTI, R_T0, R_T0, 12));
	else
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
	miss_out[(*miss_count_out)++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	/* Verify page permission in direct.permissions[] before byte-wise access. */
	load64(e, R_A0, R_FRAME, offsetof(c64_native_frame, vm));
	load64(e, R_A0, R_A0, offsetof(c64_vm_hot, direct.permissions));
	miss_out[(*miss_count_out)++] = rv_edge(e, rv_b(0, R_A0, 0, 0));
	rv_shift_i(e, R_T0, R_T1, 12, C64_SHIFT_LSR);
	rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
	rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, 0));
	if (store) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_WRITE | C64_PERM_EXEC));
		rv_addi(e, R_A0, 0, C64_PERM_WRITE);
		miss_out[(*miss_count_out)++] = rv_edge(e, rv_b(1, R_T0, R_A0, 0));
	} else {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ));
		miss_out[(*miss_count_out)++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
	}
	if (rv_has(e, C64_BIASED)) {
		if (e->bias_reg) {
			rv_alu(e, R_T1, 0, R_T1, e->bias_reg, 0);
		} else {
			load64(e, R_T0, R_FRAME, offsetof(c64_native_frame, bias));
			rv_alu(e, R_T1, 0, R_T1, R_T0, 0);
		}
	}
	if (store) {
		unsigned val = rv_input(e, p->b, R_A0);
		rv_put(e, rv_s(RV_STORE, 0, R_T1, val, 0));
		for (unsigned k = 1; k < p->size; ++k) {
			rv_shift_i(e, R_T0, val, k * 8u, C64_SHIFT_LSR);
			rv_put(e, rv_s(RV_STORE, 0, R_T1, R_T0, (int)k));
		}
		if (!e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
	} else {
		rv_put(e, rv_i(RV_LOAD, R_A0, 4, R_T1, 0));
		for (unsigned k = 1; k < p->size; ++k) {
			bool sign_top = (k == p->size - 1u) && p->size < 8u && e->signed_load[c->op];
			rv_put(e, rv_i(RV_LOAD, R_T0, sign_top ? 0u : 4u, R_T1, (int)k));
			rv_shift_i(e, R_T0, R_T0, k * 8u, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
		}
		unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
		rv_move(e, rd, R_A0);
	}
	rv_bind(e, rv_edge(e, rv_j(0, 0)), c->resume);
}

void rv_memory_cold(rv_emitter *e) {
	for (uint32_t i = 0; i < e->cold_count; ++i) {
		const struct rv_cold_access *c = &e->cold[i];
		const c64_ir_op *p = &e->unit->ops[c->op];
		c64_deopt *point = &e->art->deopts[c->point];
		uint32_t misalign_miss[6];
		unsigned misalign_miss_count = 0;
		if (c->misalign != UINT32_MAX)
			emit_inline_strict_align(e, c, misalign_miss, &misalign_miss_count);
		point->slow = rv_offset(e);
		for (unsigned j = 0; j < misalign_miss_count; ++j)
			rv_bind(e, misalign_miss[j], point->slow);
		for (unsigned j = 0; j < c->count; ++j)
			rv_bind(e, c->slow[j], point->slow);
		bool save_a4 = !e->unit->vector_prefix && reg_live_at(e, c->op, R_A4);
		if (save_a4)
			store64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
		bool store = p->tag == C64_IR_STORE;
		if (c->may_be_high)
			(void)emit_inline_hi_tlb(e, c, save_a4);
		uint32_t out_of_aperture = UINT32_MAX;
		if (e->stride_proven) {
			c64_value base = e->address_base[c->op];
			unsigned a = rv_input(e, base ? base : p->a, R_A0);
			if (a != R_A0 || e->displacement[c->op])
				rv_addi(e, R_A0, a, e->displacement[c->op]);
			rv_shift_i(e, R_T0, R_A0, rv_aperture_bits(e), C64_SHIFT_LSR);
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
		rv_chain_fault(e, p, 0, c->f_dirty, c->f_double, c->flush_fflags, c->flush_vxsat);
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
				rv_chain_fault(e, p2, 0, c2->f_dirty, c2->f_double, c2->flush_fflags, c2->flush_vxsat);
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
			rv_vector_cold_state(e, 0, c->f_dirty, c->f_double, c->flush_fflags, c->flush_vxsat);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - p->origin - 1));
			rv_li(e, R_A0, C64_EXIT_BLOCK | (uint64_t)(p->origin + 1) << 8);
			rv_cold_return_written(e, e->unit->origins[p->origin].pc.value + 4, false, next_op);
			rv_bind(e, clean, rv_offset(e));
		}
		rv_vector_cold_reload(e, c->q_loaded, c->q_size, c->vset_word, c->vxrm_mode, false);
		if (save_a4)
			load64(e, R_A4, R_FRAME, offsetof(c64_native_frame, slots) + 183 * 8);
		if (!store) {
			unsigned rd = e->locations[p->dst - 1] > 0 ? (unsigned)e->locations[p->dst - 1] : R_A0;
			if (e->signed_load[c->op])
				rv_extend(e, rd, R_A0, 8u * p->size, true);
			else
				rv_move(e, rd, R_A0);
		}
		if (c->clear_hi_win_cache && e->hi_win_cache_reg[c->clear_hi_win_cache - 1u])
			rv_move(e, e->hi_win_cache_reg[c->clear_hi_win_cache - 1u], R_ZERO);
		rv_bind(e, rv_edge(e, rv_j(0, 0)), c->resume);
		if (out_of_aperture != UINT32_MAX) {
			rv_bind(e, out_of_aperture, rv_offset(e));
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_chain_fault(e, p, c->q_dirty, c->f_dirty, c->f_double, c->flush_fflags,
							c->flush_vxsat);
		}
		if (c->bail != UINT32_MAX) {
			rv_bind(e, c->bail, rv_offset(e));
			rv_li(e, R_A0, C64_GUARD_EXIT);
			rv_chain_fault(e, p, c->q_dirty, c->f_dirty, c->f_double, c->flush_fflags,
							c->flush_vxsat);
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
	load64(e, R_A3, R_T1, offsetof(c64_vm_hot, tlb) + offsetof(c64_tlb_entry, epoch));
	load64(e, R_A4, vmreg, offsetof(c64_vm_hot, mapping_epoch));
	slow[n++] = rv_edge(e, rv_b(1, R_A3, R_A4, 0));
	load64(e, R_T2, R_T1, offsetof(c64_vm_hot, tlb) + offsetof(c64_tlb_entry, page));
	slow[n++] = rv_edge(e, rv_b(0, R_T2, 0, 0));
	load64(e, R_A3, R_T2, offsetof(c64_page, number));
	slow[n++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
	rv_put(e, rv_i(RV_LOAD, R_A3, 6, R_T2, offsetof(c64_page, permissions)));
	if (store) {
		rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A3, C64_PERM_WRITE | C64_PERM_EXEC));
		rv_li(e, R_A4, C64_PERM_WRITE);
		slow[n++] = rv_edge(e, rv_b(1, R_A3, R_A4, 0));
		load64(e, monitor, vmreg, offsetof(c64_vm_hot, monitor));
		slow[n++] = rv_edge(e, rv_b(0, monitor, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_A4, 6, monitor, offsetof(c64_reservation, size)));
		slow[n++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
		load64(e, generation, vmreg, offsetof(c64_vm_hot, mutation));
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
		store64(e, generation, vmreg, offsetof(c64_vm_hot, mutation));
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
	bool flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat;
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double, flush_fflags, flush_vxsat);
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
		rv_chain_fault(e, p, 0, 0, 0, false, false);
	else
		rv_leave(e);
	rv_bind(e, ok, rv_offset(e));
	rv_vector_cold_reload(e, e->q_loaded, (uint8_t)e->q_size, e->vset_word, e->vxrm_mode,
							flush_vxsat);
	rv_vector_cold_f_reload(e);
	if (sign)
		rv_extend(e, output, R_A0, 8u * p->size, true);
	else if (!store)
		rv_move(e, output, R_A0);
	rv_bind(e, done, rv_offset(e));
}
