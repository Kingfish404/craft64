#include "compile/backend/rv64/emitter.h"

typedef struct {
	uint32_t edge[8];
	unsigned count;
	bool has_way1;
	uint32_t way1_br, way1_hit;
} misses;
static void reject(rv_emitter *e, misses *m, unsigned f, unsigned a, unsigned b) {
	m->edge[m->count++] = rv_edge(e, rv_b(f, a, b, 0));
}
static void bind_misses(rv_emitter *e, const misses *m) {
	if (m->has_way1) {
		rv_bind(e, m->way1_br, rv_offset(e));
		for (unsigned w = 1; w < RV_CHAIN_WAYS; ++w) {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1,
							(int)(w * sizeof(c64_chain_entry) + offsetof(c64_chain_entry, pc))));
			uint32_t w_miss = rv_edge(e, rv_b(1, R_T0, R_A1, 0));
			rv_addi(e, R_T1, R_T1, (int)(w * sizeof(c64_chain_entry)));
			rv_bind(e, rv_edge(e, rv_j(0, 0)), m->way1_hit);
			rv_bind(e, w_miss, rv_offset(e));
		}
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
static c64_direct_link *lookup(rv_emitter *e, misses *m, bool known, uint64_t pc) {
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
	rv_shift_i(e, R_T2, R_A1, RV_CHAIN_BITS, C64_SHIFT_LSR);
	rv_alu(e, R_T2, 4, R_T2, R_A1, 0);
	rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS - 2, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS, C64_SHIFT_LSR);
	rv_shift_i(e, R_T2, R_T2, RV_CHAIN_SET_SHIFT, C64_SHIFT_LSL);
	rv_alu(e, R_T1, 0, R_T1, R_T2, 0);
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, offsetof(c64_chain_entry, pc)));
	m->has_way1 = true;
	m->way1_br = rv_edge(e, rv_b(1, R_T0, R_A1, 0));
	m->way1_hit = rv_offset(e);
	rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	reject(e, m, 0, R_T2, 0);
	if (rv_has(e, C64_ASYNC_IRQ)) {
		reject(e, m, 0, R_T3, 0);
	} else if (!rv_has(e, C64_OPEN_BUDGET)) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, table)));
		rv_alu(e, R_T1, 0, R_T1, R_T0, 32);
		rv_shift_i(e, R_T1, R_T1, 3, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_li(e, R_T1, RV_CHAIN_TABLE_BYTES);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, offsetof(c64_chain_meta, count)));
		reject(e, m, 6, R_T3, R_T0);
	}
	/* The owner validated each populated cell's source page in this mapping
		and code epoch. Both memory tiers stop the native chain on an executable
		write. The next entry validates the new epoch before another edge runs. */
	return nullptr;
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
		if (rv_has(e, C64_ASYNC_IRQ)) {
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		} else if (!rv_has(e, C64_OPEN_BUDGET)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		}
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {pc}, .address = rv_offset(e), .jump = rv_offset(e)};
		if (!e->art->key.exact && !(e->art->deferred_edges & (1u << index))) {
			/* An unresolved edge reads its mutable target directly. The
				publisher can still replace the first word with a same-slab JAL. */
			rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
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
		rv_capsule_transfer(e, false);
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		if (rv_has(e, C64_ASYNC_IRQ)) {
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		} else if (!rv_has(e, C64_OPEN_BUDGET)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			e->edge_path[index].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->edge_path[index].has_budget_miss = true;
		}
		uint32_t push = rv_offset(e);
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, floor)));
		rv_addi(e, R_SP, R_SP, -16);
		uint32_t full = rv_edge(e, rv_b(6, R_SP, R_T1, 0));
		rv_put(e, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
		c64_direct_link *l = &e->art->links[index];
		*l = (c64_direct_link){.target = {pc}, .address = rv_offset(e), .jump = rv_offset(e)};
		/* 1-instruction call site: initially calls cold stub, patched to JAL ra, callee. */
		e->edge_path[index].dispatch = rv_edge(e, rv_j(R_RA, 0));
		e->edge_path[index].kind = kind;
		e->edge_path[index].local = u->instructions;
		/* Return landing pad immediately follows the call instruction. */
		rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
		rv_addi(e, R_SP, R_SP, 16);
		uint64_t expected = u->term.next.value;
		rv_li(e, R_T1, expected);
		uint32_t mismatch = rv_edge(e, rv_b(1, R_A1, R_T1, 0));
		rv_count(e, offsetof(c64_native_frame, ras_hits));
		unsigned ridx = e->art->link_count++;
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		if (rv_has(e, C64_ASYNC_IRQ)) {
			e->edge_path[ridx].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
			e->edge_path[ridx].has_budget_miss = true;
		} else if (!rv_has(e, C64_OPEN_BUDGET)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			e->edge_path[ridx].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->edge_path[ridx].has_budget_miss = true;
		}
		c64_direct_link *rl = &e->art->links[ridx];
		*rl = (c64_direct_link){.target = {expected}, .address = rv_offset(e), .jump = rv_offset(e)};
		rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
		rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		e->edge_path[ridx].kind = C64_EXIT_BRANCH;
		e->edge_path[ridx].local = u->instructions;
		rv_bind(e, mismatch, rv_offset(e));
		rv_count(e, offsetof(c64_native_frame, ras_mismatches));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
		rv_bind(e, full, rv_offset(e));
		rv_count(e, offsetof(c64_native_frame, ras_overflows));
		rv_put(e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
		rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		rv_bind(e, rv_edge(e, rv_j(0, 0)), push);
	} else if (!known && !e->art->key.exact && rv_has(e, C64_OPEN_BUDGET) &&
				!rv_has(e, C64_ASYNC_IRQ) &&
				e->art->link_count + (call ? 2u : 1u) <= C64_LINKS) {
		/* Two-slot bimorphic inline cache (PIC) for indirect BR/BLR with
			deduplicated pic_log and 0-store megamorphic bypass after 8 warmup misses. */
		rv_capsule_transfer(e, false);
		if (rv_has(e, C64_ASYNC_IRQ)) {
			reject(e, &miss, 0, R_T3, 0);
		} else if (!rv_has(e, C64_OPEN_BUDGET)) {
			rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
			reject(e, &miss, 1, R_T0, 0);
		}
		unsigned pidx = e->art->link_count++;
		uint32_t pic_off = rv_offset(e);
		e->art->links[pidx] = (c64_direct_link){
			.target = {UINT64_MAX}, .address = pic_off, .check = pic_off, .jump = pic_off};
		rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 0, R_T1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 16)); /* c64_bound_link.pc (slot 0) */
		uint32_t pic_miss0 = rv_edge(e, rv_b(1, R_T0, R_A1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 8)); /* c64_bound_link.entry (slot 0) */
		uint32_t pic_hit = rv_offset(e);
		if (call) {
			uint32_t push = rv_offset(e);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, floor)));
			rv_addi(e, R_SP, R_SP, -16);
			uint32_t full = rv_edge(e, rv_b(6, R_SP, R_T1, 0));
			rv_put(e, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
			rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T2, 0));
			rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
			rv_addi(e, R_SP, R_SP, 16);
			uint64_t expected = u->term.next.value;
			rv_li(e, R_T1, expected);
			uint32_t mismatch = rv_edge(e, rv_b(1, R_A1, R_T1, 0));
			unsigned ridx = e->art->link_count++;
			if (rv_has(e, C64_ASYNC_IRQ)) {
				e->edge_path[ridx].budget_miss = rv_edge(e, rv_b(0, R_T3, 0, 0));
				e->edge_path[ridx].has_budget_miss = true;
			} else if (!rv_has(e, C64_OPEN_BUDGET)) {
				rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
				e->edge_path[ridx].budget_miss = rv_edge(e, rv_b(1, R_T0, 0, 0));
				e->edge_path[ridx].has_budget_miss = true;
			}
			c64_direct_link *rl = &e->art->links[ridx];
			*rl = (c64_direct_link){.target = {expected}, .address = rv_offset(e), .jump = rv_offset(e)};
			rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
			e->edge_path[ridx].kind = C64_EXIT_BRANCH;
			e->edge_path[ridx].local = u->instructions;
			rv_bind(e, mismatch, rv_offset(e));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
			rv_bind(e, full, rv_offset(e));
			rv_put(e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
			rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
			rv_bind(e, rv_edge(e, rv_j(0, 0)), push);
		} else {
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
		}
		/* Slot 1 bimorphic check (4 insns, 0 stores on hit). */
		rv_bind(e, pic_miss0, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 32)); /* c64_bound_link.miss (slot 1 pc) */
		uint32_t pic_miss1 = rv_edge(e, rv_b(1, R_T2, R_A1, 0));
		rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 24)); /* c64_bound_link.fixed_entry (slot 1 entry) */
		rv_bind(e, rv_edge(e, rv_j(0, 0)), pic_hit);

		/* Both slots missed: resolve target in chain table into R_T2. */
		rv_bind(e, pic_miss1, rv_offset(e));
		rv_move(e, R_A0, R_T1);
		(void)lookup(e, &miss, false, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A0, 16)); /* slot 0 pc */
		rv_addi(e, R_T1, 0, 1);
		uint32_t has_slot0 = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
		/* First population of this PIC cell: record once in pic_log[], then fill slot 0. */
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		uint32_t pic_nojit = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 8));
		rv_put(e, rv_i(RV_IMM, R_A2, 3, R_T0, C64_PIC_LOG_CAP));
		uint32_t pic_full = rv_edge(e, rv_b(0, R_A2, 0, 0));
		rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_T1, 0));
		uint32_t pic_null = rv_edge(e, rv_b(0, R_A2, 0, 0));
		rv_shift_i(e, R_T0, R_T0, 3, C64_SHIFT_LSL);
		rv_alu(e, R_A2, 0, R_A2, R_T0, 0);
		rv_put(e, rv_s(RV_STORE, 3, R_A2, R_A0, 0));
		rv_shift_i(e, R_T0, R_T0, 3, C64_SHIFT_LSR);
		rv_addi(e, R_T0, R_T0, 1);
		rv_put(e, rv_s(RV_STORE, 3, R_T1, R_T0, 8));
		uint32_t pic_logged = rv_edge(e, rv_j(0, 0));
		rv_bind(e, pic_full, rv_offset(e));
		rv_bind(e, pic_null, rv_offset(e));
		rv_addi(e, R_T0, 0, C64_PIC_LOG_CAP + 1);
		rv_put(e, rv_s(RV_STORE, 3, R_T1, R_T0, 8));
		rv_bind(e, pic_nojit, rv_offset(e));
		rv_bind(e, pic_logged, rv_offset(e));
		uint32_t fill_slot0 = rv_offset(e);
		rv_put(e, rv_s(RV_STORE, 3, R_A0, 0, 16));    /* invalidate pc0 first (signal-safe) */
		rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T2, 8));  /* refill entry0 */
		rv_put(e, rv_s(RV_STORE, 3, R_A0, R_A1, 16)); /* publish pc0 */
		rv_bind(e, rv_edge(e, rv_j(0, 0)), pic_hit);

		/* Slot 0 already populated (and already in pic_log): check slot 1. */
		rv_bind(e, has_slot0, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A0, 32)); /* slot 1 pc */
		rv_addi(e, R_T1, 0, 1);
		uint32_t has_slot1 = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
		uint32_t fill_slot1 = rv_offset(e);
		rv_put(e, rv_s(RV_STORE, 3, R_A0, 0, 32));    /* invalidate pc1 first (signal-safe) */
		rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T2, 24)); /* refill entry1 */
		rv_put(e, rv_s(RV_STORE, 3, R_A0, R_A1, 32)); /* publish pc1 */
		rv_bind(e, rv_edge(e, rv_j(0, 0)), pic_hit);

		/* Both slots occupied: allow up to 8 warmup replacements, then freeze (0 stores). */
		rv_bind(e, has_slot1, rv_offset(e));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A0, 0)); /* c64_bound_link.count */
		rv_put(e, rv_i(RV_IMM, R_T1, 3, R_T0, 8));  /* sltiu t1, t0, 8 */
		rv_bind(e, rv_edge(e, rv_b(0, R_T1, 0, 0)), pic_hit);
		rv_addi(e, R_T0, R_T0, 1);
		rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, 1));
		rv_bind(e, rv_edge(e, rv_b(1, R_T1, 0, 0)), fill_slot1);
		rv_bind(e, rv_edge(e, rv_j(0, 0)), fill_slot0);
		if (miss.count) {
			bind_misses(e, &miss);
			rv_li(e, R_A2, u->entry.value);
			rv_li(e, R_A0, kind | (uint64_t)u->instructions << 8);
			rv_chain_return(e);
		}
		return;
	} else {
		c64_direct_link *link = lookup(e, &miss, known, pc);
		rv_capsule_transfer(e, false);
		rv_count(e, offsetof(c64_native_frame, chain_hits));
		if (call) {
			uint32_t push = rv_offset(e);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, floor)));
			rv_addi(e, R_T0, R_SP, -16);
			uint32_t full = rv_edge(e, rv_b(6, R_T0, R_T1, 0));
			rv_move(e, R_SP, R_T0);
			rv_put(e, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
			if (link)
				link->jump = rv_offset(e);
			rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T2, 0));
			/* RET delivers the actual guest target in a1 and the originating
				block and exit token in a2/a0. These survive all miss checks. */
			rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
			rv_addi(e, R_SP, R_SP, 16);
			uint64_t expected = u->term.next.value;
			rv_li(e, R_T1, expected);
			uint32_t mismatch = rv_edge(e, rv_b(1, R_A1, R_T1, 0));
			rv_count(e, offsetof(c64_native_frame, ras_hits));
			misses ret = {0};
			if (rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) && !e->art->key.exact) {
				if (e->art->link_count == C64_LINKS) {
					e->status = C64_ERR_CAPACITY;
					return;
				}
				unsigned index = e->art->link_count++;
				rv_count(e, offsetof(c64_native_frame, chain_hits));
				if (rv_has(e, C64_ASYNC_IRQ)) {
					ret.edge[ret.count++] = rv_edge(e, rv_b(0, R_T3, 0, 0));
				} else if (!rv_has(e, C64_OPEN_BUDGET)) {
					rv_put(e, rv_i(RV_IMM, R_T0, 3, R_T3, C64_BLOCK_INSNS));
					ret.edge[ret.count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				}
				c64_direct_link *l = &e->art->links[index];
				*l = (c64_direct_link){.target = {expected},
										.address = rv_offset(e),
										.jump = rv_offset(e)};
				rv_put(e, rv_u(RV_AUIPC, R_T1, 0));
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
				rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
				e->edge_path[index].kind = C64_EXIT_BRANCH;
				e->edge_path[index].local = u->instructions;
			} else {
				c64_direct_link *ret_link = lookup(e, &ret, true, expected);
				rv_count(e, offsetof(c64_native_frame, chain_hits));
				if (ret_link)
					ret_link->jump = rv_offset(e);
				rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
			}
			rv_bind(e, mismatch, rv_offset(e));
			rv_count(e, offsetof(c64_native_frame, ras_mismatches));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
			rv_put(e, rv_i(RV_JALR, 0, 0, R_T0, 0));
			if (ret.count) {
				bind_misses(e, &ret);
				rv_count(e, offsetof(c64_native_frame, chain_misses));
				if (!e->art->key.exact && rv_has(e, C64_OPEN_BUDGET | C64_ASYNC_IRQ)) {
					rv_li(e, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
					rv_li(e, R_A2, 0);
				}
				rv_chain_return(e);
			}
			rv_bind(e, full, rv_offset(e));
			rv_count(e, offsetof(c64_native_frame, ras_overflows));
			/* Discard outstanding predictions, retaining the architectural LR. */
			rv_put(e, rv_i(RV_LOAD, R_SP, 3, R_FRAME, offsetof(c64_native_frame, anchor)));
			rv_put(e, rv_i(RV_LOAD, R_RA, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
			rv_bind(e, rv_edge(e, rv_j(0, 0)), push);
		}
		if (!call && link)
			link->jump = rv_offset(e);
		rv_put(e, rv_i(RV_JALR, 0, 0, R_T2, 0));
	}
	if (!miss.count)
		return;
	bind_misses(e, &miss);
	rv_count(e, offsetof(c64_native_frame, chain_misses));
	rv_tail_leave(e, kind, known, pc);
}

static bool is_nonneg32(const rv_emitter *e, c64_value v) {
	if (!v)
		return true;
	const c64_ir *u = e->unit;
	const c64_ir_op *d = &u->ops[u->definitions[v - 1]];
	if (d->tag == C64_IR_IMPORT && d->type == C64_I32 &&
		(e->nonneg32_guards & (UINT32_C(1) << d->reg)))
		return true;
	if (d->tag == C64_IR_CONST)
		return d->imm <= INT32_MAX;
	if (d->tag == C64_IR_LOAD)
		return !d->mode && d->size <= 2;
	if (d->tag == C64_IR_LSR)
		return d->type == C64_I32 && d->imm >= 1;
	if (d->tag == C64_IR_EXTEND)
		return !d->mode && d->bits <= 31;
	if (d->tag == C64_IR_AND && d->b) {
		const c64_ir_op *k = &u->ops[u->definitions[d->b - 1]];
		return k->tag == C64_IR_CONST && k->imm <= INT32_MAX;
	}
	if (d->tag == C64_IR_BITFIELD)
		return d->mode == C64_FIELD_UNSIGNED && d->imm <= d->bits && (d->bits - d->imm) < 31;
	return false;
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
		if (a && !a_const && !is_nonneg32(e, p->a) && !a_sign) {
			rv_extend(e, R_T0, a, 32, true);
			a = R_T0;
		}
		if (b && !b_const && !is_nonneg32(e, p->b) && !b_sign) {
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
		if (bit == 63) {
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
	unsigned value, right = 0, f;
	uint32_t flag_op = UINT32_MAX;
	bool defer_in_stub = false;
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
				rv_li(e, R_A4, (uint64_t)cc->fallback << 28);
				rv_addi(e, R_A3, 0, RV_FLAGS_PACKED);
				rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_A3, offsetof(c64_native_frame, flag_kind)));
				rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A4, offsetof(c64_guest_context, nzcv)));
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
		bool need_load = !(e->flag_mode[flag_op] == 1 && flag_op + 1 == op &&
							e->unit->ops[flag_op].origin + 1 == p->origin) &&
						!prev_same;
		f = rv_tail_compare_branch(e, flag_op, p->condition, need_load, &value, &right);
	} else {
		rv_predicate(e, p->condition);
		value = rv_bool(e);
		f = 1u;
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
													.defer_in_stub = defer_in_stub,
													.flush_fflags = e->fflags_pending ||
																	e->loop_defers_fflags,
													.flush_vxsat = e->vxsat_pending ||
																	e->loop_defers_vxsat};
}

