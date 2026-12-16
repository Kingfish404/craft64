#include "os/darwin/internal.h"
#include "core/base/endian.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	char *data;
	size_t len;
	size_t cap;
	bool oom;
} fmt_buf;

static void fb_reserve(fmt_buf *b, size_t extra) {
	if (b->oom)
		return;
	if (b->len + extra + 1u <= b->cap)
		return;
	size_t cap = b->cap ? b->cap * 2u : 128u;
	while (cap < b->len + extra + 1u)
		cap *= 2u;
	char *grown = realloc(b->data, cap);
	if (!grown) {
		b->oom = true;
		return;
	}
	b->data = grown;
	b->cap = cap;
}

static void fb_append(fmt_buf *b, const char *s, size_t n) {
	if (!n || b->oom)
		return;
	fb_reserve(b, n);
	if (b->oom)
		return;
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

static void fb_putc(fmt_buf *b, char ch) {
	fb_append(b, &ch, 1u);
}

static void fb_pad(fmt_buf *b, char ch, size_t count) {
	if (!count || b->oom)
		return;
	fb_reserve(b, count);
	if (b->oom)
		return;
	memset(b->data + b->len, (unsigned char)ch, count);
	b->len += count;
	b->data[b->len] = '\0';
}

char *c64_darwin_read_cstr(c64_vm *vm, uint64_t addr, size_t max_len) {
	if (!addr)
		return nullptr;
	size_t cap = 64u;
	char *out = malloc(cap);
	if (!out)
		return nullptr;
	size_t len = 0;
	while (len < max_len) {
		uint8_t chunk[64];
		size_t want = sizeof(chunk);
		if (want > max_len - len)
			want = max_len - len;
		size_t got = 0;
		for (; got < want; ++got) {
			uint8_t ch = 0;
			if (c64_vm_read(vm, addr + len + got, &ch, 1u, nullptr) != C64_OK) {
				if (got == 0 && len == 0) {
					free(out);
					return nullptr;
				}
				chunk[got] = 0;
				++got;
				break;
			}
			chunk[got] = ch;
			if (!ch) {
				++got;
				break;
			}
		}
		if (len + got + 1u > cap) {
			while (len + got + 1u > cap)
				cap *= 2u;
			char *grown = realloc(out, cap);
			if (!grown) {
				free(out);
				return nullptr;
			}
			out = grown;
		}
		memcpy(out + len, chunk, got);
		len += got;
		if (got > 0 && chunk[got - 1u] == 0)
			return out;
	}
	out[len] = '\0';
	return out;
}

char *c64_darwin_read_path(c64_vm *vm, uint64_t addr) {
	char *path = c64_darwin_read_cstr(vm, addr, 4096u);
	if (!path)
		return nullptr;
	static const char brew_root[] = "/opt/homebrew";
	const size_t brew_len = sizeof(brew_root) - 1u;
	if (strncmp(path, brew_root, brew_len) != 0 ||
		(path[brew_len] != '\0' && path[brew_len] != '/'))
		return path;
	char fallback[4096];
	const char *prefix = getenv("CRAFT64_DARWIN_PREFIX");
	if (!prefix || prefix[0] != '/') {
		const char *home = getenv("HOME");
		if (!home || home[0] != '/')
			return path;
		int n = snprintf(fallback, sizeof(fallback), "%s/.brew-macos", home);
		if (n <= 0 || (size_t)n >= sizeof(fallback) || access(fallback, F_OK) != 0)
			return path;
		prefix = fallback;
	}
	size_t plen = strlen(prefix);
	while (plen > 1u && prefix[plen - 1u] == '/')
		--plen;
	const char *rest = path + brew_len;
	size_t rlen = strlen(rest);
	if (plen + rlen >= 4096u)
		return path;
	char *mapped = malloc(plen + rlen + 1u);
	if (!mapped)
		return path;
	memcpy(mapped, prefix, plen);
	memcpy(mapped + plen, rest, rlen + 1u);
	free(path);
	return mapped;
}

static uint64_t va_next_u64(c64_vm *vm, uint64_t *va_addr) {
	uint8_t raw[8] = {0};
	if (*va_addr)
		(void)c64_vm_read(vm, *va_addr, raw, 8u, nullptr);
	*va_addr += 8u;
	return c64_load_le64(raw);
}

static void fmt_emit_padded(fmt_buf *b, const char *prefix, size_t plen, const char *body,
							size_t blen, int width, bool left, bool zero, size_t zero_pad) {
	size_t total = plen + zero_pad + blen;
	size_t pad = (width > 0 && (size_t)width > total) ? (size_t)width - total : 0u;
	if (!left && !zero)
		fb_pad(b, ' ', pad);
	fb_append(b, prefix, plen);
	if (!left && zero)
		fb_pad(b, '0', pad);
	fb_pad(b, '0', zero_pad);
	fb_append(b, body, blen);
	if (left)
		fb_pad(b, ' ', pad);
}

static void fmt_uint(fmt_buf *b, uint64_t val, unsigned base, bool upper, const char *prefix,
					int width, int prec, bool left, bool zero) {
	const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char tmp[64];
	size_t n = 0;
	if (val == 0 && prec == 0) {
		n = 0;
	} else {
		do {
			tmp[n++] = digits[val % base];
			val /= base;
		} while (val != 0 && n < sizeof(tmp));
	}
	char rev[64];
	for (size_t i = 0; i < n; ++i)
		rev[i] = tmp[n - 1u - i];
	size_t zpad = (prec > 0 && (size_t)prec > n) ? (size_t)prec - n : 0u;
	if (prec >= 0)
		zero = false;
	fmt_emit_padded(b, prefix, strlen(prefix), rev, n, width, left, zero, zpad);
}

static void fmt_double(fmt_buf *b, double val, char spec, int width, int prec, bool left,
						bool plus, bool space, bool zero, bool alt) {
	char tmp[512];
	int p = prec >= 0 ? prec : 6;
	if (p > 64)
		p = 64;
	int n = 0;
	switch (spec) {
	case 'f':
	case 'F':
		n = alt ? snprintf(tmp, sizeof(tmp), "%#.*f", p, val)
				: snprintf(tmp, sizeof(tmp), "%.*f", p, val);
		break;
	case 'e':
		n = alt ? snprintf(tmp, sizeof(tmp), "%#.*e", p, val)
				: snprintf(tmp, sizeof(tmp), "%.*e", p, val);
		break;
	case 'E':
		n = alt ? snprintf(tmp, sizeof(tmp), "%#.*E", p, val)
				: snprintf(tmp, sizeof(tmp), "%.*E", p, val);
		break;
	case 'g':
		n = alt ? snprintf(tmp, sizeof(tmp), "%#.*g", p, val)
				: snprintf(tmp, sizeof(tmp), "%.*g", p, val);
		break;
	case 'G':
		n = alt ? snprintf(tmp, sizeof(tmp), "%#.*G", p, val)
				: snprintf(tmp, sizeof(tmp), "%.*G", p, val);
		break;
	case 'a':
		n = prec >= 0 ? snprintf(tmp, sizeof(tmp), "%.*a", p, val)
						: snprintf(tmp, sizeof(tmp), "%a", val);
		break;
	case 'A':
		n = prec >= 0 ? snprintf(tmp, sizeof(tmp), "%.*A", p, val)
						: snprintf(tmp, sizeof(tmp), "%A", val);
		break;
	default:
		n = snprintf(tmp, sizeof(tmp), "%.*g", p, val);
		break;
	}
	if (n < 0)
		return;
	size_t slen = (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1u;
	if (spec == 'F') {
		for (size_t i = 0; i < slen; ++i)
			tmp[i] = (char)toupper((unsigned char)tmp[i]);
	}
	const char *prefix = "";
	const char *body = tmp;
	if (slen > 0 && tmp[0] == '-') {
		prefix = "-";
		body = tmp + 1;
		--slen;
	} else if (plus) {
		prefix = "+";
	} else if (space) {
		prefix = " ";
	}
	if (isnan(val) || isinf(val))
		zero = false;
	fmt_emit_padded(b, prefix, strlen(prefix), body, slen, width, left, zero, 0u);
}

int c64_darwin_vsnprintf_guest(c64_darwin_process *p, char **out_buf, size_t *out_len,
								uint64_t fmt_va, uint64_t va_addr) {
	char *fmt = c64_darwin_read_cstr(p->vm, fmt_va, 65536u);
	if (!fmt)
		return -1;
	fmt_buf b = {0};
	fb_reserve(&b, 64u);
	if (!b.oom && b.data)
		b.data[0] = '\0';

	for (const char *s = fmt; *s && !b.oom;) {
		if (*s != '%') {
			const char *start = s;
			while (*s && *s != '%')
				++s;
			fb_append(&b, start, (size_t)(s - start));
			continue;
		}
		++s;
		if (*s == '%') {
			fb_putc(&b, '%');
			++s;
			continue;
		}
		bool left = false, plus = false, space = false, alt = false, zero = false;
		for (;; ++s) {
			if (*s == '-')
				left = true;
			else if (*s == '+')
				plus = true;
			else if (*s == ' ')
				space = true;
			else if (*s == '#')
				alt = true;
			else if (*s == '0')
				zero = true;
			else
				break;
		}
		int width = 0;
		if (*s == '*') {
			width = (int)(int32_t)va_next_u64(p->vm, &va_addr);
			if (width < 0) {
				left = true;
				width = -width;
			}
			++s;
		} else {
			while (isdigit((unsigned char)*s))
				width = width * 10 + (*s++ - '0');
		}
		int prec = -1;
		if (*s == '.') {
			++s;
			prec = 0;
			if (*s == '*') {
				prec = (int)(int32_t)va_next_u64(p->vm, &va_addr);
				if (prec < 0)
					prec = -1;
				++s;
			} else {
				while (isdigit((unsigned char)*s))
					prec = prec * 10 + (*s++ - '0');
			}
		}
		enum { LEN_DEF, LEN_HH, LEN_H, LEN_L, LEN_LL } len = LEN_DEF;
		if (*s == 'h') {
			++s;
			if (*s == 'h') {
				len = LEN_HH;
				++s;
			} else {
				len = LEN_H;
			}
		} else if (*s == 'l') {
			++s;
			if (*s == 'l') {
				len = LEN_LL;
				++s;
			} else {
				len = LEN_L;
			}
		} else if (*s == 'z' || *s == 't' || *s == 'j') {
			len = LEN_LL;
			++s;
		}
		char spec = *s;
		if (!spec)
			break;
		++s;

		switch (spec) {
		case 'd':
		case 'i': {
			uint64_t raw = va_next_u64(p->vm, &va_addr);
			int64_t sval = 0;
			if (len == LEN_L || len == LEN_LL)
				sval = (int64_t)raw;
			else if (len == LEN_H)
				sval = (int16_t)raw;
			else if (len == LEN_HH)
				sval = (int8_t)raw;
			else
				sval = (int32_t)raw;
			const char *pfx = "";
			uint64_t mag = 0;
			if (sval < 0) {
				pfx = "-";
				mag = (uint64_t)(-(sval + 1)) + 1u;
			} else {
				if (plus)
					pfx = "+";
				else if (space)
					pfx = " ";
				mag = (uint64_t)sval;
			}
			fmt_uint(&b, mag, 10u, false, pfx, width, prec, left, zero);
			break;
		}
		case 'u':
		case 'o':
		case 'x':
		case 'X': {
			uint64_t raw = va_next_u64(p->vm, &va_addr);
			uint64_t uval = 0;
			if (len == LEN_L || len == LEN_LL)
				uval = raw;
			else if (len == LEN_H)
				uval = (uint16_t)raw;
			else if (len == LEN_HH)
				uval = (uint8_t)raw;
			else
				uval = (uint32_t)raw;
			unsigned base = spec == 'u' ? 10u : (spec == 'o' ? 8u : 16u);
			const char *pfx = "";
			if (alt && uval != 0) {
				if (spec == 'o')
					pfx = "0";
				else if (spec == 'x')
					pfx = "0x";
				else if (spec == 'X')
					pfx = "0X";
			}
			fmt_uint(&b, uval, base, spec == 'X', pfx, width, prec, left, zero);
			break;
		}
		case 'p': {
			uint64_t ptr = va_next_u64(p->vm, &va_addr);
			fmt_uint(&b, ptr, 16u, false, "0x", width, prec, left, false);
			break;
		}
		case 'c': {
			char ch = (char)(uint8_t)va_next_u64(p->vm, &va_addr);
			fmt_emit_padded(&b, "", 0u, &ch, 1u, width, left, false, 0u);
			break;
		}
		case 's': {
			uint64_t ptr = va_next_u64(p->vm, &va_addr);
			char *str = ptr ? c64_darwin_read_cstr(p->vm, ptr, 1u << 20) : nullptr;
			const char *view = str ? str : "(null)";
			size_t slen = strlen(view);
			if (prec >= 0 && (size_t)prec < slen)
				slen = (size_t)prec;
			fmt_emit_padded(&b, "", 0u, view, slen, width, left, false, 0u);
			free(str);
			break;
		}
		case 'f':
		case 'F':
		case 'e':
		case 'E':
		case 'g':
		case 'G':
		case 'a':
		case 'A': {
			uint64_t bits = va_next_u64(p->vm, &va_addr);
			double dval = 0.0;
			memcpy(&dval, &bits, sizeof(dval));
			fmt_double(&b, dval, spec, width, prec, left, plus, space, zero, alt);
			break;
		}
		case 'n': {
			uint64_t ptr = va_next_u64(p->vm, &va_addr);
			if (ptr) {
				uint8_t raw[8];
				if (len == LEN_L || len == LEN_LL) {
					c64_store_le64(raw, (uint64_t)b.len);
					(void)c64_vm_write(p->vm, ptr, raw, 8u, nullptr);
				} else {
					c64_store_le32(raw, (uint32_t)b.len);
					(void)c64_vm_write(p->vm, ptr, raw, 4u, nullptr);
				}
			}
			break;
		}
		default:
			fb_putc(&b, '%');
			fb_putc(&b, spec);
			break;
		}
	}
	free(fmt);
	if (b.oom) {
		free(b.data);
		return -1;
	}
	*out_buf = b.data ? b.data : calloc(1u, 1u);
	*out_len = b.len;
	return (int)b.len;
}

int c64_darwin_vsscanf_guest(c64_darwin_process *p, uint64_t str_va, uint64_t fmt_va,
							uint64_t va_addr) {
	char *input = c64_darwin_read_cstr(p->vm, str_va, 1u << 20);
	char *fmt = c64_darwin_read_cstr(p->vm, fmt_va, 65536u);
	if (!input || !fmt) {
		free(input);
		free(fmt);
		return -1;
	}
	const char *cur = input;
	int matched = 0;
	for (const char *f = fmt; *f;) {
		if (isspace((unsigned char)*f)) {
			while (isspace((unsigned char)*f))
				++f;
			while (isspace((unsigned char)*cur))
				++cur;
			continue;
		}
		if (*f != '%') {
			if (*cur != *f)
				break;
			++cur;
			++f;
			continue;
		}
		++f;
		if (*f == '%') {
			if (*cur != '%')
				break;
			++cur;
			++f;
			continue;
		}
		bool suppress = false;
		if (*f == '*') {
			suppress = true;
			++f;
		}
		size_t width = 0;
		while (isdigit((unsigned char)*f))
			width = width * 10u + (size_t)(*f++ - '0');
		enum { SLEN_DEF, SLEN_H, SLEN_L, SLEN_LL } slen = SLEN_DEF;
		if (*f == 'h') {
			slen = SLEN_H;
			++f;
			if (*f == 'h')
				++f;
		} else if (*f == 'l') {
			slen = SLEN_L;
			++f;
			if (*f == 'l') {
				slen = SLEN_LL;
				++f;
			}
		}
		char spec = *f;
		if (!spec)
			break;
		++f;
		if (spec == 'n') {
			if (!suppress) {
				uint64_t dst = va_next_u64(p->vm, &va_addr);
				uint8_t raw[4];
				c64_store_le32(raw, (uint32_t)(cur - input));
				(void)c64_vm_write(p->vm, dst, raw, 4u, nullptr);
			}
			continue;
		}
		if (spec != 'c') {
			while (isspace((unsigned char)*cur))
				++cur;
		}
		if (!*cur) {
			if (matched == 0)
				matched = -1;
			break;
		}
		if (spec == 'c') {
			size_t n = width ? width : 1u;
			size_t avail = strlen(cur);
			if (avail < n)
				break;
			if (!suppress) {
				uint64_t dst = va_next_u64(p->vm, &va_addr);
				(void)c64_vm_write(p->vm, dst, cur, n, nullptr);
				++matched;
			}
			cur += n;
		} else if (spec == 's') {
			const char *start = cur;
			while (*cur && !isspace((unsigned char)*cur) &&
					(!width || (size_t)(cur - start) < width))
				++cur;
			size_t n = (size_t)(cur - start);
			if (!n)
				break;
			if (!suppress) {
				uint64_t dst = va_next_u64(p->vm, &va_addr);
				(void)c64_vm_write(p->vm, dst, start, n, nullptr);
				uint8_t z = 0;
				(void)c64_vm_write(p->vm, dst + n, &z, 1u, nullptr);
				++matched;
			}
		} else if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'o' || spec == 'x' ||
					spec == 'X') {
			int base = 10;
			if (spec == 'i')
				base = 0;
			else if (spec == 'o')
				base = 8;
			else if (spec == 'x' || spec == 'X')
				base = 16;
			char tmp[128];
			size_t take = width && width < sizeof(tmp) - 1u ? width : sizeof(tmp) - 1u;
			size_t k = 0;
			while (cur[k] && k < take) {
				tmp[k] = cur[k];
				++k;
			}
			tmp[k] = '\0';
			char *endp = nullptr;
			uint64_t val = (spec == 'd' || spec == 'i')
								? (uint64_t)strtoll(tmp, &endp, base)
								: (uint64_t)strtoull(tmp, &endp, base);
			if (!endp || endp == tmp)
				break;
			cur += (size_t)(endp - tmp);
			if (!suppress) {
				uint64_t dst = va_next_u64(p->vm, &va_addr);
				uint8_t raw[8];
				if (slen == SLEN_L || slen == SLEN_LL) {
					c64_store_le64(raw, val);
					(void)c64_vm_write(p->vm, dst, raw, 8u, nullptr);
				} else if (slen == SLEN_H) {
					c64_store_le16(raw, (uint16_t)val);
					(void)c64_vm_write(p->vm, dst, raw, 2u, nullptr);
				} else {
					c64_store_le32(raw, (uint32_t)val);
					(void)c64_vm_write(p->vm, dst, raw, 4u, nullptr);
				}
				++matched;
			}
		} else if (spec == 'f' || spec == 'g' || spec == 'e') {
			char *endp = nullptr;
			double dv = strtod(cur, &endp);
			if (!endp || endp == cur)
				break;
			cur = endp;
			if (!suppress) {
				uint64_t dst = va_next_u64(p->vm, &va_addr);
				if (slen == SLEN_L || slen == SLEN_LL) {
					uint8_t raw[8];
					memcpy(raw, &dv, 8u);
					(void)c64_vm_write(p->vm, dst, raw, 8u, nullptr);
				} else {
					float fv = (float)dv;
					uint8_t raw[4];
					memcpy(raw, &fv, 4u);
					(void)c64_vm_write(p->vm, dst, raw, 4u, nullptr);
				}
				++matched;
			}
		} else {
			break;
		}
	}
	free(input);
	free(fmt);
	return matched;
}
