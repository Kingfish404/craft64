#include "runtime/jit/jit.h"
#include "compile/cache/storage.h"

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
									uint64_t addr, uint64_t *second_page, bool mark) {
	uint64_t pg = addr / C64_PAGE_SIZE;
	if (pg == base_page)
		return true;
	if (!r->static_code || r->key.exact || !(r->key.flags & C64_CHAIN) ||
		!(r->key.flags & (C64_OPEN_BUDGET | C64_FAST_STORES)))
		return false;
	if (pg != base_page + 1u && pg + 1u != base_page)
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
	uint64_t base_page = block_pc.value / C64_PAGE_SIZE;
	uint64_t tmp_second = second_page;
	if (!same_or_adj_static_page(e, r, base_page, target, &tmp_second, false))
		return false;
	bool is_ifunc = false;
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target, &is_ifunc))
		return false;
	for (unsigned j = 0; j < vcount; ++j)
		if (visited[j].value == target)
			return false;
	c64_guest_pc cur = {target}, seen[12];
	unsigned leaf_sides = 0, leaf_ext = 0;
	for (unsigned step = 0; step < 12; ++step) {
		if (vcount + 1 + step >= C64_BLOCK_INSNS ||
			!same_or_adj_static_page(e, r, base_page, cur.value, &tmp_second, false))
			return false;
		for (unsigned j = 0; j < vcount; ++j)
			if (visited[j].value == cur.value)
				return false;
		for (unsigned j = 0; j < step; ++j)
			if (seen[j].value == cur.value)
				return false;
		seen[step] = cur;
		uint32_t word;
		if (c64_vm_fetch(e->vm, cur.value, &word, nullptr) != C64_OK)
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
								c64_cfg_node *n) {
	c64_block_key *k = &r->key;
	r->profile = e->profile;
	r->libc_thunk = 0;
	r->libc_thunk_mops = false;
	r->unguarded = (flags & (C64_GUARD | C64_INDEX_GUARD)) !=
					(e->jit->flags & (C64_GUARD | C64_INDEX_GUARD));
	if (!e->jit->exact &&
		(flags & (C64_CHAIN | C64_DIRECT_VA)) == (C64_CHAIN | C64_DIRECT_VA) &&
		((flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) ||
		__atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE))) {
		bool is_ifunc = false;
		uint16_t tk = c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, pc.value, &is_ifunc);
		if (tk && !is_ifunc)
			r->libc_thunk = tk;
	}
	r->static_code = c64_vm_mark_translated(e->vm, pc.value);
	*k = (c64_block_key){.pc = pc,
						.abi = C64_NATIVE_ABI,
						.profile = e->jit->profile,
						.image = e->jit->image,
						.exact = e->jit->exact,
						.flags = flags,
						.mapping_epoch = e->vm->mapping_epoch,
						.generation = c64_vm_page_generation(e->vm, pc.value)};
	c64_guest_pc here = pc, visited[C64_BLOCK_INSNS];
	uint64_t low = pc.value, high = pc.value, inline_lr = 0;
	unsigned side_exits = 0, ext_exits = 0;
	uint64_t last_target = 0;
	bool shared_join = false, straight = true;
	unsigned fp_index = 0;
	bool open_chain = (k->flags & C64_CHAIN) && (k->flags & (C64_OPEN_BUDGET | C64_FAST_STORES));
	bool observed = false;
	c64_decoded last_d = {0};
	uint64_t base_page = pc.value / C64_PAGE_SIZE;
	uint64_t second_page = 0;
	for (unsigned i = 0; i < C64_BLOCK_INSNS; ++i) {
		if (here.value / C64_PAGE_SIZE != base_page &&
			((!inline_lr && side_exits > 2u) ||
			!same_or_adj_static_page(e, r, base_page, here.value, &second_page, true)))
			break;
		visited[i] = here;
		uint32_t word;
		c64_status st = c64_vm_fetch(e->vm, here.value, &word, nullptr);
		if (st != C64_OK) {
			if (i) {
				if (n)
					cfg_finish_node(n, &last_d);
				return C64_OK;
			}
			return st;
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
			return C64_ERR_UNSUPPORTED;
		}
		k->source[k->count++] = word;
		last_d = d;
		if (d.info->opcode == C64_OP_SIMD && (h.effects.write_state & C64_H_FPSR))
			fp_index = i;
		if (n) {
			unsigned fx = d.info->effects;
			if (fx & C64_EFFECT_WFLAGS)
				n->has_wflags = true;
			if (!observed && (d.info->opcode == C64_OP_SIMD ||
								((fx & C64_EFFECT_FLOW) && d.info->opcode != C64_OP_B) ||
								(fx & (C64_EFFECT_RFLAGS | C64_EFFECT_READ | C64_EFFECT_WRITE)))) {
				n->reads_flags = true;
				observed = true;
			}
			if (!observed && (fx & C64_EFFECT_WFLAGS)) {
				n->kills_flags = true;
				observed = true;
			}
		}
		if (!(k->flags & C64_CHAIN) && (d.info->effects & C64_EFFECT_WRITE))
			break;
		if (d.info->effects & C64_EFFECT_FLOW) {
			bool cond = d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
						d.info->form == C64_FORM_COND19;
			uint64_t tgt = (cond || d.info->opcode == C64_OP_B) ? c64_pc_target(&d).value : 0;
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
								c64_jit_discover(r, n);
							}
							return C64_OK;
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
			unsigned side_cap = ends_join ? 2u : 12u;
			unsigned ext_cap = 6u;
			bool side = open_chain && cond && !internal_target && !far_back &&
						side_exits < side_cap && (short_fwd || ext_exits < ext_cap);
			if (side) {
				shared_join |= short_fwd && tgt == last_target;
				last_target = tgt;
				++side_exits;
				if (!short_fwd)
					++ext_exits;
				if (n && n->side_count < 12)
					n->side_targets[n->side_count++] = (c64_guest_pc){tgt};
			} else if (open_chain && !k->exact && !inline_lr && !r->libc_thunk &&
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
			}
		}
		here = c64_trace_step(here, word, &inline_lr);
		if (here.value == pc.value) {
			if (n)
				cfg_finish_node(n, &last_d);
			return C64_OK;
		}
		if (here.value > high)
			high = here.value;
		else if (here.value < low)
			low = here.value;
		else
			for (unsigned j = 0; j <= i; ++j)
				if (visited[j].value == here.value) {
					if (n)
						cfg_finish_node(n, &last_d);
					return C64_OK;
				}
	}
	if (k->count) {
		if (n)
			cfg_finish_node(n, &last_d);
		return C64_OK;
	}
	return C64_ERR_ALIGNMENT;
}

c64_status c64_jit_freeze_flags(c64_engine *e, c64_guest_pc pc, unsigned flags, c64_frozen *r) {
	return freeze_impl(e, pc, flags, r, nullptr);
}

c64_status c64_jit_freeze(c64_engine *e, c64_guest_pc pc, c64_frozen *r) {
	bool unguarded = e->jit->no_guard;
	unsigned flags = unguarded
						? (e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
						: e->jit->flags;
	c64_status st = freeze_impl(e, pc, flags, r, nullptr);
	r->unguarded = unguarded;
	return st;
}

c64_status c64_jit_freeze_discover(c64_engine *e, c64_guest_pc pc, c64_frozen *r, c64_cfg_node *n) {
	bool unguarded = e->jit->no_guard;
	unsigned flags = unguarded
						? (e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD))
						: e->jit->flags;
	c64_status st = freeze_impl(e, pc, flags, r, n);
	r->unguarded = unguarded;
	return st;
}
