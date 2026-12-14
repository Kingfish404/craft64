#define _GNU_SOURCE
#include "os/darwin/internal.h"
#include "core/base/endian.h"
#include "core/host/linux/host.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int c64_darwin_errno(int host_errno) {
	switch (host_errno) {
	case EPERM: return C64_DARWIN_EPERM;
	case ENOENT: return C64_DARWIN_ENOENT;
	case ESRCH: return C64_DARWIN_ESRCH;
	case EINTR: return C64_DARWIN_EINTR;
	case EIO: return C64_DARWIN_EIO;
	case EBADF: return C64_DARWIN_EBADF;
	case ENOMEM: return C64_DARWIN_ENOMEM;
	case EACCES: return C64_DARWIN_EACCES;
	case EFAULT: return C64_DARWIN_EFAULT;
	case EEXIST: return C64_DARWIN_EEXIST;
	case ENOTDIR: return C64_DARWIN_ENOTDIR;
	case EISDIR: return C64_DARWIN_EISDIR;
	case EINVAL: return C64_DARWIN_EINVAL;
	case EMFILE: return C64_DARWIN_EMFILE;
	case EPIPE: return C64_DARWIN_EPIPE;
	case ERANGE: return C64_DARWIN_ERANGE;
	case EAGAIN: return C64_DARWIN_EAGAIN;
	default: return C64_DARWIN_ENOSYS;
	}
}

static void bsd_ok(c64_guest_context *c, uint64_t r0) {
	c->x[0] = r0;
	c->nzcv &= ~(UINT32_C(1) << 29);
}

static void bsd_err(c64_guest_context *c, int err) {
	c->x[0] = (uint64_t)(unsigned)err;
	c->nzcv |= UINT32_C(1) << 29;
}

static bool capture_stream(c64_darwin_process *p, unsigned idx, const uint8_t *buf, size_t n) {
	if (idx > 1u)
		return false;
	if (!n)
		return true;
	size_t need = p->stream_len[idx] + n;
	if (need > p->stream_cap[idx]) {
		size_t cap = p->stream_cap[idx] ? p->stream_cap[idx] * 2u : 256u;
		while (cap < need)
			cap *= 2u;
		uint8_t *grown = realloc(p->streams[idx], cap);
		if (!grown)
			return false;
		p->streams[idx] = grown;
		p->stream_cap[idx] = cap;
	}
	memcpy(p->streams[idx] + p->stream_len[idx], buf, n);
	p->stream_len[idx] += n;
	return true;
}

bool c64_darwin_write_std(c64_darwin_process *p, unsigned fd, const void *buf, size_t len) {
	if ((fd != 1u && fd != 2u) || (!buf && len))
		return false;
	if (!len)
		return true;
	if (p->config.services.output)
		return p->config.services.output(p->config.services.opaque, fd,
										(c64_byte_span){(const uint8_t *)buf, len}) > 0;
	if (!p->config.desktop)
		return capture_stream(p, fd - 1u, (const uint8_t *)buf, len);
	int target = p->host_fds[fd] >= 0 ? p->host_fds[fd] : (int)fd;
	const uint8_t *cur = buf;
	size_t rem = len;
	while (rem > 0) {
		ssize_t n = write(target, cur, rem);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		cur += (size_t)n;
		rem -= (size_t)n;
	}
	return true;
}

static void handle_write(c64_darwin_process *p, const uint64_t a[6]) {
	c64_guest_context *c = &p->engine->context;
	uint64_t fd = a[0], addr = a[1], len = a[2];
	if (fd >= C64_DARWIN_FD_LIMIT) {
		bsd_err(c, C64_DARWIN_EBADF);
		return;
	}
	int hfd = p->host_fds[fd];
	bool is_std = fd == 1u || fd == 2u;
	if (!is_std && hfd < 0) {
		bsd_err(c, C64_DARWIN_EBADF);
		return;
	}
	if (len == 0) {
		bsd_ok(c, 0);
		return;
	}
	if (len > 16u * 1024u * 1024u)
		len = 16u * 1024u * 1024u;
	uint8_t *buf = malloc((size_t)len);
	if (!buf) {
		bsd_err(c, C64_DARWIN_ENOMEM);
		return;
	}
	if (c64_vm_read(p->vm, addr, buf, (size_t)len, nullptr) != C64_OK) {
		free(buf);
		bsd_err(c, C64_DARWIN_EFAULT);
		return;
	}
	if (is_std && p->config.services.output) {
		size_t w = p->config.services.output(p->config.services.opaque, (unsigned)fd,
											(c64_byte_span){buf, (size_t)len});
		free(buf);
		if (w == 0)
			bsd_err(c, C64_DARWIN_EIO);
		else
			bsd_ok(c, (uint64_t)w);
		return;
	}
	if (is_std && !p->config.desktop) {
		bool ok = capture_stream(p, (unsigned)(fd - 1u), buf, (size_t)len);
		free(buf);
		if (!ok)
			bsd_err(c, C64_DARWIN_ENOMEM);
		else
			bsd_ok(c, len);
		return;
	}
	int target = hfd >= 0 ? hfd : (int)fd;
	ssize_t n = write(target, buf, (size_t)len);
	int saved = errno;
	free(buf);
	if (n < 0)
		bsd_err(c, c64_darwin_errno(saved));
	else
		bsd_ok(c, (uint64_t)n);
}

static void handle_mmap(c64_darwin_process *p, const uint64_t a[6]) {
	c64_guest_context *c = &p->engine->context;
	uint64_t hint = a[0], len = a[1], prot = a[2], flags = a[3];
	if (len == 0) {
		bsd_err(c, C64_DARWIN_EINVAL);
		return;
	}
	uint64_t aligned = (len + C64_DARWIN_PAGE_SIZE - 1u) & ~(uint64_t)(C64_DARWIN_PAGE_SIZE - 1u);
	if (aligned < len) {
		bsd_err(c, C64_DARWIN_ENOMEM);
		return;
	}
	bool map_fixed = (flags & 0x0010u) != 0;
	bool map_anon = (flags & 0x1000u) != 0;
	if (!map_anon) {
		bsd_err(c, C64_DARWIN_ENOSYS);
		return;
	}
	uint64_t addr = map_fixed ? hint : p->mmap_cursor;
	if ((addr % C64_DARWIN_PAGE_SIZE) != 0) {
		bsd_err(c, C64_DARWIN_EINVAL);
		return;
	}
	unsigned perm = 0;
	if (prot & 1u)
		perm |= C64_PERM_READ;
	if (prot & 2u)
		perm |= C64_PERM_WRITE;
	if (prot & 4u)
		perm |= C64_PERM_EXEC;
	/* Enforce strict W^X even when Darwin requests MAP_JIT (0x0800) with RWX. */
	if ((flags & 0x0800u) && (perm & C64_PERM_WRITE) && (perm & C64_PERM_EXEC))
		perm &= ~(unsigned)C64_PERM_EXEC;
	if (map_fixed)
		(void)c64_darwin_vm_unmap(p->vm, addr, aligned);
	c64_status st = c64_darwin_vm_map(p->vm, addr, aligned, perm);
	if (st != C64_OK) {
		bsd_err(c, C64_DARWIN_ENOMEM);
		return;
	}
	if (!map_fixed)
		p->mmap_cursor = addr + aligned;
	bsd_ok(c, addr);
}

static void handle_sysctlbyname(c64_darwin_process *p, const uint64_t a[6]) {
	c64_guest_context *c = &p->engine->context;
	char name[128] = {0};
	size_t n = 0;
	while (n + 1 < sizeof(name)) {
		uint8_t ch = 0;
		if (c64_vm_read(p->vm, a[0] + n, &ch, 1, nullptr) != C64_OK) {
			bsd_err(c, C64_DARWIN_EFAULT);
			return;
		}
		name[n++] = (char)ch;
		if (!ch)
			break;
	}
	uint8_t val[32] = {0};
	size_t vlen = 0;
	if (!strcmp(name, "hw.pagesize") || !strcmp(name, "vm.pagesize")) {
		c64_store_le32(val, C64_DARWIN_PAGE_SIZE);
		vlen = 4;
	} else if (!strcmp(name, "hw.optional.arm64") || !strcmp(name, "hw.ncpu") ||
				!strcmp(name, "hw.logicalcpu") || !strcmp(name, "hw.physicalcpu")) {
		c64_store_le32(val, 1u);
		vlen = 4;
	} else if (!strcmp(name, "kern.ostype")) {
		memcpy(val, "Darwin", 7);
		vlen = 7;
	} else if (!strcmp(name, "hw.machine")) {
		memcpy(val, "arm64", 6);
		vlen = 6;
	} else {
		bsd_err(c, C64_DARWIN_ENOENT);
		return;
	}
	uint64_t oldlen = 0;
	if (a[3] && c64_vm_read(p->vm, a[3], &oldlen, sizeof(oldlen), nullptr) != C64_OK) {
		bsd_err(c, C64_DARWIN_EFAULT);
		return;
	}
	if (a[2]) {
		if (oldlen < vlen) {
			uint64_t need = vlen;
			if (a[3])
				(void)c64_vm_write(p->vm, a[3], &need, sizeof(need), nullptr);
			bsd_err(c, C64_DARWIN_ENOMEM);
			return;
		}
		if (c64_vm_write(p->vm, a[2], val, vlen, nullptr) != C64_OK) {
			bsd_err(c, C64_DARWIN_EFAULT);
			return;
		}
	}
	if (a[3]) {
		uint64_t wrote = vlen;
		if (c64_vm_write(p->vm, a[3], &wrote, sizeof(wrote), nullptr) != C64_OK) {
			bsd_err(c, C64_DARWIN_EFAULT);
			return;
		}
	}
	bsd_ok(c, 0);
}

static void handle_bsd(c64_darwin_process *p, uint64_t nr, const uint64_t a[6]) {
	c64_guest_context *c = &p->engine->context;
	switch (nr) {
	case 1: /* exit */
		p->exited = true;
		p->exit_status = (uint8_t)(a[0] & 0xffu);
		c64_engine_process_exit(p->engine, p->exit_status);
		bsd_ok(c, 0);
		return;
	case 4: /* write */
		handle_write(p, a);
		return;
	case 6: /* close */
		if (a[0] >= C64_DARWIN_FD_LIMIT || p->host_fds[a[0]] < 0) {
			bsd_err(c, C64_DARWIN_EBADF);
			return;
		}
		if (p->fd_owned[a[0]])
			close(p->host_fds[a[0]]);
		p->host_fds[a[0]] = -1;
		p->fd_owned[a[0]] = false;
		bsd_ok(c, 0);
		return;
	case 20: /* getpid */
		bsd_ok(c, p->pid);
		return;
	case 24: /* getuid */
	case 25: /* geteuid */
	case 43: /* getegid */
	case 47: /* getgid */
	case 327: /* issetugid */
		bsd_ok(c, 0);
		return;
	case 39: /* getppid */
		bsd_ok(c, 1);
		return;
	case 73: { /* munmap */
		uint64_t aligned = (a[1] + C64_DARWIN_PAGE_SIZE - 1u) &
							~(uint64_t)(C64_DARWIN_PAGE_SIZE - 1u);
		if (!a[1] || c64_darwin_vm_unmap(p->vm, a[0], aligned) != C64_OK)
			bsd_err(c, C64_DARWIN_EINVAL);
		else
			bsd_ok(c, 0);
		return;
	}
	case 74: { /* mprotect */
		uint64_t aligned = (a[1] + C64_DARWIN_PAGE_SIZE - 1u) &
							~(uint64_t)(C64_DARWIN_PAGE_SIZE - 1u);
		unsigned perm = 0;
		if (a[2] & 1u)
			perm |= C64_PERM_READ;
		if (a[2] & 2u)
			perm |= C64_PERM_WRITE;
		if (a[2] & 4u)
			perm |= C64_PERM_EXEC;
		if (!a[1] || c64_darwin_vm_protect(p->vm, a[0], aligned, perm) != C64_OK)
			bsd_err(c, C64_DARWIN_EINVAL);
		else
			bsd_ok(c, 0);
		return;
	}
	case 169: /* csops */
	case 170: /* csops_audittoken */
		if (a[1] == 0u && a[2] && a[3] >= 4u) {
			uint32_t valid = 0x00000001u; /* CS_VALID */
			if (c64_vm_write(p->vm, a[2], &valid, sizeof(valid), nullptr) != C64_OK) {
				bsd_err(c, C64_DARWIN_EFAULT);
				return;
			}
		}
		bsd_ok(c, 0);
		return;
	case 197: /* mmap */
		handle_mmap(p, a);
		return;
	case 274: /* sysctlbyname */
		handle_sysctlbyname(p, a);
		return;
	case 372: /* thread_selfid */
		bsd_ok(c, p->pid);
		return;
	case 515: { /* ulock_wait */
		uint32_t cur = 0;
		if (c64_vm_read(p->vm, a[1], &cur, sizeof(cur), nullptr) != C64_OK) {
			bsd_err(c, C64_DARWIN_EFAULT);
			return;
		}
		if (cur != (uint32_t)a[2]) {
			bsd_ok(c, 0);
			return;
		}
		bsd_err(c, C64_DARWIN_EAGAIN);
		return;
	}
	case 516: /* ulock_wake */
		bsd_ok(c, 0);
		return;
	default:
		bsd_err(c, C64_DARWIN_ENOSYS);
		return;
	}
}

static void handle_mach_trap(c64_darwin_process *p, int64_t trap) {
	c64_guest_context *c = &p->engine->context;
	switch (trap) {
	case -26: /* mach_reply_port */
		c->x[0] = ++p->next_port;
		return;
	case -27: /* thread_self_trap */
		c->x[0] = 0x103u;
		return;
	case -28: /* task_self_trap */
		c->x[0] = 0x203u;
		return;
	case -29: /* host_self_trap */
		c->x[0] = 0x303u;
		return;
	case -89: { /* mach_timebase_info_trap */
		uint8_t info[8];
		c64_store_le32(info, 1u);
		c64_store_le32(info + 4, 1u);
		c->x[0] = c64_vm_write(p->vm, c->x[0], info, sizeof(info), nullptr) == C64_OK ? 0u : 5u;
		return;
	}
	case -59: /* swtch_pri */
	case -60: /* swtch */
		c->x[0] = 0u;
		return;
	default:
		c->x[0] = 46u; /* KERN_NOT_SUPPORTED */
		return;
	}
}

bool c64_darwin_dispatch_svc(c64_darwin_process *p, uint16_t svc_imm) {
	if (!p || svc_imm != 0x80u)
		return false;
	c64_guest_context *c = &p->engine->context;
	int64_t x16 = (int64_t)c->x[16];
	if (c->x[16] == UINT64_C(0x80000000)) {
		/* ARM64 MD trap: thread_set_tsd_base(x0) */
		c->tpidrro_el0 = c->x[0] & ~UINT64_C(7);
		c->x[0] = 0;
		return true;
	}
	if (c->x[16] == UINT64_C(0x80000100)) {
		/* CRaft64 Darwin display bridge: present RGBA buffer (x0=ptr, x1=w, x2=h). */
		c->x[0] = c64_darwin_present_rgba(p, c->x[0], (uint32_t)c->x[1], (uint32_t)c->x[2]);
		return true;
	}
	if ((c->x[16] >> 16) == C64_DARWIN_LIBSYS_TAG) {
		c64_darwin_libsystem_call(p, (uint16_t)(c->x[16] & 0xffffu));
		return true;
	}
	if (x16 < 0) {
		handle_mach_trap(p, x16);
		return true;
	}
	uint64_t nr = (uint64_t)x16;
	uint64_t args[6] = {c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5]};
	if (nr == 0u) {
		/* BSD SYS_syscall indirect: real syscall number in X0, args shifted. */
		nr = c->x[0];
		args[0] = c->x[1];
		args[1] = c->x[2];
		args[2] = c->x[3];
		args[3] = c->x[4];
		args[4] = c->x[5];
		args[5] = c->x[6];
	}
	handle_bsd(p, nr, args);
	return true;
}
