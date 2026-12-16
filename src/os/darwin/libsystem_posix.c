#define _GNU_SOURCE
#include "os/darwin/libsystem.h"
#include "core/base/endian.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static bool lookup_etc_id_name(const char *path, uint32_t target_id, char *out, size_t cap) {
	FILE *fp = fopen(path, "r");
	if (!fp)
		return false;
	char line[512];
	bool found = false;
	while (fgets(line, (int)sizeof(line), fp)) {
		char *c1 = strchr(line, ':');
		if (!c1)
			continue;
		char *c2 = strchr(c1 + 1, ':');
		if (!c2)
			continue;
		char *endp = nullptr;
		unsigned long id = strtoul(c2 + 1, &endp, 10);
		if (endp && *endp == ':' && id == (unsigned long)target_id) {
			size_t n = (size_t)(c1 - line);
			if (n >= cap)
				n = cap - 1u;
			memcpy(out, line, n);
			out[n] = '\0';
			found = true;
			break;
		}
	}
	fclose(fp);
	return found;
}

static void darwin_store_stat(uint8_t out[144], const struct stat *st) {
	memset(out, 0, 144u);
	c64_store_le32(out + 0x00u, (uint32_t)st->st_dev);
	c64_store_le16(out + 0x04u, (uint16_t)st->st_mode);
	c64_store_le16(out + 0x06u, (uint16_t)st->st_nlink);
	c64_store_le64(out + 0x08u, (uint64_t)st->st_ino);
	c64_store_le32(out + 0x10u, (uint32_t)st->st_uid);
	c64_store_le32(out + 0x14u, (uint32_t)st->st_gid);
	c64_store_le32(out + 0x18u, (uint32_t)st->st_rdev);
	c64_store_le64(out + 0x20u, (uint64_t)st->st_atim.tv_sec);
	c64_store_le64(out + 0x28u, (uint64_t)st->st_atim.tv_nsec);
	c64_store_le64(out + 0x30u, (uint64_t)st->st_mtim.tv_sec);
	c64_store_le64(out + 0x38u, (uint64_t)st->st_mtim.tv_nsec);
	c64_store_le64(out + 0x40u, (uint64_t)st->st_ctim.tv_sec);
	c64_store_le64(out + 0x48u, (uint64_t)st->st_ctim.tv_nsec);
	c64_store_le64(out + 0x50u, (uint64_t)st->st_ctim.tv_sec);
	c64_store_le64(out + 0x58u, (uint64_t)st->st_ctim.tv_nsec);
	c64_store_le64(out + 0x60u, (uint64_t)st->st_size);
	c64_store_le64(out + 0x68u, (uint64_t)st->st_blocks);
	c64_store_le32(out + 0x70u, (uint32_t)st->st_blksize);
}

static void darwin_store_tm(c64_vm *vm, uint64_t dst_va, const struct tm *tm) {
	uint8_t out[56];
	memset(out, 0, sizeof(out));
	c64_store_le32(out + 0x00u, (uint32_t)tm->tm_sec);
	c64_store_le32(out + 0x04u, (uint32_t)tm->tm_min);
	c64_store_le32(out + 0x08u, (uint32_t)tm->tm_hour);
	c64_store_le32(out + 0x0cu, (uint32_t)tm->tm_mday);
	c64_store_le32(out + 0x10u, (uint32_t)tm->tm_mon);
	c64_store_le32(out + 0x14u, (uint32_t)tm->tm_year);
	c64_store_le32(out + 0x18u, (uint32_t)tm->tm_wday);
	c64_store_le32(out + 0x1cu, (uint32_t)tm->tm_yday);
	c64_store_le32(out + 0x20u, (uint32_t)tm->tm_isdst);
	c64_store_le64(out + 0x28u, (uint64_t)tm->tm_gmtoff);
	c64_store_le64(out + 0x30u, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_LOCALE_C);
	(void)c64_vm_write(vm, dst_va, out, sizeof(out), nullptr);
}

static bool darwin_read_tm(c64_vm *vm, uint64_t src_va, struct tm *tm) {
	uint8_t raw[48];
	if (c64_vm_read(vm, src_va, raw, sizeof(raw), nullptr) != C64_OK)
		return false;
	memset(tm, 0, sizeof(*tm));
	tm->tm_sec = (int)(int32_t)c64_load_le32(raw + 0x00u);
	tm->tm_min = (int)(int32_t)c64_load_le32(raw + 0x04u);
	tm->tm_hour = (int)(int32_t)c64_load_le32(raw + 0x08u);
	tm->tm_mday = (int)(int32_t)c64_load_le32(raw + 0x0cu);
	tm->tm_mon = (int)(int32_t)c64_load_le32(raw + 0x10u);
	tm->tm_year = (int)(int32_t)c64_load_le32(raw + 0x14u);
	tm->tm_wday = (int)(int32_t)c64_load_le32(raw + 0x18u);
	tm->tm_yday = (int)(int32_t)c64_load_le32(raw + 0x1cu);
	tm->tm_isdst = (int)(int32_t)c64_load_le32(raw + 0x20u);
	tm->tm_gmtoff = (long)(int64_t)c64_load_le64(raw + 0x28u);
	return true;
}

static int darwin_open_flags_to_linux(uint32_t dflags) {
	int out = (int)(dflags & 3u); /* O_RDONLY/O_WRONLY/O_RDWR */
	if (dflags & 0x0004u)
		out |= O_NONBLOCK;
	if (dflags & 0x0008u)
		out |= O_APPEND;
	if (dflags & 0x0100u)
		out |= O_NOFOLLOW;
	if (dflags & 0x0200u)
		out |= O_CREAT;
	if (dflags & 0x0400u)
		out |= O_TRUNC;
	if (dflags & 0x0800u)
		out |= O_EXCL;
	if (dflags & 0x100000u)
		out |= O_DIRECTORY;
	if (dflags & 0x1000000u)
		out |= O_CLOEXEC;
	return out;
}

static int darwin_dir_slot(uint64_t guest_dir) {
	uint64_t base = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_DIRS;
	if (guest_dir < base || (guest_dir - base) % 1088u != 0)
		return -1;
	uint64_t idx = (guest_dir - base) / 1088u;
	if (idx >= C64_DARWIN_DIR_LIMIT)
		return -1;
	return (int)idx;
}

static uint64_t darwin_dir_va(int slot) {
	return C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_DIRS + (uint64_t)slot * 1088u;
}

static double get_darg(const c64_guest_context *c, unsigned reg) {
	double v = 0.0;
	memcpy(&v, &c->v[reg].lo, sizeof(v));
	return v;
}

static void set_dret(c64_guest_context *c, double v) {
	uint64_t bits = 0;
	memcpy(&bits, &v, sizeof(bits));
	c->v[0].lo = bits;
	c->v[0].hi = 0;
}

static bool handle_math(c64_darwin_process *p, uint16_t sym_id) {
	c64_guest_context *c = &p->engine->context;
	double a = get_darg(c, 0u);
	double b = get_darg(c, 1u);
	switch (sym_id) {
	case DSYM_ACOS: set_dret(c, acos(a)); return true;
	case DSYM_ACOSH: set_dret(c, acosh(a)); return true;
	case DSYM_ASIN: set_dret(c, asin(a)); return true;
	case DSYM_ASINH: set_dret(c, asinh(a)); return true;
	case DSYM_ATAN: set_dret(c, atan(a)); return true;
	case DSYM_ATAN2: set_dret(c, atan2(a, b)); return true;
	case DSYM_ATANH: set_dret(c, atanh(a)); return true;
	case DSYM_CBRT: set_dret(c, cbrt(a)); return true;
	case DSYM_CEIL: set_dret(c, ceil(a)); return true;
	case DSYM_COS: set_dret(c, cos(a)); return true;
	case DSYM_COSH: set_dret(c, cosh(a)); return true;
	case DSYM_EXP: set_dret(c, exp(a)); return true;
	case DSYM_EXPM1: set_dret(c, expm1(a)); return true;
	case DSYM_FABS: set_dret(c, fabs(a)); return true;
	case DSYM_FLOOR: set_dret(c, floor(a)); return true;
	case DSYM_FMOD: set_dret(c, fmod(a, b)); return true;
	case DSYM_HYPOT: set_dret(c, hypot(a, b)); return true;
	case DSYM_LOG: set_dret(c, log(a)); return true;
	case DSYM_LOG10: set_dret(c, log10(a)); return true;
	case DSYM_LOG1P: set_dret(c, log1p(a)); return true;
	case DSYM_LOG2: set_dret(c, log2(a)); return true;
	case DSYM_MODF: {
		double ip = 0.0;
		double frac = modf(a, &ip);
		if (c->x[0]) {
			uint8_t raw[8];
			memcpy(raw, &ip, sizeof(ip));
			(void)c64_vm_write(p->vm, c->x[0], raw, sizeof(raw), nullptr);
		}
		set_dret(c, frac);
		return true;
	}
	case DSYM_POW: set_dret(c, pow(a, b)); return true;
	case DSYM_SIN: set_dret(c, sin(a)); return true;
	case DSYM_SINH: set_dret(c, sinh(a)); return true;
	case DSYM_SQRT: set_dret(c, sqrt(a)); return true;
	case DSYM_TAN: set_dret(c, tan(a)); return true;
	case DSYM_TANH: set_dret(c, tanh(a)); return true;
	case DSYM_TRUNC: set_dret(c, trunc(a)); return true;
	default: return false;
	}
}

static bool handle_posix_fd(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_OPEN: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		int lflags = darwin_open_flags_to_linux((uint32_t)c->x[1]);
		mode_t mode = 0666;
		if (lflags & O_CREAT) {
			uint8_t raw[8] = {0};
			(void)c64_vm_read(p->vm, c->sp, raw, 8u, nullptr);
			mode = (mode_t)(c64_load_le64(raw) & 07777u);
		}
		int hfd = path ? open(path, lflags, mode) : -1;
		int saved = errno;
		free(path);
		if (hfd < 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		int gfd = c64_darwin_alloc_fd(p, hfd, true);
		if (gfd < 0) {
			close(hfd);
			c64_darwin_set_errno(p, C64_DARWIN_EMFILE);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		c->x[0] = (uint64_t)gfd;
		return true;
	}
	case DSYM_CLOSE: {
		uint64_t gfd = c->x[0];
		if (gfd >= C64_DARWIN_FD_LIMIT || p->host_fds[gfd] < 0) {
			c64_darwin_set_errno(p, C64_DARWIN_EBADF);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		int r = p->fd_owned[gfd] ? close(p->host_fds[gfd]) : 0;
		p->host_fds[gfd] = -1;
		p->fd_owned[gfd] = false;
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_READ: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		uint64_t dst = c->x[1], len = c->x[2];
		if (hfd < 0) {
			c64_darwin_set_errno(p, C64_DARWIN_EBADF);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		if (len > 16u * 1024u * 1024u)
			len = 16u * 1024u * 1024u;
		uint8_t *buf = len ? malloc((size_t)len) : nullptr;
		if (len && !buf) {
			c64_darwin_set_errno(p, C64_DARWIN_ENOMEM);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		ssize_t n = len ? read(hfd, buf, (size_t)len) : 0;
		int saved = errno;
		if (n > 0)
			(void)c64_vm_write(p->vm, dst, buf, (size_t)n, nullptr);
		free(buf);
		if (n < 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)n;
		return true;
	}
	case DSYM_WRITE: {
		uint64_t gfd = c->x[0], src = c->x[1], len = c->x[2];
		if (len > 16u * 1024u * 1024u)
			len = 16u * 1024u * 1024u;
		uint8_t *buf = len ? malloc((size_t)len) : nullptr;
		if (len && !buf) {
			c64_darwin_set_errno(p, C64_DARWIN_ENOMEM);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		if (len && c64_vm_read(p->vm, src, buf, (size_t)len, nullptr) != C64_OK) {
			free(buf);
			c64_darwin_set_errno(p, C64_DARWIN_EFAULT);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		if (gfd == 1u || gfd == 2u) {
			bool ok = c64_darwin_write_std(p, (unsigned)gfd, buf, (size_t)len);
			free(buf);
			c->x[0] = ok ? len : (uint64_t)(int64_t)-1;
			return true;
		}
		int hfd = c64_darwin_get_host_fd(p, gfd);
		if (hfd < 0) {
			free(buf);
			c64_darwin_set_errno(p, C64_DARWIN_EBADF);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		ssize_t n = len ? write(hfd, buf, (size_t)len) : 0;
		int saved = errno;
		free(buf);
		if (n < 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)n;
		return true;
	}
	case DSYM_LSEEK: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		if (hfd < 0) {
			c64_darwin_set_errno(p, C64_DARWIN_EBADF);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		off_t r = lseek(hfd, (off_t)(int64_t)c->x[1], (int)(int32_t)c->x[2]);
		if (r < 0)
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_DUP:
	case DSYM_DUP2: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		if (hfd < 0) {
			c64_darwin_set_errno(p, C64_DARWIN_EBADF);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		int nh = dup(hfd);
		if (nh < 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		if (sym_id == DSYM_DUP2) {
			uint64_t dst = c->x[1];
			if (dst >= C64_DARWIN_FD_LIMIT) {
				close(nh);
				c64_darwin_set_errno(p, C64_DARWIN_EBADF);
				c->x[0] = (uint64_t)(int64_t)-1;
				return true;
			}
			if (p->fd_owned[dst] && p->host_fds[dst] >= 0)
				close(p->host_fds[dst]);
			p->host_fds[dst] = nh;
			p->fd_owned[dst] = true;
			c->x[0] = dst;
			return true;
		}
		int gfd = c64_darwin_alloc_fd(p, nh, true);
		if (gfd < 0) {
			close(nh);
			c64_darwin_set_errno(p, C64_DARWIN_EMFILE);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		c->x[0] = (uint64_t)gfd;
		return true;
	}
	case DSYM_PIPE: {
		int fds[2] = {-1, -1};
		if (pipe(fds) != 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		int g0 = c64_darwin_alloc_fd(p, fds[0], true);
		int g1 = g0 >= 0 ? c64_darwin_alloc_fd(p, fds[1], true) : -1;
		if (g0 < 0 || g1 < 0) {
			if (g0 >= 0) {
				p->host_fds[g0] = -1;
				p->fd_owned[g0] = false;
			}
			close(fds[0]);
			close(fds[1]);
			c64_darwin_set_errno(p, C64_DARWIN_EMFILE);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		uint8_t raw[8];
		c64_store_le32(raw, (uint32_t)g0);
		c64_store_le32(raw + 4u, (uint32_t)g1);
		(void)c64_vm_write(p->vm, c->x[0], raw, sizeof(raw), nullptr);
		c->x[0] = 0u;
		return true;
	}
	default:
		return false;
	}
}

static bool handle_posix_tty_mux(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_ISATTY: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		c->x[0] = (hfd >= 0 && p->config.desktop && isatty(hfd)) ? 1u : 0u;
		return true;
	}
	case DSYM_IOCTL: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		uint64_t req = c->x[1];
		if (hfd >= 0 && req == UINT64_C(0x40087468)) { /* Darwin TIOCGWINSZ */
			uint8_t arg_raw[8] = {0};
			(void)c64_vm_read(p->vm, c->sp, arg_raw, 8u, nullptr);
			uint64_t dst = c64_load_le64(arg_raw);
			struct winsize ws = {.ws_row = 24, .ws_col = 80};
			(void)ioctl(hfd, TIOCGWINSZ, &ws);
			if (ws.ws_row == 0)
				ws.ws_row = 24;
			if (ws.ws_col == 0)
				ws.ws_col = 80;
			if (dst) {
				uint8_t out[8];
				c64_store_le16(out + 0u, ws.ws_row);
				c64_store_le16(out + 2u, ws.ws_col);
				c64_store_le16(out + 4u, ws.ws_xpixel);
				c64_store_le16(out + 6u, ws.ws_ypixel);
				(void)c64_vm_write(p->vm, dst, out, sizeof(out), nullptr);
			}
			c->x[0] = 0u;
			return true;
		}
		c64_darwin_set_errno(p, C64_DARWIN_ENOTTY);
		c->x[0] = (uint64_t)(int64_t)-1;
		return true;
	}
	case DSYM_TCGETATTR: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		struct termios lt;
		if (hfd < 0 || !p->config.desktop || tcgetattr(hfd, &lt) != 0) {
			c64_darwin_set_errno(p, C64_DARWIN_ENOTTY);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		uint8_t dt[72];
		memset(dt, 0, sizeof(dt));
		uint64_t iflag = 0, oflag = 0, lflag = 0;
		if (lt.c_iflag & ICRNL)
			iflag |= 0x0100u;
		if (lt.c_iflag & IXON)
			iflag |= 0x0200u;
		if (lt.c_oflag & OPOST)
			oflag |= 0x0001u;
		if (lt.c_lflag & ECHO)
			lflag |= 0x0008u;
		if (lt.c_lflag & ISIG)
			lflag |= 0x0080u;
		if (lt.c_lflag & ICANON)
			lflag |= 0x0100u;
		if (lt.c_lflag & IEXTEN)
			lflag |= 0x0400u;
		c64_store_le64(dt + 0x00u, iflag);
		c64_store_le64(dt + 0x08u, oflag);
		c64_store_le64(dt + 0x18u, lflag);
		dt[0x20u + 16u] = lt.c_cc[VMIN];
		dt[0x20u + 17u] = lt.c_cc[VTIME];
		(void)c64_vm_write(p->vm, c->x[1], dt, sizeof(dt), nullptr);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_TCSETATTR: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		int action = (int)(int32_t)c->x[1];
		struct termios lt;
		uint8_t dt[72] = {0};
		if (hfd < 0 || !p->config.desktop || tcgetattr(hfd, &lt) != 0 ||
			c64_vm_read(p->vm, c->x[2], dt, sizeof(dt), nullptr) != C64_OK) {
			c64_darwin_set_errno(p, C64_DARWIN_ENOTTY);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		uint64_t iflag = c64_load_le64(dt + 0x00u);
		uint64_t oflag = c64_load_le64(dt + 0x08u);
		uint64_t lflag = c64_load_le64(dt + 0x18u);
		if (iflag & 0x0100u)
			lt.c_iflag |= ICRNL;
		else
			lt.c_iflag &= (tcflag_t)~ICRNL;
		if (iflag & 0x0200u)
			lt.c_iflag |= IXON;
		else
			lt.c_iflag &= (tcflag_t)~IXON;
		if (oflag & 0x0001u)
			lt.c_oflag |= OPOST;
		else
			lt.c_oflag &= (tcflag_t)~OPOST;
		if (lflag & 0x0008u)
			lt.c_lflag |= ECHO;
		else
			lt.c_lflag &= (tcflag_t)~ECHO;
		if (lflag & 0x0080u)
			lt.c_lflag |= ISIG;
		else
			lt.c_lflag &= (tcflag_t)~ISIG;
		if (lflag & 0x0100u)
			lt.c_lflag |= ICANON;
		else
			lt.c_lflag &= (tcflag_t)~ICANON;
		if (lflag & 0x0400u)
			lt.c_lflag |= IEXTEN;
		else
			lt.c_lflag &= (tcflag_t)~IEXTEN;
		lt.c_cc[VMIN] = dt[0x20u + 16u];
		lt.c_cc[VTIME] = dt[0x20u + 17u];
		int lopt = action == 1 ? TCSADRAIN : (action == 2 ? TCSAFLUSH : TCSANOW);
		c->x[0] = (uint64_t)(int64_t)tcsetattr(hfd, lopt, &lt);
		return true;
	}
	case DSYM_TTYNAME: {
		const char *s = "/dev/tty";
		(void)c64_vm_write(p->vm, C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH, s, 9u,
							nullptr);
		c->x[0] = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH;
		return true;
	}
	case DSYM_FD_SET_CHK:
		c->x[0] = 1u;
		return true;
	case DSYM_SELECT: {
		int nfds = (int)(int32_t)c->x[0];
		uint64_t r_va = c->x[1], w_va = c->x[2], e_va = c->x[3], tv_va = c->x[4];
		if (nfds < 0)
			nfds = 0;
		if (nfds > (int)C64_DARWIN_FD_LIMIT)
			nfds = (int)C64_DARWIN_FD_LIMIT;
		uint8_t rbits[128] = {0}, wbits[128] = {0}, ebits[128] = {0};
		if (r_va)
			(void)c64_vm_read(p->vm, r_va, rbits, sizeof(rbits), nullptr);
		if (w_va)
			(void)c64_vm_read(p->vm, w_va, wbits, sizeof(wbits), nullptr);
		if (e_va)
			(void)c64_vm_read(p->vm, e_va, ebits, sizeof(ebits), nullptr);
		fd_set rfds, wfds, efds;
		FD_ZERO(&rfds);
		FD_ZERO(&wfds);
		FD_ZERO(&efds);
		int max_hfd = -1;
		for (int g = 0; g < nfds; ++g) {
			int hfd = c64_darwin_get_host_fd(p, (uint64_t)g);
			if (hfd < 0 || hfd >= FD_SETSIZE)
				continue;
			unsigned byte = (unsigned)g / 8u, bit = 1u << ((unsigned)g & 7u);
			if (r_va && (rbits[byte] & bit)) {
				FD_SET(hfd, &rfds);
				if (hfd > max_hfd)
					max_hfd = hfd;
			}
			if (w_va && (wbits[byte] & bit)) {
				FD_SET(hfd, &wfds);
				if (hfd > max_hfd)
					max_hfd = hfd;
			}
			if (e_va && (ebits[byte] & bit)) {
				FD_SET(hfd, &efds);
				if (hfd > max_hfd)
					max_hfd = hfd;
			}
		}
		struct timeval tv = {0};
		struct timeval *tvp = nullptr;
		if (tv_va) {
			uint8_t traw[16] = {0};
			if (c64_vm_read(p->vm, tv_va, traw, sizeof(traw), nullptr) == C64_OK) {
				tv.tv_sec = (time_t)(int64_t)c64_load_le64(traw);
				tv.tv_usec = (suseconds_t)(int32_t)c64_load_le32(traw + 8u);
				tvp = &tv;
			}
		}
		int r = select(max_hfd + 1, r_va ? &rfds : nullptr, w_va ? &wfds : nullptr,
						e_va ? &efds : nullptr, tvp);
		if (r < 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
		} else {
			uint8_t out_r[128] = {0}, out_w[128] = {0}, out_e[128] = {0};
			for (int g = 0; g < nfds; ++g) {
				int hfd = c64_darwin_get_host_fd(p, (uint64_t)g);
				if (hfd < 0 || hfd >= FD_SETSIZE)
					continue;
				unsigned byte = (unsigned)g / 8u, bit = 1u << ((unsigned)g & 7u);
				if (r_va && FD_ISSET(hfd, &rfds))
					out_r[byte] |= (uint8_t)bit;
				if (w_va && FD_ISSET(hfd, &wfds))
					out_w[byte] |= (uint8_t)bit;
				if (e_va && FD_ISSET(hfd, &efds))
					out_e[byte] |= (uint8_t)bit;
			}
			size_t nbytes = (size_t)((nfds + 7) / 8);
			if (r_va && nbytes)
				(void)c64_vm_write(p->vm, r_va, out_r, nbytes, nullptr);
			if (w_va && nbytes)
				(void)c64_vm_write(p->vm, w_va, out_w, nbytes, nullptr);
			if (e_va && nbytes)
				(void)c64_vm_write(p->vm, e_va, out_e, nbytes, nullptr);
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_POLL: {
		uint64_t fds_va = c->x[0], nfds = c->x[1];
		int timeout = (int)(int32_t)c->x[2];
		if (nfds > 64u)
			nfds = 64u;
		struct pollfd pfds[64];
		for (uint64_t i = 0; i < nfds; ++i) {
			uint8_t raw[8];
			(void)c64_vm_read(p->vm, fds_va + i * 8u, raw, 8u, nullptr);
			int gfd = (int)(int32_t)c64_load_le32(raw);
			pfds[i].fd = gfd >= 0 ? c64_darwin_get_host_fd(p, (uint64_t)gfd) : -1;
			pfds[i].events = (short)c64_load_le16(raw + 4u);
			pfds[i].revents = 0;
		}
		int r = poll(pfds, (nfds_t)nfds, timeout);
		if (r < 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
		} else {
			for (uint64_t i = 0; i < nfds; ++i) {
				uint8_t rev[2];
				c64_store_le16(rev, (uint16_t)pfds[i].revents);
				(void)c64_vm_write(p->vm, fds_va + i * 8u + 6u, rev, 2u, nullptr);
			}
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	default:
		return false;
	}
}

static bool handle_posix_fs(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_STAT:
	case DSYM_LSTAT: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		struct stat st;
		int r = path ? (sym_id == DSYM_STAT ? stat(path, &st) : lstat(path, &st)) : -1;
		int saved = errno;
		free(path);
		if (r != 0) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		uint8_t dst[144];
		darwin_store_stat(dst, &st);
		(void)c64_vm_write(p->vm, c->x[1], dst, sizeof(dst), nullptr);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_FSTAT: {
		int hfd = c64_darwin_get_host_fd(p, c->x[0]);
		struct stat st;
		if (hfd < 0 || fstat(hfd, &st) != 0) {
			c64_darwin_set_errno(p, hfd < 0 ? C64_DARWIN_EBADF : c64_darwin_errno(errno));
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		uint8_t dst[144];
		darwin_store_stat(dst, &st);
		(void)c64_vm_write(p->vm, c->x[1], dst, sizeof(dst), nullptr);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_READLINK: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		uint64_t dst = c->x[1], cap = c->x[2];
		if (!path || cap == 0) {
			free(path);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		if (cap > 65536u)
			cap = 65536u;
		char *buf = malloc((size_t)cap);
		if (!buf) {
			free(path);
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		ssize_t n = readlink(path, buf, (size_t)cap);
		int saved = errno;
		free(path);
		if (n >= 0)
			(void)c64_vm_write(p->vm, dst, buf, (size_t)n, nullptr);
		else
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		free(buf);
		c->x[0] = (uint64_t)(int64_t)n;
		return true;
	}
	case DSYM_REALPATH: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		uint64_t dst = c->x[1];
		char resolved[PATH_MAX];
		char *r = path ? realpath(path, resolved) : nullptr;
		int saved = errno;
		free(path);
		if (!r) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = 0u;
			return true;
		}
		if (dst) {
			(void)c64_vm_write(p->vm, dst, resolved, strlen(resolved) + 1u, nullptr);
			c->x[0] = dst;
		} else {
			c->x[0] = c64_darwin_guest_strdup(p, resolved);
		}
		return true;
	}
	case DSYM_REMOVE:
	case DSYM_UNLINK: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		int r = path ? (sym_id == DSYM_UNLINK ? unlink(path) : remove(path)) : -1;
		int saved = errno;
		free(path);
		if (r != 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_RENAME:
	case DSYM_SYMLINK: {
		char *a = sym_id == DSYM_RENAME ? c64_darwin_read_path(p->vm, c->x[0])
										: c64_darwin_read_cstr(p->vm, c->x[0], 4096u);
		char *b = c64_darwin_read_path(p->vm, c->x[1]);
		int r = (a && b) ? (sym_id == DSYM_RENAME ? rename(a, b) : symlink(a, b)) : -1;
		int saved = errno;
		free(a);
		free(b);
		if (r != 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_MKDIR: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		int r = path ? mkdir(path, (mode_t)(c->x[1] & 07777u)) : -1;
		int saved = errno;
		free(path);
		if (r != 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_CHDIR: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		int r = path ? chdir(path) : -1;
		int saved = errno;
		free(path);
		if (r != 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_GETCWD: {
		uint64_t dst = c->x[0], cap = c->x[1];
		char buf[PATH_MAX];
		if (!getcwd(buf, sizeof(buf))) {
			c64_darwin_set_errno(p, c64_darwin_errno(errno));
			c->x[0] = 0u;
			return true;
		}
		size_t need = strlen(buf) + 1u;
		if (!dst) {
			c->x[0] = c64_darwin_guest_strdup(p, buf);
			return true;
		}
		if (need > cap) {
			c64_darwin_set_errno(p, C64_DARWIN_ERANGE);
			c->x[0] = 0u;
			return true;
		}
		(void)c64_vm_write(p->vm, dst, buf, need, nullptr);
		c->x[0] = dst;
		return true;
	}
	case DSYM_UTIMES: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		struct timeval tv[2];
		struct timeval *tvp = nullptr;
		if (c->x[1]) {
			uint8_t raw[32];
			if (c64_vm_read(p->vm, c->x[1], raw, sizeof(raw), nullptr) == C64_OK) {
				tv[0].tv_sec = (time_t)(int64_t)c64_load_le64(raw + 0u);
				tv[0].tv_usec = (suseconds_t)(int32_t)c64_load_le32(raw + 8u);
				tv[1].tv_sec = (time_t)(int64_t)c64_load_le64(raw + 16u);
				tv[1].tv_usec = (suseconds_t)(int32_t)c64_load_le32(raw + 24u);
				tvp = tv;
			}
		}
		int r = path ? utimes(path, tvp) : -1;
		int saved = errno;
		free(path);
		if (r != 0)
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	default:
		return false;
	}
}

static bool handle_posix_dir(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_OPENDIR: {
		char *path = c64_darwin_read_path(p->vm, c->x[0]);
		DIR *d = path ? opendir(path) : nullptr;
		int saved = errno;
		free(path);
		if (!d) {
			c64_darwin_set_errno(p, c64_darwin_errno(saved));
			c->x[0] = 0u;
			return true;
		}
		int slot = -1;
		for (int i = 0; i < (int)C64_DARWIN_DIR_LIMIT; ++i) {
			if (!p->dirs[i]) {
				p->dirs[i] = d;
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			closedir(d);
			c64_darwin_set_errno(p, C64_DARWIN_EMFILE);
			c->x[0] = 0u;
			return true;
		}
		c->x[0] = darwin_dir_va(slot);
		return true;
	}
	case DSYM_READDIR: {
		int slot = darwin_dir_slot(c->x[0]);
		if (slot < 0 || !p->dirs[slot]) {
			c->x[0] = 0u;
			return true;
		}
		struct dirent *de = readdir(p->dirs[slot]);
		if (!de) {
			c->x[0] = 0u;
			return true;
		}
		uint8_t out[1088];
		memset(out, 0, sizeof(out));
		size_t nlen = strlen(de->d_name);
		if (nlen > 1023u)
			nlen = 1023u;
		uint16_t reclen = (uint16_t)((21u + nlen + 1u + 7u) & ~7u);
		c64_store_le64(out + 0u, (uint64_t)de->d_ino);
		c64_store_le64(out + 8u, (uint64_t)de->d_off);
		c64_store_le16(out + 16u, reclen);
		c64_store_le16(out + 18u, (uint16_t)nlen);
		out[20] = (uint8_t)de->d_type;
		memcpy(out + 21u, de->d_name, nlen);
		out[21u + nlen] = 0;
		uint64_t va = darwin_dir_va(slot);
		(void)c64_vm_write(p->vm, va, out, sizeof(out), nullptr);
		c->x[0] = va;
		return true;
	}
	case DSYM_CLOSEDIR: {
		int slot = darwin_dir_slot(c->x[0]);
		if (slot < 0 || !p->dirs[slot]) {
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		int r = closedir(p->dirs[slot]);
		p->dirs[slot] = nullptr;
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	default:
		return false;
	}
}

static bool handle_posix_proc(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_GETPID:
		c->x[0] = p->pid;
		return true;
	case DSYM_GETUID:
		c->x[0] = (uint64_t)getuid();
		return true;
	case DSYM_RAND:
		c->x[0] = (uint64_t)(int64_t)rand();
		return true;
	case DSYM_SRAND:
		srand((unsigned)c->x[0]);
		return true;
	case DSYM_SIGACTION:
	case DSYM_SETITIMER:
		c->x[0] = 0u;
		return true;
	case DSYM_SYSTEM:
	case DSYM_NET_FAIL:
		c64_darwin_set_errno(p, C64_DARWIN_ENOSYS);
		c->x[0] = (uint64_t)(int64_t)-1;
		return true;
	case DSYM_GETPWUID: {
		uint32_t uid = (uint32_t)c->x[0];
		char name[128] = "user";
		if (!lookup_etc_id_name("/etc/passwd", uid, name, sizeof(name)))
			snprintf(name, sizeof(name), "%u", uid);
		uint64_t base = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH + 512u;
		uint64_t name_va = base + 96u;
		size_t nl = strlen(name) + 1u;
		uint8_t st[96];
		memset(st, 0, sizeof(st));
		c64_store_le64(st + 0u, name_va);
		c64_store_le32(st + 16u, uid);
		c64_store_le32(st + 20u, uid);
		(void)c64_vm_write(p->vm, base, st, sizeof(st), nullptr);
		(void)c64_vm_write(p->vm, name_va, name, nl, nullptr);
		c->x[0] = base;
		return true;
	}
	case DSYM_GETGRGID: {
		uint32_t gid = (uint32_t)c->x[0];
		char name[128] = "staff";
		if (!lookup_etc_id_name("/etc/group", gid, name, sizeof(name)))
			snprintf(name, sizeof(name), "%u", gid);
		uint64_t base = C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_STR_SCRATCH + 768u;
		uint64_t name_va = base + 48u;
		size_t nl = strlen(name) + 1u;
		uint8_t st[48];
		memset(st, 0, sizeof(st));
		c64_store_le64(st + 0u, name_va);
		c64_store_le32(st + 16u, gid);
		(void)c64_vm_write(p->vm, base, st, sizeof(st), nullptr);
		(void)c64_vm_write(p->vm, name_va, name, nl, nullptr);
		c->x[0] = base;
		return true;
	}
	case DSYM_GETHOSTNAME: {
		char buf[256] = "darwin";
		(void)gethostname(buf, sizeof(buf) - 1u);
		size_t n = strlen(buf) + 1u;
		if (c->x[1] < n)
			n = (size_t)c->x[1];
		if (n)
			(void)c64_vm_write(p->vm, c->x[0], buf, n, nullptr);
		c->x[0] = 0u;
		return true;
	}
	case DSYM_SETUID:
	case DSYM_SETGID:
		c->x[0] = 0u;
		return true;
	case DSYM_KILL:
	case DSYM_FORK:
	case DSYM_EXECVE:
	case DSYM_WAITPID:
	case DSYM_POPEN:
	case DSYM_PCLOSE:
		c64_darwin_set_errno(p, C64_DARWIN_ENOSYS);
		c->x[0] = sym_id == DSYM_POPEN ? 0u : (uint64_t)(int64_t)-1;
		return true;
	default:
		return false;
	}
}

static bool handle_posix_time(c64_darwin_process *p, c64_guest_context *c, uint16_t sym_id) {
	switch (sym_id) {
	case DSYM_TIME: {
		time_t t = time(nullptr);
		if (c->x[0]) {
			uint8_t raw[8];
			c64_store_le64(raw, (uint64_t)t);
			(void)c64_vm_write(p->vm, c->x[0], raw, 8u, nullptr);
		}
		c->x[0] = (uint64_t)t;
		return true;
	}
	case DSYM_LOCALTIME:
	case DSYM_LOCALTIME_R:
	case DSYM_GMTIME: {
		uint8_t raw[8] = {0};
		(void)c64_vm_read(p->vm, c->x[0], raw, 8u, nullptr);
		time_t t = (time_t)(int64_t)c64_load_le64(raw);
		struct tm res;
		struct tm *ok = sym_id == DSYM_GMTIME ? gmtime_r(&t, &res) : localtime_r(&t, &res);
		if (!ok) {
			c->x[0] = 0u;
			return true;
		}
		uint64_t dst = sym_id == DSYM_LOCALTIME_R ? c->x[1]
												: (C64_DARWIN_DATA_BASE + C64_DARWIN_OFF_TM_SCRATCH);
		darwin_store_tm(p->vm, dst, &res);
		c->x[0] = dst;
		return true;
	}
	case DSYM_STRFTIME: {
		uint64_t dst = c->x[0], cap = c->x[1];
		char *fmt = c64_darwin_read_cstr(p->vm, c->x[2], 1024u);
		struct tm tm;
		if (!fmt || !cap || !darwin_read_tm(p->vm, c->x[3], &tm)) {
			free(fmt);
			c->x[0] = 0u;
			return true;
		}
		if (cap > 65536u)
			cap = 65536u;
		char *buf = malloc((size_t)cap);
		if (!buf) {
			free(fmt);
			c->x[0] = 0u;
			return true;
		}
		/* Suppress -Wformat-nonliteral by using POSIX strftime on a validated buffer. */
		size_t (*fn)(char *, size_t, const char *, const struct tm *) = strftime;
		size_t n = fn(buf, (size_t)cap, fmt, &tm);
		free(fmt);
		if (n || cap)
			(void)c64_vm_write(p->vm, dst, buf, n + 1u, nullptr);
		free(buf);
		c->x[0] = n;
		return true;
	}
	case DSYM_GETTIMEOFDAY: {
		struct timeval tv;
		int r = gettimeofday(&tv, nullptr);
		if (r == 0 && c->x[0]) {
			uint8_t raw[16];
			c64_store_le64(raw, (uint64_t)tv.tv_sec);
			c64_store_le32(raw + 8u, (uint32_t)tv.tv_usec);
			c64_store_le32(raw + 12u, 0u);
			(void)c64_vm_write(p->vm, c->x[0], raw, sizeof(raw), nullptr);
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_CLOCK:
		c->x[0] = (uint64_t)clock();
		return true;
	case DSYM_CLOCK_GETTIME: {
		int dclk = (int)(int32_t)c->x[0];
		clockid_t lclk = CLOCK_REALTIME;
		if (dclk == 6 || dclk == 4 || dclk == 8)
			lclk = CLOCK_MONOTONIC;
		else if (dclk == 12)
			lclk = CLOCK_PROCESS_CPUTIME_ID;
		else if (dclk == 16)
			lclk = CLOCK_THREAD_CPUTIME_ID;
		struct timespec ts;
		int r = clock_gettime(lclk, &ts);
		if (r == 0 && c->x[1]) {
			uint8_t raw[16];
			c64_store_le64(raw, (uint64_t)ts.tv_sec);
			c64_store_le64(raw + 8u, (uint64_t)ts.tv_nsec);
			(void)c64_vm_write(p->vm, c->x[1], raw, sizeof(raw), nullptr);
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	case DSYM_USLEEP: {
		uint64_t usec = c->x[0];
		struct timespec req = {
			.tv_sec = (time_t)(usec / 1000000u),
			.tv_nsec = (long)((usec % 1000000u) * 1000u),
		};
		c->x[0] = (uint64_t)(int64_t)nanosleep(&req, nullptr);
		return true;
	}
	case DSYM_NANOSLEEP: {
		uint8_t raw[16] = {0};
		if (c64_vm_read(p->vm, c->x[0], raw, sizeof(raw), nullptr) != C64_OK) {
			c->x[0] = (uint64_t)(int64_t)-1;
			return true;
		}
		struct timespec req = {
			.tv_sec = (time_t)(int64_t)c64_load_le64(raw),
			.tv_nsec = (long)(int64_t)c64_load_le64(raw + 8u),
		};
		struct timespec rem = {0};
		int r = nanosleep(&req, &rem);
		if (r != 0 && c->x[1]) {
			c64_store_le64(raw, (uint64_t)rem.tv_sec);
			c64_store_le64(raw + 8u, (uint64_t)rem.tv_nsec);
			(void)c64_vm_write(p->vm, c->x[1], raw, sizeof(raw), nullptr);
		}
		c->x[0] = (uint64_t)(int64_t)r;
		return true;
	}
	default:
		return false;
	}
}

bool c64_darwin_libsystem_posix_call(c64_darwin_process *p, uint16_t sym_id) {
	if (sym_id >= DSYM_ACOS && sym_id <= DSYM_TRUNC)
		return handle_math(p, sym_id);
	c64_guest_context *c = &p->engine->context;
	if (handle_posix_fd(p, c, sym_id))
		return true;
	if (handle_posix_tty_mux(p, c, sym_id))
		return true;
	if (handle_posix_fs(p, c, sym_id))
		return true;
	if (handle_posix_dir(p, c, sym_id))
		return true;
	if (handle_posix_proc(p, c, sym_id))
		return true;
	return handle_posix_time(p, c, sym_id);
}
