#include "compile/backend/rv64/emitter.h"

typedef struct {
	uint32_t edge[8];
	unsigned count;
	uint32_t probe, resume;
	bool bounded;
} misses;
static void reject(rv_emitter *e, misses *m, unsigned f, unsigned a, unsigned b) {
	m->edge[m->count++] = rv_edge(e, rv_b(f, a, b, 0));
}
static void trampoline_call(rv_emitter *e, unsigned scratch, int slot) {
	rv_put(e, rv_i(RV_LOAD, scratch, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
	rv_put(e, rv_i(RV_JALR, R_T0, 0, scratch, slot));
}
static void bind_misses(rv_emitter *e, const misses *m) {
	if (m->resume) {
		rv_bind(e, m->probe, rv_offset(e));
		trampoline_call(e, R_T0, m->bounded ? RV_CHAIN_BOUNDED : RV_CHAIN_PROBE);
		rv_bind(e, rv_edge(e, rv_j(0, 0)), m->resume);
	}
	for (unsigned i = 0; i < m->count; ++i)
		rv_bind(e, m->edge[i], rv_offset(e));
}
void rv_tail_leave(rv_emitter *e, unsigned kind, bool known, uint64_t pc) {
	rv_capsule_transfer(e, false);
	if (known)
		rv_li(e, R_A1, pc);
	rv_li(e, R_A2, e->unit->entry.value);
	rv_li(e, R_A0, kind | (uint64_t)e->unit->instructions << 8);
	rv_chain_return(e);
}

/* t1 retains the validated cell, t2 its trusted RX entry. The table belongs
	to this engine/profile. Mapping changes clear it before re-entering RX. */
static c64_direct_link *lookup(rv_emitter *e, misses *m, bool known, uint64_t pc,
								bool check_irq) {
	if (known) {
		if (e->art->link_count == C64_LINKS) {
			e->status = C64_ERR_CAPACITY;
			return nullptr;
		}
		unsigned index = e->art->link_count++;
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {pc}, .address = rv_offset(e)};
		e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
		e->edge_path[index].admit = e->art->reloc_count;
		reject(e, m, 4, R_T0, 0);
		e->edge_path[index].ready = rv_offset(e);
		return l;
	}
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
	/* Compute the two halves of rv_chain_slot independently. */
	rv_shift_i(e, R_T0, R_A1, 64 - 2 * RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_A1, 64 - RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_alu(e, R_T2, 4, R_T2, R_T0, 0);
	rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, RV_CHAIN_SET_SHIFT, C64_SHIFT_LSL);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, pc)));
	m->bounded = !rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ);
	if (m->bounded) {
		/* One measured branch handles a tag miss or a short slice.
			The stub can recognize a primary hit by the tag in t2. */
		rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
		rv_alu(e, R_A4, 4, R_T2, R_A1, 0);
		rv_alu(e, R_T0, 6, R_T0, R_A4, 0);
		m->probe = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else
		m->probe = rv_edge(e, rv_b(1, R_T2, R_A1, 0));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	m->resume = rv_offset(e);
	reject(e, m, 0, R_T2, 0);
	if (check_irq && rv_has(e, C64_ASYNC_IRQ))
		reject(e, m, 0, R_T3, 0);
	/* The owner validated each populated cell's source page in this mapping
		and code epoch. Both memory tiers stop the native chain on an executable
		write. The next entry validates the new epoch before another edge runs. */
	return nullptr;
}

static void link_budget(rv_emitter *e, unsigned index, bool check_irq) {
	if (rv_has(e, C64_ASYNC_IRQ)) {
		if (!check_irq)
			return;
		e->edge_path[index].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
	} else if (!rv_has(e, C64_OPEN_BUDGET)) {
		rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
		e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else
		return;
	e->edge_path[index].has_budget_miss = true;
}

static void inline_jump(rv_emitter *e) {
	rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
}

/* Direct BL and every BLR hit use the same stack discipline. A direct
	compact call gets patched to JAL ra. Other calls already have t2. */
static void emit_call(rv_emitter *e, c64_direct_link *link, bool direct) {
	if (e->art->link_count == C64_LINKS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	bool split_cold = e->chain && !e->art->key.exact;
	uint32_t push = rv_offset(e);
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, floor)));
	uint32_t full = rv_edge(e, rv_b(0, R_SP, R_T1, 0));
	rv_addi(e, R_SP, R_SP, -16);
	rv_put(e, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
	if (split_cold)
		rv_put(e, rv_s(RV_STORE, 3, R_SP, rv_core[30], 8));
	if (link)
		link->jump = rv_offset(e);
	if (direct) {
		link->address = link->jump;
		unsigned index = (unsigned)(link - e->art->links);
		e->edge_path[index].dispatch = rv_edge(e, rv_j(R_RA, 0));
	} else
		rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T2, 0));

	/* RET supplies its actual target in a1. Preserve its a0/a2 exit
		information through a mismatch or a bounded admission failure. */
	rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
	uint64_t expected = e->unit->term.next.value;
	if (split_cold) {
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_SP, 8));
		rv_addi(e, R_SP, R_SP, 16);
	} else {
		rv_addi(e, R_SP, R_SP, 16);
		rv_li(e, R_T1, expected);
	}
	uint32_t mismatch = rv_edge(e, rv_b(1, R_A1, R_T1, 0));
	rv_count(e, offsetof(c64_native_frame, ras_hits));
	misses ret = {0};
	if (!e->art->key.exact && rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES)) {
		unsigned index = e->art->link_count++;
		if (!rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			reject(e, &ret, 1, R_T0, 0);
		}
		e->art->links[index] = (c64_direct_link){
			.target = {expected}, .address = rv_offset(e), .jump = rv_offset(e)};
		inline_jump(e);
		e->edge_path[index].kind = C64_EXIT_BRANCH;
		e->edge_path[index].local = e->unit->instructions;
		if (split_cold) {
			e->call_cold.active = true;
			e->call_cold.push = push;
			e->call_cold.full = full;
			e->call_cold.mismatch = mismatch;
			e->call_cold.has_ret_miss = ret.count != 0;
			e->call_cold.ret_miss = ret.count ? ret.edge[0] : 0;
			return;
		}
	} else {
		c64_direct_link *continuation = lookup(e, &ret, true, expected, true);
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		if (continuation)
			continuation->jump = rv_offset(e);
		rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
	}
	rv_bind(e, mismatch, rv_offset(e));
	rv_count(e, offsetof(c64_native_frame, ras_mismatches));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
	rv_put(e, rv_i(RV_JALR, 0, 0, R_T1, 0));
	if (ret.count) {
		bind_misses(e, &ret);
		rv_count(e, offsetof(c64_native_frame, chain_misses));
		if (rv_no_budget_count(e)) {
			rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
			rv_li(e, R_A2, 0);
		}
		rv_chain_return(e);
	}
	rv_bind(e, full, rv_offset(e));
	rv_count(e, offsetof(c64_native_frame, ras_overflows));
	trampoline_call(e, R_T1, RV_SHADOW_COMPACT);
	rv_bind(e, rv_edge(e, rv_j(0, 0)), push);
}

void rv_tail_cold(rv_emitter *e) {
	const c64_ir *u = e->unit;
	if (e->call_cold.active) {
		rv_bind(e, e->call_cold.mismatch, rv_offset(e));
		rv_count(e, offsetof(c64_native_frame, ras_mismatches));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		rv_put(e, rv_i(RV_JALR, 0, 0, R_T1, 0));
		if (e->call_cold.has_ret_miss) {
			rv_bind(e, e->call_cold.ret_miss, rv_offset(e));
			rv_count(e, offsetof(c64_native_frame, chain_misses));
			if (rv_no_budget_count(e)) {
				rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
				rv_li(e, R_A2, 0);
			}
			rv_chain_return(e);
		}
		rv_bind(e, e->call_cold.full, rv_offset(e));
		rv_count(e, offsetof(c64_native_frame, ras_overflows));
		trampoline_call(e, R_T1, RV_SHADOW_COMPACT);
		rv_bind(e, rv_edge(e, rv_j(0, 0)), e->call_cold.push);
	}
	if (e->loop_irq_cold.active) {
		rv_bind(e, e->loop_irq_cold.low_br, rv_offset(e));
		uint32_t stay = rv_edge(e, rv_b(e->loop_irq_cold.f_stay, e->loop_irq_cold.value,
										e->loop_irq_cold.right, 0));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), e->loop_irq_cold.exit_off);
		rv_bind(e, stay, rv_offset(e));
		rv_adjust_count(e, offsetof(c64_native_frame, chain_hits), -1);
		if (e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
		uint64_t zext_low = e->deferred_zext;
		while (zext_low) {
			unsigned g = (unsigned)__builtin_ctzll(zext_low);
			unsigned r = e->art->host[g];
			rv_extend(e, r, r, 32, false);
			zext_low &= zext_low - 1u;
		}
		if (e->loop_irq_cold.defer_after_loop)
			rv_defer_flags(e, &u->ops[e->flag_op]);
		if (e->loop_q_pin || e->loop_f_pin || e->loop_defers_fflags || e->loop_defers_vxsat)
			rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
								e->fflags_pending || e->loop_defers_fflags,
								e->vxsat_pending || e->loop_defers_vxsat);
		if (e->fcmp_fused && (!rv_has(e, C64_ASYNC_IRQ) ||
			!rv_has(e, e->loop_irq_cold.taken ? C64_DEAD_TAKEN : C64_DEAD_NEXT)))
			rv_v_materialize_fcmp_nzcv(e, e->fcmp_rn, e->fcmp_rm, e->fcmp_fmt, e->fcmp_zero);
		rv_count(e, offsetof(c64_native_frame, chain_misses));
		rv_tail_leave(e, e->loop_irq_cold.taken ? C64_EXIT_BRANCH : C64_EXIT_BLOCK, true,
					u->entry.value);
	}
	if (e->pic_cold.active && e->pic_cold.shared) {
		rv_bind(e, e->pic_cold.refill, rv_offset(e));
		/* Bimorphic slot 1 (cell[1], offset +64) with RVWMO syntactic address dependency
			and independent jr t2 for BR so bimorphic targets avoid BTB aliasing. */
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 80)); /* cell[1].pc */
		rv_alu(e, R_T0, 4, R_T0, R_A1, 0);           /* xor t0, t0, a1 */
		uint32_t pic_miss1 = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_alu(e, R_T1, 0, R_T1, R_T0, 0);           /* syntactic address dep */
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 72)); /* cell[1].entry */
		uint32_t null_miss1 = rv_edge(e, rv_b(0, R_T2, 0, 0));
		if (e->pic_cold.call)
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->pic_cold.hit);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		rv_bind(e, pic_miss1, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 80)); /* cell[1].pc == 1 means unfilled slot(s) */
		rv_addi(e, R_T0, R_T0, -1);
		uint32_t do_fill = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_bind(e, e->pic_cold.null_miss, rv_offset(e));
		rv_bind(e, null_miss1, rv_offset(e));
		misses cold_miss = {0};
		(void)lookup(e, &cold_miss, false, 0, false);
		if (e->pic_cold.call)
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->pic_cold.hit);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		if (cold_miss.resume) {
			rv_bind(e, cold_miss.probe, rv_offset(e));
			trampoline_call(e, R_T0, RV_CHAIN_PROBE);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), cold_miss.resume);
		}
		rv_bind(e, do_fill, rv_offset(e));
		rv_li(e, R_A2, u->entry.value);
		rv_li(e, R_A0, C64_PIC_MEGA_EXIT | (uint64_t)u->instructions << 8);
		rv_chain_return(e);
		if (e->pic_cold.has_irq_miss)
			rv_bind(e, e->pic_cold.irq_miss, rv_offset(e));
		for (unsigned mi = 0; mi < cold_miss.count; ++mi)
			rv_bind(e, cold_miss.edge[mi], rv_offset(e));
		rv_li(e, R_A2, u->entry.value);
		rv_li(e, R_A0, e->pic_cold.kind | (uint64_t)u->instructions << 8);
		rv_chain_return(e);
	} else if (e->pic_cold.active) {
		rv_bind(e, e->pic_cold.refill, rv_offset(e));
		/* Cold PIC warmup/megamorphic transition: R_T1 = &cell, R_A1 = target. */
		rv_move(e, R_A0, R_T1);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A0, 0)); /* cell->count */
		rv_addi(e, R_T2, R_T0, -8);
		uint32_t go_mega = rv_edge(e, rv_b(5, R_T2, 0, 0)); /* count >= 8 */
		misses cold_miss = {0};
		if (rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
			trampoline_call(e, R_T0, RV_CHAIN_LOOKUP);
			reject(e, &cold_miss, 0, R_T2, 0);
		} else {
			(void)lookup(e, &cold_miss, false, 0, false);
		}
		trampoline_call(e, R_T1, RV_CHAIN_REFILL);
		if (e->pic_cold.call)
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->pic_cold.hit);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		if (cold_miss.resume) {
			rv_bind(e, cold_miss.probe, rv_offset(e));
			trampoline_call(e, R_T0, cold_miss.bounded ? RV_CHAIN_BOUNDED : RV_CHAIN_PROBE);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), cold_miss.resume);
		}
		rv_bind(e, go_mega, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T2, 6, R_A0, 44)); /* c64_bound_link.orig_word (mega patched flag) */
		uint32_t already_mega = rv_edge(e, rv_b(1, R_T2, 0, 0));
		rv_li(e, R_A2, u->entry.value);
		rv_li(e, R_A0, C64_PIC_MEGA_EXIT | (uint64_t)u->instructions << 8);
		rv_chain_return(e);
		rv_bind(e, already_mega, rv_offset(e));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), e->pic_cold.mega);
		if (e->pic_cold.has_probe) {
			rv_bind(e, e->pic_cold.probe, rv_offset(e));
			trampoline_call(e, R_T0,
							!rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ) ? RV_CHAIN_BOUNDED
																		: RV_CHAIN_PROBE);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), e->pic_cold.resume);
		}
		if (e->pic_cold.has_irq_miss)
			rv_bind(e, e->pic_cold.irq_miss, rv_offset(e));
		rv_bind(e, e->pic_cold.miss, rv_offset(e));
		for (unsigned mi = 0; mi < cold_miss.count; ++mi)
			rv_bind(e, cold_miss.edge[mi], rv_offset(e));
		rv_li(e, R_A2, u->entry.value);
		rv_li(e, R_A0, e->pic_cold.kind | (uint64_t)u->instructions << 8);
		rv_chain_return(e);
	}
}

void rv_tail_edge(rv_emitter *e, unsigned kind, bool known, uint64_t pc, bool call) {
	const c64_ir *u = e->unit;
	misses miss = {0};
	unsigned effects = c64_opcode_metadata(u->origins[u->instructions - 1].opcode)->effects;
	if ((effects & C64_EFFECT_WRITE) &&
		!(e->cold_count && e->cold[e->cold_count - 1].commit && rv_has(e, C64_DIRECT_VA))) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, stop)));
		reject(e, &miss, 1, R_T0, 0);
	}
	if (known && pc == u->entry.value && !call) {
		if (rv_has(e, C64_ASYNC_IRQ)) {
			reject(e, &miss, 0, R_T3, 0);
		} else if (!rv_has(e, C64_OPEN_BUDGET)) {
			rv_addi(e, R_T0, R_T3, -(int)u->instructions);
			reject(e, &miss, 4, R_T0, 0);
		}
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), e->loop);
	} else if (known && !call &&
				(rv_has(e, C64_OPEN_BUDGET) ||
				(rv_has(e, C64_FAST_STORES) && !e->art->key.exact))) {
		if (e->art->link_count == C64_LINKS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		unsigned index = e->art->link_count++;
		unsigned hint = pc == u->term.target.value || u->term.tag == C64_FALLTHROUGH ?
						C64_DEAD_TAKEN : C64_DEAD_NEXT;
		if (e->edge_flags) {
			if (rv_has(e, hint)) {
				e->art->deferred_edges |= 1u << index;
				e->edge_path[index].flag_op = e->flag_op;
			} else
				rv_defer_flags(e, &u->ops[e->flag_op]);
		}
		rv_capsule_transfer(e, false);
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		link_budget(e, index, pc <= u->entry.value);
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {pc}, .address = rv_offset(e), .jump = rv_offset(e)};
		if (!e->art->key.exact && !rv_has(e, C64_ASYNC_IRQ) &&
			!(e->art->deferred_edges & (1u << index))) {
			/* An unresolved edge reads its mutable target directly. The
				publisher can still replace the first word with a same-slab JAL. */
			inline_jump(e);
		} else
			e->edge_path[index].dispatch = rv_edge(e, rv_j(0, 0));
		e->edge_path[index].kind = kind;
		e->edge_path[index].local = u->instructions;
	} else if (known && call && !e->art->key.exact &&
				rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES)) {
		if (e->art->link_count + 2 > C64_LINKS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		unsigned index = e->art->link_count++;
		if (e->edge_flags) {
			if (rv_has(e, C64_DEAD_TAKEN)) {
				e->art->deferred_edges |= 1u << index;
				e->edge_path[index].flag_op = e->flag_op;
			} else
				rv_defer_flags(e, &u->ops[e->flag_op]);
		}
		rv_capsule_transfer(e, false);
		link_budget(e, index, true);
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {pc}};
		e->edge_path[index].kind = kind;
		e->edge_path[index].local = u->instructions;
		emit_call(e, l, true);
	} else if (!known && !e->art->key.exact && rv_has(e, C64_OPEN_BUDGET | C64_SINGLE_PIC) &&
				e->art->link_count + (call ? 2u : 1u) <= C64_LINKS) {
		/* Two-slot bimorphic inline cache (PIC) for indirect BR/BLR with
			1-time self-patching J bypass straight to megamorphic lookup after 8 misses. */
		rv_capsule_transfer(e, false);
		bool has_irq = rv_has(e, C64_ASYNC_IRQ);
		uint32_t irq_miss = has_irq ? rv_edge(e, rv_b(0, R_T3, 0, 0)) : 0;
		unsigned pidx = e->art->link_count++;
		uint32_t pic_off = rv_offset(e);
		rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 0, R_T1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 16)); /* c64_bound_link.pc (slot 0) */
		uint32_t pic_miss0 = rv_edge(e, rv_b(1, R_T0, R_A1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 8)); /* c64_bound_link.entry (slot 0) */
		uint32_t pic_hit = rv_offset(e);
		if (call)
			emit_call(e, nullptr, false);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		/* Slot 1 bimorphic check (0 stores on hit). Give BR its own jr t2 so
			bimorphic targets keep independent BTB entries instead of aliasing. */
		rv_bind(e, pic_miss0, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 32)); /* c64_bound_link.miss (slot 1 pc) */
		uint32_t pic_miss1 = rv_edge(e, rv_b(1, R_T2, R_A1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 24)); /* c64_bound_link.fixed_entry (slot 1 entry) */
		if (call)
			rv_bind(e, rv_edge(e, rv_j(0, 0)), pic_hit);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));

		/* Megamorphic fast path: entered directly via patched J at pic_off after 8 misses,
			skipping both PIC checks and cell->count check completely. */
		uint32_t mega_off = rv_offset(e);
		e->art->links[pidx] = (c64_direct_link){
			.target = {UINT64_MAX}, .address = pic_off, .check = mega_off, .jump = pic_off};
		(void)lookup(e, &miss, false, 0, false);
		if (call)
			rv_bind(e, rv_edge(e, rv_j(0, 0)), pic_hit);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		e->pic_cold.active = true;
		e->pic_cold.hit = pic_hit;
		e->pic_cold.mega = mega_off;
		e->pic_cold.refill = pic_miss1;
		e->pic_cold.has_probe = miss.resume != 0;
		e->pic_cold.probe = miss.probe;
		e->pic_cold.resume = miss.resume;
		e->pic_cold.miss = miss.edge[0];
		e->pic_cold.has_irq_miss = has_irq;
		e->pic_cold.irq_miss = irq_miss;
		e->pic_cold.kind = kind;
		e->pic_cold.call = call;
		return;
	} else if (!known && !e->art->key.exact && rv_has(e, C64_ASYNC_IRQ) &&
				!rv_has(e, C64_SINGLE_PIC) &&
				e->art->link_count + (call ? 3u : 2u) <= C64_LINKS) {
		/* Lock-free RVWMO address-dependent 2-entry bimorphic PIC for shared_rx indirect
			BR/BLR: slot 0 stays hot, slot 1 + hash-table probe live in the cold section. */
		rv_capsule_transfer(e, false);
		uint32_t irq_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
		unsigned pidx = e->art->link_count;
		e->art->link_count += 2u;
		uint32_t pic_off = rv_offset(e);
		rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 0, R_T1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 16)); /* cell[0].pc */
		rv_alu(e, R_T0, 4, R_T0, R_A1, 0);           /* xor t0, t0, a1 */
		uint32_t pic_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_alu(e, R_T1, 0, R_T1, R_T0, 0);           /* syntactic address dep */
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 8));  /* cell[0].entry */
		uint32_t null_miss = rv_edge(e, rv_b(0, R_T2, 0, 0));
		uint32_t pic_hit = rv_offset(e);
		if (call)
			emit_call(e, nullptr, false);
		else
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		e->art->links[pidx] = (c64_direct_link){
			.target = {UINT64_MAX}, .address = pic_off, .check = pic_off, .jump = pic_off};
		e->art->links[pidx + 1u] = (c64_direct_link){
			.target = {UINT64_MAX}, .address = pic_off, .check = pic_off, .jump = pic_off};
		e->pic_cold.active = true;
		e->pic_cold.shared = true;
		e->pic_cold.hit = pic_hit;
		e->pic_cold.refill = pic_miss;
		e->pic_cold.null_miss = null_miss;
		e->pic_cold.has_irq_miss = true;
		e->pic_cold.irq_miss = irq_miss;
		e->pic_cold.kind = kind;
		e->pic_cold.call = call;
		return;
	} else {
		c64_direct_link *link = lookup(e, &miss, known, pc, true);
		rv_capsule_transfer(e, false);
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		if (call)
			emit_call(e, link, false);
		else {
			if (link)
				link->jump = rv_offset(e);
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		}
	}
	if (!miss.count)
		return;
	bind_misses(e, &miss);
	rv_count(e, offsetof(c64_native_frame, chain_misses));
	rv_tail_leave(e, kind, known, pc);
}

static unsigned compare_input(rv_emitter *e, c64_value v, unsigned scratch, bool load, bool sign32) {
	if (sign32 && (load || e->edge_flags) && !e->locations[v - 1]) {
		uint64_t val = c64_sign_extend(e->unit->ops[e->unit->definitions[v - 1]].imm, 32);
		if (!val)
			return R_ZERO;
		rv_li(e, scratch, val);
		return scratch;
	}
	if (load || e->edge_flags)
		return rv_input(e, v, scratch);
	int loc = e->locations[v - 1];
	if (loc > 0)
		return (unsigned)loc;
	if (loc < 0)
		return scratch;
	uint64_t val = e->unit->ops[e->unit->definitions[v - 1]].imm;
	if (!val)
		return R_ZERO;
	if (e->loop_const_live) {
		for (unsigned k = 0; k < e->loop_const_count; ++k)
			if (e->loop_const[k].val == val)
				return e->loop_const[k].reg;
	}
	return scratch;
}

unsigned rv_tail_compare_branch(rv_emitter *e, uint32_t flag_op, c64_condition cond, bool load,
								unsigned *left, unsigned *right) {
	const c64_ir_op *p = &e->unit->ops[flag_op];
	bool live_result = e->fused && flag_op == e->flag_op && p->c && !e->lazy_result &&
						!e->omit[p->c - 1];
	if (cond == C64_MI || cond == C64_PL ||
		((!p->mode || !p->c || live_result) && cond <= C64_NE)) {
		c64_value val = p->c ? p->c : p->a;
		*left = rv_input(e, val, R_T0);
		*right = 0;
		if (cond <= C64_NE) {
			if (p->type == C64_I32 && *left && !rv_is_zero32(e, val) && !rv_is_sign32(e, val)) {
				rv_extend(e, R_T0, *left, 32, true);
				*left = R_T0;
			}
			return cond == C64_EQ ? 0u : 1u;
		}
		if (p->type == C64_I32 && !rv_is_sign32(e, val)) {
			rv_extend(e, R_T0, *left, 32, true);
			*left = R_T0;
		}
		return cond == C64_MI ? 4u : 5u;
	}
	if (p->tag == C64_IR_FLAGS && !p->mode && p->c && (cond == C64_CS || cond == C64_CC)) {
		unsigned r = rv_input(e, p->c, R_T0);
		unsigned l = rv_input(e, p->a, R_T1);
		if (p->type == C64_I32) {
			if (r && !rv_is_zero32(e, p->c)) {
				rv_extend(e, R_T0, r, 32, false);
				r = R_T0;
			}
			if (l && !rv_is_zero32(e, p->a)) {
				rv_extend(e, R_T1, l, 32, false);
				l = R_T1;
			}
		}
		*left = r;
		*right = l;
		return cond == C64_CS ? 6u : 7u;
	}
	bool sign = cond >= C64_GE;
	bool a_sign = p->type == C64_I32 && rv_is_sign32(e, p->a);
	bool b_sign = p->type == C64_I32 && rv_is_sign32(e, p->b);
	bool a_dirty = p->type == C64_I32 && !rv_is_zero32(e, p->a);
	bool b_dirty = p->type == C64_I32 && p->b && !rv_is_zero32(e, p->b);
	bool sign32 = (sign || (p->mode && (a_dirty || b_dirty))) && p->type == C64_I32;
	unsigned a = compare_input(e, p->a, R_T0, load, sign32);
	bool b_neg_const = !p->mode && sign;
	unsigned b;
	if (b_neg_const) {
		uint64_t raw = e->unit->ops[e->unit->definitions[p->b - 1]].imm;
		int64_t nk = p->type == C64_I32 ? -(int64_t)(int32_t)raw : -(int64_t)raw;
		if (!nk)
			b = 0;
		else {
			rv_li(e, R_T1, (uint64_t)nk);
			b = R_T1;
		}
	} else
		b = compare_input(e, p->b, R_T1, load, sign32);
	if (sign32) {
		bool a_const = (load || e->edge_flags) && !e->locations[p->a - 1];
		bool b_const = b_neg_const || ((load || e->edge_flags) && !e->locations[p->b - 1]);
		if (a && !a_const && !rv_is_nonneg32(e, p->a) && !a_sign) {
			rv_extend(e, R_T0, a, 32, true);
			a = R_T0;
		}
		if (b && !b_const && !rv_is_nonneg32(e, p->b) && !b_sign) {
			rv_extend(e, R_T1, b, 32, true);
			b = R_T1;
		}
	}
	bool swap = cond == C64_GT || cond == C64_LE || cond == C64_HI || cond == C64_LS;
	*left = swap ? b : a;
	*right = swap ? a : b;
	if (cond <= C64_NE)
		return cond == C64_EQ ? 0u : 1u;
	bool less = cond == C64_LT || cond == C64_GT || cond == C64_CC || cond == C64_HI;
	return (sign ? 4u : 6u) + (less ? 0u : 1u);
}

unsigned rv_tail_test_zero_branch(rv_emitter *e, c64_value v, bool nonzero,
								unsigned *left, unsigned *right) {
	*right = 0;
	if (e->omit[v - 1]) {
		const c64_ir *u = e->unit;
		const c64_ir_op *d = &u->ops[u->definitions[v - 1]];
		uint64_t mask = u->ops[u->definitions[d->b - 1]].imm;
		unsigned bit = (unsigned)__builtin_ctzll(mask);
		unsigned src = rv_input(e, d->a, R_T0);
		if (bit == 63 || (bit == 31 && rv_is_sign32(e, d->a))) {
			*left = src;
			return nonzero ? 4u : 5u; /* bltz / bgez */
		}
		if (bit <= 10) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, src, (int)(1u << bit)));
			*left = R_T0;
			return nonzero ? 1u : 0u;
		}
		if (rv_has(e, C64_ZBS)) {
			rv_put(e, rv_scalar(RV_BEXTI, R_T0, src, bit));
			*left = R_T0;
			return nonzero ? 1u : 0u;
		}
		rv_shift_i(e, R_T0, src, 63u - bit, C64_SHIFT_LSL);
		*left = R_T0;
		return nonzero ? 4u : 5u;
	}
	*left = rv_input(e, v, R_T0);
	return nonzero ? 1u : 0u;
}

void rv_side_exit(rv_emitter *e, const c64_ir_op *p) {
	if (e->side_count == RV_SIDE_LIMIT) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t op = (uint32_t)(p - e->unit->ops);
	bool diamond_sync = e->diamond_dst[op] && e->unit->vector_prefix;
	if (diamond_sync) {
		rv_vector_loop_sync(e);
		e->a0_val = 0;
		e->t0_hi_live = false;
		e->nx_in_a0_at = 0;
		e->nx_in_a3_at = 0;
		e->diamond_fpcr[e->diamond_dst[op]] &= e->fpcr_checked;
	}
	unsigned value, right = 0, f;
	uint32_t flag_op = UINT32_MAX;
	bool defer_in_stub = false, fcmp_mat = false, fcmp_zero = false;
	uint8_t fcmp_rn = 0, fcmp_rm = 0, fcmp_fmt = 0;
	if (p->mode) {
		f = rv_tail_test_zero_branch(e, p->a, p->mode == 2, &value, &right);
		for (uint32_t k = op; k--;) {
			c64_ir_tag tg = e->unit->ops[k].tag;
			if (tg == C64_IR_FLAGS || tg == C64_IR_LOGIC_FLAGS || tg == C64_IR_COND_FLAGS) {
				bool simd_kill = false;
				for (uint32_t o = e->unit->ops[k].origin + 1;
					e->unit->vector_prefix && o < p->origin; ++o) {
					c64_helper h;
					if (e->unit->origins[o].opcode == C64_OP_SIMD &&
						c64_helper_classify(e->unit->origins[o].word, &h) &&
						(h.effects.write_state & C64_H_NZCV)) {
						simd_kill = true;
						break;
					}
				}
				if (!simd_kill &&
					(e->flag_mode[k] == 2 ||
					(e->fused && k == e->flag_op &&
						(e->edge_flags || e->unit->term.tag == C64_CONDITIONAL)))) {
					flag_op = k;
					defer_in_stub = true;
				}
				break;
			}
		}
	} else if (e->ccmp_flag[op] > 0) {
		uint32_t cmp1 = (uint32_t)(e->ccmp_flag[op] - 1);
		flag_op = (uint32_t)(e->side_flag[op] - 1);
		const c64_ir_op *cc = &e->unit->ops[flag_op];
		bool fb_taken = c64_condition_holds(p->condition, (uint32_t)cc->fallback << 28);
		bool need_ft = e->flag_mode[flag_op] == 1;
		unsigned v1, r1 = 0, f1 = rv_tail_compare_branch(e, cmp1, cc->condition, true, &v1, &r1);
		if (fb_taken) {
			if (e->side_count + 1 >= RV_SIDE_LIMIT) {
				e->status = C64_ERR_CAPACITY;
				return;
			}
			uint32_t fb_br = rv_edge(e, rv_b(f1 ^ 1u, v1, r1, 0));
			f = rv_tail_compare_branch(e, flag_op, p->condition, true, &value, &right);
			uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
			if (need_ft)
				rv_defer_flags(e, cc);
			e->side[e->side_count++] = (struct rv_side_exit){.op = op,
															.origin = p->origin,
															.branch = fb_br,
															.flag_op = flag_op,
															.q_dirty = e->q_dirty,
															.target = p->imm,
															.f_dirty = e->f_dirty,
															.f_double = e->f_double,
															.fallback_nzcv = true,
															.flush_fflags = e->fflags_pending ||
																			e->loop_defers_fflags,
															.flush_vxsat = e->vxsat_pending ||
																		e->loop_defers_vxsat};
			e->side[e->side_count++] = (struct rv_side_exit){.op = op,
															.origin = p->origin,
															.branch = branch,
															.flag_op = flag_op,
															.q_dirty = e->q_dirty,
															.target = p->imm,
															.f_dirty = e->f_dirty,
															.f_double = e->f_double,
															.defer_in_stub = true,
															.flush_fflags = e->fflags_pending ||
																			e->loop_defers_fflags,
															.flush_vxsat = e->vxsat_pending ||
																		e->loop_defers_vxsat};
		} else {
			uint32_t fb_path = rv_edge(e, rv_b(f1 ^ 1u, v1, r1, 0));
			f = rv_tail_compare_branch(e, flag_op, p->condition, true, &value, &right);
			uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
			if (need_ft) {
				rv_defer_flags(e, cc);
				uint32_t done = rv_edge(e, rv_j(0, 0));
				rv_bind(e, fb_path, rv_offset(e));
				if (cc->fallback)
					rv_li(e, R_A4, c64_sign_extend((uint64_t)cc->fallback << 28, 32));
				rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
				rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
				rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), cc->fallback ? R_A4 : R_ZERO,
								offsetof(c64_guest_context, nzcv)));
				rv_bind(e, done, rv_offset(e));
			} else {
				rv_bind(e, fb_path, rv_offset(e));
			}
			e->side[e->side_count++] = (struct rv_side_exit){.op = op,
															.origin = p->origin,
															.branch = branch,
															.flag_op = flag_op,
															.q_dirty = e->q_dirty,
															.target = p->imm,
															.f_dirty = e->f_dirty,
															.f_double = e->f_double,
															.defer_in_stub = true,
															.flush_fflags = e->fflags_pending ||
																			e->loop_defers_fflags,
															.flush_vxsat = e->vxsat_pending ||
																		e->loop_defers_vxsat};
		}
		return;
	} else if (e->side_flag[op] > 0) {
		flag_op = (uint32_t)(e->side_flag[op] - 1);
		const c64_ir_op *fp = &e->unit->ops[flag_op];
		if (fp->tag == C64_IR_FLAGS && fp->mode == 1) {
			const c64_ir_op *da = &e->unit->ops[e->unit->definitions[fp->a - 1]];
			const c64_ir_op *db = &e->unit->ops[e->unit->definitions[fp->b - 1]];
			bool known = (da->tag == C64_IR_CONST && db->tag == C64_IR_CONST) || fp->a == fp->b;
			if (known) {
				uint64_t va = da->tag == C64_IR_CONST ? da->imm : 0;
				uint64_t vb = db->tag == C64_IR_CONST ? db->imm : 0;
				uint32_t nzcv = c64_ir_flags(va, vb, va - vb, fp->type, true);
				if (!c64_condition_holds(p->condition, nzcv))
					return;
			}
		}
		defer_in_stub = e->flag_mode[flag_op] == 2 || (e->fused && flag_op == e->flag_op);
		bool prev_live = e->fused && flag_op == e->flag_op && fp->c && !e->lazy_result &&
						!e->omit[fp->c - 1] && op > 0 && e->unit->ops[op - 1].condition <= C64_NE;
		bool prev_same = op > 0 && e->side_count > 0 &&
						e->side[e->side_count - 1].op == op - 1 &&
						e->unit->ops[op - 1].tag == C64_IR_SIDE_EXIT &&
						!e->unit->ops[op - 1].mode && !e->diamond_dst[op - 1] &&
						!e->diamond_join[p->origin] && !prev_live &&
						e->unit->ops[op - 1].origin + 1 == p->origin &&
						e->side_flag[op - 1] == e->side_flag[op] &&
						fp->tag == C64_IR_FLAGS && fp->mode == 1 &&
						(e->unit->ops[op - 1].condition < C64_GE) == (p->condition < C64_GE) &&
						e->unit->ops[op - 1].condition != C64_MI &&
						e->unit->ops[op - 1].condition != C64_PL &&
						p->condition != C64_MI && p->condition != C64_PL &&
						e->locations[fp->a - 1] > 0 && !e->locations[fp->b - 1] &&
						!(e->fused && flag_op == e->flag_op && e->edge_flags);
		bool need_load = diamond_sync || e->diamond_join[p->origin] ||
						(!(e->flag_mode[flag_op] == 1 && flag_op + 1 == op &&
							e->unit->ops[flag_op].origin + 1 == p->origin) &&
						!prev_same);
		f = rv_tail_compare_branch(e, flag_op, p->condition, need_load, &value, &right);
	} else if (e->fcmp_fused && e->fcmp_origin + 1u == p->origin) {
		value = rv_bool(e);
		f = e->fcmp_invert ? 0u : 1u;
		fcmp_mat = !e->diamond_dst[op];
		fcmp_rn = e->fcmp_rn;
		fcmp_rm = e->fcmp_rm;
		fcmp_fmt = e->fcmp_fmt;
		fcmp_zero = e->fcmp_zero;
		e->fcmp_fused = false;
		if (fcmp_mat) {
			e->fcmp_deferred = true;
			e->fcmp_def_rn = fcmp_rn;
			e->fcmp_def_rm = fcmp_rm;
			e->fcmp_def_fmt = fcmp_fmt;
			e->fcmp_def_zero = fcmp_zero;
		}
	} else {
		bool invert = p->condition < C64_AL && ((p->condition & 1u) != (p->condition >= C64_GE));
		rv_predicate(e, (c64_condition)(p->condition ^ (unsigned)invert));
		value = rv_bool(e);
		f = invert ? 0u : 1u;
	}
	uint32_t branch = rv_edge(e, rv_b(f, value, right, 0));
	if (e->diamond_dst[op])
		e->diamond_checked[e->diamond_dst[op]] &= e->checked_gpr;
	e->side[e->side_count++] = (struct rv_side_exit){.op = op,
													.origin = p->origin,
													.branch = branch,
													.flag_op = flag_op,
													.q_dirty = e->q_dirty,
													.diamond_origin = e->diamond_dst[op],
													.target = p->imm,
													.f_dirty = e->f_dirty,
													.f_double = e->f_double,
													.fcmp_rn = fcmp_rn,
													.fcmp_rm = fcmp_rm,
													.fcmp_fmt = fcmp_fmt,
													.defer_in_stub = defer_in_stub,
													.flush_fflags = e->fflags_pending ||
																	e->loop_defers_fflags,
													.flush_vxsat = e->vxsat_pending ||
																	e->loop_defers_vxsat,
													.fcmp_materialize = fcmp_mat,
													.fcmp_zero = fcmp_zero};
}

