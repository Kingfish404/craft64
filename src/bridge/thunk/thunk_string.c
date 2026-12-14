#define _GNU_SOURCE
#include "bridge/thunk/thunk_libc_internal.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static_assert(sizeof(wchar_t) == 4);

static uint64_t dispatch_string_scan(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
									uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
									c64_libc_kind kind) {
	switch (kind) {
	case C64_LIBC_STRLEN: {
		uint64_t cur = x0;
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_STRNLEN: {
		uint64_t cur = x0, rem = x1;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				f->thunk_ret = (cur - x0) + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		f->thunk_ret = x1;
		return 1;
	}
	case C64_LIBC_STRCMP: {
		uint64_t p1 = x0, p2 = x1;
		for (;;) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			const uint8_t *z = memchr(a, 0, chunk);
			size_t len = z ? (size_t)(z - a) + 1 : chunk;
			int r = memcmp(a, b, len);
			if (r || z) {
				f->thunk_ret = (uint64_t)(int64_t)r;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
		}
	}
	case C64_LIBC_STRNCMP: {
		uint64_t p1 = x0, p2 = x1, rem = x2;
		while (rem) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(a, 0, chunk);
			size_t len = z ? (size_t)(z - a) + 1 : chunk;
			int r = memcmp(a, b, len);
			if (r || z) {
				f->thunk_ret = (uint64_t)(int64_t)r;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_STRCHR: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			size_t search = z ? (size_t)(z - p) + 1 : chunk;
			const uint8_t *hit = memchr(p, ch, search);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if (z) {
				f->thunk_ret = 0;
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_MEMCHR: {
		uint64_t cur = x0, rem = x2;
		int ch = (int)(x1 & 0xffu);
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *hit = memchr(p, ch, chunk);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	case C64_LIBC_STRCHRNUL: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *z = memchr(p, 0, chunk);
			size_t search = z ? (size_t)(z - p) + 1 : chunk;
			const uint8_t *hit = memchr(p, ch, search);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if (z) {
				f->thunk_ret = cur + (uint64_t)(size_t)(z - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	case C64_LIBC_STRRCHR: {
		uint64_t len = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x0, &len))
			return 0;
		c64_thunk_range src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, len + 1, false, &src) || !src.host)
			return 0;
		int ch = (int)(x1 & 0xffu);
		const uint8_t *hit = memrchr(src.host, ch, (size_t)(len + 1));
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
		return 1;
	}
	case C64_LIBC_MEMRCHR: {
		c64_thunk_range src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x2, false, &src))
			return 0;
		if (!x2) {
			f->thunk_ret = 0;
			return 1;
		}
		if (!src.host)
			return 0;
		const uint8_t *hit = memrchr(src.host, (int)(x1 & 0xffu), (size_t)x2);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - src.host) : 0;
		return 1;
	}
	case C64_LIBC_RAWMEMCHR: {
		uint64_t cur = x0;
		int ch = (int)(x1 & 0xffu);
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			const uint8_t *hit = memchr(p, ch, chunk);
			if (hit) {
				f->thunk_ret = cur + (uint64_t)(size_t)(hit - p);
				return 1;
			}
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
		}
	}
	default:
		return 0;
	}
}

static uint64_t dispatch_string_copy_wide(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
										uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
										c64_libc_kind kind) {
	switch (kind) {
	case C64_LIBC_STRCPY_CHK:
	case C64_LIBC_STPCPY_CHK:
	case C64_LIBC_STRCPY:
	case C64_LIBC_STPCPY: {
		uint64_t len = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x1, &len))
			return 0;
		if ((kind == C64_LIBC_STRCPY_CHK || kind == C64_LIBC_STPCPY_CHK) && len + 1 > x2)
			return 0;
		c64_thunk_range dst, src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, len + 1, true, &dst) || !dst.host ||
			!c64_thunk_validate_range(vm, perm, bias, x1, len + 1, false, &src) || !src.host)
			return 0;
		memmove(dst.host, src.host, (size_t)(len + 1));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = (kind == C64_LIBC_STPCPY || kind == C64_LIBC_STPCPY_CHK) ? x0 + len : x0;
		return 1;
	}
	case C64_LIBC_STRNCPY_CHK:
		if (x2 > f->ctx->x[3])
			return 0;
		[[fallthrough]];
	case C64_LIBC_STRNCPY: {
		c64_thunk_range dst;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x2, true, &dst))
			return 0;
		if (!x2) {
			f->thunk_ret = x0;
			return 1;
		}
		if (!dst.host)
			return 0;
		uint64_t cur = x1, rem = x2, slen = 0;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				slen += (uint64_t)(size_t)(z - p);
				break;
			}
			slen += chunk;
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		c64_thunk_range src;
		if (!c64_thunk_validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
			return 0;
		if (slen)
			memmove(dst.host, src.host, (size_t)slen);
		if (slen < x2)
			memset(dst.host + slen, 0, (size_t)(x2 - slen));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRCAT_CHK:
	case C64_LIBC_STRCAT: {
		uint64_t dlen = 0, slen = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x0, &dlen) ||
			!c64_thunk_guest_cstr_len(vm, perm, bias, x1, &slen))
			return 0;
		if (kind == C64_LIBC_STRCAT_CHK && (dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > x2))
			return 0;
		c64_thunk_range dst, src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
			!c64_thunk_validate_range(vm, perm, bias, x1, slen + 1, false, &src) || !src.host)
			return 0;
		memmove(dst.host, src.host, (size_t)(slen + 1));
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRNCAT_CHK:
	case C64_LIBC_STRNCAT: {
		uint64_t dlen = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x0, &dlen))
			return 0;
		uint64_t cur = x1, rem = x2, slen = 0;
		while (rem) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			const uint8_t *z = memchr(p, 0, chunk);
			if (z) {
				slen += (uint64_t)(size_t)(z - p);
				break;
			}
			slen += chunk;
			if ((uint64_t)chunk > UINT64_MAX - cur)
				return 0;
			cur += chunk;
			rem -= chunk;
		}
		if (kind == C64_LIBC_STRNCAT_CHK &&
			(dlen > UINT64_MAX - slen - 1 || dlen + slen + 1 > f->ctx->x[3]))
			return 0;
		c64_thunk_range dst, src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0 + dlen, slen + 1, true, &dst) || !dst.host ||
			!c64_thunk_validate_range(vm, perm, bias, x1, slen, false, &src) || (slen && !src.host))
			return 0;
		if (slen)
			memmove(dst.host, src.host, (size_t)slen);
		dst.host[slen] = 0;
		if (f->reservation)
			c64_reservation_clear((c64_reservation *)f->reservation);
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_STRSTR: {
		uint64_t hlen = 0, nlen = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x1, &nlen))
			return 0;
		if (!nlen) {
			f->thunk_ret = x0;
			return 1;
		}
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x0, &hlen))
			return 0;
		c64_thunk_range hay, ndl;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, hlen + 1, false, &hay) || !hay.host ||
			!c64_thunk_validate_range(vm, perm, bias, x1, nlen + 1, false, &ndl) || !ndl.host)
			return 0;
		const uint8_t *hit = memmem(hay.host, (size_t)hlen, ndl.host, (size_t)nlen);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
		return 1;
	}
	case C64_LIBC_MEMMEM: {
		uint64_t nlen = f->ctx->x[3];
		if (!nlen) {
			f->thunk_ret = x0;
			return 1;
		}
		if (x1 < nlen) {
			f->thunk_ret = 0;
			return 1;
		}
		c64_thunk_range hay, ndl;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, x1, false, &hay) || !hay.host ||
			!c64_thunk_validate_range(vm, perm, bias, x2, nlen, false, &ndl) || !ndl.host)
			return 0;
		const uint8_t *hit = memmem(hay.host, (size_t)x1, ndl.host, (size_t)nlen);
		f->thunk_ret = hit ? x0 + (uint64_t)(size_t)(hit - hay.host) : 0;
		return 1;
	}
	case C64_LIBC_STRSPN:
	case C64_LIBC_STRCSPN:
	case C64_LIBC_STRPBRK: {
		uint64_t slen = 0, alen = 0;
		if (!c64_thunk_guest_cstr_len(vm, perm, bias, x0, &slen) ||
			!c64_thunk_guest_cstr_len(vm, perm, bias, x1, &alen))
			return 0;
		c64_thunk_range s, a;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, slen + 1, false, &s) || !s.host ||
			!c64_thunk_validate_range(vm, perm, bias, x1, alen + 1, false, &a) || !a.host)
			return 0;
		if (kind == C64_LIBC_STRSPN)
			f->thunk_ret = (uint64_t)strspn((const char *)s.host, (const char *)a.host);
		else if (kind == C64_LIBC_STRCSPN)
			f->thunk_ret = (uint64_t)strcspn((const char *)s.host, (const char *)a.host);
		else {
			const char *hit = strpbrk((const char *)s.host, (const char *)a.host);
			f->thunk_ret = hit ? x0 + (uint64_t)(size_t)((const uint8_t *)hit - s.host) : 0;
		}
		return 1;
	}
	case C64_LIBC_WMEMCPY:
	case C64_LIBC_WMEMMOVE: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		c64_thunk_range dst, src;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, bytes, true, &dst) ||
			!c64_thunk_validate_range(vm, perm, bias, x1, bytes, false, &src))
			return 0;
		if (bytes) {
			if (!dst.host || !src.host)
				return 0;
			if ((c64_libc_kind)kind == C64_LIBC_WMEMCPY &&
				(dst.host + bytes <= src.host || src.host + bytes <= dst.host))
				memcpy(dst.host, src.host, (size_t)bytes);
			else
				memmove(dst.host, src.host, (size_t)bytes);
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_WMEMSET: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		c64_thunk_range dst;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, bytes, true, &dst))
			return 0;
		if (bytes) {
			if (!dst.host || ((uintptr_t)dst.host & 3u) != 0)
				return 0;
			wmemset((wchar_t *)(void *)dst.host, (wchar_t)(uint32_t)x1, (size_t)x2);
			if (f->reservation)
				c64_reservation_clear((c64_reservation *)f->reservation);
		}
		f->thunk_ret = x0;
		return 1;
	}
	case C64_LIBC_WMEMCMP: {
		if (x2 > UINT64_MAX / 4u)
			return 0;
		uint64_t bytes = x2 * 4u;
		c64_thunk_range a, b;
		if (!c64_thunk_validate_range(vm, perm, bias, x0, bytes, false, &a) ||
			!c64_thunk_validate_range(vm, perm, bias, x1, bytes, false, &b))
			return 0;
		int r = 0;
		if (bytes) {
			if (!a.host || !b.host || ((uintptr_t)a.host & 3u) != 0 ||
				((uintptr_t)b.host & 3u) != 0)
				return 0;
			r = wmemcmp((const wchar_t *)(const void *)a.host,
						(const wchar_t *)(const void *)b.host, (size_t)x2);
		}
		f->thunk_ret = (uint64_t)(int64_t)r;
		return 1;
	}
	case C64_LIBC_WCSLEN: {
		if (x0 & 3u)
			return 0;
		uint64_t cur = x0, total = 0;
		for (;;) {
			const uint8_t *p = readable_page_ptr(vm, perm, bias, cur);
			if (!p)
				return 0;
			size_t chunk_bytes = C64_PAGE_SIZE - (size_t)(cur & (C64_PAGE_SIZE - 1));
			size_t nw = chunk_bytes / 4u;
			const uint32_t *wp = (const uint32_t *)(const void *)p;
			for (size_t i = 0; i < nw; ++i) {
				if (!wp[i]) {
					f->thunk_ret = total + i;
					return 1;
				}
			}
			total += nw;
			if ((uint64_t)chunk_bytes > UINT64_MAX - cur)
				return 0;
			cur += chunk_bytes;
		}
	}
	case C64_LIBC_STRCASECMP:
	case C64_LIBC_STRNCASECMP: {
		uint64_t p1 = x0, p2 = x1, rem = kind == C64_LIBC_STRNCASECMP ? x2 : UINT64_MAX;
		while (rem) {
			const uint8_t *a = readable_page_ptr(vm, perm, bias, p1);
			const uint8_t *b = a ? readable_page_ptr(vm, perm, bias, p2) : nullptr;
			if (!b)
				return 0;
			size_t c1 = C64_PAGE_SIZE - (size_t)(p1 & (C64_PAGE_SIZE - 1));
			size_t c2 = C64_PAGE_SIZE - (size_t)(p2 & (C64_PAGE_SIZE - 1));
			size_t chunk = c1 < c2 ? c1 : c2;
			if ((uint64_t)chunk > rem)
				chunk = (size_t)rem;
			for (size_t i = 0; i < chunk; ++i) {
				unsigned char ca = a[i], cb = b[i];
				if ((ca | cb) >= 0x80u)
					return 0; /* Defer non-ASCII bytes to guest locale. */
				if (ca >= 'A' && ca <= 'Z')
					ca = (unsigned char)(ca + ('a' - 'A'));
				if (cb >= 'A' && cb <= 'Z')
					cb = (unsigned char)(cb + ('a' - 'A'));
				if (ca != cb || !ca) {
					f->thunk_ret = (uint64_t)(int64_t)((int)ca - (int)cb);
					return 1;
				}
			}
			if ((uint64_t)chunk > UINT64_MAX - p1 || (uint64_t)chunk > UINT64_MAX - p2)
				return 0;
			p1 += chunk;
			p2 += chunk;
			rem -= chunk;
		}
		f->thunk_ret = 0;
		return 1;
	}
	default:
		return 0;
	}
}

uint64_t c64_thunk_dispatch_string(c64_native_frame *f, c64_vm *vm, const uint8_t *perm,
								uintptr_t bias, uint64_t x0, uint64_t x1, uint64_t x2,
								c64_libc_kind kind) {
	uint64_t r = dispatch_string_scan(f, vm, perm, bias, x0, x1, x2, kind);
	return r ? r : dispatch_string_copy_wide(f, vm, perm, bias, x0, x1, x2, kind);
}
