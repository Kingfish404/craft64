#include "compile/backend/rv64/emitter.h"
#include "core/vm/layout.h"

/* W indices only advance. X strides may run in either direction. */
static uint64_t stride_magnitude(const c64_ir *u, const c64_ir_op *step, unsigned g, c64_ir_type type) {
	if ((step->tag != C64_IR_ADD && step->tag != C64_IR_SUB) ||
		step->type != type || !step->a || !step->b)
		return 0;
	const c64_ir_op *a = &u->ops[u->definitions[step->a - 1]];
	const c64_ir_op *b = &u->ops[u->definitions[step->b - 1]];
	if (a->tag != C64_IR_IMPORT || a->type != type || a->reg != g || b->tag != C64_IR_CONST)
		return 0;
	if (type == C64_I32)
		return step->tag == C64_IR_ADD ? b->imm : 0;
	return b->imm > INT64_MAX ? -b->imm : b->imm;
}

static bool full_double_op(const c64_helper *h) {
	return h->id >= C64_H_VFADD && h->id <= C64_H_VFMLS && h->size == 8 && h->length == 16;
}

static void pointer_guard(rv_emitter *e, uint32_t check, unsigned mask, unsigned shift) {
	unsigned combined = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(check & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (!r) {
			unsigned dst = combined ? R_T1 : R_T0;
			rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), (int)g * 8));
			if (!combined) {
				combined = R_T0;
				continue;
			}
			r = R_T1;
		}
		if (combined) {
			rv_alu(e, R_T0, 6, combined, r, 0);
			combined = R_T0;
		} else
			combined = r;
	}
	if (mask)
		rv_alu(e, R_T0, 7, combined, mask, 0);
	else
		rv_shift_i(e, R_T0, combined, shift, C64_SHIFT_LSR);
}

/* indexed_word_loop guards the invariant limit below 2^31. Compare the
	full X registers strictly: an equal start would miss the first B.NE exit.
	For larger steps NE must hit the limit exactly, LT/LO may overshoot it
	by at most step - 1. Even the last ADDW therefore has a zero high word. */
static unsigned word_loop_guards(rv_emitter *e, const c64_ir *u, uint32_t *exits) {
	unsigned index = e->loop_flag_ra, limit = e->loop_flag_rb;
	unsigned step = (unsigned)e->loop_flag_delta;
	exits[0] = rv_edge(e, rv_b(7, index, limit, 0));
	if (step == 1)
		return 1;
	if (u->term.condition == C64_NE) {
		rv_alu(e, R_T0, 0, limit, index, 32);
		rv_li(e, R_T1, step);
		rv_alu(e, R_T0, 7, R_T0, R_T1, 1); /* remu */
		exits[1] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	} else {
		rv_li(e, R_T0, (UINT32_C(1) << 31) - step);
		exits[1] = rv_edge(e, rv_b(6, R_T0, limit, 0));
	}
	return 2;
}

/* On the first iteration each addend is below the aperture, so base + scaled
	index stays inside the aperture plus the C64_INDEX_GUARD PROT_NONE tail.
	Thereafter each effective address moves by at most one page, even across
	X-register wrap. Every back edge must execute that same access, so it
	cannot jump over the inaccessible head or tail. Unlike scalar slow calls,
	a vector fault always leaves the block and invalidates the entry proof. */
static unsigned vector_index_guards(rv_emitter *e, const c64_ir *u, uint32_t written,
									uint32_t vec_writes, bool fp64, uint32_t *exits) {
	if (!rv_has(e, C64_INDEX_GUARD) || e->art->key.exact ||
		(u->term.tag != C64_CONDITIONAL && u->term.tag != C64_COMPARE_ZERO))
		return 0;
	uint64_t stride[32] = {0};
	uint32_t update[32] = {0}, seen = 0, word_updates = 0;
	bool uniform = fp64;
	for (uint32_t j = 0; j < u->count; ++j) {
		const c64_ir_op *p = &u->ops[j];
		if (p->tag == C64_IR_SIDE_EXIT)
			return 0;
		if (p->tag == C64_IR_LOAD || p->tag == C64_IR_STORE)
			uniform = false;
		if (p->tag != C64_IR_WRITE)
			continue;
		uint32_t bit = rv_v_bit(p->reg);
		if (p->type == C64_I32)
			word_updates |= bit;
		if ((seen & bit) || e->dead_write[j] || e->word_store[j] || e->fault_zext_end[j] ||
			(e->deferred_zext & bit) || (p->type == C64_I32 && e->low_only[p->a - 1]))
			stride[p->reg] = 0;
		else
			stride[p->reg] = stride_magnitude(u, &u->ops[u->definitions[p->a - 1]], p->reg, p->type);
		seen |= bit;
		update[p->reg] = p->origin;
	}
	uint32_t check = 0, scaled = 0, aligned = 0, advancing = 0, words = 0;
	uint32_t bounded = e->loop_flag_delta ? rv_v_bit(u->ops[e->loop_flag_write_op].reg) : 0;
	unsigned shift = 0;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		if (u->origins[i].opcode != C64_OP_SIMD)
			continue;
		c64_helper h;
		if (!c64_helper_classify(u->origins[i].word, &h)) {
			e->status = C64_ERR_FORMAT;
			return 0;
		}
		if (full_double_op(&h))
			continue;
		/* A plain scalar load before the sole X update also witnesses
			every step. A failed load exits before the next update. */
		if ((h.id == C64_H_V_SCALED || h.id == C64_H_V_UNSCALED) &&
			h.load && !h.offset && (h.size == 4 || h.size == 8) &&
			!((word_updates | vec_writes) & rv_v_bit(h.rn)) && update[h.rn] > i &&
			stride[h.rn] && stride[h.rn] <= 4096) {
			advancing |= rv_v_bit(h.rn);
			uniform = false;
			continue;
		}
		unsigned ext = h.word >> 13 & 7u;
		bool word = ext == C64_UXTW || ext == C64_SXTW;
		if (h.id != C64_H_V_INDEXED || h.size < 4 || h.rm == 31 ||
			(!word && ext != C64_UXTX && ext != C64_SXTX) ||
			((written | vec_writes) & rv_v_bit(h.rn)) || (vec_writes & rv_v_bit(h.rm))) {
			uniform = false;
			continue;
		}
		uint32_t base = rv_v_bit(h.rn), index = rv_v_bit(h.rm);
		uint64_t mag = stride[h.rm];
		if ((word && (!h.load || !(word_updates & index) || (ext == C64_SXTW && !(bounded & index)))) ||
			(!word && (word_updates & index)) ||
			((written & index) && (!mag || mag > (4096u >> h.shift) || update[h.rm] <= i))) {
			uniform = false;
			continue;
		}
		check |= base;
		if (word) {
			/* Unbounded UXTW retains the architectural zero extension.
				A 32-bit wrap returns to the guarded base plus < one page. */
			words |= index & ~bounded;
		} else if (h.shift) {
			scaled |= index;
			if (h.shift > shift)
				shift = h.shift;
		} else
			check |= index;
		e->vec_indexed[i] = 1;
		if (fp64 && h.size == 16 && !((mag << h.shift) & 7u)) {
			aligned |= base | (h.shift ? 0u : index);
			e->vec_indexed[i] = 8;
		} else
			uniform = false;
		if (mag)
			e->stride_proven = true;
	}
	check |= advancing;
	if (!check)
		return 0;
	unsigned n = 0;
	const unsigned bits = rv_aperture_bits(e);
	if (words) {
		pointer_guard(e, words, 0, 31);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (aligned) {
		rv_li(e, R_T2, (UINT64_MAX << bits) | 7u);
		pointer_guard(e, aligned, R_T2, 0);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (scaled) {
		pointer_guard(e, scaled, 0, bits - shift);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	if (check & ~(aligned | scaled)) {
		pointer_guard(e, check & ~(aligned | scaled), 0, bits);
		exits[n++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	e->checked_gpr |= ((check | scaled) & ~written) | advancing;
	e->stride_proven |= advancing != 0;
	/* Only full .2D arithmetic and proven Q transfers can reach this
		back edge. All of them preserve VL=2, e64, m1, including FP resumes. */
	if (uniform && rv_has(e, C64_RVV)) {
		e->vset_word = rv_vset(8);
		e->q_size = 8;
		rv_put(e, e->vset_word);
	}
	return n;
}

/* A single cold exit handles every failed entry proof before any guest
	instruction retires. Self edges bypass guards for invariant registers. */
unsigned rv_entry_guards(rv_emitter *e, const c64_ir *u, uint32_t exits[static 33]) {
	uint32_t written = 0, pointers = 0, scaled_idx = 0, sxtw_idx = 0, small_idx = 0, vec_writes = 0;
	bool indexed = false, fp64 = false;
	for (uint32_t i = 0; i < u->instructions; ++i) {
		c64_helper h;
		if (u->origins[i].opcode == C64_OP_SIMD && c64_helper_classify(u->origins[i].word, &h)) {
			vec_writes |= h.effects.write_gpr;
			indexed |= h.id == C64_H_V_INDEXED;
			fp64 |= full_double_op(&h);
		}
	}
	e->word_guards |= (e->loop_flag_sreg && !e->loop_flag_save) ? 0u : e->deferred_zext_iter1;
	e->nonneg32_guards &= ~vec_writes;
	e->word_guards &= ~(vec_writes | e->nonneg32_guards);
	unsigned count = 0, words = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(e->word_guards & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (words)
			rv_alu(e, R_T0, 6, words, r, 0);
		words = words ? R_T0 : r;
	}
	if (words) {
		rv_shift_i(e, R_T0, words, 32, C64_SHIFT_LSR);
		exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	unsigned nn = 0;
	for (unsigned g = 0; g < 32; ++g) {
		if (!(e->nonneg32_guards & (UINT32_C(1) << g)))
			continue;
		unsigned r = e->art->host[g];
		if (nn)
			rv_alu(e, R_T0, 6, nn, r, 0);
		nn = nn ? R_T0 : r;
	}
	if (nn) {
		rv_shift_i(e, R_T0, nn, 31, C64_SHIFT_LSR);
		exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
	}
	c64_guest_pc targets[2];
	size_t nsucc = c64_ir_successors(&u->term, targets);
	bool self = false;
	for (size_t s = 0; s < nsucc; ++s)
		self |= targets[s].value == u->entry.value;
	if (rv_has(e, C64_GUARD)) {
		for (uint32_t i = 0; i < u->count; ++i) {
			const c64_ir_op *p = &u->ops[i];
			if (p->tag == C64_IR_WRITE)
				written |= UINT32_C(1) << p->reg;
			if (p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE)
				continue;
			if (!u->vector_prefix && !e->guarded[i])
				continue;
			c64_pointer_proof proof;
			if (!c64_ir_pointer_proof(u, p, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof))
				continue;
			if (!proof.constant &&
				(vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg)))
				continue;
			if (proof.index &&
				(vec_writes & (UINT32_C(1) << u->ops[u->definitions[proof.index - 1]].reg)))
				continue;
			e->guarded[i] = true;
			if (!proof.constant)
				pointers |= UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg;
			if (proof.index) {
				unsigned ig = u->ops[u->definitions[proof.index - 1]].reg;
				uint32_t ibit = UINT32_C(1) << ig;
				pointers |= ibit;
				if (proof.index_sxtw)
					sxtw_idx |= ibit;
				else if (proof.index_shift)
					scaled_idx |= ibit;
			}
		}
		for (uint32_t i = 0; u->vector_prefix && i < u->instructions; ++i) {
			c64_helper h;
			if (u->origins[i].opcode == C64_OP_SIMD &&
				c64_helper_classify(u->origins[i].word, &h) && h.count &&
				!h.register_post && h.address_mode != C64_ADDR_REGISTER &&
				h.offset <= 2047 &&
				!((written | vec_writes) & (UINT32_C(1) << h.rn)))
				pointers |= UINT32_C(1) << h.rn;
		}
	}
	e->aligned_bases &= pointers & ~vec_writes;
	uint32_t loop_proven = 0;
	if (rv_has(e, C64_GUARD) && !e->art->key.exact) {
		uint64_t check_written = pointers & written & ~vec_writes & ~e->aligned_bases;
		while (check_written) {
			unsigned g = (unsigned)__builtin_ctzll(check_written);
			check_written &= check_written - 1u;
			uint32_t last_w = UINT32_MAX, w_cnt = 0;
			for (uint32_t i = 0; i < u->count; ++i)
				if (u->ops[i].tag == C64_IR_WRITE && !e->dead_write[i] && u->ops[i].reg == g) {
					last_w = i;
					++w_cnt;
				}
			if (last_w == UINT32_MAX || u->ops[last_w].type != C64_I64)
				continue;
			c64_value lv = u->ops[last_w].a;
			for (uint32_t j = last_w + 1; j < u->count; ++j) {
				const c64_ir_op *q = &u->ops[j];
				if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || e->guarded[j] ||
					!q->origin)
					continue;
				bool clean_origin = true;
				for (uint32_t m = j; m-- && u->ops[m].origin == q->origin;)
					if (u->ops[m].tag == C64_IR_WRITE || u->ops[m].tag == C64_IR_LOAD ||
						u->ops[m].tag == C64_IR_STORE)
						clean_origin = false;
				if (!clean_origin)
					continue;
				c64_value av = e->address_base[j] ? e->address_base[j] : q->a;
				const c64_ir_op *def = &u->ops[u->definitions[av - 1]];
				if (av == lv || (def->tag == C64_IR_IMPORT && def->type == C64_I64 &&
								def->reg == g && u->definitions[av - 1] > last_w)) {
					loop_proven |= UINT32_C(1) << g;
					break;
				}
			}
			/* Stride-proven loop pointer/index: checked once before the loop,
				modified by a bounded constant stride <= 4096 (<= 512 for scaled
				index) and unconditionally dereferenced every iteration so it
				cannot step past the 64 KiB PROT_NONE aperture guard without
				trapping SIGSEGV into rv_memory_cold's C64_GUARD_EXIT check. */
			if (self && !(loop_proven & (UINT32_C(1) << g)) && !rv_has(e, C64_BIASED) &&
				w_cnt == 1) {
				const c64_ir_op *step = &u->ops[u->definitions[lv - 1]];
				uint64_t mag = stride_magnitude(u, step, g, C64_I64);
				if (mag > 0 && mag <= 4096) {
					for (uint32_t j = 0; j < u->count; ++j) {
						const c64_ir_op *q = &u->ops[j];
						if (q->tag == C64_IR_SIDE_EXIT &&
							(e->diamond_dst[j] || q->imm == u->entry.value))
							break;
						if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) ||
							!e->guarded[j])
							continue;
						c64_pointer_proof proof;
						if (!c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof) ||
							proof.constant || proof.offset < -4096 || proof.offset > 4096)
							continue;
						bool ok_ptr =
							!proof.indexed &&
							u->ops[u->definitions[proof.base - 1]].reg == g;
						bool ok_idx =
							proof.index && !proof.index_sxtw && rv_has(e, C64_INDEX_GUARD) &&
							mag <= 512 &&
							u->ops[u->definitions[proof.index - 1]].reg == g &&
							!((written | vec_writes) &
								(UINT32_C(1) << u->ops[u->definitions[proof.base - 1]].reg));
						if (ok_ptr || ok_idx) {
							loop_proven |= UINT32_C(1) << g;
							e->stride_proven = true;
							break;
						}
					}
				}
			}
			/* Derived stride-proven loop pointer: g = inv_base + (stride_idx << shift)
				where inv_base < 32 GiB, stride_idx_0 < 4096, positive step << shift <= 4096,
				and g is unconditionally dereferenced each iteration (e.g. ud 0xb70). */
			if (self && !(loop_proven & (UINT32_C(1) << g)) && !rv_has(e, C64_BIASED)) {
				const c64_ir_op *add = &u->ops[u->definitions[lv - 1]];
				if (add->tag == C64_IR_ADD && add->type == C64_I64 && add->a && add->b) {
					bool deref_ok = false;
					for (uint32_t j = 0; j < u->count; ++j) {
						const c64_ir_op *q = &u->ops[j];
						if (q->tag == C64_IR_SIDE_EXIT &&
							(e->diamond_dst[j] || q->imm == u->entry.value))
							break;
						if ((q->tag != C64_IR_LOAD && q->tag != C64_IR_STORE) || !e->guarded[j])
							continue;
						c64_pointer_proof proof;
						if (c64_ir_pointer_proof(u, q, rv_has(e, C64_INDEX_GUARD), rv_aperture(e), &proof) &&
							!proof.constant && !proof.indexed && proof.offset >= -4096 &&
							proof.offset <= 4096 &&
							u->ops[u->definitions[proof.base - 1]].reg == g) {
							deref_ok = true;
							break;
						}
					}
					for (unsigned side = 0; deref_ok && side < 2; ++side) {
						c64_value vb = side ? add->b : add->a;
						c64_value vi = side ? add->a : add->b;
						const c64_ir_op *ob = &u->ops[u->definitions[vb - 1]];
						if (ob->tag != C64_IR_IMPORT || ob->type != C64_I64 || ob->reg == g ||
							((written | vec_writes | e->aligned_bases) & (UINT32_C(1) << ob->reg)))
							continue;
						unsigned shift = 0;
						const c64_ir_op *oi = &u->ops[u->definitions[vi - 1]];
						if (oi->tag == C64_IR_LSL && oi->type == C64_I64 && oi->imm <= 3) {
							shift = (unsigned)oi->imm;
							oi = &u->ops[u->definitions[oi->a - 1]];
						}
						if (oi->tag != C64_IR_ADD || oi->type != C64_I64 || !oi->a || !oi->b)
							continue;
						const c64_ir_op *ia = &u->ops[u->definitions[oi->a - 1]];
						const c64_ir_op *ib = &u->ops[u->definitions[oi->b - 1]];
						if (ia->tag != C64_IR_IMPORT || ia->type != C64_I64 ||
							ib->tag != C64_IR_CONST)
							continue;
						unsigned ig = ia->reg;
						if (ig == g || ig == ob->reg ||
							((vec_writes | e->aligned_bases) & (UINT32_C(1) << ig)))
							continue;
						int64_t step = (int64_t)ib->imm;
						if (step <= 0 || (uint64_t)step > (4096u >> shift))
							continue;
						unsigned iw_cnt = 0;
						bool iw_match = false;
						for (uint32_t j = 0; j < u->count; ++j)
							if (u->ops[j].tag == C64_IR_WRITE && !e->dead_write[j] &&
								u->ops[j].reg == ig) {
								++iw_cnt;
								iw_match = u->ops[j].type == C64_I64 && u->ops[j].a == oi->dst;
							}
						if (iw_cnt != 1 || !iw_match)
							continue;
						if (!(pointers & (UINT32_C(1) << ig)))
							loop_proven |= UINT32_C(1) << ig;
						pointers |= (UINT32_C(1) << ob->reg) | (UINT32_C(1) << ig);
						small_idx |= UINT32_C(1) << ig;
						loop_proven |= UINT32_C(1) << g;
						e->stride_proven = true;
						break;
					}
				}
			}
		}
	}
	for (unsigned pass = 0; pass < (self ? 2u : 1u); ++pass) {
		if (!pass && self && e->loop_f_pin) {
			uint64_t m = e->loop_f_pin;
			bool any = false;
			while (m) {
				unsigned q = (unsigned)__builtin_ctzll(m);
				m &= m - 1u;
				int off = (int)(offsetof(c64_guest_context, v) + q * sizeof(c64_vector128));
				bool dbl = (e->loop_f_double & (UINT32_C(1) << q)) != 0;
				unsigned dst = any ? R_T1 : R_T0;
				rv_put(e, rv_i(RV_LOAD, dst, 3, rv_ctx(e), off + 8));
				if (any)
					rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				any = true;
				if (!dbl) {
					rv_put(e, rv_i(RV_LOAD, R_T1, 6, rv_ctx(e), off + 4));
					rv_alu(e, R_T0, 6, R_T0, R_T1, 0);
				}
			}
			if (any)
				exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		if (!pass && self && u->vector_prefix && rv_has(e, C64_GUARD) && !e->art->key.exact) {
			bool reads_fpcr = false, writes_fpcr = false;
			for (uint32_t i = 0; i < u->instructions; ++i) {
				if (u->origins[i].opcode != C64_OP_SIMD)
					continue;
				c64_helper h;
				if (!c64_helper_classify(u->origins[i].word, &h) ||
					(h.effects.write_state & C64_H_FPCR)) {
					writes_fpcr = true;
					break;
				}
				if (h.effects.read_state & C64_H_FPCR)
					reads_fpcr = true;
			}
			if (reads_fpcr && !writes_fpcr) {
				rv_put(e, rv_i(RV_LOAD, R_T0, 6, rv_ctx(e), offsetof(c64_guest_context, fpcr)));
				exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
				e->fpcr_checked = true;
			}
		}
		if (pass) {
			e->q_size = 0;
			e->vset_word = 0;
			e->vset_pos = 0;
			if (u->vector_prefix && e->loop_flag_delta)
				count += word_loop_guards(e, u, exits + count);
			if (indexed)
				count += vector_index_guards(e, u, written, vec_writes, fp64, exits + count);
			e->pass1_guards = count;
			e->loop = rv_offset(e);
		}
		uint32_t check = !self ? pointers
								: (pointers & (pass ? (written & ~loop_proven)
													: (~written | loop_proven)));
		uint32_t natural = check & e->aligned_bases;
		if (natural) {
			rv_li(e, R_T2, (UINT64_MAX << rv_aperture_bits(e)) | (e->alignment - 1u));
			pointer_guard(e, natural, R_T2, 0);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		uint32_t small_c = (!pass ? (check & small_idx) : 0u);
		if (small_c) {
			pointer_guard(e, small_c, 0, 12);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		uint32_t sxtw_c = check & sxtw_idx & ~small_c;
		if (sxtw_c) {
			pointer_guard(e, sxtw_c, 0, 31);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		check &= ~(natural | small_c | sxtw_c);
		uint32_t scaled = check & scaled_idx;
		if (scaled) {
			pointer_guard(e, scaled, 0, 32);
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
		check &= ~scaled;
		if (check) {
			pointer_guard(e, check, 0, rv_aperture_bits(e));
			exits[count++] = rv_edge(e, rv_b(1, R_T0, 0, 0));
		}
	}
	if (!self) {
		e->pass1_guards = count;
		e->loop = rv_offset(e);
		e->q_size = 0;
		e->vset_word = 0;
		e->vset_pos = 0;
	}
	e->checked_gpr |= pointers & ~written & ~vec_writes;
	return count;
}

void rv_plan_page_base(rv_emitter *e, const c64_ir *u, bool is_self_loop) {
	if (!e->chain || u->vector_prefix || !rv_has(e, C64_DIRECT_VA) || rv_has(e, C64_BIASED) ||
		!rv_has(e, C64_OPEN_BUDGET | C64_FAST_STORES) || e->art->key.exact)
		return;
	uint64_t pages[8] = {0};
	unsigned counts[8] = {0};
	unsigned np = 0;
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->tag != C64_IR_LOAD && p->tag != C64_IR_STORE) || !e->guarded[i])
			continue;
		c64_value av = e->address_base[i] ? e->address_base[i] : p->a;
		if (e->locations[av - 1])
			continue;
		const c64_ir_op *ad = &u->ops[u->definitions[av - 1]];
		uint64_t addr = ad->imm + (uint64_t)(int64_t)e->displacement[i];
		if (ad->tag != C64_IR_CONST || addr >= rv_aperture(e) ||
			(p->alignment > 1 && (addr & (p->alignment - 1)) != 0))
			continue;
		uint64_t hi = (addr + 0x800u) & ~UINT64_C(0xfff);
		if ((int64_t)(int32_t)hi != (int64_t)hi)
			continue;
		unsigned slot = np;
		for (unsigned k = 0; k < np; ++k)
			if (pages[k] == hi) {
				slot = k;
				break;
			}
		if (slot < 8) {
			if (slot == np) {
				pages[np] = hi;
				counts[np] = 0;
				++np;
			}
			++counts[slot];
		}
	}
	unsigned best = 0;
	uint64_t best_hi = 0;
	for (unsigned k = 0; k < np; ++k)
		if (counts[k] > best) {
			best = counts[k];
			best_hi = pages[k];
		}
	if (best < (is_self_loop ? 1u : 3u))
		return;
	bool clobbers_a2 = is_self_loop && u->term.tag == C64_CONDITIONAL && !e->fused;
	for (uint32_t i = 0; !clobbers_a2 && i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if ((p->dst && e->omit[p->dst - 1]) || e->dead_flags[i])
			continue;
		bool deferred = (e->fused && i == e->flag_op) || e->flag_mode[i] == 2;
		if ((p->tag == C64_IR_SIDE_EXIT && !p->mode && !e->side_flag[i]) ||
			(p->tag >= C64_IR_FLAGS && p->tag <= C64_IR_COND_FLAGS && !deferred) ||
			(p->tag == C64_IR_SELECT && e->side_flag[i] <= 0)) {
			clobbers_a2 = true;
			break;
		}
	}
	const unsigned cands[] = {R_A5, R_A6, R_A7, R_T3, R_A2};
	unsigned reg = 0;
	for (unsigned c = 0; c < 5 && !reg; ++c) {
		unsigned cand = cands[c];
		if ((cand == R_A7 && !rv_has(e, C64_ZBA)) || (cand == R_T3 && !rv_skip_budget(e)) ||
			(cand == R_A2 && clobbers_a2))
			continue;
		bool used = cand == e->generation_reg || cand == e->loop_flag_sreg;
		for (unsigned g = 0; g < 32 && !used; ++g)
			used |= e->art->host[g] == cand;
		for (uint32_t v = 0; v < u->values && !used; ++v)
			used |= e->locations[v] == (int)cand;
		if (!used)
			reg = cand;
	}
	if (!reg)
		return;
	rv_put(e, rv_u(RV_LUI, reg, (unsigned)(best_hi >> 12) & 0xfffffu));
	e->page_base_reg = reg;
	e->page_base_hi = best_hi;
	e->page_base_live = true;
}
