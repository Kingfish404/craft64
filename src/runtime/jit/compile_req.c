#include "core/base/arena.h"
#include "core/host/linux/rx_mem.h"
#include "runtime/jit/jit.h"
#include "runtime/jit/shared_rx.h"
#include "compile/pool/compiler.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int baseline_mode(void) {
	static int state = -1;
	int s = __atomic_load_n(&state, __ATOMIC_RELAXED);
	if (s < 0) {
		const char *env = getenv("CRAFT64_BASELINE");
		if (env && env[0] == '0' && env[1] == '\0')
			s = 0;
		else if (env && env[0] == '2' && env[1] == '\0')
			s = 2;
		else
			s = 1;
		__atomic_store_n(&state, s, __ATOMIC_RELAXED);
	}
	return s;
}

static bool shared_tier_enabled(void) {
	static int state = -1;
	int s = __atomic_load_n(&state, __ATOMIC_RELAXED);
	if (s < 0) {
		const char *env = getenv("CRAFT64_SHARED_TIER");
		s = (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
		__atomic_store_n(&state, s, __ATOMIC_RELAXED);
	}
	return s != 0;
}

static bool can_import(const c64_frozen *r) {
	return r->static_code && !r->libc_thunk && !r->plt_target;
}

/* A hit can bind a shorter prefix. Restore the request on rejection so the
	next lookup (or the outstanding ticket) still sees its original key.
	Only a successful install or exhausted executable space ends the search. */
static c64_status install_or_shared(c64_engine *e, const c64_frozen *r, const c64_artifact *a,
									c64_jit_block *block, bool local, bool check_source) {
	if (c64_shared_rx_eligible(e, r, a)) {
		c64_status st = c64_shared_rx_publish(e, r, a, local, check_source, block);
		if (st != C64_ERR_CAPACITY)
			return st;
	}
	return check_source && local ? c64_install_cached(e, r, a, block)
								: c64_install_result(e, r, a, block, local);
}

static bool try_translation(c64_engine *e, c64_frozen *r, c64_artifact *a, c64_jit_block *block,
							c64_cache_source source, c64_status *st, c64_pack_probe *probe) {
	c64_jit *j = e->jit;
	c64_backend *be = j->backend;
	uint32_t count = r->key.count, flags = r->key.flags;
	const c64_decoded *orig_pre = r->predecoded;
	bool orig_kf_known = r->kills_flags_known;
	c64_cache_lookup lookup;
	switch (source) {
	case C64_SHM:
		lookup = c64_shm_lookup(r, a);
		break;
	case C64_MEMO:
		lookup = c64_memo_get(r, a) ? C64_CACHE_HIT : C64_CACHE_MISS;
		break;
	case C64_BUNDLE:
		lookup = c64_bundle_get(&be->bundle, &be->disk, r, a);
		break;
	case C64_PACK:
		lookup = c64_pack_get_fast(&be->disk, r, a, probe);
		break;
	default:
		return false;
	}
	c64_cache_counts *counts = &j->cache_stats.source[source];
	++counts->lookups;
	if (lookup != C64_CACHE_HIT) {
		counts->rejects += lookup == C64_CACHE_REJECT;
		return false;
	}
	if (r->key.count != count) {
		r->predecoded = nullptr;
		r->kills_flags_known = false;
	}
	*st = source == C64_SHM || source == C64_MEMO
			? install_or_shared(e, r, a, block, true, false)
			: install_or_shared(e, r, a, block, true, true);
	if (*st == C64_ERR_CAPACITY)
		return true;
	if (*st != C64_OK) {
		counts->rejects += *st == C64_ERR_FORMAT;
		r->key.count = count;
		r->key.flags = flags;
		r->predecoded = orig_pre;
		r->kills_flags_known = orig_kf_known;
		return false;
	}
	++counts->installs;
	if (source == C64_BUNDLE)
		++j->stats.aot_installs;
	else
		++j->stats.pack_hits;
	return true;
}

static void store_translation(c64_engine *e, const c64_frozen *r, const c64_artifact *a, bool use_shm) {
	if (r->libc_thunk || r->plt_target)
		return;
	if (use_shm && c64_shm_put(&r->key, a))
		return;
	if (e->jit->use_memo && (r->static_code || __atomic_load_n(&e->vm->jit_multi, __ATOMIC_ACQUIRE)))
		c64_memo_put(&r->key, a);
}

static c64_status compile_frozen(c64_engine *e, const c64_frozen *r, c64_status st, bool seed,
								c64_jit_block *fresh, c64_ticket *ticket, bool *shm_hit) {
	if (shm_hit)
		*shm_hit = false;
	if (st == C64_ERR_UNSUPPORTED) {
		fresh->key = c64_block_meta_from_key(&r->key);
		fresh->negative = true;
		fresh->unguarded = r->unguarded;
		c64_helper h;
		if (c64_helper_classify(r->key.source[0], &h) &&
			c64_profile_supports(&e->profile, h.features)) {
			fresh->helper = true;
			fresh->key.source_hash = r->key.source[0];
		}
		if (e->jit->exact)
			++e->jit->stats.unsupported_blocks;
		return C64_OK;
	}
	if (st != C64_OK)
		return st;
	if (e->jit->is_worker && !__atomic_load_n(&e->vm->jit_multi, __ATOMIC_RELAXED))
		__atomic_store_n(&e->vm->jit_multi, true, __ATOMIC_RELEASE);
	c64_jit *j = e->jit;
	c64_backend *backend = j->backend;
	bool local = r->libc_thunk || r->plt_target || (!backend->pool && !backend->demand_worker.path);
	bool use_disk = can_import(r) && backend->disk.dir >= 0;
	bool use_bundle = can_import(r) && backend->bundle.count;
	bool use_shm = can_import(r) && j->use_shm && c64_shm_active();
	size_t amark = 0;
	c64_artifact *art = c64_host_scratch_push(sizeof(*art), &amark);
	if (!art)
		return C64_ERR_NOMEM;
	const c64_artifact *result = art;
	const c64_frozen *cand = r;
	c64_frozen candidate_buf;
	bool copied_cand = false;
	for (;;) {
		if (use_shm || (j->use_memo && !r->libc_thunk && !r->plt_target) ||
			(!ticket && (use_bundle || use_disk))) {
			if (!copied_cand) {
				candidate_buf = *r;
				cand = &candidate_buf;
				copied_cand = true;
			}
			if (use_shm && try_translation(e, &candidate_buf, art, fresh, C64_SHM, &st, nullptr)) {
				if (shm_hit)
					*shm_hit = st == C64_OK;
				break;
			}
			if (j->use_memo && !r->libc_thunk && !r->plt_target &&
				try_translation(e, &candidate_buf, art, fresh, C64_MEMO, &st, nullptr))
				break;
		}
		c64_pack_probe probe = {.known = false};
		if (!ticket &&
			((use_bundle && try_translation(e, &candidate_buf, art, fresh, C64_BUNDLE, &st, nullptr)) ||
			(use_disk && try_translation(e, &candidate_buf, art, fresh, C64_PACK, &st, &probe)))) {
			if (st == C64_OK)
				store_translation(e, r, art, use_shm);
			break;
		}
		uint32_t count = cand->key.count, flags = cand->key.flags;
		if (!ticket && !cand->libc_thunk)
			++j->stats.compile_requests;
		if (local) {
			c64_guest_pc successors[2];
			unsigned n;
			st = c64_jit_lower(cand, art, successors, &n, use_disk);
		} else if (backend->demand_worker.path) {
			st = c64_worker_compile_retry(&backend->demand_worker, cand, art);
		} else {
			if (!ticket)
				st = c64_submit(backend->pool, cand, C64_P0, &ticket);
			if (ticket)
				st = c64_ticket_wait(ticket, -1, &result);
		}
		if (st == C64_OK) {
			/* Keep the ticket alive through publication, write-back and metrics.
				Its immutable artifact can be used directly without a full copy. */
			st = install_or_shared(e, cand, result, fresh, local || !backend->process,
									!(local || !backend->process));
			if ((st == C64_OK || st == C64_ERR_CAPACITY) && !result->is_baseline &&
				!cand->plt_target) {
				bool same = probe.known && count == r->key.count && flags == r->key.flags;
				if (use_disk && c64_pack_put_id(&backend->disk, &r->key, result, same ? &probe.id : nullptr))
					++j->stats.pack_writes;
				store_translation(e, r, result, use_shm);
			}
			break;
		}
		if (st != C64_ERR_CAPACITY || count == 1)
			break;
		c64_ticket_release(ticket);
		ticket = nullptr;
		result = art;
		if (!copied_cand) {
			candidate_buf = *r;
			cand = &candidate_buf;
			copied_cand = true;
		}
		candidate_buf.key.count = (count + 1) / 2;
		candidate_buf.key.flags &= C64_MODE_MASK;
		candidate_buf.predecoded = nullptr;
		candidate_buf.kills_flags_known = false;
	}
	if (st == C64_OK) {
		fresh->unguarded = r->unguarded;
		if (j->exact) {
			c64_jit_metrics(&j->stats, result);
			if (seed)
				++j->stats.pretranslated_blocks;
		}
	}
	if (ticket)
		c64_ticket_release(ticket);
	c64_host_scratch_pop(art, amark);
	return st;
}

static void record_recompile_reason(c64_jit *j, c64_miss_reason reason, uint64_t n) {
	if (!n)
		return;
	if (reason == C64_MISS_SOURCE)
		j->recompile_source += n;
	else if (reason == C64_MISS_EPOCH)
		j->recompile_epoch += n;
	else
		j->recompile_cold += n;
}

static c64_jit_block *find(c64_engine *e, c64_guest_pc pc) {
	return c64_jit_find(e, pc, nullptr);
}

void c64_jit_discover_ex(const c64_frozen *r, c64_cfg_node *n, bool allow_mem) {
	c64_decoded d;
	if (!r->key.count)
		return;
	bool observed = false;
	c64_guest_pc pc = r->key.pc;
	uint64_t lr = 0;
	for (uint32_t i = 0; i < r->key.count; ++i) {
		c64_helper h = {0};
		if (!c64_jit_decode_tier(pc, r->key.source[i], &r->profile, r->key.flags, &d, &h))
			return;
		if (i + 1 < r->key.count &&
			(d.info->form == C64_FORM_CB19 || d.info->form == C64_FORM_TB14 ||
			d.info->form == C64_FORM_COND19) &&
			n->side_count < 14)
			n->side_targets[n->side_count++] = (c64_guest_pc){c64_pc_target(&d).value};
		pc = c64_trace_step(pc, r->key.source[i], &lr);
		c64_cfg_observe_flags(&d, &h, allow_mem, n, &observed);
	}
	c64_guest_pc next = {d.pc.value + 4};
	switch (d.info->form) {
	case C64_FORM_SVC:
		return;
	case C64_FORM_BR_REG:
		if (d.info->opcode == C64_OP_BLR)
			n->successor[n->count++] = next;
		return;
	case C64_FORM_B26:
	case C64_FORM_CB19:
	case C64_FORM_TB14:
	case C64_FORM_COND19:
		n->successor[n->count++] = (c64_guest_pc){c64_pc_target(&d).value};
		if (d.info->opcode == C64_OP_BL)
			n->is_call = true;
		if (d.info->opcode == C64_OP_B)
			return;
		break;
	default:
		break;
	}
	if (!n->count || next.value != n->successor[0].value)
		n->successor[n->count++] = next;
}

void c64_jit_discover(const c64_frozen *r, c64_cfg_node *n) {
	c64_jit_discover_ex(r, n, false);
}

static bool peek_kills_flags(c64_engine *e, c64_guest_pc pc) {
	if (e->jit->exact || (pc.value & 3))
		return false;
	c64_jit_block *kb = c64_jit_find(e, pc, nullptr);
	if (kb && !kb->negative)
		return kb->kills_flags;
	bool is_ifunc = false;
	if (c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, pc.value, &is_ifunc))
		return false;
	bool fast_direct = c64_vm_gate_held && !e->vm->remote && e->vm->direct.mapping &&
					e->vm->direct.permissions != nullptr;
	uint64_t ap = fast_direct ? c64_vm_aperture(e->vm) : 0;
	uint64_t pnum = pc.value / C64_PAGE_SIZE;
	if (fast_direct && pc.value < ap) {
		if (!(e->vm->direct.permissions[pnum] & C64_PERM_EXEC))
			return false;
	} else {
		c64_page *page = c64_translate_page(e->vm, pnum);
		if (!page || !(page->permissions & C64_PERM_EXEC))
			return false;
	}
	bool allow_mem = __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE);
	for (unsigned step = 0; step < 24; ++step) {
		if (pc.value / C64_PAGE_SIZE != pnum) {
			pnum = pc.value / C64_PAGE_SIZE;
			if (fast_direct && pc.value < ap) {
				if (!(e->vm->direct.permissions[pnum] & C64_PERM_EXEC))
					return false;
			} else {
				c64_page *page = c64_translate_page(e->vm, pnum);
				if (!page || !(page->permissions & C64_PERM_EXEC))
					return false;
			}
		}
		uint32_t word;
		if (c64_vm_fetch(e->vm, pc.value, &word, nullptr) != C64_OK)
			return false;
		c64_decoded d;
		c64_helper h = {0};
		if (!c64_jit_decode_tier(pc, word, &e->profile, e->jit->flags, &d, &h))
			return false;
		if (d.info->opcode == C64_OP_SIMD) {
			bool simd_mem = h.count != 0 ||
							((h.effects.read_state | h.effects.write_state) & C64_H_MEM) != 0;
			if ((h.effects.read_state & C64_H_NZCV) || (simd_mem && !allow_mem))
				return false;
			if (h.effects.write_state & C64_H_NZCV)
				return true;
			pc = c64_trace_next(pc, word);
			continue;
		}
		unsigned fx = d.info->effects;
		if (((fx & C64_EFFECT_FLOW) && d.info->opcode != C64_OP_B) || (fx & C64_EFFECT_RFLAGS) ||
			(!allow_mem && (fx & (C64_EFFECT_READ | C64_EFFECT_WRITE))))
			return false;
		if (fx & C64_EFFECT_WFLAGS)
			return true;
		pc = c64_trace_next(pc, word);
	}
	return false;
}

static inline const uint8_t *peek_exec_page(const c64_vm *vm, uint64_t addr, uint64_t ap) {
	if (addr < ap) {
		uint64_t pnum = addr >> 12;
		if (!(vm->direct.permissions[pnum] & C64_PERM_EXEC))
			return nullptr;
		return (const uint8_t *)(vm->direct.bias + (pnum << 12));
	}
	uint64_t slot = addr >> C64_HI_WIN_SHIFT;
	uint8_t *whost = nullptr;
	const uint8_t *wperm = nullptr;
	if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
		uint64_t off = addr - (slot << C64_HI_WIN_SHIFT);
		if (wperm[off >> 12] & C64_PERM_EXEC)
			return whost + (off & ~(uint64_t)(C64_PAGE_SIZE - 1u));
	}
	return nullptr;
}

static bool peek_kills_flags_walk(const c64_vm *vm, uint64_t cur, uint64_t ap,
								bool allow_mem, unsigned max_steps, bool allow_fork) {
	uint64_t pnum = cur >> 12;
	const uint8_t *page = peek_exec_page(vm, cur, ap);
	if (!page)
		return false;
	for (unsigned step = 0; step < max_steps; ++step) {
		if ((cur >> 12) != pnum) {
			pnum = cur >> 12;
			page = peek_exec_page(vm, cur, ap);
			if (!page)
				return false;
		}
		uint32_t w;
		memcpy(&w, page + (cur & (C64_PAGE_SIZE - 1u)), sizeof(w));
		/* Unconditional NZCV writers (no NZCV read, no memory access). */
		if ((w & 0x3f800000u) == 0x31000000u) /* ADDS/SUBS imm */
			return true;
		if ((w & 0x3f200000u) == 0x2b000000u && ((w >> 22) & 3u) != 3u &&
			((w & (1u << 31)) || !((w >> 15) & 1u))) /* ADDS/SUBS shifted */
			return true;
		if ((w & 0x3fe00000u) == 0x2b200000u && ((w >> 10) & 7u) <= 4u) /* ADDS/SUBS ext */
			return true;
		if ((w & 0x7f000000u) == 0x6a000000u &&
			((w & (1u << 31)) || !((w >> 15) & 1u))) /* ANDS/BICS shifted */
			return true;
		if ((w & 0x7f800000u) == 0x72000000u && ((w & (1u << 31)) || !((w >> 22) & 1u)) &&
			((w >> 10) & 0x3fu) < 62u) /* ANDS imm (conservative) */
			return true;
		if ((w & 0xff20fc07u) == 0x1e202000u && ((w >> 22) & 3u) <= 1u) /* FCMP/FCMPE */
			return true;
		/* Safe pass-through instructions that neither read nor write NZCV. */
		if ((w & 0xfffff01fu) == 0xd503201fu ||         /* NOP / BTI / HINT */
			(w & 0x3f800000u) == 0x11000000u ||         /* ADD/SUB imm */
			(w & 0x1f000000u) == 0x10000000u) {         /* ADR/ADRP */
			cur += 4u;
			continue;
		}
		if (((w & 0x7f800000u) == 0x52800000u || (w & 0x7f800000u) == 0x72800000u ||
			(w & 0x7f800000u) == 0x12800000u) &&
			((w & (1u << 31)) || !((w >> 22) & 1u))) { /* MOVZ/MOVK/MOVN */
			cur += 4u;
			continue;
		}
		if (((w & 0x3f200000u) == 0x0b000000u && ((w >> 22) & 3u) != 3u &&
			((w & (1u << 31)) || !((w >> 15) & 1u))) || /* ADD/SUB shifted */
			((w & 0x3fe00000u) == 0x0b200000u && ((w >> 10) & 7u) <= 4u) || /* ADD/SUB ext */
			(((w & 0x7f000000u) == 0x0a000000u || (w & 0x7f000000u) == 0x2a000000u ||
			(w & 0x7f000000u) == 0x4a000000u) &&
			((w & (1u << 31)) || !((w >> 15) & 1u))) || /* AND/ORR/EOR/BIC/ORN/EON */
			(((w & 0x7f800000u) == 0x13000000u || (w & 0x7f800000u) == 0x33000000u ||
			(w & 0x7f800000u) == 0x53000000u) &&
			(((w >> 31) & 1u) == ((w >> 22) & 1u))) || /* SBFM/BFM/UBFM */
			((w & 0x7fa00000u) == 0x13800000u &&
			(((w >> 31) & 1u) == ((w >> 22) & 1u))) || /* EXTR */
			(w & 0x7f000000u) == 0x1b000000u ||         /* MADD/MSUB/MULH */
			(w & 0x7fe0f800u) == 0x1ac00800u ||         /* UDIV/SDIV */
			(w & 0x7fe0f000u) == 0x1ac02000u ||         /* LSLV/LSRV/ASRV/RORV */
			((w & 0x7fffe000u) == 0x5ac00000u && ((w >> 10) & 31u) <= 4u)) { /* RBIT/REV/CLZ */
			cur += 4u;
			continue;
		}
		if (allow_mem &&
			(((w & 0x3f000000u) == 0x39000000u && ((w >> 22) & 3u) != 3u) || /* LDR/STR uimm */
			((w & 0x3f000000u) == 0x38000000u && ((w >> 22) & 3u) != 3u &&
			(!(w & 0x00200000u) || (w & 0x00000c00u) == 0x00000800u)) || /* LDUR/pre/post/reg */
			((w & 0x3e000000u) == 0x28000000u && ((w >> 23) & 3u) != 0u &&
			((w >> 30) & 3u) != 3u))) { /* LDP/STP */
			cur += 4u;
			continue;
		}
		if ((w & 0x7c000000u) == 0x14000000u) { /* B / BL imm26 */
			int64_t off = ((int64_t)((int32_t)(w << 6)) >> 6) * 4;
			uint64_t nxt = (uint64_t)((int64_t)cur + off);
			if (nxt != cur) {
				cur = nxt;
				continue;
			}
		}
		if (allow_fork && (w & 0x7c000000u) == 0x34000000u) { /* CBZ/CBNZ/TBZ/TBNZ */
			bool tb = (w & 0x02000000u) != 0;
			int64_t off = tb ? ((int64_t)c64_sign_extend((w >> 5) & 0x3fffu, 14u) * 4)
							: ((int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4);
			uint64_t tgt = (uint64_t)((int64_t)cur + off);
			return peek_kills_flags_walk(vm, cur + 4u, ap, allow_mem, 10u, false) &&
				peek_kills_flags_walk(vm, tgt, ap, allow_mem, 10u, false);
		}
		return false;
	}
	return false;
}

static bool peek_kills_flags_fast(c64_engine *e, c64_guest_pc pc) {
	if (e->jit->exact || (pc.value & 3u))
		return false;
	c64_jit_block *kb = find(e, pc);
	if (kb && !kb->negative)
		return kb->kills_flags;
	const c64_vm *vm = e->vm;
	if (!c64_vm_gate_held || vm->remote || !vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	uint64_t cur = pc.value;
	if (__atomic_load_n(&vm->libc_thunk_count, __ATOMIC_RELAXED) > 0) {
		uint64_t bh1 = (cur >> 2) ^ (cur >> 14) ^ (cur >> 26);
		uint64_t bh2 = (cur >> 5) ^ (cur >> 17) ^ (cur >> 29);
		unsigned bt1 = (unsigned)(bh1 & 511u), bt2 = (unsigned)(bh2 & 511u);
		if (((__atomic_load_n(&vm->thunk_bloom[bt1 >> 6], __ATOMIC_RELAXED) >> (bt1 & 63u)) & 1u) &&
			((__atomic_load_n(&vm->thunk_bloom[bt2 >> 6], __ATOMIC_RELAXED) >> (bt2 & 63u)) & 1u)) {
			bool is_ifunc = false;
			if (c64_thunk_lookup(__atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE), vm, cur,
								&is_ifunc))
				return false;
		}
	}
	bool allow_mem = __atomic_load_n(&vm->no_fault_sig, __ATOMIC_ACQUIRE);
	return peek_kills_flags_walk(vm, cur, ap, allow_mem, 24u, true);
}

static uint32_t compute_dead_flags(c64_engine *e, c64_cfg_node *node, const c64_frozen *req,
									const c64_cfg_node *nodes, unsigned count) {
	bool need_dead = e->jit->mesh_diagnostics || node->has_wflags;
	if (!need_dead)
		return 0;
	unsigned succ_lim = node->is_call ? (node->count ? 1u : 0u) : node->count;
	for (unsigned s = 0; s < succ_lim; ++s) {
		bool found = false;
		for (unsigned t = 0; t < count; ++t)
			if (nodes[t].pc.value == node->successor[s].value) {
				if (nodes[t].kills_flags)
					node->dead_edges |= (uint8_t)(1u << s);
				found = true;
				break;
			}
		if (!found && peek_kills_flags(e, node->successor[s]))
			node->dead_edges |= (uint8_t)(1u << s);
	}
	uint32_t dead_side = 0;
	if (node->has_wflags && (!node->is_call || (node->dead_edges & 1u)) && node->side_count) {
		c64_guest_pc spc = node->pc;
		uint64_t slr = 0;
		size_t pmark = 0;
		uint64_t *pcs = c64_host_scratch_push((size_t)req->key.count * sizeof(*pcs), &pmark);
		if (!pcs)
			return 0;
		for (uint32_t k = 0; k < req->key.count; ++k) {
			pcs[k] = spc.value;
			spc = c64_trace_step(spc, req->key.source[k], &slr);
		}
		unsigned ext_idx = 0;
		bool any_int = false, all_int_dead = true;
		for (unsigned s = 0; s < node->side_count; ++s) {
			uint64_t tgt = node->side_targets[s].value;
			bool internal = false;
			for (uint32_t k = 0; k < req->key.count; ++k)
				if (pcs[k] == tgt) {
					internal = true;
					break;
				}
			bool kills = false, found = false;
			for (unsigned t = 0; t < count; ++t)
				if (nodes[t].pc.value == tgt) {
					kills = nodes[t].kills_flags;
					found = true;
					break;
				}
			if (!found)
				kills = peek_kills_flags(e, (c64_guest_pc){tgt});
			if (internal) {
				any_int = true;
				if (!kills)
					all_int_dead = false;
				continue;
			}
			if (ext_idx < C64_DEAD_SIDE_MAX && kills)
				dead_side |= UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + ext_idx);
			++ext_idx;
		}
		if (any_int && all_int_dead)
			dead_side |= C64_DEAD_INT_SIDES;
		c64_host_scratch_pop(pcs, pmark);
	}
	return dead_side;
}

/* Opportunistically pull same-page successors that are already cached in /dev/shm
	into the open slab before sealing. Zero speculative compilation; resolves direct
	intra-slab jumps and amortizes icache flushes on kernels without sw-fence.i. */
static void shm_extend_batch(c64_engine *e, c64_cfg_node *nodes, c64_jit_block *fresh,
							unsigned *countp, unsigned max_nodes) {
	unsigned count = *countp;
	uint64_t root_page = nodes[0].pc.value >> 12;
	size_t amark = 0;
	c64_artifact *art = c64_host_scratch_push(sizeof(*art), &amark);
	if (!art)
		return;
	for (unsigned cur = 0; cur < count && count < max_nodes; ++cur) {
		unsigned total_succ = (unsigned)nodes[cur].count + (unsigned)nodes[cur].side_count;
		for (unsigned s = 0; s < total_succ && count < max_nodes; ++s) {
			if (nodes[cur].is_call && s == 0)
				continue;
			c64_guest_pc target = s < nodes[cur].count
									? nodes[cur].successor[s]
									: nodes[cur].side_targets[s - nodes[cur].count];
			if ((target.value >> 12) != root_page)
				continue;
			bool dup = false;
			for (unsigned k = 0; k < count; ++k)
				if (nodes[k].pc.value == target.value) {
					dup = true;
					break;
				}
			if (dup)
				continue;
			bool is_ifunc = false;
			if (__atomic_load_n(&e->vm->pending_ifuncs, __ATOMIC_ACQUIRE) &&
				c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target.value, &is_ifunc) && is_ifunc)
				continue;
			size_t set = c64_jit_cache_index(e->jit, target.value);
			unsigned in_set = 0;
			for (unsigned m = 0; m < count; ++m)
				in_set += c64_jit_cache_index(e->jit, nodes[m].pc.value) == set;
			if (in_set >= e->jit->way_count || find(e, target))
				continue;
			c64_cfg_node nd = {.pc = target};
			c64_frozen req;
			if (c64_jit_freeze_discover(e, target, &req, &nd) != C64_OK ||
				!req.static_code || req.libc_thunk)
				continue;
			uint32_t ds = compute_dead_flags(e, &nd, &req, &nd, 1);
			req.key.flags |= (unsigned)nd.dead_edges * C64_DEAD_TAKEN | ds;
			fresh[count] = (c64_jit_block){0};
			c64_status ist;
			if (!try_translation(e, &req, art, &fresh[count], C64_SHM, &ist, nullptr))
				continue;
			if (ist == C64_ERR_CAPACITY)
				goto done;
			fresh[count].unguarded = req.unguarded;
			nodes[count] = nd;
			++count;
		}
	}
done:
	c64_host_scratch_pop(art, amark);
	*countp = count;
}

/* Lay out the frozen batch in guest-PC order and resolve its internal edges
	while writable. Publish cache entries only after the whole slab is RX. */
c64_status c64_jit_compile_batch(c64_engine *e, c64_guest_pc pc, unsigned limit, bool seed,
									c64_miss_reason root_reason, c64_jit_block **out) {
	if (limit > C64_CFG_LIMIT)
		limit = C64_CFG_LIMIT;
	size_t rmark = 0;
	bool use_predec = !e->jit->backend->pool && !e->jit->backend->demand_worker.path;
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED);
	int bl_mode = baseline_mode();
	bool allow_shared_bl = threaded && e->jit->shared != nullptr && shared_tier_enabled();
	bool want_baseline =
		!seed && limit == 1u && use_predec && !e->jit->exact && (!threaded || allow_shared_bl) &&
		!e->jit->region_diagnostics && !e->jit->mesh_diagnostics && bl_mode != 0 &&
		(allow_shared_bl || bl_mode == 2 || e->jit->host_count >= 256u) &&
		!e->jit->backend->bundle.count && e->jit->backend->disk.dir < 0 &&
		(e->jit->flags & (C64_CHAIN | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD)) ==
			(C64_CHAIN | C64_DIRECT_VA | C64_FAST_STORES | C64_GUARD) &&
		(e->jit->flags & (C64_OPEN_BUDGET | C64_ASYNC_IRQ)) != 0 &&
		!c64_jit_is_tier2(e->jit, pc.value);
	unsigned predec_cap = use_predec ? (limit == 1u ? C64_BLOCK_INSNS : 512u) : 0u;
	unsigned slot_cap = limit < 8u ? 8u : limit;
	size_t req_bytes = ((limit * sizeof(c64_frozen)) + 63u) & ~(size_t)63u;
	size_t node_bytes = ((slot_cap * sizeof(c64_cfg_node)) + 63u) & ~(size_t)63u;
	size_t fresh_bytes = ((slot_cap * sizeof(c64_jit_block)) + 63u) & ~(size_t)63u;
	size_t predec_bytes = (((size_t)predec_cap * sizeof(c64_decoded)) + 63u) & ~(size_t)63u;
	uint8_t *batch_buf = c64_host_scratch_push(req_bytes + node_bytes + fresh_bytes + predec_bytes, &rmark);
	if (!batch_buf)
		return C64_ERR_NOMEM;
	c64_frozen *requests = (c64_frozen *)(void *)batch_buf;
	c64_cfg_node *nodes = (c64_cfg_node *)(void *)(batch_buf + req_bytes);
	c64_jit_block *fresh = (c64_jit_block *)(void *)(batch_buf + req_bytes + node_bytes);
	c64_decoded *predec_pool = predec_cap
									? (c64_decoded *)(void *)(batch_buf + req_bytes + node_bytes + fresh_bytes)
									: nullptr;
	unsigned predec_used = 0;
	nodes[0] = (c64_cfg_node){.pc = pc};
	c64_status status[C64_CFG_LIMIT];
	c64_miss_reason reasons[C64_CFG_LIMIT];
	reasons[0] = root_reason;
	bool cached[C64_CFG_LIMIT];
	cached[0] = false;
	unsigned count = 1;
	for (unsigned i = 0; i < count; ++i) {
		c64_cfg_node *node = &nodes[i];
		/* The demand path has already missed this root in c64_jit_lookup. */
		c64_jit_block *existing =
			(i || seed) ? c64_jit_find(e, node->pc, &reasons[i]) : nullptr;
		if (existing) {
			cached[i] = true;
			node->kills_flags = existing->kills_flags;
			status[i] = C64_OK;
			continue;
		}
		c64_decoded *pd = (predec_pool && predec_used + C64_BLOCK_INSNS <= predec_cap)
								? predec_pool + predec_used
								: nullptr;
		if (want_baseline && i == 0) {
			if (!e->jit->tier_counts) {
				e->jit->tier_counts = calloc(C64_TIER_SLOTS, sizeof(*e->jit->tier_counts));
				if (e->jit->tier_counts)
					e->jit->tier_counts_mid = e->jit->tier_counts + C64_TIER_SLOTS / 2u;
			}
			if (!e->jit->tier2_bits)
				e->jit->tier2_bits = calloc(1024u, sizeof(*e->jit->tier2_bits));
			bool used_single = false;
			status[i] = c64_jit_freeze_baseline_decoded(e, node->pc, &requests[i], node, pd,
														&used_single);
			if (status[i] == C64_OK && used_single && !requests[i].libc_thunk &&
				!requests[i].plt_target) {
				requests[i].baseline = true;
				if (allow_shared_bl) {
					requests[i].tier_up_mode =
						(!e->jit->tier_counts || e->jit->tier2_promotions >= 4096u) ? 0u : 2u;
				} else {
					requests[i].tier_up_mode =
						(!e->jit->tier_counts || e->jit->host_count >= 8192u ||
						e->jit->tier2_promotions >= 96u)
							? 0u
							: (e->jit->host_count < 3072u ? 2u : 1u);
				}
			}
		} else {
			status[i] = c64_jit_freeze_discover_decoded(e, node->pc, &requests[i], node, pd);
		}
		if (status[i] == C64_OK && pd && requests[i].predecoded == pd)
			predec_used += requests[i].key.count;
		if (status[i] == C64_ERR_UNSUPPORTED) {
			c64_helper h;
			node->reads_flags = true;
			if (seed && c64_helper_classify(requests[i].key.source[0], &h))
				node->successor[node->count++] = (c64_guest_pc){node->pc.value + 4};
		} else if (status[i] != C64_OK && !seed && !i) {
			c64_status err = status[i];
			c64_host_scratch_pop(requests, rmark);
			return err;
		}
		bool blk_has_fp_simd = false;
		if (status[i] == C64_OK) {
			for (uint32_t k = 0; k < requests[i].key.count; ++k) {
				uint32_t w = requests[i].key.source[k];
				if (((w >> 25) & 7u) == 7u || (((w >> 25) & 5u) == 4u && ((w >> 26) & 1u) != 0)) {
					blk_has_fp_simd = true;
					break;
				}
			}
		}
		unsigned total_succ = (unsigned)node->count + (unsigned)node->side_count;
		for (unsigned s = 0; s < total_succ && count < limit; ++s) {
			if (!seed && node->is_call && s == 0)
				continue;
			c64_guest_pc target =
				s < node->count ? node->successor[s] : node->side_targets[s - node->count];
			if (!seed && !blk_has_fp_simd && e->jit->cold_counts &&
				c64_jit_eff_cold_threshold(e->jit, threaded) > 0u &&
				(node->count > 1u || s >= node->count) &&
				target.value > node->pc.value && !c64_jit_cold_seen(e->jit, target.value) &&
				!c64_jit_find(e, target, nullptr))
				continue;
			bool is_ifunc = false;
			if (__atomic_load_n(&e->vm->pending_ifuncs, __ATOMIC_ACQUIRE) &&
				c64_thunk_lookup(__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE), e->vm, target.value, &is_ifunc) && is_ifunc)
				continue;
			unsigned k = 0;
			while (k < count && nodes[k].pc.value != target.value)
				++k;
			if (k == count) {
				size_t set = c64_jit_cache_index(e->jit, target.value);
				unsigned in_set = 0;
				for (unsigned m = 0; m < count; ++m)
					in_set += c64_jit_cache_index(e->jit, nodes[m].pc.value) == set;
				if (in_set < e->jit->way_count) {
					nodes[count] = (c64_cfg_node){.pc = target};
					cached[count] = false;
					++count;
				}
			}
		}
	}
	/* Only an immediate, installed successor can authorize dropping a
		recipe. A later edge can still miss or encounter a budget boundary. */
	uint32_t dead_sides[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		dead_sides[i] = 0;
		if (cached[i])
			continue;
		if (requests[i].baseline) {
			if (nodes[i].has_wflags) {
				unsigned succ_lim = nodes[i].is_call ? (nodes[i].count ? 1u : 0u) : nodes[i].count;
				for (unsigned s = 0; s < succ_lim; ++s) {
					if (peek_kills_flags_fast(e, nodes[i].successor[s]))
						nodes[i].dead_edges |= (uint8_t)(1u << s);
				}
				if ((!nodes[i].is_call || (nodes[i].dead_edges & 1u)) && nodes[i].side_count) {
					unsigned nside = nodes[i].side_count < C64_DEAD_SIDE_MAX
										? nodes[i].side_count
										: C64_DEAD_SIDE_MAX;
					for (unsigned s = 0; s < nside; ++s) {
						if (peek_kills_flags_fast(e, nodes[i].side_targets[s]))
							dead_sides[i] |= UINT32_C(1) << (C64_DEAD_SIDE_SHIFT + s);
					}
				}
			}
			continue;
		}
		dead_sides[i] = compute_dead_flags(e, &nodes[i], &requests[i], nodes, count);
	}
	memset(fresh, 0, count * sizeof(fresh[0]));
	c64_status root_status = C64_OK;
	unsigned new_blocks = 0;
	for (unsigned i = 0; i < count; ++i)
		if (status[i] == C64_OK && !cached[i])
			++new_blocks;
	/* With userspace fence.i, a demand fill is cheap. Avoid installing
		untaken successors into private RX caches on short-lived or worker runs. */
	unsigned shm_cap = (!seed && limit == 1 && !e->jit->exact && !e->jit->region_diagnostics &&
						!e->jit->mesh_diagnostics && e->jit->use_shm && c64_shm_active() &&
						count == 1 && status[0] == C64_OK && !cached[0] &&
						requests[0].static_code && !requests[0].libc_thunk)
							? (c64_icache_fast() ? 1u : 8u)
							: 0u;
	e->jit->batching = true;
	e->jit->batch_cap = shm_cap ? shm_cap : (new_blocks ? new_blocks : 1u);
	unsigned order[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		unsigned pos = i;
		while (pos && nodes[order[pos - 1]].pc.value > nodes[i].pc.value) {
			order[pos] = order[pos - 1];
			--pos;
		}
		order[pos] = i;
	}
	c64_ticket *tickets[C64_CFG_LIMIT];
	for (unsigned i = 0; i < count; ++i) {
		tickets[i] = nullptr;
		if (status[i] != C64_OK || cached[i])
			continue;
		c64_backend *be = e->jit->backend;
		bool in_bundle = can_import(&requests[i]) && c64_bundle_find(&be->bundle, nodes[i].pc.value).size;
		if (!in_bundle)
			requests[i].key.flags |=
				(unsigned)nodes[i].dead_edges * C64_DEAD_TAKEN | dead_sides[i];
		bool use_shm = requests[i].static_code && e->jit->use_shm && c64_shm_active();
		bool shared = e->jit->use_memo;
		if (!be->pool || requests[i].libc_thunk || in_bundle ||
			(requests[i].static_code && c64_pack_exists(&be->disk, &requests[i].key)) ||
			(use_shm && c64_shm_exists(&requests[i].key)) ||
			(shared && c64_memo_exists(&requests[i].key)))
			continue;
		++e->jit->stats.compile_requests;
		record_recompile_reason(e->jit, reasons[i], 1);
		status[i] = c64_submit(be->pool, &requests[i], i ? C64_P2 : C64_P0, &tickets[i]);
		if (!i && status[i] != C64_OK)
			root_status = status[i];
	}
	bool root_shm_hit = false;
	for (unsigned k = 0; k < count; ++k) {
		unsigned i = order[k];
		if (status[i] != C64_OK && (status[i] != C64_ERR_UNSUPPORTED || (!seed && i)))
			continue;
		if (cached[i])
			continue;
		bool hit = false;
		uint64_t before = e->jit->stats.compile_requests;
		c64_status st = compile_frozen(e, &requests[i], status[i], seed, &fresh[i], tickets[i],
										!i ? &hit : nullptr);
		record_recompile_reason(e->jit, reasons[i], e->jit->stats.compile_requests - before);
		if (!i) {
			root_status = st;
			root_shm_hit = hit;
		}
	}
	if (shm_cap > 1 && root_shm_hit && root_status == C64_OK && fresh[0].rx.base)
		shm_extend_batch(e, nodes, fresh, &count, shm_cap);
	c64_status st = c64_seal_batch(e->jit, fresh, count);
	if (e->jit->region_diagnostics)
		fprintf(stderr, "craft64: region_pc=0x%" PRIx64 " candidates=%u seed=%u status=%s\n",
				pc.value, count, (unsigned)seed, c64_status_string(st == C64_OK ? root_status : st));
	if (!seed && e->jit->mesh_diagnostics)
		for (unsigned i = 0; i < count; ++i)
			fprintf(stderr, "craft64: mesh_pc=0x%" PRIx64 " successors=%u edge0=0x%" PRIx64
					" edge1=0x%" PRIx64 " dead_flag_edges=%u\n", nodes[i].pc.value, nodes[i].count,
					nodes[i].successor[0].value, nodes[i].successor[1].value, nodes[i].dead_edges);
	for (unsigned i = count; i--;) {
		if (st != C64_OK) {
			if (!fresh[i].shared) {
				c64_fault_map_destroy(&fresh[i].faults);
				c64_unpublish(&fresh[i].rx);
			}
		} else if (fresh[i].rx.base || fresh[i].negative) {
			c64_jit_block *b = c64_jit_install_slot(e, &fresh[i]);
			if (!i && out)
				*out = b;
		} else if (!i && out)
			*out = find(e, pc);
	}
	c64_host_scratch_pop(requests, rmark);
	if (st == C64_OK && root_status == C64_ERR_CAPACITY && limit > 1)
		return c64_jit_compile_batch(e, pc, 1, seed, root_reason, out);
	return st == C64_OK ? root_status : st;
}

bool c64_jit_unguard(c64_engine *e, uint64_t pc) {
	c64_chain_sync(e);
	c64_jit_block *b = find(e, (c64_guest_pc){pc});
	bool use_shared = e->jit->shared && !e->jit->exact &&
					__atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	if (!b && use_shared) {
		uint64_t gen = c64_vm_page_generation(e->vm, pc);
		unsigned flags = c64_jit_pc_flags(e, pc);
		c64_jit_block shared_blk = {0};
		if (gen && c64_shared_rx_lookup(e, (c64_guest_pc){pc}, gen, flags, &shared_blk))
			b = c64_jit_install_slot(e, &shared_blk);
	}
	if (!b || b->negative || b->unguarded || !(b->key.flags & C64_GUARD))
		return false;
	if (use_shared) {
		uint64_t gen = c64_vm_page_generation(e->vm, pc);
		unsigned flags = e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD);
		c64_jit_block shared_blk = {0};
		if (gen && c64_shared_rx_lookup(e, (c64_guest_pc){pc}, gen, flags, &shared_blk) &&
			shared_blk.unguarded) {
			c64_jit_remember_unguarded(e, pc);
			c64_jit_install_slot(e, &shared_blk);
			return true;
		}
	}
	if (b->guard_fails < 2u && ++b->guard_fails < 2u)
		return false;
	c64_jit_remember_unguarded(e, pc);
	if (e->jit->shared)
		c64_shared_rx_invalidate_pc(e->jit->shared, pc);
	c64_frozen r;
	unsigned unguarded_flags = e->jit->flags & ~(unsigned)(C64_GUARD | C64_INDEX_GUARD);
	c64_status st = c64_jit_freeze_flags(e, (c64_guest_pc){pc}, unguarded_flags, &r);
	c64_jit_block fresh = {0};
	uint64_t before = e->jit->stats.compile_requests;
	st = compile_frozen(e, &r, st, false, &fresh, nullptr, nullptr);
	record_recompile_reason(e->jit, C64_MISS_EPOCH, e->jit->stats.compile_requests - before);
	if (st == C64_OK) {
		c64_jit_install_slot(e, &fresh);
		return fresh.unguarded && fresh.rx.base != nullptr;
	}
	return false;
}

bool c64_jit_promote_tier2(c64_engine *e, uint64_t pc) {
	c64_chain_sync(e);
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED);
	bool use_shared = threaded && e->jit->shared != nullptr && !e->jit->exact;
	if (!e->jit->tier2_bits)
		e->jit->tier2_bits = calloc(1024u, sizeof(*e->jit->tier2_bits));
	if (use_shared) {
		uint64_t gen = c64_vm_page_generation(e->vm, pc);
		unsigned flags = c64_jit_pc_flags(e, pc);
		c64_jit_block shared_blk = {0};
		if (gen && c64_shared_rx_lookup(e, (c64_guest_pc){pc}, gen, flags, &shared_blk) &&
			!shared_blk.baseline) {
			c64_jit_mark_tier2(e->jit, pc);
			c64_jit_install_slot(e, &shared_blk);
			return true;
		}
	}
	unsigned promo_limit = use_shared ? 4096u : 96u;
	if (!use_shared) {
		c64_jit_block *root_b = find(e, (c64_guest_pc){pc});
		if (root_b && !root_b->negative && !root_b->baseline)
			return true;
	}
	if (e->jit->tier2_promotions >= promo_limit && e->jit->host_count >= 3072u)
		return false;
	++e->jit->tier2_promotions;
	enum { PROMOTE_CAP = 12 };
	unsigned cap = use_shared ? 1u : (e->jit->host_count >= 3072u ? 4u : (unsigned)PROMOTE_CAP);
	uint64_t queue[PROMOTE_CAP];
	unsigned qhead = 0, qtail = 0;
	queue[qtail++] = pc;
	uint64_t anchor = pc;
	bool has_anchor = false;
	while (qhead < qtail) {
		uint64_t cur_pc = queue[qhead++];
		c64_jit_mark_tier2(e->jit, cur_pc);
		c64_jit_block *b = find(e, (c64_guest_pc){cur_pc});
		if (!b || b->negative)
			continue;
		if (qtail < cap) {
			for (unsigned k = 0; k < b->rx.link_count && qtail < cap; ++k) {
				const c64_bound_link *l = &b->rx.links[k];
				if (l->meta & C64_LINK_IS_PIC)
					continue;
				uint64_t tgt = l->pc;
				bool allow = false;
				if (cur_pc == pc && !has_anchor && tgt != pc) {
					allow = true;
					anchor = tgt;
					has_anchor = true;
				} else {
					uint64_t d0 = tgt >= pc ? tgt - pc : pc - tgt;
					uint64_t d1 = tgt >= anchor ? tgt - anchor : anchor - tgt;
					allow = d0 <= 8192u || d1 <= 8192u;
				}
				if (!allow)
					continue;
				bool seen = false;
				for (unsigned q = 0; q < qtail; ++q)
					if (queue[q] == tgt)
						seen = true;
				if (!seen) {
					c64_jit_block *tb = find(e, (c64_guest_pc){tgt});
					if (tb && !tb->negative)
						queue[qtail++] = tgt;
				}
			}
		}
	}
	/* Collect only blocks that are still resident baseline blocks and freeze them as a batch. */
	size_t rmark = 0;
	size_t req_bytes = ((PROMOTE_CAP * sizeof(c64_frozen)) + 63u) & ~(size_t)63u;
	size_t node_bytes = ((PROMOTE_CAP * sizeof(c64_cfg_node)) + 63u) & ~(size_t)63u;
	size_t fresh_bytes = ((PROMOTE_CAP * sizeof(c64_jit_block)) + 63u) & ~(size_t)63u;
	size_t pd_bytes = (((size_t)PROMOTE_CAP * C64_BLOCK_INSNS * sizeof(c64_decoded)) + 63u) & ~(size_t)63u;
	uint8_t *buf = c64_host_scratch_push(req_bytes + node_bytes + fresh_bytes + pd_bytes, &rmark);
	if (!buf)
		return false;
	c64_frozen *reqs = (c64_frozen *)(void *)buf;
	c64_cfg_node *nodes = (c64_cfg_node *)(void *)(buf + req_bytes);
	c64_jit_block *fresh = (c64_jit_block *)(void *)(buf + req_bytes + node_bytes);
	c64_decoded *pd_pool = (c64_decoded *)(void *)(buf + req_bytes + node_bytes + fresh_bytes);
	c64_status fstatus[PROMOTE_CAP];
	unsigned ncand = 0;
	for (unsigned q = 0; q < qtail; ++q) {
		c64_jit_block *b = find(e, (c64_guest_pc){queue[q]});
		if (!b && q == 0 && use_shared) {
			uint64_t gen = c64_vm_page_generation(e->vm, queue[q]);
			unsigned flags = c64_jit_pc_flags(e, queue[q]);
			c64_jit_block shared_blk = {0};
			if (gen && c64_shared_rx_lookup(e, (c64_guest_pc){queue[q]}, gen, flags, &shared_blk) &&
				shared_blk.baseline)
				b = c64_jit_install_slot(e, &shared_blk);
		}
		if (!b || b->negative || !b->baseline)
			continue;
		nodes[ncand] = (c64_cfg_node){.pc = {queue[q]}};
		fstatus[ncand] = c64_jit_freeze_discover_decoded(
			e, (c64_guest_pc){queue[q]}, &reqs[ncand], &nodes[ncand],
			pd_pool + (size_t)ncand * C64_BLOCK_INSNS);
		if (fstatus[ncand] == C64_OK)
			++ncand;
	}
	if (!ncand) {
		c64_host_scratch_pop(buf, rmark);
		return false;
	}
	/* Sort by guest PC so c64_seal_batch lays out adjacent blocks spatially and binds jumps. */
	unsigned order[PROMOTE_CAP];
	for (unsigned i = 0; i < ncand; ++i) {
		unsigned pos = i;
		while (pos && nodes[order[pos - 1]].pc.value > nodes[i].pc.value) {
			order[pos] = order[pos - 1];
			--pos;
		}
		order[pos] = i;
	}
	uint32_t dead_sides[PROMOTE_CAP];
	for (unsigned i = 0; i < ncand; ++i)
		dead_sides[i] = compute_dead_flags(e, &nodes[i], &reqs[i], nodes, ncand);
	memset(fresh, 0, ncand * sizeof(fresh[0]));
	e->jit->batching = true;
	e->jit->batch_cap = ncand;
	for (unsigned k = 0; k < ncand; ++k) {
		unsigned i = order[k];
		reqs[i].key.flags |= (unsigned)nodes[i].dead_edges * C64_DEAD_TAKEN | dead_sides[i];
		uint64_t before = e->jit->stats.compile_requests;
		c64_status st = compile_frozen(e, &reqs[i], C64_OK, false, &fresh[i], nullptr, nullptr);
		record_recompile_reason(e->jit, C64_MISS_EPOCH, e->jit->stats.compile_requests - before);
		if (st != C64_OK) {
			fresh[i].rx.base = nullptr;
			fresh[i].negative = false;
		}
	}
	c64_status seal_st = c64_seal_batch(e->jit, fresh, ncand);
	bool promoted_root = false;
	uintptr_t pic_starts[PROMOTE_CAP], pic_limits[PROMOTE_CAP];
	unsigned pic_n = 0;
	for (unsigned i = ncand; i--;) {
		if (seal_st != C64_OK) {
			if (!fresh[i].shared) {
				c64_fault_map_destroy(&fresh[i].faults);
				c64_unpublish(&fresh[i].rx);
			}
		} else if (fresh[i].rx.base) {
			uintptr_t ps = 0, pl = 0;
			c64_jit_install_slot_defer_pic(e, &fresh[i], &ps, &pl);
			if (ps < pl) {
				pic_starts[pic_n] = ps;
				pic_limits[pic_n] = pl;
				++pic_n;
			}
			if (fresh[i].key.pc.value == pc)
				promoted_root = true;
		}
	}
	if (pic_n)
		c64_chain_clear_pics_batch(e->jit, pic_starts, pic_limits, pic_n);
	c64_host_scratch_pop(buf, rmark);
	return promoted_root;
}

c64_status c64_jit_seed(c64_engine *e) {
	return c64_jit_compile_batch(e, e->context.pc, C64_CFG_LIMIT, true, C64_MISS_COLD, nullptr);
}
