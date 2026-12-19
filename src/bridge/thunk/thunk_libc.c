#define _GNU_SOURCE
#include "bridge/thunk/thunk_libc_internal.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

static bool pages_readable(const uint8_t *perm, uint64_t ap, uint64_t addr, uint64_t n) {
	if (!n)
		return true;
	if (addr >= ap || n > ap - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t p = first; p <= last; ++p)
		if (!(perm[p] & C64_PERM_READ))
			return false;
	return true;
}

static bool pages_writable(const uint8_t *perm, uint64_t ap, uint64_t addr, uint64_t n) {
	if (!n)
		return true;
	if (addr >= ap || n > ap - addr)
		return false;
	uint64_t first = addr >> 12, last = (addr + n - 1) >> 12;
	for (uint64_t p = first; p <= last; ++p)
		if ((perm[p] & (C64_PERM_READ | C64_PERM_WRITE | C64_PERM_EXEC)) !=
			(C64_PERM_READ | C64_PERM_WRITE))
			return false;
	return true;
}

bool c64_thunk_validate_range(c64_vm *vm, const uint8_t *perm, uintptr_t bias, uint64_t addr,
							uint64_t n, bool write, c64_thunk_range *out) {
	out->host = nullptr;
	out->first_idx = 0;
	if (!n)
		return true;
	if (n - 1 > UINT64_MAX - addr)
		return false;
	uint64_t ap = c64_vm_aperture(vm);
	if (addr < ap && n <= ap - addr) {
		if (write ? !pages_writable(perm, ap, addr, n) : !pages_readable(perm, ap, addr, n))
			return false;
		out->host = (uint8_t *)(bias + addr);
		return true;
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
	for (size_t i = 0; i < count; ++i) {
		c64_page *p = vm->pages[idx + i];
		if (p->number != first_num + i || p->may_bus)
			return false;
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
	if (contiguous)
		out->host = base + (addr & (C64_PAGE_SIZE - 1));
	return true;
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

uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind) {
	if (kind >= C64_THUNK_HOST_BASE)
		return c64_host_thunk_dispatch(f, (uint16_t)kind);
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
	if (kind >= C64_LIBM_FIRST && kind <= C64_LIBM_LAST)
		return c64_thunk_dispatch_libm(f->ctx, x0, (c64_libc_kind)kind);
	if (kind >= C64_LIBMVEC_FIRST && kind <= C64_LIBMVEC_LAST) {
		if (!c64_thunk_dispatch_libmvec(f->ctx, (c64_libc_kind)kind))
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
	case C64_LIBC_MEMMOVE_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		kind = (c64_libc_kind)kind == C64_LIBC_MEMCPY_CHK ? C64_LIBC_MEMCPY : C64_LIBC_MEMMOVE;
		[[fallthrough]];
	case C64_LIBC_MEMCPY:
	case C64_LIBC_MEMMOVE: {
		c64_thunk_range dst, src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x2, true, &dst) ||
			!c64_thunk_validate_range(vm, perm, bias, x1, x2, false, &src))
			return 0;
		if (x2) {
			if (dst.host && src.host) {
				if ((c64_libc_kind)kind == C64_LIBC_MEMCPY &&
					(dst.host + x2 <= src.host || src.host + x2 <= dst.host))
					memcpy(dst.host, src.host, (size_t)x2);
				else
					memmove(dst.host, src.host, (size_t)x2);
			} else if (x0 != x1) {
				bool backward = x0 > x1 && x0 - x1 < x2;
				if (backward) {
					uint64_t rem = x2;
					uint64_t dst_end = x0 + x2;
					uint64_t src_end = x1 + x2;
					size_t di = dst.host ? 0
										: dst.first_idx + (size_t)(((dst_end - 1) >> 12) - (x0 >> 12));
					size_t si = src.host ? 0
										: src.first_idx + (size_t)(((src_end - 1) >> 12) - (x1 >> 12));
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
						memmove(dcur, scur, chunk);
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
					size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
					size_t soff = (size_t)(x1 & (C64_PAGE_SIZE - 1));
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
						memmove(dcur, scur, chunk);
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
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_MEMSET_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		[[fallthrough]];
	case C64_LIBC_MEMSET: {
		c64_thunk_range dst;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x2, true, &dst))
			return 0;
		if (x2) {
			int byte = (int)(x1 & 0xffu);
			if (dst.host) {
				memset(dst.host, byte, (size_t)x2);
			} else {
				uint64_t rem = x2;
				size_t di = dst.first_idx;
				size_t doff = (size_t)(x0 & (C64_PAGE_SIZE - 1));
				while (rem) {
					size_t chunk = C64_PAGE_SIZE - doff;
					if ((uint64_t)chunk > rem)
						chunk = (size_t)rem;
					memset(c64_page_data(vm, vm->pages[di]) + doff, byte, chunk);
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
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x2, false, &a) ||
			!c64_thunk_validate_range(vm, perm, bias, x1, x2, false, &b))
			return 0;
		int r = 0;
		if (x2) {
			if (a.host && b.host) {
				r = memcmp(a.host, b.host, (size_t)x2);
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
					r = memcmp(acur, bcur, chunk);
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
	case C64_LIBC_BZERO: {
		c64_thunk_range dst;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x1, true, &dst))
			return 0;
		if (x1) {
			if (!dst.host)
				return 0;
			memset(dst.host, 0, (size_t)x1);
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
