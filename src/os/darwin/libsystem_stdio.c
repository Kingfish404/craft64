#define _GNU_SOURCE
#include "os/darwin/libsystem.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- FILE* and FD Table Helpers ---- */

int c64_darwin_file_slot(uint64_t guest_fp) {
	uint64_t base = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_FILES;
	if (guest_fp < base || (guest_fp - base) % 16u != 0)
		return -1;
	uint64_t idx = (guest_fp - base) / 16u;
	if (idx >= C64_DARWIN_FILE_LIMIT)
		return -1;
	return (int)idx;
}

uint64_t c64_darwin_file_va(int slot) {
	return C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_FILES + (uint64_t)slot * 16u;
}

int c64_darwin_alloc_file(c64_darwin_process *p, FILE *fp, bool owned) {
	if (!fp)
		return -1;
	for (int i = 3; i < (int)C64_DARWIN_FILE_LIMIT; ++i) {
		if (!p->files[i]) {
			p->files[i] = fp;
			p->file_owned[i] = owned;
			return i;
		}
	}
	return -1;
}

int c64_darwin_alloc_fd(c64_darwin_process *p, int host_fd, bool owned) {
	if (host_fd < 0)
		return -1;
	for (int i = 3; i < (int)C64_DARWIN_FD_LIMIT; ++i) {
		if (p->host_fds[i] < 0) {
			p->host_fds[i] = host_fd;
			p->fd_owned[i] = owned;
			return i;
		}
	}
	return -1;
}

int c64_darwin_get_host_fd(const c64_darwin_process *p, uint64_t guest_fd) {
	if (guest_fd >= C64_DARWIN_FD_LIMIT)
		return -1;
	if (p->host_fds[guest_fd] >= 0)
		return p->host_fds[guest_fd];
	if (guest_fd <= 2u && p->config.desktop)
		return (int)guest_fd;
	return -1;
}

size_t c64_darwin_fwrite_slot(c64_darwin_process *p, int slot, const void *buf, size_t len) {
	if (slot == 1 || slot == 2)
		return c64_darwin_write_std(p, (unsigned)slot, buf, len) ? len : 0u;
	if (slot < 0 || slot >= (int)C64_DARWIN_FILE_LIMIT || !p->files[slot])
		return 0u;
	return fwrite(buf, 1u, len, p->files[slot]);
}

/* ---- Stdio Stream Dispatch ---- */

void c64_darwin_libsystem_stdio_call(c64_darwin_process *p, uint16_t sym_id) {
	c64_guest_context *c = &p->engine->context;
	switch (sym_id) {
	case DSYM_PRINTF:
	case DSYM_FPRINTF:
	case DSYM_VFPRINTF: {
		int slot = sym_id == DSYM_PRINTF ? 1 : c64_darwin_file_slot(c->x[0]);
		uint64_t fmt_va = sym_id == DSYM_PRINTF ? c->x[0] : c->x[1];
		uint64_t va_addr = sym_id == DSYM_VFPRINTF ? c->x[2] : c->sp;
		char *out = nullptr;
		size_t len = 0;
		int n = c64_darwin_vsnprintf_guest(p, &out, &len, fmt_va, va_addr);
		if (n >= 0 && out)
			(void)c64_darwin_fwrite_slot(p, slot, out, len);
		free(out);
		c->x[0] = (uint64_t)(int64_t)n;
		return;
	}
	case DSYM_SPRINTF:
	case DSYM_SNPRINTF:
	case DSYM_VSNPRINTF:
	case DSYM_SPRINTF_CHK: {
		uint64_t dst = c->x[0];
		uint64_t cap = UINT64_MAX;
		uint64_t fmt_va = 0;
		uint64_t va_addr = c->sp;
		if (sym_id == DSYM_SPRINTF) {
			fmt_va = c->x[1];
		} else if (sym_id == DSYM_SNPRINTF) {
			cap = c->x[1];
			fmt_va = c->x[2];
		} else if (sym_id == DSYM_VSNPRINTF) {
			cap = c->x[1];
			fmt_va = c->x[2];
			va_addr = c->x[3];
		} else {
			/* ___sprintf_chk(dst, flag, dstlen, fmt, ...) */
			cap = c->x[2];
			fmt_va = c->x[3];
		}
		char *out = nullptr;
		size_t len = 0;
		int n = c64_darwin_vsnprintf_guest(p, &out, &len, fmt_va, va_addr);
		if (n >= 0 && out && dst && cap > 0) {
			size_t copy = len < cap - 1u ? len : (size_t)(cap - 1u);
			if (copy)
				(void)c64_vm_write(p->vm, dst, out, copy, nullptr);
			uint8_t z = 0;
			(void)c64_vm_write(p->vm, dst + copy, &z, 1u, nullptr);
		}
		free(out);
		c->x[0] = (uint64_t)(int64_t)n;
		return;
	}
	case DSYM_SSCANF: {
		int r = c64_darwin_vsscanf_guest(p, c->x[0], c->x[1], c->sp);
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_PUTS: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		if (s) {
			size_t n = strlen(s);
			(void)c64_darwin_fwrite_slot(p, 1, s, n);
			(void)c64_darwin_fwrite_slot(p, 1, "\n", 1u);
			free(s);
			c->x[0] = (uint64_t)(n + 1u);
		} else {
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return;
	}
	case DSYM_PUTCHAR: {
		uint8_t ch = (uint8_t)c->x[0];
		c->x[0] = c64_darwin_fwrite_slot(p, 1, &ch, 1u) == 1u ? ch : (uint64_t)(int64_t)-1;
		return;
	}
	case DSYM_GETCHAR: {
		int ch = p->config.desktop ? getchar() : EOF;
		c->x[0] = (uint64_t)(int64_t)ch;
		return;
	}
	case DSYM_FPUTS: {
		char *s = c64_darwin_read_cstr(p->vm, c->x[0], 1u << 24);
		int slot = c64_darwin_file_slot(c->x[1]);
		if (s && slot >= 0) {
			size_t n = strlen(s);
			size_t w = c64_darwin_fwrite_slot(p, slot, s, n);
			free(s);
			c->x[0] = w == n ? 0u : (uint64_t)(int64_t)-1;
		} else {
			free(s);
			c->x[0] = (uint64_t)(int64_t)-1;
		}
		return;
	}
	case DSYM_FPUTC: {
		uint8_t ch = (uint8_t)c->x[0];
		int slot = c64_darwin_file_slot(c->x[1]);
		c->x[0] = c64_darwin_fwrite_slot(p, slot, &ch, 1u) == 1u ? ch : (uint64_t)(int64_t)-1;
		return;
	}
	case DSYM_FGETC: {
		int slot = c64_darwin_file_slot(c->x[0]);
		if (slot < 0 || !p->files[slot] || (slot == 0 && !p->config.desktop)) {
			c->x[0] = (uint64_t)(int64_t)EOF;
			return;
		}
		c->x[0] = (uint64_t)(int64_t)fgetc(p->files[slot]);
		return;
	}
	case DSYM_FGETS: {
		uint64_t dst = c->x[0];
		int size = (int)(int32_t)c->x[1];
		int slot = c64_darwin_file_slot(c->x[2]);
		if (size <= 0 || slot < 0 || !p->files[slot] || (slot == 0 && !p->config.desktop)) {
			c->x[0] = 0u;
			return;
		}
		char *buf = malloc((size_t)size);
		if (!buf) {
			c->x[0] = 0u;
			return;
		}
		char *r = fgets(buf, size, p->files[slot]);
		if (r)
			(void)c64_vm_write(p->vm, dst, buf, strlen(buf) + 1u, nullptr);
		free(buf);
		c->x[0] = r ? dst : 0u;
		return;
	}
	case DSYM_FOPEN: {
		char *path = c64_darwin_read_cstr(p->vm, c->x[0], 4096u);
		char *mode = c64_darwin_read_cstr(p->vm, c->x[1], 32u);
		FILE *fp = (path && mode) ? fopen(path, mode) : nullptr;
		int saved = errno;
		free(path);
		free(mode);
		if (!fp) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = 0u;
			return;
		}
		int slot = c64_darwin_alloc_file(p, fp, true);
		if (slot < 0) {
			fclose(fp);
			c64_darwin_set_errno(p, C64_DARWIN_EMFILE);
			c->x[0] = 0u;
			return;
		}
		c->x[0] = c64_darwin_file_va(slot);
		return;
	}
	case DSYM_FDOPEN: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		char *mode = c64_darwin_read_cstr(p->vm, c->x[1], 32u);
		int dfd = (hfd >= 0 && mode) ? dup(hfd) : -1;
		FILE *fp = dfd >= 0 ? fdopen(dfd, mode) : nullptr;
		int saved = errno;
		if (!fp && dfd >= 0)
			close(dfd);
		free(mode);
		if (!fp) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = 0u;
			return;
		}
		int slot = c64_darwin_alloc_file(p, fp, true);
		if (slot < 0) {
			fclose(fp);
			c->x[0] = 0u;
			return;
		}
		c->x[0] = c64_darwin_file_va(slot);
		return;
	}
	case DSYM_TMPFILE: {
		FILE *fp = tmpfile();
		int slot = fp ? c64_darwin_alloc_file(p, fp, true) : -1;
		if (slot < 0 && fp)
			fclose(fp);
		c->x[0] = slot >= 0 ? c64_darwin_file_va(slot) : 0u;
		return;
	}
	case DSYM_FCLOSE: {
		int slot = c64_darwin_file_slot(c->x[0]);
		if (slot < 0 || !p->files[slot]) {
			c->x[0] = (uint64_t)(int64_t)EOF;
			return;
		}
		int r = 0;
		if (p->file_owned[slot])
			r = fclose(p->files[slot]);
		else
			fflush(p->files[slot]);
		if (slot >= 3) {
			p->files[slot] = nullptr;
			p->file_owned[slot] = false;
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_FREAD: {
		uint64_t dst = c->x[0], size = c->x[1], nmemb = c->x[2];
		int slot = c64_darwin_file_slot(c->x[3]);
		if (!size || !nmemb || slot < 0 || !p->files[slot] || (slot == 0 && !p->config.desktop)) {
			c->x[0] = 0u;
			return;
		}
		if (size > (1u << 24) / nmemb) {
			c->x[0] = 0u;
			return;
		}
		size_t total = (size_t)(size * nmemb);
		uint8_t *buf = malloc(total);
		if (!buf) {
			c->x[0] = 0u;
			return;
		}
		size_t got = fread(buf, (size_t)size, (size_t)nmemb, p->files[slot]);
		if (got)
			(void)c64_vm_write(p->vm, dst, buf, got * (size_t)size, nullptr);
		free(buf);
		c->x[0] = (uint64_t)got;
		return;
	}
	case DSYM_FWRITE: {
		uint64_t src = c->x[0], size = c->x[1], nmemb = c->x[2];
		int slot = c64_darwin_file_slot(c->x[3]);
		if (!size || !nmemb || slot < 0 || !p->files[slot]) {
			c->x[0] = 0u;
			return;
		}
		if (size > (1u << 24) / nmemb) {
			c->x[0] = 0u;
			return;
		}
		size_t total = (size_t)(size * nmemb);
		uint8_t *buf = malloc(total);
		if (!buf) {
			c->x[0] = 0u;
			return;
		}
		if (c64_vm_read(p->vm, src, buf, total, nullptr) != C64_OK) {
			free(buf);
			c->x[0] = 0u;
			return;
		}
		size_t wrote = c64_darwin_fwrite_slot(p, slot, buf, total);
		free(buf);
		c->x[0] = (uint64_t)(wrote / (size_t)size);
		return;
	}
	case DSYM_FSEEK: {
		int slot = c64_darwin_file_slot(c->x[0]);
		int r = (slot >= 0 && p->files[slot])
					? fseek(p->files[slot], (long)(int64_t)c->x[1], (int)(int32_t)c->x[2])
					: -1;
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_FTELL: {
		int slot = c64_darwin_file_slot(c->x[0]);
		long r = (slot >= 0 && p->files[slot]) ? ftell(p->files[slot]) : -1L;
		c->x[0] = (uint64_t)(int64_t)r;
		return;
	}
	case DSYM_FFLUSH: {
		if (!c->x[0]) {
			if (p->config.desktop)
				fflush(nullptr);
			c->x[0] = 0u;
			return;
		}
		int slot = c64_darwin_file_slot(c->x[0]);
		c->x[0] = (slot >= 0 && p->files[slot]) ? (uint64_t)(int64_t)fflush(p->files[slot]) : 0u;
		return;
	}
	case DSYM_FEOF: {
		int slot = c64_darwin_file_slot(c->x[0]);
		c->x[0] = (slot >= 0 && p->files[slot]) ? (uint64_t)feof(p->files[slot]) : 1u;
		return;
	}
	case DSYM_FERROR: {
		int slot = c64_darwin_file_slot(c->x[0]);
		c->x[0] = (slot >= 0 && p->files[slot]) ? (uint64_t)ferror(p->files[slot]) : 1u;
		return;
	}
	case DSYM_CLEARERR: {
		int slot = c64_darwin_file_slot(c->x[0]);
		if (slot >= 0 && p->files[slot])
			clearerr(p->files[slot]);
		return;
	}
	case DSYM_FILENO: {
		int slot = c64_darwin_file_slot(c->x[0]);
		if (slot >= 0 && slot <= 2) {
			c->x[0] = (uint64_t)slot;
			return;
		}
		c->x[0] = (slot >= 0 && p->files[slot]) ? (uint64_t)(int64_t)fileno(p->files[slot])
												: (uint64_t)(int64_t)-1;
		return;
	}
	default:
		return;
	}
}
