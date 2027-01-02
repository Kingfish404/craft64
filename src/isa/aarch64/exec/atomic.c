#include "isa/aarch64/exec/exec.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"

/* Clang cannot match the two conditional lock operations on threaded. */
static void warm_atomic_page(c64_exec_state *e, uint64_t addr, unsigned size, bool threaded)
		C64_NO_THREAD_SAFETY_ANALYSIS {
	if (!e->on_hi_tlb_fill || addr < c64_vm_aperture(e->vm) ||
		(addr & (C64_PAGE_SIZE - 1)) + size > C64_PAGE_SIZE)
		return;
	if (threaded)
		c64_vm_rdlock(e->vm);
	c64_page *page = c64_translate_page(e->vm, addr / C64_PAGE_SIZE);
	if (page)
		e->on_hi_tlb_fill(e->hook_opaque, page, threaded);
	if (threaded)
		c64_vm_rdunlock(e->vm);
}

/* GCC 16 can compare the sign-extended lr.w result to the original 64-bit
	register even when the builtin's expected value was cast to uint32_t.
	Materialize the word before passing a guest register or reservation to it. */
static inline uint64_t atomic_expected(uint64_t value, size_t size) {
#if defined(__riscv) && __riscv_xlen == 64
	if (size == 4)
		__asm__("sext.w %0, %1" : "=r"(value) : "r"(value));
#else
	(void)size;
#endif
	return value;
}

/* Perform a real host atomic operation on an aligned guest backing address when
	multiple guest threads share this address space. */
#define ATOMIC_DISPATCH(T, ST, ptr, op, rt, rs, exp, ok_out)                                       \
	do {                                                                                           \
		T *_p = (T *)(void *)(ptr);                                                                \
		switch (op) {                                                                              \
		case C64_H_LDXR:                                                                           \
		case C64_H_LDAXR:                                                                          \
		case C64_H_LDAR:                                                                           \
		case C64_H_LDAPR:                                                                          \
		case C64_H_LDAPUR:                                                                         \
		case C64_H_LDAPURS: old = __atomic_load_n(_p, __ATOMIC_SEQ_CST); break;                    \
		case C64_H_STLR:                                                                           \
		case C64_H_STLUR: __atomic_store_n(_p, (T)(rt), __ATOMIC_SEQ_CST); break;                  \
		case C64_H_STXR:                                                                           \
		case C64_H_STLXR: {                                                                        \
			T _e = (T)atomic_expected(exp, sizeof(T));                                              \
			(ok_out) = __atomic_compare_exchange_n(_p, &_e, (T)(rt), false, __ATOMIC_SEQ_CST,      \
													__ATOMIC_SEQ_CST);                              \
			break;                                                                                 \
		}                                                                                          \
		case C64_H_CAS: {                                                                          \
			T _e = (T)atomic_expected(rs, sizeof(T));                                               \
			__atomic_compare_exchange_n(_p, &_e, (T)(rt), false, __ATOMIC_SEQ_CST,                 \
										__ATOMIC_SEQ_CST);                                         \
			old = _e;                                                                              \
			break;                                                                                 \
		}                                                                                          \
		case C64_H_LDADD: old = __atomic_fetch_add(_p, (T)(rs), __ATOMIC_SEQ_CST); break;          \
		case C64_H_LDCLR: old = __atomic_fetch_and(_p, (T)~(rs), __ATOMIC_SEQ_CST); break;         \
		case C64_H_LDEOR: old = __atomic_fetch_xor(_p, (T)(rs), __ATOMIC_SEQ_CST); break;          \
		case C64_H_LDSET: old = __atomic_fetch_or(_p, (T)(rs), __ATOMIC_SEQ_CST); break;           \
		case C64_H_SWP: {                                                                          \
			if (sizeof(T) < 4) {                                                                   \
				/* GCC 14 RV64GC omits masking upper bits in sub-word __atomic_exchange_n;         \
					use a CAS loop whose expander masks both expected and replacement lanes. */     \
				T _cur = __atomic_load_n(_p, __ATOMIC_RELAXED);                                    \
				T _rep = (T)(rs);                                                                  \
				while (!__atomic_compare_exchange_n(_p, &_cur, _rep, true, __ATOMIC_SEQ_CST,       \
													__ATOMIC_RELAXED))                             \
					;                                                                              \
				old = _cur;                                                                        \
			} else {                                                                               \
				old = __atomic_exchange_n(_p, (T)(rs), __ATOMIC_SEQ_CST);                          \
			}                                                                                      \
			break;                                                                                 \
		}                                                                                          \
		case C64_H_LDSMAX:                                                                         \
		case C64_H_LDSMIN:                                                                         \
		case C64_H_LDUMAX:                                                                         \
		case C64_H_LDUMIN: {                                                                       \
			T _cur = __atomic_load_n(_p, __ATOMIC_RELAXED);                                        \
			T _rhs = (T)(rs);                                                                      \
			for (;;) {                                                                             \
				T _next = _cur;                                                                    \
				if ((op) == C64_H_LDSMAX)                                                          \
					_next = (ST)_cur > (ST)_rhs ? _cur : _rhs;                                     \
				else if ((op) == C64_H_LDSMIN)                                                     \
					_next = (ST)_cur < (ST)_rhs ? _cur : _rhs;                                     \
				else if ((op) == C64_H_LDUMAX)                                                     \
					_next = _cur > _rhs ? _cur : _rhs;                                             \
				else                                                                               \
					_next = _cur < _rhs ? _cur : _rhs;                                             \
				if (__atomic_compare_exchange_n(_p, &_cur, _next, true, __ATOMIC_SEQ_CST,          \
												__ATOMIC_RELAXED))                                 \
					break;                                                                         \
			}                                                                                      \
			old = _cur;                                                                            \
			break;                                                                                 \
		}                                                                                          \
		default: break;                                                                            \
		}                                                                                          \
	} while (0)

/* Guest threads run in parallel, so every access uses a real host atomic on
	the guest backing bytes. An exclusive pair is a value-based
	compare-and-exchange: STXR succeeds if the location still holds the value
	LDXR observed. This permits an intervening ABA store that an AArch64
	monitor would reject, the same trade-off made by other user-mode
	translators. A lock-free algorithm that depends on detecting ABA by
	exclusive monitors alone must use counted pointers, as it must under
	LDXR/STXR on implementations with a global monitor of coarse granularity. */
static uint64_t atomic_extend(const c64_helper *h, uint64_t val, unsigned size) {
	if (h->id != C64_H_LDAPURS)
		return val;
	val = c64_sign_extend(val, 8u * size);
	return (h->word & (1u << 22)) ? (uint32_t)val : val;
}

static c64_exit_kind atomic_threaded(c64_exec_state *e, const c64_helper *h, uint64_t addr,
									unsigned size, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	uint64_t rt = c64_gpr(c, h->rd), rs = c64_gpr(c, h->rm);
	bool load = h->id == C64_H_LDXR || h->id == C64_H_LDAXR || h->id == C64_H_LDAR ||
				h->id == C64_H_LDAPR || h->id == C64_H_LDAPUR || h->id == C64_H_LDAPURS;
	bool sc = h->id == C64_H_STXR || h->id == C64_H_STLXR;
	bool rmw = h->id == C64_H_CAS || h->id == C64_H_LDADD || h->id == C64_H_LDCLR ||
				h->id == C64_H_LDEOR || h->id == C64_H_LDSET || h->id == C64_H_SWP ||
				h->id == C64_H_LDSMAX || h->id == C64_H_LDSMIN || h->id == C64_H_LDUMAX ||
				h->id == C64_H_LDUMIN;
	uint64_t expected = 0;
	if (sc) {
		bool match = e->reservation.size == size && c->exclusive_address == addr;
		expected = e->reservation.value;
		c64_reservation_clear(&e->reservation);
		if (!match) {
			c64_set_gpr(c, h->rm, 1);
			return C64_EXIT_BLOCK;
		}
	}
	c64_access access = load ? C64_ACCESS_READ : C64_ACCESS_WRITE;
	bool lse2_relaxed =
		h->id == C64_H_LDAPUR || h->id == C64_H_LDAPURS || h->id == C64_H_STLUR ||
		((h->id == C64_H_LDAR || h->id == C64_H_LDAPR || h->id == C64_H_STLR) && e->wall_clock_counter);
	unsigned align = lse2_relaxed ? 1u : size;
	c64_vm *vm = e->vm;
	if (lse2_relaxed && (addr & (size - 1)) != 0) {
		/* FEAT_LSE2 / FEAT_LRCPC2 permit unaligned accesses without Alignment fault. */
		uint8_t bytes[8] = {0};
		if (load) {
			if (c64_vm_read(vm, addr, bytes, size, fault) != C64_OK) {
				fault->access = access;
				return C64_EXIT_FAULT;
			}
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			c64_set_gpr(c, h->rd, atomic_extend(h, c64_load_le64(bytes), size));
		} else {
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			c64_store_le64(bytes, rt);
			c64_status st = c64_vm_write(vm, addr, bytes, size, fault);
			if (st != C64_OK)
				return c64_memory_exit(st);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			c64_reservation_clear(&e->reservation);
		}
		warm_atomic_page(e, addr, size, true);
		return C64_EXIT_BLOCK;
	}
	c64_vm_rdlock(vm);
	uint8_t *host = nullptr;
	c64_page *page = nullptr;
	if (!vm->remote && vm->direct.mapping && (addr % align) == 0 &&
		(load || !vm->has_aliased)) {
		uint64_t ap = c64_vm_aperture(vm);
		uint8_t req = (uint8_t)(load ? C64_PERM_READ : C64_PERM_WRITE);
		uint8_t check = (uint8_t)(req | C64_PERM_MAY_BUS | (load ? 0u : C64_PERM_EXEC));
		if (addr < ap && size <= ap - addr && vm->direct.permissions) {
			if ((vm->direct.permissions[addr >> 12] & check) == req)
				host = (uint8_t *)(vm->direct.bias + addr);
		} else if (addr >= ap && !e->on_hi_tlb_fill) {
			uint64_t slot = addr >> C64_HI_WIN_SHIFT;
			uint8_t *whost = nullptr;
			const uint8_t *wperm = nullptr;
			if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
				uint64_t off = addr - (slot << C64_HI_WIN_SHIFT);
				if ((wperm[off >> 12] & check) == req)
					host = whost + off;
			}
		}
	}
	if (!host) {
		c64_status st = c64_vm_probe_locked(vm, addr, size, access, align, fault);
		if (st != C64_OK) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		page = c64_translate_page(vm, addr / C64_PAGE_SIZE);
		if (!load && !c64_page_materialize(vm, page)) {
			c64_vm_rdunlock(vm);
			return c64_memory_exit(C64_ERR_NOMEM);
		}
		if (!c64_vm_probe_bus_locked(vm, page, addr, size, access, fault)) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		if (addr >= c64_vm_aperture(vm) && e->on_hi_tlb_fill)
			e->on_hi_tlb_fill(e->hook_opaque, page, true);
		host = c64_page_data(vm, page) + addr % C64_PAGE_SIZE;
	}
	uint64_t old = 0;
	bool ok = true;
	switch (size) {
	case 1: ATOMIC_DISPATCH(uint8_t, int8_t, host, h->id, rt, rs, expected, ok); break;
	case 2: ATOMIC_DISPATCH(uint16_t, int16_t, host, h->id, rt, rs, expected, ok); break;
	case 4: ATOMIC_DISPATCH(uint32_t, int32_t, host, h->id, rt, rs, expected, ok); break;
	case 8: ATOMIC_DISPATCH(uint64_t, int64_t, host, h->id, rt, rs, expected, ok); break;
	default: c64_vm_rdunlock(vm); return C64_EXIT_INTERNAL;
	}
	if (load) {
		if (h->id != C64_H_LDAR && h->id != C64_H_LDAPR &&
			h->id != C64_H_LDAPUR && h->id != C64_H_LDAPURS) {
			e->reservation.size = size;
			e->reservation.value = old;
			e->reservation.epoch = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
			c->exclusive_address = addr;
		}
		c64_set_gpr(c, h->rd, atomic_extend(h, old, size));
	} else {
		bool stored = ok && (h->id != C64_H_CAS || old == (rs & c64_low_mask(8 * size)));
		/* Only code pages and multiply mapped file pages have observers of
			their version: translations and alias rings. */
		if (stored && page && ((page->permissions & C64_PERM_EXEC) || c64_page_aliased(page))) {
			c64_vm_mutated(vm);
			c64_vm_publish_write(vm, page, __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED));
		}
		c64_reservation_clear(&e->reservation);
		if (sc)
			c64_set_gpr(c, h->rm, ok ? 0u : 1u);
		if (rmw)
			c64_set_gpr(c, h->id == C64_H_CAS ? h->rm : h->rd, old);
	}
	c64_vm_rdunlock(vm);
	return C64_EXIT_BLOCK;
}

static pthread_mutex_t casp128_lock = PTHREAD_MUTEX_INITIALIZER;

static c64_exit_kind casp_exec(c64_exec_state *e, const c64_helper *h, uint64_t addr,
								unsigned size, bool threaded, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	uint64_t rs0 = c64_gpr(c, h->rm), rs1 = c64_gpr(c, h->rm + 1);
	uint64_t rt0 = c64_gpr(c, h->rd), rt1 = c64_gpr(c, h->rd + 1);
	c64_vm *vm = e->vm;
	if (threaded) {
		c64_vm_rdlock(vm);
		if (c64_vm_probe_locked(vm, addr, size, C64_ACCESS_WRITE, size, fault) != C64_OK) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		c64_page *page = c64_translate_page(vm, addr / C64_PAGE_SIZE);
		if (!c64_page_materialize(vm, page)) {
			c64_vm_rdunlock(vm);
			return c64_memory_exit(C64_ERR_NOMEM);
		}
		if (!c64_vm_probe_bus_locked(vm, page, addr, size, C64_ACCESS_WRITE, fault)) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		uint8_t *host = c64_page_data(vm, page) + addr % C64_PAGE_SIZE;
		bool stored = false;
		uint64_t old0 = 0, old1 = 0;
		if (size == 8) {
			uint64_t exp = (rs0 & UINT32_MAX) | ((rs1 & UINT32_MAX) << 32);
			uint64_t rep = (rt0 & UINT32_MAX) | ((rt1 & UINT32_MAX) << 32);
			stored = __atomic_compare_exchange_n((uint64_t *)(void *)host, &exp, rep, false,
												__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
			old0 = exp & UINT32_MAX;
			old1 = exp >> 32;
		} else {
			uint64_t *p = (uint64_t *)(void *)host;
			pthread_mutex_lock(&casp128_lock);
			old0 = __atomic_load_n(&p[0], __ATOMIC_SEQ_CST);
			old1 = __atomic_load_n(&p[1], __ATOMIC_SEQ_CST);
			if (old0 == rs0 && old1 == rs1) {
				__atomic_store_n(&p[0], rt0, __ATOMIC_SEQ_CST);
				__atomic_store_n(&p[1], rt1, __ATOMIC_SEQ_CST);
				stored = true;
			}
			pthread_mutex_unlock(&casp128_lock);
		}
		if (stored && page && ((page->permissions & C64_PERM_EXEC) || c64_page_aliased(page))) {
			c64_vm_mutated(vm);
			c64_vm_publish_write(vm, page, __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED));
		}
		c64_reservation_clear(&e->reservation);
		c64_set_gpr(c, h->rm, old0);
		c64_set_gpr(c, h->rm + 1, old1);
		c64_vm_rdunlock(vm);
		return C64_EXIT_BLOCK;
	}
	if (c64_vm_probe(vm, addr, size, C64_ACCESS_WRITE, size, fault) != C64_OK)
		return C64_EXIT_FAULT;
	uint8_t bytes[16] = {0};
	if (c64_vm_read(vm, addr, bytes, size, fault) != C64_OK) {
		fault->access = C64_ACCESS_WRITE;
		return C64_EXIT_FAULT;
	}
	uint64_t old0, old1;
	bool match;
	if (size == 8) {
		old0 = c64_load_le32(bytes);
		old1 = c64_load_le32(bytes + 4);
		match = old0 == (rs0 & UINT32_MAX) && old1 == (rs1 & UINT32_MAX);
		if (match) {
			c64_store_le32(bytes, (uint32_t)rt0);
			c64_store_le32(bytes + 4, (uint32_t)rt1);
		}
	} else {
		old0 = c64_load_le64(bytes);
		old1 = c64_load_le64(bytes + 8);
		match = old0 == rs0 && old1 == rs1;
		if (match) {
			c64_store_le64(bytes, rt0);
			c64_store_le64(bytes + 8, rt1);
		}
	}
	if (match) {
		c64_status status = c64_vm_write(vm, addr, bytes, size, fault);
		if (status != C64_OK)
			return c64_memory_exit(status);
	}
	c64_reservation_clear(&e->reservation);
	c64_set_gpr(c, h->rm, old0);
	c64_set_gpr(c, h->rm + 1, old1);
	return C64_EXIT_BLOCK;
}

enum { C64_RES_PAIR = 0x100u };

static c64_exit_kind pair_excl_exec(c64_exec_state *e, const c64_helper *h, uint64_t addr,
									unsigned size, bool threaded, c64_fault *fault) {
	c64_guest_context *c = &e->context;
	c64_vm *vm = e->vm;
	if (h->id == C64_H_LDXP) {
		uint64_t lo = 0, hi = 0;
		if (threaded) {
			c64_vm_rdlock(vm);
			if (c64_vm_probe_locked(vm, addr, size, C64_ACCESS_READ, size, fault) != C64_OK) {
				c64_vm_rdunlock(vm);
				return C64_EXIT_FAULT;
			}
			c64_page *page = c64_translate_page(vm, addr / C64_PAGE_SIZE);
			if (!c64_vm_probe_bus_locked(vm, page, addr, size, C64_ACCESS_READ, fault)) {
				c64_vm_rdunlock(vm);
				return C64_EXIT_FAULT;
			}
			uint8_t *host = c64_page_data(vm, page) + addr % C64_PAGE_SIZE;
			if (size == 8) {
				uint64_t v = __atomic_load_n((uint64_t *)(void *)host, __ATOMIC_SEQ_CST);
				lo = v & UINT32_MAX;
				hi = v >> 32;
			} else {
				uint64_t *p = (uint64_t *)(void *)host;
				pthread_mutex_lock(&casp128_lock);
				lo = __atomic_load_n(&p[0], __ATOMIC_SEQ_CST);
				hi = __atomic_load_n(&p[1], __ATOMIC_SEQ_CST);
				pthread_mutex_unlock(&casp128_lock);
			}
			e->reservation.size = size | C64_RES_PAIR;
			e->reservation.value = lo;
			e->reservation.value2 = hi;
			e->reservation.epoch = __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED);
			c->exclusive_address = addr;
			c64_vm_rdunlock(vm);
		} else {
			if (c64_vm_probe(vm, addr, size, C64_ACCESS_READ, size, fault) != C64_OK)
				return C64_EXIT_FAULT;
			uint8_t bytes[16] = {0};
			if (c64_vm_read(vm, addr, bytes, size, fault) != C64_OK) {
				fault->access = C64_ACCESS_READ;
				return C64_EXIT_FAULT;
			}
			if (size == 8) {
				lo = c64_load_le32(bytes);
				hi = c64_load_le32(bytes + 4);
			} else {
				lo = c64_load_le64(bytes);
				hi = c64_load_le64(bytes + 8);
			}
			e->reservation.size = size | C64_RES_PAIR;
			e->reservation.value = lo;
			e->reservation.value2 = hi;
			e->reservation.epoch = vm->mutation;
			c->exclusive_address = addr;
		}
		c64_set_gpr(c, h->rd, lo);
		c64_set_gpr(c, h->ra, hi);
		return C64_EXIT_BLOCK;
	}
	/* C64_H_STXP / STLXP */
	uint64_t rt0 = c64_gpr(c, h->rd), rt1 = c64_gpr(c, h->ra);
	bool match = e->reservation.size == (size | C64_RES_PAIR) && c->exclusive_address == addr &&
				(threaded || e->reservation.epoch == vm->mutation);
	uint64_t exp0 = e->reservation.value, exp1 = e->reservation.value2;
	c64_reservation_clear(&e->reservation);
	if (!match) {
		c64_set_gpr(c, h->rm, 1);
		return C64_EXIT_BLOCK;
	}
	if (threaded) {
		c64_vm_rdlock(vm);
		if (c64_vm_probe_locked(vm, addr, size, C64_ACCESS_WRITE, size, fault) != C64_OK) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		c64_page *page = c64_translate_page(vm, addr / C64_PAGE_SIZE);
		if (!c64_page_materialize(vm, page)) {
			c64_vm_rdunlock(vm);
			return c64_memory_exit(C64_ERR_NOMEM);
		}
		if (!c64_vm_probe_bus_locked(vm, page, addr, size, C64_ACCESS_WRITE, fault)) {
			c64_vm_rdunlock(vm);
			return C64_EXIT_FAULT;
		}
		uint8_t *host = c64_page_data(vm, page) + addr % C64_PAGE_SIZE;
		bool ok = false;
		if (size == 8) {
			uint64_t exp = (exp0 & UINT32_MAX) | ((exp1 & UINT32_MAX) << 32);
			uint64_t rep = (rt0 & UINT32_MAX) | ((rt1 & UINT32_MAX) << 32);
			ok = __atomic_compare_exchange_n((uint64_t *)(void *)host, &exp, rep, false,
											__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		} else {
			uint64_t *p = (uint64_t *)(void *)host;
			pthread_mutex_lock(&casp128_lock);
			uint64_t cur0 = __atomic_load_n(&p[0], __ATOMIC_SEQ_CST);
			uint64_t cur1 = __atomic_load_n(&p[1], __ATOMIC_SEQ_CST);
			if (cur0 == exp0 && cur1 == exp1) {
				__atomic_store_n(&p[0], rt0, __ATOMIC_SEQ_CST);
				__atomic_store_n(&p[1], rt1, __ATOMIC_SEQ_CST);
				ok = true;
			}
			pthread_mutex_unlock(&casp128_lock);
		}
		if (ok && ((page->permissions & C64_PERM_EXEC) || c64_page_aliased(page))) {
			c64_vm_mutated(vm);
			c64_vm_publish_write(vm, page, __atomic_load_n(&vm->mutation, __ATOMIC_RELAXED));
		}
		c64_set_gpr(c, h->rm, ok ? 0u : 1u);
		c64_vm_rdunlock(vm);
		return C64_EXIT_BLOCK;
	}
	if (c64_vm_probe(vm, addr, size, C64_ACCESS_WRITE, size, fault) != C64_OK)
		return C64_EXIT_FAULT;
	uint8_t bytes[16] = {0};
	if (size == 8) {
		c64_store_le32(bytes, (uint32_t)rt0);
		c64_store_le32(bytes + 4, (uint32_t)rt1);
	} else {
		c64_store_le64(bytes, rt0);
		c64_store_le64(bytes + 8, rt1);
	}
	c64_status st = c64_vm_write(vm, addr, bytes, size, fault);
	if (st != C64_OK)
		return c64_memory_exit(st);
	c64_set_gpr(c, h->rm, 0);
	return C64_EXIT_BLOCK;
}

c64_exit_kind c64_atomic(c64_exec_state *e, const c64_helper *h, c64_fault *fault) {
	if (h->id == C64_H_CLREX) {
		c64_reservation_clear(&e->reservation);
		return C64_EXIT_BLOCK;
	}
	c64_guest_context *c = &e->context;
	bool unscaled = h->id == C64_H_LDAPUR || h->id == C64_H_LDAPURS || h->id == C64_H_STLUR;
	uint64_t addr = c64_vm_untag(*c64_base_reg(c, h->rn) + (unscaled ? h->offset : 0));
	unsigned size = h->size;
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	if (h->id == C64_H_CASP)
		return casp_exec(e, h, addr, size, threaded, fault);
	if (h->id == C64_H_LDXP || h->id == C64_H_STXP)
		return pair_excl_exec(e, h, addr, size, threaded, fault);
	if (threaded)
		return atomic_threaded(e, h, addr, size, fault);
	uint64_t rt = c64_gpr(c, h->rd), rs = c64_gpr(c, h->rm);
	uint8_t bytes[8] = {0};
	bool load = h->id == C64_H_LDXR || h->id == C64_H_LDAXR || h->id == C64_H_LDAR ||
				h->id == C64_H_LDAPR || h->id == C64_H_LDAPUR || h->id == C64_H_LDAPURS;
	bool sc = h->id == C64_H_STXR || h->id == C64_H_STLXR;
	if (sc) {
		bool match = e->reservation.size == size && c->exclusive_address == addr &&
					e->reservation.epoch == e->vm->mutation;
		c64_reservation_clear(&e->reservation);
		if (!match) {
			c64_set_gpr(c, h->rm, 1);
			return C64_EXIT_BLOCK;
		}
	}
	c64_access access = load ? C64_ACCESS_READ : C64_ACCESS_WRITE;
	unsigned align =
		(unscaled || ((h->id == C64_H_LDAR || h->id == C64_H_LDAPR || h->id == C64_H_STLR) && e->wall_clock_counter))
			? 1u
			: size;
	if (c64_vm_probe(e->vm, addr, size, access, align, fault) != C64_OK)
		return C64_EXIT_FAULT;
	warm_atomic_page(e, addr, size, false);
	bool rmw = h->id == C64_H_CAS || h->id == C64_H_LDADD || h->id == C64_H_LDCLR ||
				h->id == C64_H_LDEOR || h->id == C64_H_LDSET || h->id == C64_H_SWP ||
				h->id == C64_H_LDSMAX || h->id == C64_H_LDSMIN || h->id == C64_H_LDUMAX ||
				h->id == C64_H_LDUMIN;
	if ((load || rmw) && c64_vm_read(e->vm, addr, bytes, size, fault) != C64_OK) {
		fault->access = access;
		return C64_EXIT_FAULT;
	}
	uint64_t old = c64_load_le64(bytes);
	if (load) {
		if (h->id != C64_H_LDAR && h->id != C64_H_LDAPR &&
			h->id != C64_H_LDAPUR && h->id != C64_H_LDAPURS) {
			e->reservation.size = size;
			e->reservation.value = old;
			e->reservation.epoch = e->vm->mutation;
			c->exclusive_address = addr;
		}
		c64_set_gpr(c, h->rd, atomic_extend(h, old, size));
	} else {
		uint64_t mask = c64_low_mask(8 * size);
		bool store = h->id != C64_H_CAS || old == (rs & mask);
		if (store) {
			uint64_t value = rt;
			if (h->id == C64_H_LDADD) value = old + rs;
			else if (h->id == C64_H_LDCLR) value = old & ~rs;
			else if (h->id == C64_H_LDEOR) value = old ^ rs;
			else if (h->id == C64_H_LDSET) value = old | rs;
			else if (h->id == C64_H_SWP) value = rs;
			else if (h->id == C64_H_LDSMAX) {
				int64_t so = (int64_t)c64_sign_extend(old, 8 * size);
				int64_t sr = (int64_t)c64_sign_extend(rs & mask, 8 * size);
				value = so > sr ? old : (rs & mask);
			} else if (h->id == C64_H_LDSMIN) {
				int64_t so = (int64_t)c64_sign_extend(old, 8 * size);
				int64_t sr = (int64_t)c64_sign_extend(rs & mask, 8 * size);
				value = so < sr ? old : (rs & mask);
			} else if (h->id == C64_H_LDUMAX)
				value = (old & mask) > (rs & mask) ? old : (rs & mask);
			else if (h->id == C64_H_LDUMIN)
				value = (old & mask) < (rs & mask) ? old : (rs & mask);
			c64_store_le64(bytes, value);
			c64_status status = c64_vm_write(e->vm, addr, bytes, size, fault);
			if (status != C64_OK)
				return c64_memory_exit(status);
		}
		c64_reservation_clear(&e->reservation);
		if (sc)
			c64_set_gpr(c, h->rm, 0);
		if (rmw)
			c64_set_gpr(c, h->id == C64_H_CAS ? h->rm : h->rd, old);
	}
	return C64_EXIT_BLOCK;
}
