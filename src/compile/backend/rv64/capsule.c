#include "compile/backend/rv64/emitter.h"
#include <string.h>

const uint8_t rv_core[32] = {[0] = 9,   [1] = 18,  [2] = 19,  [3] = 20,  [4] = 21,  [8] = 15,
							[9] = 16,  [31] = 22, [19] = 23, [20] = 24, [21] = 25, [22] = 26,
							[30] = 27, [23] = 30};

void rv_capsule_plan(rv_emitter *e, const c64_ir *u) {
	unsigned score[32] = {0}, pre_score[32] = {0};
	uint8_t *host = e->art->host;
	memcpy(host, rv_core, sizeof(rv_core));
	uint32_t writes = 0, read_before_write = 0;
	uint32_t first_side_origin = u->instructions;
	bool has_side = false;
	for (uint32_t i = 0; i < u->count; ++i)
		if (u->ops[i].tag == C64_IR_SIDE_EXIT) {
			first_side_origin = u->ops[i].origin;
			has_side = true;
			break;
		}
	uint32_t first_simd_origin = u->instructions;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (u->origins[i].opcode != C64_OP_SIMD || !c64_helper_classify(u->origins[i].word, &h))
			continue;
		if (first_simd_origin == u->instructions)
			first_simd_origin = i;
		uint32_t rw_mask = h.effects.read_gpr | h.effects.write_gpr;
		read_before_write |= rw_mask; /* Conservative when SIMD/atomics are present. */
		writes |= h.effects.write_gpr;
		uint64_t rw = rw_mask;
		while (rw) {
			unsigned g = (unsigned)__builtin_ctzll(rw);
			++score[g];
			if (i < first_side_origin)
				++pre_score[g];
			rw &= rw - 1u;
		}
	}
	uint32_t seen_write = 0;
	bool past_side = false;
	bool past_simd = false;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if (!past_simd && p->origin >= first_simd_origin) {
			/* Before a SIMD/atomic helper that may fault or guard-exit via rv_vector_cold,
				any register not yet unconditionally written must hold its entry value. */
			read_before_write |= ~seen_write;
			past_simd = true;
		}
		if (p->tag == C64_IR_IMPORT || p->tag == C64_IR_WRITE) {
			++score[p->reg];
			if (!past_side)
				++pre_score[p->reg];
		}
		if (p->tag == C64_IR_IMPORT) {
			uint32_t bit = UINT32_C(1) << p->reg;
			if (!(seen_write & bit))
				read_before_write |= bit;
		} else if (p->tag == C64_IR_WRITE) {
			uint32_t bit = UINT32_C(1) << p->reg;
			writes |= bit;
			seen_write |= bit;
		} else if (p->tag == C64_IR_SIDE_EXIT) {
			/* Before a side exit (which may skip subsequent writes via a
				diamond), any register not yet written must hold its entry value.
				Faultable memory ops use rv_cold_return_written() to flush only
				registers already valid at that op. */
			read_before_write |= ~seen_write;
			past_side = true;
		}
	}
	bool loop = (u->term.tag == C64_DIRECT || u->term.tag == C64_CONDITIONAL ||
				u->term.tag == C64_COMPARE_ZERO) &&
				(u->term.target.value == u->entry.value || u->term.next.value == u->entry.value);
	unsigned extra = 0;
	bool a7_pinned_hi = rv_a7_hi_win(e);
	unsigned max_extra = (rv_skip_budget(e) ? 1u : 0u) + (a7_pinned_hi ? 0u : 1u);
	for (;;) {
		unsigned best = 32, high = 0;
		for (unsigned g = 0; g < 32; ++g)
			if (!host[g] && !rv_core[g] && score[g] > high &&
				(loop || !has_side || pre_score[g] > 0)) {
				best = g;
				high = score[g];
			}
		if (best == 32 || high < (loop ? 1u : 3u))
			break;
		unsigned r = 0;
		bool prefer_unused_core = loop && extra == 1u && max_extra == 2u;
		if (prefer_unused_core) {
			for (unsigned g = 0; g < 32; ++g)
				if (host[g] && host[g] == rv_core[g] && !score[g]) {
					r = host[g];
					host[g] = 0;
					e->displaced |= UINT32_C(1) << g;
					break;
				}
		}
		if (!r && extra < max_extra) {
			if (a7_pinned_hi)
				r = R_T3;
			else if (!rv_has(e, C64_ZBA) && rv_skip_budget(e))
				r = extra == 0 ? R_T3 : R_A7;
			else
				r = extra == 0 ? R_A7 : R_T3;
			++extra;
		} else if (!r) {
			if (!loop && (u->instructions < 12 || high < 4))
				break;
			unsigned victim = 32;
			for (unsigned g = 0; g < 32; ++g)
				if (host[g] && host[g] == rv_core[g] && !score[g]) {
					victim = g;
					break;
				}
			if (victim == 32 && (loop || u->instructions >= 24)) {
				unsigned best_sc = UINT32_MAX;
				for (unsigned g = 0; g < 31; ++g)
					if (host[g] && host[g] == rv_core[g] && score[g] < best_sc &&
						((loop || u->instructions >= 64) ? high >= score[g] * 2u + 4u
														: (score[g] <= 1u && high >= 6u))) {
						best_sc = score[g];
						victim = g;
					}
			}
			if (victim < 32) {
				r = host[victim];
				host[victim] = 0;
				e->displaced |= UINT32_C(1) << victim;
			}
		}
		if (!r)
			break;
		host[best] = (uint8_t)r;
		e->local_mask |= UINT32_C(1) << best;
	}
	e->dirty = e->local_mask & writes;
	/* Self-loop entry guards may exit on iteration 2+ via rv_capsule_transfer(false);
		load dirty non-core registers once before the loop so iteration-1 exits stay exact. */
	e->local_load_mask = (e->local_mask & read_before_write) | (loop ? e->dirty : 0u);
	e->word_mask = !rv_has(e, C64_ZBA) && (rv_skip_budget(e) ? extra < 2 : extra < 1);
	/* On biased Direct-VA (Sv39), pin frame->bias in an unused argument register
		(preferring free R_A7 with Zba, else displacing unused core x5/x6) so memory-heavy
		loops avoid reloading bias on every access. */
	if (e->chain && rv_has(e, C64_DIRECT_VA) && rv_has(e, C64_BIASED)) {
		unsigned mem_ops = 0;
		for (uint32_t i = 0; i < u->count && mem_ops < 4u; ++i)
			mem_ops += u->ops[i].tag == C64_IR_LOAD || u->ops[i].tag == C64_IR_STORE;
		for (uint32_t i = 0; u->vector_prefix && i < u->instructions && mem_ops < 4u; ++i) {
			c64_helper h;
			if (u->origins[i].opcode == C64_OP_SIMD &&
				c64_helper_classify(u->origins[i].word, &h) && h.count)
				++mem_ops;
		}
		if ((loop && mem_ops >= 2u) || mem_ops >= 4u || (rv_a7_free(e) && mem_ops >= 2u)) {
			if (rv_a7_free(e)) {
				bool a7_used = false;
				for (unsigned g = 0; g < 32 && !a7_used; ++g)
					a7_used |= host[g] == R_A7;
				if (!a7_used)
					e->bias_reg = R_A7;
			}
			if (!e->bias_reg && ((loop && mem_ops >= 2u) || mem_ops >= 4u)) {
				const unsigned victims[2] = {9u, 8u};
				for (unsigned k = 0; k < 2u && !e->bias_reg; ++k) {
					unsigned v = victims[k];
					if (host[v] && host[v] == rv_core[v] && !score[v]) {
						e->bias_reg = host[v];
						host[v] = 0;
						e->displaced |= UINT32_C(1) << v;
						e->hi_win_displaced |= UINT32_C(1) << v;
					}
				}
			}
		}
	}
	/* On Sv39 high-VA blocks, keep vm->hi_win_bias permanently in R_A7 when Zba is
		available (zero prologue load), and reserve up to 2 intra-block translated-base
		cache slots. */
	if (e->chain && rv_has(e, C64_DIRECT_VA) && rv_has(e, C64_HI_VA) &&
		rv_has(e, C64_FAST_STORES) && !e->art->key.exact &&
		!(rv_has(e, C64_WIDE_APERTURE) && !rv_has(e, C64_BIASED))) {
		if (a7_pinned_hi)
			e->hi_win_reg = R_A7;
		bool guarded_mode = rv_has(e, C64_GUARD);
		unsigned hi_ops = 0;
		for (uint32_t i = 0; i < u->count && hi_ops < 6u; ++i) {
			const c64_ir_op *p = &u->ops[i];
			if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
				continue;
			c64_pointer_proof proof;
			if (guarded_mode && !u->vector_prefix &&
				c64_ir_pointer_proof(u, p, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof))
				continue;
			++hi_ops;
		}
		if (!guarded_mode && u->vector_prefix) {
			for (uint32_t i = 0; i < u->instructions && hi_ops < 6u; ++i) {
				c64_helper h;
				if (u->origins[i].opcode == C64_OP_SIMD &&
					c64_helper_classify(u->origins[i].word, &h) && h.count)
					++hi_ops;
			}
		}
		if (hi_ops >= 2u || (loop && hi_ops >= 1u)) {
			const unsigned free_cands[2] = {R_A7, R_T3};
			const unsigned victims[8] = {22u, 21u, 20u, 19u, 23u, 4u, 9u, 8u};
			unsigned *targets[3];
			bool displace_ok[3];
			unsigned ntargets = 0;
			if (loop) {
				if (!e->hi_win_reg) {
					targets[ntargets] = &e->hi_win_reg;
					displace_ok[ntargets++] = true;
				}
				if (hi_ops >= 2u) {
					targets[ntargets] = &e->hi_win_cache_reg[0];
					displace_ok[ntargets++] = true;
				}
				if (hi_ops >= 3u) {
					targets[ntargets] = &e->hi_win_cache_reg[1];
					displace_ok[ntargets++] = true;
				}
			} else {
				targets[ntargets] = &e->hi_win_cache_reg[0];
				displace_ok[ntargets++] = hi_ops >= 3u;
				if (hi_ops >= 4u) {
					targets[ntargets] = &e->hi_win_cache_reg[1];
					displace_ok[ntargets++] = hi_ops >= 5u;
				}
				if (!e->hi_win_reg && hi_ops >= 3u) {
					targets[ntargets] = &e->hi_win_reg;
					displace_ok[ntargets++] = hi_ops >= 6u;
				}
			}
			for (unsigned t = 0; t < ntargets; ++t) {
				unsigned r = 0;
				for (unsigned k = 0; k < 2u && !r; ++k) {
					unsigned cand = free_cands[k];
					if ((cand == R_A7 && !rv_a7_free(e)) ||
						(cand == R_T3 && !rv_skip_budget(e)))
						continue;
					bool used = cand == e->bias_reg || cand == e->hi_win_reg ||
								cand == e->hi_win_cache_reg[0] || cand == e->hi_win_cache_reg[1];
					for (unsigned g = 0; g < 32u && !used; ++g)
						used |= host[g] == cand;
					if (!used)
						r = cand;
				}
				if (!r && displace_ok[t]) {
					for (unsigned k = 0; k < 8u && !r; ++k) {
						unsigned v = victims[k];
						if (host[v] && host[v] == rv_core[v] && !score[v]) {
							r = host[v];
							host[v] = 0;
							e->displaced |= UINT32_C(1) << v;
							e->hi_win_displaced |= UINT32_C(1) << v;
						}
					}
				}
				*targets[t] = r;
			}
		}
	}
}

void rv_capsule_exit(rv_emitter *e, uint32_t dirty_mask) {
	const uint8_t *host = e->art->host;
	uint64_t stores = e->dirty & dirty_mask;
	uint64_t loads = e->displaced;
	while (stores) {
		unsigned g = (unsigned)__builtin_ctzll(stores);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), host[g], (int)g * 8));
		stores &= stores - 1u;
	}
	while (loads) {
		unsigned g = (unsigned)__builtin_ctzll(loads);
		rv_put(e, rv_i(RV_LOAD, rv_core[g], 3, rv_ctx(e), (int)g * 8));
		loads &= loads - 1u;
	}
	if (!rv_has(e, C64_ZBA) && !e->word_mask) {
		rv_addi(e, R_A7, 0, -1);
		rv_shift_i(e, R_A7, R_A7, 32, C64_SHIFT_LSR);
	}
}

void rv_capsule_transfer(rv_emitter *e, bool enter) {
	if (!enter) {
		rv_capsule_exit(e, ~UINT32_C(0));
		return;
	}
	const uint8_t *host = e->art->host;
	uint64_t stores = e->displaced;
	uint64_t loads = e->local_load_mask;
	while (stores) {
		unsigned g = (unsigned)__builtin_ctzll(stores);
		rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), rv_core[g], (int)g * 8));
		stores &= stores - 1u;
	}
	while (loads) {
		unsigned g = (unsigned)__builtin_ctzll(loads);
		rv_put(e, rv_i(RV_LOAD, host[g], 3, rv_ctx(e), (int)g * 8));
		loads &= loads - 1u;
	}
}
