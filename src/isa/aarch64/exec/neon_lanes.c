#include "isa/aarch64/exec/neon_internal.h"
#include <math.h>
#include <string.h>

uint64_t c64_neon_integer_lane(const c64_helper *h, uint64_t n, uint64_t m, uint64_t d) {
	unsigned bits = 8u * h->size;
	uint64_t sign = UINT64_C(1) << (bits - 1);
	switch (h->id) {
	case C64_H_UHADD: {
		if (h->word & (1u << 13)) {
			int64_t diff = (h->word & (1u << 29))
								? (int64_t)n - (int64_t)m
								: (int64_t)c64_sign_extend(n, bits) - (int64_t)c64_sign_extend(m, bits);
			return (uint64_t)(diff >= 0 ? diff >> 1 : ~((~diff) >> 1));
		}
		uint64_t round = (h->word >> 12) & 1u;
		if (h->word & (1u << 29))
			return (n + m + round) >> 1;
		int64_t sum = (int64_t)c64_sign_extend(n, bits) + (int64_t)c64_sign_extend(m, bits) + (int64_t)round;
		return (uint64_t)(sum >= 0 ? sum >> 1 : ~((~sum) >> 1));
	}
	case C64_H_UABD: {
		if (h->word & (1u << 29))
			return n >= m ? n - m : m - n;
		int64_t diff = (int64_t)c64_sign_extend(n, bits) - (int64_t)c64_sign_extend(m, bits);
		return (uint64_t)(diff < 0 ? -diff : diff);
	}
	case C64_H_ABA: {
		uint64_t diff;
		if (h->word & (1u << 29))
			diff = n >= m ? n - m : m - n;
		else {
			int64_t sd = (int64_t)c64_sign_extend(n, bits) - (int64_t)c64_sign_extend(m, bits);
			diff = (uint64_t)(sd < 0 ? -sd : sd);
		}
		return d + diff;
	}
	case C64_H_VCLZ: {
		if (h->word & (1u << 29))
			return n == 0 ? bits : (unsigned)__builtin_clz((unsigned)n) - (32u - bits);
		uint32_t v = (uint32_t)((n & sign ? ~n : n) & c64_low_mask(bits));
		return v == 0 ? bits - 1u : (unsigned)__builtin_clz(v) - (32u - bits) - 1u;
	}
	case C64_H_VAND: return n & m;
	case C64_H_VBIC: return n & ~m;
	case C64_H_VORR: return (h->word & (1u << 22)) ? (n | ~m) : (n | m);
	case C64_H_VEOR: return n ^ m;
	case C64_H_VNOT: return ~n;
	case C64_H_ADD_D:
	case C64_H_VADD: return n + m;
	case C64_H_SUB_D:
	case C64_H_VSUB: return n - m;
	case C64_H_VMUL: return n * m;
	case C64_H_VMLA: return d + n * m;
	case C64_H_VMLS: return d - n * m;
	case C64_H_VABS_D:
	case C64_H_VABS: return n & sign ? -n : n;
	case C64_H_VNEG_D:
	case C64_H_VNEG: return -n;
	case C64_H_UMIN: return n < m ? n : m;
	case C64_H_UMAX: return n > m ? n : m;
	case C64_H_SMIN: return (n ^ sign) < (m ^ sign) ? n : m;
	case C64_H_SMAX: return (n ^ sign) > (m ^ sign) ? n : m;
	case C64_H_SHL_D:
	case C64_H_SHL: return n << h->shift;
	case C64_H_SLI_D:
	case C64_H_SLI:
		if (h->word & (1u << 12))
			return (n << h->shift) | (d & ((UINT64_C(1) << h->shift) - 1));
		else {
			uint64_t low = h->shift == bits ? 0 : c64_low_mask(bits - h->shift);
			return (d & ~low) | (h->shift == bits ? 0 : (n >> h->shift));
		}
	case C64_H_SHR_D: {
		bool unsign = (h->word & (1u << 29)) != 0;
		bool round = (h->word & (1u << 13)) != 0;
		if (unsign) {
			uint64_t shifted = h->shift == bits ? 0 : n >> h->shift;
			return shifted + (round ? ((n >> (h->shift - 1)) & 1) : 0);
		}
		if (round)
			return h->shift == bits ? 0
									: c64_sign_extend(n >> h->shift, bits - h->shift) +
											((n >> (h->shift - 1)) & 1);
		return h->shift == bits ? (n & sign ? UINT64_MAX : 0)
								: c64_sign_extend(n >> h->shift, bits - h->shift);
	}
	case C64_H_SRA_D: {
		bool unsign = (h->word & (1u << 29)) != 0;
		bool round = (h->word & (1u << 13)) != 0;
		uint64_t shifted;
		if (unsign) {
			shifted = h->shift == bits ? 0 : n >> h->shift;
			if (round)
				shifted += (n >> (h->shift - 1)) & 1;
		} else if (round)
			shifted = h->shift == bits ? 0
										: c64_sign_extend(n >> h->shift, bits - h->shift) +
											((n >> (h->shift - 1)) & 1);
		else
			shifted = h->shift == bits ? (n & sign ? UINT64_MAX : 0)
										: c64_sign_extend(n >> h->shift, bits - h->shift);
		return d + shifted;
	}
	case C64_H_USHR: return h->shift == bits ? 0 : n >> h->shift;
	case C64_H_URSHR: {
		if (h->word & (1u << 29))
			return (h->shift == bits ? 0 : n >> h->shift) + ((n >> (h->shift - 1)) & 1);
		if (h->shift == bits)
			return 0;
		return c64_sign_extend(n >> h->shift, bits - h->shift) + ((n >> (h->shift - 1)) & 1);
	}
	case C64_H_USRA: {
		uint64_t shifted = h->shift == bits ? 0 : n >> h->shift;
		if (h->word & (1u << 13))
			shifted += (n >> (h->shift - 1)) & 1;
		return d + shifted;
	}
	case C64_H_SSRA:
	case C64_H_SSHR: {
		bool round = h->id == C64_H_SSRA && (h->word & (1u << 13));
		uint64_t shifted;
		if (round)
			shifted = h->shift == bits ? 0 : c64_sign_extend(n >> h->shift, bits - h->shift) + ((n >> (h->shift - 1)) & 1);
		else
			shifted = h->shift == bits ? (n & sign ? UINT64_MAX : 0)
										: c64_sign_extend(n >> h->shift, bits - h->shift);
		return h->id == C64_H_SSRA ? d + shifted : shifted;
	}
	case C64_H_CMHI_D:
	case C64_H_CMHI: return n > m ? UINT64_MAX : 0;
	case C64_H_CMGT_D:
	case C64_H_CMGT: return (n ^ sign) > (m ^ sign) ? UINT64_MAX : 0;
	case C64_H_CMGE_D:
	case C64_H_CMGE: return (n ^ sign) >= (m ^ sign) ? UINT64_MAX : 0;
	case C64_H_CMGT_D_ZERO:
	case C64_H_CMGT_ZERO: return (n ^ sign) > sign ? UINT64_MAX : 0;
	case C64_H_CMGE_ZERO: return !(n & sign) ? UINT64_MAX : 0;
	case C64_H_CMLT_D_ZERO:
	case C64_H_CMLT_ZERO: return (n & sign) ? UINT64_MAX : 0;
	case C64_H_CMLE_D_ZERO:
	case C64_H_CMLE_ZERO: return (n == 0 || (n & sign)) ? UINT64_MAX : 0;
	case C64_H_CMTST_D:
	case C64_H_CMTST: return (n & m) != 0 ? UINT64_MAX : 0;
	case C64_H_USHL: {
		int shift = (int)(m & 127) - (int)(m & 128);
		bool unsign = (h->word & (1u << 29)) != 0;
		bool round = (h->word & (1u << 12)) != 0;
		bool negative = !unsign && (n & sign);
		if (shift >= (int)bits)
			return 0;
		if (shift >= 0)
			return n << (unsigned)shift;
		unsigned r = (unsigned)-shift;
		if (round) {
			if (r > bits)
				return 0;
			if (r == bits)
				return unsign ? ((n >> (bits - 1)) & 1) : 0;
			uint64_t base = unsign ? (n >> r) : c64_sign_extend(n >> r, bits - r);
			return base + ((n >> (r - 1)) & 1);
		}
		if (r >= bits)
			return negative ? UINT64_MAX : 0;
		return negative ? c64_sign_extend(n >> r, bits - r) : (n >> r);
	}
	case C64_H_CMEQ_D_ZERO:
	case C64_H_CMEQ_ZERO: return n == 0 ? UINT64_MAX : 0;
	case C64_H_CMEQ_D:
	case C64_H_CMEQ: return n == m ? UINT64_MAX : 0;
	case C64_H_BSL: return (n & d) | (m & ~d);
	case C64_H_BIF: return (d & m) | (n & ~m);
	case C64_H_CNT: return (unsigned)__builtin_popcount((unsigned)n);
	case C64_H_VRBIT: {
		uint64_t v = n & 0xffu;
		v = ((v & 0xf0u) >> 4) | ((v & 0x0fu) << 4);
		v = ((v & 0xccu) >> 2) | ((v & 0x33u) << 2);
		return ((v & 0xaau) >> 1) | ((v & 0x55u) << 1);
	}
	case C64_H_PMUL: {
		uint64_t prod = 0;
		for (unsigned bit = 0; bit < 8; ++bit)
			if (m & (UINT64_C(1) << bit))
				prod ^= n << bit;
		return prod & 0xffu;
	}
	case C64_H_URECPE: {
		uint32_t v = (uint32_t)n;
		if (h->word & (1u << 29)) {
			if ((v & 0xc0000000u) == 0)
				return 0xffffffffu;
			uint64_t a = (v & 0x80000000u) ? (4u * (uint64_t)(v >> 24) + 2u)
											: (2u * (uint64_t)(v >> 23) + 1u);
			uint64_t q = (UINT64_C(1) << 28) / a;
			uint64_t b = 1u;
			while ((b + 1u) * (b + 1u) <= q)
				++b;
			while ((b + 1u) * (b + 1u) * a < (UINT64_C(1) << 28))
				++b;
			while (b * b * a >= (UINT64_C(1) << 28))
				--b;
			return ((b + 1u) >> 1) << 23;
		}
		if ((v & 0x80000000u) == 0)
			return 0xffffffffu;
		uint64_t a = 2u * (uint64_t)(v >> 23) + 1u;
		uint64_t b = (UINT64_C(1) << 19) / a;
		return ((b + 1u) >> 1) << 23;
	}
	case C64_H_CMGE_D_ZERO: return n >> 63 ? 0 : UINT64_MAX;
	case C64_H_USHR_D: return h->shift == 64 ? 0 : n >> h->shift;
	case C64_H_BIT: return (d & ~m) | (n & m);
	case C64_H_CMHS_D:
	case C64_H_CMHS: return n >= m ? UINT64_MAX : 0;
	default: return 0;
	}
}

c64_exit_kind c64_neon_lane_loop(c64_guest_context *c, const c64_helper *h,
								c64_vector128 n, c64_vector128 m, c64_vector128 d) {
	c64_vector128 result = {0, 0};
	unsigned size = h->size;
	if (h->id == C64_H_MOVI_WORD || h->id == C64_H_MOVI_MSL || h->id == C64_H_VFIMM_S)
		size = 4;
	else if (h->id == C64_H_MOVI_H)
		size = 2;
	else if (h->id == C64_H_VFIMM_D)
		size = 8;
	unsigned lanes = h->length / size;
	uint64_t lane_sign = UINT64_C(1) << (size * 8 - 1);
	bool lane_unsign = (h->word & (1u << 29)) != 0;
	uint64_t reduced = 0;
	if (h->id == C64_H_UMINV)
		reduced = lane_unsign ? UINT64_MAX : (lane_sign - 1);
	else if (h->id == C64_H_UMAXV)
		reduced = lane_unsign ? 0 : lane_sign;
	for (unsigned i = 0; i < lanes; ++i) {
		uint64_t a = c64_neon_lane(n, i, size), b = c64_neon_lane(m, i, size), acc = c64_neon_lane(d, i, size), value;
		switch (h->id) {
		case C64_H_VMUL_ELEM: value = a * c64_neon_lane(m, h->lane_index, size); break;
		case C64_H_MLA_ELEM: {
			uint64_t prod = a * c64_neon_lane(m, h->lane_index, size);
			value = (h->word & (1u << 14)) ? acc - prod : acc + prod;
			break;
		}
		case C64_H_QDMULH:
		case C64_H_QDMULH_ELEM: {
			unsigned bits = size * 8;
			bool round = h->id == C64_H_QDMULH ? lane_unsign : ((h->word & (1u << 12)) != 0);
			uint64_t rhs = h->id == C64_H_QDMULH_ELEM ? c64_neon_lane(m, h->lane_index, size) : b;
			int64_t sa = (int64_t)c64_sign_extend(a, bits);
			int64_t sb = (int64_t)c64_sign_extend(rhs, bits);
			int64_t smin = -(INT64_C(1) << (bits - 1));
			int64_t smax = (INT64_C(1) << (bits - 1)) - 1;
			if (sa == smin && sb == smin) {
				c->fpsr |= 1u << 27;
				value = (uint64_t)smax;
			} else {
				int64_t prod = 2 * (sa * sb) + (round ? (INT64_C(1) << (bits - 1)) : 0);
				value = prod >= 0 ? ((uint64_t)prod >> bits) : ~((~(uint64_t)prod) >> bits);
			}
			break;
		}
		case C64_H_QSHL_IMM_SCALAR:
		case C64_H_QSHL_IMM: {
			unsigned bits = size * 8, sh = h->shift;
			bool dst_unsign = lane_unsign;
			bool src_unsign = dst_unsign && ((h->word & (1u << 12)) != 0);
			if (src_unsign) {
				if (sh > 0 && (a >> (bits - sh)) != 0) {
					c->fpsr |= 1u << 27;
					value = c64_low_mask(bits);
				} else
					value = a << sh;
			} else if (dst_unsign) {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				if (sa < 0) {
					c->fpsr |= 1u << 27;
					value = 0;
				} else if (sh > 0 && ((uint64_t)sa >> (bits - sh)) != 0) {
					c->fpsr |= 1u << 27;
					value = c64_low_mask(bits);
				} else
					value = (uint64_t)sa << sh;
			} else if (sh == 0) {
				value = a;
			} else {
				int64_t sa = (int64_t)c64_sign_extend(a, bits);
				int64_t max_in = (int64_t)((UINT64_C(1) << (bits - 1 - sh)) - 1);
				int64_t min_in = -(int64_t)(UINT64_C(1) << (bits - 1 - sh));
				if (sa > max_in) {
					c->fpsr |= 1u << 27;
					value = lane_sign - 1;
				} else if (sa < min_in) {
					c->fpsr |= 1u << 27;
					value = lane_sign;
				} else
					value = (uint64_t)sa << sh;
			}
			break;
		}
		case C64_H_QSHL: {
			unsigned bits = size * 8;
			int shift = (int)(b & 127) - (int)(b & 128);
			bool round = (h->word & (1u << 12)) != 0;
			if (shift == 0) {
				value = a;
			} else if (shift > 0) {
				if (shift >= (int)bits) {
					if (a == 0)
						value = 0;
					else {
						c->fpsr |= 1u << 27;
						value = lane_unsign ? c64_low_mask(bits)
											: ((a & lane_sign) ? lane_sign : (lane_sign - 1));
					}
				} else if (lane_unsign) {
					unsigned sh = (unsigned)shift;
					if ((a >> (bits - sh)) != 0) {
						c->fpsr |= 1u << 27;
						value = c64_low_mask(bits);
					} else
						value = a << sh;
				} else {
					unsigned sh = (unsigned)shift;
					int64_t sa = (int64_t)c64_sign_extend(a, bits);
					int64_t max_in = (int64_t)((UINT64_C(1) << (bits - 1 - sh)) - 1);
					int64_t min_in = -(int64_t)(UINT64_C(1) << (bits - 1 - sh));
					if (sa > max_in) {
						c->fpsr |= 1u << 27;
						value = lane_sign - 1;
					} else if (sa < min_in) {
						c->fpsr |= 1u << 27;
						value = lane_sign;
					} else
						value = (uint64_t)sa << sh;
				}
			} else {
				unsigned r = (unsigned)-shift;
				if (r >= bits) {
					if (round)
						value = (r == bits && lane_unsign) ? ((a >> (bits - 1)) & 1u) : 0;
					else
						value = (!lane_unsign && (a & lane_sign)) ? UINT64_MAX : 0;
				} else if (lane_unsign) {
					value = (a >> r) + (round ? ((a >> (r - 1)) & 1u) : 0);
				} else {
					int64_t sa = (int64_t)c64_sign_extend(a, bits);
					int64_t q = sa >= 0 ? (int64_t)((uint64_t)sa >> r)
										: (int64_t)(~((~(uint64_t)sa) >> r));
					if (round && (((uint64_t)sa >> (r - 1)) & 1u))
						q += 1;
					value = (uint64_t)q;
				}
			}
			break;
		}
		case C64_H_DUP_ELEMENT: value = c64_neon_lane(n, h->lane_index, size); break;
		case C64_H_DUP: value = c64_gpr(c, h->rn); break;
		case C64_H_MOVI_MSL: {
			unsigned shift = h->word & (1u << 12) ? 16u : 8u;
			value = ((uint64_t)c64_modified_immediate(h->word, 1) << shift) | c64_low_mask(shift);
			if (h->word & (1u << 29))
				value = ~value;
			break;
		}
		case C64_H_MOVI_H:
		case C64_H_MOVI_WORD:
			value = c64_modified_immediate(h->word, size);
			if (h->word & (1u << 29))
				value = ~value;
			break;
		case C64_H_VFIMM_S:
		case C64_H_VFIMM_D: {
			unsigned imm = c64_modified_immediate(h->word, 1);
			unsigned exp = (imm & 64u) ? (size == 4 ? 124u : 1020u) : (size == 4 ? 128u : 1024u);
			unsigned frac = size == 4 ? 23u : 52u;
			uint64_t sbit = size == 4 ? (UINT64_C(1) << 31) : (UINT64_C(1) << 63);
			value = ((imm & 128u) ? sbit : 0) | ((uint64_t)(exp + ((imm >> 4) & 3u)) << frac) |
					((uint64_t)(imm & 15u) << (frac - 4));
			break;
		}
		case C64_H_MOVI_BYTE: value = c64_modified_immediate(h->word, 1); break;
		case C64_H_ORR_IMM: value = acc | c64_modified_immediate(h->word, size); break;
		case C64_H_BIC_WORD:
		case C64_H_BIC_IMM: value = acc & ~c64_modified_immediate(h->word, size); break;
		case C64_H_UADDLV:
			reduced += lane_unsign ? a : c64_sign_extend(a, size * 8);
			continue;
		case C64_H_ADDV: reduced += a; continue;
		case C64_H_UMINV:
			if (lane_unsign ? (a < reduced) : ((a ^ lane_sign) < (reduced ^ lane_sign)))
				reduced = a;
			continue;
		case C64_H_UMAXV:
			if (lane_unsign ? (a > reduced) : ((a ^ lane_sign) > (reduced ^ lane_sign)))
				reduced = a;
			continue;
		case C64_H_ADDP:
		case C64_H_UMAXP:
		case C64_H_UMINP: {
			unsigned pairs = lanes / 2;
			c64_vector128 src = i < pairs ? n : m;
			a = c64_neon_lane(src, (i % pairs) * 2, size);
			b = c64_neon_lane(src, (i % pairs) * 2 + 1, size);
			if (h->id == C64_H_ADDP)
				value = a + b;
			else if (h->id == C64_H_UMAXP)
				value = (lane_unsign ? (a > b) : ((a ^ lane_sign) > (b ^ lane_sign))) ? a : b;
			else
				value = (lane_unsign ? (a < b) : ((a ^ lane_sign) < (b ^ lane_sign))) ? a : b;
			break;
		}
		case C64_H_UZP1:
		case C64_H_UZP2: {
			unsigned index = 2 * i + (unsigned)(h->id == C64_H_UZP2);
			value = c64_neon_lane(index < lanes ? n : m, index % lanes, size);
			break;
		}
		case C64_H_ZIP1:
		case C64_H_ZIP2: {
			unsigned index = (h->id == C64_H_ZIP2 ? lanes / 2 : 0) + i / 2;
			value = c64_neon_lane((i & 1u) ? m : n, index, size);
			break;
		}
		case C64_H_TRN1:
		case C64_H_TRN2: {
			unsigned index = (i & ~1u) | (unsigned)(h->id == C64_H_TRN2);
			value = c64_neon_lane((i & 1u) ? m : n, index, size);
			break;
		}
		case C64_H_REV64:
		case C64_H_REV32:
		case C64_H_REV16: {
			unsigned box = h->id == C64_H_REV64 ? 8u : h->id == C64_H_REV32 ? 4u : 2u;
			unsigned per = box / size;
			unsigned index = (i & ~(per - 1u)) | (per - 1u - (i & (per - 1u)));
			value = c64_neon_lane(n, index, size);
			break;
		}
		case C64_H_EXT: {
			unsigned index = i + ((h->word >> 11) & 15);
			value = c64_neon_lane(index < h->length ? n : m, index % h->length, 1);
			break;
		}
		case C64_H_UQADD_SUB: {
			bool subtract = (h->word & (1u << 13)) != 0;
			if (lane_unsign) {
				uint64_t max = c64_low_mask(size * 8);
				if (subtract ? a < b : b > max - a) {
					c->fpsr |= 1u << 27;
					value = subtract ? 0 : max;
				} else
					value = subtract ? a - b : a + b;
			} else {
				int64_t sa = (int64_t)c64_sign_extend(a, size * 8);
				int64_t sb = (int64_t)c64_sign_extend(b, size * 8);
				int64_t r = 0;
				bool over = subtract ? __builtin_sub_overflow(sa, sb, &r) : __builtin_add_overflow(sa, sb, &r);
				if (size == 8) {
					if (over) {
						c->fpsr |= 1u << 27;
						value = sa < 0 ? (uint64_t)INT64_MIN : (uint64_t)INT64_MAX;
					} else
						value = (uint64_t)r;
				} else {
					int64_t smin = -(INT64_C(1) << (size * 8 - 1));
					int64_t smax = (INT64_C(1) << (size * 8 - 1)) - 1;
					if (r < smin) {
						c->fpsr |= 1u << 27;
						value = (uint64_t)smin;
					} else if (r > smax) {
						c->fpsr |= 1u << 27;
						value = (uint64_t)smax;
					} else
						value = (uint64_t)r;
				}
			}
			break;
		}
		case C64_H_VFP_MINMAX:
			value = c64_fp_arithmetic(c, h->word & (1u << 23) ? C64_H_FMIN : C64_H_FMAX, size, a, b, 0);
			break;
		case C64_H_VFP_MINMAXNM:
			value = c64_fp_arithmetic(c, h->word & (1u << 23) ? C64_H_FMINNM : C64_H_FMAXNM, size, a, b, 0);
			break;
		case C64_H_VFCMEQ_ZERO:
			if (lane_unsign) {
				uint32_t flags = c64_fp_compare(c, size, a, 0, true);
				value = (flags == 0x80000000u || flags == 0x60000000u) ? UINT64_MAX : 0;
				break;
			}
			b = 0;
			[[fallthrough]];
		case C64_H_VFCMEQ:
			value = c64_fp_compare(c, size, a, b, false) == 0x60000000u ? UINT64_MAX : 0;
			break;
		case C64_H_VFCMP_ZERO:
		case C64_H_VFCMP_REG: {
			bool zero = h->id == C64_H_VFCMP_ZERO;
			bool abs_cmp = !zero && (h->word & (1u << 11));
			uint64_t lhs = abs_cmp ? (a & ~lane_sign) : a;
			uint64_t rhs = zero ? 0 : (abs_cmp ? (b & ~lane_sign) : b);
			uint32_t flags = c64_fp_compare(c, size, lhs, rhs, true);
			bool less = zero && (h->word & (1u << 13));
			bool equal = zero ? lane_unsign : !(h->word & (1u << 23));
			value = flags == (less ? 0x80000000u : 0x20000000u) || (equal && flags == 0x60000000u)
						? UINT64_MAX : 0;
			break;
		}
		case C64_H_VFP_SIGN: {
			uint64_t sign = UINT64_C(1) << (size * 8 - 1);
			value = h->word & (1u << 29) ? a ^ sign : a & ~sign;
			break;
		}
		case C64_H_VFRINT3264: {
			c64_helper_id op = (h->word & (1u << 12))
									? (lane_unsign ? C64_H_FRINT64X : C64_H_FRINT64Z)
									: (lane_unsign ? C64_H_FRINT32X : C64_H_FRINT32Z);
			value = c64_fp_round(c, op, size, a);
			break;
		}
		case C64_H_FMULX:
		case C64_H_FMULX_ELEM: {
			uint64_t rhs = h->id == C64_H_FMULX_ELEM ? c64_neon_lane(m, h->lane_index, size) : b;
			value = c64_fp_mulx(c, size, a, rhs);
			break;
		}
		case C64_H_VFRINTM: {
			if (lane_unsign) {
				c64_helper_id op = (h->word & (1u << 23))   ? C64_H_FRINTI
									: (h->word & (1u << 12)) ? C64_H_FRINTX
															: C64_H_FRINTA;
				value = c64_fp_round(c, op, size, a);
			} else {
				static const c64_helper_id modes[] = {C64_H_FRINTN, C64_H_FRINTM, C64_H_FRINTP, C64_H_FRINTZ};
				unsigned mode = ((h->word >> 22) & 2) | ((h->word >> 12) & 1);
				value = c64_fp_round(c, modes[mode], size, a);
			}
			break;
		}
		case C64_H_VFDIV:
			value = lane_unsign ? c64_fp_arithmetic(c, C64_H_FDIV, size, a, b, acc)
								: c64_fp_recip_step(c, size, a, b, (h->word & (1u << 23)) != 0);
			break;
		case C64_H_VFIX_FCVT:
			value = c64_fp_lane_convert(c, h, a, (h->word & (1u << 12)) != 0, (h->word & (1u << 29)) != 0);
			break;
		case C64_H_VSCVTF:
			value = (h->word & (1u << 23)) ? c64_fp_recip(c, size, a, false)
											: c64_fp_lane_convert(c, h, a, false, false);
			break;
		case C64_H_VUCVTF:
			if (h->word & (1u << 23))
				value = (h->word & (1u << 13)) ? c64_fp_arithmetic(c, C64_H_FSQRT, size, a, 0, 0)
												: c64_fp_recip(c, size, a, true);
			else
				value = c64_fp_lane_convert(c, h, a, false, true);
			break;
		case C64_H_SUQADD: {
			unsigned bits = size * 8u;
			if (lane_unsign) {
				int64_t sn = (int64_t)c64_sign_extend(a, bits);
				uint64_t umax = c64_low_mask(bits);
				if (sn >= 0) {
					uint64_t add = (uint64_t)sn;
					if (add > umax - acc) {
						c->fpsr |= 1u << 27;
						value = umax;
					} else
						value = acc + add;
				} else {
					uint64_t sub = -(uint64_t)sn;
					if (sub > acc) {
						c->fpsr |= 1u << 27;
						value = 0;
					} else
						value = acc - sub;
				}
			} else {
				int64_t sd = (int64_t)c64_sign_extend(acc, bits);
				uint64_t smax = lane_sign - 1;
				uint64_t room = smax - (uint64_t)sd;
				if (a > room) {
					c->fpsr |= 1u << 27;
					value = smax;
				} else
					value = (uint64_t)sd + a;
			}
			break;
		}
		case C64_H_SQABS_NEG: {
			if (a == lane_sign) {
				c->fpsr |= 1u << 27;
				value = lane_sign - 1;
			} else if (lane_unsign || (a & lane_sign)) {
				value = -a;
			} else {
				value = a;
			}
			break;
		}
		case C64_H_VFCVTA:
			value = c64_fp_lane_convert(c, h, a, true, lane_unsign);
			break;
		case C64_H_VFCVTZS:
		case C64_H_VFCVTZU:
			value = c64_fp_lane_convert(c, h, a, true, h->id == C64_H_VFCVTZU);
			break;
		case C64_H_VFMUL_ELEM:
		case C64_H_VFMLA_ELEM:
		case C64_H_VFMLS_ELEM: {
			uint64_t elem = c64_neon_lane(m, h->lane_index, size);
			c64_helper_id op = h->id == C64_H_VFMUL_ELEM ? C64_H_FMUL
							: h->id == C64_H_VFMLA_ELEM ? C64_H_FMADD : C64_H_FMSUB;
			value = c64_fp_arithmetic(c, op, size, a, elem, acc);
			break;
		}
		case C64_H_VFADD:
		case C64_H_VFSUB:
		case C64_H_VFMUL:
		case C64_H_VFMLA:
		case C64_H_VFMLS: {
			const c64_helper_id scalar[] = {C64_H_FADD, C64_H_FSUB, C64_H_FMUL, C64_H_FMADD,
											C64_H_FMSUB};
			value = (h->id == C64_H_VFSUB && lane_unsign)
						? (c64_fp_arithmetic(c, C64_H_FSUB, size, a, b, 0) & ~lane_sign)
						: c64_fp_arithmetic(c, scalar[h->id - C64_H_VFADD], size, a, b, acc);
			break;
		}
		case C64_H_DOT:
		case C64_H_DOT_ELEM: {
			uint64_t src_b = h->id == C64_H_DOT_ELEM ? c64_neon_lane(m, h->lane_index, 4) : b;
			uint32_t sum = (uint32_t)acc;
			for (unsigned k = 0; k < 4; ++k) {
				uint8_t ba = (uint8_t)((a >> (8u * k)) & 0xffu);
				uint8_t bb = (uint8_t)((src_b >> (8u * k)) & 0xffu);
				if (lane_unsign)
					sum += (uint32_t)ba * (uint32_t)bb;
				else
					sum += (uint32_t)((int32_t)(int8_t)ba * (int32_t)(int8_t)bb);
			}
			value = sum;
			break;
		}
		case C64_H_USDOT:
		case C64_H_USDOT_ELEM: {
			bool elem = h->id == C64_H_USDOT_ELEM;
			bool a_uns = !elem || ((h->word & (1u << 23)) != 0);
			uint64_t src_b = elem ? c64_neon_lane(m, h->lane_index, 4) : b;
			uint32_t sum = (uint32_t)acc;
			for (unsigned k = 0; k < 4; ++k) {
				uint8_t ba = (uint8_t)((a >> (8u * k)) & 0xffu);
				uint8_t bb = (uint8_t)((src_b >> (8u * k)) & 0xffu);
				int32_t va = a_uns ? (int32_t)ba : (int32_t)(int8_t)ba;
				int32_t vb = a_uns ? (int32_t)(int8_t)bb : (int32_t)bb;
				sum += (uint32_t)(va * vb);
			}
			value = sum;
			break;
		}
		case C64_H_BFDOT:
		case C64_H_BFDOT_ELEM: {
			uint64_t src_b = h->id == C64_H_BFDOT_ELEM ? c64_neon_lane(m, h->lane_index, 4) : b;
			uint16_t ba[2] = {(uint16_t)(a & 0xffffu), (uint16_t)((a >> 16) & 0xffffu)};
			uint16_t bb[2] = {(uint16_t)(src_b & 0xffffu), (uint16_t)((src_b >> 16) & 0xffffu)};
			value = c64_bf16_dot((uint32_t)acc, ba, bb, 2u);
			break;
		}
		case C64_H_SQRDMLAH:
		case C64_H_SQRDMLAH_ELEM: {
			unsigned bits = size * 8u;
			bool sub = h->id == C64_H_SQRDMLAH_ELEM ? ((h->word & (1u << 13)) != 0)
													: ((h->word & (1u << 11)) != 0);
			uint64_t rhs = h->id == C64_H_SQRDMLAH_ELEM ? c64_neon_lane(m, h->lane_index, size) : b;
			int64_t sa = (int64_t)c64_sign_extend(a, bits);
			int64_t sb = (int64_t)c64_sign_extend(rhs, bits);
			int64_t sd = (int64_t)c64_sign_extend(acc, bits);
			int64_t q = sub ? -(sa * sb) : (sa * sb);
			int64_t t = q + (INT64_C(1) << (bits - 2u));
			int64_t addend = t >= 0 ? (int64_t)((uint64_t)t >> (bits - 1u))
									: (int64_t)~((~(uint64_t)t) >> (bits - 1u));
			int64_t total = sd + addend;
			int64_t smin = -(INT64_C(1) << (bits - 1u));
			int64_t smax = (INT64_C(1) << (bits - 1u)) - 1;
			if (total > smax) {
				c->fpsr |= 1u << 27;
				value = (uint64_t)smax;
			} else if (total < smin) {
				c->fpsr |= 1u << 27;
				value = (uint64_t)smin;
			} else {
				value = (uint64_t)total;
			}
			break;
		}
		default: value = c64_neon_integer_lane(h, a, b, acc); break;
		}
		c64_neon_put_lane(&result, i, size, value);
	}
	if (h->id == C64_H_ADDV || h->id == C64_H_UMINV || h->id == C64_H_UMAXV)
		c64_neon_put_lane(&result, 0, size, reduced);
	else if (h->id == C64_H_UADDLV)
		c64_neon_put_lane(&result, 0, size * 2, reduced);
	c->v[h->rd] = result;
	return C64_EXIT_BLOCK;
}
