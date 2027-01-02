#include "runtime/jit/jit.h"
#include "compile/cache/storage.h"
#include "compile/pool/compiler.h"
#include "core/base/arena.h"
#include <string.h>

static void cfg_finish_node(c64_cfg_node *n, const c64_decoded *last) {
	c64_guest_pc next = {last->pc.value + 4};
	switch (last->info->form) {
	case C64_FORM_SVC:
		return;
	case C64_FORM_BR_REG:
		if (last->info->opcode == C64_OP_BLR)
			n->successor[n->count++] = next;
		return;
	case C64_FORM_B26:
	case C64_FORM_CB19:
	case C64_FORM_TB14:
	case C64_FORM_COND19:
		n->successor[n->count++] = (c64_guest_pc){c64_pc_target(last).value};
		if (last->info->opcode == C64_OP_BL)
			n->is_call = true;
		if (last->info->opcode == C64_OP_B)
			return;
		break;
	default:
		break;
	}
	if (!n->count || next.value != n->successor[0].value)
		n->successor[n->count++] = next;
}

static bool writes_x30(const c64_decoded *d, const c64_helper *h) {
	if (d->info->opcode == C64_OP_SIMD)
		return (h->effects.write_gpr & (UINT32_C(1) << 30)) != 0;
	if (d->info->effects & C64_EFFECT_LINK)
		return true;
	bool reads_rd = (d->info->effects & C64_EFFECT_WRITE) != 0 ||
					d->info->form == C64_FORM_CB19 || d->info->form == C64_FORM_TB14;
	if (!reads_rd && !(d->info->effects & C64_EFFECT_FLOW)) {
		if (d->rd.role == C64_REG_GPR && d->rd.index == 30)
			return true;
		if (d->rt2.role == C64_REG_GPR && d->rt2.index == 30)
			return true;
	}
	if ((d->info->form == C64_FORM_SINGLE || d->info->form == C64_FORM_PAIR) &&
		(d->address_mode == C64_ADDR_PRE || d->address_mode == C64_ADDR_POST) &&
		d->rn.role == C64_REG_GPR && d->rn.index == 30)
		return true;
	return false;
}

static bool same_or_adj_static_page(c64_engine *e, const c64_frozen *r, uint64_t base_page,
									uint64_t addr, uint64_t *second_page, bool mark,
									bool allow_leaf_far) {
	uint64_t pg = addr / C64_PAGE_SIZE;
	if (pg == base_page)
		return true;
	if (!r->static_code || r->key.exact || !(r->key.flags & C64_CHAIN) ||
		!(r->key.flags & (C64_OPEN_BUDGET | C64_FAST_STORES)))
		return false;
	int64_t delta = (int64_t)pg - (int64_t)base_page;
	if (allow_leaf_far ? (delta < -32767 || delta > 32767) : (delta != 1 && delta != -1))
		return false;
	if (*second_page && pg != *second_page)
		return false;
	if (!*second_page) {
		if (mark) {
			if (!c64_vm_mark_translated(e->vm, addr))
				return false;
		} else {
			c64_vm_rdlock(e->vm);
			c64_page *p = c64_translate_page(e->vm, pg);
			bool ok = p && p->static_code && !(p->permissions & C64_PERM_WRITE);
			c64_vm_rdunlock(e->vm);
			if (!ok)
				return false;
		}
		*second_page = pg;
	}
	return true;
}

static bool can_inline_leaf_bl(c64_engine *e, const c64_frozen *r, c64_guest_pc block_pc,
								uint64_t target, uint64_t second_page, const c64_guest_pc *visited,
								unsigned vcount, unsigned side_exits, unsigned ext_exits) {
	const bool direct_fast = !e->vm->remote && e->vm->direct.mapping && e->vm->direct.permissions;
	const bool vm_threaded = direct_fast && __atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED);
	const uint8_t *direct_perms = direct_fast ? e->vm->direct.permissions : nullptr;
	const uint64_t direct_ap = direct_fast ? c64_vm_aperture(e->vm) : 0u;
	const uintptr_t direct_bias = direct_fast ? e->vm->direct.bias : 0u;
	/* Fast-reject non-leaf prologues (stp x29, x30, [sp, ...] / sub sp, sp, ...) before locking. */
	if (direct_fast && !(target & 3u) && target < direct_ap) {
		uint64_t tpg = target >> 12;
		uint8_t perm = vm_threaded ? __atomic_load_n(&direct_perms[tpg], __ATOMIC_ACQUIRE)
									: direct_perms[tpg];
		if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_WRITE | C64_PERM_MAY_BUS)) !=
			(C64_PERM_EXEC | C64_PERM_READ))
			return false;
		uint32_t w0;
		memcpy(&w0, (const void *)(direct_bias + target), sizeof(w0));
		if ((w0 & 0x3bc07fffu) == 0x29007bfdu || (w0 & 0x7fc003ffu) == 0x510003ffu)
			return false;
	}
	uint64_t base_page = block_pc.value / C64_PAGE_SIZE;
	uint64_t tmp_second = second_page;
	if (!same_or_adj_static_page(e, r, base_page, target, &tmp_second, false, true))
		return false;
	bool is_ifunc = false;
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target, &is_ifunc))
		return false;
	for (unsigned j = 0; j < vcount; ++j)
		if (visited[j].value == target)
			return false;
	c64_guest_pc cur = {target}, seen[24];
	unsigned leaf_sides = 0, leaf_ext = 0;
	uint64_t cached_pg = UINT64_MAX;
	for (unsigned step = 0; step < 24; ++step) {
		if (vcount + 1 + step >= C64_BLOCK_INSNS ||
			!same_or_adj_static_page(e, r, base_page, cur.value, &tmp_second, false, true))
			return false;
		for (unsigned j = 0; j < vcount; ++j)
			if (visited[j].value == cur.value)
				return false;
		for (unsigned j = 0; j < step; ++j)
			if (seen[j].value == cur.value)
				return false;
		seen[step] = cur;
		uint32_t word;
		if (direct_fast && !(cur.value & 3u) && cur.value < direct_ap) {
			uint64_t pg = cur.value >> 12;
			if (pg != cached_pg) {
				uint8_t perm = vm_threaded ? __atomic_load_n(&direct_perms[pg], __ATOMIC_ACQUIRE)
											: direct_perms[pg];
				if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
					(C64_PERM_EXEC | C64_PERM_READ))
					return false;
				cached_pg = pg;
			}
			memcpy(&word, (const void *)(direct_bias + cur.value), sizeof(word));
		} else if (c64_vm_fetch(e->vm, cur.value, &word, nullptr) != C64_OK)
			return false;
		c64_decoded ld;
		c64_helper lh;
		if (!c64_jit_decode_tier(cur, word, &r->profile, r->key.flags, &ld, &lh))
			return false;
		if (word == 0xd65f03c0u)
			return true;
		if (writes_x30(&ld, &lh))
			return false;
		if (ld.info->effects & C64_EFFECT_FLOW) {
			if (ld.info->opcode == C64_OP_B) {
				cur = c64_trace_next(cur, word);
				continue;
			}
			bool cond = ld.info->form == C64_FORM_CB19 || ld.info->form == C64_FORM_TB14 ||
						ld.info->form == C64_FORM_COND19;
			if (!cond)
				return false;
			uint64_t ctgt = c64_pc_target(&ld).value;
			for (unsigned j = 0; j < vcount; ++j)
				if (visited[j].value == ctgt)
					return false;
			for (unsigned j = 0; j <= step; ++j)
				if (seen[j].value == ctgt)
					return false;
			bool short_fwd = (r->key.flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) && ctgt > cur.value &&
							ctgt - cur.value <= 64;
			unsigned cur_sides = side_exits + leaf_sides;
			unsigned ext_cap = 6u;
			if (leaf_sides >= 2 || cur_sides >= 12 || (!short_fwd && ext_exits + leaf_ext >= ext_cap))
				return false;
			++leaf_sides;
			if (!short_fwd)
				++leaf_ext;
		}
		cur.value += 4;
	}
	return false;
}

static c64_status freeze_impl(c64_engine *e, c64_guest_pc pc, unsigned flags, c64_frozen *r,
								c64_cfg_node *n, c64_decoded *predecoded, uint8_t single_mode,
								bool *used_single) {
	c64_block_key *k = &r->key;
	r->profile = e->profile;
	r->predecoded = nullptr;
	r->libc_thunk = 0;
	r->libc_thunk_mops = false;
	r->unguarded = (flags & (C64_GUARD | C64_INDEX_GUARD)) !=
					(e->jit->flags & (C64_GUARD | C64_INDEX_GUARD));
	r->kills_flags_known = false;
	r->kills_flags = false;
	r->baseline = false;
	r->tier_up_mode = 0;
	r->plt_reg_a = 0;
	r->plt_reg_b = 0;
	r->plt_got_guarded = false;
	r->plt_target = 0;
	r->plt_got_addr = 0;
	if (used_single)
		*used_single = false;
	const bool vm_threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED);
	if (!e->jit->exact &&
		(flags & (C64_CHAIN | C64_DIRECT_VA)) == (C64_CHAIN | C64_DIRECT_VA) &&
		((flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) || vm_threaded)) {
		bool is_ifunc = false;
		const c64_thunk_hooks *th = __builtin_expect(vm_threaded, 0)
										? __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE)
										: __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_RELAXED);
		uint16_t tk = c64_thunk_lookup(th, e->vm, pc.value, &is_ifunc);
		bool is_math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
						(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
		if (tk && !is_ifunc && (!is_math || !c64_vm_strict_fp(e->vm)))
			r->libc_thunk = tk;
	}
	uint64_t page_gen = 0;
	r->static_code = c64_vm_mark_translated_ex(e->vm, pc.value, &page_gen);
	bool single_block = single_mode == 1u || (single_mode == 2u && !r->static_code);
	k->pc = pc;
	k->mapping_epoch = e->vm->mapping_epoch;
	k->generation = page_gen;
	k->profile = e->jit->profile;
	k->image = e->jit->image;
	k->abi = C64_NATIVE_ABI;
	k->exact = e->jit->exact;
	k->count = 0;
	k->flags = flags;
	size_t vmark = 0;
	c64_guest_pc *visited = c64_host_scratch_push(C64_BLOCK_INSNS * sizeof(*visited), &vmark);
	if (!visited)
		return C64_ERR_NOMEM;
	c64_guest_pc here = pc;
	uint64_t low = pc.value, high = pc.value, inline_lr = 0;
	unsigned side_exits = 0, ext_exits = 0;
	uint64_t last_target = 0;
	bool shared_join = false, straight = true;
	unsigned fp_index = 0;
	bool open_chain = (k->flags & C64_CHAIN) && (k->flags & (C64_OPEN_BUDGET | C64_FAST_STORES));
	bool observed = false;
	bool allow_mem = !e->jit->exact &&
					(__builtin_expect(vm_threaded, 0)
						? __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE)
						: __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_RELAXED));
	c64_decoded last_d = {0};
	uint64_t base_page = pc.value / C64_PAGE_SIZE;
	uint64_t second_page = 0;
	const bool direct_fast = !e->vm->remote && e->vm->direct.mapping && e->vm->direct.permissions;
	const uint8_t *direct_perms = direct_fast ? e->vm->direct.permissions : nullptr;
	const uint64_t direct_ap = direct_fast ? c64_vm_aperture(e->vm) : 0u;
	const uintptr_t direct_bias = direct_fast ? e->vm->direct.bias : 0u;
	uint64_t direct_cached_pg = UINT64_MAX;
	c64_status ret = C64_ERR_ALIGNMENT;
	for (unsigned i = 0; i < C64_BLOCK_INSNS; ++i) {
		if (here.value / C64_PAGE_SIZE != base_page &&
			((!inline_lr && side_exits > 2u) ||
			!same_or_adj_static_page(e, r, base_page, here.value, &second_page, true, inline_lr != 0)))
			break;
		visited[i] = here;
		uint32_t word;
		c64_status st = C64_OK;
		if (direct_fast && !(here.value & 3u) && here.value < direct_ap) {
			uint64_t pg = here.value >> 12;
			if (pg != direct_cached_pg) {
				uint8_t perm = vm_threaded ? __atomic_load_n(&direct_perms[pg], __ATOMIC_ACQUIRE)
											: direct_perms[pg];
				if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) ==
					(C64_PERM_EXEC | C64_PERM_READ))
					direct_cached_pg = pg;
				else
					st = c64_vm_fetch(e->vm, here.value, &word, nullptr);
			}
			if (pg == direct_cached_pg)
				memcpy(&word, (const void *)(direct_bias + here.value), sizeof(word));
		} else {
			st = c64_vm_fetch(e->vm, here.value, &word, nullptr);
		}
		if (st != C64_OK) {
			if (i) {
				if (n) {
					cfg_finish_node(n, &last_d);
					r->kills_flags_known = true;
					r->kills_flags = n->kills_flags;
				}
				r->predecoded = predecoded;
				ret = C64_OK;
				goto done;
			}
			ret = st;
			goto done;
		}
		c64_decoded d;
		c64_helper h = {0};
		if (!c64_jit_decode_tier(here, word, &r->profile, k->flags, &d, &h)) {
			if (i) {
				if (r->libc_thunk && (h.id == C64_H_MOPS_CPY || h.id == C64_H_MOPS_SET))
					r->libc_thunk_mops = true;
				break;
			}
			k->source[k->count++] = word;
			ret = C64_ERR_UNSUPPORTED;
			goto done;
		}
		if (predecoded)
			predecoded[k->count] = d;
		k->source[k->count++] = word;
		last_d = d;
		if (d.info->opcode == C64_OP_SIMD) {
			bool bl_simd =
				h.id == C64_H_HINT || h.id == C64_H_DMB || h.id == C64_H_DSB ||
				h.id == C64_H_ISB || h.id == C64_H_READ_TLS || h.id == C64_H_LDR_LITERAL ||
				h.id == C64_H_LDAR || h.id == C64_H_STLR || h.id == C64_H_MOVI_D ||
				h.id == C64_H_MOVI_BYTE || h.id == C64_H_MOVI_WORD ||
				h.id == C64_H_S_TO_W || h.id == C64_H_W_TO_S || h.id == C64_H_D_TO_X ||
				h.id == C64_H_X_TO_D || h.id == C64_H_HIGH_TO_X || h.id == C64_H_X_TO_HIGH ||
				((h.id == C64_H_FIMM || h.id == C64_H_FMOV) && (h.size == 4u || h.size == 8u)) ||
				(h.id == C64_H_VORR && h.rn == h.rm && (h.length == 8u || h.length == 16u)) ||
				(h.id == C64_H_DUP && (h.size == 4u || h.size == 8u) &&
				(h.length == 8u || h.length == 16u)) ||
				((h.id == C64_H_INS_GPR || h.id == C64_H_UMOV) &&
				(h.size == 1u || h.size == 2u || h.size == 4u || h.size == 8u)) ||
				((h.id == C64_H_V_SCALED || h.id == C64_H_V_UNSCALED || h.id == C64_H_V_INDEXED) &&
				!h.lane && !h.register_post && h.count == 1u &&
				(h.size == 1u || h.size == 2u || h.size == 4u || h.size == 8u || h.size == 16u)) ||
				(h.id == C64_H_V_PAIR && !h.lane && !h.register_post && h.count == 2u &&
				(h.size == 4u || h.size == 8u || h.size == 16u));
			if (!bl_simd)
				single_block = false;
			if (h.effects.write_state & C64_H_FPSR)
				fp_index = i;
		}
		if (n)
			c64_cfg_observe_flags(&d, &h, allow_mem, n, &observed);
		if (!(k->flags & C64_CHAIN) && (d.info->effects & C64_EFFECT_WRITE))
			break;
		if (d.info->effects & C64_EFFECT_FLOW) {
			bool cond = d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
						d.info->form == C64_FORM_COND19;
			uint64_t tgt = (cond || d.info->opcode == C64_OP_B) ? c64_pc_target(&d).value : 0;
			if (single_block) {
				bool tight_loop = d.info->opcode != C64_OP_BL &&
								(cond || d.info->opcode == C64_OP_B) &&
								(tgt == pc.value ||
								((!e->jit || e->jit->host_count < 3072u) &&
								tgt < pc.value && pc.value - tgt <= 64u));
				bool fall_res = false;
				if (!tight_loop && cond && open_chain && k->count >= 8u && e->jit &&
					e->jit->set_tags && e->jit->host_count >= 4096u && !k->exact &&
					!e->jit->region_diagnostics && !e->jit->mesh_diagnostics &&
					here.value + 4u != pc.value) {
					c64_jit_block *res = c64_jit_resident(e->jit, here.value + 4u);
					fall_res = res && !res->negative;
				}
				bool b_follow = false;
				if (!tight_loop && d.info->opcode == C64_OP_B && open_chain &&
					tgt > here.value && tgt / C64_PAGE_SIZE == base_page && k->count < 32u) {
					bool tgt_res = false;
					if (e->jit && e->jit->set_tags && e->jit->host_count >= 4096u && !k->exact &&
						!e->jit->region_diagnostics && !e->jit->mesh_diagnostics) {
						c64_jit_block *res = c64_jit_resident(e->jit, tgt);
						tgt_res = res && !res->negative;
					}
					b_follow = !tgt_res;
				}
				if (tight_loop) {
					single_block = false;
				} else if (b_follow) {
					straight = false;
					here.value = tgt;
					continue;
				} else if (cond && open_chain && !fall_res && side_exits < 4u && tgt > here.value &&
						((tgt - here.value <= 64u) || ext_exits < 2u)) {
					if (tgt - here.value > 64u)
						++ext_exits;
					++side_exits;
					straight = false;
					if (n && n->side_count < 12)
						n->side_targets[n->side_count++] = (c64_guest_pc){tgt};
					here.value += 4u;
					continue;
				} else {
					if (used_single)
						*used_single = true;
					break;
				}
			}
			bool internal_target = false;
			if (cond) {
				for (unsigned j = 0; j <= i; ++j)
					if (visited[j].value == tgt) {
						/* Split straight-line setup from an FP loop. A single
							self-loop can defer sticky flags across all iterations. */
						if (open_chain && !k->exact && !r->libc_thunk && straight &&
							j && fp_index >= j) {
							k->count = j;
							if (n) {
								*n = (c64_cfg_node){.pc = pc};
								c64_jit_discover_ex(r, n, allow_mem);
								r->kills_flags_known = true;
								r->kills_flags = n->kills_flags;
							}
							r->predecoded = predecoded;
							ret = C64_OK;
							goto done;
						}
						internal_target = true;
						break;
					}
			}
			straight = false;
			bool short_fwd = (k->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) && cond && tgt > here.value &&
							tgt - here.value <= 64 && !internal_target;
			bool far_back = tgt < here.value && here.value - tgt >= 1024;
			/* Split a repeated guard sequence at its join. Two edges alone
				also occur in ordinary libc startup paths, where splitting
				changes the placement of every subsequent hot block. */
			uint32_t next_word;
			bool ends_join = side_exits == 2 && shared_join && !inline_lr && cond &&
							here.value + 4 == last_target &&
							last_target / C64_PAGE_SIZE == pc.value / C64_PAGE_SIZE &&
							c64_vm_fetch(e->vm, last_target, &next_word, nullptr) == C64_OK &&
							next_word == k->source[0];
			unsigned side_cap = ends_join ? 2u : (single_block ? 3u : 12u);
			unsigned ext_cap = single_block ? 2u : 6u;
			bool side = open_chain && cond && !internal_target && !far_back &&
						side_exits < side_cap && (short_fwd || ext_exits < ext_cap);
			bool can_stop_res = e->jit && e->jit->set_tags && !k->exact && !inline_lr &&
								!e->jit->region_diagnostics && !e->jit->mesh_diagnostics;
			if (side && can_stop_res && here.value + 4u != pc.value) {
				c64_jit_block *res = c64_jit_resident(e->jit, here.value + 4u);
				if (res && !res->negative &&
					(single_block || (!res->baseline && !short_fwd && e->jit->host_count >= 8192u)))
					side = false;
			}
			if (side) {
				shared_join |= short_fwd && tgt == last_target;
				last_target = tgt;
				++side_exits;
				if (!short_fwd)
					++ext_exits;
				if (n && n->side_count < 12)
					n->side_targets[n->side_count++] = (c64_guest_pc){tgt};
			} else if (open_chain && !single_block && !k->exact && !inline_lr && !r->libc_thunk &&
						d.info->opcode == C64_OP_BL &&
						can_inline_leaf_bl(e, r, pc, c64_pc_target(&d).value, second_page,
											visited, i + 1, side_exits, ext_exits)) {
				/* Inline short same-page leaf callees (e.g. outline-atomics, crcu8)
					directly into the caller trace. */
			} else if (inline_lr && word == 0xd65f03c0u) {
				/* Return from inlined leaf callee back to bl_pc + 4. */
			} else {
				if (!(k->flags & C64_CHAIN) || d.info->opcode != C64_OP_B)
					break;
				if (can_stop_res && tgt != pc.value) {
					c64_jit_block *res = c64_jit_resident(e->jit, tgt);
					if (res && !res->negative &&
						(single_block || (!res->baseline && e->jit->host_count >= 8192u)))
						break;
				}
			}
		}
		if (single_block && k->count >= 48u) {
			if (e->jit && e->jit->host_count >= 4096u)
				break;
			single_block = false;
		}
		here = c64_trace_step(here, word, &inline_lr);
		if (single_block && k->count >= 8u && e->jit && e->jit->set_tags &&
			e->jit->host_count >= 4096u && !k->exact && !inline_lr &&
			!e->jit->region_diagnostics && !e->jit->mesh_diagnostics && here.value != pc.value) {
			c64_jit_block *res = c64_jit_resident(e->jit, here.value);
			if (res && !res->negative) {
				if (used_single)
					*used_single = true;
				break;
			}
		}
		if (here.value == pc.value) {
			if (n) {
				cfg_finish_node(n, &last_d);
				r->kills_flags_known = true;
				r->kills_flags = n->kills_flags;
			}
			r->predecoded = predecoded;
			ret = C64_OK;
			goto done;
		}
		if (here.value > high)
			high = here.value;
		else if (here.value < low)
			low = here.value;
		else
			for (unsigned j = 0; j <= i; ++j)
				if (visited[j].value == here.value) {
					if (n) {
						cfg_finish_node(n, &last_d);
						r->kills_flags_known = true;
						r->kills_flags = n->kills_flags;
					}
					r->predecoded = predecoded;
					ret = C64_OK;
					goto done;
				}
	}
	if (k->count) {
		if (used_single && single_block)
			*used_single = true;
		if (n) {
			cfg_finish_node(n, &last_d);
			r->kills_flags_known = true;
			r->kills_flags = n->kills_flags;
		}
		r->predecoded = predecoded;
		ret = C64_OK;
	}
done:
	if (ret == C64_OK) {
		r->page2_known = true;
		if (second_page && second_page != base_page) {
			int64_t pd = (int64_t)second_page - (int64_t)base_page;
			r->page2_delta = (pd >= -32767 && pd <= 32767) ? (int16_t)pd : 0;
		} else {
			r->page2_delta = 0;
		}
	}
	if (ret == C64_OK && !k->exact && !r->libc_thunk &&
		(k->flags & (C64_CHAIN | C64_DIRECT_VA)) == (C64_CHAIN | C64_DIRECT_VA) &&
		(k->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) && (k->count == 4u || k->count == 5u)) {
		unsigned base = k->count == 5u ? 1u : 0u;
		bool bti_ok = base == 0u || k->source[0] == 0xd503245fu;
		if (bti_ok) {
			c64_decoded pd_loc[4];
			bool dec_ok = true;
			if (predecoded) {
				for (unsigned q = 0; q < 4u; ++q)
					pd_loc[q] = predecoded[base + q];
			} else {
				for (unsigned q = 0; q < 4u; ++q) {
					c64_helper th = {0};
					if (!c64_jit_decode_tier((c64_guest_pc){pc.value + (uint64_t)(base + q) * 4u},
											k->source[base + q], &r->profile, k->flags, &pd_loc[q],
											&th)) {
						dec_ok = false;
						break;
					}
				}
			}
			if (dec_ok && pd_loc[0].info->opcode == C64_OP_ADRP &&
				pd_loc[0].rd.role == C64_REG_GPR && pd_loc[1].info->opcode == C64_OP_LDR &&
				pd_loc[1].access_bytes == 8u && pd_loc[1].address_mode == C64_ADDR_SCALED &&
				pd_loc[1].rn.role == C64_REG_GPR && pd_loc[1].rn.index == pd_loc[0].rd.index &&
				pd_loc[1].rd.role == C64_REG_GPR && pd_loc[1].rd.index != pd_loc[0].rd.index &&
				pd_loc[2].info->opcode == C64_OP_ADD_IMM && pd_loc[2].rd.width == 64 &&
				pd_loc[2].rd.role == C64_REG_GPR && pd_loc[2].rd.index == pd_loc[0].rd.index &&
				pd_loc[2].rn.role == C64_REG_GPR && pd_loc[2].rn.index == pd_loc[0].rd.index &&
				pd_loc[2].imm.value == (uint64_t)c64_displacement(&pd_loc[1].imm) &&
				pd_loc[3].info->opcode == C64_OP_BR && pd_loc[3].rn.role == C64_REG_GPR &&
				pd_loc[3].rn.index == pd_loc[1].rd.index) {
				uint64_t got_addr =
					c64_pc_target(&pd_loc[0]).value + (uint64_t)c64_displacement(&pd_loc[1].imm);
				if (got_addr && !(got_addr & 7u)) {
					c64_vm_rdlock(e->vm);
					c64_page *gp = c64_translate_page(e->vm, got_addr / C64_PAGE_SIZE);
					bool ro_got = gp && (gp->permissions & C64_PERM_READ) &&
								!(gp->permissions & C64_PERM_WRITE) && !gp->shared_writable &&
								!gp->external_host;
					bool rw_got = !ro_got && (flags & C64_DIRECT_VA) && gp &&
								!(got_addr & 7u) &&
								(gp->permissions & C64_PERM_READ) &&
								!(gp->permissions & C64_PERM_EXEC) && !gp->shared_writable &&
								!gp->external_host &&
								got_addr + 8u <= c64_vm_aperture(e->vm);
					c64_vm_rdunlock(e->vm);
					uint64_t target = 0;
					if ((ro_got || rw_got) &&
						c64_vm_read(e->vm, got_addr, &target, sizeof(target), nullptr) == C64_OK &&
						target && !(target & 3u) && target != pc.value) {
						bool is_ifunc = false;
						uint16_t tk = c64_thunk_lookup(
							__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target,
							&is_ifunc);
						bool is_math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
									(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
						if (tk && !is_ifunc && (!is_math || !c64_vm_strict_fp(e->vm))) {
							r->plt_got_addr = got_addr;
							r->plt_target = rw_got ? target : 0u;
							r->plt_got_guarded = rw_got;
							r->libc_thunk = tk;
						} else if (ro_got && (!e->jit->backend ||
									(!e->jit->backend->bundle.count && e->jit->backend->disk.dir < 0))) {
							r->plt_reg_a = (uint8_t)pd_loc[0].rd.index;
							r->plt_reg_b = (uint8_t)pd_loc[1].rd.index;
							r->plt_got_addr = got_addr;
							r->plt_target = target;
							if (n) {
								n->successor[0] = (c64_guest_pc){target};
								n->count = 1;
							}
						} else if (rw_got && (!e->jit->backend || !e->jit->backend->bundle.count)) {
							uint32_t tw = 0;
							if (c64_vm_fetch(e->vm, target, &tw, nullptr) == C64_OK &&
								tw != 0xa9bf7bf0u) {
								r->plt_reg_a = (uint8_t)pd_loc[0].rd.index;
								r->plt_reg_b = (uint8_t)pd_loc[1].rd.index;
								r->plt_got_addr = got_addr;
								r->plt_target = target;
								r->plt_got_guarded = true;
								if (n) {
									n->successor[0] = (c64_guest_pc){target};
									n->count = 1;
								}
							}
						}
					}
				}
			}
		}
	}
	c64_host_scratch_pop(visited, vmark);
	return ret;
}

c64_status c64_jit_freeze_flags(c64_engine *e, c64_guest_pc pc, unsigned flags, c64_frozen *r) {
	return freeze_impl(e, pc, flags, r, nullptr, nullptr, 0u, nullptr);
}

c64_status c64_jit_freeze(c64_engine *e, c64_guest_pc pc, c64_frozen *r) {
	return c64_jit_freeze_flags(e, pc, c64_jit_pc_flags(e, pc.value), r);
}

c64_status c64_jit_freeze_discover(c64_engine *e, c64_guest_pc pc, c64_frozen *r, c64_cfg_node *n) {
	return freeze_impl(e, pc, c64_jit_pc_flags(e, pc.value), r, n, nullptr, 0u, nullptr);
}

c64_status c64_jit_freeze_discover_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *r,
											c64_cfg_node *n, c64_decoded *predecoded) {
	return freeze_impl(e, pc, c64_jit_pc_flags(e, pc.value), r, n, predecoded, 0u, nullptr);
}

c64_status c64_jit_freeze_baseline_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *r,
											c64_cfg_node *n, c64_decoded *predecoded,
											bool *used_single) {
	return freeze_impl(e, pc, c64_jit_pc_flags(e, pc.value), r, n, predecoded, 1u, used_single);
}

c64_status c64_jit_freeze_dyn_baseline_decoded(c64_engine *e, c64_guest_pc pc, c64_frozen *r,
												c64_cfg_node *n, c64_decoded *predecoded,
												bool *used_single) {
	return freeze_impl(e, pc, c64_jit_pc_flags(e, pc.value), r, n, predecoded, 2u, used_single);
}
