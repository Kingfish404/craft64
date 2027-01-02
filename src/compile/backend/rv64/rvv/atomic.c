#include "compile/backend/rv64/rvv/internal.h"

static void atomic_deopt(rv_emitter *e, struct rv_vec_cold *vc, c64_access access,
						unsigned size, unsigned i) {
	if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	uint32_t idx = e->art->deopt_count++;
	++e->faults;
	e->art->deopts[idx] = (c64_deopt){.offset = rv_offset(e),
										.instruction = i,
										.element = 0,
										.access = access,
										.size = (uint8_t)size,
										.reason = C64_DEOPT_MEMORY,
										.frontier = C64_BEFORE_INSTRUCTION,
										.resume = C64_RESUME_GUEST_FAULT};
	vc->deopt[vc->deopt_count++] = idx;
}

static void atomic_clear_monitor(rv_emitter *e) {
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
	rv_put(e, rv_s(RV_STORE, 2, R_T0, 0, offsetof(c64_reservation, size)));
	rv_put(e, rv_s(RV_STORE, 3, R_T0, 0, offsetof(c64_reservation, epoch)));
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, offsetof(c64_guest_context, exclusive_address)));
}

static void atomic_stamp_write(rv_emitter *e, bool skip_gen) {
	atomic_clear_monitor(e);
	if (!skip_gen) {
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, generations)));
		rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
		rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
		rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
		rv_put(e, rv_s(RV_STORE, 3, R_T0, R_T4, 0));
	}
	if (!e->defer_mutation)
		rv_addi(e, R_T4, R_T4, 1);
}

static bool adcs_flags_dead(const rv_emitter *e, unsigned origin) {
	if (!e->chain)
		return false;
	const c64_ir *u = e->unit;
	uint32_t scanned = origin + 1;
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *q = &u->ops[j];
		if (q->origin <= origin)
			continue;
		while (scanned < q->origin) {
			if (u->origins[scanned].opcode == C64_OP_SIMD) {
				c64_helper sh;
				if (!rv_origin_classify(e, scanned, &sh) || sh.count ||
					sh.id == C64_H_ISB || rv_atomic_form(&sh, e->art->key.flags) ||
					(sh.effects.read_state & (C64_H_NZCV | C64_H_FPCR | C64_H_MEM)) ||
					(sh.effects.write_state & C64_H_MEM))
					return false;
				if (sh.effects.write_state & C64_H_NZCV)
					return true;
			}
			++scanned;
		}
		if (q->tag == C64_IR_FLAGS || q->tag == C64_IR_LOGIC_FLAGS)
			return true;
		if (q->tag == C64_IR_COND_FLAGS || q->tag == C64_IR_SELECT ||
			q->tag == C64_IR_SIDE_EXIT || q->tag == C64_IR_LOAD || q->tag == C64_IR_STORE)
			return false;
	}
	while (scanned < u->instructions) {
		if (u->origins[scanned].opcode == C64_OP_SIMD) {
			c64_helper sh;
			if (!rv_origin_classify(e, scanned, &sh) || sh.count ||
				sh.id == C64_H_ISB || rv_atomic_form(&sh, e->art->key.flags) ||
				(sh.effects.read_state & (C64_H_NZCV | C64_H_FPCR | C64_H_MEM)) ||
				(sh.effects.write_state & C64_H_MEM))
				return false;
			if (sh.effects.write_state & C64_H_NZCV)
				return true;
		}
		++scanned;
	}
	return false;
}

static bool atomic_emit_sys_barrier(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (h->id == C64_H_HINT || h->id == C64_H_PRFUM || h->id == C64_H_PRFM_REG)
		return true;
	if (h->id == C64_H_ADC || h->id == C64_H_ADCS || h->id == C64_H_SBC || h->id == C64_H_SBCS) {
		bool wide = (h->word >> 31) != 0;
		bool sub = h->id == C64_H_SBC || h->id == C64_H_SBCS;
		bool set = (h->id == C64_H_ADCS || h->id == C64_H_SBCS) && !adcs_flags_dead(e, i);
		if (e->simd_flag[i] > 0) {
			rv_compare_predicate(e, &e->unit->ops[e->simd_flag[i] - 1], C64_CS);
		} else {
			if (e->incoming_compare && !e->chain)
				rv_vector_flush(e);
			rv_predicate(e, C64_CS);
		}
		if (!set) {
			unsigned cin = rv_bool(e);
			if (cin == R_A0) {
				rv_move(e, R_A2, cin);
				cin = R_A2;
			}
			unsigned a = rv_v_gpr(e, h->rn, R_T0, false);
			unsigned b = rv_v_gpr(e, h->rm, R_T1, false);
			if (sub) {
				rv_put(e, rv_i(RV_IMM, R_T1, 4, b, -1));
				b = R_T1;
			}
			unsigned dst = (h->rd < 31 && e->art->host[h->rd]) ? e->art->host[h->rd] : R_A3;
			if (wide) {
				rv_alu(e, R_A0, 0, a, b, 0);
				rv_alu(e, dst, 0, R_A0, cin, 0);
			} else {
				rv_put(e, rv_r(RV_OPW, R_A0, 0, a, b, 0));
				rv_put(e, rv_r(RV_OPW, R_A0, 0, R_A0, cin, 0));
				rv_extend(e, dst, R_A0, 32, false);
			}
			if (h->rd < 31 && !e->art->host[h->rd])
				rv_v_write_gpr(e, h->rd, dst);
			return true;
		}
		rv_move(e, R_A2, rv_bool(e));
		unsigned a = rv_v_gpr(e, h->rn, R_T0, false);
		rv_move(e, R_T0, a);
		unsigned b = rv_v_gpr(e, h->rm, R_T1, false);
		rv_move(e, R_T1, b);
		if (sub)
			rv_put(e, rv_i(RV_IMM, R_T1, 4, R_T1, -1));
		if (!wide) {
			rv_extend(e, R_T0, R_T0, 32, false);
			rv_extend(e, R_T1, R_T1, 32, false);
		}
		rv_alu(e, R_A0, 0, R_T0, R_T1, 0); /* ab = a + b */
		rv_alu(e, R_A1, 0, R_A0, R_A2, 0); /* sum = ab + cin */
		if (wide)
			rv_move(e, R_A3, R_A1);
		else
			rv_extend(e, R_A3, R_A1, 32, false);
		unsigned top = wide ? 63u : 31u;
		if (wide) {
			rv_alu(e, R_T2, 3, R_A0, R_T0, 0); /* ab < a */
			rv_alu(e, R_A2, 3, R_A1, R_A0, 0); /* sum < ab */
			rv_alu(e, R_T2, 6, R_T2, R_A2, 0); /* carry */
		} else {
			rv_shift_i(e, R_T2, R_A1, 32, C64_SHIFT_LSR);
		}
		rv_alu(e, R_A0, 4, R_T0, R_T1, 0); /* a ^ b */
		rv_put(e, rv_i(RV_IMM, R_A0, 4, R_A0, -1)); /* ~(a ^ b) */
		rv_alu(e, R_T0, 4, R_T0, R_A3, 0); /* a ^ res */
		rv_alu(e, R_A0, 7, R_A0, R_T0, 0);
		rv_shift_i(e, R_A0, R_A0, top, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_IMM, R_A0, 7, R_A0, 1));
		rv_shift_i(e, R_A0, R_A0, 28, C64_SHIFT_LSL); /* V */
		rv_shift_i(e, R_T2, R_T2, 29, C64_SHIFT_LSL); /* C */
		rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
		rv_shift_i(e, R_T0, R_A3, top, C64_SHIFT_LSR);
		rv_shift_i(e, R_T0, R_T0, 31, C64_SHIFT_LSL); /* N */
		rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
		rv_put(e, rv_i(RV_IMM, R_T0, 3, R_A3, 1)); /* Z */
		rv_shift_i(e, R_T0, R_T0, 30, C64_SHIFT_LSL);
		rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
		rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
		e->incoming_compare = false;
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A3);
		return true;
	}
	if (h->id == C64_H_READ_TLS || h->id == C64_H_READ_TPIDRRO) {
		int off = h->id == C64_H_READ_TLS ? (int)offsetof(c64_guest_context, tpidr_el0)
											: (int)offsetof(c64_guest_context, tpidrro_el0);
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), off));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	if (h->id == C64_H_WRITE_TLS) {
		unsigned val = rv_v_gpr(e, h->rd, R_A0, false);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), val, offsetof(c64_guest_context, tpidr_el0)));
		return true;
	}
	if (h->id == C64_H_READ_DCZID) {
		static_assert(offsetof(c64_exec_state, zva_bytes) < 2048);
		struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
		if (!vc)
			return true;
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_exec_state, zva_bytes)));
		rv_addi(e, R_T1, 0, 64);
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
		rv_addi(e, R_A0, 0, 4);
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	if (h->id == C64_H_READ_NZCV) {
		rv_put(e, rv_i(RV_LOAD, R_A0, 6, rv_ctx(e), offsetof(c64_guest_context, nzcv)));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	if (h->id == C64_H_WRITE_NZCV) {
		unsigned val = rv_v_gpr(e, h->rd, R_A0, false);
		rv_li(e, R_T1, UINT64_C(0xf0000000));
		rv_alu(e, R_A0, 7, val, R_T1, 0);
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
		rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
		e->incoming_compare = false;
		return true;
	}
	if (rv_crypto_form(h->id)) {
		if (rv_v_crypto_emit(e, h, i))
			return true;
		static_assert(offsetof(c64_jit_hot, crypto) < 2048);
		rv_vector_flush(e);
		rv_call_preserve(e, false);
		rv_move(e, R_A0, R_FRAME);
		rv_li(e, R_A1, h->word);
		rv_li(e, R_A2, h->id);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_jit_hot, crypto)));
		rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
		rv_call_preserve(e, true);
		return true;
	}
	if (h->id == C64_H_READ_CNTVCT) {
		static_assert(offsetof(c64_jit_hot, cntvct) < 2048);
		rv_vector_flush(e);
		rv_call_preserve(e, false);
		rv_move(e, R_A0, R_FRAME);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_jit_hot, cntvct)));
		rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
		rv_call_preserve(e, true);
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		return true;
	}
	if (h->id == C64_H_DMB || h->id == C64_H_DSB) {
		rv_put(e, rv_fence(0xf, 0xf));
		return true;
	}
	if (h->id == C64_H_ISB) {
		static_assert(offsetof(c64_vm_hot, code_epoch) < 2048 && offsetof(c64_jit_hot, code_epoch) < 2048);
		rv_put(e, rv_fence(0xf, 0xf));
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return true;
		}
		rv_vector_flush(e);
		struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = i, .sync_exit = true};
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		uint32_t no_jit = rv_edge(e, rv_b(0, R_T1, 0, 0));
		rv_addi(e, R_T0, 0, -1);
		rv_put(e, rv_s(RV_STORE, 3, R_T1, R_T0, offsetof(c64_jit_hot, last_ivau_page)));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, vm)));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_vm_hot, code_epoch)));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T1, offsetof(c64_jit_hot, code_epoch)));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
		rv_bind(e, no_jit, rv_offset(e));
		return true;
	}
	if (h->id == C64_H_CLREX) {
		atomic_clear_monitor(e);
		return true;
	}
	return false;
}

static void atomic_emit_mem(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (e->vec_cold_count == C64_BLOCK_INSNS) {
		e->status = C64_ERR_CAPACITY;
		return;
	}
	rv_vector_flush(e);
	struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
	*vc = (struct rv_vec_cold){.origin = i};
	bool is_cache = h->id == C64_H_CVAU || h->id == C64_H_CVAC ||
					h->id == C64_H_CIVAC || h->id == C64_H_IVAU;
	bool is_zva = h->id == C64_H_ZVA;
	bool is_write = !is_cache && h->id != C64_H_LDAR && h->id != C64_H_LDAPR &&
					h->id != C64_H_LDAPUR && h->id != C64_H_LDXR &&
					h->id != C64_H_LDAXR && h->id != C64_H_LDR_LITERAL &&
					h->id != C64_H_VLDR_LITERAL;
	bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
	unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;

	/* Load base address into R_A1. */
	if (h->id == C64_H_LDR_LITERAL || h->id == C64_H_VLDR_LITERAL) {
		uint64_t lit_addr = e->unit->origins[i].pc.value + h->offset;
		if (lit_addr >= rv_aperture(e) && !e->art->key.exact) {
			/* High-VA literal pool load (e.g. FEX/V8 JIT code above 64 GiB): use
				memory_slow (which hits hi_tlb inline) instead of deopting. */
			if (h->id == C64_H_VLDR_LITERAL) {
				unsigned lo_sz = h->size == 4 ? 4u : 8u;
				rv_li(e, R_A0, lit_addr);
				rv_li(e, R_A3, lo_sz | (UINT64_C(1) << 8));
				rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, memory_slow)));
				rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, 0));
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
				rv_move(e, R_T1, R_A0);
				if (h->size == 16) {
					rv_li(e, R_A0, lit_addr + 8u);
					rv_li(e, R_A3, 8u | (UINT64_C(1) << 8));
					rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, memory_slow)));
					rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, 0));
					vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
					rv_move(e, R_T2, R_A0);
				} else {
					rv_addi(e, R_T2, 0, 0);
				}
				int voff = rv_v_vec_offset(h->rd);
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff));
				rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T2, voff + 8));
				rv_count(e, offsetof(c64_native_frame, direct_loads));
				return;
			}
			rv_li(e, R_A0, lit_addr);
			rv_li(e, R_A3, h->size | (UINT64_C(1) << 8));
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, memory_slow)));
			rv_put(e, rv_i(RV_JALR, R_T0, 0, R_T0, 0));
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_A4, 0, 0));
			if (h->size == 4 && (h->word >> 31))
				rv_extend(e, R_A0, R_A0, 32, true);
			if (h->rd < 31)
				rv_v_write_gpr(e, h->rd, R_A0);
			rv_count(e, offsetof(c64_native_frame, direct_loads));
			return;
		}
		rv_li(e, R_A1, lit_addr);
	} else if (is_cache || is_zva) {
		unsigned base = rv_v_gpr(e, h->rd, R_A1, false);
		rv_move(e, R_A1, base);
		if (is_zva) {
			static_assert(offsetof(c64_exec_state, zva_bytes) < 2048);
			rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_exec_state, zva_bytes)));
			rv_addi(e, R_T1, 0, 64);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
			rv_put(e, rv_i(RV_IMM, R_A1, 7, R_A1, -64));
		}
	} else {
		unsigned base = rv_v_gpr(e, h->rn, R_A1, true);
		rv_move(e, R_A1, base);
		if ((h->id == C64_H_LDAPUR || h->id == C64_H_STLUR) && h->offset)
			rv_addi(e, R_A1, R_A1, (int)h->offset);
	}

	if (h->id == C64_H_STXR || h->id == C64_H_STLXR) {
		/* AArch64 EL0 TBI0: clear bits [63:56] when bit 55 == 0 before matching
			the untagged exclusive_address (mirrors c64_vm_untag). */
		rv_shift_i(e, R_T1, R_A1, 8, C64_SHIFT_LSL);
		uint32_t keep_tag = rv_edge(e, rv_b(4, R_T1, 0, 0)); /* bltz */
		rv_shift_i(e, R_A1, R_T1, 8, C64_SHIFT_LSR);
		rv_bind(e, keep_tag, rv_offset(e));
		/* AArch64 STXR/STLXR checks the exclusive monitor before probing memory:
			a mismatch clears the monitor and returns status=1 without faulting. */
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
		rv_put(e, rv_i(RV_LOAD, R_T1, 6, R_T0, offsetof(c64_reservation, size)));
		rv_li(e, R_T2, h->size);
		uint32_t m_size = rv_edge(e, rv_b(1, R_T1, R_T2, 0));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), offsetof(c64_guest_context, exclusive_address)));
		uint32_t m_addr = rv_edge(e, rv_b(1, R_T1, R_A1, 0));
		uint32_t m_epoch = UINT32_MAX;
		if (!skip_gen) {
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, epoch)));
			rv_addi(e, R_T2, R_T4, -1);
			m_epoch = rv_edge(e, rv_b(1, R_T1, R_T2, 0));
		}

		/* Monitor matches. Validate Direct-VA bounds/alignment before mutating monitor
			so any C64_GUARD_EXIT / SIGSEGV fallback sees the intact monitor. */
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_A1, (int)h->size - 1));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
		if (!skip_gen)
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));

		rv_shift_i(e, R_T1, R_A1, rv_aperture_bits(e), C64_SHIFT_LSR);
		if (!e->art->key.exact) {
			vc->hi_tlb_br = rv_edge(e, rv_b(1, R_T1, 0, 0));
			vc->has_hi_tlb = true;
			vc->hi_tlb_write = true;
			vc->hi_tlb_keep_t0 = true;
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A2, 0, R_A1, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
				}
			} else
				rv_move(e, R_A2, R_A1);
			vc->hi_tlb_resume = rv_offset(e);
		} else {
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T1, 0, 0));
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A2, 0, R_A1, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
				}
			} else
				rv_move(e, R_A2, R_A1);
		}

		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T0, offsetof(c64_reservation, value)));
		if (w == 2)
			rv_extend(e, R_T1, R_T1, 32, true);

		unsigned des = rv_v_gpr(e, h->rd, R_T2, false);
		bool st_rl = h->id == C64_H_STLXR;
		uint32_t m_val;
		if (h->size < 4) {
			rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A2, 3));
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
			rv_put(e, rv_i(RV_IMM, R_A2, 7, R_A2, -4));
			rv_li(e, R_T0, h->size == 1 ? 0xffu : 0xffffu);
			rv_alu(e, R_T2, 7, des, R_T0, 0);
			rv_alu(e, R_T2, 1, R_T2, R_A3, 0);
			rv_alu(e, R_T0, 1, R_T0, R_A3, 0);
			rv_alu(e, R_T1, 1, R_T1, R_A3, 0);
			uint32_t retry = rv_offset(e);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A0, 2, R_A2, 0, 2, false, false)); /* lr.w */
			rv_alu(e, R_A3, 7, R_A0, R_T0, 0);
			m_val = rv_edge(e, rv_b(1, R_A3, R_T1, 0));
			rv_alu(e, R_A0, 4, R_A0, R_A3, 0);
			rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A3, 2, R_A2, R_A0, 3, st_rl, st_rl)); /* sc.w[.aqrl] */
			rv_bind(e, rv_edge(e, rv_b(1, R_A3, 0, 0)), retry);
		} else {
			uint32_t retry = rv_offset(e);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A0, w, R_A2, 0, 2, false, false)); /* lr.w/d */
			m_val = rv_edge(e, rv_b(1, R_A0, R_T1, 0));
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_T0, w, R_A2, des, 3, st_rl, st_rl)); /* sc.w/d[.aqrl] */
			rv_bind(e, rv_edge(e, rv_b(1, R_T0, 0, 0)), retry);
		}

		/* Store succeeded: clear monitor, stamp write, return status=0. */
		atomic_stamp_write(e, skip_gen);
		if (h->rm < 31)
			rv_v_write_gpr(e, h->rm, 0);
		uint32_t done = rv_edge(e, rv_j(0, 0));

		/* Monitor mismatch or intervening write: clear monitor, return status=1. */
		uint32_t fail_off = rv_offset(e);
		rv_bind(e, m_size, fail_off);
		rv_bind(e, m_addr, fail_off);
		if (m_epoch != UINT32_MAX)
			rv_bind(e, m_epoch, fail_off);
		rv_bind(e, m_val, fail_off);
		atomic_clear_monitor(e);
		if (h->rm < 31) {
			rv_addi(e, R_T0, 0, 1);
			rv_v_write_gpr(e, h->rm, R_T0);
		}
		rv_bind(e, done, rv_offset(e));
		rv_count(e, offsetof(c64_native_frame, direct_stores));
		return;
	}

	/* Validate natural alignment; unaligned accesses defer to the interpreter
		helper so FEAT_LSE2 (desktop) and strict Alignment-fault modes match exactly. */
	unsigned align_sz = is_zva ? 1u : (h->id == C64_H_VLDR_LITERAL && h->size == 16) ? 8u : h->size;
	if (align_sz > 1) {
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A1, (int)align_sz - 1));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (is_write && !skip_gen)
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));

	/* Compute host pointer in R_A2 (with out-of-line hi_tlb fallback for high-VA). */
	bool ptr_checked = !e->art->key.exact && !rv_has(e, C64_BIASED) && rv_has(e, C64_GUARD) &&
						h->id != C64_H_LDR_LITERAL && h->id != C64_H_VLDR_LITERAL && !is_cache &&
						!is_zva &&
						!((h->id == C64_H_LDAPUR || h->id == C64_H_STLUR) && h->offset) &&
						(e->checked_gpr & (UINT32_C(1) << h->rn));
	if (ptr_checked) {
		rv_move(e, R_A2, R_A1);
	} else {
		rv_shift_i(e, R_T0, R_A1, rv_aperture_bits(e), C64_SHIFT_LSR);
		if (!e->art->key.exact) {
			vc->hi_tlb_br = rv_edge(e, rv_b(1, R_T0, 0, 0));
			vc->has_hi_tlb = true;
			vc->hi_tlb_write = is_write;
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A2, 0, R_A1, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
				}
			} else
				rv_move(e, R_A2, R_A1);
			vc->hi_tlb_resume = rv_offset(e);
		} else {
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			if (rv_has(e, C64_BIASED)) {
				if (e->bias_reg) {
					rv_alu(e, R_A2, 0, R_A1, e->bias_reg, 0);
				} else {
					rv_put(e, rv_i(RV_LOAD, R_A2, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(e, R_A2, 0, R_A1, R_A2, 0);
				}
			} else
				rv_move(e, R_A2, R_A1);
		}
	}

	switch (h->id) {
	case C64_H_ZVA:
		atomic_deopt(e, vc, C64_ACCESS_WRITE, 8, i);
		for (int off = 0; off < 64; off += 8)
			rv_put(e, rv_s(RV_STORE, 3, R_A2, 0, off));
		atomic_stamp_write(e, skip_gen);
		rv_count(e, offsetof(c64_native_frame, direct_stores));
		return;
	case C64_H_CVAU:
	case C64_H_CVAC:
	case C64_H_CIVAC:
		atomic_deopt(e, vc, C64_ACCESS_READ, 1, i);
		rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A2, 0)); /* lbu probe */
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), offsetof(c64_guest_context, invalidation_epoch)));
		rv_addi(e, R_T0, R_T0, 1);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, offsetof(c64_guest_context, invalidation_epoch)));
		return;
	case C64_H_IVAU: {
		static_assert(offsetof(c64_jit_hot, last_ivau_page) < 2048 &&
					offsetof(c64_jit_hot, ic_ivau) < 2048);
		atomic_deopt(e, vc, C64_ACCESS_READ, 1, i);
		rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_A2, 0)); /* lbu probe */
		rv_shift_i(e, R_T0, R_A1, 12, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_T1, offsetof(c64_jit_hot, last_ivau_page)));
		uint32_t same = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
		rv_move(e, R_T2, R_A1);
		rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double, false, false);
		rv_call_preserve(e, false);
		rv_move(e, R_A0, R_FRAME);
		rv_move(e, R_A1, R_T2);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, jit)));
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_T0, offsetof(c64_jit_hot, ic_ivau)));
		rv_put(e, rv_i(RV_JALR, R_RA, 0, R_T0, 0));
		rv_call_preserve(e, true);
		rv_vector_cold_reload(e, e->q_loaded, (uint8_t)e->q_size, e->vset_word, e->vxrm_mode,
								false);
		rv_vector_cold_f_reload(e);
		rv_bind(e, same, rv_offset(e));
		return;
	}
	case C64_H_LDR_LITERAL: {
		bool sign = (h->word >> 31) != 0;
		unsigned f3 = h->size == 8 ? 3u : (sign ? 2u : 6u);
		atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
		rv_put(e, rv_i(RV_LOAD, R_A0, f3, R_A2, 0));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		rv_count(e, offsetof(c64_native_frame, direct_loads));
		return;
	}
	case C64_H_VLDR_LITERAL: {
		int voff = rv_v_vec_offset(h->rd);
		if (h->size == 16) {
			atomic_deopt(e, vc, C64_ACCESS_READ, 8, i);
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_A2, 0));
			atomic_deopt(e, vc, C64_ACCESS_READ, 8, i);
			rv_put(e, rv_i(RV_LOAD, R_T1, 3, R_A2, 8));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T1, voff + 8));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded &= ~rv_v_bit(h->rd);
			e->f_dirty &= ~rv_v_bit(h->rd);
		} else if (e->f_reg[h->rd]) {
			unsigned fr = e->f_reg[h->rd];
			atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
			rv_put(e, rv_i(RV_FLOAD, fr, h->size == 8 ? 3u : 2u, R_A2, 0));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded |= rv_v_bit(h->rd);
			e->f_dirty |= rv_v_bit(h->rd);
			if (h->size == 8)
				e->f_double |= rv_v_bit(h->rd);
			else
				e->f_double &= ~rv_v_bit(h->rd);
			rv_f_mark_used(e, fr);
		} else {
			atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
			rv_put(e, rv_i(RV_LOAD, R_T0, h->size == 8 ? 3u : 6u, R_A2, 0));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_T0, voff));
			rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
			e->q_loaded &= ~rv_v_bit(h->rd);
			e->q_dirty &= ~rv_v_bit(h->rd);
			e->f_loaded &= ~rv_v_bit(h->rd);
			e->f_dirty &= ~rv_v_bit(h->rd);
		}
		rv_count(e, offsetof(c64_native_frame, direct_loads));
		return;
	}
	case C64_H_LDXR:
	case C64_H_LDAXR:
		atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
		rv_put(e, rv_i(RV_LOAD, R_A0, w == 3 ? 3u : (4u + w), R_A2, 0));
		if (h->id == C64_H_LDAXR)
			rv_put(e, rv_fence(0x2, 0x3)); /* fence r, rw */
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, reservation)));
		rv_addi(e, R_T1, R_T4, -1);
		rv_put(e, rv_s(RV_STORE, 3, R_T0, R_T1, offsetof(c64_reservation, epoch)));
		rv_addi(e, R_T1, 0, (int)h->size);
		rv_put(e, rv_s(RV_STORE, 2, R_T0, R_T1, offsetof(c64_reservation, size)));
		rv_put(e, rv_s(RV_STORE, 3, R_T0, R_A0, offsetof(c64_reservation, value)));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, offsetof(c64_guest_context, exclusive_address)));
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		rv_count(e, offsetof(c64_native_frame, direct_loads));
		return;
	case C64_H_LDAR:
	case C64_H_LDAPR:
	case C64_H_LDAPUR:
		atomic_deopt(e, vc, C64_ACCESS_READ, h->size, i);
		rv_put(e, rv_i(RV_LOAD, R_A0, w == 3 ? 3u : (4u + w), R_A2, 0));
		rv_put(e, rv_fence(0x2, 0x3)); /* fence r, rw */
		if (h->rd < 31)
			rv_v_write_gpr(e, h->rd, R_A0);
		rv_count(e, offsetof(c64_native_frame, direct_loads));
		return;
	case C64_H_STLR:
	case C64_H_STLUR: {
		unsigned val = rv_v_gpr(e, h->rd, R_T0, false);
		if (w >= 2) {
			/* Aligned 32/64-bit STLR: single RCsc amoswap.aqrl avoids two fences. */
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(0, w, R_A2, val, 1u, true, true));
		} else {
			rv_put(e, rv_fence(0x3, 0x1)); /* fence rw, w */
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_s(RV_STORE, w, R_A2, val, 0));
			rv_put(e, rv_fence(0x3, 0x3)); /* fence rw, rw (RCsc) */
		}
		atomic_stamp_write(e, skip_gen);
		rv_count(e, offsetof(c64_native_frame, direct_stores));
		return;
	}
	case C64_H_LDADD:
	case C64_H_LDCLR:
	case C64_H_LDEOR:
	case C64_H_LDSET:
	case C64_H_LDSMAX:
	case C64_H_LDSMIN:
	case C64_H_LDUMAX:
	case C64_H_LDUMIN:
	case C64_H_SWP: {
		bool aq = (h->word & (1u << 23)) != 0;
		bool rl = (h->word & (1u << 22)) != 0;
		if (h->size < 4) {
			unsigned val_src = rv_v_gpr(e, h->rm, R_T1, false);
			rv_move(e, R_T1, val_src);
			rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A2, 3));
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
			rv_put(e, rv_i(RV_IMM, R_A2, 7, R_A2, -4));
			rv_li(e, R_T0, h->size == 1 ? 0xffu : 0xffffu);
			rv_alu(e, R_T1, 7, R_T1, R_T0, 0);
			rv_alu(e, R_T1, 1, R_T1, R_A3, 0); /* val_shifted */
			rv_alu(e, R_T0, 1, R_T0, R_A3, 0); /* mask */
			uint32_t retry = rv_offset(e);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A0, 2, R_A2, 0, 2, aq, false)); /* lr.w[.aq] */
			if (h->id == C64_H_SWP) {
				rv_alu(e, R_A4, 7, R_A0, R_T0, 0);
				rv_alu(e, R_T2, 4, R_A0, R_A4, 0);
				rv_alu(e, R_T2, 6, R_T2, R_T1, 0);
			} else if (h->id == C64_H_LDSET) {
				rv_alu(e, R_T2, 6, R_A0, R_T1, 0);
			} else if (h->id == C64_H_LDCLR) {
				rv_alu(e, R_A4, 7, R_A0, R_T1, 0);
				rv_alu(e, R_T2, 4, R_A0, R_A4, 0);
			} else if (h->id == C64_H_LDEOR) {
				rv_alu(e, R_T2, 4, R_A0, R_T1, 0);
			} else {
				/* LDADD: isolate carry out of the target subword lane. */
				rv_alu(e, R_A4, 0, R_A0, R_T1, 0);
				rv_alu(e, R_A4, 7, R_A4, R_T0, 0);
				rv_alu(e, R_T2, 7, R_A0, R_T0, 0);
				rv_alu(e, R_T2, 4, R_A0, R_T2, 0);
				rv_alu(e, R_T2, 6, R_T2, R_A4, 0);
			}
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A4, 2, R_A2, R_T2, 3, rl, rl)); /* sc.w[.aqrl] */
			rv_bind(e, rv_edge(e, rv_b(1, R_A4, 0, 0)), retry);
			rv_alu(e, R_A0, 5, R_A0, R_A3, 0); /* srl a0, a0, shift */
			rv_extend(e, R_A0, R_A0, h->size * 8u, false);
			atomic_stamp_write(e, skip_gen);
			if (h->rd < 31)
				rv_v_write_gpr(e, h->rd, R_A0);
			rv_count(e, offsetof(c64_native_frame, direct_stores));
			return;
		}
		unsigned val = rv_v_gpr(e, h->rm, R_T0, false);
		if (h->id == C64_H_LDCLR) {
			rv_put(e, rv_i(RV_IMM, R_T0, 4, val, -1)); /* not t0, val */
			val = R_T0;
		}
		unsigned amo_op = h->id == C64_H_LDADD  ? 0u
						: h->id == C64_H_SWP    ? 1u
						: h->id == C64_H_LDEOR  ? 4u
						: h->id == C64_H_LDSET  ? 8u
						: h->id == C64_H_LDCLR  ? 12u
						: h->id == C64_H_LDSMIN ? 16u
						: h->id == C64_H_LDSMAX ? 20u
						: h->id == C64_H_LDUMIN ? 24u
												: 28u;
		atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
		rv_put(e, rv_atomic(R_A0, w, R_A2, val, amo_op, aq || rl, rl));
		atomic_stamp_write(e, skip_gen);
		if (h->rd < 31) {
			if (w == 2)
				rv_extend(e, R_A0, R_A0, 32, false);
			rv_v_write_gpr(e, h->rd, R_A0);
		}
		rv_count(e, offsetof(c64_native_frame, direct_stores));
		return;
	}
	case C64_H_CAS: {
		bool aq = (h->word & (1u << 22)) != 0;
		bool rl = (h->word & (1u << 15)) != 0;
		uint32_t mismatch;
		if (h->size < 4) {
			unsigned exp_src = rv_v_gpr(e, h->rm, R_T1, false);
			rv_move(e, R_T1, exp_src);
			unsigned des_src = rv_v_gpr(e, h->rd, R_T2, false);
			rv_move(e, R_T2, des_src);
			rv_put(e, rv_i(RV_IMM, R_A3, 7, R_A2, 3));
			rv_shift_i(e, R_A3, R_A3, 3, C64_SHIFT_LSL);
			rv_put(e, rv_i(RV_IMM, R_A2, 7, R_A2, -4));
			rv_li(e, R_T0, h->size == 1 ? 0xffu : 0xffffu);
			rv_alu(e, R_T1, 7, R_T1, R_T0, 0);
			rv_alu(e, R_T2, 7, R_T2, R_T0, 0);
			rv_alu(e, R_T1, 1, R_T1, R_A3, 0); /* exp_shifted */
			rv_alu(e, R_T2, 1, R_T2, R_A3, 0); /* des_shifted */
			rv_alu(e, R_T0, 1, R_T0, R_A3, 0); /* mask */
			uint32_t retry = rv_offset(e);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A0, 2, R_A2, 0, 2, aq, false)); /* lr.w[.aq] */
			rv_alu(e, R_A4, 7, R_A0, R_T0, 0);
			mismatch = rv_edge(e, rv_b(1, R_A4, R_T1, 0));
			rv_alu(e, R_A4, 4, R_A0, R_A4, 0);
			rv_alu(e, R_A4, 6, R_A4, R_T2, 0);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A4, 2, R_A2, R_A4, 3, rl, rl)); /* sc.w[.aqrl] */
			rv_bind(e, rv_edge(e, rv_b(1, R_A4, 0, 0)), retry);
			rv_alu(e, R_A0, 5, R_A0, R_A3, 0);
			rv_extend(e, R_A0, R_A0, h->size * 8u, false);
		} else {
			unsigned exp = rv_v_gpr(e, h->rm, R_T1, false);
			if (w == 2) {
				rv_extend(e, R_T1, exp, 32, true);
				exp = R_T1;
			}
			unsigned des = rv_v_gpr(e, h->rd, R_T2, false);
			uint32_t retry = rv_offset(e);
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_A0, w, R_A2, 0, 2, aq, false)); /* lr.w/d[.aq] */
			mismatch = rv_edge(e, rv_b(1, R_A0, exp, 0));
			atomic_deopt(e, vc, C64_ACCESS_WRITE, h->size, i);
			rv_put(e, rv_atomic(R_T0, w, R_A2, des, 3, rl, rl)); /* sc.w/d[.aqrl] */
			rv_bind(e, rv_edge(e, rv_b(1, R_T0, 0, 0)), retry);
		}
		atomic_stamp_write(e, skip_gen);
		uint32_t done = rv_edge(e, rv_j(0, 0));
		rv_bind(e, mismatch, rv_offset(e));
		if (h->size < 4) {
			rv_alu(e, R_A0, 5, R_A0, R_A3, 0);
			rv_extend(e, R_A0, R_A0, h->size * 8u, false);
		}
		/* Even when old != expected, AArch64 CAS still requires write permission
			on the target page. For high-VA hits, hi_tlb already verified FAST_WRITE
			above; only low-VA direct-aperture hits probe direct.permissions[]. */
		rv_shift_i(e, R_T0, R_A1, rv_aperture_bits(e), C64_SHIFT_LSR);
		uint32_t hi_verified = rv_edge(e, rv_b(1, R_T0, 0, 0));
		rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_alu(e, R_T0, 0, R_T0, R_A3, 0);
		rv_put(e, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_WRITE | C64_PERM_EXEC));
		rv_li(e, R_T1, C64_PERM_WRITE);
		vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
		rv_bind(e, hi_verified, rv_offset(e));
		atomic_clear_monitor(e);
		rv_bind(e, done, rv_offset(e));
		if (h->rm < 31) {
			if (w == 2)
				rv_extend(e, R_A0, R_A0, 32, false);
			rv_v_write_gpr(e, h->rm, R_A0);
		}
		rv_count(e, offsetof(c64_native_frame, direct_stores));
		return;
	}
	default:
		e->status = C64_ERR_FORMAT;
		return;
	}
}


void rv_v_atomic_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (atomic_emit_sys_barrier(e, h, i))
		return;
	atomic_emit_mem(e, h, i);
}
