#include "compile/backend/rv64/rvv/internal.h"

void rv_v_reset_vtype(rv_emitter *e) {
	e->q_size = 0;
	e->vset_word = 0;
	e->vset_pos = 0;
	e->vxrm_mode = 0;
}

void rv_v_set_vxrm(rv_emitter *e, unsigned mode) {
	uint8_t tag = (uint8_t)(mode + 1u);
	if (e->vxrm_mode == tag)
		return;
	rv_put(e, rv_csr(0, 5, mode, 0x00a));
	e->vxrm_mode = tag;
}

void rv_v_prep_vxsat(rv_emitter *e) {
	if (e->vxsat_pending)
		return;
	rv_put(e, rv_csr(0, 5, 0, 0x009)); /* vxsat = 0 */
	e->vxsat_pending = true;
}

static void emit_flush_vxsat(rv_emitter *e) {
	rv_put(e, rv_csr(R_T0, 1, 0, 0x009)); /* csrrw t0, vxsat, x0 */
	uint32_t ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_li(e, R_T1, 1u << 27);
	rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, ok, rv_offset(e));
}

void rv_v_flush_vxsat(rv_emitter *e) {
	if (!e->vxsat_pending)
		return;
	emit_flush_vxsat(e);
	e->vxsat_pending = false;
}

void rv_v_set_word(rv_emitter *e, uint32_t w, unsigned full_size) {
	if (e->vset_word == w) {
		e->q_size = full_size;
		return;
	}
	/* If the immediately preceding word is a dead vsetivli with no branch target
		or deopt point pinned to it, overwrite it in place. */
	if (!e->art->key.exact && e->vset_pos && e->vset_pos == e->art->word_count &&
		e->status == C64_OK) {
		uint32_t off = (e->vset_pos - 1u) * 4u;
		bool pinned = false;
		for (uint32_t r = 0; r < e->art->reloc_count; ++r) {
			uint32_t t = e->art->relocs[r].target;
			if (t == off || t == off + 4u) {
				pinned = true;
				break;
			}
		}
		if (!pinned && e->art->deopt_count &&
			e->art->deopts[e->art->deopt_count - 1u].offset >= off)
			pinned = true;
		if (!pinned) {
			e->art->words[e->vset_pos - 1u] = w;
			e->vset_word = w;
			e->q_size = full_size;
			return;
		}
	}
	rv_put(e, w);
	e->vset_word = w;
	e->vset_pos = e->status == C64_OK ? e->art->word_count : 0;
	e->q_size = full_size;
}

void rv_v_config(rv_emitter *e, unsigned size) {
	rv_v_set_word(e, rv_vset(size), size);
}
void rv_v_op(rv_emitter *e, unsigned fn, unsigned mode, unsigned d, unsigned n, unsigned m) {
	/* On X100 a scalar FP writer can mask flags raised by a following vector FP
		operation (and vice versa). Serialize at the transition, once per group. */
	if (mode == FVV) {
		if (e->scalar_fp_pending) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
		}
		e->rvv_fp_pending = true;
		e->loop_has_vec_fp = true;
	}
	rv_put(e, rv_vop(fn, mode, d, n, m));
}
void rv_v_context_mem(rv_emitter *e, bool store, unsigned q) {
	rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
	rv_put(e, rv_vmem(store, e->q_size, q, R_T0));
}
void rv_v_flush_scalar_one(rv_emitter *e, unsigned q) {
	if (e->f_reg[q] && (e->f_dirty & rv_v_bit(q))) {
		int off = rv_v_vec_offset(q);
		bool dbl = (e->f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), e->f_reg[q], off));
		if (!dbl)
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
		e->f_dirty &= ~rv_v_bit(q);
	}
}
void rv_v_flush_fflags_nx(rv_emitter *e) {
	if (!e->fflags_pending) {
		if (e->scalar_fp_pending) {
			rv_put(e, rv_csr(0, 2, 0, 1));
			e->scalar_fp_pending = false;
			e->rvv_fp_pending = false;
		}
		return;
	}
	rv_put(e, rv_csr(R_T0, 2, 0, 1)); /* frflags t0 */
	uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
	rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
	rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
	rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16)); /* FPSR.IXC */
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
	rv_bind(e, exact, rv_offset(e));
	e->fflags_pending = false;
	e->scalar_fp_pending = false;
	e->rvv_fp_pending = false;
}
void rv_vector_cold_state(rv_emitter *e, uint32_t q_dirty, uint32_t f_dirty, uint32_t f_double,
							bool flush_fflags, bool flush_vxsat) {
	if (q_dirty) {
		rv_put(e, rv_vset(1));
		for (unsigned q = 0; q < 32; ++q)
			if (q_dirty & rv_v_bit(q)) {
				rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
				rv_put(e, rv_vmem(true, 1, q, R_T0));
			}
	}
	while (f_dirty) {
		unsigned q = (unsigned)__builtin_ctz(f_dirty);
		f_dirty &= f_dirty - 1u;
		if (!e->f_reg[q])
			continue;
		int off = rv_v_vec_offset(q);
		bool dbl = (f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_s(RV_FSTORE, dbl ? 3u : 2u, rv_ctx(e), e->f_reg[q], off));
		if (!dbl)
			rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), 0, off + 4));
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, off + 8));
	}
	if (flush_fflags) {
		rv_put(e, rv_csr(R_T0, 2, 0, 1));          /* frflags t0 */
		rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, 1)); /* NX bit only */
		uint32_t exact = rv_edge(e, rv_b(0, R_T0, 0, 0));
		rv_put(e, rv_csr(0, 5, 0, 1)); /* fsflagsi 0 */
		rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpsr)));
		rv_put(e, rv_i(RV_IMM, R_T0, 6, R_T0, 16));
		rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_T0, offsetof(c64_guest_context, fpsr)));
		rv_bind(e, exact, rv_offset(e));
	}
	if (flush_vxsat)
		emit_flush_vxsat(e);
}
void rv_vector_cold_f_reload(rv_emitter *e) {
	uint32_t m = e->f_loaded;
	while (m) {
		unsigned q = (unsigned)__builtin_ctz(m);
		m &= m - 1u;
		if (!e->f_reg[q])
			continue;
		bool dbl = (e->f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_i(RV_FLOAD, e->f_reg[q], dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
	}
}
static void snapshot(rv_emitter *e) {
	if (!e->q_dirty)
		return;
	unsigned sz = e->q_size;
	if (!sz) {
		rv_put(e, rv_vset(1));
		sz = 1;
	}
	for (unsigned q = 0; q < 32; ++q)
		if (e->q_dirty & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(true, sz, q, R_T0));
		}
}
void rv_vector_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask) {
	uint32_t all = mask | ro_mask;
	if (!all)
		return;
	rv_put(e, rv_vset(1));
	for (unsigned q = 0; q < 32; ++q)
		if (all & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(false, 1, q, R_T0));
		}
	e->loop_q_pin = mask;
	e->loop_q_ro = ro_mask;
	e->q_loaded = all;
	e->q_dirty = mask;
	rv_v_reset_vtype(e);
}
void rv_vector_f_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask, uint32_t dbl_mask) {
	uint32_t all = mask | ro_mask;
	if (!all)
		return;
	uint32_t m = all;
	while (m) {
		unsigned q = (unsigned)__builtin_ctz(m);
		m &= m - 1u;
		bool dbl = (dbl_mask & rv_v_bit(q)) != 0;
		rv_put(e, rv_i(RV_FLOAD, e->f_reg[q], dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
		rv_f_mark_used(e, e->f_reg[q]);
	}
	e->loop_f_pin = mask;
	e->loop_f_ro = ro_mask;
	e->loop_f_double = dbl_mask;
	e->f_loaded = all;
	e->f_dirty = mask;
	e->f_double = dbl_mask;
}
void rv_vector_loop_sync(rv_emitter *e) {
	/* Flush non-pinned scalar-FP dirty cache BEFORE reloading pinned RVV vectors so a
		register written via f_reg[] is visible in ctx->v[] before reload_q. */
	uint32_t flush_f = e->f_dirty & ~e->loop_f_pin;
	while (flush_f) {
		unsigned q = (unsigned)__builtin_ctz(flush_f);
		flush_f &= flush_f - 1u;
		rv_v_flush_scalar_one(e, q);
	}
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t flush_q = e->q_dirty & ~e->loop_q_pin;
	uint32_t reload_q = all_pin & ~e->q_loaded;
	if (flush_q || reload_q) {
		if (!e->q_size)
			rv_v_config(e, 1);
		for (unsigned q = 0; q < 32; ++q)
			if (flush_q & rv_v_bit(q))
				rv_v_context_mem(e, true, q);
		for (unsigned q = 0; q < 32; ++q)
			if (reload_q & rv_v_bit(q))
				rv_v_context_mem(e, false, q);
	}
	uint32_t all_f_pin = e->loop_f_pin | e->loop_f_ro;
	uint32_t reload_f = all_f_pin & ~e->f_loaded;
	while (reload_f) {
		unsigned q = (unsigned)__builtin_ctz(reload_f);
		reload_f &= reload_f - 1u;
		bool dbl = (e->loop_f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_i(RV_FLOAD, e->f_reg[q], dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
	}
	if (!e->loop_defers_fflags) {
		rv_v_flush_fflags_nx(e);
	} else if ((e->scalar_fp_pending && e->loop_has_vec_fp) ||
				(e->rvv_fp_pending && e->loop_has_scalar_fp)) {
		/* Only serialize on a deferred-fflags backedge when the loop mixes
			scalar FP and RVV FP; loop exits always flush via frflags. */
		rv_put(e, rv_csr(0, 2, 0, 1));
		e->scalar_fp_pending = false;
		e->rvv_fp_pending = false;
	}
	if (!e->loop_defers_vxsat)
		rv_v_flush_vxsat(e);
	e->q_loaded = all_pin;
	e->q_dirty = e->loop_q_pin;
	rv_v_reset_vtype(e);
	e->f_loaded = all_f_pin;
	e->f_dirty = e->loop_f_pin;
	e->f_double = e->loop_f_double;
}
void rv_vector_cold_store(rv_emitter *e, uint32_t q_dirty) {
	if (!q_dirty)
		return;
	rv_put(e, rv_vset(1));
	for (unsigned q = 0; q < 32; ++q)
		if (q_dirty & rv_v_bit(q)) {
			rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
			rv_put(e, rv_vmem(true, 1, q, R_T0));
		}
}
void rv_vector_cold_reload(rv_emitter *e, uint32_t q_loaded, uint8_t q_size, uint32_t vset_word,
							uint8_t vxrm_mode, bool clear_vxsat) {
	unsigned sz = q_size ? q_size : 1u;
	uint32_t load_vset = rv_vset(sz);
	if (q_loaded) {
		rv_put(e, load_vset);
		for (unsigned q = 0; q < 32; ++q)
			if (q_loaded & rv_v_bit(q)) {
				rv_addi(e, R_T0, rv_ctx(e), rv_v_vec_offset(q));
				rv_put(e, rv_vmem(false, sz, q, R_T0));
			}
		if (vset_word && vset_word != load_vset)
			rv_put(e, vset_word);
	} else if (vset_word) {
		rv_put(e, vset_word);
	} else if (q_size) {
		rv_put(e, load_vset);
	}
	if (vxrm_mode)
		rv_put(e, rv_csr(0, 5, (unsigned)(vxrm_mode - 1u), 0x00a));
	if (clear_vxsat)
		rv_put(e, rv_csr(0, 5, 0, 0x009));
}
void rv_vector_flush(rv_emitter *e) {
	if (e->q_dirty) {
		snapshot(e);
		e->q_dirty = 0;
	}
	uint32_t dirty = e->f_dirty;
	while (dirty) {
		unsigned q = (unsigned)__builtin_ctz(dirty);
		dirty &= dirty - 1u;
		rv_v_flush_scalar_one(e, q);
	}
	rv_v_flush_fflags_nx(e);
	rv_v_flush_vxsat(e);
	e->q_loaded = 0;
	rv_v_reset_vtype(e);
	e->f_loaded = 0;
}
void rv_v_load(rv_emitter *e, unsigned q) {
	if (!(e->q_loaded & rv_v_bit(q))) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, false, q);
		e->q_loaded |= rv_v_bit(q);
	}
}
unsigned rv_v_scratch(rv_emitter *e, uint32_t *reserved) {
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t clean = ~(*reserved | e->q_loaded | e->q_dirty | all_pin);
	uint32_t nonpin = ~(*reserved | all_pin);
	unsigned q = clean  ? (unsigned)__builtin_ctz(clean)
				: nonpin ? (unsigned)__builtin_ctz(nonpin)
						: (unsigned)__builtin_ctz(~*reserved);
	if (e->q_dirty & rv_v_bit(q)) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, true, q);
	}
	e->q_loaded &= ~rv_v_bit(q);
	e->q_dirty &= ~rv_v_bit(q);
	*reserved |= rv_v_bit(q);
	return q;
}
unsigned rv_v_gpr(rv_emitter *e, unsigned guest, unsigned temp, bool sp) {
	if (guest == 31 && !sp)
		return 0;
	if (e->art->host[guest])
		return e->art->host[guest];
	rv_put(e, rv_i(RV_LOAD, temp, 3, rv_ctx(e), (int)guest * 8));
	return temp;
}
void rv_v_write_gpr(rv_emitter *e, unsigned guest, unsigned src) {
	if (e->art->host[guest])
		rv_move(e, e->art->host[guest], src);
	else
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), src, (int)guest * 8));
}
bool rv_v_needs_defer_flag(const rv_emitter *e, unsigned i) {
	return e->fused && (e->edge_flags || e->unit->term.tag == C64_CONDITIONAL) &&
			i > e->unit->ops[e->flag_op].origin;
}
void rv_v_flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive) {
	uint32_t zext = e->deferred_zext;
	uint32_t op_limit = 0;
	while (op_limit < e->unit->count &&
			(inclusive ? e->unit->ops[op_limit].origin <= origin
						: e->unit->ops[op_limit].origin < origin))
		++op_limit;
	for (uint32_t w = 0; w < op_limit; ++w)
		if (e->fault_zext_end[w] > op_limit)
			zext |= UINT32_C(1) << e->unit->ops[w].reg;
	while (zext) {
		unsigned g = (unsigned)__builtin_ctz(zext);
		unsigned r = e->art->host[g];
		rv_extend(e, r, r, 32, false);
		zext &= zext - 1;
	}
}
/* A side exit refunds the suffix, then executes exactly the current guest
	instruction through the canonical helper (including cross-page stores). */
void rv_v_slow(rv_emitter *e, unsigned i) {
	if (e->defer_mutation)
		rv_addi(e, R_T4, R_T4, 1);
	rv_v_flush_deferred_zext(e, i, false);
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
						e->fflags_pending || e->loop_defers_fflags,
						e->vxsat_pending || e->loop_defers_vxsat);
	rv_fault_defer_flags_origin(e, i);
	rv_capsule_transfer(e, false);
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - i));
	rv_li(e, R_A1, e->unit->origins[i].pc.value);
	rv_li(e, R_A2, e->unit->entry.value);
	rv_li(e, R_A0, C64_GUARD_EXIT);
	rv_chain_return(e);
}
static bool writeback(const c64_helper *h) {
	return h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST;
}
static void address(rv_emitter *e, const c64_helper *h) {
	unsigned base = rv_v_gpr(e, h->rn, R_T1, true);
	if (!h->register_post && h->address_mode != C64_ADDR_REGISTER &&
		(int64_t)h->offset >= -2048 && (int64_t)h->offset <= 2047) {
		if (h->address_mode == C64_ADDR_POST) {
			rv_addi(e, R_A2, base, (int)h->offset);
			rv_move(e, R_A1, base);
		} else {
			if (h->offset)
				rv_addi(e, R_A1, base, (int)h->offset);
			else
				rv_move(e, R_A1, base);
			if (writeback(h))
				rv_move(e, R_A2, R_A1);
		}
		return;
	}
	unsigned delta = R_T2;
	if (h->register_post || h->address_mode == C64_ADDR_REGISTER) {
		unsigned index = rv_v_gpr(e, h->rm, R_T2, false);
		unsigned ext = h->word >> 13 & 7;
		if (h->address_mode == C64_ADDR_REGISTER && (ext == C64_UXTW || ext == C64_SXTW))
			rv_extend(e, delta, index, 32, ext == C64_SXTW);
		else
			rv_move(e, delta, index);
		if (h->shift)
			rv_shift_i(e, delta, delta, h->shift, C64_SHIFT_LSL);
	} else
		rv_li(e, delta, h->offset);
	rv_alu(e, R_A2, 0, base, delta, 0);
	rv_move(e, R_A1, h->address_mode == C64_ADDR_POST ? base : R_A2);
}
/* R_A1 holds the guest address, R_A2 the updated base. Guard both endpoints
	before touching any byte or destination register, including paired transfers. */
static void direct_address(rv_emitter *e, const c64_helper *h, unsigned i) {
	uint32_t fail[5];
	unsigned n = 0;
	unsigned total = (unsigned)h->count * h->size;
	rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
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
	rv_put(e, rv_i(RV_IMM, R_T0, 7, R_T0, h->load ? C64_PERM_READ : C64_PERM_WRITE | C64_PERM_EXEC));
	rv_li(e, R_T1, h->load ? C64_PERM_READ : C64_PERM_WRITE);
	uint32_t ok = rv_edge(e, rv_b(0, R_T0, R_T1, 0));
	for (unsigned k = 0; k < n; ++k)
		rv_bind(e, fail[k], rv_offset(e));
	rv_v_slow(e, i);
	rv_bind(e, ok, rv_offset(e));
	if (rv_has(e, C64_BIASED)) {
		rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
	} else
		rv_move(e, R_A0, R_A1);
}
static void checked_address(rv_emitter *e, const c64_helper *h, unsigned i) {
	rv_vector_flush(e);
	address(e, h);
	uint32_t hi_done = UINT32_MAX;
	if (!e->art->key.exact) {
		/* Inline hi_tlb fast path avoids saving 20 registers and calling C on
			high-VA SIMD traffic (e.g. FEX x28 XMM state and V8 high-VA buffers). */
		uint32_t miss[6];
		unsigned nm = 0;
		unsigned total = (unsigned)h->size * h->count;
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
		rv_shift_i(e, R_T2, R_A3, 2, C64_SHIFT_LSL);
		rv_alu(e, R_T1, 4, R_T1, R_T2, 0);
		rv_shift_i(e, R_T2, R_T1, 2, C64_SHIFT_LSR);
		miss[nm++] = rv_edge(e, rv_b(1, R_T2, 0, 0));
		rv_put(e, rv_i(RV_IMM, R_T1, 7, R_T1, h->load ? 1 : 2));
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
	rv_li(e, R_A2, (unsigned)h->size * h->count + (h->load ? 0u : 256u));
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
	if (hi_done != UINT32_MAX)
		rv_bind(e, hi_done, rv_offset(e));
}
void rv_v_flush_one(rv_emitter *e, unsigned q) {
	if (e->q_dirty & rv_v_bit(q)) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, true, q);
		e->q_dirty &= ~rv_v_bit(q);
	}
}
static void vec_deopt(rv_emitter *e, struct rv_vec_cold *vc, const c64_helper *h, unsigned i, unsigned k) {
	if (!vc)
		return;
	if (e->art->deopt_count == C64_DEOPTS || e->faults == C64_FAULTS) {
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
void rv_vector_cold(rv_emitter *e) {
	for (uint32_t c = 0; c < e->vec_cold_count; ++c) {
		const struct rv_vec_cold *vc = &e->vec_cold[c];
		uint32_t slow_off = rv_offset(e);
		for (uint32_t k = 0; k < vc->fail_count; ++k)
			rv_bind(e, vc->fail[k], slow_off);
		for (uint32_t k = 0; k < vc->deopt_count; ++k) {
			e->art->deopts[vc->deopt[k]].slow = slow_off;
			e->art->deopts[vc->deopt[k]].recovery = slow_off;
		}
		if (vc->sync_exit) {
			if (e->defer_mutation)
				rv_addi(e, R_T4, R_T4, 1);
			rv_v_flush_deferred_zext(e, vc->origin, true);
			rv_fault_defer_flags_origin(e, vc->origin + 1);
			rv_capsule_transfer(e, false);
			if (!rv_no_budget_count(e))
				rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin - 1));
			rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value + 4);
			rv_li(e, R_A2, e->unit->entry.value);
			rv_li(e, R_A0, C64_EXIT_BLOCK | ((uint64_t)(vc->origin + 1) << 8));
			rv_chain_return(e);
			continue;
		}
		if (e->defer_mutation)
			rv_addi(e, R_T4, R_T4, 1);
		rv_v_flush_deferred_zext(e, vc->origin, false);
		rv_vector_cold_state(e, vc->q_dirty, vc->f_dirty, vc->f_double, vc->flush_fflags,
							vc->flush_vxsat);
		rv_fault_defer_flags_origin(e, vc->origin);
		rv_capsule_transfer(e, false);
		if (!rv_no_budget_count(e))
			rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - vc->origin));
		rv_li(e, R_A1, e->unit->origins[vc->origin].pc.value);
		rv_li(e, R_A2, e->unit->entry.value);
		rv_li(e, R_A0, C64_GUARD_EXIT);
		rv_chain_return(e);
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
			rv_shift_i(e, r_tmp, R_A2, 2, C64_SHIFT_LSL);
			rv_alu(e, r_idx, 4, r_idx, r_tmp, 0);
			rv_shift_i(e, r_tmp, r_idx, 2, C64_SHIFT_LSR);
			rv_bind(e, rv_edge(e, rv_b(1, r_tmp, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_IMM, r_idx, 7, r_idx, vc->hi_tlb_write ? 2 : 1));
			rv_bind(e, rv_edge(e, rv_b(0, r_idx, 0, 0)), slow_off);
			rv_put(e, rv_i(RV_LOAD, R_A2, 3, r_tbl, offsetof(c64_hi_tlb_entry, host)));
			rv_alu(e, R_A2, 0, R_A2, R_A1, 0);
			rv_bind(e, rv_edge(e, rv_j(0, 0)), vc->hi_tlb_resume);
		}
	}
}
static void memory(rv_emitter *e, const c64_helper *h, unsigned i) {
	bool direct = rv_has(e, C64_DIRECT_VA);
	bool fast_guard = direct && rv_has(e, C64_GUARD);
	bool is_ldst = h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4;
	struct rv_vec_cold *vc = nullptr;
	/* Prepare operand registers before recording cold state so any fault
		or guard exit sees consistent architectural pre-instruction values. */
	uint32_t pre_overwritten = 0;
	if (fast_guard) {
		if (h->lane) {
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				rv_v_flush_scalar_one(e, q);
				rv_v_flush_one(e, q);
			}
		} else if (is_ldst || h->size == 16) {
			if (h->load) {
				/* RVV unit-stride and segment loads may partially overwrite vd
					before trapping on a page-crossing fault. Flush all targets
					first and exclude them from cold dirty-vector writeback. */
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					rv_v_flush_one(e, q);
					rv_v_flush_scalar_one(e, q);
					pre_overwritten |= rv_v_bit(q);
				}
			} else {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					if (e->f_dirty & rv_v_bit(q)) {
						rv_v_flush_scalar_one(e, q);
						e->q_loaded &= ~rv_v_bit(q);
					}
				}
				rv_v_config(e, 1);
				for (unsigned k = 0; k < h->count; ++k)
					rv_v_load(e, c64_transfer_register(h, k));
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
				if (!cached_f) {
					rv_v_flush_scalar_one(e, q);
					rv_v_flush_one(e, q);
				}
			}
		}
		if (e->vec_cold_count == C64_BLOCK_INSNS) {
			e->status = C64_ERR_CAPACITY;
			return;
		}
		vc = &e->vec_cold[e->vec_cold_count++];
		*vc = (struct rv_vec_cold){.origin = i,
									.q_dirty = e->q_dirty & ~pre_overwritten,
									.f_dirty = e->f_dirty & ~pre_overwritten,
									.f_double = e->f_double,
									.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
									.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
									.defer_flag = rv_v_needs_defer_flag(e, i)};
		bool skip_gen = (rv_has(e, C64_OPEN_BUDGET) || rv_has(e, C64_FAST_STORES)) && !e->art->key.exact;
		unsigned total = (unsigned)h->count * h->size;
		bool simple_off = !h->register_post && h->address_mode != C64_ADDR_REGISTER &&
							h->offset <= 2047;
		bool gpr_checked = simple_off && (e->checked_gpr & rv_v_bit(h->rn)) != 0;
		bool page_safe = h->load ||
						(skip_gen && (h->count <= 1 ||
										(gpr_checked && (e->aligned_bases & rv_v_bit(h->rn)) &&
										total <= e->alignment &&
										(h->offset & ((uint64_t)total - 1)) == 0)));
		bool direct_off = page_safe && !writeback(h) && !rv_has(e, C64_BIASED) &&
							(h->load || skip_gen);
		unsigned direct_base = 0;
		if (!gpr_checked && direct_off && simple_off) {
			/* Check the base, so adjacent vector/scalar accesses can share the
				aperture proof until the next write to this GPR. */
			direct_base = rv_v_gpr(e, h->rn, R_A0, true);
			rv_shift_i(e, R_T0, direct_base, C64_APERTURE_BITS, C64_SHIFT_LSR);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			e->checked_gpr |= rv_v_bit(h->rn);
			gpr_checked = true;
		}
		if (gpr_checked && direct_off) {
			unsigned base = direct_base ? direct_base : rv_v_gpr(e, h->rn, R_A0, true);
			if (h->size < 16 && !is_ldst && !h->lane && h->id != C64_H_LD1R && h->count <= 2 &&
				h->offset + (uint64_t)total <= 2047) {
				/* Direct-offset scalar/pair FP access off an already-guarded base. */
				int base_disp = (int)h->offset;
				unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
				if (h->load) {
					bool pair_f = h->count == 2 && (h->size == 4 || h->size == 8) &&
									c64_transfer_register(h, 0) != c64_transfer_register(h, 1) &&
									e->f_reg[c64_transfer_register(h, 0)] &&
									e->f_reg[c64_transfer_register(h, 1)];
					if ((h->count == 1 && (h->size == 4 || h->size == 8) &&
						e->f_reg[c64_transfer_register(h, 0)]) || pair_f) {
						for (unsigned k = 0; k < h->count; ++k) {
							unsigned q = c64_transfer_register(h, k);
							unsigned fr = e->f_reg[q];
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_i(RV_FLOAD, fr, h->size == 8 ? 3u : 2u, base,
											base_disp + (int)(k * h->size)));
						}
						for (unsigned k = 0; k < h->count; ++k) {
							unsigned q = c64_transfer_register(h, k);
							unsigned fr = e->f_reg[q];
							e->q_loaded &= ~rv_v_bit(q);
							e->q_dirty &= ~rv_v_bit(q);
							e->f_loaded |= rv_v_bit(q);
							e->f_dirty |= rv_v_bit(q);
							if (h->size == 8)
								e->f_double |= rv_v_bit(q);
							else
								e->f_double &= ~rv_v_bit(q);
							rv_f_mark_used(e, fr);
						}
					} else {
						for (unsigned k = 0; k < h->count; ++k) {
							vec_deopt(e, vc, h, i, k);
							rv_put(e, rv_i(RV_LOAD, k ? R_T1 : R_T0, w == 3 ? 3u : w + 4u, base,
											base_disp + (int)(k * h->size)));
						}
						for (unsigned k = 0; k < h->count; ++k) {
							unsigned q = c64_transfer_register(h, k);
							int voff = rv_v_vec_offset(q);
							rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), k ? R_T1 : R_T0, voff));
							rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
							e->q_loaded &= ~rv_v_bit(q);
							e->q_dirty &= ~rv_v_bit(q);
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
		} else {
			address(e, h);
			if (!gpr_checked) {
				rv_shift_i(e, R_T0, R_A1, C64_APERTURE_BITS, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				if (simple_off && !writeback(h) && h->offset == 0)
					e->checked_gpr |= rv_v_bit(h->rn);
			}
			if (!page_safe) {
				rv_addi(e, R_T0, R_A1, (int)total - 1);
				rv_alu(e, R_T0, 4, R_T0, R_A1, 0);
				if (rv_has(e, C64_ZBS))
					rv_put(e, rv_scalar(RV_BEXTI, R_T0, R_T0, 12));
				else
					rv_shift_i(e, R_T0, R_T0, 12, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			}
			if (!h->load && !skip_gen) {
				rv_shift_i(e, R_A3, R_A1, 12, C64_SHIFT_LSR);
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(0, R_T4, 0, 0));
			}
			if (rv_has(e, C64_BIASED)) {
				rv_put(e, rv_i(RV_LOAD, R_A0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
				rv_alu(e, R_A0, 0, R_A1, R_A0, 0);
			} else
				rv_move(e, R_A0, R_A1);
		}
	} else if (direct) {
		address(e, h);
		direct_address(e, h, i);
	} else
		checked_address(e, h, i);
	static const unsigned load_tmps[4] = {R_T0, R_T1, R_T2, R_A3};
	if (h->id == C64_H_LD1R) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		for (unsigned k = 0; k < h->count; ++k) {
			vec_deopt(e, vc, h, i, k);
			rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
							(int)(k * h->size)));
		}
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
		if (elem > 1) {
			/* Strict-alignment RVV cores (e.g. X60) raise SIGBUS (BUS_ADRALN)
				on vlseg/vsseg when the effective address is not elem-aligned. */
			rv_put(e, rv_i(RV_IMM, R_T0, 7, R_A0, (int)(elem - 1)));
			if (vc) {
				vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
			} else {
				uint32_t aligned_ok = rv_edge(e, rv_b(0, R_T0, 0, 0));
				rv_v_slow(e, i);
				rv_bind(e, aligned_ok, rv_offset(e));
			}
		}
		if (!h->load) {
			rv_v_config(e, 1);
			for (unsigned k = 0; k < h->count; ++k) {
				unsigned q = c64_transfer_register(h, k);
				if (e->f_dirty & rv_v_bit(q)) {
					rv_v_flush_scalar_one(e, q);
					e->q_loaded &= ~rv_v_bit(q);
				}
				rv_v_load(e, q);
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
				rv_v_config(e, 8);
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = h->rd + k;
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
	} else if (h->size < 16) {
		unsigned w = h->size == 8 ? 3u : h->size == 4 ? 2u : h->size == 2 ? 1u : 0u;
		if (h->load) {
			bool pair_f = h->count == 2 && (h->size == 4 || h->size == 8) &&
							c64_transfer_register(h, 0) != c64_transfer_register(h, 1) &&
							e->f_reg[c64_transfer_register(h, 0)] &&
							e->f_reg[c64_transfer_register(h, 1)];
			if ((h->count == 1 && (h->size == 4 || h->size == 8) &&
				e->f_reg[c64_transfer_register(h, 0)]) || pair_f) {
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					unsigned fr = e->f_reg[q];
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_i(RV_FLOAD, fr, h->size == 8 ? 3u : 2u, R_A0,
									(int)(k * h->size)));
				}
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					unsigned fr = e->f_reg[q];
					e->q_loaded &= ~rv_v_bit(q);
					e->q_dirty &= ~rv_v_bit(q);
					e->f_loaded |= rv_v_bit(q);
					e->f_dirty |= rv_v_bit(q);
					if (h->size == 8)
						e->f_double |= rv_v_bit(q);
					else
						e->f_double &= ~rv_v_bit(q);
					rv_f_mark_used(e, fr);
				}
			} else {
				for (unsigned k = 0; k < h->count; ++k) {
					vec_deopt(e, vc, h, i, k);
					rv_put(e, rv_i(RV_LOAD, load_tmps[k], w == 3 ? 3u : w + 4u, R_A0,
									(int)(k * h->size)));
				}
				for (unsigned k = 0; k < h->count; ++k) {
					unsigned q = c64_transfer_register(h, k);
					int voff = rv_v_vec_offset(q);
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), load_tmps[k], voff));
					rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, voff + 8));
					e->q_loaded &= ~rv_v_bit(q);
					e->q_dirty &= ~rv_v_bit(q);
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
	} else {
		rv_v_config(e, 1);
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
				rv_addi(e, R_A0, R_A0, 16);
			vec_deopt(e, vc, h, i, k);
			rv_put(e, rv_vmem(!h->load, 1, q, R_A0));
			if (h->load) {
				e->q_dirty |= rv_v_bit(q);
				e->q_loaded |= rv_v_bit(q);
				e->f_loaded &= ~rv_v_bit(q);
				e->f_dirty &= ~rv_v_bit(q);
			}
		}
	}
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


struct rv_vec_cold *rv_v_alloc_vec_cold(rv_emitter *e, unsigned i) {
	if (e->vec_cold_count == C64_BLOCK_INSNS) {
		e->status = C64_ERR_CAPACITY;
		return nullptr;
	}
	struct rv_vec_cold *vc = &e->vec_cold[e->vec_cold_count++];
	*vc = (struct rv_vec_cold){.origin = i,
								.q_dirty = e->q_dirty,
								.f_dirty = e->f_dirty,
								.f_double = e->f_double,
								.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
								.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
								.defer_flag = rv_v_needs_defer_flag(e, i)};
	return vc;
}

void rv_v_flush_vxsat_or(rv_emitter *e, unsigned extra) {
	if (extra) {
		uint32_t ok = rv_edge(e, rv_b(0, extra, 0, 0));
		rv_put(e, rv_csr(0, 5, 1, 0x009)); /* csrwi vxsat, 1 */
		rv_bind(e, ok, rv_offset(e));
	}
	e->vxsat_pending = true;
}


void rv_vector_emit(rv_emitter *e, unsigned i) {
	c64_helper h;
	if (!c64_helper_classify(e->unit->origins[i].word, &h)) {
		e->status = C64_ERR_FORMAT;
		return;
	}
	if (rv_atomic_form(&h, e->art->key.flags)) {
		rv_v_atomic_emit(e, &h, i);
		return;
	}
	if (!rv_has(e, C64_RVV) || !rv_vector_form(&h)) {
		e->status = C64_ERR_FORMAT;
		return;
	}
	if (h.count) {
		memory(e, &h, i);
		return;
	}
	if (rv_v_scalar_fp_form(&h)) {
		rv_v_scalar_fp_emit(e, &h, i);
		return;
	}
	rv_v_alu_emit(e, &h, i);
}
