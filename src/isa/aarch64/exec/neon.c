#include "isa/aarch64/exec/neon_internal.h"
#include "core/base/endian.h"
#include <math.h>
#include <string.h>

static void pack_vector(uint8_t *dst, c64_vector128 v, unsigned size) {
	uint8_t bytes[16];
	c64_store_le64(bytes, v.lo);
	c64_store_le64(bytes + 8, v.hi);
	memcpy(dst, bytes, size);
}
static c64_vector128 unpack_vector(const uint8_t *src, unsigned size) {
	uint8_t bytes[16] = {0};
	memcpy(bytes, src, size);
	return (c64_vector128){c64_load_le64(bytes), c64_load_le64(bytes + 8)};
}

/* LD2..LD4 / ST2..ST4 interleave count registers in memory, one element per lane. */
static void transpose_n(const c64_helper *h, uint8_t bytes[64]) {
	unsigned element = 1u << ((h->word >> 10) & 3u);
	unsigned regs = h->count;
	uint8_t tmp[64];
	for (unsigned reg = 0; reg < regs; ++reg) {
		for (unsigned pos = 0; pos < h->size; pos += element) {
			unsigned flat = reg * h->size + pos, interleaved = regs * pos + reg * element;
			if (h->load)
				memcpy(tmp + flat, bytes + interleaved, element);
			else
				memcpy(tmp + interleaved, bytes + flat, element);
		}
	}
	memcpy(bytes, tmp, regs * h->size);
}

/* SIMD pairs and structures perform one checked byte transfer. Both source
	registers and the old base remain observable if any byte faults. */
static c64_exit_kind transfer(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	uint64_t *base = c64_base_reg(c, h->rn);
	uint64_t delta = h->register_post ? c64_gpr(c, h->rm) : h->offset;
	if (h->address_mode == C64_ADDR_REGISTER) {
		uint64_t index = c64_gpr(c, h->rm);
		unsigned extend = (h->word >> 13) & 7;
		if (extend == C64_UXTW)
			index = (uint32_t)index;
		if (extend == C64_SXTW)
			index = c64_sign_extend(index, 32);
		delta = index << h->shift;
	}
	uint64_t addr = h->address_mode == C64_ADDR_POST ? *base : *base + delta;
	unsigned total = (unsigned)h->size * h->count;
	uint8_t bytes[64];
	if (h->load) {
		if (c64_vm_read(e->vm, addr, bytes, total, fault) != C64_OK)
			return C64_EXIT_FAULT;
		if (h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4)
			transpose_n(h, bytes);
		if (h->id == C64_H_LD1R) {
			for (unsigned r = 0; r < h->count; ++r) {
				c64_vector128 v = {0};
				uint64_t value = unpack_vector(bytes + r * h->size, h->size).lo;
				for (unsigned i = 0; i < h->length / h->size; ++i)
					c64_neon_put_lane(&v, i, h->size, value);
				c->v[c64_transfer_register(h, r)] = v;
			}
		} else if (h->lane) {
			for (unsigned i = 0; i < h->count; ++i)
				c64_neon_put_lane(&c->v[c64_transfer_register(h, i)], h->lane_index, h->size,
						unpack_vector(bytes + i * h->size, h->size).lo);
		} else {
			for (unsigned i = 0; i < h->count; ++i)
				c->v[c64_transfer_register(h, i)] = unpack_vector(bytes + i * h->size, h->size);
		}
	} else {
		if (h->lane) {
			for (unsigned i = 0; i < h->count; ++i) {
				uint64_t element = c64_neon_lane(c->v[c64_transfer_register(h, i)], h->lane_index, h->size);
				pack_vector(bytes + i * h->size, (c64_vector128){.lo = element}, h->size);
			}
		} else {
			for (unsigned i = 0; i < h->count; ++i)
				pack_vector(bytes + i * h->size, c->v[c64_transfer_register(h, i)], h->size);
		}
		if (h->id == C64_H_LDST2 || h->id == C64_H_LDST3 || h->id == C64_H_LDST4)
			transpose_n(h, bytes);
		c64_status status = c64_vm_write(e->vm, addr, bytes, total, fault);
		if (status != C64_OK)
			return c64_memory_exit(status);
	}
	if (h->address_mode == C64_ADDR_POST || h->address_mode == C64_ADDR_PRE)
		*base += delta;
	return C64_EXIT_BLOCK;
}

static bool neon_exec_fp16(c64_guest_context *c, const c64_helper *h, c64_vector128 n,
							c64_vector128 m, c64_vector128 d, c64_exit_kind *out) {
	c64_vector128 result = {0, 0};
	uint32_t w = h->word;
	if (h->id == C64_H_VFIMM_H) {
		unsigned imm = (((w >> 16) & 7u) << 5) | ((w >> 5) & 31u);
		unsigned exp = (imm & 64u) ? 12u : 16u;
		uint64_t val = ((imm & 128u) ? 0x8000u : 0u) |
						((uint64_t)(exp + ((imm >> 4) & 3u)) << 10) | ((uint64_t)(imm & 15u) << 6);
		for (unsigned i = 0; i < h->length / 2u; ++i)
			c64_neon_put_lane(&result, i, 2, val);
		c->v[h->rd] = result;
		*out = C64_EXIT_BLOCK;
		return true;
	}
	if (h->id == C64_H_VFP16_MISC) {
		unsigned u = (w >> 29) & 1u, a = (w >> 23) & 1u, op5 = (w >> 12) & 31u;
		unsigned lanes = h->length / 2u;
		for (unsigned i = 0; i < lanes; ++i) {
			uint64_t x = c64_neon_lane(n, i, 2), v = 0;
			switch (op5) {
			case 12u: {
				uint32_t fl = c64_fp_compare(c, 2, x, 0, true);
				v = (fl == 0x20000000u || (u && fl == 0x60000000u)) ? 0xffffu : 0u;
				break;
			}
			case 13u: {
				uint32_t fl = c64_fp_compare(c, 2, x, 0, u != 0);
				v = (fl == 0x60000000u || (u && fl == 0x80000000u)) ? 0xffffu : 0u;
				break;
			}
			case 14u:
				v = c64_fp_compare(c, 2, x, 0, true) == 0x80000000u ? 0xffffu : 0u;
				break;
			case 15u:
				v = u ? (x ^ 0x8000u) : (x & 0x7fffu);
				break;
			case 24u:
				v = c64_fp_round(c, u ? C64_H_FRINTA : (a ? C64_H_FRINTP : C64_H_FRINTN), 2, x);
				break;
			case 25u:
				v = c64_fp_round(
					c, u ? (a ? C64_H_FRINTI : C64_H_FRINTX) : (a ? C64_H_FRINTZ : C64_H_FRINTM),
					2, x);
				break;
			case 26u:
				v = c64_fp_int_convert_mode(c, 2, 2, a ? 1u : 0u, true, u != 0, x);
				break;
			case 27u:
				v = c64_fp_int_convert_mode(c, 2, 2, a ? 3u : 2u, true, u != 0, x);
				break;
			case 28u:
				v = c64_fp_int_convert_mode(c, 2, 2, 4u, true, u != 0, x);
				break;
			case 29u:
				v = a ? c64_fp_recip(c, 2, x, u != 0)
					: c64_fp_int_convert_mode(c, 2, 2, 0u, false, u != 0, x);
				break;
			case 31u:
				v = u ? c64_fp_arithmetic(c, C64_H_FSQRT, 2, x, 0, 0) : c64_fp_recipx(c, 2, x);
				break;
			default:
				break;
			}
			c64_neon_put_lane(&result, i, 2, v);
		}
		c->v[h->rd] = result;
		*out = C64_EXIT_BLOCK;
		return true;
	}
	if (h->id == C64_H_VFP16_SAME) {
		unsigned key = (((w >> 29) & 1u) << 4) | (((w >> 23) & 1u) << 3) | ((w >> 11) & 7u);
		unsigned lanes = h->length / 2u;
		bool pair = key == 16u || key == 18u || key == 22u || key == 24u || key == 30u;
		unsigned half = lanes / 2u;
		for (unsigned i = 0; i < lanes; ++i) {
			uint64_t a, b, acc = c64_neon_lane(d, i, 2), v = 0;
			if (pair) {
				c64_vector128 src = i < half ? n : m;
				unsigned pi = i < half ? i : i - half;
				a = c64_neon_lane(src, 2u * pi, 2);
				b = c64_neon_lane(src, 2u * pi + 1u, 2);
			} else {
				a = c64_neon_lane(n, i, 2);
				b = c64_neon_lane(m, i, 2);
			}
			switch (key) {
			case 0u:
			case 16u: v = c64_fp_arithmetic(c, C64_H_FMAXNM, 2, a, b, 0); break;
			case 1u: v = c64_fp_arithmetic(c, C64_H_FMADD, 2, a, b, acc); break;
			case 2u:
			case 18u: v = c64_fp_arithmetic(c, C64_H_FADD, 2, a, b, 0); break;
			case 3u: v = c64_fp_mulx(c, 2, a, b); break;
			case 4u: v = c64_fp_compare(c, 2, a, b, false) == 0x60000000u ? 0xffffu : 0u; break;
			case 6u:
			case 22u: v = c64_fp_arithmetic(c, C64_H_FMAX, 2, a, b, 0); break;
			case 7u: v = c64_fp_recip_step(c, 2, a, b, false); break;
			case 8u:
			case 24u: v = c64_fp_arithmetic(c, C64_H_FMINNM, 2, a, b, 0); break;
			case 9u: v = c64_fp_arithmetic(c, C64_H_FMSUB, 2, a, b, acc); break;
			case 10u: v = c64_fp_arithmetic(c, C64_H_FSUB, 2, a, b, 0); break;
			case 14u:
			case 30u: v = c64_fp_arithmetic(c, C64_H_FMIN, 2, a, b, 0); break;
			case 15u: v = c64_fp_recip_step(c, 2, a, b, true); break;
			case 19u: v = c64_fp_arithmetic(c, C64_H_FMUL, 2, a, b, 0); break;
			case 20u:
			case 21u: {
				uint64_t la = key == 21u ? (a & 0x7fffu) : a;
				uint64_t lb = key == 21u ? (b & 0x7fffu) : b;
				uint32_t fl = c64_fp_compare(c, 2, la, lb, true);
				v = (fl == 0x20000000u || fl == 0x60000000u) ? 0xffffu : 0u;
				break;
			}
			case 23u: v = c64_fp_arithmetic(c, C64_H_FDIV, 2, a, b, 0); break;
			case 26u: v = c64_fp_arithmetic(c, C64_H_FSUB, 2, a, b, 0) & 0x7fffu; break;
			case 28u:
			case 29u: {
				uint64_t la = key == 29u ? (a & 0x7fffu) : a;
				uint64_t lb = key == 29u ? (b & 0x7fffu) : b;
				v = c64_fp_compare(c, 2, la, lb, true) == 0x20000000u ? 0xffffu : 0u;
				break;
			}
			default:
				break;
			}
			c64_neon_put_lane(&result, i, 2, v);
		}
		c->v[h->rd] = result;
		*out = C64_EXIT_BLOCK;
		return true;
	}
	if (h->id == C64_H_VFP16_ELEM) {
		unsigned u = (w >> 29) & 1u, op4 = (w >> 12) & 15u;
		uint64_t elem = c64_neon_lane(m, h->lane_index, 2);
		unsigned lanes = h->length / 2u;
		for (unsigned i = 0; i < lanes; ++i) {
			uint64_t a = c64_neon_lane(n, i, 2), acc = c64_neon_lane(d, i, 2), v;
			if (u)
				v = c64_fp_mulx(c, 2, a, elem);
			else if (op4 == 1u)
				v = c64_fp_arithmetic(c, C64_H_FMADD, 2, a, elem, acc);
			else if (op4 == 5u)
				v = c64_fp_arithmetic(c, C64_H_FMSUB, 2, a, elem, acc);
			else
				v = c64_fp_arithmetic(c, C64_H_FMUL, 2, a, elem, 0);
			c64_neon_put_lane(&result, i, 2, v);
		}
		c->v[h->rd] = result;
		*out = C64_EXIT_BLOCK;
		return true;
	}
	if (h->id == C64_H_VFP16_ACROSS) {
		unsigned op2 = (w >> 12) & 3u, a = (w >> 23) & 1u;
		c64_helper_id fop = op2 == 1u ? C64_H_FADD
							: op2 == 0u ? (a ? C64_H_FMINNM : C64_H_FMAXNM)
										: (a ? C64_H_FMIN : C64_H_FMAX);
		if (w & (1u << 28)) {
			uint64_t v = c64_fp_arithmetic(c, fop, 2, c64_neon_lane(n, 0, 2), c64_neon_lane(n, 1, 2), 0);
			c->v[h->rd] = (c64_vector128){.lo = v};
		} else {
			unsigned cnt = h->length / 2u;
			uint64_t vals[8];
			for (unsigned i = 0; i < cnt; ++i)
				vals[i] = c64_neon_lane(n, i, 2);
			while (cnt > 1u) {
				cnt /= 2u;
				for (unsigned i = 0; i < cnt; ++i)
					vals[i] = c64_fp_arithmetic(c, fop, 2, vals[2u * i], vals[2u * i + 1u], 0);
			}
			c->v[h->rd] = (c64_vector128){.lo = vals[0]};
		}
		*out = C64_EXIT_BLOCK;
		return true;
	}
	return false;
}

static bool neon_scalar_complex(c64_guest_context *c, const c64_helper *h,
								c64_vector128 n, c64_vector128 m, c64_vector128 d,
								c64_exit_kind *out) {
	if (neon_exec_fp16(c, h, n, m, d, out))
		return true;
	c64_vector128 result = {0, 0};
	(void)d; (void)result;
	if (h->id == C64_H_INS_ELEMENT || h->id == C64_H_INS_GPR) {
		uint64_t value = h->id == C64_H_INS_GPR ? c64_gpr(c, h->rn) : c64_neon_lane(n, h->second, h->size);
		c64_neon_put_lane(&c->v[h->rd], h->lane_index, h->size, value);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_UMOV) {
		uint64_t value = c64_neon_lane(n, h->lane_index, h->size);
		if (!(h->word & (1u << 12))) {
			value = c64_sign_extend(value, h->size * 8u);
			if (h->length == 8)
				value = (uint32_t)value;
		}
		c64_set_gpr(c, h->rd, value);
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_FADDP_SCALAR) {
		unsigned opbits = (h->word >> 12) & 3u;
		bool is_min = (h->word & (1u << 23)) != 0;
		c64_helper_id op = opbits == 1u ? C64_H_FADD
						: opbits == 0u ? (is_min ? C64_H_FMINNM : C64_H_FMAXNM)
										: (is_min ? C64_H_FMIN : C64_H_FMAX);
		uint64_t r0 = c64_fp_arithmetic(c, op, h->size, c64_neon_lane(n, 0, h->size), c64_neon_lane(n, 1, h->size), 0);
		if (!(h->word & (1u << 28))) {
			uint64_t r1 = c64_fp_arithmetic(c, op, h->size, c64_neon_lane(n, 2, h->size), c64_neon_lane(n, 3, h->size), 0);
			r0 = c64_fp_arithmetic(c, op, h->size, r0, r1, 0);
		}
		c->v[h->rd] = (c64_vector128){.lo = r0};
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((h->id == C64_H_VFADD || h->id == C64_H_VFP_MINMAX || h->id == C64_H_VFP_MINMAXNM) &&
		(h->word & (1u << 29))) {
		c64_helper_id op = h->id == C64_H_VFADD ? C64_H_FADD
						: h->id == C64_H_VFP_MINMAX
							? (h->word & (1u << 23) ? C64_H_FMIN : C64_H_FMAX)
							: (h->word & (1u << 23) ? C64_H_FMINNM : C64_H_FMAXNM);
		unsigned half = h->length / (2u * h->size);
		for (unsigned i = 0; i < half; ++i) {
			c64_neon_put_lane(&result, i, h->size,
					c64_fp_arithmetic(c, op, h->size,
										c64_neon_lane(n, 2u * i, h->size), c64_neon_lane(n, 2u * i + 1u, h->size), 0));
			c64_neon_put_lane(&result, half + i, h->size,
					c64_fp_arithmetic(c, op, h->size,
										c64_neon_lane(m, 2u * i, h->size), c64_neon_lane(m, 2u * i + 1u, h->size), 0));
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_ADDP_SCALAR) {
		c->v[h->rd] = (c64_vector128){.lo = n.lo + n.hi};
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_MOVI_D) {
		uint32_t imm = c64_modified_immediate(h->word, 1);
		uint64_t mask = 0;
		for (unsigned i = 0; i < 8; ++i)
			if (imm & (1u << i))
				mask |= UINT64_C(255) << (8 * i);
		c->v[h->rd] = (c64_vector128){mask, h->length == 16 ? mask : 0};
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_DUP_SCALAR) {
		c->v[h->rd] = (c64_vector128){.lo = c64_neon_lane(n, h->lane_index, h->size)};
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_TBL || h->id == C64_H_TBX) {
		unsigned nregs = h->second;
		for (unsigned i = 0; i < h->length; ++i) {
			uint64_t idx = c64_neon_lane(m, i, 1);
			uint64_t val = idx < 16u * nregs
								? c64_neon_lane(c->v[(h->rn + (unsigned)(idx / 16u)) & 31u], (unsigned)(idx & 15u), 1)
								: (h->id == C64_H_TBX ? c64_neon_lane(d, i, 1) : 0);
			c64_neon_put_lane(&result, i, 1, val);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_VFP_PRECISION) {
		bool widen = (h->word & (1u << 12)) != 0, upper = h->length == 16;
		bool dbl = (h->word & (1u << 22)) != 0;
		unsigned src = widen ? (dbl ? 4u : 2u) : (dbl ? 8u : 4u);
		unsigned dest = widen ? (dbl ? 8u : 4u) : (dbl ? 4u : 2u);
		unsigned count = dbl ? 2u : 4u;
		if (!widen && upper)
			result.lo = d.lo;
		for (unsigned i = 0; i < count; ++i) {
			uint64_t value = c64_neon_lane(n, i + (widen && upper ? count : 0u), src);
			c64_neon_put_lane(&result, i + (!widen && upper ? count : 0u), dest, c64_fp_precision(c, src, dest, value));
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_BFCVTN) {
		bool upper = h->length == 16;
		if (upper)
			result.lo = d.lo;
		for (unsigned i = 0; i < 4; ++i)
			c64_neon_put_lane(&result, upper ? 4u + i : i, 2, c64_bf16_convert(c, (uint32_t)c64_neon_lane(n, i, 4)));
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_BFMLAL || h->id == C64_H_BFMLAL_ELEM) {
		unsigned top = (h->word >> 30) & 1u;
		bool elem = h->id == C64_H_BFMLAL_ELEM;
		for (unsigned i = 0; i < 4; ++i) {
			uint16_t a = (uint16_t)c64_neon_lane(n, 2u * i + top, 2);
			uint16_t b = (uint16_t)c64_neon_lane(m, elem ? h->lane_index : (2u * i + top), 2);
			c64_neon_put_lane(&result, i, 4, c64_bf16_mla((uint32_t)c64_neon_lane(d, i, 4), a, b));
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_BFMMLA) {
		for (unsigned r = 0; r < 2; ++r) {
			for (unsigned k = 0; k < 2; ++k) {
				uint16_t na[4], mb[4];
				for (unsigned j = 0; j < 4; ++j) {
					na[j] = (uint16_t)c64_neon_lane(n, 4u * r + j, 2);
					mb[j] = (uint16_t)c64_neon_lane(m, 4u * k + j, 2);
				}
				c64_neon_put_lane(&result, 2u * r + k, 4,
						c64_bf16_dot((uint32_t)c64_neon_lane(d, 2u * r + k, 4), na, mb, 4u));
			}
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_MMLA) {
		bool a_uns = (h->word & (1u << 29)) != 0 || (h->word & (1u << 11)) != 0;
		bool b_uns = (h->word & (1u << 29)) != 0;
		for (unsigned r = 0; r < 2; ++r) {
			for (unsigned k = 0; k < 2; ++k) {
				uint32_t sum = (uint32_t)c64_neon_lane(d, 2u * r + k, 4);
				for (unsigned j = 0; j < 8; ++j) {
					uint8_t ba = (uint8_t)c64_neon_lane(n, 8u * r + j, 1);
					uint8_t bb = (uint8_t)c64_neon_lane(m, 8u * k + j, 1);
					int32_t va = a_uns ? (int32_t)ba : (int32_t)(int8_t)ba;
					int32_t vb = b_uns ? (int32_t)bb : (int32_t)(int8_t)bb;
					sum += (uint32_t)(va * vb);
				}
				c64_neon_put_lane(&result, 2u * r + k, 4, sum);
			}
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_FCADD || h->id == C64_H_FCMLA || h->id == C64_H_FCMLA_ELEM) {
		unsigned sz = h->size;
		uint64_t sign_bit = UINT64_C(1) << (sz * 8u - 1u);
		unsigned pairs = h->length / (2u * sz);
		for (unsigned i = 0; i < pairs; ++i) {
			uint64_t n_re = c64_neon_lane(n, 2u * i, sz), n_im = c64_neon_lane(n, 2u * i + 1u, sz);
			unsigned mi = h->id == C64_H_FCMLA_ELEM ? h->lane_index : i;
			uint64_t m_re = c64_neon_lane(m, 2u * mi, sz), m_im = c64_neon_lane(m, 2u * mi + 1u, sz);
			if (h->id == C64_H_FCADD) {
				bool rot270 = (h->word & (1u << 12)) != 0;
				uint64_t r_re = c64_fp_arithmetic(c, C64_H_FADD, sz, n_re,
													rot270 ? m_im : (m_im ^ sign_bit), 0);
				uint64_t r_im = c64_fp_arithmetic(c, C64_H_FADD, sz, n_im,
													rot270 ? (m_re ^ sign_bit) : m_re, 0);
				c64_neon_put_lane(&result, 2u * i, sz, r_re);
				c64_neon_put_lane(&result, 2u * i + 1u, sz, r_im);
			} else {
				unsigned rot = h->id == C64_H_FCMLA_ELEM ? ((h->word >> 13) & 3u)
														: ((h->word >> 11) & 3u);
				uint64_t e1 = (rot & 1u) ? n_im : n_re;
				uint64_t e3 = e1;
				uint64_t e2 = rot == 0 ? m_re
							: rot == 1 ? (m_im ^ sign_bit)
							: rot == 2 ? (m_re ^ sign_bit) : m_im;
				uint64_t e4 = rot == 0 ? m_im
							: rot == 1 ? m_re
							: rot == 2 ? (m_im ^ sign_bit) : (m_re ^ sign_bit);
				uint64_t d_re = c64_neon_lane(d, 2u * i, sz), d_im = c64_neon_lane(d, 2u * i + 1u, sz);
				c64_neon_put_lane(&result, 2u * i, sz,
						c64_fp_arithmetic(c, C64_H_FMADD, sz, e1, e2, d_re));
				c64_neon_put_lane(&result, 2u * i + 1u, sz,
						c64_fp_arithmetic(c, C64_H_FMADD, sz, e3, e4, d_im));
			}
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_FCVTXN) {
		bool scalar = (h->word & (1u << 28)) != 0;
		unsigned count = scalar ? 1u : 2u;
		unsigned start = (!scalar && h->length == 16) ? 2u : 0u;
		result.lo = start ? d.lo : 0;
		for (unsigned i = 0; i < count; ++i)
			c64_neon_put_lane(&result, start + i, 4, c64_fp_fcvtxn(c, c64_neon_lane(n, i, 8)));
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	return false;
}

static bool neon_narrow_widen(c64_guest_context *c, const c64_helper *h,
							c64_vector128 n, c64_vector128 m, c64_vector128 d,
							c64_exit_kind *out) {
	c64_vector128 result = {0, 0};
	(void)d; (void)result;
	if (h->id == C64_H_SQDMULL || h->id == C64_H_SQDMULL_ELEM) {
		bool scalar = (h->word & (1u << 28)) != 0;
		bool elem = h->id == C64_H_SQDMULL_ELEM;
		unsigned width = h->size, bits = width * 8u;
		unsigned count = scalar ? 1u : 8u / width;
		unsigned start = (!scalar && h->length == 16) ? count : 0u;
		unsigned op = elem ? ((h->word >> 14) & 3u) : ((h->word >> 13) & 3u);
		uint64_t eb = elem ? c64_neon_lane(m, h->lane_index, width) : 0;
		for (unsigned i = 0; i < count; ++i) {
			int64_t sa = (int64_t)c64_sign_extend(c64_neon_lane(n, start + i, width), bits);
			int64_t sb = (int64_t)c64_sign_extend(elem ? eb : c64_neon_lane(m, start + i, width), bits);
			int64_t p = sa * sb;
			int64_t prod;
			uint64_t value;
			if (width == 4) {
				if (p == (INT64_C(1) << 62)) {
					c->fpsr |= 1u << 27;
					prod = INT64_MAX;
				} else
					prod = p * 2;
				if (op == 2u) {
					value = (uint64_t)prod;
				} else {
					int64_t sd = (int64_t)c64_neon_lane(d, i, 8);
					int64_t res = 0;
					bool ov = op == 1u ? __builtin_sub_overflow(sd, prod, &res)
										: __builtin_add_overflow(sd, prod, &res);
					if (ov) {
						c->fpsr |= 1u << 27;
						value = (sd >= 0) ? (uint64_t)INT64_MAX : (uint64_t)INT64_MIN;
					} else
						value = (uint64_t)res;
				}
			} else {
				prod = p * 2;
				if (prod > INT32_MAX) {
					c->fpsr |= 1u << 27;
					prod = INT32_MAX;
				}
				int64_t total = prod;
				if (op != 2u) {
					int64_t sd = (int64_t)c64_sign_extend(c64_neon_lane(d, i, 4), 32);
					total = op == 1u ? sd - prod : sd + prod;
				}
				if (total < INT32_MIN) {
					c->fpsr |= 1u << 27;
					value = (uint64_t)(int64_t)INT32_MIN;
				} else if (total > INT32_MAX) {
					c->fpsr |= 1u << 27;
					value = (uint64_t)(int64_t)INT32_MAX;
				} else
					value = (uint64_t)total;
			}
			c64_neon_put_lane(&result, i, 2u * width, value);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_XTN || h->id == C64_H_ADDHN || h->id == C64_H_SHRN ||
		h->id == C64_H_QXTN || h->id == C64_H_QSHRN) {
		bool scalar = (h->word & (1u << 28)) != 0;
		unsigned size = h->size, bits = size * 8, count = scalar ? 1u : 8u / size;
		unsigned start = (!scalar && h->length == 16) ? count : 0u;
		result.lo = start ? d.lo : 0;
		for (unsigned i = 0; i < count; ++i) {
			uint64_t value = c64_neon_lane(n, i, 2 * size);
			if (h->id == C64_H_ADDHN) {
				uint64_t rhs = c64_neon_lane(m, i, 2 * size);
				value = (h->word & (1u << 13)) ? value - rhs : value + rhs;
				if (h->word & (1u << 29))
					value += UINT64_C(1) << (bits - 1);
				value >>= bits;
			} else if (h->id == C64_H_SHRN) {
				if (h->word & (1u << 11)) {
					uint64_t half = UINT64_C(1) << (h->shift - 1);
					bool carry = value > UINT64_MAX - half;
					value = ((value + half) >> h->shift) | (carry ? (UINT64_C(1) << (64 - h->shift)) : 0);
				} else
					value >>= h->shift;
			} else if (h->id == C64_H_QXTN) {
				bool unsign = (h->word & (1u << 29)) != 0;
				bool sqxtun = ((h->word >> 13) & 3u) == 1u;
				uint64_t umax = c64_low_mask(bits);
				if (sqxtun) {
					int64_t s = (int64_t)c64_sign_extend(value, 2 * bits);
					if (s < 0) {
						c->fpsr |= 1u << 27;
						value = 0;
					} else if ((uint64_t)s > umax) {
						c->fpsr |= 1u << 27;
						value = umax;
					} else
						value = (uint64_t)s;
				} else if (unsign) {
					if (value > umax) {
						c->fpsr |= 1u << 27;
						value = umax;
					}
				} else {
					int64_t s = (int64_t)c64_sign_extend(value, 2 * bits);
					int64_t smin = -(INT64_C(1) << (bits - 1));
					int64_t smax = (INT64_C(1) << (bits - 1)) - 1;
					if (s < smin) {
						c->fpsr |= 1u << 27;
						value = (uint64_t)smin;
					} else if (s > smax) {
						c->fpsr |= 1u << 27;
						value = (uint64_t)smax;
					} else
						value = (uint64_t)s;
				}
			} else if (h->id == C64_H_QSHRN) {
				bool round = (h->word & (1u << 11)) != 0;
				bool dst_unsign = (h->word & (1u << 29)) != 0;
				bool src_unsign = dst_unsign && ((h->word & (1u << 12)) != 0);
				unsigned sh = h->shift;
				if (src_unsign) {
					if (round) {
						uint64_t half = UINT64_C(1) << (sh - 1);
						bool carry = value > UINT64_MAX - half;
						value = ((value + half) >> sh) | (carry ? (UINT64_C(1) << (64u - sh)) : 0);
					} else
						value >>= sh;
					uint64_t umax = c64_low_mask(bits);
					if (value > umax) {
						c->fpsr |= 1u << 27;
						value = umax;
					}
				} else {
					int64_t s = (int64_t)c64_sign_extend(value, 2 * bits);
					int64_t q = s >= 0 ? (int64_t)((uint64_t)s >> sh)
										: (int64_t)(~((~(uint64_t)s) >> sh));
					if (round && (((uint64_t)s >> (sh - 1)) & 1u))
						q += 1;
					if (dst_unsign) {
						int64_t umax = (int64_t)c64_low_mask(bits);
						if (q < 0) {
							c->fpsr |= 1u << 27;
							value = 0;
						} else if (q > umax) {
							c->fpsr |= 1u << 27;
							value = (uint64_t)umax;
						} else
							value = (uint64_t)q;
					} else {
						int64_t smin = -(INT64_C(1) << (bits - 1));
						int64_t smax = (INT64_C(1) << (bits - 1)) - 1;
						if (q < smin) {
							c->fpsr |= 1u << 27;
							value = (uint64_t)smin;
						} else if (q > smax) {
							c->fpsr |= 1u << 27;
							value = (uint64_t)smax;
						} else
							value = (uint64_t)q;
					}
				}
			}
			c64_neon_put_lane(&result, start + i, size, value);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_UADDLP) {
		unsigned width = h->size;
		bool unsign = (h->word & (1u << 29)) != 0;
		for (unsigned i = 0; i < h->length / (2 * width); ++i) {
			uint64_t lo = c64_neon_lane(n, 2 * i, width), hi = c64_neon_lane(n, 2 * i + 1, width);
			uint64_t sum = unsign ? (lo + hi) : (c64_sign_extend(lo, width * 8) + c64_sign_extend(hi, width * 8));
			if (h->word & (1u << 14)) /* UADALP / SADALP */
				sum += c64_neon_lane(d, i, 2 * width);
			c64_neon_put_lane(&result, i, 2 * width, sum);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if (h->id == C64_H_PMULL_BYTE || h->id == C64_H_UADDW || h->id == C64_H_UMLAL ||
		h->id == C64_H_UADDL || h->id == C64_H_UABDL || h->id == C64_H_ABAL || h->id == C64_H_SSUBL ||
		h->id == C64_H_SMULL || h->id == C64_H_UMULL ||
		h->id == C64_H_SHLL || h->id == C64_H_USHLL || h->id == C64_H_SSHLL) {
		unsigned width = h->size, count = 8 / width, start = h->length == 16 ? count : 0;
		bool unsign = (h->word & (1u << 29)) != 0;
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = c64_neon_lane(n, start + i, width), b = c64_neon_lane(m, start + i, width);
			uint64_t value;
			if (h->id == C64_H_PMULL_BYTE) {
				value = 0;
				for (unsigned bit = 0; bit < 8; ++bit)
					if (b & (1u << bit))
						value ^= a << bit;
			} else if (h->id == C64_H_UADDW) {
				uint64_t rhs = unsign ? b : c64_sign_extend(b, width * 8);
				value = c64_neon_lane(n, i, width * 2) + ((h->word & (1u << 13)) ? -rhs : rhs);
			} else if (h->id == C64_H_UADDL)
				value = unsign ? (a + b) : (c64_sign_extend(a, width * 8) + c64_sign_extend(b, width * 8));
			else if (h->id == C64_H_SSUBL)
				value = unsign ? (a - b) : (c64_sign_extend(a, width * 8) - c64_sign_extend(b, width * 8));
			else if (h->id == C64_H_UABDL || h->id == C64_H_ABAL) {
				if (unsign)
					value = a >= b ? a - b : b - a;
				else {
					int64_t diff = (int64_t)c64_sign_extend(a, width * 8) - (int64_t)c64_sign_extend(b, width * 8);
					value = (uint64_t)(diff < 0 ? -diff : diff);
				}
				if (h->id == C64_H_ABAL)
					value += c64_neon_lane(d, i, width * 2);
			} else if (h->id == C64_H_UMLAL) {
				uint64_t prod = unsign
									? a * b
									: c64_sign_extend(a, width * 8) * c64_sign_extend(b, width * 8);
				value = c64_neon_lane(d, i, width * 2) + ((h->word & (1u << 13)) ? -prod : prod);
			} else if (h->id == C64_H_SMULL)
				value = c64_sign_extend(a, width * 8) * c64_sign_extend(b, width * 8);
			else if (h->id == C64_H_UMULL)
				value = a * b;
			else if (h->id == C64_H_SSHLL)
				value = c64_sign_extend(a, width * 8) << h->shift;
			else
				value = a << (h->id == C64_H_SHLL ? width * 8 : h->shift);
			c64_neon_put_lane(&result, i, width * 2, value);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	if ((h->id == C64_H_VMUL_ELEM || h->id == C64_H_MLA_ELEM) && (h->word & (1u << 13))) {
		unsigned width = h->size, count = 8 / width, start = h->length == 16 ? count : 0;
		bool unsign = (h->word & (1u << 29)) != 0;
		uint64_t elem = c64_neon_lane(m, h->lane_index, width);
		for (unsigned i = 0; i < count; ++i) {
			uint64_t a = c64_neon_lane(n, start + i, width);
			uint64_t value = unsign ? a * elem
									: c64_sign_extend(a, width * 8) * c64_sign_extend(elem, width * 8);
			if (h->id == C64_H_MLA_ELEM) {
				uint64_t acc = c64_neon_lane(d, i, width * 2);
				value = (h->word & (1u << 14)) ? acc - value : acc + value;
			}
			c64_neon_put_lane(&result, i, width * 2, value);
		}
		c->v[h->rd] = result;
		{ *out = C64_EXIT_BLOCK; return true; }
	}
	return false;
}

c64_exit_kind c64_neon(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	if (h->count)
		return transfer(e, h, fault);
	c64_guest_context *c = &e->context;
	c64_vector128 n = c->v[h->rn], m = c->v[h->rm], d = c->v[h->rd];
	c64_exit_kind out = C64_EXIT_BLOCK;
	if (neon_scalar_complex(c, h, n, m, d, &out))
		return out;
	if (neon_narrow_widen(c, h, n, m, d, &out))
		return out;
	return c64_neon_lane_loop(c, h, n, m, d);
}
