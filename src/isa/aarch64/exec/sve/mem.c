#include "isa/aarch64/exec/sve/internal.h"

static uint16_t sve_all_mask(unsigned esz) {
	return esz == 1u ? 0xffffu : esz == 2u ? 0x5555u : esz == 4u ? 0x1111u : 0x0101u;
}

static bool sve_read_fast(c64_vm *vm, uint64_t addr, uint8_t *dst, size_t len) {
	if (!vm || vm->remote || !vm->direct.mapping || !vm->direct.permissions)
		return false;
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (!c64_vm_gate_held && threaded)
		return false;
	uint64_t ua = c64_vm_untag(addr);
	uint64_t ap = c64_vm_aperture(vm);
	if (len > ap || ua > ap - len)
		return false;
	uint64_t first = ua >> 12, last = (ua + len - 1u) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg)
		if (!(__atomic_load_n(&vm->direct.permissions[pg], __ATOMIC_ACQUIRE) & C64_PERM_READ))
			return false;
	const uint8_t *src = (const uint8_t *)(vm->direct.bias + ua);
	if (threaded && (len == 1u || len == 2u || len == 4u || len == 8u) &&
		(((uintptr_t)src & (len - 1u)) == 0)) {
		if (len == 8u) {
			uint64_t v = __atomic_load_n((const uint64_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 8);
		} else if (len == 4u) {
			uint32_t v = __atomic_load_n((const uint32_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 4);
		} else if (len == 2u) {
			uint16_t v = __atomic_load_n((const uint16_t *)src, __ATOMIC_RELAXED);
			memcpy(dst, &v, 2);
		} else {
			dst[0] = __atomic_load_n(src, __ATOMIC_RELAXED);
		}
	} else {
		memcpy(dst, src, len);
	}
	return true;
}

static bool sve_write_fast(c64_vm *vm, uint64_t addr, const uint8_t *src, size_t len) {
	if (!vm || vm->remote || vm->has_aliased || !vm->direct.mapping || !vm->direct.permissions)
		return false;
	bool threaded = __atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE);
	if (!c64_vm_gate_held && threaded)
		return false;
	uint64_t ua = c64_vm_untag(addr);
	uint64_t ap = c64_vm_aperture(vm);
	if (len > ap || ua > ap - len)
		return false;
	uint64_t first = ua >> 12, last = (ua + len - 1u) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg)
		if ((__atomic_load_n(&vm->direct.permissions[pg], __ATOMIC_ACQUIRE) &
			(C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE)
			return false;
	if (__atomic_load_n(&vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX)
		return false;
	uint64_t mut = __atomic_add_fetch(&vm->mutation, 1u, __ATOMIC_RELAXED);
	uint8_t *dst = (uint8_t *)(vm->direct.bias + ua);
	if (threaded && (len == 1u || len == 2u || len == 4u || len == 8u) &&
		(((uintptr_t)dst & (len - 1u)) == 0)) {
		if (len == 8u) {
			uint64_t v;
			memcpy(&v, src, 8);
			__atomic_store_n((uint64_t *)dst, v, __ATOMIC_RELAXED);
		} else if (len == 4u) {
			uint32_t v;
			memcpy(&v, src, 4);
			__atomic_store_n((uint32_t *)dst, v, __ATOMIC_RELAXED);
		} else if (len == 2u) {
			uint16_t v;
			memcpy(&v, src, 2);
			__atomic_store_n((uint16_t *)dst, v, __ATOMIC_RELAXED);
		} else {
			__atomic_store_n(dst, src[0], __ATOMIC_RELAXED);
		}
	} else {
		memcpy(dst, src, len);
	}
	if (vm->direct.generations)
		for (uint64_t pg = first; pg <= last; ++pg)
			__atomic_store_n(&vm->direct.generations[pg], mut, __ATOMIC_RELEASE);
	return true;
}

static uint64_t sve_load_elem(const uint8_t *buf, unsigned msz, bool sign_ext) {
	if (msz > 8u)
		msz = 8u;
	uint64_t v = 0;
	for (unsigned b = 0; b < msz; ++b)
		v |= (uint64_t)buf[b] << (b * 8u);
	if (sign_ext)
		v = c64_sign_extend(v, msz * 8u);
	return v;
}

static void sve_store_elem(uint8_t *buf, uint64_t v, unsigned msz) {
	if (msz > 8u)
		msz = 8u;
	for (unsigned b = 0; b < msz; ++b)
		buf[b] = (uint8_t)((v >> (b * 8u)) & 0xffu);
}

c64_exit_kind c64_sve_dispatch_mem(c64_exec_state *e, c64_helper *h, uint32_t w,
										c64_fault *fault, bool *ok) {
	c64_guest_context *c = e ? &e->context : NULL;
	unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
	unsigned pg = (w >> 10) & 7u;
	unsigned top = w >> 29; /* 4=0x84, 5=0xa4, 6=0xc4, 7=0xe4 */

	/* 1. Unpredicated spill/fill: LDR Zt/Pt (0x85804000 / 0x85800000), STR Zt/Pt (0xe5804000 / 0xe5800000) */
	if ((w & 0xffc0a000u) == 0x85800000u || (w & 0xffc0a000u) == 0xe5800000u) {
		bool is_load = (top == 4u);
		bool is_z = (w & (1u << 14)) != 0;
		if (!is_z && ((w & (1u << 4)) != 0))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_gpr |= base_bit(rn);
			if (is_load) {
				h->effects.read_state |= C64_H_MEM;
				if (is_z)
					h->effects.write_vec |= vec_bit(rd);
			} else {
				h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
				if (is_z)
					h->effects.read_vec |= vec_bit(rd);
			}
			return C64_EXIT_BLOCK;
		}
		unsigned imm9_u = (((w >> 16) & 63u) << 3) | ((w >> 10) & 7u);
		int64_t imm9 = (int64_t)c64_sign_extend(imm9_u, 9u);
		uint64_t addr = *c64_base_reg(c, rn) + (uint64_t)(imm9 * (is_z ? 16 : 2));
		if (is_z) {
			uint8_t buf[16];
			if (is_load) {
				if (!sve_read_fast(e->vm, addr, buf, 16u) &&
					c64_vm_read(e->vm, addr, buf, 16u, fault) != C64_OK)
					return C64_EXIT_FAULT;
				c->v[rd] = (c64_vector128){c64_load_le64(buf), c64_load_le64(buf + 8)};
			} else {
				c64_store_le64(buf, c->v[rd].lo);
				c64_store_le64(buf + 8, c->v[rd].hi);
				if (!sve_write_fast(e->vm, addr, buf, 16u)) {
					c64_status st = c64_vm_write(e->vm, addr, buf, 16u, fault);
					if (st != C64_OK)
						return c64_memory_exit(st);
				}
			}
		} else {
			uint8_t buf[2];
			if (is_load) {
				if (!sve_read_fast(e->vm, addr, buf, 2u) &&
					c64_vm_read(e->vm, addr, buf, 2u, fault) != C64_OK)
					return C64_EXIT_FAULT;
				e->sve_p[rd & 15u] = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
			} else {
				uint16_t p = e->sve_p[rd & 15u];
				buf[0] = (uint8_t)(p & 0xffu);
				buf[1] = (uint8_t)(p >> 8);
				if (!sve_write_fast(e->vm, addr, buf, 2u)) {
					c64_status st = c64_vm_write(e->vm, addr, buf, 2u, fault);
					if (st != C64_OK)
						return c64_memory_exit(st);
				}
			}
		}
		return C64_EXIT_BLOCK;
	}

	/* 2. LD1R* (broadcast element load: 0x84408000) */
	if ((w & 0xfe408000u) == 0x84408000u) {
		unsigned a = (w >> 23) & 3u, b = (w >> 13) & 3u;
		bool sign_ext = b < a;
		unsigned msz = 1u << (sign_ext ? (3u - a) : a);
		unsigned esz = 1u << (sign_ext ? (3u - b) : b);
		uint64_t imm = (uint64_t)((w >> 16) & 63u) * msz;
		*ok = true;
		if (!e) {
			h->effects.read_gpr |= base_bit(rn);
			h->effects.read_state |= C64_H_MEM;
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		uint16_t p = e->sve_p[pg];
		unsigned count = 16u / esz;
		bool any = false;
		for (unsigned i = 0; i < count; ++i)
			if (p_active(p, i, esz))
				any = true;
		c64_vector128 res = {0};
		if (any) {
			uint8_t buf[8] = {0};
			uint64_t ea = *c64_base_reg(c, rn) + imm;
			if (!sve_read_fast(e->vm, ea, buf, msz) &&
				c64_vm_read(e->vm, ea, buf, msz, fault) != C64_OK)
				return C64_EXIT_FAULT;
			uint64_t v = sve_load_elem(buf, msz, sign_ext);
			for (unsigned i = 0; i < count; ++i)
				if (p_active(p, i, esz))
					z_put(&res, i, esz, v);
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 2b. SVE prefetch hints: PRFB/PRFH/PRFW/PRFD (scalar+imm, scalar+reg, vec+imm 32/64) */
	if ((w & 0xffc08010u) == 0x85c00000u ||
		((w & 0xfe60e010u) == 0x8400c000u && rm != 31u) ||
		(w & 0xfe60e010u) == 0x8400e000u ||
		(w & 0xfe60e010u) == 0xc400e000u) {
		*ok = true;
		return C64_EXIT_BLOCK;
	}

	/* 2c. SVE2 gather LDNT1* (vector+scalar unscaled: 32-bit 0x84008000, 64-bit 0xc4008000) */
	if ((w & 0xfe60c000u) == 0x84008000u || (w & 0xfe60a000u) == 0xc4008000u) {
		bool is_64 = (top == 6u);
		unsigned msz_bits = (w >> 23) & 3u;
		unsigned msz = 1u << msz_bits;
		unsigned esz = is_64 ? 8u : 4u;
		bool uns = is_64 ? ((w & (1u << 14)) != 0) : ((w & (1u << 13)) != 0);
		bool sign_ext = !uns;
		if (msz > esz || (msz == esz && sign_ext))
			return C64_EXIT_UNSUPPORTED;
		*ok = true;
		if (!e) {
			h->effects.read_vec |= vec_bit(rn);
			h->effects.read_gpr |= gpr_bit(rm);
			h->effects.read_state |= C64_H_MEM;
			h->effects.write_vec |= vec_bit(rd);
			return C64_EXIT_BLOCK;
		}
		unsigned count = 16u / esz;
		uint16_t p = e->sve_p[pg];
		uint64_t off = c64_gpr(c, rm);
		c64_vector128 res = {0};
		for (unsigned i = 0; i < count; ++i) {
			if (!p_active(p, i, esz))
				continue;
			uint64_t ea = z_lane(c->v[rn], i, esz) + off;
			uint8_t buf[8] = {0};
			if (c64_vm_read(e->vm, ea, buf, msz, fault) != C64_OK)
				return C64_EXIT_FAULT;
			z_put(&res, i, esz, sve_load_elem(buf, msz, sign_ext));
		}
		c->v[rd] = res;
		return C64_EXIT_BLOCK;
	}

	/* 3. Contiguous LD1 / LDFF1 / LDNF1 (0xa4/0xa5) */
	if (top == 5u) {
		unsigned op3 = (w >> 13) & 7u;
		unsigned dtype = (w >> 21) & 15u;
		/* LD1 scalar+imm (op3=5, bit20=0), LDNF1 scalar+imm (op3=5, bit20=1),
			LD1 scalar+reg (op3=2, rm!=31), LDFF1 scalar+reg (op3=3) */
		if (op3 == 5u || (op3 == 2u && rm != 31u) || op3 == 3u) {
			bool is_imm = (op3 == 5u);
			bool is_nf = is_imm && ((w & (1u << 20)) != 0);
			bool is_ff = (op3 == 3u);
			sve_dtype dt = sve_dtypes[dtype];
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
				h->effects.read_state |= C64_H_MEM;
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / dt.esz;
			uint64_t base = *c64_base_reg(c, rn);
			uint64_t addr;
			if (is_imm) {
				int64_t imm4 = (int64_t)c64_sign_extend((w >> 16) & 15u, 4u);
				addr = base + (uint64_t)(imm4 * (int64_t)(count * dt.msz));
			} else {
				addr = base + (c64_gpr(c, rm) * dt.msz);
			}
			uint16_t p = e->sve_p[pg];
			if (!is_nf && !is_ff && (p & sve_all_mask(dt.esz)) == sve_all_mask(dt.esz)) {
				size_t nbytes = (size_t)count * dt.msz;
				uint8_t bulk[16];
				if (sve_read_fast(e->vm, addr, bulk, nbytes) ||
					c64_vm_read(e->vm, addr, bulk, nbytes, fault) == C64_OK) {
					if (dt.msz == dt.esz) {
						c->v[rd] = (c64_vector128){c64_load_le64(bulk), c64_load_le64(bulk + 8)};
					} else if (dt.msz == 1u && dt.esz == 2u && !dt.sign_ext) {
						uint64_t lo = (uint64_t)bulk[0] | ((uint64_t)bulk[1] << 16) |
									((uint64_t)bulk[2] << 32) | ((uint64_t)bulk[3] << 48);
						uint64_t hi = (uint64_t)bulk[4] | ((uint64_t)bulk[5] << 16) |
									((uint64_t)bulk[6] << 32) | ((uint64_t)bulk[7] << 48);
						c->v[rd] = (c64_vector128){lo, hi};
					} else {
						c64_vector128 res = {0};
						for (unsigned i = 0; i < count; ++i)
							z_put(&res, i, dt.esz, sve_load_elem(bulk + i * dt.msz, dt.msz, dt.sign_ext));
						c->v[rd] = res;
					}
					return C64_EXIT_BLOCK;
				}
			}
			c64_vector128 res = {0};
			bool faulted = false;
			bool first_active = true;
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, dt.esz))
					continue;
				if (faulted) {
					if (is_ff || is_nf)
						p_set(&e->sve_ffr, i, dt.esz, false);
					continue;
				}
				uint8_t buf[8] = {0};
				c64_fault tmp_fault = {0};
				c64_status st = c64_vm_read(e->vm, addr + (uint64_t)i * dt.msz, buf, dt.msz,
											(is_nf || (is_ff && !first_active)) ? &tmp_fault : fault);
				if (st != C64_OK) {
					if (is_nf || (is_ff && !first_active)) {
						faulted = true;
						for (unsigned k = i; k < count; ++k)
							p_set(&e->sve_ffr, k, dt.esz, false);
						break;
					}
					return C64_EXIT_FAULT;
				}
				first_active = false;
				z_put(&res, i, dt.esz, sve_load_elem(buf, dt.msz, dt.sign_ext));
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
		/* LD1RQ (scalar+imm: op3=1, bit20=0; scalar+reg: op3=0, rm!=31) */
		if ((op3 == 1u && ((w & (1u << 20)) == 0) && ((w & (1u << 22)) == 0)) ||
			(op3 == 0u && rm != 31u && ((w & (1u << 22)) == 0))) {
			unsigned msz_bits = (w >> 23) & 3u;
			unsigned esz = 1u << msz_bits;
			bool is_imm = (op3 == 1u);
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
				h->effects.read_state |= C64_H_MEM;
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			uint64_t addr = *c64_base_reg(c, rn);
			if (is_imm)
				addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u);
			else
				addr += c64_gpr(c, rm) * esz;
			uint16_t p = e->sve_p[pg];
			unsigned count = 16u / esz;
			c64_vector128 res = {0};
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint8_t buf[8] = {0};
				if (c64_vm_read(e->vm, addr + (uint64_t)i * esz, buf, esz, fault) != C64_OK)
					return C64_EXIT_FAULT;
				z_put(&res, i, esz, sve_load_elem(buf, esz, false));
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
		/* LDNT1 / LD2 / LD3 / LD4 (scalar+imm: op3=7, bit20=0; scalar+reg: op3=6, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) == 0)) || (op3 == 6u && rm != 31u)) {
			unsigned nreg = ((w >> 21) & 3u) + 1u;
			unsigned esz = 1u << ((w >> 23) & 3u);
			bool is_imm = (op3 == 7u);
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
				h->effects.read_state |= C64_H_MEM;
				for (unsigned r = 0; r < nreg; ++r)
					h->effects.write_vec |= vec_bit(rd + r);
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / esz;
			uint64_t addr = *c64_base_reg(c, rn);
			if (is_imm)
				addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u * nreg);
			else
				addr += c64_gpr(c, rm) * esz;
			uint16_t p = e->sve_p[pg];
			if ((p & sve_all_mask(esz)) == sve_all_mask(esz)) {
				uint8_t bulk[64];
				if (sve_read_fast(e->vm, addr, bulk, 16u * nreg) ||
					c64_vm_read(e->vm, addr, bulk, 16u * nreg, fault) == C64_OK) {
					if (nreg == 1u) {
						c->v[rd] = (c64_vector128){c64_load_le64(bulk), c64_load_le64(bulk + 8)};
						return C64_EXIT_BLOCK;
					}
					c64_vector128 res[4] = {{0}};
					for (unsigned i = 0; i < count; ++i)
						for (unsigned r = 0; r < nreg; ++r)
							z_put(&res[r], i, esz,
									sve_load_elem(bulk + (i * nreg + r) * esz, esz, false));
					for (unsigned r = 0; r < nreg; ++r)
						c->v[(rd + r) & 31u] = res[r];
					return C64_EXIT_BLOCK;
				}
			}
			c64_vector128 res[4] = {{0}};
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				for (unsigned r = 0; r < nreg; ++r) {
					uint8_t buf[8] = {0};
					uint64_t ea = addr + (uint64_t)(i * nreg + r) * esz;
					if (c64_vm_read(e->vm, ea, buf, esz, fault) != C64_OK)
						return C64_EXIT_FAULT;
					z_put(&res[r], i, esz, sve_load_elem(buf, esz, false));
				}
			}
			for (unsigned r = 0; r < nreg; ++r)
				c->v[(rd + r) & 31u] = res[r];
			return C64_EXIT_BLOCK;
		}
	}

	/* 4. Gather loads: 32-bit offsets (0x84/0x85) & 64-bit offsets (0xc4/0xc5) */
	if ((top == 4u && ((w & (1u << 15)) == 0 || ((w & (1u << 22)) == 0))) || top == 6u) {
		bool is_64 = (top == 6u);
		unsigned op3 = (w >> 13) & 7u;
		bool is_vec_imm = is_64 ? ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0))
								: ((op3 & 5u) == 4u && ((w & (1u << 21)) != 0));
		/* Check exact forms from objdump:
			32-bit scalar+vec: 0x84000000..0x857f5fff: bits[15:13] in {0, 2}, bit22=xs(0=uxtw,1=sxtw), bit21=scaled
			32-bit vec+imm:    0x84208000..0x853fdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1
			64-bit scalar+vec64: 0xc4408000..0xc5ffdf00: bits[15:13] in {4, 6}, bit22=1
			64-bit scalar+vec32: 0xc4000000..0xc57f5fff: bits[15:13] in {0, 2}
			64-bit vec+imm:    0xc4208000..0xc5bfdfff: bits[15:13] in {4, 6}, bit22=0, bit21=1 */
		(void)is_vec_imm;
		unsigned msz_bits = (w >> 23) & 3u;
		unsigned msz = 1u << msz_bits;
		unsigned esz = is_64 ? 8u : 4u;
		bool uns = (w & (1u << 14)) != 0;
		bool is_ff = (w & (1u << 13)) != 0;
		bool sign_ext = !uns;
		if (msz > esz || (msz == esz && sign_ext))
			return C64_EXIT_UNSUPPORTED;

		bool vec_plus_imm = ((w & (1u << 15)) != 0) && ((w & (1u << 22)) == 0) &&
							((w & (1u << 21)) != 0);
		bool sc_plus_vec64 = is_64 && ((w & (1u << 15)) != 0) && ((w & (1u << 22)) != 0);
		bool sc_plus_vec32 = ((w & (1u << 15)) == 0);
		if (vec_plus_imm || sc_plus_vec64 || sc_plus_vec32) {
			*ok = true;
			if (!e) {
				if (vec_plus_imm)
					h->effects.read_vec |= vec_bit(rn);
				else {
					h->effects.read_gpr |= base_bit(rn);
					h->effects.read_vec |= vec_bit(rm);
				}
				h->effects.read_state |= C64_H_MEM;
				h->effects.write_vec |= vec_bit(rd);
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / esz;
			uint16_t p = e->sve_p[pg];
			c64_vector128 res = {0};
			bool faulted = false, first_active = true;
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				if (faulted) {
					if (is_ff)
						p_set(&e->sve_ffr, i, esz, false);
					continue;
				}
				uint64_t ea = 0;
				if (vec_plus_imm) {
					uint64_t vbase = z_lane(c->v[rn], i, esz);
					uint64_t imm5 = (w >> 16) & 31u;
					ea = vbase + imm5 * msz;
				} else {
					uint64_t base = *c64_base_reg(c, rn);
					uint64_t idx = z_lane(c->v[rm], i, esz);
					bool scaled = (w & (1u << 21)) != 0;
					if (sc_plus_vec32) {
						bool sxtw = (w & (1u << 22)) != 0;
						idx = sxtw ? c64_sign_extend((uint32_t)idx, 32u) : (uint32_t)idx;
					}
					ea = base + (scaled ? (idx << msz_bits) : idx);
				}
				uint8_t buf[8] = {0};
				c64_fault tmp_fault = {0};
				c64_status st = c64_vm_read(e->vm, ea, buf, msz,
											(is_ff && !first_active) ? &tmp_fault : fault);
				if (st != C64_OK) {
					if (is_ff && !first_active) {
						faulted = true;
						for (unsigned k = i; k < count; ++k)
							p_set(&e->sve_ffr, k, esz, false);
						break;
					}
					return C64_EXIT_FAULT;
				}
				first_active = false;
				z_put(&res, i, esz, sve_load_elem(buf, msz, sign_ext));
			}
			c->v[rd] = res;
			return C64_EXIT_BLOCK;
		}
	}

	/* 5. Stores: contiguous ST1, ST2/3/4, scatter ST1 (0xe4/0xe5) */
	if (top == 7u) {
		unsigned op3 = (w >> 13) & 7u;
		unsigned dtype = (w >> 21) & 15u;
		/* Contiguous ST1 scalar+imm (op3=7, bit20=0) or scalar+reg (op3=2, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) == 0)) || (op3 == 2u && rm != 31u)) {
			sve_dtype dt = sve_dtypes[dtype];
			if (dt.sign_ext)
				return C64_EXIT_UNSUPPORTED;
			bool is_imm = (op3 == 7u);
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
				h->effects.read_vec |= vec_bit(rd);
				h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / dt.esz;
			uint64_t addr = *c64_base_reg(c, rn);
			if (is_imm)
				addr += c64_sign_extend((w >> 16) & 15u, 4u) * (uint64_t)(count * dt.msz);
			else
				addr += c64_gpr(c, rm) * dt.msz;
			uint16_t p = e->sve_p[pg];
			if ((p & sve_all_mask(dt.esz)) == sve_all_mask(dt.esz)) {
				size_t nbytes = (size_t)count * dt.msz;
				uint8_t bulk[16];
				if (dt.msz == dt.esz) {
					c64_store_le64(bulk, c->v[rd].lo);
					c64_store_le64(bulk + 8, c->v[rd].hi);
				} else if (dt.msz == 1u && dt.esz == 2u) {
					uint64_t lo = c->v[rd].lo, hi = c->v[rd].hi;
					bulk[0] = (uint8_t)lo;
					bulk[1] = (uint8_t)(lo >> 16);
					bulk[2] = (uint8_t)(lo >> 32);
					bulk[3] = (uint8_t)(lo >> 48);
					bulk[4] = (uint8_t)hi;
					bulk[5] = (uint8_t)(hi >> 16);
					bulk[6] = (uint8_t)(hi >> 32);
					bulk[7] = (uint8_t)(hi >> 48);
				} else {
					for (unsigned i = 0; i < count; ++i)
						sve_store_elem(bulk + i * dt.msz, z_lane(c->v[rd], i, dt.esz), dt.msz);
				}
				if (sve_write_fast(e->vm, addr, bulk, nbytes) ||
					c64_vm_write(e->vm, addr, bulk, nbytes, fault) == C64_OK)
					return C64_EXIT_BLOCK;
			}
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, dt.esz))
					continue;
				uint8_t buf[8];
				sve_store_elem(buf, z_lane(c->v[rd], i, dt.esz), dt.msz);
				c64_status st = c64_vm_write(e->vm, addr + (uint64_t)i * dt.msz, buf, dt.msz, fault);
				if (st != C64_OK)
					return c64_memory_exit(st);
			}
			return C64_EXIT_BLOCK;
		}
		/* STNT1 / ST2 / ST3 / ST4 (scalar+imm: op3=7, bit20=1; scalar+reg: op3=3, rm!=31) */
		if ((op3 == 7u && ((w & (1u << 20)) != 0)) || (op3 == 3u && rm != 31u)) {
			unsigned nreg = ((w >> 21) & 3u) + 1u;
			unsigned esz = 1u << ((w >> 23) & 3u);
			bool is_imm = (op3 == 7u);
			*ok = true;
			if (!e) {
				h->effects.read_gpr |= base_bit(rn) | (!is_imm ? gpr_bit(rm) : 0u);
				for (unsigned r = 0; r < nreg; ++r)
					h->effects.read_vec |= vec_bit(rd + r);
				h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / esz;
			uint64_t addr = *c64_base_reg(c, rn);
			if (is_imm)
				addr += (uint64_t)(c64_sign_extend((w >> 16) & 15u, 4u) * 16u * nreg);
			else
				addr += c64_gpr(c, rm) * esz;
			uint16_t p = e->sve_p[pg];
			if ((p & sve_all_mask(esz)) == sve_all_mask(esz)) {
				uint8_t bulk[64];
				if (nreg == 1u) {
					c64_store_le64(bulk, c->v[rd].lo);
					c64_store_le64(bulk + 8, c->v[rd].hi);
				} else {
					for (unsigned i = 0; i < count; ++i)
						for (unsigned r = 0; r < nreg; ++r)
							sve_store_elem(bulk + (i * nreg + r) * esz,
											z_lane(c->v[(rd + r) & 31u], i, esz), esz);
				}
				if (sve_write_fast(e->vm, addr, bulk, 16u * nreg) ||
					c64_vm_write(e->vm, addr, bulk, 16u * nreg, fault) == C64_OK)
					return C64_EXIT_BLOCK;
			}
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				for (unsigned r = 0; r < nreg; ++r) {
					uint8_t buf[8];
					sve_store_elem(buf, z_lane(c->v[(rd + r) & 31u], i, esz), esz);
					uint64_t ea = addr + (uint64_t)(i * nreg + r) * esz;
					c64_status st = c64_vm_write(e->vm, ea, buf, esz, fault);
					if (st != C64_OK)
						return c64_memory_exit(st);
				}
			}
			return C64_EXIT_BLOCK;
		}
		/* SVE2 scatter STNT1* (vector+scalar unscaled: op3=1, bit21=0) */
		if (op3 == 1u && ((w & (1u << 21)) == 0)) {
			unsigned msz_bits = (w >> 23) & 3u;
			unsigned msz = 1u << msz_bits;
			bool is_32 = (w & (1u << 22)) != 0;
			unsigned esz = is_32 ? 4u : 8u;
			if (msz > esz)
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd) | vec_bit(rn);
				h->effects.read_gpr |= gpr_bit(rm);
				h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / esz;
			uint16_t p = e->sve_p[pg];
			uint64_t off = c64_gpr(c, rm);
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint64_t ea = z_lane(c->v[rn], i, esz) + off;
				uint8_t buf[8];
				sve_store_elem(buf, z_lane(c->v[rd], i, esz), msz);
				c64_status st = c64_vm_write(e->vm, ea, buf, msz, fault);
				if (st != C64_OK)
					return c64_memory_exit(st);
			}
			return C64_EXIT_BLOCK;
		}
		/* Scatter stores:
			32-bit scalar+vec32: op3 in {4, 6}, bit22=1 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
			64-bit scalar+vec32: op3 in {4, 6}, bit22=0 (bit14=xs: 0=uxtw, 1=sxtw; bit21=scaled)
			64-bit scalar+vec64: op3=5, bit22=0 (bit21=scaled)
			32-bit vec+imm:      op3=5, bit22=1, bit21=1
			64-bit vec+imm:      op3=5, bit22=1, bit21=0 */
		if (op3 == 4u || op3 == 5u || op3 == 6u) {
			unsigned msz_bits = (w >> 23) & 3u;
			unsigned msz = 1u << msz_bits;
			bool bit22 = (w & (1u << 22)) != 0;
			bool bit21 = (w & (1u << 21)) != 0;
			bool vec_plus_imm = (op3 == 5u && bit22);
			bool is_64 = vec_plus_imm ? !bit21 : !bit22;
			unsigned esz = is_64 ? 8u : 4u;
			if (msz > esz)
				return C64_EXIT_UNSUPPORTED;
			*ok = true;
			if (!e) {
				h->effects.read_vec |= vec_bit(rd);
				if (vec_plus_imm)
					h->effects.read_vec |= vec_bit(rn);
				else {
					h->effects.read_gpr |= base_bit(rn);
					h->effects.read_vec |= vec_bit(rm);
				}
				h->effects.write_state |= C64_H_MEM | C64_H_MONITOR;
				return C64_EXIT_BLOCK;
			}
			unsigned count = 16u / esz;
			uint16_t p = e->sve_p[pg];
			for (unsigned i = 0; i < count; ++i) {
				if (!p_active(p, i, esz))
					continue;
				uint64_t ea = 0;
				if (vec_plus_imm) {
					ea = z_lane(c->v[rn], i, esz) + ((uint64_t)((w >> 16) & 31u) * msz);
				} else {
					uint64_t base = *c64_base_reg(c, rn);
					uint64_t idx = z_lane(c->v[rm], i, esz);
					if (op3 != 5u) {
						bool sxtw = (op3 == 6u);
						idx = sxtw ? c64_sign_extend((uint32_t)idx, 32u) : (uint32_t)idx;
					}
					ea = base + (bit21 ? (idx << msz_bits) : idx);
				}
				uint8_t buf[8];
				sve_store_elem(buf, z_lane(c->v[rd], i, esz), msz);
				c64_status st = c64_vm_write(e->vm, ea, buf, msz, fault);
				if (st != C64_OK)
					return c64_memory_exit(st);
			}
			return C64_EXIT_BLOCK;
		}
	}

	return C64_EXIT_UNSUPPORTED;
}

