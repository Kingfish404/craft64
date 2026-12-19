#include "isa/aarch64/exec/exec.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc32_tbl[256];
static uint32_t crc32c_tbl[256];
static pthread_once_t crc32_once = PTHREAD_ONCE_INIT;

static void init_crc32_tables(void) {
	for (uint32_t i = 0; i < 256; ++i) {
		uint32_t a = i, b = i;
		for (unsigned k = 0; k < 8; ++k) {
			a = (a >> 1) ^ ((a & 1u) ? 0xedb88320u : 0u);
			b = (b >> 1) ^ ((b & 1u) ? 0x82f63b78u : 0u);
		}
		crc32_tbl[i] = a;
		crc32c_tbl[i] = b;
	}
}

static inline uint64_t pac_strip_data(uint64_t ptr) {
	return (ptr & (UINT64_C(1) << 55)) ? (ptr | UINT64_C(0x007f000000000000))
										: (ptr & ~UINT64_C(0x007f000000000000));
}

static inline uint64_t pac_strip_inst(uint64_t ptr) {
	return (ptr & (UINT64_C(1) << 55)) ? (ptr | UINT64_C(0xffff000000000000))
										: (ptr & UINT64_C(0x0000ffffffffffff));
}

static bool mops_direct_write_ok(c64_vm *vm, uint64_t addr, uint64_t n)
		C64_REQUIRES_SHARED(vm->lock) {
	uint64_t ap = c64_vm_aperture(vm);
	if (vm->remote || !vm->direct.mapping || !vm->direct.permissions || addr >= ap ||
		n > ap - addr)
		return false;
	const uint8_t *perm = vm->direct.permissions;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg)
		if ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE)
			return false;
	if (vm->has_aliased) {
		size_t pos = c64_page_position(vm, first);
		for (uint64_t pg = first; pg <= last; ++pg, ++pos)
			if (pos >= vm->count || vm->pages[pos]->number != pg ||
				c64_page_aliased(vm->pages[pos]))
				return false;
	}
	return true;
}

static bool mops_direct_read_ok(const c64_vm *vm, uint64_t addr, uint64_t n) {
	uint64_t ap = c64_vm_aperture(vm);
	if (vm->remote || !vm->direct.mapping || !vm->direct.permissions || addr >= ap ||
		n > ap - addr)
		return false;
	const uint8_t *perm = vm->direct.permissions;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t pg = first; pg <= last; ++pg)
		if (!(perm[pg] & C64_PERM_READ))
			return false;
	return true;
}

c64_exit_kind c64_system(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	uint64_t value = c64_gpr(c, h->rd);
	switch (h->id) {
	case C64_H_READ_DCZID: {
		unsigned bs = 0;
		for (unsigned n = e->zva_bytes; n > 4; n /= 2)
			++bs;
		c64_set_gpr(c, h->rd, e->zva_bytes ? bs : 0x10u);
		break;
	}
	case C64_H_READ_CTR: c64_set_gpr(c, h->rd, 0x8444c004u); break;
	case C64_H_READ_CNTFRQ: c64_set_gpr(c, h->rd, 1000000000u); break;
	case C64_H_READ_CNTVCT: {
		uint64_t ticks;
		if (e->wall_clock_counter) {
			int64_t seconds;
			uint32_t ns;
			if (!e->host_time || !e->host_time(1, &seconds, &ns))
				return C64_EXIT_INTERNAL;
			ticks = (uint64_t)seconds * UINT64_C(1000000000) + ns;
		} else
			ticks = ++e->virtual_counter;
		c64_set_gpr(c, h->rd, ticks);
		break;
	}
	case C64_H_READ_TLS: c64_set_gpr(c, h->rd, c->tpidr_el0); break;
	case C64_H_READ_TPIDRRO: c64_set_gpr(c, h->rd, c->tpidrro_el0); break;
	case C64_H_READ_CPUID: {
		const char *base_env = getenv("CRAFT64_HWCAP_BASELINE");
		bool baseline = base_env && (!strcmp(base_env, "1") || !strcmp(base_env, "on") ||
									!strcmp(base_env, "true"));
		const char *sve_env = getenv("CRAFT64_HWCAP_SVE");
		bool want_sve =
			sve_env && (!strcmp(sve_env, "1") || !strcmp(sve_env, "on") || !strcmp(sve_env, "true"));
		bool hide_sve = e->wall_clock_counter && !want_sve;
		unsigned crm = (h->word >> 8) & 7u, op2 = (h->word >> 5) & 7u;
		uint64_t id = 0;
		if (crm == 0 && op2 == 0)
			id = 0x410fd400u; /* MIDR_EL1: ARMv9 Neoverse-V1 / Cortex-A710 compatible */
		else if (crm == 4 && op2 == 0)
			id = baseline ? 0 : ((hide_sve ? UINT64_C(0) : (UINT64_C(1) << 32)) | (UINT64_C(1) << 48));
		/* ID_AA64PFR0_EL1: SVE=1 (when advertised), DIT=1 */
		else if (crm == 4 && op2 == 4)
			id = (baseline || hide_sve) ? 0
										: (UINT64_C(1) | (UINT64_C(1) << 20) | (UINT64_C(1) << 44));
		/* ID_AA64ZFR0_EL1: SVEver=1 (SVE2), BF16=1, I8MM=1 */
		else if (crm == 6 && op2 == 0) {
			id = (UINT64_C(2) << 4) | (UINT64_C(1) << 8) | (UINT64_C(1) << 12) |
				(UINT64_C(1) << 16) | (UINT64_C(2) << 20) | (UINT64_C(1) << 28) |
				(UINT64_C(1) << 32) | (UINT64_C(1) << 44);
			if (!baseline)
				id |= (UINT64_C(2) << 52) | (UINT64_C(1) << 60);
		}
		/* ID_AA64ISAR0_EL1: AES=2(PMULL), SHA1=1, SHA2=1, CRC32=1, LSE, RDM=1, SHA3=1, DP=1, TS=2, RNDR=1 */
		else if (crm == 6 && op2 == 1) {
			id = (UINT64_C(1) << 12) | (UINT64_C(1) << 16) |
				((baseline ? UINT64_C(1) : UINT64_C(2)) << 20);
			if (!baseline)
				id |= (UINT64_C(1) << 32) | (UINT64_C(1) << 36) | (UINT64_C(1) << 44) |
					(UINT64_C(1) << 52);
		}
		/* ID_AA64ISAR1_EL1: JSCVT=1, FCMA=1, LRCPC=2, FRINTTS=1, SB=1, BF16=1, I8MM=1 */
		else if (crm == 6 && op2 == 2)
			id = baseline ? 0 : ((UINT64_C(1) << 16) | (UINT64_C(1) << 20));
		/* ID_AA64ISAR2_EL1: MOPS=1, BC=1 (HBC) */
		else if (crm == 7 && op2 == 0)
			id = UINT64_C(0x00000002); /* ID_AA64MMFR0_EL1: 40-bit PA, 4 KiB granule */
		else if (crm == 7 && op2 == 2 && e->wall_clock_counter)
			id = UINT64_C(1) << 32; /* ID_AA64MMFR2_EL1: FEAT_LSE2 (AT=1) */
		c64_set_gpr(c, h->rd, id);
		break;
	}
	case C64_H_READ_DIT: c64_set_gpr(c, h->rd, e->dit ? (UINT64_C(1) << 24) : 0); break;
	case C64_H_WRITE_DIT: e->dit = (value & (UINT64_C(1) << 24)) != 0; break;
	case C64_H_MSR_DIT_IMM: e->dit = ((h->word >> 8) & 1u) != 0; break;
	case C64_H_READ_RNDR: {
		uint8_t buf[8] = {0};
		if (e->host_entropy && e->host_entropy(buf, sizeof(buf), 0) == (int64_t)sizeof(buf)) {
			uint64_t rnd = 0;
			memcpy(&rnd, buf, sizeof(rnd));
			c64_set_gpr(c, h->rd, rnd);
			c->nzcv = 0;
		} else {
			c64_set_gpr(c, h->rd, 0);
			c->nzcv = 0x40000000u;
		}
		break;
	}
	case C64_H_BC_COND: {
		if (c64_condition_holds((c64_condition)(h->word & 15u), c->nzcv)) {
			uint64_t disp = (uint64_t)c64_sign_extend((h->word >> 5) & 0x7ffffu, 19) << 2;
			c->pc.value += disp;
			return C64_EXIT_BRANCH;
		}
		break;
	}
	case C64_H_MOPS_CPY: {
		uint64_t dst = c64_gpr(c, h->rd);
		uint64_t src = c64_gpr(c, h->rm);
		uint64_t n = c64_gpr(c, h->rn);
		unsigned op1 = (h->word >> 22) & 3u;
		bool fwd_only = !(h->word & (1u << 26));
		if (op1 == 0)
			c->nzcv = 0;
		if (!n)
			break;
		bool backward = !fwd_only && dst > src && (dst - src) < n;
		uint64_t ap = c64_vm_aperture(e->vm);
		if (!e->vm->remote && e->vm->direct.mapping && e->vm->direct.permissions &&
			dst < ap && src < ap && n <= ap - dst && n <= ap - src) {
			c64_vm_rdlock(e->vm);
			if (mops_direct_write_ok(e->vm, dst, n) && mops_direct_read_ok(e->vm, src, n)) {
				if (__atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
					c64_vm_rdunlock(e->vm);
					return c64_memory_exit(C64_ERR_OVERFLOW);
				}
				c64_vm_mutated(e->vm);
				uint64_t mut = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
				memmove((void *)(e->vm->direct.bias + dst),
						(const void *)(e->vm->direct.bias + src), (size_t)n);
				if (e->vm->direct.generations) {
					uint64_t first = dst >> 12, last = (dst + n - 1) >> 12;
					for (uint64_t pg = first; pg <= last; ++pg)
						__atomic_store_n(&e->vm->direct.generations[pg], mut, __ATOMIC_RELEASE);
				}
				c64_vm_rdunlock(e->vm);
				if (!backward) {
					c64_set_gpr(c, h->rd, dst + n);
					c64_set_gpr(c, h->rm, src + n);
				}
				c64_set_gpr(c, h->rn, 0);
				break;
			}
			c64_vm_rdunlock(e->vm);
		}
		uint8_t chunk[4096];
		uint64_t rem = n;
		if (backward) {
			while (rem) {
				size_t step = rem > sizeof(chunk) ? sizeof(chunk) : (size_t)rem;
				uint64_t off = rem - step;
				if (c64_vm_read(e->vm, src + off, chunk, step, fault) != C64_OK)
					return C64_EXIT_FAULT;
				c64_status st = c64_vm_write(e->vm, dst + off, chunk, step, fault);
				if (st != C64_OK)
					return c64_memory_exit(st);
				rem -= step;
			}
			c64_set_gpr(c, h->rn, 0);
		} else {
			uint64_t pos = 0;
			while (rem) {
				size_t step = rem > sizeof(chunk) ? sizeof(chunk) : (size_t)rem;
				if (c64_vm_read(e->vm, src + pos, chunk, step, fault) != C64_OK)
					return C64_EXIT_FAULT;
				c64_status st = c64_vm_write(e->vm, dst + pos, chunk, step, fault);
				if (st != C64_OK)
					return c64_memory_exit(st);
				pos += step;
				rem -= step;
			}
			c64_set_gpr(c, h->rd, dst + n);
			c64_set_gpr(c, h->rm, src + n);
			c64_set_gpr(c, h->rn, 0);
		}
		break;
	}
	case C64_H_MOPS_SET: {
		uint64_t dst = c64_gpr(c, h->rd);
		uint64_t n = c64_gpr(c, h->rn);
		uint8_t val = (uint8_t)c64_gpr(c, h->rm);
		unsigned op2 = (h->word >> 12) & 15u;
		if (op2 < 4)
			c->nzcv = 0;
		if (!n)
			break;
		uint64_t ap = c64_vm_aperture(e->vm);
		if (!e->vm->remote && e->vm->direct.mapping && e->vm->direct.permissions &&
			dst < ap && n <= ap - dst) {
			c64_vm_rdlock(e->vm);
			if (mops_direct_write_ok(e->vm, dst, n)) {
				if (__atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED) == UINT64_MAX) {
					c64_vm_rdunlock(e->vm);
					return c64_memory_exit(C64_ERR_OVERFLOW);
				}
				c64_vm_mutated(e->vm);
				uint64_t mut = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
				memset((void *)(e->vm->direct.bias + dst), val, (size_t)n);
				if (e->vm->direct.generations) {
					uint64_t first = dst >> 12, last = (dst + n - 1) >> 12;
					for (uint64_t pg = first; pg <= last; ++pg)
						__atomic_store_n(&e->vm->direct.generations[pg], mut, __ATOMIC_RELEASE);
				}
				c64_vm_rdunlock(e->vm);
				c64_set_gpr(c, h->rd, dst + n);
				c64_set_gpr(c, h->rn, 0);
				break;
			}
			c64_vm_rdunlock(e->vm);
		}
		uint8_t chunk[4096];
		size_t fill = n < sizeof(chunk) ? (size_t)n : sizeof(chunk);
		memset(chunk, val, fill);
		uint64_t pos = 0, rem = n;
		while (rem) {
			size_t step = rem > sizeof(chunk) ? sizeof(chunk) : (size_t)rem;
			c64_status st = c64_vm_write(e->vm, dst + pos, chunk, step, fault);
			if (st != C64_OK)
				return c64_memory_exit(st);
			pos += step;
			rem -= step;
		}
		c64_set_gpr(c, h->rd, dst + n);
		c64_set_gpr(c, h->rn, 0);
		break;
	}
	case C64_H_WRITE_TLS: c->tpidr_el0 = value; break;
	case C64_H_READ_FPCR: c64_set_gpr(c, h->rd, c->fpcr); break;
	case C64_H_WRITE_FPCR:
		if (c->fpcr != (uint32_t)value)
			++c->fp_mode_epoch;
		c->fpcr = (uint32_t)value;
		break;
	case C64_H_READ_FPSR: c64_set_gpr(c, h->rd, c->fpsr); break;
	case C64_H_WRITE_FPSR: c->fpsr = (uint32_t)value; break;
	case C64_H_ZVA: {
		if (!e->zva_bytes)
			return C64_EXIT_EXCEPTION;
		static const uint8_t zeros[2048] = {0};
		uint64_t block = c64_vm_untag(value) & -(uint64_t)e->zva_bytes;
		c64_status status = c64_vm_write(e->vm, block, zeros, e->zva_bytes, fault);
		if (status != C64_OK)
			return c64_memory_exit(status);
		break;
	}
	case C64_H_IVAU: {
		uint64_t uval = c64_vm_untag(value);
		if (c64_vm_probe(e->vm, uval, 1, C64_ACCESS_READ, 1, fault) != C64_OK)
			return C64_EXIT_FAULT;
		++c->invalidation_epoch;
		uint64_t pg = uval / C64_PAGE_SIZE;
		c64_page *p = c64_translate_page(e->vm, pg);
		if (p && __atomic_exchange_n(&p->translated, false, __ATOMIC_SEQ_CST))
			c64_vm_bump_code_epoch(e->vm, pg, pg);
		break;
	}
	case C64_H_CVAU:
	case C64_H_CVAC:
	case C64_H_CIVAC:
		if (c64_vm_probe(e->vm, value, 1, C64_ACCESS_READ, 1, fault) != C64_OK)
			return C64_EXIT_FAULT;
		++c->invalidation_epoch;
		break;
	case C64_H_LDR_LITERAL: {
		uint8_t data[8];
		c64_status st = c64_vm_read(e->vm, c->pc.value + h->offset, data, h->size, fault);
		if (st != C64_OK)
			return c64_memory_exit(st);
		uint64_t loaded = h->size == 4 ? c64_load_le32(data) : c64_load_le64(data);
		if (h->word >> 31)
			loaded = c64_sign_extend(loaded, 32);
		c64_set_gpr(c, h->rd, loaded);
		break;
	}
	case C64_H_READ_NZCV: c64_set_gpr(c, h->rd, c->nzcv); break;
	case C64_H_WRITE_NZCV: c->nzcv = (uint32_t)value & 0xf0000000u; break;
	case C64_H_BRK: return C64_EXIT_BREAKPOINT;
	case C64_H_HINT:
	case C64_H_PRFM_REG:
	case C64_H_PRFUM:
	case C64_H_PRFM_LITERAL:
		break;
	case C64_H_DMB:
	case C64_H_DSB:
	case C64_H_ISB:
	case C64_H_SB:
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		break;
	case C64_H_CLS: {
		bool wide = (h->word >> 31) != 0;
		uint64_t x = c64_gpr(c, h->rn);
		unsigned res;
		if (wide) {
			uint64_t diff = x ^ (uint64_t)((int64_t)x >> 63);
			res = diff ? (unsigned)__builtin_clzll(diff) - 1u : 63u;
		} else {
			uint32_t x32 = (uint32_t)x;
			uint32_t diff = x32 ^ (uint32_t)((int32_t)x32 >> 31);
			res = diff ? (unsigned)__builtin_clz(diff) - 1u : 31u;
		}
		c64_set_gpr(c, h->rd, res);
		break;
	}
	case C64_H_CFINV:
		c->nzcv ^= 1u << 29;
		break;
	case C64_H_AXFLAG: {
		uint32_t z = (c->nzcv >> 30) & 1u, carry = (c->nzcv >> 29) & 1u, v = (c->nzcv >> 28) & 1u;
		c->nzcv = ((z | v) << 30) | ((carry & (v ^ 1u)) << 29);
		break;
	}
	case C64_H_XAFLAG: {
		uint32_t z = (c->nzcv >> 30) & 1u, carry = (c->nzcv >> 29) & 1u;
		uint32_t n = (carry ^ 1u) & (z ^ 1u);
		uint32_t nz = z & carry;
		uint32_t nc = carry | z;
		uint32_t nv = (carry ^ 1u) & z;
		c->nzcv = (n << 31) | (nz << 30) | (nc << 29) | (nv << 28);
		break;
	}
	case C64_H_RMIF: {
		uint64_t x = c64_gpr(c, h->rn);
		unsigned ror = (h->word >> 15) & 63u;
		uint64_t rot = ror ? ((x >> ror) | (x << (64u - ror))) : x;
		uint32_t mask4 = (h->word & 15u) << 28;
		c->nzcv = (c->nzcv & ~mask4) | (((uint32_t)(rot & 15u) << 28) & mask4);
		break;
	}
	case C64_H_SETF: {
		uint32_t x = (uint32_t)c64_gpr(c, h->rn);
		bool f16 = (h->word & (1u << 14)) != 0;
		unsigned bits = f16 ? 16u : 8u;
		uint32_t low = x & ((1u << bits) - 1u);
		uint32_t n = (x >> (bits - 1u)) & 1u;
		uint32_t z = low == 0 ? 1u : 0u;
		uint32_t v = ((x >> (bits - 1u)) ^ (x >> bits)) & 1u;
		c->nzcv = (c->nzcv & (1u << 29)) | (n << 31) | (z << 30) | (v << 28);
		break;
	}
	case C64_H_ADC:
	case C64_H_ADCS:
	case C64_H_SBC:
	case C64_H_SBCS: {
		bool wide = (h->word >> 31) != 0;
		bool sub = h->id == C64_H_SBC || h->id == C64_H_SBCS;
		bool set = h->id == C64_H_ADCS || h->id == C64_H_SBCS;
		uint64_t mask = wide ? UINT64_MAX : UINT32_MAX;
		uint64_t a = c64_gpr(c, h->rn) & mask;
		uint64_t b = (sub ? ~c64_gpr(c, h->rm) : c64_gpr(c, h->rm)) & mask;
		uint64_t cin = (c->nzcv >> 29) & 1u;
		uint64_t ab = a + b;
		uint64_t sum = ab + cin;
		uint64_t res = sum & mask;
		c64_set_gpr(c, h->rd, res);
		if (set) {
			unsigned shift = wide ? 63u : 31u;
			uint32_t n = (uint32_t)((res >> shift) & 1u);
			uint32_t z = res == 0 ? 1u : 0u;
			uint32_t carry = wide ? (uint32_t)((ab < a) || (sum < ab))
									: (uint32_t)(sum >> 32);
			uint32_t ovf = (uint32_t)((((~(a ^ b)) & (a ^ res)) >> shift) & 1u);
			c->nzcv = (n << 31) | (z << 30) | (carry << 29) | (ovf << 28);
		}
		break;
	}
	case C64_H_CRC32: {
		pthread_once(&crc32_once, init_crc32_tables);
		uint32_t acc = (uint32_t)c64_gpr(c, h->rn);
		uint64_t data = c64_gpr(c, h->rm);
		const uint32_t *tbl = (h->word & (1u << 12)) ? crc32c_tbl : crc32_tbl;
		unsigned nbytes = 1u << ((h->word >> 10) & 3u);
		for (unsigned i = 0; i < nbytes; ++i)
			acc = (acc >> 8) ^ tbl[(acc ^ (uint32_t)(data >> (8u * i))) & 0xffu];
		c64_set_gpr(c, h->rd, acc);
		break;
	}
	case C64_H_PAC_REG: {
		/* Stage 2 compatible PAC stripping: PAC* keeps canonical pointer, AUT* strips tag. */
		unsigned op = (h->word >> 10) & 7u;
		bool is_data = (op & 2u) != 0;
		c64_set_gpr(c, h->rd, is_data ? pac_strip_data(value) : pac_strip_inst(value));
		break;
	}
	case C64_H_XPAC_REG: {
		bool is_data = (h->word & (1u << 10)) != 0;
		c64_set_gpr(c, h->rd, is_data ? pac_strip_data(value) : pac_strip_inst(value));
		break;
	}
	case C64_H_PACGA: {
		uint64_t a = c64_gpr(c, h->rn);
		uint64_t b = (h->rm == 31) ? c->sp : c64_gpr(c, h->rm);
		uint64_t tag = (a ^ (b * UINT64_C(0x9e3779b97f4a7c15))) & UINT64_C(0xffffffff00000000);
		c64_set_gpr(c, h->rd, tag);
		break;
	}
	case C64_H_PAC_BR: {
		uint64_t target = pac_strip_inst(c64_gpr(c, h->rn));
		if (h->word & (1u << 21))
			c->x[30] = c->pc.value + 4;
		c->pc.value = target;
		return C64_EXIT_BRANCH;
	}
	case C64_H_PAC_RET: {
		c->pc.value = pac_strip_inst(c->x[30]);
		return C64_EXIT_BRANCH;
	}
	case C64_H_LDRAA: {
		uint64_t raw_base = (h->rn == 31) ? c->sp : c64_gpr(c, h->rn);
		uint64_t base = pac_strip_data(raw_base);
		uint64_t addr = base + h->offset;
		uint8_t buf[8] = {0};
		if (c64_vm_read(e->vm, addr, buf, sizeof(buf), fault) != C64_OK)
			return C64_EXIT_FAULT;
		c64_set_gpr(c, h->rd, c64_load_le64(buf));
		if (h->word & (1u << 11)) {
			if (h->rn == 31)
				c->sp = addr;
			else
				c64_set_gpr(c, h->rn, addr);
		}
		break;
	}
	default: return C64_EXIT_INTERNAL;
	}
	return C64_EXIT_BLOCK;
}
