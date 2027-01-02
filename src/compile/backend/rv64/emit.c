#include "compile/backend/rv64/emitter.h"
#include "core/abi/exec_state.h"
#include "core/base/arena.h"
#include "core/vm/layout.h"
#include <string.h>

void rv_put(rv_emitter *e, uint32_t w) {
	if (e->status != C64_OK)
		return;
	if (!w)
		e->status = C64_ERR_FORMAT;
	else if (e->art->word_count == C64_CODE_WORDS)
		e->status = C64_ERR_CAPACITY;
	else
		e->art->words[e->art->word_count++] = w;
}
uint32_t rv_offset(const rv_emitter *e) {
	return 4 * e->art->word_count;
}

uint32_t rv_edge(rv_emitter *e, uint32_t w) {
	c64_artifact *a = e->art;
	if (a->reloc_count == C64_RELOCS) {
		e->status = C64_ERR_CAPACITY;
		return UINT32_MAX;
	}
	uint32_t index = a->reloc_count++;
	a->relocs[index] = (c64_reloc){rv_offset(e), UINT32_MAX,
									(w & 127) == RV_BRANCH ? C64_RELOC_BRANCH : C64_RELOC_JAL};
	rv_put(e, w);
	return index;
}
void rv_bind(rv_emitter *e, uint32_t edge, uint32_t offset) {
	if (e->tramp_count) {
		for (unsigned k = 0; k < e->tramp_count; ++k)
			if (e->tramp_from[k] == edge) {
				edge = e->tramp_to[k];
				break;
			}
	}
	if (edge < e->art->reloc_count) {
		e->art->relocs[edge].target = offset;
		if (offset == rv_offset(e))
			e->vset_pos = 0;
	}
}
void rv_split_cold(rv_emitter *e) {
	e->vset_word = 0;
	e->vset_pos = 0;
	e->vxrm_mode = 0;
	c64_artifact *a = e->art;
	if (!e->chain || a->key.exact)
		return;
	uint32_t orig_relocs = a->reloc_count;
	unsigned need = 0;
	for (uint32_t i = 0; i < orig_relocs; ++i)
		if (a->relocs[i].kind == C64_RELOC_BRANCH && a->relocs[i].target == UINT32_MAX)
			++need;
	if (need > RV_COLD_TRAMPS || a->reloc_count + need > C64_RELOCS ||
		a->word_count + need > C64_CODE_WORDS)
		return;
	for (uint32_t i = 0; i < orig_relocs; ++i) {
		if (a->relocs[i].kind != C64_RELOC_BRANCH || a->relocs[i].target != UINT32_MAX)
			continue;
		uint32_t tramp = rv_edge(e, rv_j(0, 0));
		if (tramp == UINT32_MAX)
			return;
		a->relocs[i].target = a->relocs[tramp].offset;
		e->tramp_from[e->tramp_count] = (uint16_t)i;
		e->tramp_to[e->tramp_count] = (uint16_t)tramp;
		++e->tramp_count;
	}
	a->cold_offset = rv_offset(e);
}
void rv_checkpoint(rv_emitter *e, c64_deopt point) {
	if (e->art->deopt_count == C64_DEOPTS)
		e->status = C64_ERR_CAPACITY;
	else
		e->art->deopts[e->art->deopt_count++] = point;
}
void rv_leave(rv_emitter *e) {
	if (e->exit_count == C64_RELOCS)
		e->status = C64_ERR_CAPACITY;
	else
		e->exits[e->exit_count++] = rv_edge(e, rv_j(0, 0));
}

void rv_addi(rv_emitter *e, unsigned rd, unsigned src, int imm) {
	rv_put(e, rv_i(RV_IMM, rd, 0, src, imm));
}
void rv_move(rv_emitter *e, unsigned rd, unsigned src) {
	if (rd != src)
		rv_addi(e, rd, src, 0);
}
void rv_alu(rv_emitter *e, unsigned rd, unsigned f, unsigned a, unsigned b, unsigned hi) {
	rv_put(e, rv_r(RV_OP, rd, f, a, b, hi));
}
void rv_shift_i(rv_emitter *e, unsigned rd, unsigned src, unsigned n, unsigned mode) {
	rv_put(e, rv_i(RV_IMM, rd, mode == C64_SHIFT_LSL ? 1u : 5u, src,
					(int)n + (mode == C64_SHIFT_ASR ? 1024 : 0)));
}
void rv_extend(rv_emitter *e, unsigned rd, unsigned src, unsigned bits, bool sign) {
	if (!sign && bits == 32 && rv_has(e, C64_ZBA))
		rv_put(e, rv_scalar(RV_ADD_UW, rd, src, 0));
	else if (e->word_mask && !sign && bits == 32)
		rv_alu(e, rd, 7, src, R_A7, 0);
	else if (rv_has(e, C64_ZBB) && ((sign && bits == 8) || bits == 16))
		rv_put(e, rv_scalar(bits == 8 ? RV_SEXT_B : sign ? RV_SEXT_H : RV_ZEXT_H, rd, src, 0));
	else if (!sign && bits <= 11)
		rv_put(e, rv_i(RV_IMM, rd, 7, src, (int)c64_low_mask(bits)));
	else if (bits == 64)
		rv_move(e, rd, src);
	else if (bits == 32 && sign)
		rv_put(e, rv_i(RV_IMMW, rd, 0, src, 0));
	else {
		rv_shift_i(e, rd, src, 64 - bits, C64_SHIFT_LSL);
		rv_shift_i(e, rd, rd, 64 - bits, sign ? C64_SHIFT_ASR : C64_SHIFT_LSR);
	}
}
void rv_li(rv_emitter *e, unsigned rd, uint64_t v) {
	int low = (int)(v & 4095);
	if (low >= 2048)
		low -= 4096;
	if (v == (uint64_t)(int64_t)low) {
		rv_addi(e, rd, 0, low);
		return;
	}
	if (e->page_base_live && e->page_base_reg && rd != e->page_base_reg) {
		int64_t diff = (int64_t)(v - e->page_base_hi);
		if (diff >= -2048 && diff <= 2047) {
			rv_addi(e, rd, e->page_base_reg, (int)diff);
			return;
		}
	}
	if (e->loop_const_live) {
		for (unsigned k = 0; k < e->loop_const_count; ++k) {
			unsigned reg = e->loop_const[k].reg;
			if (rd == reg)
				continue;
			int64_t diff = (int64_t)(v - e->loop_const[k].val);
			if (diff == 0) {
				rv_move(e, rd, reg);
				return;
			}
			if (diff >= -2048 && diff <= 2047) {
				rv_addi(e, rd, reg, (int)diff);
				return;
			}
		}
	}
	uint64_t upper = (v - (uint64_t)(int64_t)low) >> 12;
	if (v == c64_sign_extend(v, 32)) {
		rv_put(e, rv_u(RV_LUI, rd, (unsigned)upper & 0xfffff));
		if (low)
			rv_put(e, rv_i(RV_IMMW, rd, 0, rd, low));
	} else if (v <= UINT32_MAX && rv_has(e, C64_ZBA)) {
		rv_li(e, rd, c64_sign_extend(v, 32));
		rv_extend(e, rd, rd, 32, false);
	} else {
		unsigned tz = (unsigned)__builtin_ctzll(v);
		if (tz > 0) {
			int64_t s = (int64_t)v >> tz;
			if (s >= -2048 && s <= 2047) {
				rv_addi(e, rd, 0, (int)s);
				rv_shift_i(e, rd, rd, tz, C64_SHIFT_LSL);
				return;
			}
			if (s == (int64_t)(int32_t)s) {
				rv_li(e, rd, (uint64_t)s);
				rv_shift_i(e, rd, rd, tz, C64_SHIFT_LSL);
				return;
			}
		}
		rv_li(e, rd, c64_sign_extend(upper, 52));
		rv_shift_i(e, rd, rd, 12, C64_SHIFT_LSL);
		if (low)
			rv_addi(e, rd, rd, low);
	}
}

static void saved_registers(rv_emitter *e, bool restore) {
	const unsigned fixed[] = {R_RA, R_FRAME, R_CTX, R_LIMIT};
	for (unsigned i = 0; i < 4 + e->registers; ++i) {
		unsigned reg = i < 4 ? fixed[i] : 19 + i - 4;
		int off = (int)(i * 8);
		rv_put(e, restore ? rv_i(RV_LOAD, reg, 3, R_SP, off) : rv_s(RV_STORE, 3, R_SP, reg, off));
	}
}

/* Type-changing views remain explicit in verified IR. Once selected they
	share one machine interval whenever the register representation agrees. */
static void machine_views(c64_ir *u, const c64_upper *upper) {
	size_t amark = 0;
	c64_value *alias = c64_host_scratch_push(((size_t)u->values + 1u) * sizeof(*alias), &amark);
	if (!alias)
		return;
	alias[0] = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		c64_ir_op *p = &u->ops[i];
		p->a = alias[p->a];
		p->b = alias[p->b];
		p->c = alias[p->c];
		if (!p->dst)
			continue;
		alias[p->dst] = p->dst;
		if (p->tag == C64_IR_ADDRESS ||
			(p->tag == C64_IR_EXTEND && (p->bits == 64 ||
			(p->bits == 32 && !p->mode && upper[p->a - 1] == C64_UPPER_ZERO))))
			alias[p->dst] = p->a;
	}
	u->term.value = alias[u->term.value];
	c64_host_scratch_pop(alias, amark);
}


rv_emitter *rv_emitter_alloc(const c64_ir *u, c64_artifact *a, size_t *mark) {
	size_t nops = u->count ? (size_t)u->count : 1u;
	size_t nvals = u->values ? (size_t)u->values : 1u;
	size_t dyn_bytes = 0;
	/* Order by decreasing alignment (8 -> 4 -> 2 -> 1) so every slice is naturally aligned. */
	size_t off_vec_cold = 0, off_origin_helpers = 0, off_origin_hidx = 0;
	if (u->vector_prefix) {
		off_vec_cold = dyn_bytes;
		dyn_bytes = (dyn_bytes + (size_t)C64_BLOCK_INSNS * sizeof(*((rv_emitter *)0)->vec_cold) + 7u) &
					~(size_t)7u;
		off_origin_helpers = dyn_bytes;
		dyn_bytes = (dyn_bytes + (size_t)u->vector_prefix * sizeof(c64_helper) + 7u) & ~(size_t)7u;
	}
	size_t off_patterns = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(struct rv_pattern) + 7u) & ~(size_t)7u;
	size_t off_sel_fold = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(struct rv_sel_fold) + 7u) & ~(size_t)7u;
	size_t off_addr_base = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(c64_value) + 7u) & ~(size_t)7u;
	size_t off_side_flag = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int32_t) + 7u) & ~(size_t)7u;
	size_t off_ccmp_flag = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int32_t) + 7u) & ~(size_t)7u;
	size_t off_last = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(uint32_t) + 7u) & ~(size_t)7u;
	size_t off_uses = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(uint32_t) + 7u) & ~(size_t)7u;
	size_t off_locations = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(int) + 7u) & ~(size_t)7u;
	size_t off_upper = dyn_bytes;
	dyn_bytes = (dyn_bytes + nvals * sizeof(c64_upper) + 7u) & ~(size_t)7u;
	size_t off_exits = 0;
	if (!(a->key.flags & C64_CHAIN)) {
		off_exits = dyn_bytes;
		dyn_bytes += C64_RELOCS * sizeof(uint32_t);
	}
	size_t off_disp = dyn_bytes;
	dyn_bytes = (dyn_bytes + nops * sizeof(int16_t) + 1u) & ~(size_t)1u;
	size_t off_fz_end = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	size_t off_dc_end = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	size_t off_ddst = dyn_bytes;
	dyn_bytes += nops * sizeof(uint16_t);
	if (u->vector_prefix) {
		off_origin_hidx = dyn_bytes;
		dyn_bytes += (size_t)u->instructions * sizeof(uint16_t);
	}
	size_t off_fmode = dyn_bytes;
	dyn_bytes += nops * sizeof(uint8_t);
	size_t off_op_bools = dyn_bytes;
	dyn_bytes += nops * 6u * sizeof(bool);
	size_t off_val_bools = dyn_bytes;
	dyn_bytes += nvals * 5u * sizeof(bool);
	size_t off_inst = 0;
	if (a->key.exact) {
		off_inst = dyn_bytes;
		dyn_bytes += C64_CODE_WORDS * sizeof(uint8_t);
	}
	size_t ep_aligned = (sizeof(rv_emitter) + 7u) & ~(size_t)7u;
	uint8_t *ebuf = c64_host_scratch_push(ep_aligned + dyn_bytes, mark);
	if (!ebuf)
		return nullptr;
	rv_emitter *ep = (rv_emitter *)(void *)ebuf;
	memset(ep, 0, offsetof(rv_emitter, fault_zext_ops));
	uint8_t *dyn = ebuf + ep_aligned;
	memset(dyn, 0, dyn_bytes);
	ep->art = a;
	ep->unit = u;
	ep->chain = (a->key.flags & C64_CHAIN) != 0;
	ep->vec_cold = u->vector_prefix ? (struct rv_vec_cold *)(void *)(dyn + off_vec_cold) : nullptr;
	ep->origin_helpers = u->vector_prefix ? (c64_helper *)(void *)(dyn + off_origin_helpers) : nullptr;
	ep->origin_helper_idx = u->vector_prefix ? (uint16_t *)(void *)(dyn + off_origin_hidx) : nullptr;
	if (u->vector_prefix) {
		uint16_t nh = 0;
		for (uint32_t i = 0; i < u->instructions && nh < u->vector_prefix; ++i) {
			if (u->origins[i].opcode == C64_OP_SIMD &&
				c64_helper_classify(u->origins[i].word, &ep->origin_helpers[nh])) {
				ep->origin_helper_idx[i] = (uint16_t)(nh + 1u);
				++nh;
			}
		}
	}
	ep->patterns = (struct rv_pattern *)(void *)(dyn + off_patterns);
	ep->sel_fold = (struct rv_sel_fold *)(void *)(dyn + off_sel_fold);
	ep->address_base = (c64_value *)(void *)(dyn + off_addr_base);
	ep->side_flag = (int32_t *)(void *)(dyn + off_side_flag);
	ep->ccmp_flag = (int32_t *)(void *)(dyn + off_ccmp_flag);
	ep->last = (uint32_t *)(void *)(dyn + off_last);
	ep->uses = (uint32_t *)(void *)(dyn + off_uses);
	ep->locations = (int *)(void *)(dyn + off_locations);
	ep->upper = (c64_upper *)(void *)(dyn + off_upper);
	ep->exits = ep->chain ? nullptr : (uint32_t *)(void *)(dyn + off_exits);
	ep->displacement = (int16_t *)(void *)(dyn + off_disp);
	ep->fault_zext_end = (uint16_t *)(void *)(dyn + off_fz_end);
	ep->dead_const_end = (uint16_t *)(void *)(dyn + off_dc_end);
	ep->diamond_dst = (uint16_t *)(void *)(dyn + off_ddst);
	ep->flag_mode = dyn + off_fmode;
	bool *ob = (bool *)(void *)(dyn + off_op_bools);
	ep->dead_write = ob;
	ep->word_store = ob + nops;
	ep->aligned = ob + 2u * nops;
	ep->signed_load = ob + 3u * nops;
	ep->dead_flags = ob + 4u * nops;
	ep->guarded = ob + 5u * nops;
	bool *vb = (bool *)(void *)(dyn + off_val_bools);
	ep->canonical_import = vb;
	ep->low_only = vb + nvals;
	ep->omit = vb + 2u * nvals;
	ep->checked_val = vb + 3u * nvals;
	ep->preloaded_import = vb + 4u * nvals;
	ep->instrumentation = a->key.exact ? (dyn + off_inst) : nullptr;
	if (u->vector_prefix)
		memset(ep->simd_flag, 0, u->instructions * sizeof(ep->simd_flag[0]));
	return ep;
}

void rv_emitter_free(rv_emitter *e, size_t mark) {
	c64_host_scratch_pop(e, mark);
}

static c64_status rv_lower_impl(c64_ir *u_mut, const c64_ir *u, c64_artifact *a, bool seal,
								bool verify) {
	if (u && u->count > RV_VALUES)
		return C64_ERR_CAPACITY;
#if defined(C64_VERIFY_IR) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
	verify = true;
#endif
	if (!u || !a || (verify && c64_ir_verify(u) != C64_VERIFY_OK) || u->values > RV_VALUES ||
		u->instructions != a->key.count || u->entry.value != a->key.pc.value)
		return C64_ERR_FORMAT;
	for (uint32_t i = 0; i < u->instructions; ++i)
		if (u->origins[i].word != a->key.source[i])
			return C64_ERR_FORMAT;
	a->link_count = a->word_count = a->reloc_count = a->deopt_count = 0;
	a->deferred_edges = 0;
	a->cold_offset = 0;
	a->kills_entry_flags = false;
	a->is_baseline = false;
	size_t emark = 0;
	rv_emitter *ep = rv_emitter_alloc(u, a, &emark);
	if (!ep)
		return C64_ERR_NOMEM;
	for (unsigned i = 0; i < 32; ++i)
		a->host[i] = 0;
	if (ep->chain)
		rv_capsule_plan(ep, u);
	c64_ir_upper_bits(u, ep->upper);
	if (ep->chain && u_mut)
		machine_views(u_mut, ep->upper);
	rv_allocate(ep, u);
	c64_status res = ep->status;
	if (res != C64_OK) {
		c64_host_scratch_pop(ep, emark);
		return res;
	}
	if (ep->chain) {
		if (u->libc_thunk) {
			uint32_t got_pfail = UINT32_MAX, got_vfail = UINT32_MAX;
			if (u->plt_got_guarded && u->plt_got_addr && !(u->plt_got_addr & 7u) &&
				u->plt_target && rv_has(ep, C64_DIRECT_VA) &&
				u->plt_got_addr + 8u <= rv_aperture(ep)) {
				rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, permissions)));
				rv_li(ep, R_T1, u->plt_got_addr >> 12);
				rv_alu(ep, R_T0, 0, R_T0, R_T1, 0);
				rv_put(ep, rv_i(RV_LOAD, R_T0, 4, R_T0, 0));
				rv_put(ep, rv_i(RV_IMM, R_T0, 7, R_T0, C64_PERM_READ));
				got_pfail = rv_edge(ep, rv_b(0, R_T0, 0, 0));
				rv_li(ep, R_T1, u->plt_got_addr);
				if (rv_has(ep, C64_BIASED)) {
					rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, bias)));
					rv_alu(ep, R_T1, 0, R_T1, R_T0, 0);
				}
				rv_put(ep, rv_i(RV_LOAD, R_T0, 3, R_T1, 0));
				rv_li(ep, R_T1, u->plt_target);
				got_vfail = rv_edge(ep, rv_b(1, R_T0, R_T1, 0));
			}
			rv_libc_thunk_prefix(ep, u->libc_thunk);
			if (got_pfail != UINT32_MAX) {
				rv_bind(ep, got_pfail, rv_offset(ep));
				rv_bind(ep, got_vfail, rv_offset(ep));
			}
		}
		rv_capsule_transfer(ep, true);
		rv_select(ep, u);
		if (a->key.exact && ep->status == C64_OK)
			rv_measure(ep);
		for (uint32_t i = 0; i < a->reloc_count && ep->status == C64_OK; ++i) {
			c64_reloc r = a->relocs[i];
			int64_t delta = (int64_t)r.target - r.offset;
			if (r.kind == C64_RELOC_BRANCH && (delta < -4096 || delta > 4094))
				ep->status = C64_ERR_CAPACITY;
		}
		res = ep->status == C64_OK && seal ? c64_artifact_seal(a) : ep->status;
		c64_host_scratch_pop(ep, emark);
		return res;
	}
	rv_addi(ep, R_SP, R_SP, -(int)ep->frame_bytes);
	saved_registers(ep, false);
	rv_move(ep, R_FRAME, R_A0);
	rv_move(ep, R_LIMIT, R_A1);
	rv_put(ep, rv_i(RV_LOAD, R_CTX, 3, R_FRAME, offsetof(c64_native_frame, ctx)));
	rv_select(ep, u);
	for (uint32_t i = 0; i < ep->exit_count; ++i)
		rv_bind(ep, ep->exits[i], rv_offset(ep));
	saved_registers(ep, true);
	rv_addi(ep, R_SP, R_SP, (int)ep->frame_bytes);
	rv_put(ep, rv_i(RV_JALR, 0, 0, R_RA, 0));
	res = ep->status == C64_OK && seal ? c64_artifact_seal(a) : ep->status;
	c64_host_scratch_pop(ep, emark);
	return res;
}

c64_status rv_lower(const c64_ir *u, c64_artifact *a, bool seal) {
	if (u && u->count > RV_VALUES)
		return C64_ERR_CAPACITY;
	if (!u || !a || !(a->key.flags & C64_CHAIN))
		return rv_lower_impl(nullptr, u, a, seal, true);
	c64_ir machine = *u;
	size_t omark = 0;
	c64_ir_op *ops = c64_host_scratch_push(u->count * sizeof(*ops), &omark);
	if (!ops)
		return C64_ERR_NOMEM;
	machine.ops = memcpy(ops, u->ops, u->count * sizeof(*ops));
	c64_status st = rv_lower_impl(&machine, &machine, a, seal, true);
	c64_host_scratch_pop(ops, omark);
	return st;
}

c64_status rv_lower_inplace(c64_ir *u, c64_artifact *a, bool seal) {
	return rv_lower_impl(u, u, a, seal, false);
}

c64_status rv_compile(const c64_ir *u, c64_artifact *a) {
	if (c64_ir_verify(u) != C64_VERIFY_OK)
		return C64_ERR_FORMAT;
	return rv_lower(u, a, true);
}
