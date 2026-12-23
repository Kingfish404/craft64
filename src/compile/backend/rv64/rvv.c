#include "compile/backend/rv64/rvv/internal.h"
#include "core/abi/exec_state.h"
#include <string.h>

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
		if (e->scalar_fp_pending && !rv_has(e, C64_FAST_FP)) {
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
		if (e->scalar_fp_pending && !rv_has(e, C64_FAST_FP)) {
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
	/* GCC 16.2.0 can lower a 32-bit bit clear to XLEN-wide bclr with Zbs,
		leaving sign-extension bits set when bit 31 is cleared (GCC r16-9656). */
	uint64_t dirty = f_dirty;
	while (dirty) {
		unsigned q = (unsigned)__builtin_ctzll(dirty);
		dirty &= dirty - 1u;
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
	uint64_t m = e->f_loaded;
	while (m) {
		unsigned q = (unsigned)__builtin_ctzll(m);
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
	rv_v_bcast_clear(e);
}
void rv_vector_f_pin(rv_emitter *e, uint32_t mask, uint32_t ro_mask, uint32_t dbl_mask) {
	uint32_t all = mask | ro_mask;
	if (!all)
		return;
	uint64_t m = all;
	while (m) {
		unsigned q = (unsigned)__builtin_ctzll(m);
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
	uint64_t flush_f = e->f_dirty & ~e->loop_f_pin;
	while (flush_f) {
		unsigned q = (unsigned)__builtin_ctzll(flush_f);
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
	uint64_t reload_f = all_f_pin & ~e->f_loaded;
	while (reload_f) {
		unsigned q = (unsigned)__builtin_ctzll(reload_f);
		reload_f &= reload_f - 1u;
		bool dbl = (e->loop_f_double & rv_v_bit(q)) != 0;
		rv_put(e, rv_i(RV_FLOAD, e->f_reg[q], dbl ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(q)));
	}
	if (!e->loop_defers_fflags && (!rv_has(e, C64_FAST_FP) || e->fflags_pending)) {
		rv_v_flush_fflags_nx(e);
	} else if ((!rv_has(e, C64_FAST_FP) || e->loop_reads_fflags) &&
				((e->scalar_fp_pending && e->loop_has_vec_fp) ||
				(e->rvv_fp_pending && e->loop_has_scalar_fp))) {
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
	rv_v_bcast_clear(e);
	e->f_loaded = all_f_pin;
	e->f_dirty = e->loop_f_pin;
	e->f_double = e->loop_f_double;
}
void rv_v_materialize_fcmp_nzcv(rv_emitter *e, uint8_t rn, uint8_t rm, uint8_t fmt, bool zero) {
	enum { F0 = 29, F1 = 30 };
	rv_put(e, rv_i(RV_FLOAD, F0, fmt ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(rn)));
	if (zero)
		rv_put(e, rv_float(RV_FMOVE_FROM_INT, fmt, 0, F1, 0, 0));
	else
		rv_put(e, rv_i(RV_FLOAD, F1, fmt ? 3u : 2u, rv_ctx(e), rv_v_vec_offset(rm)));
	rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T0, F0, F1));
	rv_put(e, rv_float(RV_FCOMPARE, fmt, 2, R_T1, F0, F1));
	rv_put(e, rv_float(RV_FCOMPARE, fmt, 1, R_T2, F1, F0));
	rv_alu(e, R_A0, 6, R_T0, R_T1, 0);
	rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
	rv_put(e, rv_i(RV_IMM, R_A0, 3, R_A0, 1)); /* V = unordered */
	rv_shift_i(e, R_A0, R_A0, 28, C64_SHIFT_LSL);
	rv_shift_i(e, R_T2, R_T0, 31, C64_SHIFT_LSL);
	rv_alu(e, R_A0, 6, R_A0, R_T2, 0);
	rv_shift_i(e, R_T1, R_T1, 30, C64_SHIFT_LSL);
	rv_alu(e, R_A0, 6, R_A0, R_T1, 0);
	rv_put(e, rv_i(RV_IMM, R_T0, 4, R_T0, 1)); /* C = !N */
	rv_shift_i(e, R_T0, R_T0, 29, C64_SHIFT_LSL);
	rv_alu(e, R_A0, 6, R_A0, R_T0, 0);
	rv_put(e, rv_s(RV_STORE, 2, rv_ctx(e), R_A0, offsetof(c64_guest_context, nzcv)));
	rv_addi(e, R_T0, 0, RV_FLAGS_PACKED);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, flag_kind)));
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
	uint64_t dirty = e->f_dirty;
	while (dirty) {
		unsigned q = (unsigned)__builtin_ctzll(dirty);
		dirty &= dirty - 1u;
		rv_v_flush_scalar_one(e, q);
	}
	rv_v_flush_fflags_nx(e);
	rv_v_flush_vxsat(e);
	e->q_loaded = 0;
	rv_v_reset_vtype(e);
	rv_v_bcast_clear(e);
	e->f_loaded = 0;
	memset(e->sve_p_checked, 0, sizeof(e->sve_p_checked));
}
void rv_v_bcast_clear(rv_emitter *e) {
	memset(e->v_bcast, 0, sizeof(e->v_bcast));
}
void rv_v_bcast_inv(rv_emitter *e, uint32_t mask) {
	if (!mask)
		return;
	for (unsigned k = 0; k < 4u; ++k) {
		if (e->v_bcast[k].valid &&
			((rv_v_bit(e->v_bcast[k].src) | rv_v_bit(e->v_bcast[k].reg)) & mask))
			e->v_bcast[k].valid = false;
	}
}
static uint32_t rv_v_bcast_mask(const rv_emitter *e) {
	uint32_t m = 0;
	for (unsigned k = 0; k < 4u; ++k)
		if (e->v_bcast[k].valid)
			m |= rv_v_bit(e->v_bcast[k].reg);
	return m;
}
unsigned rv_v_bcast_get(rv_emitter *e, unsigned rm, unsigned lane, unsigned size,
						uint32_t *reserved) {
	for (unsigned k = 0; k < 4u; ++k) {
		if (e->v_bcast[k].valid && e->v_bcast[k].src == rm &&
			e->v_bcast[k].lane == lane && e->v_bcast[k].size == size) {
			unsigned reg = e->v_bcast[k].reg;
			if (!(*reserved & rv_v_bit(reg))) {
				*reserved |= rv_v_bit(reg);
				return reg;
			}
		}
	}
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t bmask = rv_v_bcast_mask(e);
	/* Exclude v0 (bit 0) since mask-producing RVV helpers write v0 directly. */
	uint32_t clean = ~(*reserved | e->q_loaded | e->q_dirty | all_pin | bmask | 1u);
	unsigned reg = 32u;
	unsigned slot = 4u;
	if (clean) {
		reg = (unsigned)__builtin_ctz(clean);
		for (unsigned k = 0; k < 4u; ++k) {
			if (!e->v_bcast[k].valid) {
				slot = k;
				break;
			}
		}
		if (slot == 4u)
			slot = (e->v_bcast_next++) & 3u;
	} else {
		/* Reuse an existing broadcast slot before spilling any loaded guest Q reg. */
		for (unsigned t = 0; t < 4u; ++t) {
			unsigned k = (e->v_bcast_next + t) & 3u;
			if (e->v_bcast[k].valid && !(*reserved & rv_v_bit(e->v_bcast[k].reg))) {
				reg = e->v_bcast[k].reg;
				slot = k;
				e->v_bcast_next = (uint8_t)((k + 1u) & 3u);
				break;
			}
		}
	}
	if (reg < 32u) {
		rv_v_bcast_inv(e, rv_v_bit(reg));
		*reserved |= rv_v_bit(reg);
	} else {
		reg = rv_v_scratch(e, reserved);
		slot = (e->v_bcast_next++) & 3u;
	}
	rv_v_config(e, size);
	rv_v_op(e, 12, VI, reg, rm, lane);
	if (reg > 0 && !((e->q_loaded | e->q_dirty | all_pin) & rv_v_bit(reg))) {
		e->v_bcast[slot].src = (uint8_t)rm;
		e->v_bcast[slot].lane = (uint8_t)lane;
		e->v_bcast[slot].size = (uint8_t)size;
		e->v_bcast[slot].reg = (uint8_t)reg;
		e->v_bcast[slot].valid = true;
	}
	return reg;
}
void rv_v_load(rv_emitter *e, unsigned q) {
	if (!(e->q_loaded & rv_v_bit(q))) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, false, q);
		e->q_loaded |= rv_v_bit(q);
		rv_v_bcast_inv(e, rv_v_bit(q));
	}
}
unsigned rv_v_scratch(rv_emitter *e, uint32_t *reserved) {
	if (e->prior_fma.fn)
		*reserved |= rv_v_bit(e->prior_fma.acc) | rv_v_bit(e->prior_fma.n) | rv_v_bit(e->prior_fma.m);
	uint32_t all_pin = e->loop_q_pin | e->loop_q_ro;
	uint32_t bmask = rv_v_bcast_mask(e);
	uint32_t clean_nob = ~(*reserved | e->q_loaded | e->q_dirty | all_pin | bmask);
	uint32_t clean = ~(*reserved | e->q_loaded | e->q_dirty | all_pin);
	uint32_t nonpin = ~(*reserved | all_pin);
	unsigned q = clean_nob ? (unsigned)__builtin_ctz(clean_nob)
				: clean    ? (unsigned)__builtin_ctz(clean)
				: nonpin   ? (unsigned)__builtin_ctz(nonpin)
							: (unsigned)__builtin_ctz(~*reserved);
	if (e->q_dirty & rv_v_bit(q)) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, true, q);
	}
	e->q_loaded &= ~rv_v_bit(q);
	e->q_dirty &= ~rv_v_bit(q);
	rv_v_bcast_inv(e, rv_v_bit(q));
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
static void flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive) {
	if (!e->deferred_zext && !e->fault_zext_count)
		return;
	uint64_t zext = e->deferred_zext;
	if (e->fault_zext_count) {
		uint32_t op_limit = 0;
		while (op_limit < e->unit->count &&
				(inclusive ? e->unit->ops[op_limit].origin <= origin
							: e->unit->ops[op_limit].origin < origin))
			++op_limit;
		if (e->fault_zext_count <= RV_SPARSE_FAULT_OPS) {
			for (uint32_t k = 0; k < e->fault_zext_count; ++k) {
				uint32_t w = e->fault_zext_ops[k];
				if (w >= op_limit)
					break;
				if (e->fault_zext_end[w] >= op_limit)
					zext |= UINT64_C(1) << e->unit->ops[w].reg;
			}
		} else {
			for (uint32_t w = 0; w < op_limit; ++w)
				if (e->fault_zext_end[w] >= op_limit)
					zext |= UINT64_C(1) << e->unit->ops[w].reg;
		}
	}
	while (zext) {
		unsigned g = (unsigned)__builtin_ctzll(zext);
		unsigned r = e->art->host[g];
		rv_extend(e, r, r, 32, false);
		zext &= zext - 1u;
	}
}
void rv_v_flush_deferred_zext(rv_emitter *e, unsigned origin, bool inclusive) {
	flush_deferred_zext(e, origin, inclusive);
	/* The out-of-line vector stub also serves FPCR, fflags and tininess
		failures. Mark register-only retries here, before the shared return. */
	c64_helper h;
	if (!inclusive && c64_helper_classify(e->unit->origins[origin].word, &h) &&
		!h.count && !rv_atomic_form(&h, e->art->key.flags)) {
		rv_li(e, R_T0, C64_REPLAY_EXIT);
		rv_put(e, rv_s(RV_STORE, 2, R_FRAME, R_T0, offsetof(c64_native_frame, replay_exit)));
	}
}
/* A side exit refunds the suffix, then executes exactly the current guest
	instruction through the canonical helper (including cross-page stores). */
void rv_v_slow(rv_emitter *e, unsigned i) {
	if (e->defer_mutation)
		rv_addi(e, R_T4, R_T4, 1);
	flush_deferred_zext(e, i, false);
	rv_vector_cold_state(e, e->q_dirty, e->f_dirty, e->f_double,
						e->fflags_pending || e->loop_defers_fflags,
						e->vxsat_pending || e->loop_defers_vxsat);
	if (e->fcmp_deferred)
		rv_v_materialize_fcmp_nzcv(e, e->fcmp_def_rn, e->fcmp_def_rm, e->fcmp_def_fmt,
									e->fcmp_def_zero);
	else
		rv_fault_defer_flags_origin(e, i);
	rv_capsule_transfer(e, false);
	if (!rv_no_budget_count(e))
		rv_addi(e, R_T3, R_T3, (int)(e->unit->instructions - i));
	rv_li(e, R_A1, e->unit->origins[i].pc.value);
	rv_li(e, R_A2, e->unit->entry.value);
	rv_li(e, R_A0, C64_REPLAY_EXIT);
	rv_chain_return(e);
}

void rv_v_flush_one(rv_emitter *e, unsigned q) {
	if (e->q_dirty & rv_v_bit(q)) {
		if (!e->q_size)
			rv_v_config(e, 1);
		rv_v_context_mem(e, true, q);
		e->q_dirty &= ~rv_v_bit(q);
	}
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
								.fcmp_rn = e->fcmp_def_rn,
								.fcmp_rm = e->fcmp_def_rm,
								.fcmp_fmt = e->fcmp_def_fmt,
								.flush_fflags = e->fflags_pending || e->loop_defers_fflags,
								.flush_vxsat = e->vxsat_pending || e->loop_defers_vxsat,
								.defer_flag = rv_v_needs_defer_flag(e, i),
								.replay_fail = true,
								.fcmp_materialize = e->fcmp_deferred,
								.fcmp_zero = e->fcmp_def_zero};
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


bool rv_try_vector_popcnt(rv_emitter *e, unsigned *originp, uint32_t *extra_write_gpr) {
	if (!rv_has(e, C64_ZBB) || e->art->key.exact)
		return false;
	const c64_ir *u = e->unit;
	unsigned i = *originp;
	if (i + 1u >= u->instructions || u->origins[i].opcode != C64_OP_SIMD)
		return false;
	c64_helper h0;
	if (!c64_helper_classify(u->origins[i].word, &h0))
		return false;
	bool from_gpr = h0.id == C64_H_X_TO_D || h0.id == C64_H_W_TO_S;
	unsigned cnt_i = from_gpr ? i + 1u : i;
	unsigned addv_i = cnt_i + 1u;
	if (addv_i >= u->instructions || e->diamond_join[addv_i] ||
		(from_gpr && e->diamond_join[cnt_i]))
		return false;
	if (u->origins[cnt_i].opcode != C64_OP_SIMD || u->origins[addv_i].opcode != C64_OP_SIMD)
		return false;
	c64_helper hcnt, haddv;
	if (from_gpr) {
		if (!c64_helper_classify(u->origins[cnt_i].word, &hcnt))
			return false;
	} else {
		hcnt = h0;
	}
	if (hcnt.id != C64_H_CNT || hcnt.size != 1u ||
		(from_gpr ? (hcnt.length != 8u || hcnt.rn != h0.rd || hcnt.rd != h0.rd)
				: (hcnt.length != 8u && hcnt.length != 16u)))
		return false;
	if (!c64_helper_classify(u->origins[addv_i].word, &haddv) ||
		haddv.id != C64_H_ADDV || haddv.size != 1u || haddv.length != hcnt.length ||
		haddv.rn != hcnt.rd || haddv.rd != hcnt.rd)
		return false;
	if (e->diamond_join[i]) {
		memset(e->sve_p_checked, 0, sizeof(e->sve_p_checked));
		rv_v_bcast_clear(e);
	}
	unsigned dst_v = hcnt.rd;
	uint32_t db = rv_v_bit(dst_v);
	if (from_gpr) {
		rv_v_flush_deferred_zext(e, i, false);
		unsigned src = rv_v_gpr(e, h0.rn, R_A0, false);
		rv_put(e, rv_scalar(h0.id == C64_H_X_TO_D ? RV_CPOP : RV_CPOPW, R_A0, src, 0));
	} else {
		unsigned src_v = hcnt.rn;
		uint32_t sb = rv_v_bit(src_v);
		if (hcnt.length == 8u && (e->f_loaded & e->f_double & sb) && e->f_reg[src_v]) {
			rv_put(e, rv_float(RV_FMOVE_TO_INT, 1, 0, R_A0, e->f_reg[src_v], 0));
		} else {
			if (e->q_dirty & sb)
				rv_v_flush_one(e, src_v);
			if (e->f_dirty & sb)
				rv_v_flush_scalar_one(e, src_v);
			rv_put(e, rv_i(RV_LOAD, R_A0, 3, rv_ctx(e), rv_v_vec_offset(src_v)));
		}
		rv_put(e, rv_scalar(RV_CPOP, R_A0, R_A0, 0));
		if (hcnt.length == 16u) {
			rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), rv_v_vec_offset(src_v) + 8));
			rv_put(e, rv_scalar(RV_CPOP, R_T0, R_T0, 0));
			rv_alu(e, R_A0, 0, R_A0, R_T0, 0);
		}
	}
	e->q_loaded &= ~db;
	e->q_dirty &= ~db;
	e->f_loaded &= ~db;
	e->f_dirty &= ~db;
	e->f_double &= ~db;
	rv_v_bcast_inv(e, db);
	int doff = rv_v_vec_offset(dst_v);
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, doff));
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), 0, doff + 8));
	unsigned last_i = addv_i;
	if (addv_i + 1u < u->instructions && !e->diamond_join[addv_i + 1u] &&
		u->origins[addv_i + 1u].opcode == C64_OP_SIMD) {
		c64_helper hout;
		if (c64_helper_classify(u->origins[addv_i + 1u].word, &hout) && hout.rn == dst_v &&
			((hout.id == C64_H_UMOV && hout.size == 1u && hout.lane_index == 0u &&
			(hout.word & (1u << 12))) ||
			hout.id == C64_H_S_TO_W || hout.id == C64_H_D_TO_X)) {
			if (hout.rd < 31u) {
				rv_v_write_gpr(e, hout.rd, R_A0);
				if (extra_write_gpr)
					*extra_write_gpr |= UINT32_C(1) << hout.rd;
			}
			last_i = addv_i + 1u;
		}
	}
	*originp = last_i;
	return true;
}

void rv_vector_emit(rv_emitter *e, unsigned i) {
	if (e->diamond_join[i]) {
		memset(e->sve_p_checked, 0, sizeof(e->sve_p_checked));
		rv_v_bcast_clear(e);
	}
	c64_helper h;
	if (!c64_helper_classify(e->unit->origins[i].word, &h)) {
		e->status = C64_ERR_FORMAT;
		return;
	}
	rv_helper_kind kind = rv_helper_lowering(&h, e->art->key.flags);
	c64_helper nh;
	unsigned pg;
	uint16_t pmask;
	if (kind != RV_HL_UNSUPPORTED && rv_sve_as_neon(&h, &nh, &pg, &pmask)) {
		if (pg < 8u && (e->sve_p_checked[pg] & pmask) != pmask) {
			static_assert(offsetof(c64_exec_state, context) == 0);
			static_assert(offsetof(c64_exec_state, sve_p) + 16 < 2048);
			struct rv_vec_cold *vc = rv_v_alloc_vec_cold(e, i);
			if (!vc)
				return;
			rv_put(e, rv_i(RV_LOAD, R_T0, 5, rv_ctx(e),
							(int)(offsetof(c64_exec_state, sve_p) + 2u * pg)));
			rv_li(e, R_T1, pmask);
			rv_alu(e, R_T0, 7, R_T0, R_T1, 0);
			vc->fail[vc->fail_count++] = rv_edge(e, rv_b(1, R_T0, R_T1, 0));
			e->sve_p_checked[pg] |= pmask;
		}
		h = nh;
	}
	switch (kind) {
	case RV_HL_ATOMIC_SYS:
		rv_v_atomic_emit(e, &h, i);
		rv_v_bcast_clear(e);
		return;
	case RV_HL_SCALAR_FP:
		rv_v_scalar_fp_emit(e, &h, i);
		rv_v_bcast_inv(e, h.effects.write_vec);
		return;
	case RV_HL_SCALAR_MEM:
		rv_v_memory_emit(e, &h, i);
		rv_v_bcast_inv(e, h.effects.write_vec);
		return;
	case RV_HL_SCALAR_NEON:
		rv_v_scalar_neon_emit(e, &h, i);
		rv_v_bcast_clear(e);
		return;
	case RV_HL_RVV:
		if (h.count) {
			rv_v_memory_emit(e, &h, i);
			rv_v_bcast_inv(e, h.effects.write_vec);
			return;
		}
		/* Full-width register moves and bitwise operations use neither a0
			nor a3. Reuse the last flags read across copies of accumulators. */
		if (i && !e->diamond_join[i] && h.length == 16 &&
			(h.id == C64_H_VORR || h.id == C64_H_VAND || h.id == C64_H_VEOR)) {
			if (e->nx_in_a0_at == i)
				e->nx_in_a0_at = i + 1;
			if (e->nx_in_a3_at == i)
				e->nx_in_a3_at = i + 1;
		}
		rv_v_alu_emit(e, &h, i);
		rv_v_bcast_inv(e, h.effects.write_vec);
		return;
	default:
		e->status = C64_ERR_FORMAT;
		return;
	}
}
