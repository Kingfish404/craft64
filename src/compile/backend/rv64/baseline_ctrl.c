#include "compile/backend/rv64/baseline.h"
#include <string.h>

void rv_base_li(rv_base *b, unsigned rd, uint64_t value) {
	if (!value) {
		b_mv(b, rd, 0);
		return;
	}
	int64_t s = (int64_t)value;
	if (s >= -2048 && s <= 2047) {
		b_addi(b, rd, 0, (int)s);
		return;
	}
	if (s == (int64_t)(int32_t)value) {
		int32_t lo = (int32_t)((value + 0x800u) & 0xfffu) - 0x800;
		uint32_t hi = (uint32_t)((int32_t)value - lo) >> 12;
		b_put(b, rv_u(RV_LUI, rd, hi & 0xfffffu));
		if (lo)
			b_put(b, rv_i(RV_IMMW, rd, 0, rd, lo));
		return;
	}
	if ((value & (value - 1u)) == 0) {
		unsigned bit = (unsigned)__builtin_ctzll(value);
		if (b->has_zbs) {
			b_put(b, rv_scalar(RV_BSETI, rd, 0, bit));
		} else {
			b_addi(b, rd, 0, 1);
			b_shli(b, rd, rd, bit);
		}
		return;
	}
	unsigned tz = (unsigned)__builtin_ctzll(value);
	if (tz) {
		int64_t sh = s >> tz;
		if (sh >= -2048 && sh <= 2047) {
			b_addi(b, rd, 0, (int)sh);
			b_shli(b, rd, rd, tz);
			return;
		}
		uint64_t ush = value >> tz;
		if (ush <= 2047u) {
			b_addi(b, rd, 0, (int)ush);
			b_shli(b, rd, rd, tz);
			return;
		}
	}
	if (b->has_zbs) {
		uint64_t inv = ~value;
		if (inv && (inv & (inv - 1u)) == 0) {
			b_addi(b, rd, 0, -1);
			b_put(b, rv_scalar(RV_BCLRI, rd, rd, (unsigned)__builtin_ctzll(inv)));
			return;
		}
	}
	uint64_t hi = (value + 0x800u) >> 12;
	int lo = (int)((value + 0x800u) & 0xfffu) - 0x800;
	rv_base_li(b, rd, hi);
	b_shli(b, rd, rd, 12);
	if (lo)
		b_addi(b, rd, rd, lo);
}

unsigned rv_base_read_reg(rv_base *b, c64_register r, unsigned scratch) {
	if (r.role == C64_REG_ZR || r.role == C64_REG_NONE)
		return 0;
	unsigned idx = r.role == C64_REG_SP ? 31u : (unsigned)r.index;
	unsigned hr = rv_core[idx] ? rv_core[idx] : b->dyn_reg[idx];
	if (hr)
		return hr;
	b_put(b, rv_i(RV_LOAD, scratch, 3, R_T6, (int)(idx * 8u)));
	return scratch;
}

unsigned rv_base_dst_reg(const rv_base *b, c64_register r, unsigned scratch) {
	if (r.role == C64_REG_ZR || r.role == C64_REG_NONE)
		return 0;
	unsigned idx = r.role == C64_REG_SP ? 31u : (unsigned)r.index;
	unsigned hr = rv_core[idx] ? rv_core[idx] : b->dyn_reg[idx];
	return hr ? hr : scratch;
}

void rv_base_write_reg(rv_base *b, c64_register r, unsigned val, bool needs_zext32) {
	if (r.role == C64_REG_ZR || r.role == C64_REG_NONE)
		return;
	unsigned idx = r.role == C64_REG_SP ? 31u : (unsigned)r.index;
	unsigned hr = rv_core[idx];
	unsigned dr = hr ? 0u : b->dyn_reg[idx];
	if (r.width == 32 && needs_zext32) {
		unsigned dst = hr ? hr : (dr ? dr : val);
		if (!dst)
			dst = R_A0;
		b_zext32(b, dst, val);
		val = dst;
	}
	if (hr) {
		b_mv(b, hr, val);
	} else {
		if (dr) {
			b_mv(b, dr, val);
			if (b->cur_skip_wt)
				return;
		}
		b_put(b, rv_s(RV_STORE, 3, R_T6, val, (int)(idx * 8u)));
	}
}

void rv_base_defer_flags(rv_base *b, bool is_logic, bool is_sub, bool word, unsigned a, unsigned c,
						bool skip_store, bool a_z32, bool c_z32) {
	if (!is_logic && is_sub && word) {
		unsigned az = a;
		if (!a_z32) {
			b_zext32(b, R_A3, a);
			az = R_A3;
		}
		unsigned cz = 0u;
		if (c) {
			if (c_z32) {
				cz = c;
			} else {
				b_zext32(b, R_A4, c);
				cz = R_A4;
			}
		}
		if (!skip_store) {
			b_put(b, rv_s(RV_STORE, 3, R_FRAME, az, offsetof(c64_native_frame, flag_kind)));
			b_put(b, rv_s(RV_STORE, 3, R_FRAME, cz, offsetof(c64_native_frame, flag_right)));
		}
		return;
	}
	if (skip_store)
		return;
	int kind = is_logic ? (word ? RV_FLAGS_LOGIC_W : RV_FLAGS_LOGIC_X)
				: is_sub ? RV_FLAGS_SUB_X : (word ? RV_FLAGS_ADD_W : RV_FLAGS_ADD_X);
	b_put(b, rv_s(RV_STORE, 3, R_FRAME, a, offsetof(c64_native_frame, flag_left)));
	if (!is_logic)
		b_put(b, rv_s(RV_STORE, 3, R_FRAME, c, offsetof(c64_native_frame, flag_right)));
	b_addi(b, R_A4, 0, kind);
	b_put(b, rv_s(RV_STORE, 3, R_FRAME, R_A4, offsetof(c64_native_frame, flag_kind)));
}

static void b_extract_bit(rv_base *b, unsigned dst, unsigned src, unsigned idx) {
	if (b->has_zbs) {
		b_put(b, rv_scalar(RV_BEXTI, dst, src, idx));
		return;
	}
	b_srli(b, dst, src, idx);
	b_put(b, rv_i(RV_IMM, dst, 7, dst, 1));
}

/* Evaluate packed ctx->nzcv into 0/1 in R_A3. Clobbers R_T0, R_T1, R_A3. */
static void b_packed_cond_bool(rv_base *b, c64_condition cond) {
	if (cond >= C64_AL) {
		b_addi(b, R_A3, 0, 1);
		return;
	}
	b_put(b, rv_i(RV_LOAD, R_T0, 6, R_T6, offsetof(c64_guest_context, nzcv)));
	bool invert = (cond & 1u) != 0;
	switch ((unsigned)cond / 2u) {
	case 0: b_extract_bit(b, R_A3, R_T0, 30); break;
	case 1: b_extract_bit(b, R_A3, R_T0, 29); break;
	case 2: b_srli(b, R_A3, R_T0, 31); break;
	case 3: b_extract_bit(b, R_A3, R_T0, 28); break;
	case 4:
		b_extract_bit(b, R_A3, R_T0, 29);
		b_extract_bit(b, R_T1, R_T0, 30);
		b_alu(b, R_A3, 3, R_T1, R_A3, 0);
		break;
	default:
		b_shli(b, R_A3, R_T0, 3);
		b_alu(b, R_A3, 4, R_A3, R_T0, 0);
		if (cond == C64_GT || cond == C64_LE) {
			b_shli(b, R_T1, R_T0, 1);
			b_alu(b, R_A3, 6, R_A3, R_T1, 0);
		}
		b_put(b, rv_i(RV_IMMW, R_A3, 5, R_A3, 31));
		invert = !invert;
		break;
	}
	if (invert)
		b_put(b, rv_i(RV_IMM, R_A3, 4, R_A3, 1));
}

static void b_ensure_packed(rv_base *b, rv_base_flags *fs) {
	if (!fs->valid || !fs->packed) {
		b_tramp_call(b, R_T1, RV_RESOLVE_FLAGS);
		*fs = (rv_base_flags){.valid = true, .packed = true};
	}
}

bool rv_base_cond_branch_ops(rv_base *b, rv_base_flags *fs, c64_condition cond, unsigned *out_f3,
							unsigned *out_l, unsigned *out_r) {
	if (cond >= C64_AL) {
		*out_f3 = 0;
		*out_l = 0;
		*out_r = 0;
		return true;
	}
	if (!fs->valid || fs->packed ||
		(!fs->is_logic && (cond == C64_VS || cond == C64_VC)) ||
		(!fs->is_logic && !fs->is_sub && cond != C64_EQ && cond != C64_NE &&
		cond != C64_MI && cond != C64_PL)) {
		b_ensure_packed(b, fs);
		b_packed_cond_bool(b, cond);
		*out_f3 = 1;
		*out_l = R_A3;
		*out_r = 0;
		return true;
	}
	if (fs->is_logic) {
		if (cond == C64_CS || cond == C64_HI || cond == C64_VS) {
			*out_f3 = 1;
			*out_l = 0;
			*out_r = 0;
			return true;
		}
		if (cond == C64_CC || cond == C64_LS || cond == C64_VC) {
			*out_f3 = 0;
			*out_l = 0;
			*out_r = 0;
			return true;
		}
		unsigned l_r;
		if (fs->in_regs) {
			l_r = fs->reg_a;
			if (fs->word) {
				b_sext32(b, R_T0, l_r);
				l_r = R_T0;
			}
		} else {
			b_put(b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
			if (fs->word)
				b_sext32(b, R_T0, R_T0);
			l_r = R_T0;
		}
		switch (cond) {
		case C64_EQ: *out_f3 = 0; *out_l = l_r; *out_r = 0; return true;
		case C64_NE: *out_f3 = 1; *out_l = l_r; *out_r = 0; return true;
		case C64_MI:
		case C64_LT: *out_f3 = 4; *out_l = l_r; *out_r = 0; return true;
		case C64_PL:
		case C64_GE: *out_f3 = 5; *out_l = l_r; *out_r = 0; return true;
		case C64_GT: *out_f3 = 4; *out_l = 0; *out_r = l_r; return true;
		case C64_LE: *out_f3 = 5; *out_l = 0; *out_r = l_r; return true;
		default: return false;
		}
	}
	if (!fs->is_sub) {
		unsigned la, rb;
		if (fs->in_regs) {
			la = fs->reg_a;
			rb = fs->reg_b;
		} else {
			b_put(b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
			b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
			la = R_T0;
			rb = R_T1;
		}
		if (fs->word)
			b_aluw(b, R_T0, 0, la, rb, 0);
		else
			b_alu(b, R_T0, 0, la, rb, 0);
		*out_l = R_T0;
		*out_r = 0;
		*out_f3 = cond == C64_EQ ? 0u : cond == C64_NE ? 1u : cond == C64_MI ? 4u : 5u;
		return true;
	}
	/* SUBS/CMP */
	unsigned la, rb;
	if (fs->in_regs) {
		la = fs->reg_a;
		rb = fs->reg_b;
	} else if (fs->word) {
		b_put(b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_kind)));
		b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
		la = R_T0;
		rb = R_T1;
	} else {
		b_put(b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, flag_left)));
		b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, flag_right)));
		la = R_T0;
		rb = R_T1;
	}
	if (cond == C64_MI || cond == C64_PL) {
		if (fs->word)
			b_aluw(b, R_T0, 0, la, rb, 32);
		else
			b_alu(b, R_T0, 0, la, rb, 32);
		if (fs->reg_a == R_T0 || fs->reg_b == R_T0)
			fs->in_regs = false;
		*out_f3 = cond == C64_MI ? 4u : 5u;
		*out_l = R_T0;
		*out_r = 0;
		return true;
	}
	if (fs->word && cond >= C64_GE && cond <= C64_LE) {
		b_sext32(b, R_T0, la);
		if (rb)
			b_sext32(b, R_T1, rb);
		if (fs->reg_a == R_T0 || fs->reg_a == R_T1 || fs->reg_b == R_T0 || fs->reg_b == R_T1)
			fs->in_regs = false;
		la = R_T0;
		if (rb)
			rb = R_T1;
	}
	switch (cond) {
	case C64_EQ: *out_f3 = 0; *out_l = la; *out_r = rb; return true;
	case C64_NE: *out_f3 = 1; *out_l = la; *out_r = rb; return true;
	case C64_CS: *out_f3 = 7; *out_l = la; *out_r = rb; return true;
	case C64_CC: *out_f3 = 6; *out_l = la; *out_r = rb; return true;
	case C64_HI: *out_f3 = 6; *out_l = rb; *out_r = la; return true;
	case C64_LS: *out_f3 = 7; *out_l = rb; *out_r = la; return true;
	case C64_GE: *out_f3 = 5; *out_l = la; *out_r = rb; return true;
	case C64_LT: *out_f3 = 4; *out_l = la; *out_r = rb; return true;
	case C64_GT: *out_f3 = 4; *out_l = rb; *out_r = la; return true;
	case C64_LE: *out_f3 = 5; *out_l = rb; *out_r = la; return true;
	default: return false;
	}
}

bool rv_base_cond_bool(rv_base *b, rv_base_flags *fs, c64_condition cond) {
	if (cond >= C64_AL) {
		b_addi(b, R_A3, 0, 1);
		return true;
	}
	if (!fs->valid || fs->packed ||
		(!fs->is_logic && (cond == C64_VS || cond == C64_VC)) ||
		(!fs->is_logic && !fs->is_sub && cond != C64_EQ && cond != C64_NE &&
		cond != C64_MI && cond != C64_PL)) {
		b_ensure_packed(b, fs);
		b_packed_cond_bool(b, cond);
		return true;
	}
	unsigned f3, l, r;
	if (!rv_base_cond_branch_ops(b, fs, cond, &f3, &l, &r))
		return false;
	if (l == 0 && r == 0) {
		b_addi(b, R_A3, 0, f3 == 0 ? 1 : 0);
		return true;
	}
	switch (f3) {
	case 0:
		if (r) {
			b_alu(b, R_A3, 4, l, r, 0);
			b_put(b, rv_i(RV_IMM, R_A3, 3, R_A3, 1));
		} else
			b_put(b, rv_i(RV_IMM, R_A3, 3, l, 1));
		return true;
	case 1:
		if (r) {
			b_alu(b, R_A3, 4, l, r, 0);
			b_alu(b, R_A3, 3, 0, R_A3, 0);
		} else
			b_alu(b, R_A3, 3, 0, l, 0);
		return true;
	case 4: b_alu(b, R_A3, 2, l, r, 0); return true;
	case 5:
		b_alu(b, R_A3, 2, l, r, 0);
		b_put(b, rv_i(RV_IMM, R_A3, 4, R_A3, 1));
		return true;
	case 6: b_alu(b, R_A3, 3, l, r, 0); return true;
	case 7:
		b_alu(b, R_A3, 3, l, r, 0);
		b_put(b, rv_i(RV_IMM, R_A3, 4, R_A3, 1));
		return true;
	default: return false;
	}
}

unsigned rv_base_apply_shift(rv_base *b, unsigned src, unsigned scratch, c64_shift sh, unsigned amt,
							bool word, bool need_zext) {
	if (!amt)
		return src;
	if (word) {
		switch (sh) {
		case C64_SHIFT_LSL:
			b_put(b, rv_i(RV_IMMW, scratch, 1, src, (int)amt));
			if (need_zext)
				b_zext32(b, scratch, scratch);
			return scratch;
		case C64_SHIFT_LSR:
			b_put(b, rv_i(RV_IMMW, scratch, 5, src, (int)amt));
			return scratch;
		case C64_SHIFT_ASR:
			b_put(b, rv_i(RV_IMMW, scratch, 5, src, (int)(amt | 1024u)));
			if (need_zext)
				b_zext32(b, scratch, scratch);
			return scratch;
		case C64_SHIFT_ROR:
			if (b->has_zbb) {
				b_put(b, rv_scalar(RV_RORIW, scratch, src, amt));
				if (need_zext)
					b_zext32(b, scratch, scratch);
			} else {
				b_put(b, rv_i(RV_IMMW, scratch, 5, src, (int)amt));
				b_put(b, rv_i(RV_IMMW, R_A4, 1, src, (int)(32u - amt)));
				b_alu(b, scratch, 6, scratch, R_A4, 0);
				if (need_zext)
					b_zext32(b, scratch, scratch);
			}
			return scratch;
		}
	} else {
		switch (sh) {
		case C64_SHIFT_LSL: b_shli(b, scratch, src, amt); return scratch;
		case C64_SHIFT_LSR: b_srli(b, scratch, src, amt); return scratch;
		case C64_SHIFT_ASR: b_srai(b, scratch, src, amt); return scratch;
		case C64_SHIFT_ROR:
			if (b->has_zbb) {
				b_put(b, rv_scalar(RV_RORI, scratch, src, amt));
			} else {
				b_srli(b, scratch, src, amt);
				b_shli(b, R_A4, src, 64u - amt);
				b_alu(b, scratch, 6, scratch, R_A4, 0);
			}
			return scratch;
		}
	}
	return src;
}

unsigned rv_base_apply_extend(rv_base *b, unsigned src, unsigned scratch, c64_extend ext,
							unsigned amt) {
	switch (ext) {
	case C64_UXTB: b_put(b, rv_i(RV_IMM, scratch, 7, src, 255)); break;
	case C64_UXTH:
		if (b->has_zbb)
			b_put(b, rv_scalar(RV_ZEXT_H, scratch, src, 0));
		else {
			b_shli(b, scratch, src, 48);
			b_srli(b, scratch, scratch, 48);
		}
		break;
	case C64_UXTW:
		if (amt && b->has_zba) {
			b_put(b, rv_scalar(RV_SLLI_UW, scratch, src, amt));
			return scratch;
		}
		b_zext32(b, scratch, src);
		break;
	case C64_UXTX:
	case C64_SXTX:
		if (!amt)
			return src;
		b_mv(b, scratch, src);
		break;
	case C64_SXTB:
		if (b->has_zbb)
			b_put(b, rv_scalar(RV_SEXT_B, scratch, src, 0));
		else {
			b_shli(b, scratch, src, 56);
			b_srai(b, scratch, scratch, 56);
		}
		break;
	case C64_SXTH:
		if (b->has_zbb)
			b_put(b, rv_scalar(RV_SEXT_H, scratch, src, 0));
		else {
			b_shli(b, scratch, src, 48);
			b_srai(b, scratch, scratch, 48);
		}
		break;
	case C64_SXTW: b_sext32(b, scratch, src); break;
	}
	if (amt)
		b_shli(b, scratch, scratch, amt);
	return scratch;
}

void rv_base_emit_inline_link(rv_base *b, uint64_t target, unsigned kind, uint32_t retired) {
	if (b->a->link_count >= C64_LINKS) {
		b->ok = false;
		return;
	}
	unsigned idx = b->a->link_count++;
	b->links[idx].has_irq_miss = false;
	if (b_has(b, C64_ASYNC_IRQ) && target <= b->r->key.pc.value) {
		b->links[idx].irq_miss = b_edge(b, rv_b(0, R_T3, 0, 0));
		b->links[idx].has_irq_miss = true;
	}
	uint32_t off = b_off(b);
	b->a->links[idx] = (c64_direct_link){.target = {target}, .address = off, .jump = off};
	b->links[idx].is_call = false;
	b->links[idx].kind = kind;
	b->links[idx].retired = retired;
	b_put(b, rv_u(RV_AUIPC, R_T1, 0));
	b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
	b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
}

void rv_base_emit_call(rv_base *b, c64_direct_link *direct_link, uint64_t expected, uint32_t retired) {
	if (b->a->link_count >= C64_LINKS) {
		b->ok = false;
		return;
	}
	b->has_call = true;
	b->call_push = b_off(b);
	b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, offsetof(c64_native_frame, floor)));
	b->call_full = b_edge(b, rv_b(0, R_SP, R_A4, 0));
	b_addi(b, R_SP, R_SP, -16);
	b_put(b, rv_s(RV_STORE, 3, R_SP, R_RA, 0));
	b_put(b, rv_s(RV_STORE, 3, R_SP, rv_core[30], 8));
	if (direct_link) {
		unsigned idx = (unsigned)(direct_link - b->a->links);
		direct_link->address = direct_link->jump = b_off(b);
		b->links[idx].dispatch = b_edge(b, rv_j(R_RA, 0));
	} else {
		b_put(b, rv_i(RV_JALR, R_RA, 0, R_T2, 0));
	}
	b_put(b, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
	b_put(b, rv_i(RV_LOAD, R_T1, 3, R_SP, 8));
	b_addi(b, R_SP, R_SP, 16);
	b->call_mismatch = b_edge(b, rv_b(1, R_A1, R_T1, 0));
	rv_base_emit_inline_link(b, expected, C64_EXIT_BRANCH, retired);
}

static void b_emit_pic_mega(rv_base *b, bool is_call) {
	b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
	b_shli(b, R_T0, R_A1, 64 - 2 * RV_CHAIN_SET_BITS - 2);
	b_shli(b, R_T2, R_A1, 64 - RV_CHAIN_SET_BITS - 2);
	b_alu(b, R_T2, 4, R_T2, R_T0, 0);
	b_srli(b, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS);
	b_shli(b, R_T2, R_T2, RV_CHAIN_SET_SHIFT);
	b_alu(b, R_T1, 0, R_T1, R_T2, 0);
	b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, pc)));
	b->has_pic_probe = true;
	b->pic_probe = b_edge(b, rv_b(1, R_T2, R_A1, 0));
	b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	b->pic_resume = b_off(b);
	b->pic_miss = b_edge(b, rv_b(0, R_T2, 0, 0));
	if (is_call)
		b_bind(b, b_edge(b, rv_j(0, 0)), b->pic_hit);
	else
		b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
}

void rv_base_emit_indirect(rv_base *b, bool is_call, uint64_t expected, uint32_t retired) {
	if (b_has(b, C64_OPEN_BUDGET | C64_SINGLE_PIC) &&
		b->a->link_count + (is_call ? 2u : 1u) <= C64_LINKS) {
		b->has_pic = true;
		b->pic_is_call = is_call;
		if (b_has(b, C64_ASYNC_IRQ)) {
			b->pic_irq_miss = b_edge(b, rv_b(0, R_T3, 0, 0));
			b->has_pic_irq = true;
		}
		unsigned pidx = b->a->link_count++;
		uint32_t pic_off = b_off(b);
		b_put(b, rv_u(RV_AUIPC, R_T1, 0));
		b_put(b, rv_i(RV_IMM, R_T1, 0, R_T1, 0));
		b_put(b, rv_i(RV_LOAD, R_T0, 3, R_T1, 16));
		uint32_t miss0 = b_edge(b, rv_b(1, R_T0, R_A1, 0));
		b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, 8));
		b->pic_hit = b_off(b);
		if (is_call)
			rv_base_emit_call(b, nullptr, expected, retired);
		else
			b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
		b_bind(b, miss0, b_off(b));
		b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, 32));
		b->pic_refill = b_edge(b, rv_b(1, R_T2, R_A1, 0));
		b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, 24));
		if (is_call)
			b_bind(b, b_edge(b, rv_j(0, 0)), b->pic_hit);
		else
			b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
		if (!b_has(b, C64_ASYNC_IRQ) && is_call) {
			b->pic_cold_mega = true;
			b->pic_link_idx = pidx;
			b->a->links[pidx] = (c64_direct_link){
				.target = {UINT64_MAX}, .address = pic_off, .check = pic_off, .jump = pic_off};
			return;
		}
		uint32_t mega_off = b_off(b);
		b->pic_mega = mega_off;
		b->a->links[pidx] = (c64_direct_link){
			.target = {UINT64_MAX}, .address = pic_off, .check = mega_off, .jump = pic_off};
		b_emit_pic_mega(b, is_call);
		return;
	}
	b->has_pic = true;
	b->pic_is_call = is_call;
	b->pic_refill = UINT32_MAX;
	if (b_has(b, C64_ASYNC_IRQ)) {
		b->pic_irq_miss = b_edge(b, rv_b(0, R_T3, 0, 0));
		b->has_pic_irq = true;
	}
	b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, table)));
	b_shli(b, R_T0, R_A1, 64 - 2 * RV_CHAIN_SET_BITS - 2);
	b_shli(b, R_T2, R_A1, 64 - RV_CHAIN_SET_BITS - 2);
	b_alu(b, R_T2, 4, R_T2, R_T0, 0);
	b_srli(b, R_T2, R_T2, 64 - RV_CHAIN_SET_BITS);
	b_shli(b, R_T2, R_T2, RV_CHAIN_SET_SHIFT);
	b_alu(b, R_T1, 0, R_T1, R_T2, 0);
	b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, pc)));
	b->has_pic_probe = true;
	b->pic_probe = b_edge(b, rv_b(1, R_T2, R_A1, 0));
	b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, offsetof(c64_chain_entry, entry)));
	b->pic_resume = b_off(b);
	b->pic_miss = b_edge(b, rv_b(0, R_T2, 0, 0));
	if (is_call)
		rv_base_emit_call(b, nullptr, expected, retired);
	else
		b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
}

void rv_base_emit_cold_stubs(rv_base *b, const c64_decoded *insns, uint32_t n) {
	c64_artifact *a = b->a;
	const c64_block_key *k = &b->r->key;
	bool split = !b_has(b, C64_ASYNC_IRQ);
	for (unsigned s = 0; s < b->side_count && b->ok; ++s) {
		b_bind(b, b->sides[s].branch, b_off(b));
		if (b->sides[s].spill_flags)
			rv_base_defer_flags(b, b->sides[s].fs.is_logic, b->sides[s].fs.is_sub,
								b->sides[s].fs.word, b->sides[s].fs.reg_a, b->sides[s].fs.reg_b,
								false, true, true);
		if (b->sides[s].had_store)
			b_addi(b, R_T4, R_T4, 1);
		rv_base_emit_inline_link(b, b->sides[s].target, C64_EXIT_BRANCH, b->sides[s].retired);
	}
	/* Emit 1-word JAL trampolines before cold_offset so every bulky cold stub
		moves out of the hot L1I region without any C64_RELOC_BRANCH crossing cold_offset. */
	uint32_t tier_j = UINT32_MAX, cmis_j = UINT32_MAX, cfull_j = UINT32_MAX;
	uint32_t pref_j = UINT32_MAX, pprb_j = UINT32_MAX, pmis_j = UINT32_MAX, mega_j = UINT32_MAX;
	uint32_t guard_j[64];
	unsigned uniq_g[64];
	unsigned uniq_count = 0;
	if (split) {
		if (b->has_tier_up) {
			b_bind(b, b->tier_up_br, b_off(b));
			tier_j = b_edge(b, rv_j(0, 0));
		}
		if (b->has_call) {
			b_bind(b, b->call_mismatch, b_off(b));
			cmis_j = b_edge(b, rv_j(0, 0));
			b_bind(b, b->call_full, b_off(b));
			cfull_j = b_edge(b, rv_j(0, 0));
		}
		if (b->has_pic) {
			if (b->pic_refill != UINT32_MAX) {
				b_bind(b, b->pic_refill, b_off(b));
				pref_j = b_edge(b, rv_j(0, 0));
			}
			if (b->pic_cold_mega) {
				a->links[b->pic_link_idx].check = b_off(b);
				mega_j = b_edge(b, rv_j(0, 0));
			} else {
				if (b->has_pic_probe) {
					b_bind(b, b->pic_probe, b_off(b));
					pprb_j = b_edge(b, rv_j(0, 0));
				}
				if (b->pic_miss < a->reloc_count && a->relocs[b->pic_miss].kind == C64_RELOC_JAL) {
					pmis_j = b->pic_miss;
				} else {
					b_bind(b, b->pic_miss, b_off(b));
					pmis_j = b_edge(b, rv_j(0, 0));
				}
			}
		}
		for (unsigned g = 0; g < b->guard_count && b->ok; ++g) {
			unsigned found = uniq_count;
			for (unsigned u = 0; u < uniq_count; ++u) {
				unsigned ug = uniq_g[u];
				if (b->guards[ug].origin == b->guards[g].origin &&
					b->guards[ug].had_store == b->guards[g].had_store) {
					found = u;
					break;
				}
			}
			if (found < uniq_count) {
				b_bind(b, b->guards[g].branch, a->relocs[guard_j[found]].offset);
			} else {
				b_bind(b, b->guards[g].branch, b_off(b));
				uniq_g[uniq_count] = g;
				guard_j[uniq_count++] = b_edge(b, rv_j(0, 0));
			}
		}
		if (b->ok)
			a->cold_offset = b_off(b);
	}
	if (b->has_tier_up) {
		b_bind(b, split ? tier_j : b->tier_up_br, b_off(b));
		rv_base_li(b, R_A2, k->pc.value);
		b_mv(b, R_A1, R_A2);
		rv_base_li(b, R_A0, C64_TIER_UP_EXIT);
		b_chain_ret(b);
	}
	if (b->has_call) {
		b_bind(b, split ? cmis_j : b->call_mismatch, b_off(b));
		b_put(b, rv_i(RV_LOAD, R_T1, 3, R_FRAME, offsetof(c64_native_frame, ras_exit)));
		b_put(b, rv_i(RV_JALR, 0, 0, R_T1, 0));
		if (b->has_call_ret_miss) {
			b_bind(b, b->call_ret_miss, b_off(b));
			rv_base_li(b, R_A0, C64_EXIT_BRANCH | (UINT64_C(1) << 8));
			rv_base_li(b, R_A2, 0);
			b_chain_ret(b);
		}
		b_bind(b, split ? cfull_j : b->call_full, b_off(b));
		b_tramp_call(b, R_T1, RV_SHADOW_COMPACT);
		b_bind(b, b_edge(b, rv_j(0, 0)), b->call_push);
	}
	if (b->has_pic) {
		if (b->pic_cold_mega) {
			b->pic_mega = b_off(b);
			b_bind(b, mega_j, b->pic_mega);
			b_emit_pic_mega(b, b->pic_is_call);
		}
		uint32_t cold_miss = UINT32_MAX;
		if (b->pic_refill != UINT32_MAX) {
			b_bind(b, split ? pref_j : b->pic_refill, b_off(b));
			b_mv(b, R_A0, R_T1);
			b_put(b, rv_i(RV_LOAD, R_T0, 3, R_A0, 0));
			b_addi(b, R_T2, R_T0, -8);
			uint32_t go_mega = b_edge(b, rv_b(5, R_T2, 0, 0));
			b_tramp_call(b, R_T0, RV_CHAIN_LOOKUP);
			cold_miss = b_edge(b, rv_b(0, R_T2, 0, 0));
			b_tramp_call(b, R_T1, RV_CHAIN_REFILL);
			if (b->pic_is_call)
				b_bind(b, b_edge(b, rv_j(0, 0)), b->pic_hit);
			else
				b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
			b_bind(b, go_mega, b_off(b));
			b_put(b, rv_i(RV_LOAD, R_T2, 6, R_A0, 44));
			uint32_t already_mega = b_edge(b, rv_b(1, R_T2, 0, 0));
			rv_base_li(b, R_A2, k->pc.value);
			rv_base_li(b, R_A0, C64_PIC_MEGA_EXIT | ((uint64_t)n << 8));
			b_chain_ret(b);
			b_bind(b, already_mega, b_off(b));
			b_bind(b, b_edge(b, rv_j(0, 0)), b->pic_mega);
		}
		if (b->has_pic_probe) {
			b_bind(b, (split && !b->pic_cold_mega) ? pprb_j : b->pic_probe, b_off(b));
			b_tramp_call(b, R_T0, RV_CHAIN_PROBE);
			b_bind(b, b_edge(b, rv_j(0, 0)), b->pic_resume);
		}
		if (b->has_pic_irq)
			b_bind(b, b->pic_irq_miss, b_off(b));
		b_bind(b, (split && !b->pic_cold_mega) ? pmis_j : b->pic_miss, b_off(b));
		if (cold_miss != UINT32_MAX)
			b_bind(b, cold_miss, b_off(b));
		rv_base_li(b, R_A2, k->pc.value);
		rv_base_li(b, R_A0, C64_EXIT_BRANCH | ((uint64_t)n << 8));
		b_chain_ret(b);
	}
	unsigned gn = split ? uniq_count : b->guard_count;
	uint32_t shared_blk_exit = 0;
	for (unsigned u = 0; u < gn && b->ok; ++u) {
		unsigned g = split ? uniq_g[u] : u;
		b_bind(b, split ? guard_j[u] : b->guards[g].branch, b_off(b));
		if (b->guards[g].had_store)
			b_addi(b, R_T4, R_T4, 1);
		uint32_t orig = b->guards[g].origin;
		if (!orig) {
			rv_base_li(b, R_A2, k->pc.value);
			b_mv(b, R_A1, R_A2);
			rv_base_li(b, R_A0, C64_GUARD_EXIT);
			b_chain_ret(b);
		} else if (insns[orig].pc.value == k->pc.value + (uint64_t)orig * 4u) {
			b_addi(b, R_A0, 0, (int)orig);
			if (shared_blk_exit) {
				b_bind(b, b_edge(b, rv_j(0, 0)), shared_blk_exit);
			} else {
				shared_blk_exit = b_off(b);
				b_shli(b, R_A1, R_A0, 2);
				b_shli(b, R_A0, R_A0, 8);
				b_put(b, rv_i(RV_IMM, R_A0, 6, R_A0, C64_EXIT_BLOCK));
				rv_base_li(b, R_A2, k->pc.value);
				b_alu(b, R_A1, 0, R_A2, R_A1, 0);
				b_chain_ret(b);
			}
		} else {
			rv_base_li(b, R_A1, insns[orig].pc.value);
			rv_base_li(b, R_A2, k->pc.value);
			rv_base_li(b, R_A0, C64_EXIT_BLOCK | ((uint64_t)orig << 8));
			b_chain_ret(b);
		}
	}
	for (unsigned i = 0; i < a->link_count && b->ok; ++i) {
		c64_direct_link *l = &a->links[i];
		if (l->target.value == UINT64_MAX)
			continue;
		bool is_call = b->links[i].is_call;
		bool is_compact = !is_call && !rv_link_inline(a, *l);
		if (is_call || is_compact) {
			b_bind(b, b->links[i].dispatch, b_off(b));
			l->check = b_off(b);
			b_put(b, rv_u(RV_AUIPC, R_T1, 0));
			b_put(b, rv_i(RV_LOAD, R_T2, 3, R_T1, 0));
			b_put(b, rv_i(RV_JALR, 0, 0, R_T2, 0));
			if (is_call) {
				b_put(b, rv_i(RV_LOAD, R_RA, 3, R_SP, 0));
				b_addi(b, R_SP, R_SP, 16);
			}
		} else {
			l->check = b_off(b);
		}
		if (b->links[i].has_irq_miss)
			b_bind(b, b->links[i].irq_miss, b_off(b));
		rv_base_li(b, R_A1, l->target.value);
		int64_t delta = (int64_t)(k->pc.value - l->target.value);
		if (delta >= -2048 && delta <= 2047)
			b_addi(b, R_A2, R_A1, (int)delta);
		else
			rv_base_li(b, R_A2, k->pc.value);
		rv_base_li(b, R_A0, b->links[i].kind | ((uint64_t)b->links[i].retired << 8));
		b_chain_ret(b);
		if (!is_call && !is_compact)
			b_put(b, rv_i(RV_IMM, 0, 0, 0, 0));
	}
	for (unsigned di = 0; di < a->deopt_count && b->ok; ++di) {
		if (di && a->deopts[di].instruction == a->deopts[di - 1u].instruction &&
			b->deopt_had_store[di] == b->deopt_had_store[di - 1u]) {
			a->deopts[di].slow = a->deopts[di - 1u].slow;
			a->deopts[di].recovery = a->deopts[di - 1u].recovery;
			continue;
		}
		uint32_t slow_off = b_off(b);
		a->deopts[di].slow = slow_off;
		a->deopts[di].recovery = slow_off;
		if (b->deopt_had_store[di])
			b_addi(b, R_T4, R_T4, 1);
		uint32_t orig = a->deopts[di].instruction;
		if (!orig) {
			rv_base_li(b, R_A2, k->pc.value);
			b_mv(b, R_A1, R_A2);
			rv_base_li(b, R_A0, C64_REPLAY_EXIT);
			b_chain_ret(b);
		} else if (insns[orig].pc.value == k->pc.value + (uint64_t)orig * 4u) {
			b_addi(b, R_A0, 0, (int)orig);
			if (shared_blk_exit) {
				b_bind(b, b_edge(b, rv_j(0, 0)), shared_blk_exit);
			} else {
				shared_blk_exit = b_off(b);
				b_shli(b, R_A1, R_A0, 2);
				b_shli(b, R_A0, R_A0, 8);
				b_put(b, rv_i(RV_IMM, R_A0, 6, R_A0, C64_EXIT_BLOCK));
				rv_base_li(b, R_A2, k->pc.value);
				b_alu(b, R_A1, 0, R_A2, R_A1, 0);
				b_chain_ret(b);
			}
		} else {
			rv_base_li(b, R_A1, insns[orig].pc.value);
			rv_base_li(b, R_A2, k->pc.value);
			rv_base_li(b, R_A0, C64_EXIT_BLOCK | ((uint64_t)orig << 8));
			b_chain_ret(b);
		}
	}
}

static bool b_ctrl_is_cond_branch(c64_opcode op) {
	return op == C64_OP_B_COND || op == C64_OP_CBZ || op == C64_OP_CBNZ || op == C64_OP_TBZ ||
		op == C64_OP_TBNZ;
}

void rv_base_plan(rv_base *b, const c64_decoded *insns, uint32_t n, uint32_t body_n,
				uint64_t dead_flag[2], uint64_t unused_flag[2]) {
	dead_flag[0] = dead_flag[1] = 0;
	unused_flag[0] = unused_flag[1] = 0;
	/* 1. Write-through dynamic GPR cache for up to 3 non-rv_core GPRs in {R_A7, R_T3, R_A2}. */
	if (n >= 2u) {
		uint8_t reads[32] = {0};
		uint32_t seen_read = 0, first_write_only = 0;
		bool a2_busy = false;
		bool seen_wflags = false;
		for (uint32_t i = 0; i < n; ++i) {
			const c64_decoded *d = &insns[i];
			c64_opcode op = d->info->opcode;
			if (op == C64_OP_SIMD) {
				c64_helper h = {0};
				if (c64_helper_classify(d->word, &h)) {
					if (h.id == C64_H_V_PAIR && h.size == 16u)
						a2_busy = true;
					uint32_t rm = h.effects.read_gpr;
					while (rm) {
						unsigned g = (unsigned)__builtin_ctz(rm);
						rm &= rm - 1u;
						if (g < 31u) {
							++reads[g];
							seen_read |= UINT32_C(1) << g;
						}
					}
					uint32_t wm = h.effects.write_gpr & ~(UINT32_C(1) << 31);
					first_write_only |= wm & ~seen_read;
				}
				continue;
			}
			if (d->info->effects & C64_EFFECT_RFLAGS) {
				if (!seen_wflags || d->condition == C64_VS || d->condition == C64_VC)
					a2_busy = true;
			}
			if (op == C64_OP_ADDS_IMM || op == C64_OP_ADDS_SHIFT || op == C64_OP_ADDS_EXT ||
				op == C64_OP_CCMP)
				a2_busy = true;
			if (d->info->effects & C64_EFFECT_WFLAGS)
				seen_wflags = true;
			if (d->rn.role == C64_REG_GPR && d->rn.index < 31u) {
				++reads[d->rn.index];
				seen_read |= UINT32_C(1) << d->rn.index;
			}
			if (d->rm.role == C64_REG_GPR && d->rm.index < 31u) {
				++reads[d->rm.index];
				seen_read |= UINT32_C(1) << d->rm.index;
			}
			if (d->ra.role == C64_REG_GPR && d->ra.index < 31u) {
				++reads[d->ra.index];
				seen_read |= UINT32_C(1) << d->ra.index;
			}
			bool rd_is_read = (d->info->effects & C64_EFFECT_WRITE) != 0 ||
							d->info->form == C64_FORM_CB19 || d->info->form == C64_FORM_TB14 ||
							op == C64_OP_MOVK || op == C64_OP_BFM;
			if (rd_is_read) {
				if (d->rd.role == C64_REG_GPR && d->rd.index < 31u) {
					++reads[d->rd.index];
					seen_read |= UINT32_C(1) << d->rd.index;
				}
				if (d->info->form == C64_FORM_PAIR && d->rt2.role == C64_REG_GPR && d->rt2.index < 31u) {
					++reads[d->rt2.index];
					seen_read |= UINT32_C(1) << d->rt2.index;
				}
			}
			if (!((d->info->effects & C64_EFFECT_WRITE) || (d->info->effects & C64_EFFECT_FLOW))) {
				if (d->rd.role == C64_REG_GPR && d->rd.index < 31u) {
					uint32_t bit = UINT32_C(1) << d->rd.index;
					if (!(seen_read & bit))
						first_write_only |= bit;
				}
				if (d->info->form == C64_FORM_PAIR && d->rt2.role == C64_REG_GPR && d->rt2.index < 31u) {
					uint32_t bit = UINT32_C(1) << d->rt2.index;
					if (!(seen_read & bit))
						first_write_only |= bit;
				}
			}
		}
		unsigned pool[4];
		unsigned npool = 0;
		if (!a2_busy) {
			pool[npool++] = R_A2;
			pool[npool++] = R_A1;
		}
		if (b->has_zba && !b_has(b, C64_HI_VA))
			pool[npool++] = R_A7;
		if (b_has(b, C64_OPEN_BUDGET) && !b_has(b, C64_ASYNC_IRQ))
			pool[npool++] = R_T3;
		uint32_t dyn_mask = 0;
		for (unsigned p = 0; p < npool; ++p) {
			unsigned best_g = 32u, best_score = 0u;
			for (unsigned g = 0; g < 31u; ++g) {
				if (rv_core[g] || b->dyn_reg[g])
					continue;
				bool fwo = (first_write_only & (UINT32_C(1) << g)) != 0;
				unsigned score = fwo ? reads[g] : (reads[g] > 1u ? reads[g] - 1u : 0u);
				if (score > best_score) {
					best_score = score;
					best_g = g;
				}
			}
			if (best_g >= 31u)
				break;
			b->dyn_reg[best_g] = (uint8_t)pool[p];
			dyn_mask |= UINT32_C(1) << best_g;
			if (!(first_write_only & (UINT32_C(1) << best_g)))
				b_put(b, rv_i(RV_LOAD, pool[p], 3, R_T6, (int)(best_g * 8u)));
		}
		/* Dead write-through store elimination for dyn_reg GPRs overwritten before
			any side exit, faultable memory op, or block exit. */
		if (dyn_mask) {
			uint32_t overwritten = 0;
			for (uint32_t i = body_n; i > 0u; --i) {
				uint32_t idx = i - 1u;
				const c64_decoded *d = &insns[idx];
				c64_opcode op = d->info->opcode;
				if (op == C64_OP_B)
					continue;
				if ((d->info->effects & (C64_EFFECT_FLOW | C64_EFFECT_READ | C64_EFFECT_WRITE)) !=
					0) {
					overwritten = 0;
					continue;
				}
				if (op == C64_OP_SIMD) {
					c64_helper h = {0};
					if (!c64_helper_classify(d->word, &h) || h.count ||
						h.id == C64_H_LDAR || h.id == C64_H_STLR ||
						h.id == C64_H_LDR_LITERAL ||
						(h.effects.write_state & C64_H_MEM))
						overwritten = 0;
					continue;
				}
				if (d->rd.role == C64_REG_SP) {
					overwritten = 0;
					continue;
				}
				if (d->rd.role == C64_REG_GPR && d->rd.index < 31u) {
					uint32_t bit = UINT32_C(1) << d->rd.index;
					if (dyn_mask & bit) {
						if ((overwritten & bit) && idx < 64u)
							b->skip_wt_mask |= UINT64_C(1) << idx;
						overwritten |= bit;
					}
				}
			}
		}
	}

	/* 2. Backward dead-flag liveness: omit ctx->flag_* stores when overwritten or dead at exit
		(and at most one immediately-following in-register B.cond/CSEL consumer exists). */
	const c64_decoded *last = &insns[n - 1u];
	c64_opcode lop = last->info->opcode;
	unsigned fl = b->flags;
	bool flags_live_ctx = true;
	if (!(last->info->effects & C64_EFFECT_FLOW)) {
		flags_live_ctx = (fl & C64_DEAD_NEXT) == 0;
	} else if (lop == C64_OP_B || lop == C64_OP_BL) {
		flags_live_ctx = (fl & C64_DEAD_TAKEN) == 0;
	} else if (b_ctrl_is_cond_branch(lop)) {
		if (lop == C64_OP_B_COND && last->condition >= C64_AL)
			flags_live_ctx = (fl & C64_DEAD_TAKEN) == 0;
		else
			flags_live_ctx =
				(fl & (C64_DEAD_TAKEN | C64_DEAD_NEXT)) != (C64_DEAD_TAKEN | C64_DEAD_NEXT);
	}
	unsigned side_total = 0;
	for (uint32_t j = 0; j < body_n; ++j)
		if (b_ctrl_is_cond_branch(insns[j].info->opcode))
			++side_total;
	unsigned side_pos = side_total;
	int single_reader = -1;
	uint8_t pending_term_spill = 0;
	int pending_side_spill = -1;
	if (lop == C64_OP_B_COND && last->condition < C64_AL) {
		bool dead_taken = (fl & C64_DEAD_TAKEN) != 0;
		bool dead_next = (fl & C64_DEAD_NEXT) != 0;
		if (!flags_live_ctx && last->condition != C64_VS && last->condition != C64_VC) {
			single_reader = (int)(n - 1u);
		} else if (dead_taken != dead_next && last->condition != C64_VS &&
				last->condition != C64_VC && last->condition != C64_MI &&
				last->condition != C64_PL) {
			single_reader = (int)(n - 1u);
			flags_live_ctx = false;
			pending_term_spill = dead_next ? 1u : 2u;
		} else {
			flags_live_ctx = true;
		}
	}
	for (uint32_t i = body_n; i > 0u; --i) {
		uint32_t idx = i - 1u;
		const c64_decoded *d = &insns[idx];
		c64_opcode op = d->info->opcode;
		if (op == C64_OP_NOP || op == C64_OP_PRFM || op == C64_OP_B)
			continue;
		if (op == C64_OP_SIMD) {
			c64_helper h = {0};
			if (c64_helper_classify(d->word, &h)) {
				if (h.id == C64_H_HINT)
					continue;
				if (!h.count && !((h.effects.read_state | h.effects.write_state) &
								(C64_H_MEM | C64_H_NZCV))) {
					single_reader = -1;
					if (pending_term_spill || pending_side_spill >= 0) {
						pending_term_spill = 0;
						pending_side_spill = -1;
						flags_live_ctx = true;
					}
					continue;
				}
			}
			single_reader = -1;
			pending_term_spill = 0;
			pending_side_spill = -1;
			flags_live_ctx = true;
			continue;
		}
		if (op == C64_OP_CSEL) {
			if (single_reader == -1 && !flags_live_ctx &&
				d->condition != C64_VS && d->condition != C64_VC) {
				single_reader = (int)idx;
			} else {
				single_reader = -1;
				pending_term_spill = 0;
				pending_side_spill = -1;
				flags_live_ctx = true;
			}
			continue;
		}
		if (b_ctrl_is_cond_branch(op)) {
			unsigned sidx = --side_pos;
			bool side_dead = sidx < C64_DEAD_SIDE_MAX &&
							(fl & (UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + sidx))) != 0;
			if (op == C64_OP_B_COND) {
				if (side_dead && !flags_live_ctx && single_reader == -1 &&
					d->condition < C64_AL && d->condition != C64_VS && d->condition != C64_VC) {
					single_reader = (int)idx;
				} else if (!side_dead && !flags_live_ctx && single_reader == -1 &&
						sidx < 16u && d->condition < C64_AL &&
						d->condition != C64_VS && d->condition != C64_VC &&
						d->condition != C64_MI && d->condition != C64_PL) {
					single_reader = (int)idx;
					pending_side_spill = (int)sidx;
				} else {
					single_reader = -1;
					pending_term_spill = 0;
					pending_side_spill = -1;
					flags_live_ctx = true;
				}
			} else {
				/* CBZ/CBNZ/TBZ/TBNZ do not read NZCV; keep flags dead if side exit kills them. */
				single_reader = -1;
				if (!side_dead || pending_term_spill || pending_side_spill >= 0) {
					pending_term_spill = 0;
					pending_side_spill = -1;
					flags_live_ctx = true;
				}
			}
			continue;
		}
		if ((d->info->effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)) != 0 ||
			op == C64_OP_CCMP) {
			single_reader = -1;
			pending_term_spill = 0;
			pending_side_spill = -1;
			flags_live_ctx = true;
			continue;
		}
		if (d->info->effects & C64_EFFECT_WFLAGS) {
			bool is_add = op == C64_OP_ADDS_IMM || op == C64_OP_ADDS_SHIFT || op == C64_OP_ADDS_EXT;
			bool pword = d->rd.width == 32;
			bool reader_ok = true;
			if (single_reader >= 0) {
				c64_condition rc = insns[single_reader].condition;
				if (is_add && rc != C64_EQ && rc != C64_NE && rc != C64_MI && rc != C64_PL)
					reader_ok = false;
				if (pending_term_spill || pending_side_spill >= 0) {
					if (is_add || (pword && rc >= C64_GE && rc <= C64_LE))
						reader_ok = false;
				}
			}
			if (!flags_live_ctx && reader_ok && idx < 128u) {
				dead_flag[idx >> 6] |= UINT64_C(1) << (idx & 63u);
				if (single_reader < 0)
					unused_flag[idx >> 6] |= UINT64_C(1) << (idx & 63u);
				if (pending_term_spill)
					b->term_spill_edge = pending_term_spill;
				if (pending_side_spill >= 0)
					b->side_spill_mask |= (uint16_t)(1u << (unsigned)pending_side_spill);
			}
			flags_live_ctx = false;
			single_reader = -1;
			pending_term_spill = 0;
			pending_side_spill = -1;
			continue;
		}
		if (single_reader >= 0) {
			single_reader = -1;
			pending_term_spill = 0;
			pending_side_spill = -1;
			flags_live_ctx = true;
		}
	}
}

bool rv_plt_fold_lower(const c64_frozen *r, c64_artifact *a, c64_guest_pc successors[2],
					unsigned *count) {
	const c64_block_key *k = &r->key;
	if (!r->plt_target || k->exact || !(k->flags & C64_CHAIN) ||
		!(k->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) || r->plt_reg_a >= 31u ||
		r->plt_reg_b >= 31u)
		return false;
	rv_base b = {.a = a, .r = r, .flags = k->flags, .ok = true};
	a->key = *k;
	a->link_count = a->word_count = a->reloc_count = a->deopt_count = 0;
	a->deferred_edges = 0;
	a->cold_offset = 0;
	a->kills_entry_flags = false;
	a->is_baseline = false;
	memcpy(a->host, rv_core, sizeof(rv_core));

	uint32_t got_pfail = UINT32_MAX, got_vfail = UINT32_MAX;
	if (r->plt_got_guarded) {
		if (!r->plt_got_addr || (r->plt_got_addr & 7u) || !b_has(&b, C64_DIRECT_VA) ||
			r->plt_got_addr + 8u > c64_aperture_from_flags(k->flags))
			return false;
		b_put(&b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
		rv_base_li(&b, R_T1, r->plt_got_addr >> 12);
		b_alu(&b, R_T0, 0, R_T0, R_T1, 0);
		b_put(&b, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
		b_put(&b, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ));
		got_pfail = b_edge(&b, rv_b(0, R_T0, 0, 0));
		rv_base_li(&b, R_T1, r->plt_got_addr);
		if (b_has(&b, C64_BIASED)) {
			b_put(&b, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
			b_alu(&b, R_T1, 0, R_T1, R_T0, 0);
		}
		b_put(&b, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
		rv_base_li(&b, R_T1, r->plt_target);
		got_vfail = b_edge(&b, rv_b(1, R_T0, R_T1, 0));
	}

	unsigned ra_dst = rv_core[r->plt_reg_a] ? rv_core[r->plt_reg_a] : R_A0;
	rv_base_li(&b, ra_dst, r->plt_got_addr);
	if (!rv_core[r->plt_reg_a])
		b_put(&b, rv_s(RV_STORE, 3, R_T6, ra_dst, (int)(r->plt_reg_a * 8u)));
	unsigned rb_dst = rv_core[r->plt_reg_b] ? rv_core[r->plt_reg_b] : R_A0;
	rv_base_li(&b, rb_dst, r->plt_target);
	if (!rv_core[r->plt_reg_b])
		b_put(&b, rv_s(RV_STORE, 3, R_T6, rb_dst, (int)(r->plt_reg_b * 8u)));

	rv_base_emit_inline_link(&b, r->plt_target, C64_EXIT_BRANCH, k->count);
	if (!b_has(&b, C64_ASYNC_IRQ) && b.ok)
		a->cold_offset = b_off(&b);
	c64_direct_link *l = &a->links[0];
	l->check = b_off(&b);
	if (b.links[0].has_irq_miss)
		b_bind(&b, b.links[0].irq_miss, b_off(&b));
	rv_base_li(&b, R_A1, r->plt_target);
	rv_base_li(&b, R_A2, k->pc.value);
	rv_base_li(&b, R_A0, C64_EXIT_BRANCH | ((uint64_t)k->count << 8));
	b_chain_ret(&b);
	if (got_vfail != UINT32_MAX) {
		b_bind(&b, got_vfail, b_off(&b));
		b_mv(&b, R_A1, R_T0);
		rv_base_li(&b, ra_dst, r->plt_got_addr);
		if (!rv_core[r->plt_reg_a])
			b_put(&b, rv_s(RV_STORE, 3, R_T6, ra_dst, (int)(r->plt_reg_a * 8u)));
		if (rv_core[r->plt_reg_b])
			b_mv(&b, rv_core[r->plt_reg_b], R_A1);
		else
			b_put(&b, rv_s(RV_STORE, 3, R_T6, R_A1, (int)(r->plt_reg_b * 8u)));
		rv_base_li(&b, R_A2, k->pc.value);
		rv_base_li(&b, R_A0, C64_EXIT_BRANCH | ((uint64_t)k->count << 8));
		b_chain_ret(&b);
		b_bind(&b, got_pfail, b_off(&b));
		rv_base_li(&b, R_A1, k->pc.value);
		rv_base_li(&b, R_A2, k->pc.value);
		rv_base_li(&b, R_A0, C64_GUARD_EXIT);
		b_chain_ret(&b);
	}
	b_put(&b, rv_i(RV_IMM, 0, 0, 0, 0));
	if (!b.ok)
		return false;
	*count = 1u;
	successors[0] = (c64_guest_pc){r->plt_target};
	return true;
}
