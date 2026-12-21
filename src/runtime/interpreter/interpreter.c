#include "isa/aarch64/exec/exec.h"
#include "compile/frontend/aarch64/lift.h"
#include "core/base/endian.h"
#include "runtime/interpreter/interpreter.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
	c64_guest_pc pc;
	uint64_t generation;
	uint32_t word;
	c64_translation translation;
	alignas(c64_ir_op) uint8_t storage[24 * (sizeof(c64_ir_op) + sizeof(uint32_t)) + 64];
} c64_cached_instruction;

struct c64_interp_cache {
	c64_cached_instruction slots[64];
};

static inline bool interp_direct_load(const c64_vm *vm, uint64_t addr, size_t size, void *out) {
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12))
		return false;
	uint8_t perm = __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE);
	if ((perm & (C64_PERM_READ | C64_PERM_MAY_BUS)) != C64_PERM_READ)
		return false;
	memcpy(out, (const void *)(vm->direct.bias + addr), size);
	return true;
}

static inline bool interp_direct_store(c64_engine *e, uint64_t addr, size_t size, const void *src) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr >= ap || size > ap - addr || ((addr + size - 1u) >> 12) != (addr >> 12))
		return false;
	uint8_t perm = __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE);
	if ((perm & (C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) != C64_PERM_WRITE)
		return false;
	memcpy((void *)(vm->direct.bias + addr), src, size);
	if (e->reservation.size || e->reservation.epoch)
		c64_reservation_clear(&e->reservation);
	uint64_t ver = __atomic_add_fetch(&vm->mutation, 1u, __ATOMIC_RELEASE);
	if (vm->direct.generations)
		__atomic_store_n(&vm->direct.generations[addr >> 12], ver, __ATOMIC_RELEASE);
	return true;
}

static inline bool interp_decode_logical_imm(bool sf, unsigned n, unsigned immr, unsigned imms,
											uint64_t *out) {
	unsigned comb = (n << 6) | (~imms & 63u);
	if (!comb)
		return false;
	unsigned len = 31u - (unsigned)__builtin_clz(comb);
	if (len < 1u || (!sf && len >= 6u))
		return false;
	unsigned esize = 1u << len;
	unsigned levels = esize - 1u;
	unsigned s = imms & levels;
	if (s == levels)
		return false;
	unsigned r = immr & levels;
	uint64_t welem = c64_low_mask(s + 1u);
	if (r)
		welem = (welem >> r) | ((welem << (esize - r)) & c64_low_mask(esize));
	for (unsigned sh = esize; sh < 64u; sh <<= 1)
		welem |= welem << sh;
	*out = sf ? welem : (uint32_t)welem;
	return true;
}

static inline bool interp_fast_scalar(c64_engine *e, uint64_t pc, uint32_t w,
									c64_exit_kind *kind_out) {
	c64_guest_context *c = &e->context;
	if (w == 0xd503201fu || w == 0xd503203fu || w == 0xd503205fu || w == 0xd503207fu ||
		w == 0xd503209fu || w == 0xd50320bfu || w == 0xd503229fu ||
		(w & 0xffffff3fu) == 0xd503241fu) { /* NOP / YIELD / WFE / WFI / SEV / SEVL / CSDB / BTI */
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfffff0ffu) == 0xd503305fu) { /* CLREX */
		c64_reservation_clear(&e->reservation);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfffff0ffu) == 0xd503309fu || (w & 0xfffff0ffu) == 0xd50330bfu ||
		(w & 0xfffff0ffu) == 0xd50330dfu) { /* DSB / DMB / ISB */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xffffffe0u) == 0xd53bd040u) { /* MRS Xt, TPIDR_EL0 */
		unsigned rt = w & 31u;
		if (rt < 31u)
			c->x[rt] = c->tpidr_el0;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fe00800u) == 0x1a800000u) { /* CSEL / CSINC / CSINV / CSNEG */
		bool sf = (w >> 31) != 0;
		bool op = ((w >> 30) & 1u) != 0;
		bool op2 = ((w >> 10) & 1u) != 0;
		unsigned cond = (w >> 12) & 15u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t res;
		if (c64_condition_holds((c64_condition)cond, c->nzcv)) {
			res = rn < 31u ? c->x[rn] : 0;
		} else {
			res = rm < 31u ? c->x[rm] : 0;
			if (op)
				res = ~res;
			if (op2)
				res += 1u;
		}
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f000000u) == 0x10000000u) { /* ADR / ADRP */
		bool page = (w >> 31) != 0;
		unsigned rd = w & 31u;
		uint64_t raw = (((uint64_t)((w >> 5) & 0x7ffffu)) << 2) | ((w >> 29) & 3u);
		int64_t off = (int64_t)c64_sign_extend(raw, 21u);
		uint64_t val = page ? ((pc & ~UINT64_C(4095)) + ((uint64_t)off << 12))
							: (pc + (uint64_t)off);
		if (rd < 31u)
			c->x[rd] = val;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x11000000u) { /* ADD/SUB/ADDS/SUBS imm */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t imm = (uint64_t)((w >> 10) & 0xfffu) << (((w >> 22) & 1u) ? 12u : 0u);
		uint64_t a = rn == 31u ? c->sp : c->x[rn];
		if (!sf)
			a = (uint32_t)a;
		uint64_t res = sub ? (a - imm) : (a + imm);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, imm, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		else if (!setf)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x12800000u) { /* MOVN / MOVZ / MOVK */
		unsigned opc = (w >> 29) & 3u;
		bool sf = (w >> 31) != 0;
		unsigned hw = (w >> 21) & 3u;
		if (opc == 1u || (!sf && hw >= 2u))
			return false;
		unsigned rd = w & 31u;
		uint64_t imm16 = (uint64_t)((w >> 5) & 0xffffu);
		unsigned shift = hw * 16u;
		uint64_t res;
		if (opc == 2u)
			res = imm16 << shift;
		else if (opc == 0u)
			res = ~(imm16 << shift);
		else
			res = ((rd < 31u ? c->x[rd] : 0) & ~(UINT64_C(0xffff) << shift)) | (imm16 << shift);
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f200000u) == 0x0b000000u) { /* ADD/SUB/ADDS/SUBS shifted reg */
		unsigned shift = (w >> 22) & 3u;
		bool sf = (w >> 31) != 0;
		unsigned imm6 = (w >> 10) & 63u;
		if (shift == 3u || (!sf && imm6 >= 32u))
			return false;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0, m = rm < 31u ? c->x[rm] : 0, b;
		if (!sf) {
			a = (uint32_t)a;
			uint32_t m32 = (uint32_t)m;
			b = shift == 0u ? (uint32_t)(m32 << imm6)
							: shift == 1u ? (m32 >> imm6) : (uint32_t)((int32_t)m32 >> imm6);
		} else {
			b = shift == 0u ? (m << imm6)
							: shift == 1u ? (m >> imm6) : (uint64_t)((int64_t)m >> imm6);
		}
		uint64_t res = sub ? (a - b) : (a + b);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f000000u) == 0x0a000000u) { /* AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS shifted reg */
		unsigned shift = (w >> 22) & 3u;
		bool sf = (w >> 31) != 0;
		bool inv = ((w >> 21) & 1u) != 0;
		unsigned imm6 = (w >> 10) & 63u;
		if (shift == 3u || (!sf && imm6 >= 32u))
			return false;
		unsigned opc = (w >> 29) & 3u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0, m = rm < 31u ? c->x[rm] : 0, b;
		if (!sf) {
			a = (uint32_t)a;
			uint32_t m32 = (uint32_t)m;
			b = shift == 0u ? (uint32_t)(m32 << imm6)
							: shift == 1u ? (m32 >> imm6) : (uint32_t)((int32_t)m32 >> imm6);
			if (inv)
				b = (uint32_t)~b;
		} else {
			b = shift == 0u ? (m << imm6)
							: shift == 1u ? (m >> imm6) : (uint64_t)((int64_t)m >> imm6);
			if (inv)
				b = ~b;
		}
		uint64_t res = (opc == 0u || opc == 3u) ? (a & b) : opc == 1u ? (a | b) : (a ^ b);
		if (!sf)
			res = (uint32_t)res;
		if (opc == 3u)
			c->nzcv = c64_ir_flags(res, 0, res, sf ? C64_I64 : C64_I32, false);
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1fe00000u) == 0x0b200000u) { /* ADD/SUB/ADDS/SUBS extended reg */
		unsigned imm3 = (w >> 10) & 7u;
		if (imm3 > 4u)
			return false;
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool setf = ((w >> 29) & 1u) != 0;
		unsigned opt = (w >> 13) & 7u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn == 31u ? c->sp : c->x[rn];
		uint64_t m = rm < 31u ? c->x[rm] : 0;
		unsigned bits = 8u << (opt & 3u);
		uint64_t b = (opt & 4u) ? c64_sign_extend(m, bits) : (m & c64_low_mask(bits));
		b <<= imm3;
		if (!sf) {
			a = (uint32_t)a;
			b = (uint32_t)b;
		}
		uint64_t res = sub ? (a - b) : (a + b);
		if (!sf)
			res = (uint32_t)res;
		if (setf)
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		if (rd < 31u)
			c->x[rd] = res;
		else if (!setf)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fe00410u) == 0x3a400000u) { /* CCMP / CCMN (reg & imm) */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 30) & 1u) != 0;
		bool is_imm = ((w >> 11) & 1u) != 0;
		unsigned cond = (w >> 12) & 15u;
		unsigned rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		if (c64_condition_holds((c64_condition)cond, c->nzcv)) {
			uint64_t a = rn < 31u ? c->x[rn] : 0;
			uint64_t b = is_imm ? (uint64_t)rm : (rm < 31u ? c->x[rm] : 0);
			if (!sf) {
				a = (uint32_t)a;
				b = (uint32_t)b;
			}
			uint64_t res = sub ? (a - b) : (a + b);
			if (!sf)
				res = (uint32_t)res;
			c->nzcv = c64_ir_flags(a, b, res, sf ? C64_I64 : C64_I32, sub);
		} else {
			c->nzcv = (w & 15u) << 28;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fe00000u) == 0x1b000000u) { /* MADD / MSUB (includes MUL / MNEG) */
		bool sf = (w >> 31) != 0;
		bool sub = ((w >> 15) & 1u) != 0;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, ra = (w >> 10) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = ra < 31u ? c->x[ra] : 0;
		uint64_t n = rn < 31u ? c->x[rn] : 0;
		uint64_t m = rm < 31u ? c->x[rm] : 0;
		uint64_t res = sub ? (a - n * m) : (a + n * m);
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7fe0f000u) == 0x1ac02000u) { /* LSLV / LSRV / ASRV / RORV */
		bool sf = (w >> 31) != 0;
		unsigned op2 = (w >> 10) & 3u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		unsigned sh = (unsigned)((rm < 31u ? c->x[rm] : 0) & (sf ? 63u : 31u));
		uint64_t res;
		if (!sf) {
			uint32_t a32 = (uint32_t)a;
			if (op2 == 0u)
				res = (uint32_t)(a32 << sh);
			else if (op2 == 1u)
				res = a32 >> sh;
			else if (op2 == 2u)
				res = (uint32_t)((int32_t)a32 >> sh);
			else
				res = sh ? (uint32_t)((a32 >> sh) | (a32 << (32u - sh))) : a32;
		} else {
			if (op2 == 0u)
				res = a << sh;
			else if (op2 == 1u)
				res = a >> sh;
			else if (op2 == 2u)
				res = (uint64_t)((int64_t)a >> sh);
			else
				res = sh ? ((a >> sh) | (a << (64u - sh))) : a;
		}
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x7c000000u) == 0x14000000u) { /* B / BL */
		if (w >> 31)
			c->x[30] = pc + 4u;
		int64_t off = (int64_t)c64_sign_extend(w & 0x3ffffffu, 26u) * 4;
		c->pc.value = pc + (uint64_t)off;
		*kind_out = C64_EXIT_BRANCH;
		return true;
	}
	if ((w & 0xff000010u) == 0x54000000u) { /* B.cond */
		if (c64_condition_holds((c64_condition)(w & 15u), c->nzcv)) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0x7e000000u) == 0x34000000u) { /* CBZ / CBNZ */
		bool sf = (w >> 31) != 0;
		bool nz = ((w >> 24) & 1u) != 0;
		unsigned rt = w & 31u;
		uint64_t v = rt < 31u ? c->x[rt] : 0;
		if (!sf)
			v = (uint32_t)v;
		if ((v != 0) == nz) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0x7e000000u) == 0x36000000u) { /* TBZ / TBNZ */
		bool nz = ((w >> 24) & 1u) != 0;
		unsigned rt = w & 31u;
		unsigned bit = ((w >> 26) & 0x20u) | ((w >> 19) & 0x1fu);
		uint64_t v = rt < 31u ? c->x[rt] : 0;
		if ((((v >> bit) & 1u) != 0) == nz) {
			int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x3fffu, 14u) * 4;
			c->pc.value = pc + (uint64_t)off;
			*kind_out = C64_EXIT_BRANCH;
		} else {
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
		}
		return true;
	}
	if ((w & 0xff9ffc1fu) == 0xd61f0000u) { /* BR / BLR / RET */
		unsigned op = (w >> 21) & 3u;
		if (op == 3u)
			return false;
		unsigned rn = (w >> 5) & 31u;
		uint64_t target = rn < 31u ? c->x[rn] : 0;
		if (op == 1u)
			c->x[30] = pc + 4u;
		c->pc.value = target;
		*kind_out = C64_EXIT_BRANCH;
		return true;
	}
	if ((w & 0x3f800000u) == 0x39000000u) { /* LDR/STR unsigned scaled offset (8/16/32/64) */
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << size);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x13000000u) { /* SBFM / UBFM */
		unsigned opc = (w >> 29) & 3u;
		bool sf = (w >> 31) != 0;
		bool n = ((w >> 22) & 1u) != 0;
		unsigned immr = (w >> 16) & 63u, imms = (w >> 10) & 63u;
		if ((opc != 0u && opc != 2u) || n != sf || (!sf && (immr >= 32u || imms >= 32u)))
			return false;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t src = rn < 31u ? c->x[rn] : 0;
		if (!sf)
			src = (uint32_t)src;
		uint64_t res;
		if (imms >= immr) {
			unsigned width = imms - immr + 1u;
			uint64_t v = src >> immr;
			res = opc == 0u ? c64_sign_extend(v, width) : (v & c64_low_mask(width));
		} else {
			unsigned lshift = (sf ? 64u : 32u) - immr;
			unsigned width = imms + 1u;
			uint64_t v = opc == 0u ? c64_sign_extend(src, width) : (src & c64_low_mask(width));
			res = v << lshift;
		}
		if (!sf)
			res = (uint32_t)res;
		if (rd < 31u)
			c->x[rd] = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x1f800000u) == 0x12000000u) { /* AND/ORR/EOR/ANDS imm */
		bool sf = (w >> 31) != 0;
		unsigned opc = (w >> 29) & 3u;
		uint64_t imm = 0;
		if (!interp_decode_logical_imm(sf, (w >> 22) & 1u, (w >> 16) & 63u, (w >> 10) & 63u, &imm))
			return false;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		uint64_t a = rn < 31u ? c->x[rn] : 0;
		if (!sf)
			a = (uint32_t)a;
		uint64_t res = (opc == 0u || opc == 3u) ? (a & imm) : opc == 1u ? (a | imm) : (a ^ imm);
		if (!sf)
			res = (uint32_t)res;
		if (opc == 3u)
			c->nzcv = c64_ir_flags(res, 0, res, sf ? C64_I64 : C64_I32, false);
		if (rd < 31u)
			c->x[rd] = res;
		else if (opc != 3u)
			c->sp = res;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3f800000u) == 0x39800000u) { /* LDRSB/LDRSH/LDRSW unsigned scaled offset */
		unsigned size = w >> 30;
		unsigned opc = (w >> 22) & 3u;
		if (size >= 3u || (opc == 3u && size == 2u))
			return false;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << size);
		size_t bytes = (size_t)1u << size;
		uint64_t v = 0;
		if (!interp_direct_load(e->vm, addr, bytes, &v))
			return false;
		v = c64_sign_extend(v, (unsigned)(bytes * 8u));
		if (opc == 3u)
			v = (uint32_t)v;
		if (rt < 31u)
			c->x[rt] = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fa00c00u) == 0x38200800u) { /* LDR/STR reg offset (8/16/32/64 unsigned) */
		unsigned opt = (w >> 13) & 7u;
		if (opt != 2u && opt != 3u && opt != 6u && opt != 7u)
			return false;
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t idx = rm < 31u ? c->x[rm] : 0;
		if (opt == 2u)
			idx = (uint32_t)idx;
		else if (opt == 6u)
			idx = (uint64_t)(int64_t)(int32_t)idx;
		unsigned sh = ((w >> 12) & 1u) ? size : 0u;
		uint64_t addr = base + (idx << sh);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fa00000u) == 0x38000000u) { /* LDUR/STUR & pre/post-index LDR/STR (8/16/32/64) */
		unsigned idx = (w >> 10) & 3u;
		if (idx == 2u)
			return false;
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		if ((idx == 1u || idx == 3u) && is_load && rn < 31u && rt == rn)
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 12) & 0x1ffu, 9u);
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = idx == 1u ? base : (base + (uint64_t)imm);
		size_t bytes = (size_t)1u << size;
		if (is_load) {
			uint64_t v = 0;
			if (!interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			if (!interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		if (idx == 1u || idx == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xbf000000u) == 0x18000000u) { /* LDR literal 32/64-bit */
		size_t bytes = (w >> 30) ? 8u : 4u;
		unsigned rt = w & 31u;
		int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
		uint64_t v = 0;
		if (!interp_direct_load(e->vm, pc + (uint64_t)off, bytes, &v))
			return false;
		if (rt < 31u)
			c->x[rt] = v;
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0x28000000u) { /* LDP/STP 32-bit */
		unsigned mode = (w >> 23) & 3u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2 && rt < 31u)
			return false;
		if ((mode == 1u || mode == 3u) && is_load && rn < 31u && (rt == rn || rt2 == rn))
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 4;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		uint32_t pair[2];
		if (is_load) {
			if (!interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			if (rt < 31u)
				c->x[rt] = pair[0];
			if (rt2 < 31u)
				c->x[rt2] = pair[1];
		} else {
			pair[0] = rt < 31u ? (uint32_t)c->x[rt] : 0;
			pair[1] = rt2 < 31u ? (uint32_t)c->x[rt2] : 0;
			if (!interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0x3fbffc00u) == 0x089ffc00u && !__atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED)) {
		/* LDAR / STLR aligned single-thread fast path */
		unsigned size = w >> 30;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t addr = rn == 31u ? c->sp : c->x[rn];
		size_t bytes = (size_t)1u << size;
		if ((addr & (bytes - 1u)) != 0)
			return false;
		if (is_load) {
			uint64_t v = 0;
			if (!interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			if (rt < 31u)
				c->x[rt] = v;
		} else {
			uint64_t v = rt < 31u ? c->x[rt] : 0;
			__atomic_thread_fence(__ATOMIC_RELEASE);
			if (!interp_direct_store(e, addr, bytes, &v))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0xa8000000u) { /* LDP/STP 64-bit */
		unsigned mode = (w >> 23) & 3u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2 && rt < 31u)
			return false;
		if ((mode == 1u || mode == 3u) && is_load && rn < 31u && (rt == rn || rt2 == rn))
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 8;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		uint64_t pair[2];
		if (is_load) {
			if (!interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			if (rt < 31u)
				c->x[rt] = pair[0];
			if (rt2 < 31u)
				c->x[rt2] = pair[1];
		} else {
			pair[0] = rt < 31u ? c->x[rt] : 0;
			pair[1] = rt2 < 31u ? c->x[rt2] : 0;
			if (!interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xff800000u) == 0xfd000000u) { /* LDR/STR D (64-bit FP) unsigned offset */
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << 3);
		if (is_load) {
			uint64_t lo = 0;
			if (!interp_direct_load(e->vm, addr, 8u, &lo))
				return false;
			c->v[rt].lo = lo;
			c->v[rt].hi = 0;
		} else {
			uint64_t lo = c->v[rt].lo;
			if (!interp_direct_store(e, addr, 8u, &lo))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0x6c000000u) { /* LDP/STP D (64-bit FP) */
		unsigned mode = (w >> 23) & 3u;
		if (mode == 1u || mode == 2u || mode == 3u) {
			bool is_load = ((w >> 22) & 1u) != 0;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
			if (is_load && rt == rt2)
				return false;
			int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 8;
			uint64_t base = rn == 31u ? c->sp : c->x[rn];
			uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
			uint64_t pair[2];
			if (is_load) {
				if (!interp_direct_load(e->vm, addr, sizeof(pair), pair))
					return false;
				c->v[rt].lo = pair[0];
				c->v[rt].hi = 0;
				c->v[rt2].lo = pair[1];
				c->v[rt2].hi = 0;
			} else {
				pair[0] = c->v[rt].lo;
				pair[1] = c->v[rt2].lo;
				if (!interp_direct_store(e, addr, sizeof(pair), pair))
					return false;
			}
			if (mode == 1u || mode == 3u) {
				if (rn == 31u)
					c->sp = base + (uint64_t)imm;
				else
					c->x[rn] = base + (uint64_t)imm;
			}
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
	}
	if ((w & 0xff800000u) == 0x3d800000u) { /* LDR/STR Q (128-bit) unsigned offset */
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = base + ((uint64_t)((w >> 10) & 0xfffu) << 4);
		if (is_load) {
			if (!interp_direct_load(e->vm, addr, 16u, &c->v[rt]))
				return false;
		} else {
			if (!interp_direct_store(e, addr, 16u, &c->v[rt]))
				return false;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xfe000000u) == 0xac000000u) { /* LDP/STP Q (128-bit) */
		unsigned mode = (w >> 23) & 3u;
		bool is_load = ((w >> 22) & 1u) != 0;
		unsigned rt = w & 31u, rn = (w >> 5) & 31u, rt2 = (w >> 10) & 31u;
		if (is_load && rt == rt2)
			return false;
		int64_t imm = (int64_t)c64_sign_extend((w >> 15) & 0x7fu, 7u) * 16;
		uint64_t base = rn == 31u ? c->sp : c->x[rn];
		uint64_t addr = mode == 1u ? base : (base + (uint64_t)imm);
		c64_vector128 pair[2];
		if (is_load) {
			if (!interp_direct_load(e->vm, addr, sizeof(pair), pair))
				return false;
			c->v[rt] = pair[0];
			c->v[rt2] = pair[1];
		} else {
			pair[0] = c->v[rt];
			pair[1] = c->v[rt2];
			if (!interp_direct_store(e, addr, sizeof(pair), pair))
				return false;
		}
		if (mode == 1u || mode == 3u) {
			if (rn == 31u)
				c->sp = base + (uint64_t)imm;
			else
				c->x[rn] = base + (uint64_t)imm;
		}
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if ((w & 0xbfffffe0u) == 0x0f000400u) { /* MOVI Vd.{8B,16B}, #0 */
		memset(&c->v[w & 31u], 0, sizeof(c->v[0]));
		c->pc.value = pc + 4u;
		*kind_out = C64_EXIT_BLOCK;
		return true;
	}
	if (!__atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED)) {
		if ((w & 0xbfff7c00u) == 0x885f7c00u) { /* LDXR / LDAXR 32/64-bit */
			if (!e->reservation.address)
				return false;
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			uint64_t v = 0;
			if (!interp_direct_load(e->vm, addr, bytes, &v))
				return false;
			if ((w >> 15) & 1u)
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
			e->reservation.size = (unsigned)bytes;
			e->reservation.epoch = e->vm->mutation;
			e->reservation.value = v;
			*e->reservation.address = addr;
			if (rt < 31u)
				c->x[rt] = v;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0xbfe07c00u) == 0x88007c00u) { /* STXR / STLXR 32/64-bit */
			if (!e->reservation.address)
				return false;
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			uint64_t status = 1u;
			if (e->reservation.size == bytes && *e->reservation.address == addr &&
				e->reservation.epoch == e->vm->mutation) {
				uint64_t v = rt < 31u ? c->x[rt] : 0;
				if ((w >> 15) & 1u)
					__atomic_thread_fence(__ATOMIC_RELEASE);
				if (!interp_direct_store(e, addr, bytes, &v))
					return false;
				status = 0u;
			} else {
				c64_reservation_clear(&e->reservation);
			}
			if (rs < 31u)
				c->x[rs] = status;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0xbfa07c00u) == 0x88a07c00u) { /* CAS / CASA / CASL / CASAL 32/64-bit */
			size_t bytes = (w >> 30) == 3u ? 8u : 4u;
			unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
			uint64_t addr = rn == 31u ? c->sp : c->x[rn];
			if ((addr & (bytes - 1u)) != 0)
				return false;
			c64_vm *vm = e->vm;
			uint64_t ap = c64_vm_aperture(vm);
			if (!vm->direct.mapping || !vm->direct.permissions || addr >= ap ||
				bytes > ap - addr || ((addr + bytes - 1u) >> 12) != (addr >> 12))
				return false;
			uint8_t perm = __atomic_load_n(&vm->direct.permissions[addr >> 12], __ATOMIC_ACQUIRE);
			if ((perm & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) !=
				(C64_PERM_READ | C64_PERM_WRITE))
				return false;
			uint64_t old = 0;
			memcpy(&old, (const void *)(vm->direct.bias + addr), bytes);
			uint64_t exp = rs < 31u ? c->x[rs] : 0;
			if (bytes == 4u)
				exp = (uint32_t)exp;
			if (old == exp) {
				uint64_t nv = rt < 31u ? c->x[rt] : 0;
				if (!interp_direct_store(e, addr, bytes, &nv))
					return false;
			}
			if (rs < 31u)
				c->x[rs] = old;
			c->pc.value = pc + 4u;
			*kind_out = C64_EXIT_BLOCK;
			return true;
		}
		if ((w & 0x3f200c00u) == 0x38200000u) { /* LSE LDADD / LDCLR / LDEOR / LDSET / SWP */
			unsigned o3 = (w >> 15) & 1u, opc = (w >> 12) & 7u;
			if ((o3 == 0u && opc <= 3u) || (o3 == 1u && opc == 0u)) {
				size_t bytes = (size_t)1u << (w >> 30);
				unsigned rt = w & 31u, rn = (w >> 5) & 31u, rs = (w >> 16) & 31u;
				uint64_t addr = rn == 31u ? c->sp : c->x[rn];
				if ((addr & (bytes - 1u)) != 0)
					return false;
				uint64_t old = 0;
				if (!interp_direct_load(e->vm, addr, bytes, &old))
					return false;
				uint64_t arg = rs < 31u ? c->x[rs] : 0;
				uint64_t nv = o3 ? arg
								: (opc == 0u ? old + arg
											: (opc == 1u ? old & ~arg
														: (opc == 2u ? old ^ arg : old | arg)));
				if (!interp_direct_store(e, addr, bytes, &nv))
					return false;
				if (rt < 31u)
					c->x[rt] = old;
				c->pc.value = pc + 4u;
				*kind_out = C64_EXIT_BLOCK;
				return true;
			}
		}
	}
	return false;
}

void c64_interp_cache_destroy(struct c64_interp_cache *cache) {
	free(cache);
}

void c64_interp_cache_reset(struct c64_interp_cache *cache) {
	if (!cache)
		return;
	for (unsigned i = 0; i < 64u; ++i)
		cache->slots[i].generation = 0;
}

static c64_report_view execute(c64_engine *e, const c64_ir *u, uint64_t *values, uint64_t limit) {
	c64_guest_context *c = &e->context;
	c64_fault fault = {0};
	for (uint32_t i = 0; i < u->count; ++i) {
		const c64_ir_op *p = &u->ops[i];
		if (p->origin >= limit)
			break;
		c->pc = u->origins[p->origin].pc;
		uint64_t a = p->a ? values[p->a - 1] : 0, b = p->b ? values[p->b - 1] : 0;
		uint64_t result = 0;
		switch (p->tag) {
		case C64_IR_IMPORT: result = *c64_base_reg(c, p->reg); break;
		case C64_IR_WRITE: *c64_base_reg(c, p->reg) = a; break;
		case C64_IR_FLAGS:
		case C64_IR_COND_FLAGS:
			if (p->tag == C64_IR_FLAGS || c64_condition_holds(p->condition, c->nzcv))
				c->nzcv = c64_ir_flags(a, b, values[p->c - 1], p->type, p->mode != 0);
			else
				c->nzcv = (uint32_t)p->fallback << 28;
			break;
		case C64_IR_LOGIC_FLAGS: c->nzcv = c64_ir_flags(a, 0, a, p->type, false); break;
		case C64_IR_LOAD:
		case C64_IR_STORE: {
			uint8_t bytes[8] = {0};
			c64_status st = C64_OK;
			bool aligned = p->alignment <= 1u || (a & (p->alignment - 1u)) == 0;
			if (aligned && p->tag == C64_IR_LOAD && interp_direct_load(e->vm, a, p->size, bytes)) {
				result = c64_load_le64(bytes);
				break;
			}
			if (aligned && p->tag == C64_IR_STORE) {
				c64_store_le64(bytes, b);
				if (interp_direct_store(e, a, p->size, bytes))
					break;
			}
			if (p->alignment > 1)
				st = c64_vm_probe(e->vm, a, p->size, p->access, p->alignment, &fault);
			if (st == C64_OK && p->tag == C64_IR_LOAD) {
				st = c64_vm_read(e->vm, a, bytes, p->size, &fault);
				result = c64_load_le64(bytes);
			} else if (st == C64_OK) {
				c64_store_le64(bytes, b);
				st = c64_vm_write(e->vm, a, bytes, p->size, &fault);
			}
			if (st != C64_OK) {
				c64_report_view exit = c64_boundary(e, c64_memory_exit(st), p->origin);
				exit.fault = fault;
				return c64_instruction_exit(exit, c->pc, u->origins[p->origin].word);
			}
			break;
		}
		default: result = c64_ir_evaluate(p, a, b, c->nzcv); break;
		}
		if (p->dst)
			values[p->dst - 1] = p->type == C64_I32 ? (uint32_t)result : result;
	}
	if (limit < u->instructions) {
		c->pc = u->origins[limit].pc;
		return c64_boundary(e, C64_EXIT_LIMIT, limit);
	}
	const c64_terminator *t = &u->term;
	c64_exit_kind kind = C64_EXIT_BRANCH;
	c->pc = t->next;
	switch (t->tag) {
	case C64_FALLTHROUGH: kind = C64_EXIT_BLOCK; break;
	case C64_DIRECT: c->pc = t->target; break;
	case C64_INDIRECT: c->pc.value = values[t->value - 1]; break;
	case C64_COMPARE_ZERO:
		if ((values[t->value - 1] != 0) == t->nonzero)
			c->pc = t->target;
		else
			kind = C64_EXIT_BLOCK;
		break;
	case C64_CONDITIONAL:
		if (c64_condition_holds(t->condition, c->nzcv))
			c->pc = t->target;
		else
			kind = C64_EXIT_BLOCK;
		break;
	case C64_SYSCALL: kind = C64_EXIT_SYSCALL; break;
	}
	c64_report_view exit = c64_boundary(e, kind, u->instructions);
	exit.svc_immediate = t->svc;
	return c64_instruction_exit(exit, u->origins[t->origin].pc, u->origins[t->origin].word);
}

c64_report_view c64_interpret_verified(c64_engine *e, const c64_ir *u, c64_arena *scratch,
										c64_budget budget) {
	if (u->vector_prefix || e->context.pc.value != u->entry.value)
		return c64_boundary(e, C64_EXIT_INTERNAL, 0);
	if (budget.present && !budget.instructions)
		return c64_boundary(e, C64_EXIT_LIMIT, 0);
	uint64_t local[64], *values = local;
	size_t mark = scratch ? scratch->used : 0;
	if (u->values > 64) {
		values = c64_arena_alloc(scratch, u->values, sizeof(*values), alignof(uint64_t));
		if (!values)
			return c64_boundary(e, C64_EXIT_INTERNAL, 0);
	}
	c64_report_view exit = execute(e, u, values, budget.present ? budget.instructions : UINT64_MAX);
	if (scratch)
		scratch->used = mark;
	return exit;
}

c64_report_view c64_interpret(c64_engine *e, const c64_ir *u, c64_arena *scratch, c64_budget budget) {
	if (c64_ir_verify(u) != C64_VERIFY_OK)
		return c64_boundary(e, C64_EXIT_INTERNAL, 0);
	return c64_interpret_verified(e, u, scratch, budget);
}

c64_exit_kind c64_execute_helper_fast(c64_engine *e, const c64_helper *helper, c64_fault *fault) {
	c64_exit_kind kind = c64_helper_execute_verified(&e->exec, helper, fault);
	if (kind == C64_EXIT_BLOCK)
		e->context.pc.value += 4;
	return kind;
}

c64_report_view c64_execute_helper(c64_engine *e, const c64_helper *helper) {
	c64_guest_pc pc = e->context.pc;
	c64_fault fault = {0};
	c64_exit_kind kind = c64_helper_execute_verified(&e->exec, helper, &fault);
	if (kind == C64_EXIT_BLOCK)
		e->context.pc.value += 4;
	c64_report_view exit =
		c64_boundary(e, kind, (kind == C64_EXIT_BLOCK || kind == C64_EXIT_BRANCH) ? 1u : 0u);
	exit.fault = fault;
	return c64_instruction_exit(exit, pc, helper->word);
}

void c64_interp_set_fp_caps(bool rvv, bool zvfh) {
	c64_fp_set_caps(rvv, zvfh);
}

void c64_interp_crypto(c64_engine *e, uint32_t word, c64_helper_id id) {
	c64_helper h = {
		.id = id,
		.word = word,
		.rd = (uint8_t)(word & 31u),
		.rn = (uint8_t)((word >> 5) & 31u),
		.rm = (uint8_t)((word >> 16) & 31u),
	};
	(void)c64_crypto(&e->exec, &h, nullptr);
}

static c64_report_view interp_step_with_slot(c64_engine *e, c64_guest_pc pc, uint32_t word,
											uint64_t generation, c64_cached_instruction *slot) {
	if (slot->generation != generation || slot->pc.value != pc.value || slot->word != word) {
		c64_arena arena = {.base = slot->storage, .capacity = sizeof(slot->storage)};
		slot->generation = 0;
		c64_status st = c64_lift_word(pc, word, &e->profile, &arena, &slot->translation);
		if (st != C64_OK) {
			c64_exit_kind kind = st == C64_ERR_FORMAT        ? C64_EXIT_EXCEPTION
								: st == C64_ERR_UNSUPPORTED ? C64_EXIT_UNSUPPORTED
															: C64_EXIT_INTERNAL;
			return c64_instruction_exit(c64_boundary(e, kind, 0), pc, word);
		}
		slot->generation = generation;
		slot->pc = pc;
		slot->word = word;
	}
	if (!slot->translation.is_helper)
		return c64_interpret_verified(e, &slot->translation.ir, nullptr, (c64_budget){0});
	return c64_execute_helper(e, &slot->translation.helper);
}

static c64_report_view interp_step_uncached(c64_engine *e, c64_guest_pc pc, uint32_t word) {
	c64_cached_instruction slot = {0};
	return interp_step_with_slot(e, pc, word, 1u, &slot);
}

c64_report_view c64_interp_step(c64_engine *e) {
	if (!e)
		return (c64_report_view){.kind = C64_EXIT_INTERNAL};
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	c64_guest_pc pc = e->context.pc;
	if (e->vm->wall_clock && e->vm->libc_thunk_count > 0) {
		bool is_ifunc = false;
		const c64_thunk_hooks *th = __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE);
		uint16_t tk = c64_thunk_lookup(th, e->vm, pc.value, &is_ifunc);
		bool host = tk >= C64_THUNK_HOST_BASE;
		bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
					(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
		bool math_ok = math && th && th->native_libc &&
						(e->context.fpcr & ~UINT32_C(0x03000000)) == 0 && !c64_vm_strict_fp(e->vm);
		if (!is_ifunc && (host || math_ok)) {
			c64_native_frame nf = {
				.ctx = &e->context,
				.vm = e->vm,
				.bias = e->vm->direct.bias,
				.reservation = &e->reservation,
				.thunk_ret = e->context.x[0],
			};
			const uint64_t *x = e->context.x;
			uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
								: th->native_libc(&nf, x[0], x[1], x[2], tk);
			if (hit) {
				if (!host && !(tk >= C64_LIBM_FIRST && tk <= C64_LIBM_LAST))
					e->context.x[0] = nf.thunk_ret;
				if (host || tk < C64_LIBM_FIRST ||
					(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R))
					c64_vm_mutated(e->vm);
				e->context.pc.value = e->context.x[30];
				return c64_boundary(e, C64_EXIT_BRANCH, 1u);
			}
		}
	}
	c64_fault fault = {0};
	uint32_t word;
	uint64_t generation = 0;
	const c64_vm *vm = e->vm;
	if (vm->direct.mapping && vm->direct.permissions && vm->direct.generations &&
		(pc.value & 3u) == 0 && pc.value < c64_vm_aperture(vm) &&
		(__atomic_load_n(&vm->direct.permissions[pc.value >> 12], __ATOMIC_ACQUIRE) &
		(C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) == (C64_PERM_EXEC | C64_PERM_READ)) {
		memcpy(&word, (const void *)(vm->direct.bias + pc.value), sizeof(word));
		c64_exit_kind fkind = C64_EXIT_BLOCK;
		if (interp_fast_scalar(e, pc.value, word, &fkind))
			return c64_instruction_exit(c64_boundary(e, fkind, 1u), pc, word);
		generation = __atomic_load_n(&vm->direct.generations[pc.value >> 12], __ATOMIC_ACQUIRE);
	} else {
		if (c64_vm_fetch(e->vm, pc.value, &word, &fault) != C64_OK) {
			c64_report_view exit = c64_boundary(e, C64_EXIT_FAULT, 0);
			exit.fault = fault;
			return exit;
		}
		generation = c64_vm_page_generation(e->vm, pc.value);
	}
	if (!e->interp_cache) {
		static_assert(alignof(struct c64_interp_cache) <= alignof(max_align_t));
		e->interp_cache = calloc(1, sizeof(struct c64_interp_cache));
		if (!e->interp_cache)
			return c64_boundary(e, C64_EXIT_INTERNAL, 0);
	}
	c64_cached_instruction *slot = &e->interp_cache->slots[(pc.value >> 2) & 63u];
	return interp_step_with_slot(e, pc, word, generation, slot);
}

c64_report_view c64_interp_run_cold_ex(c64_engine *e, unsigned max_steps,
									const c64_chain_entry *table) {
	if (!e || !max_steps)
		return c64_boundary(e, C64_EXIT_BLOCK, 0);
	if (e->exited)
		return c64_boundary(e, C64_EXIT_PROCESS, 0);
	const c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions)
		return c64_interp_step(e);
	const c64_thunk_hooks *th = nullptr;
	bool check_thunks = vm->wall_clock && __atomic_load_n(&vm->libc_thunk_count, __ATOMIC_ACQUIRE) > 0;
	if (check_thunks)
		th = __atomic_load_n(&vm->thunk_hooks, __ATOMIC_ACQUIRE);
	uint64_t ap = c64_vm_aperture(vm);
	const uint8_t *perms = vm->direct.permissions;
	uintptr_t bias = vm->direct.bias;
	uint64_t cached_pg = UINT64_MAX;
	uint64_t retired = 0;
	unsigned backedges = 0;
	bool check_entry_thunk = check_thunks;
	while (retired < max_steps) {
		uint64_t pc = e->context.pc.value;
		if (check_entry_thunk) {
			check_entry_thunk = false;
			bool is_ifunc = false;
			uint16_t tk = c64_thunk_lookup(th, vm, pc, &is_ifunc);
			if (tk && !is_ifunc && th) {
				bool host = tk >= C64_THUNK_HOST_BASE;
				bool libc_str = tk < C64_LIBM_FIRST;
				bool math = (tk >= C64_LIBM_FIRST && tk <= C64_LIBMVEC_LAST) ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R);
				bool can_run = host ||
								(th->native_libc &&
								(libc_str ||
								(math && (e->context.fpcr & ~UINT32_C(0x03000000)) == 0 &&
									!c64_vm_strict_fp(vm))));
				if (can_run) {
					c64_native_frame nf = {
						.ctx = &e->context,
						.vm = e->vm,
						.bias = bias,
						.reservation = &e->reservation,
						.thunk_ret = e->context.x[0],
					};
					const uint64_t *x = e->context.x;
					uint64_t hit = host ? c64_thunk_dispatch_host(th, &nf, tk)
										: th->native_libc(&nf, x[0], x[1], x[2], tk);
					if (hit) {
						if (!host && !(tk >= C64_LIBM_FIRST && tk <= C64_LIBM_LAST))
							e->context.x[0] = nf.thunk_ret;
						if (host || tk < C64_LIBM_FIRST ||
							(tk >= C64_LIBC_SINCOS && tk <= C64_LIBC_LGAMMAF_R))
							c64_vm_mutated(e->vm);
						e->context.pc.value = e->context.x[30];
						++retired;
						continue;
					}
				}
			}
		}
		if ((pc & 3u) != 0 || pc >= ap) {
			if (retired)
				return c64_boundary(e, C64_EXIT_BLOCK, retired);
			return c64_interp_step(e);
		}
		uint64_t pg = pc >> 12;
		if (pg != cached_pg) {
			uint8_t perm = __atomic_load_n(&perms[pg], __ATOMIC_ACQUIRE);
			if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
				(C64_PERM_EXEC | C64_PERM_READ)) {
				if (retired)
					return c64_boundary(e, C64_EXIT_BLOCK, retired);
				return c64_interp_step(e);
			}
			cached_pg = pg;
		}
		uint32_t word;
		memcpy(&word, (const void *)(bias + pc), sizeof(word));
		if ((word & 0xffe0001fu) == 0xd4000001u) { /* SVC #imm16 */
			e->context.pc.value = pc + 4u;
			c64_report_view exit = c64_boundary(e, C64_EXIT_SYSCALL, retired + 1u);
			exit.svc_immediate = (uint16_t)((word >> 5) & 0xffffu);
			return c64_instruction_exit(exit, (c64_guest_pc){pc}, word);
		}
		c64_exit_kind kind = C64_EXIT_BLOCK;
		if (!interp_fast_scalar(e, pc, word, &kind)) {
			c64_report_view v = e->interp_cache ? c64_interp_step(e)
												: interp_step_uncached(e, (c64_guest_pc){pc}, word);
			retired += v.instructions;
			if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
				v.instructions = retired;
				return v;
			}
			kind = v.kind;
		} else {
			++retired;
		}
		if (kind == C64_EXIT_BRANCH) {
			uint64_t next_pc = e->context.pc.value;
			if (check_thunks && ((word & 0x7c000000u) == 0x14000000u ||
								(word & 0xff9ffc1fu) == 0xd61f0000u))
				check_entry_thunk = true;
			if (next_pc <= pc && ++backedges >= 4u)
				return c64_boundary(e, C64_EXIT_BRANCH, retired);
			if (table && !check_entry_thunk && next_pc <= pc) {
				const c64_chain_entry *set = &table[rv_chain_slot(next_pc)];
				for (unsigned w = 0; w < RV_CHAIN_WAYS; ++w)
					if (set[w].entry && set[w].pc == next_pc)
						return c64_boundary(e, C64_EXIT_BRANCH, retired);
			}
		}
	}
	return c64_boundary(e, C64_EXIT_BLOCK, retired);
}

c64_report_view c64_interp_run_cold(c64_engine *e, unsigned max_steps) {
	return c64_interp_run_cold_ex(e, max_steps, nullptr);
}

c64_report_view c64_interp_run_until(c64_engine *e, uint64_t stop_pc, unsigned max_steps) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions) {
		uint64_t retired = 0;
		for (unsigned step = 0; step < max_steps; ++step) {
			c64_report_view v = c64_interp_step(e);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
		}
		return c64_boundary(e, C64_EXIT_BLOCK, retired);
	}
	uint64_t ap = c64_vm_aperture(vm);
	const uint8_t *perms = vm->direct.permissions;
	uintptr_t bias = vm->direct.bias;
	uint64_t cached_pg = UINT64_MAX;
	uint64_t retired = 0;
	while (retired < max_steps) {
		uint64_t pc = e->context.pc.value;
		if (pc == stop_pc)
			return c64_boundary(e, C64_EXIT_BRANCH, retired);
		if ((pc & 3u) != 0 || pc >= ap) {
			c64_report_view v = c64_interp_step(e);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
			continue;
		}
		uint64_t pg = pc >> 12;
		if (pg != cached_pg) {
			uint8_t perm = __atomic_load_n(&perms[pg], __ATOMIC_ACQUIRE);
			if ((perm & (C64_PERM_EXEC | C64_PERM_READ | C64_PERM_MAY_BUS)) !=
				(C64_PERM_EXEC | C64_PERM_READ)) {
				c64_report_view v = c64_interp_step(e);
				retired += v.instructions;
				if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
					e->context.pc.value == stop_pc) {
					v.instructions = retired;
					return v;
				}
				continue;
			}
			cached_pg = pg;
		}
		uint32_t word;
		memcpy(&word, (const void *)(bias + pc), sizeof(word));
		c64_exit_kind kind = C64_EXIT_BLOCK;
		if (!interp_fast_scalar(e, pc, word, &kind)) {
			c64_report_view v = e->interp_cache ? c64_interp_step(e)
												: interp_step_uncached(e, (c64_guest_pc){pc}, word);
			retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				e->context.pc.value == stop_pc) {
				v.instructions = retired;
				return v;
			}
		} else {
			++retired;
			if (e->context.pc.value == stop_pc)
				return c64_boundary(e, kind, retired);
		}
	}
	return c64_boundary(e, C64_EXIT_BLOCK, retired);
}
