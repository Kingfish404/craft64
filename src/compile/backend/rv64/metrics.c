#include "compile/backend/rv64/emitter.h"
#include <string.h>

static void increment(rv_emitter *e, int field, unsigned amount) {
	if (!amount)
		return;
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, field));
	rv_addi(e, R_T0, R_T0, (int)amount);
	rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, field));
}

/* Weight each executed basic block by its own instruction and spill counts.
	Split fault sites so a synchronous exception can debit the unretired word.
	Relocations enter before a counter, fault PCs identify the actual access. */
void rv_measure(rv_emitter *e) {
	c64_artifact *a = e->art;
	uint32_t n = a->word_count;
	uint32_t words[C64_CODE_WORDS], entry[C64_CODE_WORDS], actual[C64_CODE_WORDS];
	bool start[C64_CODE_WORDS + 1] = {0};
	memcpy(words, a->words, n * sizeof(*words));
	for (uint32_t i = 0; i < n; ++i) {
		unsigned op = words[i] & 127;
		if (op == RV_JAL || op == RV_JALR || op == RV_BRANCH)
			start[i + 1] = true;
	}
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		if (a->relocs[i].target / 4 >= n) {
			e->status = C64_ERR_FORMAT;
			return;
		}
		start[a->relocs[i].target / 4] = true;
	}
	for (uint32_t i = 0; i < a->deopt_count; ++i) {
		c64_deopt d = a->deopts[i];
		if (d.reason == C64_DEOPT_MEMORY) {
			start[d.offset / 4] = start[d.offset / 4 + 1] = true;
			start[d.slow / 4] = true;
		}
	}
	start[n] = true;
	a->word_count = 0;
	for (uint32_t i = 0; i < n;) {
		uint32_t end = i, body = 0, loads = 0, stores = 0;
		do {
			uint32_t w = words[end];
			unsigned op = w & 127, base = w >> 15 & 31;
			body += !e->instrumentation[end];
			bool load = op == RV_LOAD || op == RV_FLOAD;
			bool store = op == RV_STORE || op == RV_FSTORE;
			if (load || store) {
				rv_decoded d;
				if (!rv_decode_isa(w, a->key.flags, &d)) {
					e->status = C64_ERR_FORMAT;
					return;
				}
				bool neon_scratch =
					base == R_FRAME && d.imm >= (int)RV_NEON_SCRATCH_OFF &&
					d.imm < (int)(RV_NEON_SCRATCH_OFF +
									(size_t)RV_NEON_SCRATCH_SLOTS * sizeof(uint64_t));
				bool spill = base == R_SP ||
							(base == R_FRAME && !neon_scratch &&
							d.imm >= (int)offsetof(c64_native_frame, saved));
				loads += spill && load;
				stores += spill && store;
			}
		} while (!start[++end]);
		entry[i] = rv_offset(e);
		rv_put(e, rv_s(RV_STORE, 3, R_FRAME, R_T0, offsetof(c64_native_frame, metric_scratch)));
		increment(e, offsetof(c64_native_frame, body_words), body);
		increment(e, offsetof(c64_native_frame, spill_reads), loads);
		increment(e, offsetof(c64_native_frame, spill_writes), stores);
		unsigned overhead = (rv_offset(e) - entry[i]) / 4 + 4;
		increment(e, offsetof(c64_native_frame, measured_words), end - i + overhead);
		rv_put(e, rv_i(RV_LOAD, R_T0, 3, R_FRAME, offsetof(c64_native_frame, metric_scratch)));
		for (; i < end; ++i) {
			actual[i] = rv_offset(e);
			rv_put(e, words[i]);
		}
	}
	for (uint32_t i = 0; i < a->reloc_count; ++i) {
		c64_reloc *r = &a->relocs[i];
		r->offset = actual[r->offset / 4];
		r->target = entry[r->target / 4];
	}
	for (uint32_t i = 0; i < a->link_count; ++i) {
		c64_direct_link *l = &a->links[i];
		l->address = actual[l->address / 4];
		l->check = actual[l->check / 4];
		l->jump = actual[l->jump / 4];
	}
	for (uint32_t i = 0; i < a->deopt_count; ++i) {
		c64_deopt *d = &a->deopts[i];
		bool same_slow = d->reason == C64_DEOPT_MEMORY && d->recovery == d->slow;
		d->offset = actual[d->offset / 4];
		d->recovery = same_slow ? entry[d->recovery / 4] : actual[d->recovery / 4];
		if (d->reason == C64_DEOPT_MEMORY)
			d->slow = entry[d->slow / 4];
	}
}
