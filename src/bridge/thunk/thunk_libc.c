#define _GNU_SOURCE
#include "bridge/thunk/thunk_libc_internal.h"
#include "core/abi/isa.h"
#include "core/host/linux/fault.h"
#include "core/host/linux/host.h"
#include "runtime/engine/engine.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

#if defined(__riscv) && __riscv_xlen == 64
static int thunk_rvv_state = -1;

static inline bool thunk_has_rvv(void) {
	int s = __atomic_load_n(&thunk_rvv_state, __ATOMIC_RELAXED);
	if (__builtin_expect(s < 0, 0)) {
		s = (c64_host_capabilities().probed_isa & C64_RVV) != 0 ? 1 : 0;
		__atomic_store_n(&thunk_rvv_state, s, __ATOMIC_RELAXED);
	}
	return s != 0;
}

static void thunk_rvv_memcpy_m8(void *dst, const void *src, size_t n) {
	uint8_t *d = dst;
	const uint8_t *s = src;
	size_t vl;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"1:\n"
		"vsetvli %0, %3, e8, m8, ta, ma\n"
		"vle8.v v0, (%2)\n"
		"vse8.v v0, (%1)\n"
		"add %1, %1, %0\n"
		"add %2, %2, %0\n"
		"sub %3, %3, %0\n"
		"bnez %3, 1b\n"
		".option pop\n"
		: "=&r"(vl), "+&r"(d), "+&r"(s), "+&r"(n)
		:
		: "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7");
}

static void thunk_rvv_memmove_m8(void *dst, const void *src, size_t n) {
	uintptr_t du = (uintptr_t)dst, su = (uintptr_t)src;
	if (du == su || !n)
		return;
	if (du < su || du - su >= n) {
		thunk_rvv_memcpy_m8(dst, src, n);
		return;
	}
	uint8_t *d = (uint8_t *)dst + n;
	const uint8_t *s = (const uint8_t *)src + n;
	size_t vl;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"1:\n"
		"vsetvli %0, %3, e8, m8, ta, ma\n"
		"sub %2, %2, %0\n"
		"sub %1, %1, %0\n"
		"vle8.v v0, (%2)\n"
		"vse8.v v0, (%1)\n"
		"sub %3, %3, %0\n"
		"bnez %3, 1b\n"
		".option pop\n"
		: "=&r"(vl), "+&r"(d), "+&r"(s), "+&r"(n)
		:
		: "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7");
}

static void thunk_rvv_memset_m8(void *dst, int byte, size_t n) {
	uint8_t *d = dst;
	size_t vl;
	unsigned fill = (unsigned)(byte & 0xff);
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"vsetvli %0, %2, e8, m8, ta, ma\n"
		"vmv.v.x v0, %3\n"
		"j 2f\n"
		"1:\n"
		"vsetvli %0, %2, e8, m8, ta, ma\n"
		"2:\n"
		"vse8.v v0, (%1)\n"
		"add %1, %1, %0\n"
		"sub %2, %2, %0\n"
		"bnez %2, 1b\n"
		".option pop\n"
		: "=&r"(vl), "+&r"(d), "+&r"(n)
		: "r"(fill)
		: "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7");
}

static int thunk_rvv_memcmp_m8(const void *a, const void *b, size_t n) {
	const uint8_t *pa = a;
	const uint8_t *pb = b;
	size_t vl;
	ssize_t idx;
	__asm__ volatile(
		".option push\n"
		".option arch, +v\n"
		"1:\n"
		"vsetvli %0, %3, e8, m8, ta, ma\n"
		"vle8.v v0, (%1)\n"
		"vle8.v v8, (%2)\n"
		"vmsne.vv v16, v0, v8\n"
		"vfirst.m %4, v16\n"
		"bgez %4, 2f\n"
		"add %1, %1, %0\n"
		"add %2, %2, %0\n"
		"sub %3, %3, %0\n"
		"bnez %3, 1b\n"
		"2:\n"
		".option pop\n"
		: "=&r"(vl), "+&r"(pa), "+&r"(pb), "+&r"(n), "=&r"(idx)
		:
		: "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11",
		"v12", "v13", "v14", "v15", "v16");
	return idx >= 0 ? (int)pa[idx] - (int)pb[idx] : 0;
}

static inline void thunk_fast_memmove(void *dst, const void *src, size_t n) {
	if (n >= 64u && thunk_has_rvv())
		thunk_rvv_memmove_m8(dst, src, n);
	else
		memmove(dst, src, n);
}

static inline void thunk_fast_memset(void *dst, int byte, size_t n) {
	if (n >= 64u && thunk_has_rvv())
		thunk_rvv_memset_m8(dst, byte, n);
	else
		memset(dst, byte, n);
}

static inline int thunk_fast_memcmp(const void *a, const void *b, size_t n) {
	if (n >= 64u && thunk_has_rvv())
		return thunk_rvv_memcmp_m8(a, b, n);
	return memcmp(a, b, n);
}
#else
static inline void thunk_fast_memmove(void *dst, const void *src, size_t n) {
	memmove(dst, src, n);
}
static inline void thunk_fast_memset(void *dst, int byte, size_t n) {
	memset(dst, byte, n);
}
static inline int thunk_fast_memcmp(const void *a, const void *b, size_t n) {
	return memcmp(a, b, n);
}
#endif

static bool pages_readable(const uint8_t *perm, uint64_t ap, uint64_t addr, uint64_t n,
							bool allow_bus, bool *may_bus_out) {
	if (!n)
		return true;
	if (addr >= ap || n > ap - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	if (first == last) {
		uint8_t b = perm[first];
		if (b & C64_PERM_READ) {
			if (may_bus_out)
				*may_bus_out = false;
			return true;
		}
		if (allow_bus && (b & C64_PERM_MAY_BUS_READ)) {
			if (may_bus_out)
				*may_bus_out = true;
			return true;
		}
		return false;
	}
	bool bus = false;
	uint64_t p = first;
	const uint64_t rmask = (uint64_t)C64_PERM_READ * UINT64_C(0x0101010101010101);
	while (p + 7u <= last) {
		uint64_t w;
		memcpy(&w, perm + p, 8u);
		if ((w & rmask) == rmask) {
			p += 8u;
			continue;
		}
		break;
	}
	for (; p <= last; ++p) {
		uint8_t b = perm[p];
		if (b & C64_PERM_READ)
			continue;
		if (allow_bus && (b & C64_PERM_MAY_BUS_READ)) {
			bus = true;
			continue;
		}
		return false;
	}
	if (may_bus_out)
		*may_bus_out = bus;
	return true;
}

static bool pages_writable(const uint8_t *perm, uint64_t ap, uint64_t addr, uint64_t n,
							bool allow_bus, bool *may_bus_out) {
	if (!n)
		return true;
	if (addr >= ap || n > ap - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	const uint8_t rw_mask = C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC;
	const uint8_t rw_want = C64_PERM_READ | C64_PERM_WRITE;
	if (first == last) {
		uint8_t b = perm[first];
		if ((b & rw_mask) == rw_want) {
			if (may_bus_out)
				*may_bus_out = false;
			return true;
		}
		if (allow_bus &&
			(b & (C64_PERM_MAY_BUS_READ | C64_PERM_MAY_BUS_WRITE | C64_PERM_MAY_BUS_EXEC)) ==
				(C64_PERM_MAY_BUS_READ | C64_PERM_MAY_BUS_WRITE)) {
			if (may_bus_out)
				*may_bus_out = true;
			return true;
		}
		return false;
	}
	bool bus = false;
	uint64_t p = first;
	const uint64_t wmask = (uint64_t)rw_mask * UINT64_C(0x0101010101010101);
	const uint64_t wwant = (uint64_t)rw_want * UINT64_C(0x0101010101010101);
	while (p + 7u <= last) {
		uint64_t w;
		memcpy(&w, perm + p, 8u);
		if ((w & wmask) == wwant) {
			p += 8u;
			continue;
		}
		break;
	}
	for (; p <= last; ++p) {
		uint8_t b = perm[p];
		if ((b & rw_mask) == rw_want)
			continue;
		if (allow_bus &&
			(b & (C64_PERM_MAY_BUS_READ | C64_PERM_MAY_BUS_WRITE | C64_PERM_MAY_BUS_EXEC)) ==
				(C64_PERM_MAY_BUS_READ | C64_PERM_MAY_BUS_WRITE)) {
			bus = true;
			continue;
		}
		return false;
	}
	if (may_bus_out)
		*may_bus_out = bus;
	return true;
}

const uint8_t *c64_thunk_readable_page_slow_fill(c64_native_frame *f, c64_vm *vm, uint64_t addr) {
	uint64_t slot = addr >> C64_HI_WIN_SHIFT;
	uint8_t *whost = nullptr;
	const uint8_t *wperm = nullptr;
	if (c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
		uint64_t off = addr - (slot << C64_HI_WIN_SHIFT);
		uint8_t b = wperm[off >> 12];
		if (b & C64_PERM_READ) {
			if (f) {
				bool rw = (b & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) ==
						(C64_PERM_READ | C64_PERM_WRITE);
				c64_engine_hi_tlb_fill(f, addr >> 12,
										whost + (off & ~(uint64_t)(C64_PAGE_SIZE - 1u)), rw);
			}
			return whost + off;
		}
	}
	c64_page *p = c64_translate_page(vm, addr >> 12);
	if (!p || p->may_bus || !(p->permissions & C64_PERM_READ))
		return nullptr;
	uint8_t *page_host = c64_page_data(vm, p);
	if (f && !c64_page_needs_backing(vm, p)) {
		bool rw = (p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
				!c64_page_aliased(p);
		if (rw)
			c64_page_mark_dirty(p);
		c64_engine_hi_tlb_fill(f, p->number, page_host, rw);
	}
	return page_host + (addr & (C64_PAGE_SIZE - 1));
}

const uint8_t *c64_thunk_readable_page_slow(c64_vm *vm, uint64_t addr) {
	return c64_thunk_readable_page_slow_fill(nullptr, vm, addr);
}

static bool validate_range_impl(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
								uintptr_t bias, uint64_t addr, uint64_t n, bool write,
								bool allow_bus, c64_thunk_range *out) {
	out->host = nullptr;
	out->first_idx = 0;
	out->may_bus = false;
	if (!n)
		return true;
	if (n - 1 > UINT64_MAX - addr)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr < ap && n <= ap - addr) {
		bool bus = false;
		if (write ? !pages_writable(perm, ap, addr, n, allow_bus, &bus)
					: !pages_readable(perm, ap, addr, n, allow_bus, &bus))
			return false;
		out->host = (uint8_t *)(bias + addr);
		out->may_bus = bus;
		return true;
	}
	uint64_t slot = addr >> C64_HI_WIN_SHIFT;
	uint64_t last_slot = (addr + n - 1u) >> C64_HI_WIN_SHIFT;
	uint8_t *whost = nullptr;
	const uint8_t *wperm = nullptr;
	if (slot == last_slot && c64_hi_win_lookup_slot(vm, slot, &whost, &wperm)) {
		uint64_t off = addr - (slot << C64_HI_WIN_SHIFT);
		bool bus = false;
		if (write ? pages_writable(wperm, C64_HI_WIN_SIZE, off, n, allow_bus, &bus)
					: pages_readable(wperm, C64_HI_WIN_SIZE, off, n, allow_bus, &bus)) {
			out->host = whost + off;
			out->may_bus = bus;
			if (f && !bus && (addr >> 12) == ((addr + n - 1u) >> 12)) {
				uint8_t b = wperm[off >> 12];
				bool rw = (b & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC | C64_PERM_MAY_BUS)) ==
						(C64_PERM_READ | C64_PERM_WRITE);
				c64_engine_hi_tlb_fill(f, addr >> 12, whost + (off & ~(uint64_t)(C64_PAGE_SIZE - 1u)),
										rw);
			}
			return true;
		}
	}
	uint64_t first_num = addr >> 12, last_num = (addr + n - 1) >> 12;
	uint64_t count64 = last_num - first_num + 1;
	if (count64 > vm->count)
		return false;
	size_t count = (size_t)count64;
	size_t idx = c64_page_position(vm, first_num);
	if (idx + count > vm->count)
		return false;
	uint8_t *base = nullptr;
	bool contiguous = true;
	bool bus = false;
	for (size_t i = 0; i < count; ++i) {
		c64_page *p = vm->pages[idx + i];
		if (p->number != first_num + i || (p->may_bus && !allow_bus))
			return false;
		if (p->may_bus)
			bus = true;
		if (write) {
			if ((p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE ||
				c64_page_aliased(p) || !c64_page_materialize(vm, p))
				return false;
		} else if (!(p->permissions & C64_PERM_READ)) {
			return false;
		}
		uint8_t *data = c64_page_data(vm, p);
		if (!i)
			base = data;
		else if (contiguous && data != base + i * C64_PAGE_SIZE)
			contiguous = false;
	}
	out->first_idx = idx;
	out->may_bus = bus;
	if (contiguous)
		out->host = base + (addr & (C64_PAGE_SIZE - 1));
	if (f && !bus && count == 1 && base) {
		c64_page *p = vm->pages[idx];
		if (!c64_page_needs_backing(vm, p)) {
			bool rw = (p->permissions & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE &&
					!c64_page_aliased(p);
			if (rw)
				c64_page_mark_dirty(p);
			c64_engine_hi_tlb_fill(f, first_num, base, rw);
		}
	}
	return true;
}

bool c64_thunk_validate_range(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t n, bool write, c64_thunk_range *out) {
	return validate_range_impl(nullptr, vm, perm, bias, addr, n, write, false, out);
}

bool c64_thunk_guest_cstr_len(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t *len_out) {
	uint64_t cur = addr;
	for (;;) {
		const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
		if (!p)
			return false;
		size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
		const uint8_t *z = memchr(p, 0, chunk);
		if (z) {
			*len_out = (cur - addr) + (uint64_t)(size_t)(z - p);
			return true;
		}
		if ((uint64_t)chunk > UINT64_MAX - cur)
			return false;
		cur += chunk;
	}
}

[[gnu::noinline]] static uint64_t thunk_libc_other(c64_native_frame *f, uint64_t x0, uint64_t x1,
												uint64_t x2, uint64_t kind) {
	if (kind >= C64_THUNK_HOST_BASE)
		return c64_host_thunk_dispatch(f, (uint16_t)kind);
	if (kind == C64_LIBC_STRCMP) {
		c64_vm *vm = f->vm;
		const uint8_t *perm = vm->direct.permissions;
		uint64_t ap = c64_vm_aperture(vm);
		if (perm && x0 < ap && x1 < ap && (perm[x0 >> 12] & C64_PERM_READ) &&
			(perm[x1 >> 12] & C64_PERM_READ)) {
			const uint8_t *a = (const uint8_t *)(f->bias + x0);
			const uint8_t *b = (const uint8_t *)(f->bias + x1);
			size_t c1 = C64_PAGE_SIZE - (size_t)(x0 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(x1 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			size_t i = 0;
			while (i + 8u <= chunk) {
				uint64_t wa, wb;
				memcpy(&wa, a + i, 8u);
				memcpy(&wb, b + i, 8u);
				if (wa != wb ||
					((wa - UINT64_C(0x0101010101010101)) & ~wa & UINT64_C(0x8080808080808080)))
					break;
				i += 8u;
			}
			for (; i < chunk; ++i) {
				unsigned ca = a[i], cb = b[i];
				if (ca != cb || ca == 0u) {
					f->thunk_ret = (uint64_t)(int64_t)((int)ca - (int)cb);
					return 1;
				}
			}
		}
	}
	if (kind == C64_LIBC_CLOCK_GETTIME) {
		c64_vm *vm = f->vm;
		const uint8_t *perm = vm->direct.permissions;
		if (!perm || !vm->wall_clock || !x1 || (int32_t)x0 < 0)
			return 0;
		uintptr_t bias = f->bias;
		uint8_t *dst = nullptr;
		if (x1 < c64_vm_aperture(vm) - sizeof(struct timespec) &&
			(x1 >> 12) == ((x1 + sizeof(struct timespec) - 1) >> 12) &&
			(perm[x1 >> 12] & (C64_PERM_WRITE | C64_PERM_EXEC)) == C64_PERM_WRITE) {
			dst = (uint8_t *)(bias + x1);
		} else {
			c64_thunk_range ts;
			if (!c64_thunk_validate_range(vm, perm, bias, x1, sizeof(struct timespec), true, &ts) || !ts.host)
				return 0;
			dst = ts.host;
		}
		if (((uintptr_t)dst & (_Alignof(struct timespec) - 1)) == 0) {
			if (clock_gettime((clockid_t)(int32_t)x0, (struct timespec *)(void *)dst) != 0)
				return 0;
		} else {
			struct timespec now;
			if (clock_gettime((clockid_t)(int32_t)x0, &now) != 0)
				return 0;
			memcpy(dst, &now, sizeof(now));
		}
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = 0;
		return 1;
	}
	if (kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST) {
		if (c64_vm_strict_fp(f->vm))
			return 0;
		return c64_thunk_dispatch_libm(f->ctx, x0, (c64_libc_kind)kind);
	}
	if (kind >= C64_LIBMVEC_FIRST && kind <= C64_LIBMVEC_LAST) {
		if (c64_vm_strict_fp(f->vm) || !c64_thunk_dispatch_libmvec(f->ctx, (c64_libc_kind)kind))
			return 0;
		f->thunk_ret = x0;
		return 1;
	}
	c64_vm *vm = f->vm;
	const uint8_t *perm = vm->direct.permissions;
	if (kind >= C64_LIBC_SINCOS && kind <= C64_LIBC_LGAMMAF_R)
		return c64_thunk_dispatch_sincos_time(f, vm, perm, f->bias, x0, x1, x2, (c64_libc_kind)kind);
	if (!perm)
		return 0;
	uintptr_t bias = f->bias;
	switch ((c64_libc_kind)kind) {
	case C64_LIBC_MEMCPY_CHK:
	case C64_LIBC_MEMPCPY_CHK:
	case C64_LIBC_MEMMOVE_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		kind = (c64_libc_kind)kind == C64_LIBC_MEMCPY_CHK  ? C64_LIBC_MEMCPY
			: (c64_libc_kind)kind == C64_LIBC_MEMPCPY_CHK ? C64_LIBC_MEMPCPY
														: C64_LIBC_MEMMOVE;
		[[fallthrough]];
	case C64_LIBC_MEMCPY:
	case C64_LIBC_MEMPCPY:
	case C64_LIBC_MEMMOVE:
	case C64_LIBC_BCOPY: {
		bool is_bcopy = (c64_libc_kind)kind == C64_LIBC_BCOPY;
		bool is_pcpy = (c64_libc_kind)kind == C64_LIBC_MEMPCPY;
		uint64_t dst_va = is_bcopy ? x1 : x0;
		uint64_t src_va = is_bcopy ? x0 : x1;
		c64_thunk_range dst, src;
		if (!validate_range_impl(f, vm, perm, bias, dst_va, x2, true, true, &dst) ||
			!validate_range_impl(f, vm, perm, bias, src_va, x2, false, true, &src))
			return 0;
		bool bus = dst.may_bus || src.may_bus;
		bool overlap = x2 && dst_va != src_va &&
					((dst_va > src_va && dst_va - src_va < x2) ||
					(src_va > dst_va && src_va - dst_va < x2));
		if (bus && overlap)
			return 0;
		if (x2) {
			if (dst.host && src.host) {
				if (bus) {
					if (!c64_host_bus_memmove(dst.host, src.host, (size_t)x2, false))
						return 0;
				} else if (((c64_libc_kind)kind == C64_LIBC_MEMCPY || is_pcpy) &&
							(dst.host + x2 <= src.host || src.host + x2 <= dst.host)) {
#if defined(__riscv) && __riscv_xlen == 64
					if (x2 >= 64u && thunk_has_rvv())
						thunk_rvv_memcpy_m8(dst.host, src.host, (size_t)x2);
					else
#endif
						memcpy(dst.host, src.host, (size_t)x2);
				} else {
					thunk_fast_memmove(dst.host, src.host, (size_t)x2);
				}
			} else if (dst_va != src_va) {
				bool backward = dst_va > src_va && dst_va - src_va < x2;
				if (backward) {
					uint64_t rem = x2;
					uint64_t dst_end = dst_va + x2;
					uint64_t src_end = src_va + x2;
					size_t di = dst.host ? 0
										: dst.first_idx + (size_t)(((dst_end - 1) >> 12) - (dst_va >> 12));
					size_t si = src.host ? 0
										: src.first_idx + (size_t)(((src_end - 1) >> 12) - (src_va >> 12));
					size_t doff = (size_t)((dst_end - 1) & (C64_PAGE_SIZE - 1)) + 1u;
					size_t soff = (size_t)((src_end - 1) & (C64_PAGE_SIZE - 1)) + 1u;
					uint8_t *dp = dst.host ? dst.host + x2 : nullptr;
					const uint8_t *sp = src.host ? src.host + x2 : nullptr;
					while (rem) {
						size_t dc = dp ? (size_t)rem : doff;
						size_t sc = sp ? (size_t)rem : soff;
						size_t chunk = dc < sc ? dc : sc;
						if ((uint64_t)chunk > rem)
							chunk = (size_t)rem;
						if (dp)
							dp -= chunk;
						else
							doff -= chunk;
						if (sp)
							sp -= chunk;
						else
							soff -= chunk;
						uint8_t *dcur = dp ? dp : c64_page_data(vm, vm->pages[di]) + doff;
						const uint8_t *scur = sp ? sp : c64_page_data(vm, vm->pages[si]) + soff;
						thunk_fast_memmove(dcur, scur, chunk);
						rem -= chunk;
						if (!dp && !doff && rem) {
							doff = C64_PAGE_SIZE;
							--di;
						}
						if (!sp && !soff && rem) {
							soff = C64_PAGE_SIZE;
							--si;
						}
					}
				} else {
					uint64_t rem = x2;
					size_t di = dst.first_idx, si = src.first_idx;
					size_t doff = (size_t)(dst_va & (C64_PAGE_SIZE - 1));
					size_t soff = (size_t)(src_va & (C64_PAGE_SIZE - 1));
					uint8_t *dp = dst.host;
					const uint8_t *sp = src.host;
					while (rem) {
						size_t dc = dp ? (size_t)rem : C64_PAGE_SIZE - doff;
						size_t sc = sp ? (size_t)rem : C64_PAGE_SIZE - soff;
						size_t chunk = dc < sc ? dc : sc;
						if ((uint64_t)chunk > rem)
							chunk = (size_t)rem;
						uint8_t *dcur = dp ? dp : c64_page_data(vm, vm->pages[di]) + doff;
						const uint8_t *scur = sp ? sp : c64_page_data(vm, vm->pages[si]) + soff;
						if (bus) {
							if (!c64_host_bus_memmove(dcur, scur, chunk, false))
								return 0;
						} else {
							thunk_fast_memmove(dcur, scur, chunk);
						}
						rem -= chunk;
						if (dp) {
							dp += chunk;
						} else {
							doff += chunk;
							if (doff == C64_PAGE_SIZE) {
								doff = 0;
								++di;
							}
						}
						if (sp) {
							sp += chunk;
						} else {
							soff += chunk;
							if (soff == C64_PAGE_SIZE) {
								soff = 0;
								++si;
							}
						}
					}
				}
			}
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = is_pcpy ? x0 + x2 : x0;
		return 1;
	}
	case C64_LIBC_MEMSET_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		[[fallthrough]];
	case C64_LIBC_MEMSET: {
		c64_thunk_range dst;
		if (!validate_range_impl(f, vm, perm, bias, x0, x2, true, true, &dst))
			return 0;
		if (x2) {
			int byte = (int)(x1 & 0xffu);
			if (dst.host) {
				if (dst.may_bus) {
					if (!c64_host_bus_memset(dst.host, byte, (size_t)x2))
						return 0;
				} else {
					thunk_fast_memset(dst.host, byte, (size_t)x2);
				}
			} else {
				uint64_t rem = x2;
				size_t di = dst.first_idx;
				size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
				while (rem) {
					size_t chunk = C64_PAGE_SIZE - doff;
					if ((uint64_t)chunk > rem)
						chunk = (size_t)rem;
					uint8_t *dcur = c64_page_data(vm, vm->pages[di]) + doff;
					if (dst.may_bus) {
						if (!c64_host_bus_memset(dcur, byte, chunk))
							return 0;
					} else {
						thunk_fast_memset(dcur, byte, chunk);
					}
					rem -= chunk;
					doff = 0;
					++di;
				}
			}
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_MEMCMP:
	case C64_LIBC_BCMP: {
		c64_thunk_range a, b;
		if (!validate_range_impl(f, vm, perm, bias, x0, x2, false, true, &a) ||
			!validate_range_impl(f, vm, perm, bias, x1, x2, false, true, &b))
			return 0;
		bool bus = a.may_bus || b.may_bus;
		int r = 0;
		if (x2) {
			if (a.host && b.host) {
				if (bus) {
					if (!c64_host_bus_memcmp(a.host, b.host, (size_t)x2, &r))
						return 0;
				} else {
					r = thunk_fast_memcmp(a.host, b.host, (size_t)x2);
				}
			} else {
				uint64_t rem = x2;
				size_t ai = a.first_idx, bi = b.first_idx;
				size_t aoff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
				size_t boff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
				const uint8_t *ap = a.host, *bp = b.host;
				while (rem) {
					size_t ac = ap ? (size_t)rem : C64_PAGE_SIZE - aoff;
					size_t bc = bp ? (size_t)rem : C64_PAGE_SIZE - boff;
					size_t chunk = ac < bc ? ac : bc;
					if ((uint64_t)chunk > rem)
						chunk = (size_t)rem;
					const uint8_t *acur = ap ? ap : c64_page_data(vm, vm->pages[ai]) + aoff;
					const uint8_t *bcur = bp ? bp : c64_page_data(vm, vm->pages[bi]) + boff;
					if (bus) {
						if (!c64_host_bus_memcmp(acur, bcur, chunk, &r))
							return 0;
					} else {
						r = thunk_fast_memcmp(acur, bcur, chunk);
					}
					if (r)
						break;
					rem -= chunk;
					if (ap) {
						ap += chunk;
					} else {
						aoff += chunk;
						if (aoff == C64_PAGE_SIZE) {
							aoff = 0;
							++ai;
						}
					}
					if (bp) {
						bp += chunk;
					} else {
						boff += chunk;
						if (boff == C64_PAGE_SIZE) {
							boff = 0;
							++bi;
						}
					}
				}
			}
		}
		f->thunk_ret = (uint64_t)(int64_t)r;
		return 1;
	}
	case C64_LIBC_EXPLICIT_BZERO_CHK:
		if (x1 > x2)
			return 0;
		[[fallthrough]];
	case C64_LIBC_BZERO: {
		c64_thunk_range dst;
		if (!validate_range_impl(f, vm, perm, bias, x0, x1, true, true, &dst))
			return 0;
		if (x1) {
			if (!dst.host)
				return 0;
			if (dst.may_bus) {
				if (!c64_host_bus_memset(dst.host, 0, (size_t)x1))
					return 0;
			} else {
				thunk_fast_memset(dst.host, 0, (size_t)x1);
			}
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_CLOCK_GETTIME:
	case C64_LIBC_CLOCK_GETRES:
	case C64_LIBC_GETTIMEOFDAY:
		return c64_thunk_dispatch_sincos_time(f, vm, perm, bias, x0, x1, x2, (c64_libc_kind)kind);
	default:
		return c64_thunk_dispatch_string(f, vm, perm, bias, x0, x1, x2, (c64_libc_kind)kind);
	}
}

uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind) {
	if (__builtin_expect(kind >= C64_LIBC_MALLOC && kind <= C64_LIBC_OP_NEW_NOTHROW, 1))
		return c64_thunk_dispatch_gmalloc(f, f->vm, x0, x1, x2, kind);
	return thunk_libc_other(f, x0, x1, x2, kind);
}
