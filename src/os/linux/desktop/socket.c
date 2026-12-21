#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "core/base/monotonic.h"
#include "runtime/state/session.h"
#ifdef __linux__
#include <fcntl.h>
#include <linux/filter.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

/* Rewrite guest /proc/self/fd/N[...] (or /proc/<pid>/fd/N[...], /dev/fd/N[...])
	AF_UNIX socket paths to reference the corresponding host descriptor. */
static int64_t translate_unix_sockaddr(c64_desktop_call *c, struct sockaddr_storage *addr,
										socklen_t *len) {
	if (!addr || !len || *len <= (socklen_t)offsetof(struct sockaddr_un, sun_path) ||
		addr->ss_family != AF_UNIX)
		return 0;
	struct sockaddr_un un;
	memset(&un, 0, sizeof(un));
	size_t copy = *len < (socklen_t)sizeof(un) ? (size_t)*len : sizeof(un);
	memcpy(&un, addr, copy);
	if (un.sun_path[0] == '\0')
		return 0; /* Abstract namespace socket. */
	size_t max_path = copy - offsetof(struct sockaddr_un, sun_path);
	if (max_path > sizeof(un.sun_path))
		max_path = sizeof(un.sun_path);
	char path[sizeof(un.sun_path) + 1];
	memcpy(path, un.sun_path, max_path);
	path[max_path] = '\0';

	const char *name = nullptr;
	if (!strncmp(path, "/proc/self/fd/", 14)) {
		name = path + 14;
	} else if (!strncmp(path, "/proc/thread-self/fd/", 21)) {
		name = path + 21;
	} else if (!strncmp(path, "/dev/fd/", 8)) {
		name = path + 8;
	} else if (!strncmp(path, "/proc/", 6)) {
		char prefix[64];
		int plen = snprintf(prefix, sizeof(prefix), "/proc/%d/fd/", getpid());
		if (plen > 0 && !strncmp(path, prefix, (size_t)plen))
			name = path + plen;
	}
	if (!name || *name < '0' || *name > '9')
		return 0;
	char *end = nullptr;
	unsigned long guest = strtoul(name, &end, 10);
	if ((*end && *end != '/') || (*name == '0' && end - name > 1))
		return -ENOENT;
	int hfd = c64_desktop_fd(c, guest);
	if (hfd < 0)
		return -ENOENT;
	int n = snprintf(un.sun_path, sizeof(un.sun_path), "/proc/self/fd/%d%s", hfd, end);
	if (n < 0 || (size_t)n >= sizeof(un.sun_path))
		return -ENAMETOOLONG;
	memcpy(addr, &un, sizeof(un));
	*len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1u);
	return 0;
}

static int64_t attach_filter(c64_process *p, int fd, int optname, uint64_t ptr, uint64_t len) {
	struct {
		uint16_t count, pad[3];
		uint64_t instructions;
	} guest;
	if (len != sizeof(guest))
		return -EINVAL;
	if (!c64_desktop_read(p, ptr, &guest, sizeof(guest)))
		return -EFAULT;
	if (!guest.count || guest.count > BPF_MAXINSNS)
		return -EINVAL;
	size_t bytes = guest.count * sizeof(struct sock_filter);
	struct sock_fprog prog = {.len = guest.count, .filter = malloc(bytes)};
	if (!prog.filter)
		return -ENOMEM;
	int64_t ret = -EFAULT;
	if (c64_desktop_read(p, guest.instructions, prog.filter, bytes))
		ret = c64_host_result(setsockopt(fd, SOL_SOCKET, optname, &prog, sizeof(prog)));
	free(prog.filter);
	return ret;
}

/* Return a direct host pointer into the guest Direct-VA aperture when the
	entire span is safely readable (or writable non-executable, non-aliased). */

typedef struct {
	uint64_t name;
	uint32_t namelen, pad;
	uint64_t iov, iovlen, control, controllen;
	uint32_t flags, reserved;
} guest_msg;

#ifndef SCM_PIDFD
#define SCM_PIDFD 4
#endif

typedef struct {
	int slot;
	c64_file *file;
	bool cloexec;
} pending_cmsg_fd;

static int rights_reserve(c64_process *p, c64_desktop_call *sender, struct msghdr *msg,
							bool cloexec, pending_cmsg_fd pending[254], size_t *count) {
	int error = 0;
	for (struct cmsghdr *h = CMSG_FIRSTHDR(msg); h; h = CMSG_NXTHDR(msg, h)) {
		size_t left = msg->msg_controllen - (size_t)((char *)h - (char *)msg->msg_control);
		if (h->cmsg_len < CMSG_LEN(0) || h->cmsg_len > left)
			return -EINVAL;
		if (h->cmsg_level != SOL_SOCKET)
			continue;
		bool is_rights = h->cmsg_type == SCM_RIGHTS;
		bool is_pidfd = !sender && h->cmsg_type == SCM_PIDFD;
		if (!is_rights && !is_pidfd)
			continue;
		size_t n = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		if (is_pidfd && n > 1)
			n = 1;
		int *fds = (int *)(void *)CMSG_DATA(h);
		for (size_t j = 0; j < n; ++j) {
			if (sender) {
				fds[j] = c64_desktop_fd(sender, (unsigned)fds[j]);
				if (fds[j] < 0)
					return -EBADF;
			} else if (error || *count >= 254) {
				close(fds[j]);
				if (!error)
					error = -EMFILE;
			} else {
				int host_fd = fds[j];
				c64_file *file = c64_desktop_make_file(host_fd);
				if (!file) {
					close(host_fd);
					error = -ENOMEM;
					continue;
				}
				int slot = c64_fd_reserve(p, 0);
				if (slot < 0) {
					free(file);
					close(host_fd);
					error = slot;
				} else {
					fds[j] = slot;
					pending[(*count)++] = (pending_cmsg_fd){slot, file, is_pidfd ? true : cloexec};
				}
			}
		}
	}
	return error;
}

static void rights_finish(c64_process *p, pending_cmsg_fd pending[254], size_t count, bool commit) {
	if (!count)
		return;
	pthread_mutex_lock(&p->fd_lock);
	for (size_t i = 0; i < count; ++i) {
		if (commit)
			c64_fd_commit(p, (unsigned)pending[i].slot, pending[i].file, pending[i].cloexec);
		else
			c64_fd_cancel(p, (unsigned)pending[i].slot);
	}
	pthread_mutex_unlock(&p->fd_lock);
	if (!commit) {
		for (size_t i = 0; i < count; ++i) {
			close(pending[i].file->host);
			free(pending[i].file);
		}
	}
}

/* Connected IPC sockets often reserve space for SCM_RIGHTS on every read.
	Keep control data private until the kernel returns it. An empty read needs
	no allocation, descriptor installation, or guest writeback. */
bool c64_desktop_fast_recvmsg(c64_process *p, c64_thread *t, c64_engine *e) {
	uint64_t *a = e->context.x;
	guest_msg g;
	void *header = c64_fast_direct_ptr(p->vm, a[1], sizeof(g), true);
	if (!header)
		return false;
	memcpy(&g, header, sizeof(g));
	alignas(struct cmsghdr) unsigned char control[CMSG_SPACE(253 * sizeof(int))];
	if (g.name || g.namelen || g.controllen > sizeof(control) ||
		(g.controllen && !c64_fast_direct_ptr(p->vm, g.control, g.controllen, true)))
		return false;
	struct iovec iov[16];
	size_t count;
	if (!c64_fast_prepare_iov(p->vm, g.iov, g.iovlen, true, iov, &count))
		return false;
	c64_file *file = nullptr;
	int fd = c64_fast_pin_fd(p, t, a[0], &file);
	if (fd < 0)
		return false;
	struct msghdr msg = {.msg_iov = iov, .msg_iovlen = count};
	if (g.controllen) {
		memset(control, 0, g.controllen); /* Kernel may leave CMSG padding untouched. */
		msg.msg_control = control;
		msg.msg_controllen = g.controllen;
	}
	/* O_NONBLOCK can change through another descriptor. Only MSG_DONTWAIT
		guarantees a nonblocking operation without consulting shared fd state. */
	bool release = !(a[2] & MSG_DONTWAIT);
	if (release) {
		__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
		c64_gate_leave_shared(t);
	}
	int64_t rc;
	C64_RETRY_INTR(rc, p, recvmsg(fd, &msg, (int)a[2] | MSG_CMSG_CLOEXEC));
	c64_fast_unpin_fd(p, t, file);
	if (release) {
		c64_gate_enter_shared(p, t);
		__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
	}
	if (rc >= 0) {
		g.flags = (unsigned)msg.msg_flags & (~(unsigned)MSG_CMSG_CLOEXEC | (unsigned)a[2]);
		g.controllen = msg.msg_controllen;
		if (release)
			header = c64_fast_direct_ptr(p->vm, a[1], sizeof(g), true);
		pending_cmsg_fd pending[254];
		size_t n = 0;
		if (g.controllen) {
			pthread_mutex_lock(&p->fd_lock);
			int err = rights_reserve(p, nullptr, &msg, (a[2] & MSG_CMSG_CLOEXEC) != 0, pending, &n);
			pthread_mutex_unlock(&p->fd_lock);
			if (err) {
				rc = err;
			} else {
				void *dst = c64_fast_direct_ptr(p->vm, g.control, g.controllen, true);
				if (dst)
					memcpy(dst, control, g.controllen);
				else if (c64_copyout(p, g.control, control, g.controllen))
					rc = -EFAULT;
			}
		}
		if (rc >= 0 && header)
			memcpy(header, &g, sizeof(g));
		else if (rc >= 0 && c64_copyout(p, a[1], &g, sizeof(g)))
			rc = -EFAULT;
		rights_finish(p, pending, n, rc >= 0);
		c64_fast_clear_reservation(p->vm);
	}
	a[0] = (uint64_t)rc;
	c64_fast_yield_check(p, t, e);
	return true;
}

static int64_t message(c64_desktop_call *c, int fd, const uint64_t a[6], bool send) {
	c64_process *p = c->p;
	guest_msg g;
	if (!c64_desktop_read(p, a[1], &g, sizeof(g)))
		return -EFAULT;
	struct sockaddr_storage name;
	if (g.controllen > C64_IO_LIMIT || (send && g.namelen > sizeof(name)))
		return -EINVAL;
	socklen_t namelen = g.namelen < sizeof(name) ? g.namelen : sizeof(name);
	if (send && g.name) {
		if (!c64_desktop_read(p, g.name, &name, namelen))
			return -EFAULT;
		int64_t tr = translate_unix_sockaddr(c, &name, &namelen);
		if (tr < 0)
			return tr;
	}
	struct iovec direct_iov[16];
	size_t direct_cnt = 0;
	bool use_direct = c64_desktop_direct_iov_prepare(p, g.iov, g.iovlen, !send, direct_iov, &direct_cnt);
	c64_ipc_payload io;
	io.data = nullptr;
	io.size = 0;
	io.count = 0;
	struct iovec fallback_iov = {0};
	int64_t ret = 0;
	if (!use_direct) {
		ret = c64_desktop_gather(p, &io, g.iov, g.iovlen, true, send, false);
		if (ret)
			return ret;
		fallback_iov = (struct iovec){io.data, io.size};
	}
	alignas(struct cmsghdr) uint8_t ctrl_stack[256];
	void *ctrl = nullptr;
	bool ctrl_heap = false;
	if (g.controllen) {
		if (g.controllen <= sizeof(ctrl_stack)) {
			memset(ctrl_stack, 0, g.controllen);
			ctrl = ctrl_stack;
		} else {
			ctrl = calloc(1, g.controllen);
			ctrl_heap = true;
		}
	}
	struct msghdr msg = {.msg_name = g.name ? &name : nullptr,
						.msg_namelen = namelen,
						.msg_iov = use_direct ? direct_iov : &fallback_iov,
						.msg_iovlen = use_direct ? direct_cnt : 1,
						.msg_control = ctrl,
						.msg_controllen = g.controllen};
	pending_cmsg_fd pending[254];
	size_t count = 0;
	if (g.controllen && !ctrl)
		ret = -ENOMEM;
	else if (send && g.controllen && !c64_desktop_read(p, g.control, ctrl, g.controllen))
		ret = -EFAULT;
	else if (send) {
		ret = g.controllen ? rights_reserve(p, c, &msg, false, pending, &count) : 0;
		if (!ret)
			C64_RETRY_INTR(ret, p, sendmsg(fd, &msg, (int)a[2]));
	} else {
		C64_RETRY_INTR(ret, p, recvmsg(fd, &msg, (int)a[2] | MSG_CMSG_CLOEXEC));
		if (ret >= 0) {
			int err = 0;
			if (msg.msg_controllen > 0) {
				pthread_mutex_lock(&p->fd_lock);
				err = rights_reserve(p, nullptr, &msg, (a[2] & MSG_CMSG_CLOEXEC) != 0, pending,
									&count);
				pthread_mutex_unlock(&p->fd_lock);
			}
			size_t namebytes = msg.msg_namelen < namelen ? msg.msg_namelen : namelen;
			g.namelen = msg.msg_namelen;
			g.controllen = msg.msg_controllen;
			g.flags = (unsigned)msg.msg_flags & (~(unsigned)MSG_CMSG_CLOEXEC | (unsigned)a[2]);
			if (err)
				ret = err;
			else if ((!use_direct && c64_desktop_scatter(p, &io, (size_t)ret)) ||
					(g.name && c64_copyout(p, g.name, &name, namebytes)) ||
					(g.controllen && c64_copyout(p, g.control, ctrl, g.controllen)) ||
					c64_copyout(p, a[1], &g, sizeof(g)))
				ret = -EFAULT;
			else if (use_direct && ret > 0)
				c64_desktop_direct_io_finish_write(p);
			rights_finish(p, pending, count, ret >= 0);
		}
	}
	if (ctrl_heap)
		free(ctrl);
	free(io.data);
	return ret;
}

typedef struct {
	guest_msg hdr;
	uint32_t len, pad;
} guest_mmsg;
static_assert(sizeof(guest_mmsg) == 64);

static int64_t mmessage(c64_desktop_call *c, int fd, const uint64_t a[6], bool send) {
	c64_process *p = c->p;
	uint32_t vlen = (uint32_t)a[2];
	if (vlen > 1024u)
		vlen = 1024u;
	if (!vlen)
		return 0;
	uint64_t flags = a[3];
	bool has_timeout = !send && a[4] != 0;
	struct timespec rem_ts = {0};
	uint64_t start_ns = 0, total_ns = 0;
	if (has_timeout) {
		if (!c64_desktop_read(p, a[4], &rem_ts, sizeof(rem_ts)))
			return -EFAULT;
		if (rem_ts.tv_sec < 0 || rem_ts.tv_nsec < 0 || rem_ts.tv_nsec >= 1000000000L)
			return -EINVAL;
		start_ns = c64_monotonic_ns();
		total_ns = (uint64_t)rem_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)rem_ts.tv_nsec;
	}
	uint64_t msg_flags = flags & ~(uint64_t)MSG_WAITFORONE;
	uint32_t done = 0;
	int64_t err = 0;
	for (; done < vlen; ++done) {
		uint64_t call_flags = msg_flags;
		if (has_timeout && !(msg_flags & MSG_DONTWAIT)) {
			uint64_t elapsed = c64_monotonic_ns() - start_ns;
			if (elapsed >= total_ns) {
				rem_ts = (struct timespec){0, 0};
				/* Linux still consumes already-queued data when timeout is zero. */
				if (done == 0 && total_ns == 0) {
					call_flags |= MSG_DONTWAIT;
				} else {
					err = -EAGAIN;
					break;
				}
			} else {
				uint64_t left = total_ns - elapsed;
				rem_ts.tv_sec = (time_t)(left / UINT64_C(1000000000));
				rem_ts.tv_nsec = (long)(left % UINT64_C(1000000000));
				struct pollfd pfd = {.fd = fd, .events = POLLIN};
				int64_t pr;
				for (;;) {
					pr = c64_host_result(syscall(SYS_ppoll, &pfd, 1, &rem_ts, nullptr, 0));
					if (pr != -EINTR || c64_interrupt_requested(p))
						break;
				}
				if (pr <= 0) {
					err = pr == 0 ? -EAGAIN : pr;
					break;
				}
			}
		}
		uint64_t addr = a[1] + (uint64_t)done * sizeof(guest_mmsg);
		uint64_t ma[6] = {a[0], addr, call_flags, 0, 0, 0};
		int64_t r = message(c, fd, ma, send);
		if (r < 0) {
			err = r;
			break;
		}
		uint32_t n = (uint32_t)r;
		if (c64_copyout(p, addr + offsetof(guest_mmsg, len), &n, sizeof(n))) {
			err = -EFAULT;
			break;
		}
		if (!send && (flags & MSG_WAITFORONE))
			msg_flags |= MSG_DONTWAIT;
	}
	if (has_timeout) {
		uint64_t elapsed = c64_monotonic_ns() - start_ns;
		uint64_t left = elapsed >= total_ns ? 0 : total_ns - elapsed;
		rem_ts.tv_sec = (time_t)(left / UINT64_C(1000000000));
		rem_ts.tv_nsec = (long)(left % UINT64_C(1000000000));
		(void)c64_copyout(p, a[4], &rem_ts, sizeof(rem_ts));
	}
	return done ? (int64_t)done : err;
}

static int64_t socket_io(c64_desktop_call *c, uint64_t nr, int fd, const uint64_t a[6]) {
	c64_process *p = c->p;
	struct sockaddr_storage addr;
	bool input = nr == 200 || nr == 203 || nr == 206;
	uint64_t address = a[nr == 206 || nr == 207 ? 4 : 1];
	uint64_t length = a[nr == 206 || nr == 207 ? 5 : 2];
	socklen_t n = 0;
	if (input) {
		if (length > sizeof(addr))
			return -EINVAL;
		n = (socklen_t)length;
		if (address) {
			if (!c64_desktop_read(p, address, &addr, n))
				return -EFAULT;
			int64_t tr = translate_unix_sockaddr(c, &addr, &n);
			if (tr < 0)
				return tr;
		}
	} else if (address && !c64_desktop_read(p, length, &n, sizeof(n)))
		return -EFAULT;
	if ((int32_t)n < 0)
		return -EINVAL;
	if (n > sizeof(addr))
		n = sizeof(addr);
	socklen_t capacity = n;
	struct sockaddr *sa = address ? (void *)&addr : nullptr;
	socklen_t *len = address ? &n : nullptr;
	int64_t ret;
	switch (nr) {
	case 200:
		return c64_host_result(bind(fd, sa, n));
	case 203:
		C64_RETRY_INTR(ret, p, connect(fd, sa, n));
		return ret;
	case 204:
		ret = c64_host_result(getsockname(fd, sa, len));
		break;
	case 205:
		ret = c64_host_result(getpeername(fd, sa, len));
		break;
	case 202:
	case 242:
		C64_RETRY_INTR(ret, p, accept4(fd, sa, len, SOCK_CLOEXEC | (nr == 242 ? (int)a[3] : 0)));
		break;
	default: {
		if (a[2] <= C64_IO_LIMIT) {
			if (!a[2]) {
				uint8_t dummy = 0;
				if (input)
					C64_RETRY_INTR(ret, p, sendto(fd, &dummy, 0, (int)a[3], sa, n));
				else
					C64_RETRY_INTR(ret, p, recvfrom(fd, &dummy, 0, (int)a[3], sa, len));
				break;
			}
			void *direct = c64_desktop_direct_io_span(p, a[1], (size_t)a[2], !input);
			if (direct) {
				if (input)
					C64_RETRY_INTR(ret, p, sendto(fd, direct, (size_t)a[2], (int)a[3], sa, n));
				else {
					C64_RETRY_INTR(ret, p, recvfrom(fd, direct, (size_t)a[2], (int)a[3], sa, len));
					if (ret > 0)
						c64_desktop_direct_io_finish_write(p);
				}
				break;
			}
		}
		c64_ipc_payload io = {0};
		ret = c64_desktop_gather(p, &io, a[1], a[2], false, input, false);
		if (ret)
			return ret;
		if (input)
			C64_RETRY_INTR(ret, p, sendto(fd, io.data, io.size, (int)a[3], sa, n));
		else {
			C64_RETRY_INTR(ret, p, recvfrom(fd, io.data, io.size, (int)a[3], sa, len));
			if (ret >= 0 && c64_desktop_scatter(p, &io, (size_t)ret))
				ret = -EFAULT;
		}
		free(io.data);
		break;
	}
	}
	if (ret >= 0 && !input && address &&
		(c64_copyout(p, length, &n, sizeof(n)) ||
		c64_copyout(p, address, &addr, n < capacity ? n : capacity))) {
		if (nr == 202 || nr == 242)
			close((int)ret);
		return -EFAULT;
	}
	if (ret >= 0 && (nr == 202 || nr == 242))
		return c64_desktop_install(p, (int)ret, nr == 242 && (a[3] & SOCK_CLOEXEC), 0);
	return ret;
}

typedef struct {
	uint32_t events, pad;
	uint64_t data;
} guest_event;

int64_t c64_desktop_socket(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	if (nr == 198)
		return c64_desktop_install(p, socket((int)a[0], (int)a[1] | SOCK_CLOEXEC, (int)a[2]),
									(a[1] & SOCK_CLOEXEC) != 0, 0);
	if (nr == 199) {
		int fds[2];
		if (socketpair((int)a[0], (int)a[1] | SOCK_CLOEXEC, (int)a[2], fds) < 0)
			return -errno;
		return c64_desktop_fd_pair(p, fds, a[3], (a[1] & SOCK_CLOEXEC) != 0);
	}
	switch (nr) {
	case 200:
	case 201:
	case 202:
	case 203:
	case 204:
	case 205:
	case 206:
	case 207:
	case 208:
	case 209:
	case 210:
	case 211:
	case 212:
	case 242:
	case 243:
	case 269:
		break;
	default:
		*handled = false;
		return 0;
	}
	int fd = c64_desktop_fd(c, a[0]);
	if (fd < 0)
		return -EBADF;
	switch (nr) {
	case 201:
		return c64_host_result(listen(fd, (int)a[1]));
	case 208:
	case 209: {
		if (nr == 208 && a[1] == SOL_SOCKET &&
			(a[2] == SO_ATTACH_FILTER
#ifdef SO_ATTACH_REUSEPORT_CBPF
			|| a[2] == SO_ATTACH_REUSEPORT_CBPF
#endif
			))
			return attach_filter(p, fd, (int)a[2], a[3], a[4]);
#ifdef SO_ATTACH_BPF
		if (nr == 208 && a[1] == SOL_SOCKET &&
			(a[2] == SO_ATTACH_BPF
#ifdef SO_ATTACH_REUSEPORT_EBPF
			|| a[2] == SO_ATTACH_REUSEPORT_EBPF
#endif
			)) {
			int guest_prog_fd = -1;
			if (a[4] != sizeof(guest_prog_fd))
				return -EINVAL;
			if (!c64_desktop_read(p, a[3], &guest_prog_fd, sizeof(guest_prog_fd)))
				return -EFAULT;
			int host_prog_fd = c64_desktop_fd(c, (uint64_t)(unsigned)guest_prog_fd);
			if (host_prog_fd < 0)
				return -EBADF;
			return c64_host_result(
				setsockopt(fd, SOL_SOCKET, (int)a[2], &host_prog_fd, sizeof(host_prog_fd)));
		}
#endif
#ifdef SO_PEERPIDFD
		if (nr == 209 && a[1] == SOL_SOCKET && a[2] == SO_PEERPIDFD) {
			socklen_t len = 0;
			if (!c64_desktop_read(p, a[4], &len, sizeof(len)))
				return -EFAULT;
			if (len < sizeof(int))
				return -EINVAL;
			int host_pfd = -1;
			socklen_t hlen = sizeof(host_pfd);
			if (getsockopt(fd, SOL_SOCKET, SO_PEERPIDFD, &host_pfd, &hlen) < 0)
				return -errno;
			int guest_pfd = c64_desktop_install(p, host_pfd, true, 0);
			if (guest_pfd < 0)
				return guest_pfd;
			if (c64_copyout(p, a[3], &guest_pfd, sizeof(guest_pfd)) ||
				c64_copyout(p, a[4], &hlen, sizeof(hlen))) {
				pthread_mutex_lock(&p->fd_lock);
				(void)c64_fd_close(p, (uint64_t)(unsigned)guest_pfd);
				pthread_mutex_unlock(&p->fd_lock);
				return -EFAULT;
			}
			return 0;
		}
#endif
		socklen_t len = (socklen_t)a[4];
		if (nr == 209 && !c64_desktop_read(p, a[4], &len, sizeof(len)))
			return -EFAULT;
		if (len > C64_IO_LIMIT)
			return -EINVAL;
		alignas(8) uint8_t sbuf[256];
		void *buf = len <= sizeof(sbuf) ? (void *)sbuf : malloc(len ? len : 1);
		if (!buf)
			return -ENOMEM;
		socklen_t cap = len;
		int64_t ret;
		if (nr == 208 && !c64_desktop_read(p, a[3], buf, len))
			ret = -EFAULT;
		else if (nr == 208)
			ret = c64_host_result(setsockopt(fd, (int)a[1], (int)a[2], buf, len));
		else {
			ret = c64_host_result(getsockopt(fd, (int)a[1], (int)a[2], buf, &len));
			if (!ret && (c64_copyout(p, a[3], buf, len < cap ? len : cap) ||
						c64_copyout(p, a[4], &len, sizeof(len))))
				ret = -EFAULT;
		}
		if (buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	case 210:
		return c64_host_result(shutdown(fd, (int)a[1]));
	case 211:
	case 212:
		return message(c, fd, a, nr == 211);
	case 243:
	case 269:
		return mmessage(c, fd, a, nr == 269);
	default:
		return socket_io(c, nr, fd, a);
	}
}
#endif
