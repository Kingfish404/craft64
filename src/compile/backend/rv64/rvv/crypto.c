#include "compile/backend/rv64/rvv/internal.h"

bool rv_v_crypto_native(const c64_helper *h, unsigned flags) {
	switch (h->id) {
	case C64_H_AES_ED:
	case C64_H_AES_MC:
		return (flags & (C64_RVV | C64_ZVCRYPTO)) == (C64_RVV | C64_ZVCRYPTO);
	case C64_H_SHA256_3: {
		unsigned op = (h->word >> 12) & 3u;
		if (op == 2u)
			return (flags & C64_RVV) != 0;
		return op < 2u && (flags & (C64_RVV | C64_ZVCRYPTO)) == (C64_RVV | C64_ZVCRYPTO);
	}
	case C64_H_SHA_2:
		return ((h->word >> 12) & 3u) == 2u && (flags & C64_RVV) != 0;
	case C64_H_PMULL_64:
		return (flags & (C64_RVV | C64_ZVCRYPTO)) == (C64_RVV | C64_ZVCRYPTO) ||
			(flags & C64_ZBC) != 0;
	default:
		return false;
	}
}

static void crypto_load_reads(rv_emitter *e, uint32_t reads) {
	while (reads) {
		unsigned rq = (unsigned)__builtin_ctz(reads);
		if (rq < 8 && (e->f_dirty & rv_v_bit(rq))) {
			rv_v_flush_scalar_one(e, rq);
			e->q_loaded &= ~rv_v_bit(rq);
		}
		rv_v_load(e, rq);
		reads &= reads - 1;
	}
}

static void crypto_mark_written(rv_emitter *e, unsigned d) {
	e->q_dirty |= rv_v_bit(d);
	e->q_loaded |= rv_v_bit(d);
	if (d < 8) {
		e->f_loaded &= (uint8_t)~rv_v_bit(d);
		e->f_dirty &= (uint8_t)~rv_v_bit(d);
	}
}

static void crypto_vror32(rv_emitter *e, unsigned dst, unsigned src, unsigned rot, unsigned tmp) {
	if (rv_has(e, C64_ZVBB)) {
		rv_v_op(e, 20, VI, dst, src, rot); /* vror.vi */
	} else {
		rv_v_op(e, 40, VI, dst, src, rot);       /* vsrl.vi */
		rv_v_op(e, 37, VI, tmp, src, 32u - rot); /* vsll.vi */
		rv_v_op(e, 10, VV, dst, dst, tmp);       /* vor.vv */
	}
}

static void emit_aes(rv_emitter *e, const c64_helper *h, unsigned i) {
	unsigned d = h->rd, n = h->rn;
	bool dec = (h->word & (1u << 12)) != 0;
	if (h->id == C64_H_AES_MC) {
		/* Fuse consecutive AESE+AESMC / AESD+AESIMC by converting vaesef/df -> vaesem/dm. */
		if (e->last_aes_valid && e->last_aes_origin + 1u == i &&
			rv_offset(e) == e->last_aes_word_off + 1u &&
			!e->diamond_join[i] && !e->art->key.exact &&
			d == e->last_aes_rd && n == e->last_aes_rd && dec == e->last_aes_dec) {
			e->art->words[e->last_aes_word_off] &= ~(UINT32_C(1) << 15);
			e->last_aes_valid = false;
			return;
		}
		e->last_aes_valid = false;
		rv_v_config(e, 4);
		crypto_load_reads(e, h->effects.read_vec);
		uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
		unsigned vzero = rv_v_scratch(e, &reserved);
		rv_v_op(e, 23, VI, vzero, 0, 0);
		if (d != n)
			rv_v_op(e, 23, VV, d, 0, n);
		/* Standalone MixColumns = InvFinal + Mid (or Final + InvMid for AESIMC). */
		rv_put(e, rv_vcrypto_op(0x29u, d, vzero, dec ? 3u : 1u));
		rv_put(e, rv_vcrypto_op(0x29u, d, vzero, dec ? 0u : 2u));
		crypto_mark_written(e, d);
		return;
	}
	rv_v_config(e, 4);
	crypto_load_reads(e, h->effects.read_vec);
	uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
	unsigned vzero = rv_v_scratch(e, &reserved);
	rv_v_op(e, 23, VI, vzero, 0, 0);
	rv_v_op(e, 11, VV, d, d, n); /* vxor.vv d, d, n */
	uint32_t off = rv_offset(e);
	rv_put(e, rv_vcrypto_op(0x29u, d, vzero, dec ? 1u : 3u)); /* vaesdf.vs / vaesef.vs */
	crypto_mark_written(e, d);
	e->last_aes_origin = i;
	e->last_aes_word_off = off;
	e->last_aes_rd = (uint8_t)d;
	e->last_aes_dec = dec;
	e->last_aes_valid = true;
}

static void emit_sha256_su0(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn;
	rv_v_config(e, 4);
	crypto_load_reads(e, h->effects.read_vec);
	uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
	unsigned t = rv_v_scratch(e, &reserved);
	unsigned r1 = rv_v_scratch(e, &reserved);
	unsigned r2 = rv_v_scratch(e, &reserved);
	unsigned tmp = rv_has(e, C64_ZVBB) ? 0u : rv_v_scratch(e, &reserved);
	rv_v_op(e, 15, VI, t, d, 1); /* {x1, x2, x3, ?} */
	rv_v_op(e, 14, VI, t, n, 3); /* {x1, x2, x3, y0} */
	crypto_vror32(e, r1, t, 7u, tmp);
	crypto_vror32(e, r2, t, 18u, tmp);
	rv_v_op(e, 11, VV, r1, r1, r2);
	rv_v_op(e, 40, VI, r2, t, 3);
	rv_v_op(e, 11, VV, r1, r1, r2);
	rv_v_op(e, 0, VV, d, d, r1);
	crypto_mark_written(e, d);
}

static void emit_sha256_su1(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	rv_v_config(e, 4);
	crypto_load_reads(e, h->effects.read_vec);
	uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
	unsigned base = rv_v_scratch(e, &reserved);
	unsigned s1 = rv_v_scratch(e, &reserved);
	unsigned out_lo = rv_v_scratch(e, &reserved);
	unsigned r2 = rv_v_scratch(e, &reserved);
	unsigned s1b = rv_v_scratch(e, &reserved);
	unsigned tmp = rv_has(e, C64_ZVBB) ? 0u : rv_v_scratch(e, &reserved);
	rv_v_op(e, 15, VI, base, n, 1);   /* {y1, y2, y3, ?} */
	rv_v_op(e, 14, VI, base, m, 3);   /* {y1, y2, y3, z0} */
	rv_v_op(e, 0, VV, base, d, base); /* x + t0 */
	rv_v_op(e, 15, VI, out_lo, m, 2); /* {z2, z3, ?, ?} */
	crypto_vror32(e, s1, out_lo, 17u, tmp);
	crypto_vror32(e, r2, out_lo, 19u, tmp);
	rv_v_op(e, 11, VV, s1, s1, r2);
	rv_v_op(e, 40, VI, r2, out_lo, 10);
	rv_v_op(e, 11, VV, s1, s1, r2);
	rv_v_op(e, 0, VV, out_lo, base, s1); /* lanes 0..1 = out[0..1] */
	crypto_vror32(e, s1b, out_lo, 17u, tmp);
	crypto_vror32(e, r2, out_lo, 19u, tmp);
	rv_v_op(e, 11, VV, s1b, s1b, r2);
	rv_v_op(e, 40, VI, r2, out_lo, 10);
	rv_v_op(e, 11, VV, s1b, s1b, r2);
	rv_v_op(e, 14, VI, s1, s1b, 2); /* {s1[0], s1[1], s1b[0], s1b[1]} */
	rv_v_op(e, 0, VV, d, base, s1);
	crypto_mark_written(e, d);
}

static void emit_sha256_h(rv_emitter *e, const c64_helper *h, unsigned op) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	unsigned va = op == 1u ? n : d;
	unsigned vb = op == 1u ? d : n;
	rv_v_config(e, 4);
	crypto_load_reads(e, h->effects.read_vec);
	uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
	unsigned v_idx = rv_v_scratch(e, &reserved);
	unsigned va_s = rv_v_scratch(e, &reserved);
	unsigned vb_s = rv_v_scratch(e, &reserved);
	unsigned feba = rv_v_scratch(e, &reserved);
	unsigned hgdc = rv_v_scratch(e, &reserved);
	rv_v_op(e, 20, MVV, v_idx, 0, 17);  /* vid.v v_idx = {0, 1, 2, 3} */
	rv_v_op(e, 11, VI, v_idx, v_idx, 1); /* vxor.vi v_idx, 1 = {1, 0, 3, 2} */
	rv_v_op(e, 12, VV, va_s, va, v_idx); /* vrgather.vv -> {b, a, d, c} */
	rv_v_op(e, 12, VV, vb_s, vb, v_idx); /* vrgather.vv -> {f, e, h, g} */
	rv_v_op(e, 23, VV, feba, 0, vb_s);
	rv_v_op(e, 14, VI, feba, va_s, 2);   /* {f, e, b, a} */
	rv_v_op(e, 15, VI, hgdc, vb_s, 2);   /* {h, g, ?, ?} */
	rv_v_op(e, 15, VI, va_s, va_s, 2);   /* {d, c, ?, ?} */
	rv_v_op(e, 14, VI, hgdc, va_s, 2);   /* {h, g, d, c} */
	rv_put(e, rv_vcrypto_op(0x2fu, hgdc, feba, m)); /* vsha2cl.vv (rounds 0,1) */
	rv_put(e, rv_vcrypto_op(0x2eu, feba, hgdc, m)); /* vsha2ch.vv (rounds 2,3) */
	if (op == 0u) {
		rv_v_op(e, 15, VI, va_s, feba, 2);  /* {b', a', ?, ?} */
		rv_v_op(e, 15, VI, vb_s, hgdc, 2);  /* {d', c', ?, ?} */
		rv_v_op(e, 14, VI, va_s, vb_s, 2);  /* {b', a', d', c'} */
		rv_v_op(e, 12, VV, d, va_s, v_idx); /* {a', b', c', d'} */
	} else {
		rv_v_op(e, 14, VI, feba, hgdc, 2);  /* {f', e', h', g'} */
		rv_v_op(e, 12, VV, d, feba, v_idx); /* {e', f', g', h'} */
	}
	crypto_mark_written(e, d);
}

static void emit_pmull64(rv_emitter *e, const c64_helper *h) {
	unsigned d = h->rd, n = h->rn, m = h->rm;
	bool high = (h->word & (1u << 30)) != 0;
	if (rv_has(e, C64_RVV) && rv_has(e, C64_ZVCRYPTO)) {
		rv_v_config(e, 8);
		crypto_load_reads(e, h->effects.read_vec);
		uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
		unsigned hi = rv_v_scratch(e, &reserved);
		rv_v_op(e, 13, MVV, hi, n, m); /* vclmulh.vv */
		rv_v_op(e, 12, MVV, d, n, m);  /* vclmul.vv */
		if (high) {
			rv_v_op(e, 15, VI, d, d, 1);
			rv_v_op(e, 15, VI, hi, hi, 1);
		}
		rv_v_op(e, 14, VI, d, hi, 1); /* vslideup.vi d, hi, 1 */
		crypto_mark_written(e, d);
		return;
	}
	if (rv_has(e, C64_RVV)) {
		rv_v_config(e, 8);
		crypto_load_reads(e, h->effects.read_vec);
		uint32_t reserved = h->effects.read_vec | rv_v_bit(d);
		unsigned t = rv_v_scratch(e, &reserved);
		if (high) {
			rv_v_op(e, 15, VI, t, n, 1);
			rv_v_op(e, 16, MVV, R_T0, t, 0);
			rv_v_op(e, 15, VI, t, m, 1);
			rv_v_op(e, 16, MVV, R_T1, t, 0);
		} else {
			rv_v_op(e, 16, MVV, R_T0, n, 0);
			rv_v_op(e, 16, MVV, R_T1, m, 0);
		}
		rv_put(e, rv_clmul(R_A0, R_T0, R_T1));
		rv_put(e, rv_clmulh(R_A1, R_T0, R_T1));
		rv_v_op(e, 16, MVX, d, 0, R_A0);
		rv_v_op(e, 16, MVX, t, 0, R_A1);
		rv_v_op(e, 14, VI, d, t, 1);
		crypto_mark_written(e, d);
		return;
	}
	rv_vector_flush(e);
	int off_hi = high ? 8 : 0;
	rv_put(e, rv_i(RV_LOAD, R_T0, 3, rv_ctx(e), rv_v_vec_offset(n) + off_hi));
	rv_put(e, rv_i(RV_LOAD, R_T1, 3, rv_ctx(e), rv_v_vec_offset(m) + off_hi));
	rv_put(e, rv_clmul(R_A0, R_T0, R_T1));
	rv_put(e, rv_clmulh(R_A1, R_T0, R_T1));
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A0, rv_v_vec_offset(d)));
	rv_put(e, rv_s(RV_STORE, 3, rv_ctx(e), R_A1, rv_v_vec_offset(d) + 8));
}

bool rv_v_crypto_emit(rv_emitter *e, const c64_helper *h, unsigned i) {
	if (!rv_v_crypto_native(h, e->art->key.flags))
		return false;
	switch (h->id) {
	case C64_H_AES_ED:
	case C64_H_AES_MC:
		emit_aes(e, h, i);
		return true;
	case C64_H_SHA_2:
		e->last_aes_valid = false;
		emit_sha256_su0(e, h);
		return true;
	case C64_H_SHA256_3: {
		e->last_aes_valid = false;
		unsigned op = (h->word >> 12) & 3u;
		if (op == 2u)
			emit_sha256_su1(e, h);
		else
			emit_sha256_h(e, h, op);
		return true;
	}
	case C64_H_PMULL_64:
		e->last_aes_valid = false;
		emit_pmull64(e, h);
		return true;
	default:
		return false;
	}
}
