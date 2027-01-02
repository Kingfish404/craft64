#include "compile/backend/rv64/rvv/internal.h"

static bool writeback(const c64_helper *h) {
	return h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST;
}

static bool simple_offset(const c64_helper *h) {
	return !h->register_post && h->address_mode != C64_ADDR_REGISTER &&
			(int64_t)h->offset >= -2048 && (int64_t)h->offset <= 2047;
}

bool rv_v_batch_load(const rv_emitter *e, const c64_helper *h, unsigned i, bool vector) {
	if (!h->count || !h->load || writeback(h) || h->register_post || h->effects.write_gpr ||
		h->lane || h->id == C64_H_LD1R || h->id == C64_H_LDST2 || h->id == C64_H_LDST3 ||
		h->id == C64_H_LDST4 || !rv_has(e, C64_DIRECT_VA) || !rv_has(e, C64_GUARD))
		return false;
	if (vector)
		return rv_has(e, C64_RVV) && h->size == 16 &&
				(e->vec_indexed[i] || (simple_offset(h) && !rv_has(e, C64_BIASED)));
	/* A batch must keep every speculative load in the scalar cache. */
	if (rv_has(e, C64_STRICT_ALIGN) && h->size > 1)
		return false;
	return h->size <= 8 && e->f_reg[h->rd] &&
			(h->count == 1 || (h->count == 2 && h->rd != h->second && e->f_reg[h->second]));
}

/* The entry proof admits X indices, SXTW (guarded < 2^31), and UXTW. */
static void indexed_address(rv_emitter *e, const c64_helper *h, unsigned dst) {
	unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
	unsigned index = rv_v_gpr(e, h->rm, R_T2, false);
	unsigned ext = (h->word >> 13) & 7u;
	bool uxtw_clean = (e->word_guards & rv_v_bit(h->rm)) != 0 ||
					(e->loop_flag_indexed && e->unit->ops[e->loop_flag_write_op].reg == h->rm);
	if (ext == C64_UXTW && !uxtw_clean) {
		rv_extend(e, R_T2, index, 32, false);
		index = R_T2;
	}
	if (h->shift && h->shift <= 3 && rv_has(e, C64_ZBA)) {
		rv_put(e, rv_scalar((rv_scalar_op)(RV_SH1ADD + h->shift - 1), dst, index, base));
	} else {
		if (h->shift) {
			rv_shift_i(e, R_T2, index, h->shift, C64_SHIFT_LSL);
			index = R_T2;
		}
		rv_alu(e, dst, 0, base, index, 0);
	}
	if (rv_has(e, C64_BIASED)) {
		if (e->bias_reg) {
			rv_alu(e, dst, 0, dst, e->bias_reg, 0);
		} else {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			rv_alu(e, dst, 0, dst, R_T0, 0);
		}
	}
}

static void guard_page(rv_emitter *e, struct rv_vec_cold *vc, unsigned addr, unsigned total,
					bool cold_page2) {
	rv_addi(e, R_T0, addr, (int)total - 1);
	rv_alu(e, R_T0, 4, R_T0, addr, 0);
	if (rv_has(e, C64_ZBS))
		rv_put(e, rv_scalar(RV_BEXTI, R_T0, R_T0, 12));
	else
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
	if (cold_page2 && total > 1u && total <= 64u) {
		vc->replay_fail = true;
		vc->page2_br = rv_edge(e, rv_b(1, R_T0, 0, 0));
		vc->page2_reg = (uint8_t)addr;
		vc->page2_span = (uint8_t)(total - 1u);
		vc->page2_resume = rv_offset(e);
	} else {
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
}

static void address_to(rv_emitter *e, const c64_helper *h, unsigned dst) {
	unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
	if (!h->register_post && h->address_mode != C64_ADDR_REGISTER &&
		(int64_t)h->offset >= -2048 && (int64_t)h->offset <= 2047) {
		if (h->address_mode == C64_ADDR_POST) {
			rv_addi(e, R_A2, base, (int)h->offset);
			rv_move(e, dst, base);
		} else {
			if (h->offset)
				rv_addi(e, dst, base, (int)h->offset);
			else
				rv_move(e, dst, base);
			if (writeback(h))
				rv_move(e, R_A2, dst);
		}
		return;
	}
	unsigned delta = R_T2;
	unsigned shift_zba = 0;
	if (h->register_post || h->address_mode == C64_ADDR_REGISTER) {
		unsigned index = rv_v_gpr(e, h->rm, R_T2, false);
		unsigned ext = h->word >> 13 & 7;
		if (h->address_mode == C64_ADDR_REGISTER && (ext == C64_UXTW || ext == C64_SXTW)) {
			rv_extend(e, delta, index, 32, ext == C64_SXTW);
			if (h->shift && h->shift <= 3 && rv_has(e, C64_ZBA))
				shift_zba = h->shift;
			else if (h->shift)
				rv_shift_i(e, delta, delta, h->shift, C64_SHIFT_LSL);
		} else if (h->shift && h->shift <= 3 && rv_has(e, C64_ZBA)) {
			delta = index;
			shift_zba = h->shift;
		} else if (h->shift) {
			rv_shift_i(e, delta, index, h->shift, C64_SHIFT_LSL);
		} else {
			delta = index;
		}
	} else
		rv_li(e, delta, h->offset);
	unsigned sum_dst = (h->address_mode == C64_ADDR_POST || writeback(h)) ? R_A2 : dst;
	if (shift_zba)
		rv_put(e, rv_scalar((rv_scalar_op)(RV_SH1ADD + shift_zba - 1), sum_dst, delta, base));
	else
		rv_alu(e, sum_dst, 0, base, delta, 0);
	if (h->address_mode == C64_ADDR_POST)
		rv_move(e, dst, base);
	else if (writeback(h))
		rv_move(e, dst, R_A2);
}

static void address(rv_emitter *e, const c64_helper *h) {
	address_to(e, h, R_A1);
}
/* R_A1 holds the guest address, R_A2 the updated base. Guard both endpoints
	before touching any byte or destination register, including paired transfers. */
static void direct_address(rv_emitter *e, const c64_helper *h, unsigned i, bool allow_bus) {
	uint32_t fail[6];
	unsigned n = 0;
	unsigned total = (unsigned)h->count * h->size;
	rv_shift_i(e, R_T0, R_A1, rv_aperture_bits(e), C64_SHIFT_LSR);
	fail[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
	if (total > 1) {
		rv_addi(e, R_T0, R_A1, (int)total - 1);
		rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
		fail[n++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
	}
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm_hot, direct.permissions)));
	fail[n++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
	rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
	if (!h->load)
		fail[n++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
	uint32_t ok;
	if (allow_bus) {
		if (h->load) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ | C64_PERM_MAY_BUS_READ));
			ok = rv_edge(e, rv_b(1, R_T0, 0, 0));
		} else {
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, C64_PERM_EXEC | C64_PERM_MAY_BUS_EXEC));
			fail[n++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_WRITE | C64_PERM_MAY_BUS_WRITE));
			ok = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
	} else {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0,
						h->load ? C64_PERM_READ : C64_PERM_WRITE | C64_PERM_EXEC));
		rv_li(e, R_T1, h->load ? C64_PERM_READ : C64_PERM_WRITE);
		ok = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
	}
	for (unsigned k = 0; k < n; ++k)
		rv_bind(e, fail[k], rv_offset(e));
	rv_v_slow(e, i);
	rv_bind(e, ok, rv_offset(e));
	if (rv_has(e, C64_BIASED)) {
		if (e->bias_reg) {
			rv_alu(e, R_A0, 0, R_A1, e->bias_reg, 0);
		} else {
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
		}
	} else
		rv_move(e, R_A0, R_A1);
}
static void checked_address(rv_emitter *e, const c64_helper *h, unsigned i, bool allow_bus,
							unsigned align_elem) {
	rv_vector_flush(e);
	address(e, h);
	if (align_elem > 1) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, (int)(align_elem - 1)));
		uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_v_slow(e, i);
		rv_bind(e, aligned_ok, rv_offset(e));
	}
	uint32_t hi_done = UINT32_MAX;
	uint32_t lo_done = UINT32_MAX;
	if (!e->art->key.exact) {
		unsigned total = (unsigned)h->size * h->count;
		bool skip_gen = rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES);
		if (rv_has(e, C64_DIRECT_VA) && (h->load || skip_gen)) {
			/* Keep in-aperture accesses fast in mixed low/high-VA unguarded blocks:
				hi_tlb only caches high-VA pages, so probe direct.permissions first. */
			uint32_t lo_miss[8];
			unsigned nlo = 0;
			rv_shift_i(e, R_T0, R_A1, rv_aperture_bits(e), C64_SHIFT_LSR);
			lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
			if (total > 1) {
				rv_addi(e, R_T0, R_A1, (int)total - 1);
				rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
				lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T0, R_A3, 0));
			}
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm_hot, direct.permissions)));
			lo_miss[nlo++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
			rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
			rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
			if (!h->load)
				lo_miss[nlo++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
			if (allow_bus) {
				if (h->load) {
					rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ | C64_PERM_MAY_BUS_READ));
					lo_miss[nlo++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
				} else {
					rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T0, C64_PERM_EXEC | C64_PERM_MAY_BUS_EXEC));
					lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
					rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_WRITE | C64_PERM_MAY_BUS_WRITE));
					lo_miss[nlo++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
				}
			} else {
				rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0,
								h->load ? C64_PERM_READ : C64_PERM_WRITE | C64_PERM_EXEC));
				rv_li(e, R_T1, h->load ? C64_PERM_READ : C64_PERM_WRITE);
				lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
			}
			if (!h->load) {
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
				rv_put(e, rv_i(RV_LOAD, R_T2, 6, R_T2, offsetof(c64_reservation, size)));
				lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
				rv_put(e, rv_i(RV_LOAD, R_T2, 3, rv_ctx(e),
								offsetof(c64_guest_context, exclusive_address)));
				lo_miss[nlo++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
				if (!e->defer_mutation)
					rv_addi(e, R_T4, R_T4, 1);
			}
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A0, 0, R_A1, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
				}
			} else
				rv_move(e, R_A0, R_A1);
			lo_done = rv_edge(e, rv_j(0, 0));
			for (unsigned k = 0; k < nlo; ++k)
				rv_bind(e, lo_miss[k], rv_offset(e));
		}
		/* Inline hi_tlb fast path avoids saving 20 registers and calling C on
			high-VA SIMD traffic (e.g. FEX x28 XMM state and V8 high-VA buffers). */
		uint32_t miss[6];
		unsigned nm = 0;
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
		miss[nm++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
		if (total > 1) {
			rv_addi(e, R_T1, R_A1, (int)total - 1);
			rv_shift_i(e, R_T1, R_T1, 12, C64_SHIFT_LSR);
			miss[nm++] = rv_edge(e, rv_b(1, R_T1, R_A3, 0));
		}
		rv_shift_i(e, R_T1, R_A3, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
		rv_shift_i(e, R_T1, R_T1, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
		rv_alu(e, R_T0, 0, R_T0, R_T1, 0);
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, tag)));
		rv_shift_i(e, R_T2, R_A3, C64_HI_TAG_SHIFT, C64_SHIFT_LSL);
		rv_alu(e, R_T1, 4, R_T1, R_T2, 0);
		rv_shift_i(e, R_T2, R_T1, C64_HI_TAG_SHIFT, C64_SHIFT_LSR);
		miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
		int want_mask = h->load
			? (allow_bus ? (C64_HI_READ | C64_HI_BUS_READ) : C64_HI_READ)
			: (allow_bus ? (C64_HI_FAST_WRITE | C64_HI_BUS_WRITE) : C64_HI_FAST_WRITE);
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, want_mask));
		miss[nm++] = rv_edge(e, rv_b(0, R_T1, 0, 0));
		if (!h->load) {
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
			rv_put(e, rv_i(RV_LOAD, R_T2, 6, R_T2, offsetof(c64_reservation, size)));
			miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
			rv_put(e, rv_i(RV_LOAD, R_T2, 3, rv_ctx(e), offsetof(c64_guest_context, exclusive_address)));
			miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
		}
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_hi_tlb_entry, host)));
		rv_alu(e, R_A0, 0, R_T1, R_A1, 0);
		hi_done = rv_edge(e, rv_j(0, 0));
		for (unsigned k = 0; k < nm; ++k)
			rv_bind(e, miss[k], rv_offset(e));
	}
	/* Save the computed writeback in a2's normal call-save slot. The spill
		slots can hold live scalar values across this vector instruction. */
	rv_call_preserve(e, false);
	rv_li(e, R_A2, (unsigned)h->size * h->count + (h->load ? 0u : 256u) + (allow_bus ? 512u : 0u));
	rv_move(e, R_A0, R_FRAME);
	rv_addi(e, R_T0, R_T4, -1);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, mutation)));
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vector_address)));
	rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
	rv_call_preserve(e, true);
	rv_put(e, rv_i(RV_LOAD, R_T4, 3, R_FRAME, offsetof(c64_native_frame, mutation)));
	rv_addi(e, R_T4, R_T4, 1);
	e->q_loaded = 0;
	rv_v_reset_vtype(e);
	uint32_t ok = rv_edge(e, rv_b(1, R_A0, 0, 0));
	rv_v_slow(e, i);
	rv_bind(e, ok, rv_offset(e));
	if (lo_done != UINT32_MAX)
		rv_bind(e, lo_done, rv_offset(e));
	if (hi_done != UINT32_MAX)
		rv_bind(e, hi_done, rv_offset(e));
}

static void vec_deopt(rv_emitter *e, struct rv_vec_cold *vc, const c64_helper *h, unsigned i, unsigned k) {
	if (!vc)
		return;
	if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS || vc->deopt_count == 8) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t idx = e->art->deopt_count++;
	++e->faults;
	bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
	uint8_t acc_size = (uint8_t)(is_ldst ? (unsigned)h->size * h->count : (unsigned)h->size);
	e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
										.instruction = i,
										.element = k,
										.access = h->load ? C64_ACCESS_READ : C64_ACCESS_WRITE,
										.size = acc_size,
										.reason = C64_DEOPT_MEMORY,
										.frontier = k ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION,
										.resume = C64_RESUME_GUEST_FAULT};
	vc->deopt[vc->deopt_count++] = idx;
}

/* Cold exits return through the trampoline, which restores host FCSR. Merge
	NX without a branch (and hence without a relocation per memory or FP exit).
	On batch replay only the flags from before the first operation are valid. */
static void cold_nx(rv_emitter *e, unsigned src) {
	if (src == R_T0)
		rv_put(e, rv_csr(R_T0, 2, 0, 1));
	rv_put(e, rv_i(RV_IMM, R_T0, 7, src, 1));
	rv_shift_i(e, R_T0, R_T0, 4, C64_SHIFT_LSL);
	rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
}

void rv_vector_cold(rv_emitter *e) {
	uint32_t replay[C64_BLOCK_INSNS];
	uint32_t stub = rv_offset(e);
	uint32_t pin_guard_off = 0;
	if (e->has_fp_flags)
		rv_v_fp_flags_stub(e);
	for (uint32_t c = 0; c < e->vec_cold_count; ++c) {
		const struct rv_vec_cold *vc = &e->vec_cold[c];
		if (vc->fp_resume)
			rv_v_fp_dispatch(e, vc, stub);
		bool emit_replay = vc->replay_fail && (vc->fail_count || vc->fp_resume || vc->page2_span);
		uint32_t replay_off = rv_offset(e);
		replay[c] = replay_off;
		if (emit_replay) {
			rv_li(e, R_T0, C64_REPLAY_EXIT);
			rv_put(e, rv_s(RV_STORE, 2, R_FRAME, R_T0, offsetof(c64_native_frame, replay_exit)));
		}
		uint32_t slow_off = rv_offset(e);
		for (uint32_t k = 0; k < vc->fail_count; ++k)
			rv_bind(e, vc->fail[k], emit_replay ? replay_off : slow_off);
		for (uint32_t k = 0; k < vc->deopt_count; ++k) {
			e->art->deopts[vc->deopt[k]].slow = slow_off;
			e->art->deopts[vc->deopt[k]].recovery = slow_off;
		}
		if (vc->fp_rewind)
			rv_v_fp_fault(e, vc->fp_probe, replay[vc->fp_rewind - 1]);
		if (vc->fp_saved) {
			/* A replay can also arrive from a load with a different SEW. */
			rv_put(e, rv_vset(1));
			uint64_t saved = vc->fp_saved, copies = vc->fp_copies;
			while (saved) {
				rv_v_op(e, 23, VV, (unsigned)__builtin_ctzll(saved), 0, (unsigned)__builtin_ctzll(copies));
				saved &= saved - 1u;
				copies &= copies - 1u;
			}
		}
		if (vc->sync_exit) {
			if (e->defer_mutation)
				rv_addi(e, R_T4, R_T4, 1);
			rv_v_flush_deferred_zext(e, vc->origin, true);
			rv_fault_defer_flags_origin(e, vc->origin + 1);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin - 1));
			rv_li(e, R_A0, C64_EXIT_BLOCK | ((uint64_t)(vc->origin + 1) << 8));
			rv_cold_return(e, e->unit->origins[vc->origin].pc.value + 4, false);
			continue;
		}
		if (e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
		rv_v_flush_deferred_zext(e, vc->origin, false);
		if (vc->flush_fflags || vc->fp_rewind)
			cold_nx(e, vc->fp_rewind ? R_A0 : vc->saved_nx ? R_A3 : R_T0);
		if (vc->deopt_count && rv_has(e, C64_RVV) && !vc->fp_saved && !vc->q_dirty)
			rv_put(e, rv_vset(1)); /* Clear vstart after a partial vector load/store fault. */
		int64_t pin_delta = (int64_t)(e->unit->origins[vc->origin].pc.value - e->unit->entry.value);
		bool share_pin = (e->loop_q_pin || e->loop_f_pin) && !vc->fcmp_materialize &&
						(vc->q_dirty & e->loop_q_pin) == e->loop_q_pin &&
						(vc->f_dirty & e->loop_f_pin) == e->loop_f_pin &&
						(((vc->f_double ^ e->loop_f_double) & e->loop_f_pin) == 0) &&
						e->chain && !e->art->key.exact && e->art->cold_offset &&
						pin_delta >= -2048 && pin_delta <= 2047 &&
						e->art->reloc_count + 96u < C64_RELOCS;
		if (share_pin) {
			rv_vector_cold_state(e, vc->q_dirty & ~e->loop_q_pin, vc->f_dirty & ~e->loop_f_pin,
								vc->f_double, false, vc->flush_vxsat);
			rv_fault_defer_flags_origin(e, vc->origin);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin));
			if (pin_guard_off) {
				rv_addi(e, R_A1, 0, (int)pin_delta);
				rv_bind(e, rv_edge(e, rv_j(0, 0)), pin_guard_off);
			} else {
				rv_addi(e, R_A1, 0, (int)pin_delta);
				pin_guard_off = rv_offset(e);
				rv_vector_cold_state(e, e->loop_q_pin, e->loop_f_pin, e->loop_f_double, false,
									false);
				if (e->cold_guard_off) {
					rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_guard_off);
				} else {
					e->cold_guard_off = rv_offset(e);
					rv_li(e, R_A0, C64_GUARD_EXIT);
					if (e->cold_ret_off) {
						rv_bind(e, rv_edge(e, rv_j(0, 0)), e->cold_ret_off);
					} else {
						e->cold_ret_off = rv_offset(e);
						rv_li(e, R_A2, e->unit->entry.value);
						rv_alu(e, R_A1, 0, R_A1, R_A2, 0);
						rv_capsule_transfer(e, false);
						rv_chain_return(e);
					}
				}
			}
		} else {
			rv_vector_cold_state(e, vc->q_dirty, vc->f_dirty, vc->f_double, false, vc->flush_vxsat);
			if (vc->fcmp_materialize)
				rv_v_materialize_fcmp_nzcv(e, vc->fcmp_rn, vc->fcmp_rm, vc->fcmp_fmt, vc->fcmp_zero);
			else
				rv_fault_defer_flags_origin(e, vc->origin);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin));
			rv_cold_return(e, e->unit->origins[vc->origin].pc.value, true);
		}
		if (vc->has_hi_tlb) {
			rv_bind(e, vc->hi_tlb_br, rv_offset(e));
			unsigned r_tbl = vc->hi_tlb_keep_t0 ? R_T1 : R_T0;
			unsigned r_idx = vc->hi_tlb_keep_t0 ? R_T2 : R_T1;
			unsigned r_tmp = vc->hi_tlb_keep_t0 ? R_A3 : R_T2;
			rv_put(e, rv_i(RV_LOAD, r_tbl, 3, R_FRAME, offsetof(c64_native_frame, hi_tlb)));
			rv_bind(e, rv_edge(e, rv_b(0, r_tbl, 0, 0)), slow_off);
			rv_shift_i(e, R_A2, R_A1, 12, C64_SHIFT_LSR);
			rv_shift_i(e, r_idx, R_A2, 64 - C64_HI_TLB_BITS, C64_SHIFT_LSL);
			rv_shift_i(e, r_idx, r_idx, 64 - C64_HI_TLB_BITS - 4, C64_SHIFT_LSR);
			rv_alu(e, r_tbl, 0, r_tbl, r_idx, 0);
			rv_put(e, rv_i(RV_LOAD, r_idx, 3, r_tbl, offsetof(c64_hi_tlb_entry, tag)));
			rv_shift_i(e, r_tmp, R_A2, C64_HI_TAG_SHIFT, C64_SHIFT_LSL);
			rv_alu(e, r_idx, 4, r_idx, r_tmp, 0);
			rv_shift_i(e, r_tmp, r_idx, C64_HI_TAG_SHIFT, C64_SHIFT_LSR);
			rv_bind(e, rv_edge(e, rv_b(1, r_tmp, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_IMM, r_idx, 7, r_idx, vc->hi_tlb_write ? C64_HI_FAST_WRITE : C64_HI_READ));
			rv_bind(e, rv_edge(e, rv_b(0, r_idx, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_LOAD, R_A2, 3, r_tbl, offsetof(c64_hi_tlb_entry, host)));
			rv_alu(e, R_A2, 0, R_A2, R_A1, 0);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->hi_tlb_resume);
		}
		if (vc->page2_span) {
			uint32_t page2_fail = emit_replay ? replay_off : slow_off;
			rv_bind(e, vc->page2_br, rv_offset(e));
			rv_addi(e, R_T0, vc->page2_reg, (int)vc->page2_span);
			rv_shift_i(e, R_T1, R_T0, rv_aperture_bits(e), C64_SHIFT_LSR);
			rv_bind(e, rv_edge(e, rv_b(1, R_T1, 0, 0)), page2_fail);
			rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
			rv_alu(e, R_T1, 0, R_T1, R_T0, 0);
			rv_put(e, rv_i(RV_LOAD, R_T1, 4, R_T1, 0));
			rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1,
							C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS));
			rv_addi(e, R_T1, R_T1, -(int)C64_PERM_WRITE);
			rv_bind(e, rv_edge(e, rv_b(1, R_T1, 0, 0)), page2_fail);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->page2_resume);
		}
	}
}

/* Keep a speculative load out of the context. The first destination of
	a pair was flushed before taking the cold snapshot, since the second
	load can fault after the first register has already been overwritten. */
static bool load_cached(rv_emitter *e, struct rv_vec_cold *vc, const c64_helper *h,
						unsigned i, unsigned base, int disp) {
	if (!e->f_reg[h->rd] || h->count > 2 ||
		(h->count == 2 && (h->rd == h->second || !e->f_reg[h->second])) ||
		(h->size < 4 && i >= e->sfp_batch_end))
		return false;
	for (unsigned k = 0; k < h->count; ++k) {
		unsigned fr = e->f_reg[c64_transfer_register(h, k)];
		int off = disp + (int)(k * h->size);
		vec_deopt(e, vc, h, i, k);
		if (h->size < 4) {
			rv_put(e, rv_i(RV_LOAD, R_T0, h->size == 1 ? 4u : 5u, base, off));
			rv_put(e, rv_float(RV_FMOVE_FROM_INT, 0, 0, fr, R_T0, 0));
		} else
			rv_put(e, rv_i(RV_FLOAD, fr, h->size == 8 ? 3u : 2u, base, off));
		rv_f_mark_used(e, fr);
	}
	uint32_t writes = h->effects.write_vec;
	e->q_loaded &= ~writes;
	e->q_dirty &= ~writes;
	e->f_loaded |= writes;
	e->f_dirty |= writes;
	e->f_double = h->size == 8 ? e->f_double | writes : e->f_double & ~writes;
	return true;
}

void rv_v_memory_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
	bool non_rvv_q_checked = !rv_has(e, C64_RVV) &&
							(is_ldst || (h->size == 16 && (!h->load || h->count > 2)));
	bool vec_hi_win = !rv_has(e, C64_GUARD) && rv_has(e, C64_DIRECT_VA) && rv_has(e, C64_HI_VA) &&
					rv_has(e, C64_FAST_STORES) && !e->art->key.exact && !non_rvv_q_checked &&
					!(rv_has(e, C64_WIDE_APERTURE) && !rv_has(e, C64_BIASED));
	bool direct = rv_has(e, C64_DIRECT_VA) &&
				(((rv_has(e, C64_GUARD) || vec_hi_win) && !non_rvv_q_checked) ||
				e->art->key.exact || !rv_has(e, C64_HI_VA));
	bool fast_guard = direct && (rv_has(e, C64_GUARD) || vec_hi_win) && !non_rvv_q_checked;
	bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
	bool simple_off = simple_offset(h);
	bool range_proven = fast_guard && !vec_hi_win && e->q_range_ok[i] && i >= e->fp_batch.end &&
						i >= e->sfp_batch_end;
	bool lane0_q_store = !h->load && h->lane && h->lane_index == 0 && rv_has(e, C64_RVV) &&
						h->count == 1 && (e->q_loaded & rv_v_bit(h->rd)) &&
						!(e->f_dirty & rv_v_bit(h->rd));
	unsigned load_tmp[2] = {32u, 32u}, q_addr = R_A0;
	unsigned q_elem = e->vec_indexed[i] ? e->vec_indexed[i]
					: e->vec_q_elem[i] ? e->vec_q_elem[i] : 1u;
	struct rv_vec_cold *vc = nullptr;
	/* Prepare operand registers before recording cold state so any fault
		or guard exit sees consistent architectural pre-instruction values. */
	uint32_t pre_overwritten = 0;
	if (fast_guard) {
		if (h->lane) {
			if (!lane0_q_store) {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
				}
			}
		} else if (is_ldst || h->size == 16) {
			if (!rv_has(e, C64_RVV)) {
				/* Non-RVV Q loads stage all 64-bit halves before committing ctx->v[]. */
				for (unsigned k = 0; k < h->count; ++k)
					rv_v_flush_scalar_one(e, c64_transfer_register(h, k));
			} else if (h->load) {
				/* A fault may leave a prefix of vd overwritten. Load into a
					clean scratch when possible and keep the original dirty Q
					in the cold snapshot until the whole transfer succeeds.
					When range_proven guarantees mapped readable pages, load
					directly into q without load_tmp or vmv.v.v. */
				if (!range_proven) {
					bool pair_distinct = !is_ldst && h->count == 2 && h->size == 16 &&
										c64_transfer_register(h, 0) != c64_transfer_register(h, 1);
					uint32_t reserved = e->q_dirty | e->loop_q_pin | e->loop_q_ro | h->effects.write_vec;
					for (unsigned k = 0; k < h->count; ++k) {
						unsigned q = c64_transfer_register(h, k);
						if (i < e->fp_batch.end && h->count == 1 && (e->q_dirty & rv_v_bit(q))) {
							load_tmp[0] = e->fp_batch.mask;
							continue;
						}
						if (!is_ldst && (h->count == 1 || pair_distinct) && (e->q_dirty & rv_v_bit(q)) &&
							!(e->f_dirty & rv_v_bit(q)) && reserved != UINT32_MAX) {
							load_tmp[k] = rv_v_scratch(e, &reserved);
							continue;
						}
						rv_v_flush_one(e, q);
						rv_v_flush_scalar_one(e, q);
						pre_overwritten |= rv_v_bit(q);
					}
				}
			} else {
				bool need_load = false;
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					if (e->f_dirty & rv_v_bit(q)) {
						rv_v_flush_scalar_one(e, q);
						e->q_loaded &= ~rv_v_bit(q);
					}
					if (!(e->q_loaded & rv_v_bit(q)))
						need_load = true;
				}
				if (need_load) {
					rv_v_config(e, q_elem);
					for (unsigned k = 0; k < h->count; ++k)
						rv_v_load(e, c64_transfer_register(h, k));
				}
			}
		} else if (h->id != C64_H_LD1R && h->load && h->count == 2 &&
					(h->size == 4 || h->size == 8)) {
			unsigned q0 = c64_transfer_register(h, 0), q1 = c64_transfer_register(h, 1);
			if (q0 != q1 && e->f_reg[q0] && e->f_reg[q1]) {
				rv_v_flush_scalar_one(e, q0);
				rv_v_flush_one(e, q0);
				pre_overwritten |= rv_v_bit(q0);
			}
		} else if (h->id != C64_H_LD1R && !h->load) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				bool cached_f = e->f_reg[q] && (h->size == 4 || h->size == 8) &&
								(e->f_loaded & rv_v_bit(q)) &&
								(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
				bool cached_q = rv_has(e, C64_RVV) &&
								(e->q_loaded & rv_v_bit(q)) && !(e->f_dirty & rv_v_bit(q));
				if (!cached_f && !cached_q) {
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
				}
			}
		}
		unsigned total = (unsigned)h->count * h->size;
		bool gpr_checked = !vec_hi_win &&
							(range_proven || (simple_off && (e->checked_gpr & rv_v_bit(h->rn)) != 0));
		bool page_safe = vec_hi_win
							? (h->load || total == 1u)
							: (h->load || range_proven ||
							(skip_gen && (h->count <= 1 ||
											(gpr_checked && (e->aligned_bases & rv_v_bit(h->rn)) &&
											total <= e->alignment &&
											(h->offset & ((uint64_t)total - 1)) == 0))));
		bool direct_off = !vec_hi_win && page_safe && !writeback(h) &&
							(!rv_has(e, C64_BIASED) || (rv_has(e, C64_GUARD) && e->bias_reg)) &&
							(h->load || skip_gen);
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = i,
									.q_dirty = e->q_dirty & ~pre_overwritten,
									.f_dirty = e->f_dirty & ~pre_overwritten,
									.f_double = e->f_double,
									.fcmp_rn = e->fcmp_def_rn,
									.fcmp_rm = e->fcmp_def_rm,
									.fcmp_fmt = e->fcmp_def_fmt,
									.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
									.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
									.defer_flag = rv_v_needs_defer_flag(e, i),
									.fcmp_materialize = e->fcmp_deferred,
									.fcmp_zero = e->fcmp_def_zero};
		if (i < e->fp_batch.end) {
			const struct rv_fp_batch *b = &e->fp_batch;
			vc->fp_rewind = b->cold + 1;
			vc->fp_probe = (rv_fp_result){.kind = RV_FP_VECTOR, .size = b->size,
											.tmp = b->tmp, .mask = b->mask, .tiny_dsts = b->tiny};
		} else if (i < e->sfp_batch_end) {
			vc->fp_rewind = e->sfp_batch_cold + 1;
			vc->fp_probe = (rv_fp_result){.kind = RV_FP_SCALAR, .tiny_dsts = e->sfp_batch_tiny,
											.size = e->vec_cold[e->sfp_batch_cold].fp_probe.size};
		}
		unsigned direct_base = 0;
		if (!gpr_checked && direct_off && simple_off) {
			/* Check the base, so adjacent vector/scalar accesses can share the
				aperture proof until the next write to this GPR. */
			direct_base = rv_v_gpr(e, h->rn, (i && e->nx_in_a0_at == i) ? R_A1 : R_A0, true);
			rv_shift_i(e, R_T0, direct_base, rv_aperture_bits(e), C64_SHIFT_LSR);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->checked_gpr |= rv_v_bit(h->rn);
			if (e->gpr_val[h->rn])
				e->checked_val[e->gpr_val[h->rn] - 1] = true;
			gpr_checked = true;
		}
		if (e->vec_indexed[i] && (h->load || skip_gen)) {
			/* Keep the preceding FP group's flags live across Q/scalar transfers.
				A fault still drains hardware NX at this instruction's own PC. */
			if (i && e->nx_in_a3_at == i &&
				(h->size == 16 || (h->size < 16 && h->count <= 2 && !is_ldst && !h->lane &&
									h->id != C64_H_LD1R)))
				e->nx_in_a3_at = i + 1;
			else if (h->size == 16 && i && e->nx_in_a0_at == i) {
				q_addr = R_A1;
				e->nx_in_a0_at = i + 1;
			} else if (h->size < 16 && h->count <= 2 && !is_ldst && !h->lane &&
						h->id != C64_H_LD1R && i && e->nx_in_a0_at == i) {
				rv_move(e, R_A3, R_A0);
				e->nx_in_a3_at = i + 1;
			}
			indexed_address(e, h, q_addr);
			if (!h->load && h->size == 16) {
				/* Never commit half a vector before a second-page fault.
					At 8-byte alignment only offset 4088 can straddle. Verify the
					second page is writable in an inline cold stub before replaying. */
				bool cold_p2 = !rv_has(e, C64_BIASED) && !e->art->key.exact && skip_gen;
				vc->replay_fail = true;
				if (q_elem == 8) {
					rv_addi(e, R_T0, q_addr, 8);
					rv_shift_i(e, R_T0, R_T0, 52, C64_SHIFT_LSL);
					if (cold_p2 && total > 1u && total <= 64u) {
						vc->page2_br = rv_edge(e, rv_b(0, R_T0, 0, 0));
						vc->page2_reg = (uint8_t)q_addr;
						vc->page2_span = (uint8_t)(total - 1u);
						vc->page2_resume = rv_offset(e);
					} else {
						vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
					}
				} else
					guard_page(e, vc, q_addr, total, cold_p2);
			}
		} else if (gpr_checked && direct_off) {
			unsigned base = direct_base
								? direct_base
								: rv_v_gpr(e, h->rn, (i && e->nx_in_a0_at == i) ? R_A1 : R_A0, true);
			if (rv_has(e, C64_BIASED)) {
				unsigned bdst = (i && e->nx_in_a0_at == i && h->size < 16) ? R_A1 : R_A0;
				rv_alu(e, bdst, 0, base, e->bias_reg, 0);
				base = bdst;
			}
			if (h->size < 16 && !is_ldst && !h->lane && h->id != C64_H_LD1R && h->count <= 2 &&
				(int64_t)h->offset >= -2048 && (int64_t)h->offset + (int64_t)total <= 2047) {
				if (i && e->nx_in_a3_at == i)
					e->nx_in_a3_at = i + 1;
				else if (base != R_A0 && i && e->nx_in_a0_at == i)
					e->nx_in_a0_at = i + 1;
				/* Direct-offset scalar/pair FP access off an already-guarded base. */
				int base_disp = (int)h->offset;
				if (rv_has(e, C64_STRICT_ALIGN) && h->size > 1 &&
					!((e->aligned_bases & rv_v_bit(h->rn)) && h->size <= e->alignment &&
						(h->offset & ((uint64_t)h->size - 1)) == 0)) {
					unsigned chk = base;
					if ((base_disp & ((int)h->size - 1)) != 0) {
						rv_addi(e, R_T0, base, base_disp);
						chk = R_T0;
					}
					rv_put(e, rv_i(RV_IMM, R_T0, 7, chk, (int)h->size - 1));
					vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				}
				unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
				if (h->load) {
					if (!load_cached(e, vc, h, i, base, base_disp)) {
						for (unsigned k = 0; k < h->count; ++k) {
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_i(RV_LOAD, k ? R_T1 : R_T0, w == 3 ? 3u : w + 4u, base,
											base_disp + (int)(k * h->size)));
						}
						for (unsigned k = 0; k < h->count; ++k) {
							unsigned q = c64_transfer_register(h, k);
							if (rv_has(e, C64_RVV) && (e->rvv_vec_regs & rv_v_bit(q))) {
								rv_v_config(e, 8);
								rv_v_op(e, 23, VI, q, 0, 0);
								rv_v_op(e, 16, MVX, q, 0, k ? R_T1 : R_T0);
								e->q_loaded |= rv_v_bit(q);
								e->q_dirty |= rv_v_bit(q);
							} else {
								int voff = rv_v_vec_offset(q);
								rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), k ? R_T1 : R_T0, voff));
								rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
								e->q_loaded &= ~rv_v_bit(q);
								e->q_dirty &= ~rv_v_bit(q);
							}
							e->f_loaded &= ~rv_v_bit(q);
							e->f_dirty &= ~rv_v_bit(q);
						}
					}
				} else {
					for (unsigned k = 0; k < h->count; ++k) {
						unsigned q = c64_transfer_register(h, k);
						bool cached_f = e->f_reg[q] && (h->size == 4 || h->size == 8) &&
										(e->f_loaded & rv_v_bit(q)) &&
										(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
						if (cached_f) {
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, base, e->f_reg[q],
											base_disp + (int)(k * h->size)));
						} else {
							int voff = rv_v_vec_offset(q);
							rv_v_flush_scalar_one(e, q);
							rv_v_flush_one(e, q);
							rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_s(RV_STORE, w, base, R_T0,
											base_disp + (int)(k * h->size)));
						}
					}
					if (!e->defer_mutation)
						rv_addi(e, R_T4, R_T4, 1);
				}
				rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
									: offsetof(c64_native_frame, direct_stores));
				return;
			}
			if (h->offset)
				rv_addi(e, R_A0, base, (int)h->offset);
			else
				rv_move(e, R_A0, base);
		} else if (vec_hi_win) {
			vc->replay_fail = true;
			bool can_cache = simple_off && !writeback(h) &&
							(int64_t)h->offset >= 0 && (int64_t)h->offset <= 2047;
			unsigned hit = 2u;
			if (can_cache) {
				for (unsigned hk = 0; hk < 2u; ++hk) {
					if (e->hi_win_cache_reg[hk] && e->hi_win_cached_gpr[hk] == h->rn) {
						hit = hk;
						break;
					}
				}
			}
			if ((h->load || skip_gen) && h->size < 16 && !is_ldst && !h->lane &&
				h->id != C64_H_LD1R && h->count <= 2 && i) {
				if (e->nx_in_a3_at == i)
					e->nx_in_a3_at = i + 1;
				else if (e->nx_in_a0_at == i) {
					rv_move(e, R_A3, R_A0);
					e->nx_in_a3_at = i + 1;
				}
			}
			if (hit < 2u) {
				e->hi_win_cache_lru = (uint8_t)(hit ^ 1u);
				if (h->offset)
					rv_addi(e, R_A0, e->hi_win_cache_reg[hit], (int)h->offset);
				else
					rv_move(e, R_A0, e->hi_win_cache_reg[hit]);
				if (!page_safe)
					guard_page(e, vc, R_A0, total, false);
			} else if (can_cache && e->hi_win_cache_reg[0]) {
				unsigned base = rv_v_gpr(e, h->rn, R_A0, true);
				unsigned slot = e->hi_win_cache_reg[1] ? e->hi_win_cache_lru : 0u;
				unsigned tbl = e->hi_win_reg;
				rv_shift_i(e, R_T0, base, C64_HI_WIN_SHIFT, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_T0, C64_HI_WIN_BITS, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
				if (!tbl) {
					rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, RV_HI_WIN_OFF));
					tbl = R_T1;
				}
				if (rv_has(e, C64_ZBA))
					rv_put(e, rv_scalar(RV_SH3ADD, R_T1, R_T0, tbl));
				else {
					rv_shift_i(e, R_T0, R_T0, 3, C64_SHIFT_LSL);
					rv_alu(e, R_T1, 0, tbl, R_T0, 0);
				}
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
				rv_alu(e, e->hi_win_cache_reg[slot], 0, base, R_T0, 0);
				e->hi_win_cached_gpr[slot] = (uint8_t)h->rn;
				e->hi_win_cached_val[slot] = e->gpr_val[h->rn];
				e->hi_win_cache_lru = (uint8_t)(slot ^ 1u);
				if (h->offset)
					rv_addi(e, R_A0, e->hi_win_cache_reg[slot], (int)h->offset);
				else
					rv_move(e, R_A0, e->hi_win_cache_reg[slot]);
				if (!page_safe)
					guard_page(e, vc, R_A0, total, false);
			} else {
				unsigned addr_r = (i && e->nx_in_a0_at == i) ? R_A1 : R_A0;
				address_to(e, h, addr_r);
				if (!page_safe)
					guard_page(e, vc, addr_r, total, false);
				unsigned tbl = e->hi_win_reg;
				rv_shift_i(e, R_T0, addr_r, C64_HI_WIN_SHIFT, C64_SHIFT_LSR);
				rv_shift_i(e, R_T1, R_T0, C64_HI_WIN_BITS, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
				if (!tbl) {
					rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, RV_HI_WIN_OFF));
					tbl = R_T1;
				}
				if (rv_has(e, C64_ZBA))
					rv_put(e, rv_scalar(RV_SH3ADD, R_T1, R_T0, tbl));
				else {
					rv_shift_i(e, R_T0, R_T0, 3, C64_SHIFT_LSL);
					rv_alu(e, R_T1, 0, tbl, R_T0, 0);
				}
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
				rv_alu(e, R_A0, 0, addr_r, R_T0, 0);
			}
		} else {
			unsigned addr_r = (!rv_has(e, C64_BIASED) && !(i && e->nx_in_a0_at == i)) ? R_A0 : R_A1;
			if (!gpr_checked && !e->vec_indexed[i] && rv_has(e, C64_GUARD) &&
				simple_off && !writeback(h)) {
				unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
				rv_shift_i(e, R_T0, base, rv_aperture_bits(e), C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				e->checked_gpr |= rv_v_bit(h->rn);
				if (e->gpr_val[h->rn])
					e->checked_val[e->gpr_val[h->rn] - 1] = true;
				address_to(e, h, addr_r);
			} else {
				bool can_hoist_idx_base = false;
				if (!gpr_checked && !e->vec_indexed[i] && h->id == C64_H_V_INDEXED &&
					!rv_has(e, C64_BIASED) && !e->art->key.exact && h->rn < 31 && h->rm < 31 &&
					rv_has(e, C64_INDEX_GUARD) && h->shift <= 3 &&
					!(e->checked_gpr & rv_v_bit(h->rn)) &&
					!(e->deferred_zext & rv_v_bit(h->rm))) {
					unsigned ext = (h->word >> 13) & 7u;
					bool zero32_idx = ext == C64_UXTW ||
									(ext == C64_UXTX &&
									((e->zero32_gpr & rv_v_bit(h->rm)) ||
										(e->gpr_val[h->rm] && rv_is_zero32(e, e->gpr_val[h->rm]))));
					if (zero32_idx) {
						for (uint32_t j = i + 1u; j < e->unit->instructions; ++j) {
							if (e->diamond_join[j])
								break;
							if (e->unit->origins[j].opcode != C64_OP_SIMD)
								continue;
							c64_helper nh;
							if (rv_classify_helper(e->unit->origins[j].word, &nh) &&
								nh.id == C64_H_V_INDEXED && nh.rn == h->rn) {
								can_hoist_idx_base = true;
								break;
							}
						}
					}
				}
				if (can_hoist_idx_base) {
					unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
					rv_shift_i(e, R_T0, base, rv_aperture_bits(e), C64_SHIFT_LSR);
					vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
					e->checked_gpr |= rv_v_bit(h->rn);
					if (e->gpr_val[h->rn])
						e->checked_val[e->gpr_val[h->rn] - 1] = true;
				}
				address_to(e, h, addr_r);
				if (!gpr_checked && !e->vec_indexed[i]) {
					bool idx_guarded = false;
					uint32_t idx_key = 0;
					bool can_dedup = h->id == C64_H_V_INDEXED && !rv_has(e, C64_BIASED) &&
									!e->art->key.exact && h->rn < 32 && h->rm < 31;
					if (can_dedup) {
						unsigned ext = (h->word >> 13) & 7u;
						bool zero32_idx = ext == C64_UXTW ||
										(ext == C64_UXTX &&
										((e->zero32_gpr & rv_v_bit(h->rm)) ||
										(e->gpr_val[h->rm] && rv_is_zero32(e, e->gpr_val[h->rm]))));
						if (zero32_idx && rv_has(e, C64_INDEX_GUARD) && h->shift <= 3 &&
							(e->checked_gpr & rv_v_bit(h->rn)) &&
							!(e->deferred_zext & rv_v_bit(h->rm))) {
							idx_guarded = true;
						} else {
							idx_key = (uint32_t)h->rn | ((uint32_t)h->rm << 5) |
									((uint32_t)ext << 10) | ((uint32_t)h->shift << 13) |
									UINT32_C(1) << 16;
							for (unsigned vk = 0; vk < e->vec_idx_count; ++vk) {
								if (e->vec_idx_key[vk] == idx_key) {
									idx_guarded = true;
									break;
								}
							}
						}
					}
					if (!idx_guarded) {
						rv_shift_i(e, R_T0, addr_r, rv_aperture_bits(e), C64_SHIFT_LSR);
						vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
						if (can_dedup && idx_key) {
							if (e->vec_idx_count < 4u)
								e->vec_idx_key[e->vec_idx_count++] = idx_key;
							else
								e->vec_idx_key[0] = idx_key;
						}
						if (simple_off && !writeback(h) && h->offset == 0) {
							e->checked_gpr |= rv_v_bit(h->rn);
							if (e->gpr_val[h->rn])
								e->checked_val[e->gpr_val[h->rn] - 1] = true;
						}
					}
				} else {
					vc->replay_fail = true;
				}
			}
			if (!page_safe || (!h->load && h->size == 16 && h->address_mode == C64_ADDR_REGISTER))
				guard_page(e, vc, addr_r, total,
							!h->load && skip_gen && !rv_has(e, C64_BIASED) && !e->art->key.exact);
			if (!h->load && !skip_gen) {
				rv_shift_i(e, R_A3, addr_r, 12, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
			}
			if ((h->load || skip_gen) && h->size < 16 && !is_ldst && !h->lane &&
				h->id != C64_H_LD1R && h->count <= 2 && i) {
				if (e->nx_in_a3_at == i)
					e->nx_in_a3_at = i + 1;
				else if (e->nx_in_a0_at == i) {
					rv_move(e, R_A3, R_A0);
					e->nx_in_a3_at = i + 1;
				}
			}
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A0, 0, addr_r, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A0, 0, addr_r, R_A0, 0);
				}
			} else if (addr_r != R_A0)
				rv_move(e, R_A0, addr_r);
		}
	} else {
		bool allow_bus = rv_has(e, C64_DIRECT_VA) && !e->art->key.exact && !non_rvv_q_checked;
		if (allow_bus) {
			if (e->vec_cold_count == C64_BLOCK_INSNS) {
				e->status = C64_ERR_CAPACITY;
				return;
			}
			rv_vector_flush(e);
			vc = &e->vec_cold[e->vec_cold_count++];
			*vc = (struct rv_vec_cold){.origin = i,
										.replay_fail = true,
										.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
										.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
										.defer_flag = rv_v_needs_defer_flag(e, i)};
			if (i < e->fp_batch.end) {
				const struct rv_fp_batch *b = &e->fp_batch;
				vc->fp_rewind = b->cold + 1;
				vc->fp_probe = (rv_fp_result){.kind = RV_FP_VECTOR, .size = b->size,
												.tmp = b->tmp, .mask = b->mask, .tiny_dsts = b->tiny};
			} else if (i < e->sfp_batch_end) {
				vc->fp_rewind = e->sfp_batch_cold + 1;
				vc->fp_probe = (rv_fp_result){.kind = RV_FP_SCALAR, .tiny_dsts = e->sfp_batch_tiny,
												.size = e->vec_cold[e->sfp_batch_cold].fp_probe.size};
			}
		}
		if (direct) {
			address(e, h);
			direct_address(e, h, i, allow_bus);
		} else {
			unsigned align_elem = 1u;
			if (is_ldst && (rv_has(e, C64_STRICT_ALIGN) || rv_has(e, C64_RVV)))
				align_elem = 1u << ((h->word >> 10) & 3u);
			else if (rv_has(e, C64_STRICT_ALIGN) && !is_ldst && h->size > 1 && h->size < 16 &&
					(vc || h->id == C64_H_LD1R || h->lane))
				align_elem = h->size;
			checked_address(e, h, i, allow_bus, align_elem);
		}
	}
	static const unsigned load_tmps[4] = {R_T0, R_T1, R_T2, R_A3};
	bool strict_inline_sub16 = rv_has(e, C64_STRICT_ALIGN) && !vc && !is_ldst &&
								h->id != C64_H_LD1R && !h->lane && h->size > 1 && h->size < 16;
	if (direct && rv_has(e, C64_STRICT_ALIGN) && !is_ldst && h->size < 16) {
		unsigned elem = h->size;
		if (elem > 1 && !strict_inline_sub16) {
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)elem - 1));
			if (vc) {
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			} else {
				uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_v_slow(e, i);
				rv_bind(e, aligned_ok, rv_offset(e));
			}
		}
	}
	if (h->id == C64_H_LD1R) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		for (unsigned k = 0; k < h->count; ++k) {
			vec_deopt(e, vc, h, i, k);
			rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
							(int)(k * h->size)));
		}
		if (!rv_has(e, C64_RVV)) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				unsigned reg = load_tmps[k];
				if (h->size == 1) {
					rv_shift_i(e, R_A1, reg, 8, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
					rv_shift_i(e, R_A1, reg, 16, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
					rv_shift_i(e, R_A1, reg, 32, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
				} else if (h->size == 2) {
					rv_shift_i(e, R_A1, reg, 16, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
					rv_shift_i(e, R_A1, reg, 32, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
				} else if (h->size == 4) {
					rv_shift_i(e, R_A1, reg, 32, C64_SHIFT_LSL);
					rv_alu(e, reg, 6, reg, R_A1, 0);
				}
				int voff = rv_v_vec_offset(q);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), reg, voff));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), h->length == 16 ? reg : 0u, voff + 8));
				e->f_loaded &= ~rv_v_bit(q);
				e->f_dirty &= ~rv_v_bit(q);
			}
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_config(e, h->size);
				rv_v_op(e, 23, VX, q, 0, load_tmps[k]);
				if (h->length == 8) {
					rv_v_config(e, 8);
					rv_v_op(e, 16, MVV, R_T0, q, 0);
					rv_v_op(e, 23, VI, q, 0, 0);
					rv_v_op(e, 16, MVX, q, 0, R_T0);
				}
				e->q_dirty |= rv_v_bit(q);
				e->q_loaded |= rv_v_bit(q);
				e->f_loaded &= ~rv_v_bit(q);
				e->f_dirty &= ~rv_v_bit(q);
			}
		}
	} else if (h->lane) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		int lane_disp = (int)(h->lane_index * h->size);
		if (h->load) {
			/* Flush dirty vector/FP state before loading into load_tmps[0] (R_T0),
				since rv_v_flush_one() uses R_T0 as its context address scratch register. */
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
			}
			for (unsigned k = 0; k < h->count; ++k) {
				vec_deopt(e, vc, h, i, k);
				rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
								(int)(k * h->size)));
			}
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), load_tmps[k], rv_v_vec_offset(q) + lane_disp));
				e->q_loaded &= ~rv_v_bit(q);
				e->q_dirty &= ~rv_v_bit(q);
				e->f_loaded &= ~rv_v_bit(q);
				e->f_dirty &= ~rv_v_bit(q);
			}
		} else if (lane0_q_store) {
			unsigned q = c64_transfer_register(h, 0);
			rv_v_config(e, h->size);
			rv_v_op(e, 16, MVV, R_T0, q, 0); /* vmv.x.s t0, vq */
			vec_deopt(e, vc, h, i, 0);
			rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, 0));
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
				rv_put(e, rv_i(RV_LOAD, R_T0, w == 3 ? 3u : w + 4u, rv_ctx(e),
								rv_v_vec_offset(q) + lane_disp));
				vec_deopt(e, vc, h, i, k);
				rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
			}
		}
	} else if (is_ldst) {
		unsigned elem = 1u << ((h->word >> 10) & 3u);
		if (direct && (rv_has(e, C64_STRICT_ALIGN) || rv_has(e, C64_RVV)) && elem > 1) {
			/* Strict-alignment cores and RVV cores without unaligned element
				vector access raise SIGBUS (BUS_ADRALN) when the effective
				address is not elem-aligned. */
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)(elem - 1)));
			if (vc) {
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			} else {
				uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_v_slow(e, i);
				rv_bind(e, aligned_ok, rv_offset(e));
			}
		}
		if (!rv_has(e, C64_RVV)) {
			unsigned lanes = h->size / elem;
			unsigned w = elem == 8 ? 3u : elem == 4 ? 2u : elem == 2 ? 1u : 0u;
			unsigned load_f3 = w == 3u ? 3u : w + 4u;
			if (!h->load) {
				for (unsigned k = 0; k < h->count; ++k)
					rv_v_flush_scalar_one(e, h->rd + k);
			}
			if (lanes <= 4u) {
				for (unsigned lane = 0; lane < lanes; ++lane) {
					for (unsigned r = 0; r < h->count; ++r) {
						int moff = (int)((lane * h->count + r) * elem);
						int voff = rv_v_vec_offset(h->rd + r) + (int)(lane * elem);
						if (h->load) {
							rv_put(e, rv_i(RV_LOAD, R_T0, load_f3, R_A0, moff));
							rv_put(e, rv_s(RV_STORE, w, rv_ctx(e), R_T0, voff));
						} else {
							rv_put(e, rv_i(RV_LOAD, R_T0, load_f3, rv_ctx(e), voff));
							rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, moff));
						}
					}
				}
			} else {
				rv_addi(e, R_A1, rv_ctx(e), rv_v_vec_offset(h->rd));
				rv_addi(e, R_T1, 0, (int)lanes);
				uint32_t loop = rv_offset(e);
				for (unsigned r = 0; r < h->count; ++r) {
					int moff = (int)(r * elem);
					int voff = (int)(r * sizeof(c64_vector128));
					if (h->load) {
						rv_put(e, rv_i(RV_LOAD, R_T0, load_f3, R_A0, moff));
						rv_put(e, rv_s(RV_STORE, w, R_A1, R_T0, voff));
					} else {
						rv_put(e, rv_i(RV_LOAD, R_T0, load_f3, R_A1, voff));
						rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, moff));
					}
				}
				rv_addi(e, R_A0, R_A0, (int)(h->count * elem));
				rv_addi(e, R_A1, R_A1, (int)elem);
				rv_addi(e, R_T1, R_T1, -1);
				rv_bind(e, rv_edge(e, rv_b(1, R_T1, 0, 0)), loop);
			}
			if (h->load) {
				if (h->size == 8) {
					for (unsigned r = 0; r < h->count; ++r)
						rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, rv_v_vec_offset(h->rd + r) + 8));
				}
				for (unsigned r = 0; r < h->count; ++r) {
					unsigned q = h->rd + r;
					e->f_loaded &= ~rv_v_bit(q);
					e->f_dirty &= ~rv_v_bit(q);
				}
			}
		} else {
			if (!h->load) {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					if (e->f_dirty & rv_v_bit(q)) {
						rv_v_flush_scalar_one(e, q);
						e->q_loaded &= ~rv_v_bit(q);
					}
					if (!(e->q_loaded & rv_v_bit(q))) {
						rv_v_config(e, 1);
						rv_v_load(e, q);
					}
				}
			}
			if (h->size == 8)
				rv_v_set_word(e, rv_v_m1_half_config(elem), 0);
			else
				rv_v_config(e, elem);
			vec_deopt(e, vc, h, i, 0);
			rv_put(e, rv_vseg(!h->load, h->count, elem, h->rd, R_A0));
			if (h->load) {
				if (h->size == 8) {
					for (unsigned k = 0; k < h->count; ++k) {
						unsigned q = h->rd + k;
						if (rv_v_can_skip_zero_hi(e, q, i))
							continue;
						rv_v_config(e, 8);
						rv_v_op(e, 16, MVV, R_T0, q, 0);
						rv_v_op(e, 23, VI, q, 0, 0);
						rv_v_op(e, 16, MVX, q, 0, R_T0);
					}
				}
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = h->rd + k;
					e->q_dirty |= rv_v_bit(q);
					e->q_loaded |= rv_v_bit(q);
					e->f_loaded &= ~rv_v_bit(q);
					e->f_dirty &= ~rv_v_bit(q);
				}
			}
		}
	} else if (h->size < 16) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		if (strict_inline_sub16) {
			if (h->load) {
				rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)h->size - 1));
				uint32_t unaligned = rv_edge(e, rv_b(1, R_T0, 0, 0));
				for (unsigned k = 0; k < h->count; ++k)
					rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
									(int)(k * h->size)));
				uint32_t done = rv_edge(e, rv_j(0, 0));
				rv_bind(e, unaligned, rv_offset(e));
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					int voff = rv_v_vec_offset(q);
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff));
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
					for (unsigned b = 0; b < h->size; ++b) {
						rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A0, (int)(k * h->size + b)));
						rv_put(e, rv_s(RV_STORE, 0, rv_ctx(e), R_T0, voff + (int)b));
					}
				}
				uint32_t stored = rv_edge(e, rv_j(0, 0));
				rv_bind(e, done, rv_offset(e));
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					int voff = rv_v_vec_offset(q);
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), load_tmps[k], voff));
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
				}
				rv_bind(e, stored, rv_offset(e));
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					e->q_loaded &= ~rv_v_bit(q);
					e->q_dirty &= ~rv_v_bit(q);
					e->f_loaded &= ~rv_v_bit(q);
					e->f_dirty &= ~rv_v_bit(q);
				}
			} else {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
				}
				rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)h->size - 1));
				uint32_t unaligned = rv_edge(e, rv_b(1, R_T0, 0, 0));
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), rv_v_vec_offset(q)));
					rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
				}
				uint32_t done = rv_edge(e, rv_j(0, 0));
				rv_bind(e, unaligned, rv_offset(e));
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					int voff = rv_v_vec_offset(q);
					for (unsigned b = 0; b < h->size; ++b) {
						rv_put(e, rv_i(RV_LOAD, R_T0, 4, rv_ctx(e), voff + (int)b));
						rv_put(e, rv_s(RV_STORE, 0, R_A0, R_T0, (int)(k * h->size + b)));
					}
				}
				rv_bind(e, done, rv_offset(e));
			}
		} else if (h->load) {
			if (!load_cached(e, vc, h, i, R_A0, 0)) {
				for (unsigned k = 0; k < h->count; ++k) {
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
									(int)(k * h->size)));
				}
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					if (rv_has(e, C64_RVV) && (e->rvv_vec_regs & rv_v_bit(q))) {
						rv_v_config(e, 8);
						rv_v_op(e, 23, VI, q, 0, 0);
						rv_v_op(e, 16, MVX, q, 0, load_tmps[k]);
						e->q_loaded |= rv_v_bit(q);
						e->q_dirty |= rv_v_bit(q);
					} else {
						int voff = rv_v_vec_offset(q);
						rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), load_tmps[k], voff));
						rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
						e->q_loaded &= ~rv_v_bit(q);
						e->q_dirty &= ~rv_v_bit(q);
					}
					e->f_loaded &= ~rv_v_bit(q);
					e->f_dirty &= ~rv_v_bit(q);
				}
			}
		} else {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				bool cached_f = e->f_reg[q] && (h->size == 4 || h->size == 8) &&
								(e->f_loaded & rv_v_bit(q)) &&
								(bool)(e->f_double & rv_v_bit(q)) == (h->size == 8);
				if (cached_f) {
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_s(RV_FSTORE, h->size == 8 ? 3u : 2u, R_A0, e->f_reg[q],
									(int)(k * h->size)));
				} else if (rv_has(e, C64_RVV) && (e->q_loaded & rv_v_bit(q)) &&
							!(e->f_dirty & rv_v_bit(q))) {
					rv_v_config(e, 8);
					rv_v_op(e, 16, MVV, R_T0, q, 0);
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
				} else {
					int voff = rv_v_vec_offset(q);
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
					rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), voff));
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_s(RV_STORE, w, R_A0, R_T0, (int)(k * h->size)));
				}
			}
		}
	} else if (!rv_has(e, C64_RVV)) {
		rv_v_scalar_q_mem_emit(e, h, vc, i, q_addr);
	} else {
		rv_v_config(e, q_elem);
		for (unsigned k = 0; k < h->count; ++k) {
			unsigned q = c64_transfer_register(h, k);
			if (!h->load) {
				if (e->f_dirty & rv_v_bit(q)) {
					rv_v_flush_scalar_one(e, q);
					e->q_loaded &= ~rv_v_bit(q);
				}
				rv_v_load(e, q);
			}
			if (k)
				rv_addi(e, q_addr, q_addr, 16);
			vec_deopt(e, vc, h, i, k);
			unsigned dst = (k < 2u && load_tmp[k] < 32u) ? load_tmp[k] : q;
			rv_put(e, rv_vmem(!h->load, q_elem, dst, q_addr));
		}
		if (h->load) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				if (k < 2u && load_tmp[k] < 32u)
					rv_v_op(e, 23, VV, q, 0, load_tmp[k]);
				e->q_dirty |= rv_v_bit(q);
				e->q_loaded |= rv_v_bit(q);
				e->f_loaded &= ~rv_v_bit(q);
				e->f_dirty &= ~rv_v_bit(q);
			}
		}
	}
	if (!fast_guard || (vc && vc->has_hi_tlb))
		rv_v_bcast_clear(e);
	if (direct && !h->load) {
		if (!((rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact)) {
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, generations)));
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
			rv_alu(e, R_A0, 0, R_A0, R_A3, 0);
			rv_put(e, rv_s(RV_STORE, 3, R_A0, R_T4, 0));
		}
		if (!e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
	}
	if (writeback(h))
		rv_v_write_gpr(e, h->rn, R_A2);
	if (direct)
		rv_count(e, h->load ? offsetof(c64_native_frame, direct_loads)
							: offsetof(c64_native_frame, direct_stores));
}
