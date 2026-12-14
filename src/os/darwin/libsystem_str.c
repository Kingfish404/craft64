#define _GNU_SOURCE
#include "os/darwin/libsystem.h"
#include "core/base/endian.h"
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void c64_darwin_libsystem_str_call(c64_darwin_process *p, uint16_t sym_id) {
	c64_guest_context *c = &p->engine->context;
	switch (sym_id) {
	case DSYM_MEMCPY:
	case DSYM_MEMMOVE: {
		uint64_t dst = c->x[0], src = c->x[1], n = c->x[2];
		if (n) {
			uint8_t *buf = malloc((size_t)n);
			if (buf) {
				if (c64_vm_read(p->vm, src, buf, (size_t)n, nullptr) == C64_OK)
					(void)c64_vm_write(p->vm, dst, buf, (size_t)n, nullptr);
				free(buf);
			}
		}
		c->x[0] = dst;
		return;
	}
	case DSYM_MEMSET:
	case DSYM_BZERO: {
		uint64_t dst = c->x[0];
		uint8_t val = sym_id == DSYM_BZERO ? 0u : (uint8_t)c->x[1];
		uint64_t n = sym_id == DSYM_BZERO ? c->x[1] : c->x[2];
		uint8_t chunk[4096];
		memset(chunk, val, sizeof(chunk));
		uint64_t off = 0;
		while (off < n) {
			size_t k = (n - off) > sizeof(chunk) ? sizeof(chunk) : (size_t)(n - off);
			(void)c64_vm_write(p->vm, dst + off, chunk, k, nullptr);
			off += k;
		}
		c->x[0] = dst;
		return;
	}
	case DSYM_MEMSET_PATTERN16: {
		uint64_t dst = c->x[0], pat_va = c->x[1], n = c->x[2];
		uint8_t pat[16] = {0};
		(void)c64_vm_read(p->vm, pat_va, pat, 16u, nullptr);
		uint8_t chunk[4096];
		for (size_t i = 0; i < sizeof(chunk); i += 16u)
			memcpy(chunk + i, pat, 16u);
		uint64_t off = 0;
		while (off < n) {
			size_t k = (n - off) > sizeof(chunk) ? sizeof(chunk) : (size_t)(n - off);
			(void)c64_vm_write(p->vm, dst + off, chunk, k, nullptr);
			off += k;
		}
		return;
	}
	case DSYM_MEMCHR: {
		uint64_t src = c->x[0], n = c->x[2];
		uint8_t needle = (uint8_t)c->x[1];
		uint8_t chunk[256];
		uint64_t off = 0;
		while (off < n) {
			size_t k = (n - off) > sizeof(chunk) ? sizeof(chunk) : (size_t)(n - off);
			if (c64_vm_read(p->vm, src + off, chunk, k, nullptr) != C64_OK)
				break;
			void *hit = memchr(chunk, needle, k);
			if (hit) {
				c->x[0] = src + off + (uint64_t)((uint8_t *)hit - chunk);
				return;
			}
			off += k;
		}
		c->x[0] = 0u;
		return;
	}
	case DSYM_MEMCMP: {
		uint64_t a = c->x[0], b = c->x[1], n = c->x[2];
		uint8_t ba[256], bb[256];
		uint64_t off = 0;
		while (off < n) {
			size_t k = (n - off) > sizeof(ba) ? sizeof(ba) : (size_t)(n - off);
			if (c64_vm_read(p->vm, a + off, ba, k, nullptr) != C64_OK ||
				c64_vm_read(p->vm, b + off, bb, k, nullptr) != C64_OK)
				break;
			int r = memcmp(ba, bb, k);
			if (r != 0) {
				c->x[0] = (uint64_t)(int64_t)r;
				return;
			}
			off += k;
		}
		c->x[0] = 0u;
		return;
	}
	case DSYM_STRLEN: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		c->x[0] = s ? (uint64_t)strlen(s) : 0u;
		free(s);
		return;
	}
	case DSYM_STRCPY: {
		uint64_t dst = c->x[0];
		char *s = c64_darwin_read_cstr(p->vm, c->x[1], 1u << 24);
		if (s)
			(void)c64_vm_write(p->vm, dst, s, strlen(s) + 1u, nullptr);
		free(s);
		c->x[0] = dst;
		return;
	}
	case DSYM_STRNCPY: {
		uint64_t dst = c->x[0], n = c->x[2];
		char *s = c64_darwin_read_cstr(p->vm, c->x[1], (size_t)n);
		if (n) {
			uint8_t *buf = calloc(1u, (size_t)n);
			if (buf) {
				if (s) {
					size_t sl = strlen(s);
					memcpy(buf, s, sl < (size_t)n ? sl : (size_t)n);
				}
				(void)c64_vm_write(p->vm, dst, buf, (size_t)n, nullptr);
				free(buf);
			}
		}
		free(s);
		c->x[0] = dst;
		return;
	}
	case DSYM_STRCAT: {
		uint64_t dst = c->x[0];
		char *d = c64_darwin_read_cstr(p->vm, dst, 1u << 24);
		char *s = c64_darwin_read_cstr(p->vm, c->x[1], 1u << 24);
		if (d && s)
			(void)c64_vm_write(p->vm, dst + strlen(d), s, strlen(s) + 1u, nullptr);
		free(d);
		free(s);
		c->x[0] = dst;
		return;
	}
	case DSYM_STRCMP:
	case DSYM_STRCOLL:
	case DSYM_STRCASECMP: {
		char *a = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		char *b = c64_darwin_read_cstr(p->vm, c->x[1], 1u << 24);
		int r = 0;
		if (a && b)
			r = sym_id == DSYM_STRCASECMP ? strcasecmp(a, b) : strcmp(a, b);
		free(a);
		free(b);
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_STRNCMP:
	case DSYM_STRNCASECMP: {
		uint64_t n = c->x[2];
		char *a = c64_darwin_read_cstr(p->vm, c->x[0], (size_t)n);
		char *b = c64_darwin_read_cstr(p->vm, c->x[1], (size_t)n);
		int r = 0;
		if (a && b)
			r = sym_id == DSYM_STRNCASECMP ? strncasecmp(a, b, (size_t)n)
											: strncmp(a, b, (size_t)n);
		free(a);
		free(b);
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_STRCHR:
	case DSYM_STRRCHR: {
		uint64_t s_va = c->x[0];
		int ch = (int)(uint8_t)c->x[1];
		char *s = c64_darwin_read_cstr(p->vm, s_va, 1u << 24);
		const char *hit = s ? (sym_id == DSYM_STRCHR ? strchr(s, ch) : strrchr(s, ch)) : nullptr;
		c->x[0] = hit ? s_va + (uint64_t)(hit - s) : 0u;
		free(s);
		return;
	}
	case DSYM_STRSTR: {
		uint64_t h_va = c->x[0];
		char *h = c64_darwin_read_cstr(p->vm, h_va, 1u << 24);
		char *n = c64_darwin_read_cstr(p->vm, c->x[1], 1u << 20);
		const char *hit = (h && n) ? strstr(h, n) : nullptr;
		c->x[0] = hit ? h_va + (uint64_t)(hit - h) : 0u;
		free(h);
		free(n);
		return;
	}
	case DSYM_STRSPN: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		char *acc = c64_darwin_read_cstr(p->vm, c->x[1], 4096u);
		c->x[0] = (s && acc) ? (uint64_t)strspn(s, acc) : 0u;
		free(s);
		free(acc);
		return;
	}
	case DSYM_STRTOK: {
		uint64_t s_va = c->x[0] ? c->x[0] : p->strtok_ptr;
		char *delim = c64_darwin_read_cstr(p->vm, c->x[1], 4096u);
		if (!s_va || !delim) {
			free(delim);
			c->x[0] = 0u;
			return;
		}
		char *s = c64_darwin_read_cstr(p->vm, s_va, 1u << 20);
		if (!s) {
			free(delim);
			c->x[0] = 0u;
			return;
		}
		size_t skip = strspn(s, delim);
		if (!s[skip]) {
			p->strtok_ptr = 0u;
			c->x[0] = 0u;
		} else {
			size_t tok_end = skip + strcspn(s + skip, delim);
			if (s[tok_end]) {
				uint8_t z = 0;
				(void)c64_vm_write(p->vm, s_va + tok_end, &z, 1u, nullptr);
				p->strtok_ptr = s_va + tok_end + 1u;
			} else {
				p->strtok_ptr = 0u;
			}
			c->x[0] = s_va + skip;
		}
		free(s);
		free(delim);
		return;
	}
	case DSYM_STRDUP: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		c->x[0] = s ? c64_darwin_guest_strdup(p, s) : 0u;
		free(s);
		return;
	}
	case DSYM_ATOI:
	case DSYM_ATOL: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1024u);
		c->x[0] = s ? (sym_id == DSYM_ATOL ? (uint64_t)(int64_t)atol(s)
											: (uint64_t)(int64_t)atoi(s))
					: 0u;
		free(s);
		return;
	}
	case DSYM_STRTOL:
	case DSYM_STRTOUL: {
		uint64_t s_va = c->x[0], end_va = c->x[1];
		int base = (int)(int32_t)c->x[2];
		char *s = c64_darwin_read_cstr(p->vm, s_va, 1024u);
		char *endp = nullptr;
		errno = 0;
		uint64_t res = 0;
		if (s) {
			res = sym_id == DSYM_STRTOL ? (uint64_t)strtol(s, &endp, base)
										: (uint64_t)strtoul(s, &endp, base);
		}
		if (errno)
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
		if (end_va && s) {
			uint8_t raw[8];
			c64_store_le64(raw, s_va + (uint64_t)(endp ? (endp - s) : 0));
			(void)c64_vm_write(p->vm, end_va, raw, 8u, nullptr);
		}
		free(s);
		c->x[0] = res;
		return;
	}
	case DSYM_STRTOD: {
		uint64_t s_va = c->x[0], end_va = c->x[1];
		char *s = c64_darwin_read_cstr(p->vm, s_va, 4096u);
		char *endp = nullptr;
		errno = 0;
		double dv = s ? strtod(s, &endp) : 0.0;
		if (errno)
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
		if (end_va && s) {
			uint8_t raw[8];
			c64_store_le64(raw, s_va + (uint64_t)(endp ? (endp - s) : 0));
			(void)c64_vm_write(p->vm, end_va, raw, 8u, nullptr);
		}
		free(s);
		uint64_t bits = 0;
		memcpy(&bits, &dv, sizeof(bits));
		c->v[0].lo = bits;
		c->v[0].hi = 0;
		return;
	}
	case DSYM_WCSLEN: {
		uint64_t va = c->x[0], len = 0;
		while (len < (1u << 20)) {
			uint8_t raw[4];
			if (c64_vm_read(p->vm, va + len * 4u, raw, 4u, nullptr) != C64_OK)
				break;
			if (c64_load_le32(raw) == 0u)
				break;
			++len;
		}
		c->x[0] = len;
		return;
	}
	case DSYM_WCSCPY:
	case DSYM_WCSCAT: {
		uint64_t dst = c->x[0], src = c->x[1];
		uint64_t off = 0;
		if (sym_id == DSYM_WCSCAT) {
			while (off < (1u << 20)) {
				uint8_t raw[4];
				if (c64_vm_read(p->vm, dst + off * 4u, raw, 4u, nullptr) != C64_OK)
					break;
				if (c64_load_le32(raw) == 0u)
					break;
				++off;
			}
		}
		for (uint64_t i = 0; i < (1u << 20); ++i) {
			uint8_t raw[4];
			if (c64_vm_read(p->vm, src + i * 4u, raw, 4u, nullptr) != C64_OK)
				break;
			(void)c64_vm_write(p->vm, dst + (off + i) * 4u, raw, 4u, nullptr);
			if (c64_load_le32(raw) == 0u)
				break;
		}
		c->x[0] = dst;
		return;
	}
	case DSYM_MBSTOWCS: {
		uint64_t dst = c->x[0], src = c->x[1], maxn = c->x[2];
		char *s = c64_darwin_read_cstr(p->vm, src, 1u << 20);
		if (!s) {
			c->x[0] = (uint64_t)(int64_t)-1;
			return;
		}
		size_t count = 0;
		const uint8_t *u = (const uint8_t *)s;
		while (*u && (!dst || count < maxn)) {
			uint32_t cp = *u++;
			if ((cp & 0xe0u) == 0xc0u && (u[0] & 0xc0u) == 0x80u) {
				cp = ((cp & 0x1fu) << 6) | (u[0] & 0x3fu);
				++u;
			} else if ((cp & 0xf0u) == 0xe0u && (u[0] & 0xc0u) == 0x80u &&
						(u[1] & 0xc0u) == 0x80u) {
				cp = ((cp & 0x0fu) << 12) | ((uint32_t)(u[0] & 0x3fu) << 6) | (u[1] & 0x3fu);
				u += 2;
			} else if ((cp & 0xf8u) == 0xf0u && (u[0] & 0xc0u) == 0x80u &&
						(u[1] & 0xc0u) == 0x80u && (u[2] & 0xc0u) == 0x80u) {
				cp = ((cp & 0x07u) << 18) | ((uint32_t)(u[0] & 0x3fu) << 12) |
					((uint32_t)(u[1] & 0x3fu) << 6) | (u[2] & 0x3fu);
				u += 3;
			}
			if (dst) {
				uint8_t raw[4];
				c64_store_le32(raw, cp);
				(void)c64_vm_write(p->vm, dst + count * 4u, raw, 4u, nullptr);
			}
			++count;
		}
		if (dst && count < maxn) {
			uint8_t z[4] = {0};
			(void)c64_vm_write(p->vm, dst + count * 4u, z, 4u, nullptr);
		}
		free(s);
		c->x[0] = count;
		return;
	}
	case DSYM_MASKRUNE: {
		int ch = (int)(int32_t)c->x[0];
		uint32_t mask = (uint32_t)c->x[1];
		c->x[0] = (c64_darwin_ctype_mask(ch) & mask) ? 1u : 0u;
		return;
	}
	case DSYM_TOLOWER: {
		int ch = (int)(int32_t)c->x[0];
		c->x[0] = (uint64_t)(int64_t)((ch >= 0 && ch < 128) ? tolower(ch) : ch);
		return;
	}
	case DSYM_TOUPPER: {
		int ch = (int)(int32_t)c->x[0];
		c->x[0] = (uint64_t)(int64_t)((ch >= 0 && ch < 128) ? toupper(ch) : ch);
		return;
	}
	default:
		return;
	}
}
