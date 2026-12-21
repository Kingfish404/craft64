#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include "runtime/jit/jit.h"
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <termios.h>
#include <unistd.h>

int c64_fast_pin_fd(c64_process *p, c64_thread *t, uint64_t guest, c64_file **out_file) {
	if (guest >= C64_FD_LIMIT) {
		*out_file = nullptr;
		return -1;
	}
	c64_fd_slot *slots = c64_fd_slots(p);
	if (__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) <= 1) {
		c64_file *f = slots[guest].file;
		*out_file = nullptr;
		return f ? f->host : -1;
	}
	/* Runs inside shared exec_gate; retired c64_file objects cannot be freed
		until all threads leave the gate, so atomic_inc_not_zero is UAF-free. */
	c64_file *f = __atomic_load_n(&slots[guest].file, __ATOMIC_ACQUIRE);
	if (!f) {
		*out_file = nullptr;
		return -1;
	}
	unsigned refs = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
	while (refs > 0) {
		if (__atomic_compare_exchange_n(&f->refs, &refs, refs + 1u, true, __ATOMIC_ACQ_REL,
										__ATOMIC_ACQUIRE)) {
			int host = __atomic_load_n(&f->host, __ATOMIC_ACQUIRE);
			if (host < 0) {
				c64_file_release(p, f);
				*out_file = nullptr;
				return -1;
			}
			if (t)
				__atomic_store_n(&t->active_fast_file, f, __ATOMIC_RELEASE);
			*out_file = f;
			return host;
		}
	}
	*out_file = nullptr;
	return -1;
}

void c64_fast_unpin_fd(c64_process *p, c64_thread *t, c64_file *f) {
	if (!f)
		return;
	__atomic_store_n(&t->active_fast_file, nullptr, __ATOMIC_RELEASE);
	c64_file_release(p, f);
}

bool c64_fast_prepare_iov(c64_vm *vm, uint64_t g_iov, uint64_t g_cnt, bool write,
							struct iovec out[16], size_t *out_cnt) {
	if (!g_cnt || g_cnt > 16)
		return false;
	void *raw = c64_fast_direct_ptr(vm, g_iov, (size_t)g_cnt * sizeof(struct iovec), false);
	if (!raw)
		return false;
	size_t total = 0;
	const struct iovec *src = raw;
	for (uint64_t i = 0; i < g_cnt; ++i) {
		uint64_t base = (uint64_t)(uintptr_t)src[i].iov_base;
		size_t len = src[i].iov_len;
		if (len > C64_IO_LIMIT - total)
			return false;
		total += len;
		if (!len) {
			out[i] = (struct iovec){nullptr, 0};
			continue;
		}
		void *hp = c64_fast_direct_ptr(vm, base, len, write);
		if (!hp)
			return false;
		out[i] = (struct iovec){hp, len};
	}
	*out_cnt = (size_t)g_cnt;
	return true;
}


static inline bool fast_is_fanotify(c64_process *p, uint64_t guest) {
	if (guest >= C64_FD_LIMIT)
		return false;
	c64_file *f = __atomic_load_n(&c64_fd_slots(p)[guest].file, __ATOMIC_ACQUIRE);
	return f && f->fanotify_fd;
}

static bool fast_is_proc_maps(c64_process *p, uint64_t guest) {
	if (guest >= C64_FD_LIMIT)
		return false;
	c64_file *f = __atomic_load_n(&c64_fd_slots(p)[guest].file, __ATOMIC_ACQUIRE);
	return f && f->proc_maps_kind != 0;
}

bool c64_desktop_fast_io(c64_process *p, c64_thread *t, c64_engine *e, uint64_t nr) {
	uint64_t *a = e->context.x;
	c64_vm *vm = p->vm;
	switch (nr) {
	case 63: /* read */
	case 64: /* write */
	case 67: /* pread64 */
	case 68: /* pwrite64 */ {
		if (!a[2] || a[2] > C64_IO_LIMIT || fast_is_fanotify(p, a[0]) ||
			(nr == 67 && a[3] == 0 && fast_is_proc_maps(p, a[0])))
			return false;
		bool is_read = nr == 63 || nr == 67;
		void *buf = c64_fast_direct_ptr(vm, a[1], (size_t)a[2], is_read);
		if (!buf)
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		bool threaded = f != nullptr;
		if (threaded) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		if (nr == 63)
			C64_RETRY_INTR(rc, p, read(host, buf, (size_t)a[2]));
		else if (nr == 64)
			C64_RETRY_INTR(rc, p, write(host, buf, (size_t)a[2]));
		else if (nr == 67)
			C64_RETRY_INTR(rc, p, pread(host, buf, (size_t)a[2], (off_t)a[3]));
		else
			C64_RETRY_INTR(rc, p, pwrite(host, buf, (size_t)a[2], (off_t)a[3]));
		if (threaded) {
			c64_fast_unpin_fd(p, t, f);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (is_read && rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 65: /* readv */
	case 66: /* writev */ {
		struct iovec iov[16];
		size_t iovcnt = 0;
		if (fast_is_fanotify(p, a[0]) || !c64_fast_prepare_iov(vm, a[1], a[2], nr == 65, iov, &iovcnt))
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
		c64_gate_leave_shared(t);
		int64_t rc;
		C64_RETRY_INTR(rc, p,
						nr == 65 ? readv(host, iov, (int)iovcnt) : writev(host, iov, (int)iovcnt));
		c64_fast_unpin_fd(p, t, f);
		c64_gate_enter_shared(p, t);
		__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		if (nr == 65 && rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 206: /* sendto (connected + UDP/Unix sockaddr fast path) */
	case 207: /* recvfrom (connected + UDP/Unix sockaddr fast path) */ {
		if (a[2] > C64_IO_LIMIT)
			return false;
		uint8_t dummy = 0;
		void *buf = a[2] ? c64_fast_direct_ptr(vm, a[1], (size_t)a[2], nr == 207) : &dummy;
		if (!buf)
			return false;
		struct sockaddr_storage sa;
		socklen_t salen = 0, scap = 0;
		if (a[4]) {
			if (nr == 206) {
				if (a[5] > sizeof(sa))
					return false;
				salen = (socklen_t)a[5];
				void *sptr = salen ? c64_fast_direct_ptr(vm, a[4], salen, false) : nullptr;
				if (salen && !sptr)
					return false;
				if (salen)
					memcpy(&sa, sptr, salen);
			} else {
				void *lptr = a[5] ? c64_fast_direct_ptr(vm, a[5], sizeof(socklen_t), true) : nullptr;
				if (!lptr)
					return false;
				memcpy(&salen, lptr, sizeof(salen));
				if ((int32_t)salen < 0)
					return false;
				if (salen > sizeof(sa))
					salen = sizeof(sa);
				scap = salen;
				if (salen && !c64_fast_direct_ptr(vm, a[4], salen, true))
					return false;
			}
		}
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		bool release = f != nullptr && !((int)a[3] & MSG_DONTWAIT);
		if (release) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		C64_RETRY_INTR(rc, p,
						nr == 206
							? sendto(host, buf, (size_t)a[2], (int)a[3],
									a[4] ? (const struct sockaddr *)&sa : nullptr, salen)
							: recvfrom(host, buf, (size_t)a[2], (int)a[3],
										a[4] ? (struct sockaddr *)&sa : nullptr,
										a[4] ? &salen : nullptr));
		c64_fast_unpin_fd(p, t, f);
		if (release) {
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (nr == 207 && rc >= 0) {
			if (a[4]) {
				size_t copy = salen < scap ? salen : scap;
				void *aptr = copy ? c64_fast_direct_ptr(vm, a[4], copy, true) : nullptr;
				void *lptr = c64_fast_direct_ptr(vm, a[5], sizeof(salen), true);
				if (copy && aptr)
					memcpy(aptr, &sa, copy);
				else if (copy && c64_copyout(p, a[4], &sa, copy))
					rc = -EFAULT;
				if (rc >= 0) {
					if (lptr)
						memcpy(lptr, &salen, sizeof(salen));
					else if (c64_copyout(p, a[5], &salen, sizeof(salen)))
						rc = -EFAULT;
				}
			}
			if (rc > 0 || a[4])
				c64_fast_clear_reservation(vm);
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 212:
		return c64_desktop_fast_recvmsg(p, t, e);
	case 211: /* sendmsg (connected, no control/SCM_RIGHTS fast path) */ {
		void *hdr_ptr = c64_fast_direct_ptr(vm, a[1], sizeof(struct msghdr), false);
		if (!hdr_ptr)
			return false;
		struct msghdr g;
		memcpy(&g, hdr_ptr, sizeof(g));
		if (g.msg_name || g.msg_namelen || g.msg_controllen || !g.msg_iovlen || g.msg_iovlen > 16)
			return false;
		struct iovec hiov[16];
		size_t iovcnt = 0;
		if (!c64_fast_prepare_iov(vm, (uint64_t)(uintptr_t)g.msg_iov, (uint64_t)g.msg_iovlen,
								false, hiov, &iovcnt))
			return false;
		struct msghdr hmsg = {.msg_iov = hiov, .msg_iovlen = iovcnt};
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		bool release = f != nullptr && !((int)a[2] & MSG_DONTWAIT);
		if (release) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		C64_RETRY_INTR(rc, p, sendmsg(host, &hmsg, (int)a[2]));
		c64_fast_unpin_fd(p, t, f);
		if (release) {
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 62: /* lseek */ {
		if ((int)a[2] == SEEK_SET && (off_t)a[1] == 0 && fast_is_proc_maps(p, a[0]))
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc = c64_host_result(lseek(host, (off_t)a[1], (int)a[2]));
		c64_fast_unpin_fd(p, t, f);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 86: /* timerfd_settime */
	case 87: /* timerfd_gettime */ {
		uint64_t dest = a[nr == 86 ? 3 : 1];
		void *dptr = (dest || nr == 87) ? c64_fast_direct_ptr(vm, dest, sizeof(struct itimerspec), true)
										: nullptr;
		if ((dest || nr == 87) && !dptr)
			return false;
		struct itimerspec next, old;
		if (nr == 86) {
			void *sptr = c64_fast_direct_ptr(vm, a[2], sizeof(next), false);
			if (!sptr)
				return false;
			memcpy(&next, sptr, sizeof(next));
		}
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int rc = nr == 86 ? timerfd_settime(host, (int)a[1], &next, &old)
							: timerfd_gettime(host, &old);
		int err = rc < 0 ? errno : 0;
		c64_fast_unpin_fd(p, t, f);
		if (rc < 0) {
			a[0] = (uint64_t)(int64_t)-err;
			return true;
		}
		if (dptr) {
			memcpy(dptr, &old, sizeof(old));
			c64_fast_clear_reservation(vm);
		}
		a[0] = 0;
		return true;
	}
	case 25: /* fcntl (F_GETFL/F_SETFL/F_GETFD/F_SETFD fast path) */ {
		int cmd = (int)a[1];
		if (cmd == F_GETFD || cmd == F_SETFD) {
			pthread_mutex_lock(&p->fd_lock);
			int64_t rc = c64_fcntl(p, a);
			pthread_mutex_unlock(&p->fd_lock);
			a[0] = (uint64_t)rc;
			return true;
		}
		if (cmd != F_GETFL && cmd != F_SETFL)
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc;
		if (cmd == F_GETFL) {
			int fl = fcntl(host, F_GETFL);
			rc = fl < 0 ? -errno : (int64_t)c64_guest_flags(fl);
		} else {
			rc = c64_host_result(fcntl(host, F_SETFL, c64_open_flags((unsigned)a[2])));
		}
		c64_fast_unpin_fd(p, t, f);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 57: /* close */ {
		bool locked = __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED) > 1;
		if (locked)
			pthread_mutex_lock(&p->fd_lock);
		int64_t rc = c64_fd_close(p, a[0]);
		if (locked)
			pthread_mutex_unlock(&p->fd_lock);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 29: /* ioctl (hot FIONREAD/FIONBIO/TIOCGWINSZ/TCGETS fast path) */ {
		unsigned long op = (uint32_t)a[1];
		if (op != FIONREAD && op != FIONBIO && op != TIOCGWINSZ && op != TCGETS)
			return false;
		size_t n = op == TIOCGWINSZ ? 8u : (op == TCGETS ? 36u : 4u);
		bool write_in = op == FIONBIO;
		void *ptr = c64_fast_direct_ptr(vm, a[2], n, !write_in);
		if (!ptr)
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		alignas(8) char buf[36];
		if (write_in)
			memcpy(buf, ptr, n);
		int rc = ioctl(host, op, buf);
		int err = rc < 0 ? errno : 0;
		c64_fast_unpin_fd(p, t, f);
		if (rc < 0) {
			a[0] = (uint64_t)(int64_t)-err;
			return true;
		}
		if (!write_in) {
			memcpy(ptr, buf, n);
			c64_fast_clear_reservation(vm);
		}
		a[0] = 0;
		return true;
	}
	case 208: /* setsockopt (small <= 128B fast path) */
	case 209: /* getsockopt (small <= 128B fast path) */ {
		if (a[1] == SOL_SOCKET) {
			if (nr == 208 && (a[2] == SO_ATTACH_FILTER
#ifdef SO_ATTACH_REUSEPORT_CBPF
							|| a[2] == SO_ATTACH_REUSEPORT_CBPF
#endif
#ifdef SO_ATTACH_BPF
							|| a[2] == SO_ATTACH_BPF
#endif
#ifdef SO_ATTACH_REUSEPORT_EBPF
							|| a[2] == SO_ATTACH_REUSEPORT_EBPF
#endif
							))
				return false;
#ifdef SO_PEERPIDFD
			if (nr == 209 && a[2] == SO_PEERPIDFD)
				return false;
#endif
		}
		socklen_t len = (socklen_t)a[4];
		void *lptr = nullptr;
		if (nr == 209) {
			lptr = c64_fast_direct_ptr(vm, a[4], sizeof(len), true);
			if (!lptr)
				return false;
			memcpy(&len, lptr, sizeof(len));
		}
		if (len > 128)
			return false;
		void *vptr = len ? c64_fast_direct_ptr(vm, a[3], len, nr == 209) : nullptr;
		if (len && !vptr)
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		alignas(8) uint8_t buf[128];
		if (nr == 208 && len)
			memcpy(buf, vptr, len);
		socklen_t cap = len;
		int64_t rc = nr == 208 ? c64_host_result(setsockopt(host, (int)a[1], (int)a[2], buf, len))
								: c64_host_result(getsockopt(host, (int)a[1], (int)a[2], buf, &len));
		c64_fast_unpin_fd(p, t, f);
		if (nr == 209 && !rc) {
			size_t copy = len < cap ? len : cap;
			if (copy)
				memcpy(vptr, buf, copy);
			memcpy(lptr, &len, sizeof(len));
			c64_fast_clear_reservation(vm);
		}
		a[0] = (uint64_t)rc;
		return true;
	}
	case 32: /* flock */
	case 82: /* fsync */
	case 83: /* fdatasync */
	case 223: /* fadvise64 */ {
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc;
		if (nr == 32) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
			C64_RETRY_INTR(rc, p, flock(host, (int)a[1]));
			c64_fast_unpin_fd(p, t, f);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
			a[0] = (uint64_t)rc;
			c64_fast_yield_check(p, t, e);
			return true;
		}
		if (nr == 82)
			rc = c64_host_result(fsync(host));
		else if (nr == 83)
			rc = c64_host_result(fdatasync(host));
		else
			rc = -(int64_t)posix_fadvise(host, (off_t)a[1], (off_t)a[2], (int)a[3]);
		c64_fast_unpin_fd(p, t, f);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 19: /* eventfd2 */ {
		if (a[1] & ~(uint64_t)(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE))
			return false;
		int hfd = eventfd((unsigned)a[0], (int)a[1] | EFD_CLOEXEC);
		a[0] = (uint64_t)(int64_t)c64_desktop_install(p, hfd, (a[1] & EFD_CLOEXEC) != 0, 0);
		return true;
	}
	case 23: /* dup */
	case 24: /* dup3 */ {
		bool locked = __atomic_load_n(&p->live_threads, __ATOMIC_RELAXED) > 1;
		if (locked)
			pthread_mutex_lock(&p->fd_lock);
		int64_t rc = nr == 23 ? c64_dup(p, a) : c64_dup3(p, a);
		if (locked)
			pthread_mutex_unlock(&p->fd_lock);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 44: /* fstatfs */ {
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc = c64_fd_filesystem(p, host, a[1]);
		c64_fast_unpin_fd(p, t, f);
		if (!rc)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 46: /* ftruncate */
	case 47: /* fallocate */ {
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		bool threaded = f != nullptr;
		if (threaded) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		if (nr == 46)
			C64_RETRY_INTR(rc, p, ftruncate(host, (off_t)a[1]));
		else
			C64_RETRY_INTR(rc, p, fallocate(host, (int)a[1], (off_t)a[2], (off_t)a[3]));
		if (threaded) {
			c64_fast_unpin_fd(p, t, f);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 61: /* getdents64 (zero-copy direct buffer fast path for non-/proc/self/fd) */ {
		if (!a[2] || a[2] > C64_IO_LIMIT)
			return false;
		void *dst = c64_fast_direct_ptr(vm, a[1], (size_t)a[2], true);
		if (!dst)
			return false;
		c64_file *f = nullptr;
		int host = -1;
		if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
			c64_file *gf = c64_fd_get(p, a[0]);
			if (!gf || gf->host < 0 || gf->proc_fd_dir)
				return false;
			host = gf->host;
		} else {
			pthread_mutex_lock(&p->fd_lock);
			c64_file *gf = c64_fd_get(p, a[0]);
			if (gf && gf->host >= 0 && !gf->proc_fd_dir) {
				host = gf->host;
				__atomic_add_fetch(&gf->refs, 1, __ATOMIC_RELAXED);
				__atomic_store_n(&t->active_fast_file, gf, __ATOMIC_RELEASE);
				f = gf;
			}
			pthread_mutex_unlock(&p->fd_lock);
			if (host < 0)
				return false;
		}
		int64_t rc = c64_host_result(syscall(SYS_getdents64, host, dst, (size_t)a[2]));
		c64_fast_unpin_fd(p, t, f);
		if (rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 69:  /* preadv */
	case 70:  /* pwritev */
	case 286: /* preadv2 */
	case 287: /* pwritev2 */ {
		bool is_write = nr == 70 || nr == 287;
		bool v2 = nr == 286 || nr == 287;
		struct iovec iov[16];
		size_t iovcnt = 0;
		if (!c64_fast_prepare_iov(vm, a[1], a[2], !is_write, iov, &iovcnt))
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		bool threaded = f != nullptr;
		if (threaded) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		if (v2)
			C64_RETRY_INTR(rc, p,
							syscall(is_write ? SYS_pwritev2 : SYS_preadv2, host, iov, iovcnt, a[3],
									a[4], a[5]));
		else
			C64_RETRY_INTR(rc, p,
							syscall(is_write ? SYS_pwritev : SYS_preadv, host, iov, iovcnt, a[3],
									a[4]));
		if (threaded) {
			c64_fast_unpin_fd(p, t, f);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (!is_write && rc > 0)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 71:  /* sendfile */
	case 76:  /* splice */
	case 77:  /* tee */
	case 285: /* copy_file_range */ {
		uint64_t gfd1 = a[0], gfd2 = nr == 71 || nr == 77 ? a[1] : a[2];
		uint64_t ip = nr == 71 ? a[2] : (nr == 77 ? 0 : a[1]);
		uint64_t op = nr == 71 || nr == 77 ? 0 : a[3];
		off_t in_off = 0, out_off = 0;
		void *iptr = ip ? c64_fast_direct_ptr(vm, ip, sizeof(off_t), true) : nullptr;
		void *optr = op ? c64_fast_direct_ptr(vm, op, sizeof(off_t), true) : nullptr;
		if ((ip && !iptr) || (op && !optr))
			return false;
		if (iptr)
			memcpy(&in_off, iptr, sizeof(in_off));
		if (optr)
			memcpy(&out_off, optr, sizeof(out_off));
		c64_file *f1 = nullptr, *f2 = nullptr;
		int h1 = -1, h2 = -1;
		if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE)) {
			c64_file *gf1 = c64_fd_get(p, gfd1), *gf2 = c64_fd_get(p, gfd2);
			if (!gf1 || gf1->host < 0 || !gf2 || gf2->host < 0)
				return false;
			h1 = gf1->host;
			h2 = gf2->host;
		} else {
			pthread_mutex_lock(&p->fd_lock);
			c64_file *gf1 = c64_fd_get(p, gfd1), *gf2 = c64_fd_get(p, gfd2);
			if (gf1 && gf1->host >= 0 && gf2 && gf2->host >= 0) {
				h1 = gf1->host;
				h2 = gf2->host;
				__atomic_add_fetch(&gf1->refs, 1, __ATOMIC_RELAXED);
				__atomic_add_fetch(&gf2->refs, 1, __ATOMIC_RELAXED);
				f1 = gf1;
				f2 = gf2;
			}
			pthread_mutex_unlock(&p->fd_lock);
			if (h1 < 0)
				return false;
		}
		bool threaded = f1 != nullptr;
		if (threaded) {
			__atomic_store_n(&t->executing, false, __ATOMIC_RELEASE);
			c64_gate_leave_shared(t);
		}
		int64_t rc;
		if (nr == 71)
			C64_RETRY_INTR(rc, p, sendfile(h1, h2, ip ? &in_off : nullptr, (size_t)a[3]));
		else if (nr == 77)
			C64_RETRY_INTR(rc, p, tee(h1, h2, (size_t)a[2], (unsigned)a[3]));
		else
			C64_RETRY_INTR(rc, p,
							syscall(nr == 76 ? SYS_splice : SYS_copy_file_range, h1,
									ip ? &in_off : nullptr, h2, op ? &out_off : nullptr, a[4],
									a[5]));
		if (threaded) {
			c64_file_release(p, f1);
			c64_file_release(p, f2);
			c64_gate_enter_shared(p, t);
			__atomic_store_n(&t->executing, true, __ATOMIC_RELEASE);
		}
		if (rc >= 0 && (ip || op)) {
			if (ip) {
				void *wi = c64_fast_direct_ptr(vm, ip, sizeof(off_t), true);
				if (wi)
					memcpy(wi, &in_off, sizeof(in_off));
				else if (c64_copyout(p, ip, &in_off, sizeof(in_off)))
					rc = -EFAULT;
			}
			if (rc >= 0 && op) {
				void *wo = c64_fast_direct_ptr(vm, op, sizeof(off_t), true);
				if (wo)
					memcpy(wo, &out_off, sizeof(out_off));
				else if (c64_copyout(p, op, &out_off, sizeof(out_off)))
					rc = -EFAULT;
			}
			if (rc >= 0)
				c64_fast_clear_reservation(vm);
		}
		a[0] = (uint64_t)rc;
		c64_fast_yield_check(p, t, e);
		return true;
	}
	case 79:  /* newfstatat (AT_EMPTY_PATH fd-only fast path) */
	case 80:  /* fstat */
	case 291: /* statx (AT_EMPTY_PATH fd-only fast path) */ {
		uint64_t out = nr == 80 ? a[1] : (nr == 79 ? a[2] : a[4]);
		if (nr != 80) {
			uint64_t flags = nr == 79 ? a[3] : a[2];
			if (!(flags & AT_EMPTY_PATH) || !a[1])
				return false;
			if (nr == 79 && (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_NO_AUTOMOUNT | AT_SYMLINK_NOFOLLOW)))
				return false;
			if (nr == 291 && ((flags & ~UINT64_C(0x7900)) || (flags & 0x6000u) == 0x6000u ||
							(a[3] & ~UINT64_C(0x7ff))))
				return false;
			const char *p0 = c64_fast_direct_ptr(vm, a[1], 1, false);
			if (!p0 || *p0 != '\0')
				return false;
		}
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc = c64_fd_metadata(p, host, false, out, nr == 291);
		c64_fast_unpin_fd(p, t, f);
		if (!rc)
			c64_fast_clear_reservation(vm);
		a[0] = (uint64_t)rc;
		return true;
	}
	case 204: /* getsockname */
	case 205: /* getpeername */ {
		void *lptr = c64_fast_direct_ptr(vm, a[2], sizeof(socklen_t), true);
		if (!lptr)
			return false;
		socklen_t len = 0;
		memcpy(&len, lptr, sizeof(len));
		if ((int32_t)len < 0)
			return false;
		struct sockaddr_storage sa = {0};
		socklen_t cap = len > sizeof(sa) ? (socklen_t)sizeof(sa) : len;
		void *aptr = cap ? c64_fast_direct_ptr(vm, a[1], cap, true) : nullptr;
		if (cap && !aptr)
			return false;
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		socklen_t out_len = cap;
		int64_t rc = nr == 204
						? c64_host_result(getsockname(host, (struct sockaddr *)&sa, &out_len))
						: c64_host_result(getpeername(host, (struct sockaddr *)&sa, &out_len));
		c64_fast_unpin_fd(p, t, f);
		if (!rc) {
			socklen_t copy = out_len < cap ? out_len : cap;
			if (copy)
				memcpy(aptr, &sa, copy);
			memcpy(lptr, &out_len, sizeof(out_len));
			c64_fast_clear_reservation(vm);
		}
		a[0] = (uint64_t)rc;
		return true;
	}
	case 210: /* shutdown */ {
		c64_file *f = nullptr;
		int host = c64_fast_pin_fd(p, t, a[0], &f);
		if (host < 0)
			return false;
		int64_t rc = c64_host_result(shutdown(host, (int)a[1]));
		c64_fast_unpin_fd(p, t, f);
		a[0] = (uint64_t)rc;
		return true;
	}
	default:
		return false;
	}
}
#endif
