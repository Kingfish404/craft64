#include "compile/backend/rv64/emitter.h"
#include <string.h>

const uint8_t rv_core[32] = {[0] = 9,   [1] = 18,  [2] = 19,  [3] = 20,  [4] = 21,  [5] = 15,
							[6] = 16,  [31] = 22, [19] = 23, [20] = 24, [21] = 25, [22] = 26,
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
	unsigned max_extra = rv_skip_budget(e) ? 2u : 1u;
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
		if (extra < max_extra) {
			if (!rv_has(e, C64_ZBA) && rv_skip_budget(e))
				r = extra == 0 ? R_T3 : R_A7;
			else
				r = extra == 0 ? R_A7 : R_T3;
			++extra;
		} else {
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
		if ((loop && mem_ops >= 2u) || mem_ops >= 4u) {
			if (rv_has(e, C64_ZBA)) {
				bool a7_used = false;
				for (unsigned g = 0; g < 32 && !a7_used; ++g)
					a7_used |= host[g] == R_A7;
				if (!a7_used)
					e->bias_reg = R_A7;
			}
			if (!e->bias_reg) {
				const unsigned victims[2] = {5u, 6u};
				for (unsigned k = 0; k < 2u && !e->bias_reg; ++k) {
					unsigned v = victims[k];
					if (host[v] && host[v] == rv_core[v] && !score[v]) {
						e->bias_reg = host[v];
						host[v] = 0;
						e->displaced |= UINT32_C(1) << v;
					}
				}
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
