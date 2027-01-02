#include "compile/backend/rv64/baseline.h"
#include "core/base/arena.h"
#include <stdlib.h>
#include <string.h>

static int baseline_tier_step(void) {
	static int cached = -1;
	int s = __atomic_load_n(&cached, __ATOMIC_RELAXED);
	if (s < 0) {
		s = 2; /* 32768 runs per 16-bit unsigned wrap */
		const char *env = getenv("CRAFT64_TIER_STEP");
		if (env && env[0]) {
			long v = strtol(env, nullptr, 10);
			if (v == 0)
				s = 0;
			else if (v >= 1 && v <= 1024 && (v & (v - 1)) == 0)
				s = (int)v;
		}
		__atomic_store_n(&cached, s, __ATOMIC_RELAXED);
	}
	return s;
}

static bool b_op_supported(c64_opcode op, bool has_zbb) {
	switch (op) {
	case C64_OP_NOP:
	case C64_OP_PRFM:
	case C64_OP_ADRP:
	case C64_OP_ADR:
	case C64_OP_MOVZ:
	case C64_OP_MOVN:
	case C64_OP_MOVK:
	case C64_OP_ADD_IMM:
	case C64_OP_ADDS_IMM:
	case C64_OP_SUB_IMM:
	case C64_OP_SUBS_IMM:
	case C64_OP_ADD_SHIFT:
	case C64_OP_ADDS_SHIFT:
	case C64_OP_SUB_SHIFT:
	case C64_OP_SUBS_SHIFT:
	case C64_OP_ADD_EXT:
	case C64_OP_ADDS_EXT:
	case C64_OP_SUB_EXT:
	case C64_OP_SUBS_EXT:
	case C64_OP_AND_IMM:
	case C64_OP_ORR_IMM:
	case C64_OP_EOR_IMM:
	case C64_OP_ANDS_IMM:
	case C64_OP_AND_SHIFT:
	case C64_OP_ORR_SHIFT:
	case C64_OP_EOR_SHIFT:
	case C64_OP_ANDS_SHIFT:
	case C64_OP_BIC_SHIFT:
	case C64_OP_ORN_SHIFT:
	case C64_OP_EON_SHIFT:
	case C64_OP_BICS_SHIFT:
	case C64_OP_UBFM:
	case C64_OP_SBFM:
	case C64_OP_BFM:
	case C64_OP_EXTR:
	case C64_OP_LSLV:
	case C64_OP_LSRV:
	case C64_OP_ASRV:
	case C64_OP_RORV:
	case C64_OP_UDIV:
	case C64_OP_SDIV:
	case C64_OP_MADD:
	case C64_OP_MSUB:
	case C64_OP_SMADDL:
	case C64_OP_SMSUBL:
	case C64_OP_UMADDL:
	case C64_OP_UMSUBL:
	case C64_OP_SMULH:
	case C64_OP_UMULH:
	case C64_OP_CSEL:
	case C64_OP_CCMP:
	case C64_OP_LDR:
	case C64_OP_LDR_SIGNED:
	case C64_OP_STR:
	case C64_OP_LDP:
	case C64_OP_LDPSW:
	case C64_OP_STP:
	case C64_OP_B:
	case C64_OP_BL:
	case C64_OP_BR:
	case C64_OP_BLR:
	case C64_OP_RET:
	case C64_OP_B_COND:
	case C64_OP_CBZ:
	case C64_OP_CBNZ:
	case C64_OP_TBZ:
	case C64_OP_TBNZ:
		return true;
	case C64_OP_CLZ:
	case C64_OP_REV64:
	case C64_OP_REV32:
		return has_zbb;
	default:
		return false;
	}
}

static bool b_is_cond_branch(c64_opcode op) {
	return op == C64_OP_B_COND || op == C64_OP_CBZ || op == C64_OP_CBNZ || op == C64_OP_TBZ ||
		op == C64_OP_TBNZ;
}

static bool b_sp_sub_witnessed(const c64_decoded *insns, uint32_t from, uint32_t body_n) {
	for (uint32_t j = from; j < body_n; ++j) {
		const c64_decoded *d = &insns[j];
		c64_opcode op = d->info->opcode;
		if (d->info->effects & C64_EFFECT_FLOW)
			return false;
		if (op == C64_OP_SIMD) {
			c64_helper h = {0};
			if (!c64_helper_classify(d->word, &h))
				return false;
			if (h.count && !h.register_post && h.rn == 31u &&
				(h.id == C64_H_V_SCALED || h.id == C64_H_V_UNSCALED || h.id == C64_H_V_PAIR)) {
				int64_t disp = h.address_mode == C64_ADDR_POST ? 0 : (int64_t)h.offset;
				if (disp >= -2048 && disp <= 2047)
					return true;
			}
			if (h.effects.write_gpr & (UINT32_C(1) << 31))
				return false;
			continue;
		}
		if ((d->info->effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)) &&
			d->rn.role == C64_REG_SP && d->address_mode != C64_ADDR_REGISTER) {
			int64_t disp = d->address_mode == C64_ADDR_POST ? 0 : c64_displacement(&d->imm);
			if (disp >= -2048 && disp <= 2047)
				return true;
		}
		if (d->rd.role == C64_REG_SP && !(d->info->effects & C64_EFFECT_WRITE))
			return false;
		if ((d->info->form == C64_FORM_SINGLE || d->info->form == C64_FORM_PAIR) &&
			(d->address_mode == C64_ADDR_PRE || d->address_mode == C64_ADDR_POST) &&
			d->rn.role == C64_REG_SP)
			return false;
	}
	return false;
}

static void b_emit_cond_test(rv_base *b, const c64_decoded *d, rv_base_flags *fs,
							uint32_t zero32_gpr, uint32_t *out_branch) {
	c64_opcode op = d->info->opcode;
	if (op == C64_OP_B_COND) {
		unsigned f3, l, rr;
		if (!rv_base_cond_branch_ops(b, fs, d->condition, &f3, &l, &rr)) {
			b->ok = false;
			*out_branch = UINT32_MAX;
			return;
		}
		*out_branch = b_edge(b, rv_b(f3, l, rr, 0));
		return;
	}
	if (op == C64_OP_CBZ || op == C64_OP_CBNZ) {
		unsigned v_r = rv_base_read_reg(b, d->rd, R_T0);
		if (d->rd.width == 32 &&
			!(v_r == 0 || (d->rd.role == C64_REG_GPR &&
			(zero32_gpr & (UINT32_C(1) << d->rd.index)) != 0))) {
			b_zext32(b, R_T0, v_r);
			v_r = R_T0;
		}
		*out_branch = b_edge(b, rv_b(op == C64_OP_CBZ ? 0u : 1u, v_r, 0, 0));
		return;
	}
	unsigned v_r = rv_base_read_reg(b, d->rd, R_T0);
	unsigned bit = d->bit_index;
	unsigned f3;
	if (!bit) {
		b_put(b, rv_i(RV_IMM, R_T0, 7, v_r, 1));
		f3 = op == C64_OP_TBZ ? 0u : 1u;
	} else if (b->has_zbs) {
		b_put(b, rv_scalar(RV_BEXTI, R_T0, v_r, bit));
		f3 = op == C64_OP_TBZ ? 0u : 1u;
	} else {
		b_shli(b, R_T0, v_r, 63u - bit);
		f3 = op == C64_OP_TBZ ? 5u : 4u;
	}
	*out_branch = b_edge(b, rv_b(f3, R_T0, 0, 0));
}

bool rv_baseline_lower(const c64_frozen *r, c64_artifact *a, c64_guest_pc successors[2],
					unsigned *count) {
	const c64_block_key *k = &r->key;
	if (!r->predecoded || k->exact || r->libc_thunk || !k->count || k->count > 64u)
		return false;
	unsigned fl = k->flags;
	if ((fl & (C64_CHAIN | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD)) !=
			(C64_CHAIN | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD) ||
		!(fl & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)))
		return false;
	bool has_zbb = (fl & C64_ZBB) != 0;
	const c64_decoded *insns = r->predecoded;
	uint32_t n = k->count;
	bool kills_entry_flags = false;
	bool first_flag_seen = false;
	bool has_simd = false;
	unsigned mem_ops = 0;
	unsigned side_ops = 0;
	for (uint32_t i = 0; i < n; ++i) {
		const c64_decoded *d = &insns[i];
		c64_opcode op = d->info->opcode;
		if (op == C64_OP_SIMD) {
			has_simd = true;
			c64_helper h = {0};
			if (!c64_helper_classify(d->word, &h) || !rv_base_simd_supported(&h))
				return false;
			if (h.count) {
				mem_ops += h.size == 16u ? h.count * 2u : h.count;
				if (mem_ops >= 48u)
					return false;
			}
			continue;
		}
		if (!b_op_supported(op, has_zbb) || d->overlaps != C64_OVERLAP_NONE)
			return false;
		if (i + 1u < n && (d->info->effects & C64_EFFECT_FLOW)) {
			if (op == C64_OP_B)
				continue;
			if (!b_is_cond_branch(op) || (op == C64_OP_B_COND && d->condition >= C64_AL))
				return false;
			if (++side_ops > 14u)
				return false;
		}
		if (d->info->effects & C64_EFFECT_RFLAGS)
			first_flag_seen = true;
		if (d->info->effects & C64_EFFECT_WFLAGS) {
			if (!first_flag_seen) {
				kills_entry_flags = true;
				first_flag_seen = true;
			}
		}
		if (d->info->effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)) {
			mem_ops += d->info->form == C64_FORM_PAIR ? 2u : 1u;
			if (mem_ops >= 48u)
				return false;
		}
	}
	const c64_decoded *last = &insns[n - 1u];
	bool tight_back = false;
	if (last->info->form == C64_FORM_B26 || last->info->form == C64_FORM_CB19 ||
		last->info->form == C64_FORM_TB14 || last->info->form == C64_FORM_COND19) {
		uint64_t tgt = c64_pc_target(last).value;
		if (last->info->opcode != C64_OP_BL && tgt == k->pc.value)
			return false;
		if (last->info->opcode != C64_OP_BL && tgt < k->pc.value && k->pc.value - tgt <= 64u)
			tight_back = true;
	}

	size_t bmark = 0;
	rv_base *b = c64_host_scratch_push(sizeof(*b), &bmark);
	if (!b)
		return false;

	memcpy(&a->key, k, offsetof(c64_block_key, source) + (size_t)k->count * sizeof(k->source[0]));
	a->link_count = a->word_count = a->reloc_count = a->deopt_count = 0;
	a->deferred_edges = 0;
	a->cold_offset = 0;
	a->kills_entry_flags = kills_entry_flags;
	a->is_baseline = true;
	memcpy(a->host, rv_core, sizeof(rv_core));

	b->a = a;
	b->r = r;
	b->flags = fl;
	b->has_zba = (fl & C64_ZBA) != 0;
	b->has_zbb = has_zbb;
	b->has_zbs = (fl & C64_ZBS) != 0;
	b->has_zicond = (fl & C64_ZICOND) != 0;
	b->ok = true;
	b->guard_count = 0;
	b->side_count = 0;
	b->has_call = b->has_call_ret_miss = false;
	b->has_pic = b->pic_is_call = b->has_pic_probe = b->has_pic_irq = b->pic_cold_mega = false;
	b->pic_refill = UINT32_MAX;
	b->pic_mega = 0;
	b->pic_link_idx = 0;
	b->has_tier_up = false;
	b->cur_skip_wt = false;
	b->zero_vreg = 0;
	b->skip_wt_mask = 0;
	b->side_spill_mask = 0;
	b->term_spill_edge = 0;
	memset(b->dyn_reg, 0, sizeof(b->dyn_reg));

	uint32_t body_n = (last->info->effects & C64_EFFECT_FLOW) ? n - 1u : n;
	c64_opcode lop = last->info->opcode;
	bool hot_edge =
		((last->info->form == C64_FORM_B26 || last->info->form == C64_FORM_CB19 ||
		last->info->form == C64_FORM_TB14 || last->info->form == C64_FORM_COND19) &&
		lop != C64_OP_BL && c64_pc_target(last).value <= k->pc.value) ||
		(lop == C64_OP_BL && c64_pc_target(last).value <= k->pc.value &&
		k->pc.value - c64_pc_target(last).value <= 4096u);
	for (uint32_t j = 0; !hot_edge && j < body_n; ++j)
		if (b_is_cond_branch(insns[j].info->opcode) &&
			c64_pc_target(&insns[j]).value <= k->pc.value)
			hot_edge = true;
	int base_step = baseline_tier_step();
	int tier_step = 0;
	bool skip_tier = lop == C64_OP_BR && !has_simd &&
		(!b_has(b, C64_ASYNC_IRQ) || b_has(b, C64_SINGLE_PIC));
	if (base_step && !skip_tier) {
		int half_step = base_step >= 2 ? (base_step / 2) : base_step;
		int fast_step = base_step <= 256 ? (base_step * 4) : base_step;
		if (r->tier_up_mode == 4u) {
			tier_step = tight_back ? 256 : (hot_edge ? 128 : 32);
		} else if (r->tier_up_mode == 2u) {
			tier_step = tight_back ? fast_step : (hot_edge ? base_step : half_step);
		} else if (r->tier_up_mode == 1u && hot_edge) {
			tier_step = tight_back ? fast_step : half_step;
		} else if (r->tier_up_mode == 3u && hot_edge) {
			tier_step = tight_back ? fast_step : base_step;
		}
	}
	if (tier_step) {
		unsigned slot =
			(unsigned)(((k->pc.value >> 2) ^ (k->pc.value >> 12) ^ (k->pc.value >> 19)) & 2047u);
		int off = (int)(slot * 2u) - 2048;
		b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME, RV_TIER_COUNTS_OFF));
		b_put(b, rv_i(RV_LOAD, R_A3, 5, R_A4, off));
		b_addi(b, R_A3, R_A3, tier_step);
		b_put(b, rv_s(RV_STORE, 1, R_A4, R_A3, off));
		b_srli(b, R_A3, R_A3, 16);
		b->has_tier_up = true;
		b->tier_up_br = b_edge(b, rv_b(1, R_A3, 0, 0));
	}

	uint64_t dead_flag[2], unused_flag[2];
	rv_base_plan(b, insns, n, body_n, dead_flag, unused_flag);

	rv_base_flags fs = {0};
	bool sp_guarded = b_sp_guarded(b);
	uint32_t checked_gpr = sp_guarded ? (UINT32_C(1) << 31) : 0u;
	uint32_t adrp_gpr = 0;
	uint32_t zero32_gpr = 0;
	uint64_t ap_size = UINT64_C(1) << b_aperture_bits(b);
	bool has_store = false;
	/* Hoist aperture guards for >= 2 entry-live register-resident base pointers
		dereferenced unconditionally before the first side exit into one OR+SRLI+BNEZ. */
	if (b_has(b, C64_GUARD) && !b_use_hi_win(b) && body_n >= 2u) {
		uint32_t written = 0, hoist = 0;
		for (uint32_t i = 0; i < body_n; ++i) {
			const c64_decoded *d = &insns[i];
			c64_opcode op = d->info->opcode;
			if (d->info->effects & C64_EFFECT_FLOW)
				break;
			if (op == C64_OP_SIMD) {
				c64_helper h = {0};
				if (!c64_helper_classify(d->word, &h))
					break;
				if ((h.id == C64_H_V_SCALED || h.id == C64_H_V_UNSCALED || h.id == C64_H_V_PAIR) &&
					h.rn < 31u && !(written & (UINT32_C(1) << h.rn)) &&
					(rv_core[h.rn] || b->dyn_reg[h.rn])) {
					int64_t disp = h.address_mode == C64_ADDR_POST ? 0 : (int64_t)h.offset;
					if (disp >= -2048 && disp <= 2047)
						hoist |= UINT32_C(1) << h.rn;
				}
				written |= h.effects.write_gpr;
				continue;
			}
			if ((d->info->effects & (C64_EFFECT_READ | C64_EFFECT_WRITE)) &&
				d->rn.role == C64_REG_GPR && d->rn.index < 31u &&
				d->address_mode != C64_ADDR_REGISTER &&
				!(written & (UINT32_C(1) << d->rn.index)) &&
				(rv_core[d->rn.index] || b->dyn_reg[d->rn.index])) {
				int64_t disp = d->address_mode == C64_ADDR_POST ? 0 : c64_displacement(&d->imm);
				if (disp >= -2048 && disp <= 2047)
					hoist |= UINT32_C(1) << d->rn.index;
			}
			if (!(d->info->effects & C64_EFFECT_WRITE) && d->rd.role == C64_REG_GPR && d->rd.index < 31u)
				written |= UINT32_C(1) << d->rd.index;
			if ((d->info->effects & C64_EFFECT_READ) && d->info->form == C64_FORM_PAIR &&
				d->rt2.role == C64_REG_GPR && d->rt2.index < 31u)
				written |= UINT32_C(1) << d->rt2.index;
			if ((d->info->form == C64_FORM_SINGLE || d->info->form == C64_FORM_PAIR) &&
				(d->address_mode == C64_ADDR_PRE || d->address_mode == C64_ADDR_POST) &&
				d->rn.role == C64_REG_GPR && d->rn.index < 31u)
				written |= UINT32_C(1) << d->rn.index;
		}
		if (__builtin_popcount(hoist) >= 2) {
			uint32_t hm = hoist;
			unsigned first_g = (unsigned)__builtin_ctz(hm);
			hm &= hm - 1u;
			unsigned acc = rv_core[first_g] ? rv_core[first_g] : b->dyn_reg[first_g];
			while (hm) {
				unsigned g = (unsigned)__builtin_ctz(hm);
				hm &= hm - 1u;
				unsigned hr = rv_core[g] ? rv_core[g] : b->dyn_reg[g];
				b_alu(b, R_A4, 6, acc, hr, 0);
				acc = R_A4;
			}
			b_srli(b, R_A4, acc, b_aperture_bits(b));
			b->guards[b->guard_count++] =
				(typeof(b->guards[0])){b_edge(b, rv_b(1, R_A4, 0, 0)), 0u, false};
			checked_gpr |= hoist;
		}
	}

	for (uint32_t i = 0; i < body_n && b->ok; ++i) {
		const c64_decoded *d = &insns[i];
		c64_opcode op = d->info->opcode;
		if (op != C64_OP_NOP && op != C64_OP_PRFM && op != C64_OP_B && op != C64_OP_B_COND &&
			op != C64_OP_CSEL)
			fs.in_regs = false;
		bool word = d->rd.width == 32;
		bool dead_fl = i < 128u && ((dead_flag[i >> 6] & (UINT64_C(1) << (i & 63u))) != 0);
		bool unused_fl = i < 128u && ((unused_flag[i >> 6] & (UINT64_C(1) << (i & 63u))) != 0);
		b->cur_skip_wt = i < 64u && ((b->skip_wt_mask & (UINT64_C(1) << i)) != 0);
		unsigned rd_hint = rv_base_dst_reg(b, d->rd, R_A0);
		unsigned dst = rd_hint ? rd_hint : R_A0;

		switch (op) {
		case C64_OP_NOP:
		case C64_OP_PRFM:
		case C64_OP_B:
			break;
		case C64_OP_SIMD:
			rv_base_emit_simd(b, d, i, &checked_gpr, &zero32_gpr, &has_store);
			adrp_gpr &= checked_gpr;
			break;
		case C64_OP_B_COND:
		case C64_OP_CBZ:
		case C64_OP_CBNZ:
		case C64_OP_TBZ:
		case C64_OP_TBNZ: {
			bool spill_s = op == C64_OP_B_COND && b->side_count < 16u &&
						(b->side_spill_mask & (1u << b->side_count)) != 0;
			rv_base_flags sfs = fs;
			if (spill_s && (!sfs.valid || !sfs.in_regs))
				b->ok = false;
			uint32_t br;
			b_emit_cond_test(b, d, &fs, zero32_gpr, &br);
			b->sides[b->side_count++] =
				(typeof(b->sides[0])){br, i + 1u, c64_pc_target(d).value, has_store, spill_s, sfs};
			break;
		}
		case C64_OP_ADRP:
		case C64_OP_ADR: {
			uint64_t tgt = c64_pc_target(d).value;
			bool fused_add = false;
			if (op == C64_OP_ADRP && d->rd.role == C64_REG_GPR && i + 1u < body_n) {
				const c64_decoded *nx = &insns[i + 1u];
				if (nx->info->opcode == C64_OP_ADD_IMM && nx->rd.width == 64 &&
					nx->rd.role == C64_REG_GPR && nx->rn.role == C64_REG_GPR &&
					nx->rd.index == d->rd.index && nx->rn.index == d->rd.index) {
					tgt += nx->imm.value;
					fused_add = true;
					++i;
				} else if ((nx->info->opcode == C64_OP_LDR ||
							nx->info->opcode == C64_OP_LDR_SIGNED) &&
						nx->info->form == C64_FORM_SINGLE &&
						(nx->address_mode == C64_ADDR_SCALED ||
						nx->address_mode == C64_ADDR_UNSCALED) &&
						nx->rd.role == C64_REG_GPR && nx->rn.role == C64_REG_GPR &&
						nx->rd.index == d->rd.index && nx->rn.index == d->rd.index &&
						a->deopt_count < C64_DEOPTS) {
					int64_t disp = c64_displacement(&nx->imm);
					unsigned sz = nx->access_bytes;
					uint64_t ea = tgt + (uint64_t)disp;
					if (disp >= 0 && ea <= ap_size - sz &&
						(!b_has(b, C64_STRICT_ALIGN) || (ea & (sz - 1u)) == 0)) {
						bool is_signed = nx->info->opcode == C64_OP_LDR_SIGNED;
						unsigned f3 = sz == 8u ? 3u : sz == 4u ? 2u : sz == 2u ? 1u : 0u;
						unsigned lf3 = (f3 == 3u || is_signed) ? f3 : (f3 + 4u);
						rv_base_li(b, R_A0, ea);
						unsigned mem_r = R_A0;
						if (b_has(b, C64_BIASED)) {
							b_put(b, rv_i(RV_LOAD, R_A4, 3, R_FRAME,
										offsetof(c64_native_frame, bias)));
							b_alu(b, R_A4, 0, R_A4, R_A0, 0);
							mem_r = R_A4;
						}
						unsigned l_dst = rv_base_dst_reg(b, nx->rd, R_T2);
						unsigned l_rd = l_dst ? l_dst : R_T2;
						unsigned di = a->deopt_count++;
						b->deopt_had_store[di] = has_store;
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
						b->cur_skip_wt = false;
						rv_base_write_reg(b, nx->rd, l_rd, is_signed && nx->rd.width == 32);
						uint32_t bit = UINT32_C(1) << nx->rd.index;
						checked_gpr &= ~bit;
						adrp_gpr &= ~bit;
						if (nx->rd.width == 32 || (!is_signed && sz <= 4u))
							zero32_gpr |= bit;
						else
							zero32_gpr &= ~bit;
						++i;
						break;
					}
				}
			}
			b->cur_skip_wt = i < 64u && ((b->skip_wt_mask & (UINT64_C(1) << i)) != 0);
			rv_base_li(b, dst, tgt);
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				if (tgt < ap_size)
					checked_gpr |= bit;
				else
					checked_gpr &= ~bit;
				if (!fused_add && op == C64_OP_ADRP && tgt + 4096u <= ap_size)
					adrp_gpr |= bit;
				else
					adrp_gpr &= ~bit;
				if (tgt <= UINT32_MAX)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_MOVZ:
		case C64_OP_MOVN: {
			uint64_t val = d->imm.value;
			if (d->rd.role == C64_REG_GPR) {
				while (i + 1u < body_n) {
					const c64_decoded *nx = &insns[i + 1u];
					if (nx->info->opcode != C64_OP_MOVK || nx->rd.role != C64_REG_GPR ||
						nx->rd.index != d->rd.index || nx->rd.width != d->rd.width)
						break;
					uint64_t mask = ~(UINT64_C(0xffff) << nx->imm.shift);
					if (word)
						mask &= UINT32_MAX;
					val = (val & mask) | nx->imm.value;
					++i;
				}
			}
			b->cur_skip_wt = i < 64u && ((b->skip_wt_mask & (UINT64_C(1) << i)) != 0);
			rv_base_li(b, dst, val);
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word || val <= UINT32_MAX)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_MOVK: {
			unsigned cur = rv_base_read_reg(b, d->rd, R_T0);
			uint64_t mask = ~(UINT64_C(0xffff) << d->imm.shift);
			if (word)
				mask &= UINT32_MAX;
			rv_base_li(b, R_T1, mask);
			b_alu(b, R_T0, 7, cur, R_T1, 0);
			if (d->imm.value) {
				rv_base_li(b, R_T1, d->imm.value);
				b_alu(b, dst, 6, R_T0, R_T1, 0);
			} else {
				b_mv(b, dst, R_T0);
			}
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_ADD_IMM:
		case C64_OP_ADDS_IMM:
		case C64_OP_SUB_IMM:
		case C64_OP_SUBS_IMM: {
			bool sub = op == C64_OP_SUB_IMM || op == C64_OP_SUBS_IMM;
			bool wfl = (d->info->effects & C64_EFFECT_WFLAGS) != 0;
			bool dead_rd = d->rd.role == C64_REG_ZR;
			bool sp_write = sp_guarded && d->rd.role == C64_REG_SP;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			int64_t imm = (int64_t)d->imm.value;
			bool sp_safe = sp_write && sub && !word && d->rn.role == C64_REG_SP &&
						imm > 0 && imm <= 32768 && b_sp_sub_witnessed(insns, i + 1u, body_n);
			bool sp_check = sp_write && !sp_safe;
			unsigned res_r = (sp_check || (wfl && dst == a_r)) ? R_A0 : dst;
			if (!dead_rd) {
				if (!sub && imm >= -2048 && imm <= 2047) {
					b_put(b, rv_i(word ? RV_IMMW : RV_IMM, res_r, 0, a_r, (int)imm));
				} else if (sub && -imm >= -2048 && -imm <= 2047) {
					b_put(b, rv_i(word ? RV_IMMW : RV_IMM, res_r, 0, a_r, (int)(-imm)));
				} else {
					rv_base_li(b, R_T1, d->imm.value);
					if (word)
						b_aluw(b, res_r, 0, a_r, R_T1, sub ? 32 : 0);
					else
						b_alu(b, res_r, 0, a_r, R_T1, sub ? 32 : 0);
				}
			}
			if (sp_check)
				b_emit_sp_guard(b, res_r, i, has_store);
			if (wfl && !unused_fl) {
				unsigned w = word ? 32u : 64u;
				uint64_t uimm = d->imm.value & c64_low_mask(w);
				bool as_sub = sub || (uimm && uimm != (UINT64_C(1) << (w - 1u)));
				uint64_t cmp_imm = (!sub && as_sub) ? ((0 - uimm) & c64_low_mask(w)) : uimm;
				unsigned fb = 0u;
				if (cmp_imm) {
					rv_base_li(b, R_T1, cmp_imm);
					fb = R_T1;
				}
				bool a_z32 = word && (a_r == 0 || (d->rn.role == C64_REG_GPR &&
							(zero32_gpr & (UINT32_C(1) << d->rn.index)) != 0));
				rv_base_defer_flags(b, false, as_sub, word, a_r, fb, dead_fl, a_z32, true);
				fs = (rv_base_flags){.valid = true, .is_sub = as_sub, .word = word};
				if (as_sub && word) {
					unsigned fa = a_z32 ? a_r : R_A3;
					if (!dead_rd && dst == fa) {
						b_mv(b, R_A3, fa);
						fa = R_A3;
					}
					fs.in_regs = true;
					fs.reg_a = (uint8_t)fa;
					fs.reg_b = (uint8_t)fb;
				} else {
					unsigned fa = a_r;
					if (!dead_rd && dst == a_r) {
						b_mv(b, R_A3, a_r);
						fa = R_A3;
					}
					fs.in_regs = true;
					fs.reg_a = (uint8_t)fa;
					fs.reg_b = (uint8_t)fb;
				}
			}
			rv_base_write_reg(b, d->rd, res_r, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				if (!word && !sub && d->rn.role == C64_REG_GPR &&
					(adrp_gpr & (UINT32_C(1) << d->rn.index)) && d->imm.value < 4096u)
					checked_gpr |= bit;
				else
					checked_gpr &= ~bit;
				adrp_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			} else if (d->rd.role == C64_REG_SP && !sp_write) {
				checked_gpr &= ~(UINT32_C(1) << 31);
			}
			break;
		}
		case C64_OP_ADD_SHIFT:
		case C64_OP_ADDS_SHIFT:
		case C64_OP_SUB_SHIFT:
		case C64_OP_SUBS_SHIFT:
		case C64_OP_ADD_EXT:
		case C64_OP_ADDS_EXT:
		case C64_OP_SUB_EXT:
		case C64_OP_SUBS_EXT: {
			bool sub = op == C64_OP_SUB_SHIFT || op == C64_OP_SUBS_SHIFT ||
						op == C64_OP_SUB_EXT || op == C64_OP_SUBS_EXT;
			bool wfl = (d->info->effects & C64_EFFECT_WFLAGS) != 0;
			bool dead_rd = d->rd.role == C64_REG_ZR;
			bool is_ext = op >= C64_OP_ADD_EXT;
			bool sp_write = sp_guarded && d->rd.role == C64_REG_SP;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			bool zba_folded = false;
			unsigned res_r = (sp_write || (wfl && (dst == a_r || dst == m_r))) ? R_A0 : dst;
			if (!sub && !wfl && !word && !dead_rd && b->has_zba) {
				if (!is_ext && d->shift == C64_SHIFT_LSL && d->amount >= 1u && d->amount <= 3u) {
					static const rv_scalar_op sh_ops[4] = {
						0, RV_SH1ADD, RV_SH2ADD, RV_SH3ADD};
					b_put(b, rv_scalar(sh_ops[d->amount], res_r, m_r, a_r));
					zba_folded = true;
				} else if (is_ext && (d->extend == C64_UXTX || d->extend == C64_SXTX) &&
						d->amount >= 1u && d->amount <= 3u) {
					static const rv_scalar_op sh_ops[4] = {
						0, RV_SH1ADD, RV_SH2ADD, RV_SH3ADD};
					b_put(b, rv_scalar(sh_ops[d->amount], res_r, m_r, a_r));
					zba_folded = true;
				} else if (is_ext && d->extend == C64_UXTW && d->amount <= 3u) {
					static const rv_scalar_op sh_uw[4] = {
						RV_ADD_UW, RV_SH1ADD_UW, RV_SH2ADD_UW, RV_SH3ADD_UW};
					b_put(b, rv_scalar(sh_uw[d->amount], res_r, m_r, a_r));
					zba_folded = true;
				}
			}
			bool m_z32 = false;
			if (!zba_folded) {
				if (is_ext) {
					m_r = rv_base_apply_extend(b, m_r, R_T1, d->extend, d->amount);
					m_z32 = !d->amount &&
							(d->extend == C64_UXTB || d->extend == C64_UXTH ||
							d->extend == C64_UXTW);
				} else {
					m_r = rv_base_apply_shift(b, m_r, R_T1, d->shift, d->amount, word, wfl);
					if (word) {
						if (d->amount)
							m_z32 = wfl || d->shift == C64_SHIFT_LSR;
						else
							m_z32 = m_r == 0 || (d->rm.role == C64_REG_GPR &&
									(zero32_gpr & (UINT32_C(1) << d->rm.index)) != 0);
					}
				}
				res_r = (sp_write || (wfl && (dst == a_r || dst == m_r))) ? R_A0 : dst;
				if (!dead_rd) {
					if (word)
						b_aluw(b, res_r, 0, a_r, m_r, sub ? 32 : 0);
					else
						b_alu(b, res_r, 0, a_r, m_r, sub ? 32 : 0);
				}
			}
			if (sp_write)
				b_emit_sp_guard(b, res_r, i, has_store);
			if (wfl && !unused_fl) {
				bool a_z32 = word && (a_r == 0 || (d->rn.role == C64_REG_GPR &&
							(zero32_gpr & (UINT32_C(1) << d->rn.index)) != 0));
				rv_base_defer_flags(b, false, sub, word, a_r, m_r, dead_fl, a_z32, m_z32);
				fs = (rv_base_flags){.valid = true, .is_sub = sub, .word = word};
				if (sub && word) {
					unsigned fa = a_z32 ? a_r : R_A3;
					unsigned fm = !m_r ? 0u : m_z32 ? m_r : R_A4;
					if (!dead_rd && dst == fa) {
						b_mv(b, R_A3, fa);
						fa = R_A3;
					}
					if (!dead_rd && dst == fm) {
						b_mv(b, R_A4, fm);
						fm = R_A4;
					}
					fs.in_regs = true;
					fs.reg_a = (uint8_t)fa;
					fs.reg_b = (uint8_t)fm;
				} else {
					unsigned fa = a_r, fm = m_r;
					if (!dead_rd && dst == a_r) {
						b_mv(b, R_A3, a_r);
						fa = R_A3;
					}
					if (!dead_rd && dst == m_r) {
						b_mv(b, R_A4, m_r);
						fm = R_A4;
					}
					fs.in_regs = true;
					fs.reg_a = (uint8_t)fa;
					fs.reg_b = (uint8_t)fm;
				}
			}
			rv_base_write_reg(b, d->rd, res_r, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				adrp_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			} else if (d->rd.role == C64_REG_SP && !sp_write) {
				checked_gpr &= ~(UINT32_C(1) << 31);
			}
			break;
		}
		case C64_OP_AND_IMM:
		case C64_OP_ORR_IMM:
		case C64_OP_EOR_IMM:
		case C64_OP_ANDS_IMM: {
			bool wfl = op == C64_OP_ANDS_IMM;
			bool is_and = op == C64_OP_AND_IMM || op == C64_OP_ANDS_IMM;
			bool sp_write = sp_guarded && d->rd.role == C64_REG_SP;
			unsigned out_r = sp_write ? R_A0 : dst;
			unsigned f3 = is_and ? 7u : op == C64_OP_ORR_IMM ? 6u : 4u;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			int64_t imm = (int64_t)d->imm.value;
			uint64_t uimm = word ? (d->imm.value & UINT32_MAX) : d->imm.value;
			bool imm_z32 = (d->imm.value >> 32) == 0;
			bool used_zbs = false;
			if (imm >= -2048 && imm <= 2047) {
				b_put(b, rv_i(RV_IMM, out_r, f3, a_r, (int)imm));
			} else if (b->has_zbs && !is_and && uimm && (uimm & (uimm - 1u)) == 0) {
				unsigned bit = (unsigned)__builtin_ctzll(uimm);
				b_put(b, rv_scalar(op == C64_OP_ORR_IMM ? RV_BSETI : RV_BINVI, out_r, a_r, bit));
				used_zbs = true;
			} else if (b->has_zbs && op == C64_OP_AND_IMM &&
					((!word && (~uimm) && ((~uimm) & ((~uimm) - 1u)) == 0) ||
					(word && (~(uint32_t)uimm) &&
					((~(uint32_t)uimm) & ((~(uint32_t)uimm) - 1u)) == 0))) {
				unsigned bit = word ? (unsigned)__builtin_ctz(~(uint32_t)uimm)
									: (unsigned)__builtin_ctzll(~uimm);
				b_put(b, rv_scalar(RV_BCLRI, out_r, a_r, bit));
				if (word)
					imm_z32 = false;
				used_zbs = true;
			} else if (b->has_zbs && op == C64_OP_ANDS_IMM && d->rd.role == C64_REG_ZR && uimm &&
					(uimm & (uimm - 1u)) == 0 &&
					(unsigned)__builtin_ctzll(uimm) < (word ? 31u : 63u)) {
				b_put(b, rv_scalar(RV_BEXTI, out_r, a_r, (unsigned)__builtin_ctzll(uimm)));
				used_zbs = true;
			} else {
				rv_base_li(b, R_T1, d->imm.value);
				b_alu(b, out_r, f3, a_r, R_T1, 0);
			}
			bool a_z32 = a_r == 0 || (d->rn.role == C64_REG_GPR &&
						(zero32_gpr & (UINT32_C(1) << d->rn.index)) != 0);
			if (word && !(imm_z32 && (is_and || a_z32)) && !(used_zbs && a_z32))
				b_zext32(b, out_r, out_r);
			if (sp_write)
				b_emit_sp_guard(b, out_r, i, has_store);
			if (wfl && !unused_fl) {
				rv_base_defer_flags(b, true, false, word, out_r, 0, dead_fl, true, true);
				fs = (rv_base_flags){.valid = true, .is_logic = true, .word = word,
									.in_regs = true, .reg_a = (uint8_t)out_r};
			}
			rv_base_write_reg(b, d->rd, out_r, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				bool keep_chk = is_and && !word &&
								((d->imm.value >> b_aperture_bits(b)) == 0 ||
								(d->rn.role == C64_REG_GPR &&
								(checked_gpr & (UINT32_C(1) << d->rn.index)) != 0));
				if (keep_chk)
					checked_gpr |= bit;
				else
					checked_gpr &= ~bit;
				adrp_gpr &= ~bit;
				if (word || (is_and && imm_z32))
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			} else if (d->rd.role == C64_REG_SP && !sp_write) {
				checked_gpr &= ~(UINT32_C(1) << 31);
			}
			break;
		}
		case C64_OP_AND_SHIFT:
		case C64_OP_ORR_SHIFT:
		case C64_OP_EOR_SHIFT:
		case C64_OP_ANDS_SHIFT:
		case C64_OP_BIC_SHIFT:
		case C64_OP_ORN_SHIFT:
		case C64_OP_EON_SHIFT:
		case C64_OP_BICS_SHIFT: {
			bool wfl = op == C64_OP_ANDS_SHIFT || op == C64_OP_BICS_SHIFT;
			bool inv = op >= C64_OP_BIC_SHIFT;
			unsigned f3 = (op == C64_OP_AND_SHIFT || op == C64_OP_ANDS_SHIFT ||
							op == C64_OP_BIC_SHIFT || op == C64_OP_BICS_SHIFT)
								? 7u
							: (op == C64_OP_ORR_SHIFT || op == C64_OP_ORN_SHIFT) ? 6u : 4u;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			m_r = rv_base_apply_shift(b, m_r, R_T1, d->shift, d->amount, word, false);
			if (inv) {
				if (b->has_zbb && f3 == 7u)
					b_put(b, rv_scalar(RV_ANDN, dst, a_r, m_r));
				else if (b->has_zbb && f3 == 6u)
					b_put(b, rv_scalar(RV_ORN, dst, a_r, m_r));
				else if (b->has_zbb && f3 == 4u)
					b_put(b, rv_scalar(RV_XNOR, dst, a_r, m_r));
				else {
					b_put(b, rv_i(RV_IMM, R_T1, 4, m_r, -1));
					b_alu(b, dst, f3, a_r, R_T1, 0);
				}
			} else if (f3 == 6u && a_r == 0) {
				b_mv(b, dst, m_r);
			} else {
				b_alu(b, dst, f3, a_r, m_r, 0);
			}
			bool a_z32 = a_r == 0 || (d->rn.role == C64_REG_GPR &&
						(zero32_gpr & (UINT32_C(1) << d->rn.index)) != 0);
			bool m_z32 = d->amount ? (word && d->shift == C64_SHIFT_LSR)
								: (m_r == 0 || (d->rm.role == C64_REG_GPR &&
								(zero32_gpr & (UINT32_C(1) << d->rm.index)) != 0));
			bool res_z32 = (!inv && a_z32 && m_z32) || (f3 == 7u && ((!inv && (a_z32 || m_z32)) ||
						(inv && a_z32)));
			if (word && !res_z32)
				b_zext32(b, dst, dst);
			if (wfl && !unused_fl) {
				rv_base_defer_flags(b, true, false, word, dst, 0, dead_fl, true, true);
				fs = (rv_base_flags){.valid = true, .is_logic = true, .word = word,
									.in_regs = true, .reg_a = (uint8_t)dst};
			}
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				bool is_mov = op == C64_OP_ORR_SHIFT && !word && d->rn.role == C64_REG_ZR &&
							!d->amount && d->rm.role == C64_REG_GPR &&
							(checked_gpr & (UINT32_C(1) << d->rm.index)) != 0;
				if (is_mov)
					checked_gpr |= bit;
				else
					checked_gpr &= ~bit;
				if (word || res_z32)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_UBFM:
		case C64_OP_SBFM:
		case C64_OP_BFM: {
			bool sign = op == C64_OP_SBFM;
			bool insert = op == C64_OP_BFM;
			unsigned width = word ? 32u : 64u;
			unsigned rotate = d->immr, imms = d->imms;
			unsigned from = rotate > imms ? 0u : rotate;
			unsigned to = rotate > imms ? width - rotate : 0u;
			unsigned length = imms - from + 1u;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned out_r = insert ? R_A0 : dst;
			bool out_z32 = false;
			if (from && (imms == 31u || imms == 63u)) {
				b_put(b, rv_i(imms == 31u ? RV_IMMW : RV_IMM, out_r, 5, a_r,
								(int)from + (sign ? 1024 : 0)));
				out_z32 = !sign && imms == 31u;
			} else if (to && length + to == width) {
				b_put(b, rv_i(word ? RV_IMMW : RV_IMM, out_r, 1, a_r, (int)to));
			} else if (!from && !to && !insert && sign && length == 32u) {
				b_sext32(b, out_r, a_r);
			} else if (!from && !to && !insert && !sign && length == 32u && b->has_zba) {
				b_zext32(b, out_r, a_r);
				out_z32 = true;
			} else if (!word && !from && to && !insert && !sign && length == 32u && b->has_zba) {
				b_put(b, rv_scalar(RV_SLLI_UW, out_r, a_r, to));
			} else if (!from && !to && !insert && !sign && length == 8u) {
				b_put(b, rv_i(RV_IMM, out_r, 7, a_r, 0xff));
				out_z32 = true;
			} else if (!from && !to && !insert && b->has_zbb &&
						((sign && length == 8u) || length == 16u)) {
				b_put(b, rv_scalar(length == 8u ? RV_SEXT_B : sign ? RV_SEXT_H : RV_ZEXT_H,
									out_r, a_r, 0));
				out_z32 = !sign && length == 16u;
			} else if (from && !sign && length == 1u && b->has_zbs) {
				b_put(b, rv_scalar(RV_BEXTI, out_r, a_r, from));
				out_z32 = true;
			} else {
				b_shli(b, out_r, a_r, 64u - from - length);
				if (sign)
					b_srai(b, out_r, out_r, 64u - length - to);
				else {
					b_srli(b, out_r, out_r, 64u - length - to);
					out_z32 = to + length <= 32u;
				}
			}
			if (insert) {
				if (length == width) {
					b_mv(b, dst, out_r);
				} else {
					unsigned old_r = rv_base_read_reg(b, d->rd, R_T1);
					uint64_t keep = ~(c64_low_mask(length) << to);
					rv_base_li(b, R_A3, keep);
					b_alu(b, R_A3, 7, old_r, R_A3, 0);
					b_alu(b, dst, 6, R_A3, out_r, 0);
				}
				out_z32 = false;
			}
			rv_base_write_reg(b, d->rd, dst, !out_z32);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word || out_z32)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_EXTR: {
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			unsigned sh = (unsigned)d->imm.value;
			if (!sh) {
				b_mv(b, dst, m_r);
			} else if (word) {
				b_put(b, rv_i(RV_IMMW, R_A3, 5, m_r, (int)sh));
				b_put(b, rv_i(RV_IMMW, R_A4, 1, a_r, (int)(32u - sh)));
				b_alu(b, dst, 6, R_A3, R_A4, 0);
			} else {
				b_srli(b, R_A3, m_r, sh);
				b_shli(b, R_A4, a_r, 64u - sh);
				b_alu(b, dst, 6, R_A3, R_A4, 0);
			}
			rv_base_write_reg(b, d->rd, dst, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_LSLV:
		case C64_OP_LSRV:
		case C64_OP_ASRV:
		case C64_OP_RORV: {
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			if (op == C64_OP_RORV) {
				if (b->has_zbb)
					b_put(b, rv_scalar(word ? RV_RORW : RV_ROR, dst, a_r, m_r));
				else {
					b->ok = false;
					break;
				}
			} else {
				unsigned f3 = op == C64_OP_LSLV ? 1u : 5u;
				unsigned f7 = op == C64_OP_ASRV ? 32u : 0u;
				if (word)
					b_aluw(b, dst, f3, a_r, m_r, f7);
				else
					b_alu(b, dst, f3, a_r, m_r, f7);
			}
			rv_base_write_reg(b, d->rd, dst, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_UDIV:
		case C64_OP_SDIV: {
			bool sign = op == C64_OP_SDIV;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			if (word && !(m_r == 0 || (d->rm.role == C64_REG_GPR &&
				(zero32_gpr & (UINT32_C(1) << d->rm.index)) != 0))) {
				b_zext32(b, R_T1, m_r);
				m_r = R_T1;
			}
			if (b->has_zicond) {
				unsigned q = dst == m_r ? R_A0 : dst;
				if (word)
					b_aluw(b, q, sign ? 4u : 5u, a_r, m_r, 1);
				else
					b_alu(b, q, sign ? 4u : 5u, a_r, m_r, 1);
				b_put(b, rv_scalar(RV_CZERO_EQZ, dst, q, m_r));
			} else {
				unsigned q = (dst != a_r && dst != m_r) ? dst : R_A0;
				b_mv(b, q, 0);
				uint32_t z = b_edge(b, rv_b(0, m_r, 0, 0));
				if (word)
					b_aluw(b, q, sign ? 4u : 5u, a_r, m_r, 1);
				else
					b_alu(b, q, sign ? 4u : 5u, a_r, m_r, 1);
				b_bind(b, z, b_off(b));
				dst = q;
			}
			rv_base_write_reg(b, d->rd, dst, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_CLZ:
		case C64_OP_REV64:
		case C64_OP_REV32: {
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			if (op == C64_OP_CLZ) {
				b_put(b, rv_scalar(word ? RV_CLZW : RV_CLZ, dst, a_r, 0));
			} else if (op == C64_OP_REV64) {
				b_put(b, rv_scalar(RV_REV8, dst, a_r, 0));
			} else {
				b_put(b, rv_scalar(RV_REV8, dst, a_r, 0));
				if (word)
					b_srli(b, dst, dst, 32);
				else
					b_put(b, rv_scalar(RV_RORI, dst, dst, 32));
			}
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word || op == C64_OP_CLZ)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_MADD:
		case C64_OP_MSUB:
		case C64_OP_SMADDL:
		case C64_OP_SMSUBL:
		case C64_OP_UMADDL:
		case C64_OP_UMSUBL: {
			bool sub = op == C64_OP_MSUB || op == C64_OP_SMSUBL || op == C64_OP_UMSUBL;
			bool lng = op >= C64_OP_SMADDL;
			bool u_lng = op == C64_OP_UMADDL || op == C64_OP_UMSUBL;
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			unsigned acc = rv_base_read_reg(b, d->ra, R_T2);
			if (lng) {
				if (u_lng) {
					b_zext32(b, R_T0, a_r);
					b_zext32(b, R_T1, m_r);
				} else {
					b_sext32(b, R_T0, a_r);
					b_sext32(b, R_T1, m_r);
				}
				b_alu(b, R_A0, 0, R_T0, R_T1, 1);
			} else if (word) {
				b_aluw(b, R_A0, 0, a_r, m_r, 1);
			} else {
				b_alu(b, R_A0, 0, a_r, m_r, 1);
			}
			if (acc == 0 && !sub) {
				b_mv(b, dst, R_A0);
			} else if (word) {
				b_aluw(b, dst, 0, acc, R_A0, sub ? 32 : 0);
			} else {
				b_alu(b, dst, 0, acc, R_A0, sub ? 32 : 0);
			}
			rv_base_write_reg(b, d->rd, dst, true);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_SMULH:
		case C64_OP_UMULH: {
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			b_alu(b, dst, op == C64_OP_SMULH ? 1u : 3u, a_r, m_r, 1);
			rv_base_write_reg(b, d->rd, dst, false);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				zero32_gpr &= ~bit;
			}
			break;
		}
		case C64_OP_CSEL: {
			if (d->select_kind == C64_INCREMENT && d->condition < C64_AL &&
				d->rn.role == C64_REG_ZR && d->rm.role == C64_REG_ZR) {
				if (!rv_base_cond_bool(b, &fs, (c64_condition)(d->condition ^ 1u))) {
					b->ok = false;
					break;
				}
				rv_base_write_reg(b, d->rd, R_A3, false);
				if (d->rd.role == C64_REG_GPR) {
					uint32_t bit = UINT32_C(1) << d->rd.index;
					checked_gpr &= ~bit;
					zero32_gpr |= bit;
				}
				fs.in_regs = false;
				break;
			}
			if (d->select_kind == C64_INCREMENT && d->condition < C64_AL &&
				d->rn.role == C64_REG_GPR && d->rm.role == C64_REG_GPR &&
				d->rn.index == d->rm.index) {
				if (!rv_base_cond_bool(b, &fs, (c64_condition)(d->condition ^ 1u))) {
					b->ok = false;
					break;
				}
				unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
				if (word)
					b_aluw(b, dst, 0, a_r, R_A3, 0);
				else
					b_alu(b, dst, 0, a_r, R_A3, 0);
				rv_base_write_reg(b, d->rd, dst, true);
				if (d->rd.role == C64_REG_GPR) {
					uint32_t bit = UINT32_C(1) << d->rd.index;
					checked_gpr &= ~bit;
					if (word)
						zero32_gpr |= bit;
					else
						zero32_gpr &= ~bit;
				}
				fs.in_regs = false;
				break;
			}
			if (!rv_base_cond_bool(b, &fs, d->condition)) {
				b->ok = false;
				break;
			}
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r = rv_base_read_reg(b, d->rm, R_T1);
			if (d->select_kind == C64_INCREMENT) {
				b_put(b, rv_i(word ? RV_IMMW : RV_IMM, R_T1, 0, m_r, 1));
				m_r = R_T1;
			} else if (d->select_kind == C64_INVERT) {
				b_put(b, rv_i(RV_IMM, R_T1, 4, m_r, -1));
				m_r = R_T1;
			} else if (d->select_kind == C64_NEGATE) {
				if (word)
					b_aluw(b, R_T1, 0, 0, m_r, 32);
				else
					b_alu(b, R_T1, 0, 0, m_r, 32);
				m_r = R_T1;
			}
			if (b->has_zicond) {
				if (a_r == 0) {
					b_put(b, rv_scalar(RV_CZERO_NEZ, dst, m_r, R_A3));
				} else if (m_r == 0) {
					b_put(b, rv_scalar(RV_CZERO_EQZ, dst, a_r, R_A3));
				} else {
					b_put(b, rv_scalar(RV_CZERO_EQZ, R_A0, a_r, R_A3));
					b_put(b, rv_scalar(RV_CZERO_NEZ, R_A4, m_r, R_A3));
					b_alu(b, dst, 6, R_A0, R_A4, 0);
				}
			} else {
				b_alu(b, R_A4, 0, 0, R_A3, 32);
				b_alu(b, R_A0, 4, a_r, m_r, 0);
				b_alu(b, R_A0, 7, R_A0, R_A4, 0);
				b_alu(b, dst, 4, m_r, R_A0, 0);
			}
			bool csel_z32 = word && d->select_kind == C64_SELECT &&
							(a_r == 0 || (d->rn.role == C64_REG_GPR &&
							(zero32_gpr & (UINT32_C(1) << d->rn.index)) != 0)) &&
							(m_r == 0 || (d->rm.role == C64_REG_GPR &&
							(zero32_gpr & (UINT32_C(1) << d->rm.index)) != 0));
			rv_base_write_reg(b, d->rd, dst, !csel_z32);
			if (d->rd.role == C64_REG_GPR) {
				uint32_t bit = UINT32_C(1) << d->rd.index;
				checked_gpr &= ~bit;
				if (word)
					zero32_gpr |= bit;
				else
					zero32_gpr &= ~bit;
			}
			fs.in_regs = false;
			break;
		}
		case C64_OP_CCMP: {
			bool cword = d->rn.width == 32;
			if (!rv_base_cond_bool(b, &fs, d->condition)) {
				b->ok = false;
				break;
			}
			uint32_t fal = b_edge(b, rv_b(0, R_A3, 0, 0));
			unsigned a_r = rv_base_read_reg(b, d->rn, R_T0);
			unsigned m_r;
			if (d->rm.role != C64_REG_NONE) {
				m_r = rv_base_read_reg(b, d->rm, R_T1);
			} else {
				rv_base_li(b, R_T1, d->imm.value);
				m_r = R_T1;
			}
			rv_base_defer_flags(b, false, d->subtract, cword, a_r, m_r, false, false, false);
			uint32_t done = b_edge(b, rv_j(0, 0));
			b_bind(b, fal, b_off(b));
			rv_base_li(b, R_A3, (uint64_t)d->fallback_nzcv << 28);
			b_put(b, rv_s(RV_STORE, 2, R_T6, R_A3, offsetof(c64_guest_context, nzcv)));
			b_addi(b, R_A4, 0, RV_FLAGS_PACKED);
			b_put(b, rv_s(RV_STORE, 3, R_FRAME, R_A4, offsetof(c64_native_frame, flag_kind)));
			b_bind(b, done, b_off(b));
			fs = (rv_base_flags){0};
			break;
		}
		case C64_OP_LDR:
		case C64_OP_LDR_SIGNED:
		case C64_OP_STR:
		case C64_OP_LDP:
		case C64_OP_LDPSW:
		case C64_OP_STP:
			b->cur_skip_wt = false;
			rv_base_emit_mem(b, d, i, sp_guarded, &checked_gpr, &adrp_gpr, &zero32_gpr, &has_store);
			break;
		default:
			b->ok = false;
			break;
		}
		adrp_gpr &= checked_gpr;
	}

	if (!b->ok) {
		c64_host_scratch_pop(b, bmark);
		return false;
	}

	if (has_store)
		b_addi(b, R_T4, R_T4, 1);

	uint64_t next_pc = last->pc.value + 4u;
	*count = 0;
	if (!(last->info->effects & C64_EFFECT_FLOW)) {
		successors[(*count)++] = (c64_guest_pc){next_pc};
		rv_base_emit_inline_link(b, next_pc, C64_EXIT_BLOCK, n);
	} else {
		switch (last->info->opcode) {
		case C64_OP_B: {
			uint64_t tgt = c64_pc_target(last).value;
			successors[(*count)++] = (c64_guest_pc){tgt};
			rv_base_emit_inline_link(b, tgt, C64_EXIT_BRANCH, n);
			break;
		}
		case C64_OP_BL: {
			uint64_t tgt = c64_pc_target(last).value;
			successors[(*count)++] = (c64_guest_pc){tgt};
			if (next_pc != tgt)
				successors[(*count)++] = (c64_guest_pc){next_pc};
			rv_base_li(b, rv_core[30], next_pc);
			if (a->link_count + 2u > C64_LINKS) {
				b->ok = false;
				break;
			}
			unsigned idx = a->link_count++;
			b->links[idx].has_irq_miss = false;
			if (b_has(b, C64_ASYNC_IRQ)) {
				b->links[idx].irq_miss = b_edge(b, rv_b(0, R_T3, 0, 0));
				b->links[idx].has_irq_miss = true;
			}
			a->links[idx] = (c64_direct_link){.target = {tgt}};
			b->links[idx].is_call = true;
			b->links[idx].kind = C64_EXIT_BRANCH;
			b->links[idx].retired = n;
			rv_base_emit_call(b, &a->links[idx], next_pc, n);
			break;
		}
		case C64_OP_RET: {
			unsigned rn = rv_base_read_reg(b, last->rn, R_A1);
			b_mv(b, R_A1, rn);
			b_put(b, rv_i(RV_JALR, 0, 0, R_RA, 0));
			break;
		}
		case C64_OP_BR:
		case C64_OP_BLR: {
			bool is_call = last->info->opcode == C64_OP_BLR;
			unsigned rn = rv_base_read_reg(b, last->rn, R_A1);
			b_mv(b, R_A1, rn);
			if (is_call) {
				successors[(*count)++] = (c64_guest_pc){next_pc};
				rv_base_li(b, rv_core[30], next_pc);
			}
			rv_base_emit_indirect(b, is_call, next_pc, n);
			break;
		}
		case C64_OP_B_COND:
		case C64_OP_CBZ:
		case C64_OP_CBNZ:
		case C64_OP_TBZ:
		case C64_OP_TBNZ: {
			uint64_t tgt = c64_pc_target(last).value;
			successors[(*count)++] = (c64_guest_pc){tgt};
			if (next_pc != tgt)
				successors[(*count)++] = (c64_guest_pc){next_pc};
			if (last->info->opcode == C64_OP_B_COND && last->condition >= C64_AL) {
				rv_base_emit_inline_link(b, tgt, C64_EXIT_BRANCH, n);
				break;
			}
			rv_base_flags tfs = fs;
			if (b->term_spill_edge && (!tfs.valid || !tfs.in_regs))
				b->ok = false;
			uint32_t taken;
			b_emit_cond_test(b, last, &fs, zero32_gpr, &taken);
			if (b->term_spill_edge == 2u)
				rv_base_defer_flags(b, tfs.is_logic, tfs.is_sub, tfs.word, tfs.reg_a, tfs.reg_b,
									false, true, true);
			rv_base_emit_inline_link(b, next_pc, C64_EXIT_BRANCH, n);
			b_bind(b, taken, b_off(b));
			if (b->term_spill_edge == 1u)
				rv_base_defer_flags(b, tfs.is_logic, tfs.is_sub, tfs.word, tfs.reg_a, tfs.reg_b,
									false, true, true);
			rv_base_emit_inline_link(b, tgt, C64_EXIT_BRANCH, n);
			break;
		}
		default:
			b->ok = false;
			break;
		}
	}

	rv_base_emit_cold_stubs(b, insns, n);

	bool ok = b->ok;
	c64_host_scratch_pop(b, bmark);
	if (!ok)
		return false;
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		c64_reloc rl = a->relocs[i];
		int64_t delta = (int64_t)rl.target - (int64_t)rl.offset;
		if (rl.target >= 4u * a->word_count ||
			(rl.kind == C64_RELOC_BRANCH && (delta < -4096 || delta > 4094)))
			return false;
	}
#if defined(C64_VERIFY_IR) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	if (c64_artifact_check_layout(a) != C64_OK)
		return false;
#endif
	return true;
}
