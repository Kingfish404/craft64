#include "compile/backend/rv64/baseline.h"

bool rv_base_simd_supported(const c64_helper *h) {
	switch (h->id) {
	case C64_H_HINT:
	case C64_H_DMB:
	case C64_H_DSB:
	case C64_H_ISB:
	case C64_H_READ_TLS:
	case C64_H_LDR_LITERAL:
	case C64_H_LDAR:
	case C64_H_STLR:
	case C64_H_MOVI_D:
	case C64_H_MOVI_BYTE:
	case C64_H_MOVI_WORD:
	case C64_H_S_TO_W:
	case C64_H_W_TO_S:
	case C64_H_D_TO_X:
	case C64_H_X_TO_D:
	case C64_H_HIGH_TO_X:
	case C64_H_X_TO_HIGH:
		return true;
	case C64_H_FIMM:
	case C64_H_FMOV:
		return h->size == 4u || h->size == 8u;
	case C64_H_VORR:
		return h->rn == h->rm && (h->length == 8u || h->length == 16u);
	case C64_H_DUP:
		return (h->size == 4u || h->size == 8u) && (h->length == 8u || h->length == 16u);
	case C64_H_INS_GPR:
	case C64_H_UMOV:
		return h->size == 1u || h->size == 2u || h->size == 4u || h->size == 8u;
	case C64_H_V_SCALED:
	case C64_H_V_UNSCALED:
	case C64_H_V_INDEXED:
		return !h->lane && !h->register_post && h->count == 1u &&
			(h->size == 1u || h->size == 2u || h->size == 4u || h->size == 8u || h->size == 16u);
	case C64_H_V_PAIR:
		return !h->lane && !h->register_post && h->count == 2u &&
			(h->size == 4u || h->size == 8u || h->size == 16u);
	default:
		return false;
	}
}

static unsigned b_read_gpr_idx(rv_base *b, unsigned idx, unsigned scratch, bool allow_sp) {
	if (idx == 31u && !allow_sp)
		return 0;
	unsigned hr = rv_core[idx] ? rv_core[idx] : b->dyn_reg[idx];
	if (hr)
		return hr;
	b_put(b, rv_i(RV_LOAD, scratch, 3, R_T6, (int)(idx * 8u)));
	return scratch;
}

static void b_write_gpr_idx(rv_base *b, unsigned idx, unsigned val) {
	if (idx >= 31u)
		return;
	unsigned hr = rv_core[idx];
	if (hr) {
		b_mv(b, hr, val);
	} else {
		if (b->dyn_reg[idx])
			b_mv(b, b->dyn_reg[idx], val);
		b_put(b, rv_s(RV_STORE, 3, R_T6, val, (int)(idx * 8u)));
	}
}

static unsigned b_emit_hi_win_addr(rv_base *b, unsigned ea_r, uint32_t i, bool has_store) {
	b_srli(b, R_A4, ea_r, C64_HI_WIN_SHIFT);
	b_srli(b, R_A3, R_A4, C64_HI_WIN_BITS);
	if (b->guard_count >= 62u) {
		b->ok = false;
		return R_A4;
	}
	b->guards[b->guard_count++] =
		(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A3, 0, 0)), i, has_store};
	unsigned tbl = b->has_zba ? R_A7 : R_A3;
	if (!b->has_zba)
		b_put(b, rv_i(RV_LOAD, tbl, 3, R_FRAME, RV_HI_WIN_OFF));
	if (b->has_zba)
		b_put(b, rv_scalar(RV_SH3ADD, R_A3, R_A4, tbl));
	else {
		b_shli(b, R_A4, R_A4, 3);
		b_alu(b, R_A3, 0, tbl, R_A4, 0);
	}
	b_put(b, rv_i(RV_LOAD, R_A4, 3, R_A3, 0));
	b_alu(b, R_A4, 0, ea_r, R_A4, 0);
	return R_A4;
}

static void b_emit_v_mem(rv_base *b, const c64_helper *h, uint32_t i, uint32_t *checked_gpr,
						uint32_t *zero32_gpr, bool *has_store) {
	c64_artifact *a = b->a;
	bool is_store = !h->load;
	unsigned sz = h->size;
	unsigned cnt = h->count;
	unsigned base_idx = h->rn;
	unsigned base_r = b_read_gpr_idx(b, base_idx, R_T0, true);
	int64_t disp = h->address_mode == C64_ADDR_POST ? 0 : (int64_t)h->offset;
	unsigned ea_r = base_r;
	int load_disp = 0;
	bool guard_win = b_has(b, C64_GUARD);
	bool can_skip_guard = false;
	if (h->address_mode == C64_ADDR_REGISTER) {
		unsigned idx_r = b_read_gpr_idx(b, h->rm, R_T1, false);
		c64_extend ext = (c64_extend)((h->word >> 13) & 7u);
		if (b->has_zba && (ext == C64_UXTX || ext == C64_SXTX) && h->shift >= 1u &&
			h->shift <= 3u) {
			static const rv_scalar_op sh_ops[4] = {0, RV_SH1ADD, RV_SH2ADD, RV_SH3ADD};
			b_put(b, rv_scalar(sh_ops[h->shift], R_A0, idx_r, base_r));
		} else if (b->has_zba && ext == C64_UXTW && h->shift <= 3u) {
			static const rv_scalar_op sh_uw[4] = {
				RV_ADD_UW, RV_SH1ADD_UW, RV_SH2ADD_UW, RV_SH3ADD_UW};
			b_put(b, rv_scalar(sh_uw[h->shift], R_A0, idx_r, base_r));
		} else {
			idx_r = rv_base_apply_extend(b, idx_r, R_T1, ext, h->shift);
			b_alu(b, R_A0, 0, base_r, idx_r, 0);
		}
		ea_r = R_A0;
	} else {
		int64_t max_disp = disp + (int64_t)(cnt * sz) - (sz == 16u ? 8 : (int64_t)sz);
		if (disp >= -2048 && max_disp <= 2047) {
			load_disp = (int)disp;
			can_skip_guard = guard_win && (*checked_gpr & (UINT32_C(1) << base_idx)) != 0;
		} else {
			rv_base_li(b, R_T1, (uint64_t)disp);
			b_alu(b, R_A0, 0, base_r, R_T1, 0);
			ea_r = R_A0;
		}
	}
	unsigned abits = b_aperture_bits(b);
	bool sp_wb_keep = b_sp_guarded(b) && base_idx == 31u;
	if (sp_wb_keep && (h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST)) {
		int64_t wb = (int64_t)h->offset;
		if (wb > 0 || wb < -32768) {
			if (wb >= -2048 && wb <= 2047) {
				b_addi(b, R_A4, base_r, (int)wb);
			} else {
				rv_base_li(b, R_T1, (uint64_t)wb);
				b_alu(b, R_A4, 0, base_r, R_T1, 0);
			}
			b_emit_sp_guard(b, R_A4, i, *has_store);
		}
	}
	bool use_hi_win = !can_skip_guard && b_use_hi_win(b);
	if (!can_skip_guard && !use_hi_win) {
		unsigned chk_r = (guard_win && ea_r == base_r && disp >= -2048 && disp <= 2047)
							? base_r : ea_r;
		if (!guard_win && load_disp) {
			b_addi(b, R_A0, ea_r, load_disp);
			ea_r = R_A0;
			load_disp = 0;
			chk_r = R_A0;
		}
		b_srli(b, R_A4, chk_r, abits);
		if (b->guard_count >= 62u) {
			b->ok = false;
			return;
		}
		b->guards[b->guard_count++] =
			(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		if (!guard_win) {
			b_addi(b, R_A4, ea_r, (int)(cnt * sz - 1u));
			b_srli(b, R_A4, R_A4, abits);
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		}
		if (guard_win && chk_r == base_r)
			*checked_gpr |= UINT32_C(1) << base_idx;
	}
	if (b_has(b, C64_STRICT_ALIGN)) {
		unsigned a_chk = ea_r;
		if (load_disp & ((int)sz - 1)) {
			b_addi(b, R_A4, ea_r, load_disp);
			a_chk = R_A4;
		}
		b_put(b, rv_i(RV_IMM, R_A4, 7, a_chk, (int)sz - 1));
		if (b->guard_count >= 63u) {
			b->ok = false;
			return;
		}
		b->guards[b->guard_count++] =
			(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
	}
	unsigned mem_r = ea_r;
	if (use_hi_win) {
		mem_r = b_emit_hi_win_addr(b, ea_r, i, *has_store);
	} else if (b_has(b, C64_BIASED)) {
		b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		b_alu(b, R_A4, 0, R_A4, ea_r, 0);
		mem_r = R_A4;
	}
	unsigned vregs[2] = {h->rd, h->second};
	unsigned need_deopts = sz == 16u ? cnt * 2u : cnt;
	if (a->deopt_count + need_deopts > C64_DEOPTS) {
		b->ok = false;
		return;
	}
	if (is_store) {
		for (unsigned t = 0; t < cnt; ++t) {
			int voff = (int)offsetof(c64_guest_context, v) + (int)(vregs[t] * 16u);
			int toff = load_disp + (int)(t * sz);
			bool is_zero = (b->zero_vreg & (UINT32_C(1) << vregs[t])) != 0;
			if (sz == 16u) {
				for (unsigned w = 0; w < 2u; ++w) {
					unsigned sr = 0;
					if (!is_zero) {
						b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T6, voff + (int)(w * 8u)));
						sr = R_T2;
					}
					unsigned di = a->deopt_count++;
					b->deopt_had_store[di] = *has_store;
					a->deopts[di] = (c64_deopt){
						.offset = b_off(b),
						.instruction = i,
						.element = t,
						.access = C64_ACCESS_WRITE,
						.size = 8u,
						.reason = C64_DEOPT_MEMORY,
						.resume = C64_RESUME_GUEST_FAULT,
						.frontier = (t || w) ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
					b_put(b, rv_s(RV_STORE, 3, mem_r, sr, toff + (int)(w * 8u)));
					*has_store = true;
				}
			} else {
				unsigned f3 = sz == 8u ? 3u : sz == 4u ? 2u : sz == 2u ? 1u : 0u;
				unsigned sr = 0;
				if (!is_zero) {
					b_put(b, rv_i(RV_LOAD, R_T2, f3, R_T6, voff));
					sr = R_T2;
				}
				unsigned di = a->deopt_count++;
				b->deopt_had_store[di] = *has_store;
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = t,
					.access = C64_ACCESS_WRITE,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = t ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
				b_put(b, rv_s(RV_STORE, f3, mem_r, sr, toff));
				*has_store = true;
			}
		}
	} else {
		/* Fault-atomic loads: execute all host loads into scratch regs before committing ctx->v. */
		unsigned tmps[4] = {R_T2, R_A3, R_A1, R_A2};
		unsigned ti = 0;
		for (unsigned t = 0; t < cnt; ++t) {
			int toff = load_disp + (int)(t * sz);
			if (sz == 16u) {
				for (unsigned w = 0; w < 2u; ++w) {
					unsigned di = a->deopt_count++;
					b->deopt_had_store[di] = *has_store;
					a->deopts[di] = (c64_deopt){
						.offset = b_off(b),
						.instruction = i,
						.element = 0,
						.access = C64_ACCESS_READ,
						.size = 8u,
						.reason = C64_DEOPT_MEMORY,
						.resume = C64_RESUME_GUEST_FAULT,
						.frontier = C64_BEFORE_INSTRUCTION};
					b_put(b, rv_i(RV_LOAD, tmps[ti++], 3, mem_r, toff + (int)(w * 8u)));
				}
			} else {
				unsigned lf3 = sz == 8u ? 3u : sz == 4u ? 6u : sz == 2u ? 5u : 4u; /* ld/lwu/lhu/lbu */
				unsigned di = a->deopt_count++;
				b->deopt_had_store[di] = *has_store;
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = t,
					.access = C64_ACCESS_READ,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = t ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
				b_put(b, rv_i(RV_LOAD, tmps[ti++], lf3, mem_r, toff));
			}
		}
		ti = 0;
		for (unsigned t = 0; t < cnt; ++t) {
			int voff = (int)offsetof(c64_guest_context, v) + (int)(vregs[t] * 16u);
			b_put(b, rv_s(RV_STORE, 3, R_T6, tmps[ti++], voff));
			if (sz == 16u)
				b_put(b, rv_s(RV_STORE, 3, R_T6, tmps[ti++], voff + 8));
			else
				b_put(b, rv_s(RV_STORE, 3, R_T6, 0, voff + 8));
			b->zero_vreg &= ~(UINT32_C(1) << vregs[t]);
		}
	}
	if (h->address_mode == C64_ADDR_PRE || h->address_mode == C64_ADDR_POST) {
		int64_t wb = (int64_t)h->offset;
		unsigned cur_b = b_read_gpr_idx(b, base_idx, R_T0, true);
		unsigned wb_hr = rv_core[base_idx] ? rv_core[base_idx] : b->dyn_reg[base_idx];
		unsigned wb_dst = wb_hr ? wb_hr : R_T0;
		if (wb >= -2048 && wb <= 2047)
			b_addi(b, wb_dst, cur_b, (int)wb);
		else {
			rv_base_li(b, R_T1, (uint64_t)wb);
			b_alu(b, wb_dst, 0, cur_b, R_T1, 0);
		}
		if (rv_core[base_idx]) {
			b_mv(b, rv_core[base_idx], wb_dst);
		} else {
			if (b->dyn_reg[base_idx])
				b_mv(b, b->dyn_reg[base_idx], wb_dst);
			b_put(b, rv_s(RV_STORE, 3, R_T6, wb_dst, (int)(base_idx * 8u)));
		}
		if (!sp_wb_keep)
			*checked_gpr &= ~(UINT32_C(1) << base_idx);
		if (base_idx < 31u)
			*zero32_gpr &= ~(UINT32_C(1) << base_idx);
	}
}

void rv_base_emit_simd(rv_base *b, const c64_decoded *d, uint32_t i, uint32_t *checked_gpr,
					uint32_t *zero32_gpr, bool *has_store) {
	c64_helper h = {0};
	if (!c64_helper_classify(d->word, &h) || !rv_base_simd_supported(&h)) {
		b->ok = false;
		return;
	}
	c64_artifact *a = b->a;
	switch (h.id) {
	case C64_H_HINT:
		break;
	case C64_H_DMB:
	case C64_H_DSB:
	case C64_H_ISB:
		b_put(b, rv_fence(0x3, 0x3));
		break;
	case C64_H_READ_TLS:
		if (h.rd < 31u) {
			unsigned dst = rv_core[h.rd] ? rv_core[h.rd] : R_A0;
			b_put(b, rv_i(RV_LOAD, dst, 3, R_T6, offsetof(c64_guest_context, tpidr_el0)));
			b_write_gpr_idx(b, h.rd, dst);
			*checked_gpr &= ~(UINT32_C(1) << h.rd);
			*zero32_gpr &= ~(UINT32_C(1) << h.rd);
		}
		break;
	case C64_H_MOVI_D:
	case C64_H_MOVI_BYTE:
	case C64_H_MOVI_WORD: {
		uint64_t lo = 0;
		if (h.id == C64_H_MOVI_D) {
			uint32_t imm = c64_modified_immediate(h.word, 1);
			for (unsigned k = 0; k < 8u; ++k)
				if (imm & (1u << k))
					lo |= UINT64_C(0xff) << (8u * k);
		} else if (h.id == C64_H_MOVI_BYTE) {
			uint64_t bv = c64_modified_immediate(h.word, 1) & 0xffu;
			lo = bv * UINT64_C(0x0101010101010101);
		} else {
			uint32_t wv = c64_modified_immediate(h.word, 4);
			if (h.word & (1u << 29))
				wv = ~wv;
			lo = (uint64_t)wv | ((uint64_t)wv << 32);
		}
		int voff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		unsigned vr = 0;
		if (lo) {
			rv_base_li(b, R_T0, lo);
			vr = R_T0;
		}
		b_put(b, rv_s(RV_STORE, 3, R_T6, vr, voff));
		b_put(b, rv_s(RV_STORE, 3, R_T6, h.length == 16u ? vr : 0u, voff + 8));
		if (!lo)
			b->zero_vreg |= UINT32_C(1) << h.rd;
		else
			b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_FIMM: {
		unsigned imm = (h.word >> 13) & 255u;
		unsigned exp = (imm & 64u) ? (h.size == 4u ? 124u : 1020u) : (h.size == 4u ? 128u : 1024u);
		unsigned frac = h.size == 4u ? 23u : 52u;
		uint64_t sbit = h.size == 4u ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
		uint64_t val = ((imm & 128u) ? sbit : 0u) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
						((uint64_t)(imm & 15u) << (frac - 4u));
		int voff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		rv_base_li(b, R_T0, val);
		b_put(b, rv_s(RV_STORE, 3, R_T6, R_T0, voff));
		b_put(b, rv_s(RV_STORE, 3, R_T6, 0, voff + 8));
		b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_S_TO_W:
	case C64_H_D_TO_X:
	case C64_H_HIGH_TO_X: {
		int soff = (int)offsetof(c64_guest_context, v) + (int)(h.rn * 16u) +
					(h.id == C64_H_HIGH_TO_X ? 8 : 0);
		unsigned lf3 = h.id == C64_H_S_TO_W ? 6u : 3u;
		unsigned dst = (h.rd < 31u && rv_core[h.rd]) ? rv_core[h.rd] : R_T0;
		b_put(b, rv_i(RV_LOAD, dst, lf3, R_T6, soff));
		b_write_gpr_idx(b, h.rd, dst);
		if (h.rd < 31u) {
			*checked_gpr &= ~(UINT32_C(1) << h.rd);
			if (h.id == C64_H_S_TO_W)
				*zero32_gpr |= UINT32_C(1) << h.rd;
			else
				*zero32_gpr &= ~(UINT32_C(1) << h.rd);
		}
		break;
	}
	case C64_H_W_TO_S:
	case C64_H_X_TO_D:
	case C64_H_X_TO_HIGH: {
		unsigned sr = b_read_gpr_idx(b, h.rn, R_T0, false);
		int doff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		if (h.id == C64_H_X_TO_HIGH) {
			b_put(b, rv_s(RV_STORE, 3, R_T6, sr, doff + 8));
			if (sr)
				b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		} else {
			if (h.id == C64_H_W_TO_S && sr &&
				!(h.rn < 31u && (*zero32_gpr & (UINT32_C(1) << h.rn)) != 0)) {
				b_zext32(b, R_T0, sr);
				sr = R_T0;
			}
			b_put(b, rv_s(RV_STORE, 3, R_T6, sr, doff));
			b_put(b, rv_s(RV_STORE, 3, R_T6, 0, doff + 8));
			if (!sr)
				b->zero_vreg |= UINT32_C(1) << h.rd;
			else
				b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		}
		break;
	}
	case C64_H_INS_GPR: {
		unsigned sr = b_read_gpr_idx(b, h.rn, R_T0, false);
		int doff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u) +
					(int)(h.lane_index * h.size);
		unsigned f3 = h.size == 8u ? 3u : h.size == 4u ? 2u : h.size == 2u ? 1u : 0u;
		b_put(b, rv_s(RV_STORE, f3, R_T6, sr, doff));
		if (sr)
			b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_UMOV: {
		int soff = (int)offsetof(c64_guest_context, v) + (int)(h.rn * 16u) +
					(int)(h.lane_index * h.size);
		bool is_unsigned = (h.word & (1u << 12)) != 0;
		unsigned f3 = h.size == 8u ? 3u : h.size == 4u ? 2u : h.size == 2u ? 1u : 0u;
		unsigned lf3 = (h.size == 8u || !is_unsigned) ? f3 : (f3 + 4u);
		unsigned dst = (h.rd < 31u && rv_core[h.rd]) ? rv_core[h.rd] : R_T0;
		b_put(b, rv_i(RV_LOAD, dst, lf3, R_T6, soff));
		if (!is_unsigned && h.length == 8u)
			b_zext32(b, dst, dst);
		b_write_gpr_idx(b, h.rd, dst);
		if (h.rd < 31u) {
			*checked_gpr &= ~(UINT32_C(1) << h.rd);
			if (h.length == 8u || (is_unsigned && h.size <= 4u))
				*zero32_gpr |= UINT32_C(1) << h.rd;
			else
				*zero32_gpr &= ~(UINT32_C(1) << h.rd);
		}
		break;
	}
	case C64_H_VORR: {
		int soff = (int)offsetof(c64_guest_context, v) + (int)(h.rn * 16u);
		int doff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		if (b->zero_vreg & (UINT32_C(1) << h.rn)) {
			b_put(b, rv_s(RV_STORE, 3, R_T6, 0, doff));
			b_put(b, rv_s(RV_STORE, 3, R_T6, 0, doff + 8));
			b->zero_vreg |= UINT32_C(1) << h.rd;
			break;
		}
		b_put(b, rv_i(RV_LOAD, R_T0, 3, R_T6, soff));
		if (h.length == 16u) {
			b_put(b, rv_i(RV_LOAD, R_T1, 3, R_T6, soff + 8));
			b_put(b, rv_s(RV_STORE, 3, R_T6, R_T0, doff));
			b_put(b, rv_s(RV_STORE, 3, R_T6, R_T1, doff + 8));
		} else {
			b_put(b, rv_s(RV_STORE, 3, R_T6, R_T0, doff));
			b_put(b, rv_s(RV_STORE, 3, R_T6, 0, doff + 8));
		}
		b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_FMOV: {
		int soff = (int)offsetof(c64_guest_context, v) + (int)(h.rn * 16u);
		int doff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		b_put(b, rv_i(RV_LOAD, R_T0, h.size == 8u ? 3u : 6u, R_T6, soff));
		b_put(b, rv_s(RV_STORE, 3, R_T6, R_T0, doff));
		b_put(b, rv_s(RV_STORE, 3, R_T6, 0, doff + 8));
		b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_DUP: {
		unsigned sr = b_read_gpr_idx(b, h.rn, R_T0, false);
		int doff = (int)offsetof(c64_guest_context, v) + (int)(h.rd * 16u);
		if (h.size == 4u) {
			if (sr) {
				b_zext32(b, R_T0, sr);
				b_shli(b, R_T1, R_T0, 32);
				b_alu(b, R_T0, 6, R_T0, R_T1, 0);
				sr = R_T0;
			}
		}
		b_put(b, rv_s(RV_STORE, 3, R_T6, sr, doff));
		b_put(b, rv_s(RV_STORE, 3, R_T6, h.length == 16u ? sr : 0u, doff + 8));
		if (!sr)
			b->zero_vreg |= UINT32_C(1) << h.rd;
		else
			b->zero_vreg &= ~(UINT32_C(1) << h.rd);
		break;
	}
	case C64_H_LDR_LITERAL: {
		uint64_t addr = d->pc.value + h.offset;
		rv_base_li(b, R_A0, addr);
		unsigned abits = b_aperture_bits(b);
		uint64_t ap_size = UINT64_C(1) << abits;
		if (a->deopt_count >= C64_DEOPTS) {
			b->ok = false;
			return;
		}
		bool lit_hi = addr + h.size > ap_size || addr > UINT64_MAX - h.size;
		bool use_hi_win = lit_hi && b_use_hi_win(b);
		if (lit_hi && !use_hi_win) {
			b_srli(b, R_A4, R_A0, abits);
			if (b->guard_count >= 62u) {
				b->ok = false;
				return;
			}
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		}
		unsigned mem_r = R_A0;
		if (use_hi_win) {
			mem_r = b_emit_hi_win_addr(b, R_A0, i, *has_store);
		} else if (b_has(b, C64_BIASED)) {
			b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			b_alu(b, R_A4, 0, R_A4, R_A0, 0);
			mem_r = R_A4;
		}
		unsigned l_rd = (h.rd < 31u && rv_core[h.rd]) ? rv_core[h.rd] : R_T2;
		bool is_signed = (h.word >> 31) != 0;
		unsigned lf3 = h.size == 8u ? 3u : is_signed ? 2u : 6u;
		unsigned di = a->deopt_count++;
		b->deopt_had_store[di] = *has_store;
		a->deopts[di] = (c64_deopt){
			.offset = b_off(b),
			.instruction = i,
			.element = 0,
			.access = C64_ACCESS_READ,
			.size = h.size,
			.reason = C64_DEOPT_MEMORY,
			.resume = C64_RESUME_GUEST_FAULT,
			.frontier = C64_BEFORE_INSTRUCTION};
		b_put(b, rv_i(RV_LOAD, l_rd, lf3, mem_r, 0));
		b_write_gpr_idx(b, h.rd, l_rd);
		if (h.rd < 31u) {
			*checked_gpr &= ~(UINT32_C(1) << h.rd);
			if (h.size == 4u && !is_signed)
				*zero32_gpr |= UINT32_C(1) << h.rd;
			else
				*zero32_gpr &= ~(UINT32_C(1) << h.rd);
		}
		break;
	}
	case C64_H_V_SCALED:
	case C64_H_V_UNSCALED:
	case C64_H_V_INDEXED:
	case C64_H_V_PAIR:
		b_emit_v_mem(b, &h, i, checked_gpr, zero32_gpr, has_store);
		break;
	case C64_H_LDAR:
	case C64_H_STLR: {
		bool is_store = h.id == C64_H_STLR;
		unsigned sz = h.size;
		unsigned f3 = sz == 8u ? 3u : sz == 4u ? 2u : sz == 2u ? 1u : 0u;
		unsigned base_r = b_read_gpr_idx(b, h.rn, R_T0, true);
		unsigned abits = b_aperture_bits(b);
		bool checked = (*checked_gpr & (UINT32_C(1) << h.rn)) != 0;
		bool use_hi_win = !checked && b_use_hi_win(b);
		if (!checked && !use_hi_win) {
			b_srli(b, R_A4, base_r, abits);
			if (b->guard_count >= 62u) {
				b->ok = false;
				return;
			}
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
			if (b_has(b, C64_GUARD))
				*checked_gpr |= UINT32_C(1) << h.rn;
		}
		if (sz > 1u) {
			b_put(b, rv_i(RV_IMM, R_A4, 7, base_r, (int)sz - 1));
			if (b->guard_count >= 63u) {
				b->ok = false;
				return;
			}
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		}
		if (a->deopt_count >= C64_DEOPTS) {
			b->ok = false;
			return;
		}
		unsigned mem_r = base_r;
		if (use_hi_win) {
			mem_r = b_emit_hi_win_addr(b, base_r, i, *has_store);
		} else if (b_has(b, C64_BIASED)) {
			b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			b_alu(b, R_A4, 0, R_A4, base_r, 0);
			mem_r = R_A4;
		}
		unsigned di = a->deopt_count++;
		b->deopt_had_store[di] = *has_store;
		if (is_store) {
			unsigned v_r = b_read_gpr_idx(b, h.rd, R_T2, false);
			if (f3 >= 2u) {
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = 0,
					.access = C64_ACCESS_WRITE,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = C64_BEFORE_INSTRUCTION};
				b_put(b, rv_atomic(0, f3, mem_r, v_r, 1u, true, true));
			} else {
				b_put(b, rv_fence(0x3, 0x1)); /* fence rw, w */
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = 0,
					.access = C64_ACCESS_WRITE,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = C64_BEFORE_INSTRUCTION};
				b_put(b, rv_s(RV_STORE, f3, mem_r, v_r, 0));
				b_put(b, rv_fence(0x3, 0x3)); /* fence rw, rw (RCsc) */
			}
			*has_store = true;
		} else {
			unsigned l_rd = (h.rd < 31u && rv_core[h.rd]) ? rv_core[h.rd] : R_T2;
			unsigned lf3 = f3 == 3u ? 3u : (f3 + 4u);
			a->deopts[di] = (c64_deopt){
				.offset = b_off(b),
				.instruction = i,
				.element = 0,
				.access = C64_ACCESS_READ,
				.size = (uint8_t)sz,
				.reason = C64_DEOPT_MEMORY,
				.resume = C64_RESUME_GUEST_FAULT,
				.frontier = C64_BEFORE_INSTRUCTION};
			b_put(b, rv_i(RV_LOAD, l_rd, lf3, mem_r, 0));
			b_put(b, rv_fence(0x2, 0x3)); /* fence r, rw */
			b_write_gpr_idx(b, h.rd, l_rd);
			if (h.rd < 31u) {
				*checked_gpr &= ~(UINT32_C(1) << h.rd);
				if (sz <= 4u)
					*zero32_gpr |= UINT32_C(1) << h.rd;
				else
					*zero32_gpr &= ~(UINT32_C(1) << h.rd);
			}
		}
		break;
	}
	default:
		b->ok = false;
		break;
	}
}

void rv_base_emit_mem(rv_base *b, const c64_decoded *d, uint32_t i, bool sp_guarded,
					uint32_t *checked_gpr, uint32_t *adrp_gpr, uint32_t *zero32_gpr,
					bool *has_store) {
	c64_artifact *a = b->a;
	c64_opcode op = d->info->opcode;
	bool is_store = (d->info->effects & C64_EFFECT_WRITE) != 0;
	bool is_pair = d->info->form == C64_FORM_PAIR;
	bool is_signed = op == C64_OP_LDR_SIGNED || op == C64_OP_LDPSW;
	unsigned sz = d->access_bytes;
	unsigned f3 = sz == 8u ? 3u : sz == 4u ? 2u : sz == 2u ? 1u : 0u;
	unsigned base_idx = d->rn.role == C64_REG_SP ? 31u : (unsigned)d->rn.index;
	unsigned base_r = rv_base_read_reg(b, d->rn, R_T0);
	int64_t disp = d->address_mode == C64_ADDR_POST ? 0 : c64_displacement(&d->imm);
	unsigned ea_r = base_r;
	int load_disp = 0;
	bool guard_win = b_has(b, C64_GUARD);
	bool can_skip_guard = false;
	if (d->address_mode == C64_ADDR_REGISTER) {
		unsigned idx_r = rv_base_read_reg(b, d->rm, R_T1);
		if (b->has_zba && (d->extend == C64_UXTX || d->extend == C64_SXTX) &&
			d->amount >= 1u && d->amount <= 3u) {
			static const rv_scalar_op sh_ops[4] = {0, RV_SH1ADD, RV_SH2ADD, RV_SH3ADD};
			b_put(b, rv_scalar(sh_ops[d->amount], R_A0, idx_r, base_r));
		} else if (b->has_zba && d->extend == C64_UXTW && d->amount <= 3u) {
			static const rv_scalar_op sh_uw[4] = {
				RV_ADD_UW, RV_SH1ADD_UW, RV_SH2ADD_UW, RV_SH3ADD_UW};
			b_put(b, rv_scalar(sh_uw[d->amount], R_A0, idx_r, base_r));
		} else {
			idx_r = rv_base_apply_extend(b, idx_r, R_T1, d->extend, d->amount);
			b_alu(b, R_A0, 0, base_r, idx_r, 0);
		}
		ea_r = R_A0;
	} else if (!is_pair && disp >= -2048 && disp <= 2047) {
		load_disp = (int)disp;
		can_skip_guard = guard_win && (*checked_gpr & (UINT32_C(1) << base_idx)) != 0;
	} else if (is_pair && disp >= -2048 && disp + (int64_t)sz <= 2047) {
		if (d->rd.role == d->rn.role && d->rd.index == d->rn.index && !is_store) {
			b_addi(b, R_A0, base_r, (int)disp);
			ea_r = R_A0;
		} else {
			load_disp = (int)disp;
		}
		can_skip_guard = guard_win && (*checked_gpr & (UINT32_C(1) << base_idx)) != 0;
	} else if (disp >= 2048 && disp + (int64_t)(is_pair ? sz : 0u) <= 4087) {
		b_addi(b, R_A0, base_r, 2040);
		ea_r = R_A0;
		load_disp = (int)(disp - 2040);
		can_skip_guard = guard_win && base_idx < 31u &&
						(*adrp_gpr & (UINT32_C(1) << base_idx)) != 0 &&
						disp + (int64_t)(is_pair ? 2u * sz : sz) <= 4096;
	} else if (disp >= -4096 && disp < -2048 && disp + (int64_t)(is_pair ? sz : 0u) <= -1) {
		b_addi(b, R_A0, base_r, -2048);
		ea_r = R_A0;
		load_disp = (int)(disp + 2048);
	} else {
		rv_base_li(b, R_T1, (uint64_t)disp);
		b_alu(b, R_A0, 0, base_r, R_T1, 0);
		ea_r = R_A0;
	}
	unsigned abits = b_aperture_bits(b);
	bool sp_wb_keep = sp_guarded && base_idx == 31u;
	if (sp_wb_keep && (d->address_mode == C64_ADDR_PRE || d->address_mode == C64_ADDR_POST)) {
		int64_t wb = c64_displacement(&d->imm);
		if (wb > 0 || wb < -32768) {
			if (wb >= -2048 && wb <= 2047) {
				b_addi(b, R_A4, base_r, (int)wb);
			} else {
				rv_base_li(b, R_T1, (uint64_t)wb);
				b_alu(b, R_A4, 0, base_r, R_T1, 0);
			}
			b_emit_sp_guard(b, R_A4, i, *has_store);
		}
	}
	bool use_hi_win = !can_skip_guard && b_use_hi_win(b);
	if (!can_skip_guard && !use_hi_win) {
		unsigned chk_r = (guard_win && ea_r == base_r && disp >= -2048 && disp <= 2047)
							? base_r : ea_r;
		if (!guard_win && load_disp) {
			b_addi(b, R_A0, ea_r, load_disp);
			ea_r = R_A0;
			load_disp = 0;
			chk_r = R_A0;
		}
		b_srli(b, R_A4, chk_r, abits);
		if (b->guard_count >= 62u) {
			b->ok = false;
			return;
		}
		b->guards[b->guard_count++] =
			(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		if (!guard_win && sz > 1u) {
			b_addi(b, R_A4, ea_r, (int)(is_pair ? 2u * sz - 1u : sz - 1u));
			b_srli(b, R_A4, R_A4, abits);
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
		}
		if (guard_win && chk_r == base_r && d->address_mode != C64_ADDR_REGISTER)
			*checked_gpr |= UINT32_C(1) << base_idx;
	}
	if (b_has(b, C64_STRICT_ALIGN) && sz > 1u) {
		unsigned a_chk = ea_r;
		if (load_disp & ((int)sz - 1)) {
			b_addi(b, R_A4, ea_r, load_disp);
			a_chk = R_A4;
		}
		b_put(b, rv_i(RV_IMM, R_A4, 7, a_chk, (int)sz - 1));
		if (b->guard_count >= 63u) {
			b->ok = false;
			return;
		}
		b->guards[b->guard_count++] =
			(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), i, *has_store};
	}
	unsigned mem_r = ea_r;
	if (use_hi_win) {
		mem_r = b_emit_hi_win_addr(b, ea_r, i, *has_store);
	} else if (b_has(b, C64_BIASED)) {
		b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, bias)));
		b_alu(b, R_A4, 0, R_A4, ea_r, 0);
		mem_r = R_A4;
	}
	const c64_register regs[2] = {d->rd, d->rt2};
	unsigned transfers = is_pair ? 2u : 1u;
	if (!is_store && is_pair) {
		if (a->deopt_count + 2u > C64_DEOPTS) {
			b->ok = false;
			return;
		}
		unsigned lf3 = (f3 == 3u || is_signed) ? f3 : (f3 + 4u);
		unsigned dst1 = rv_base_dst_reg(b, regs[1], R_A3);
		bool direct1 = dst1 && dst1 != R_A3 && dst1 != mem_r && dst1 != R_T2 &&
						!(is_signed && regs[1].width == 32) &&
						!(regs[0].role == C64_REG_GPR && regs[1].role == C64_REG_GPR &&
						regs[0].index == regs[1].index) &&
						!(d->address_mode != C64_ADDR_SCALED &&
						d->address_mode != C64_ADDR_UNSCALED &&
						regs[1].role == d->rn.role && regs[1].index == d->rn.index);
		unsigned tmp_r[2] = {R_T2, direct1 ? dst1 : R_A3};
		for (unsigned t = 0; t < 2u; ++t) {
			int toff = load_disp + (int)(t * sz);
			unsigned di = a->deopt_count++;
			b->deopt_had_store[di] = *has_store;
			a->deopts[di] = (c64_deopt){
				.offset = b_off(b),
				.instruction = i,
				.element = t,
				.access = C64_ACCESS_READ,
				.size = (uint8_t)sz,
				.reason = C64_DEOPT_MEMORY,
				.resume = C64_RESUME_GUEST_FAULT,
				.frontier = t ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
			b_put(b, rv_i(RV_LOAD, tmp_r[t], lf3, mem_r, toff));
		}
		for (unsigned t = 0; t < 2u; ++t) {
			rv_base_write_reg(b, regs[t], tmp_r[t], is_signed && regs[t].width == 32);
			if (regs[t].role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << regs[t].index;
				*checked_gpr &= ~bit;
				if (regs[t].width == 32 || (!is_signed && sz <= 4u))
					*zero32_gpr |= bit;
				else
					*zero32_gpr &= ~bit;
			}
		}
	} else {
		for (unsigned t = 0; t < transfers; ++t) {
			if (a->deopt_count >= C64_DEOPTS) {
				b->ok = false;
				return;
			}
			int toff = load_disp + (int)(t * sz);
			unsigned di = a->deopt_count++;
			b->deopt_had_store[di] = *has_store;
			if (is_store) {
				unsigned v_r = rv_base_read_reg(b, regs[t], R_T2);
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = t,
					.access = C64_ACCESS_WRITE,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = t ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
				b_put(b, rv_s(RV_STORE, f3, mem_r, v_r, toff));
				*has_store = true;
			} else {
				unsigned l_dst = rv_base_dst_reg(b, regs[t], R_A3);
				unsigned l_rd = l_dst ? l_dst : R_A3;
				unsigned lf3 = (f3 == 3u || is_signed) ? f3 : (f3 + 4u);
				a->deopts[di] = (c64_deopt){
					.offset = b_off(b),
					.instruction = i,
					.element = t,
					.access = C64_ACCESS_READ,
					.size = (uint8_t)sz,
					.reason = C64_DEOPT_MEMORY,
					.resume = C64_RESUME_GUEST_FAULT,
					.frontier = t ? C64_AFTER_ELEMENT : C64_BEFORE_INSTRUCTION};
				b_put(b, rv_i(RV_LOAD, l_rd, lf3, mem_r, toff));
				rv_base_write_reg(b, regs[t], l_rd, is_signed && regs[t].width == 32);
				if (regs[t].role == C64_REG_GPR) {
					uint32_t bit = UINT32_C(1) << regs[t].index;
					*checked_gpr &= ~bit;
					if (regs[t].width == 32 || (!is_signed && sz <= 4u))
						*zero32_gpr |= bit;
					else
						*zero32_gpr &= ~bit;
				}
			}
		}
	}
	if (d->address_mode == C64_ADDR_PRE || d->address_mode == C64_ADDR_POST) {
		int64_t wb = c64_displacement(&d->imm);
		unsigned cur_b = rv_base_read_reg(b, d->rn, R_T0);
		unsigned wb_dst = rv_base_dst_reg(b, d->rn, R_T0);
		if (wb >= -2048 && wb <= 2047)
			b_addi(b, wb_dst, cur_b, (int)wb);
		else {
			rv_base_li(b, R_T1, (uint64_t)wb);
			b_alu(b, wb_dst, 0, cur_b, R_T1, 0);
		}
		rv_base_write_reg(b, d->rn, wb_dst, false);
		if (!sp_wb_keep)
			*checked_gpr &= ~(UINT32_C(1) << base_idx);
		if (base_idx < 31u)
			*zero32_gpr &= ~(UINT32_C(1) << base_idx);
	}
}
