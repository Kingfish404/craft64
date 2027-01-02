#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <unistd.h>


/* Each path holds either the execution gate or the VM read lock. */
void *c64_desktop_direct_io_span(c64_process *p, uint64_t addr, size_t len, bool write_guest)
		C64_NO_THREAD_SAFETY_ANALYSIS {
	c64_vm *vm = p->vm;
	uint64_t ap = c64_vm_aperture(vm);
	if (!len || vm->remote || addr >= ap || len > ap - addr)
		return nullptr;
	c64_thread *t = c64_current_thread;
	bool gated = t && !c64_vm_gate_held;
	if (gated)
		c64_gate_enter_shared(p, t);
	else
		c64_vm_rdlock(vm);
	void *result = nullptr;
	if (vm->direct.mapping && vm->direct.permissions) {
		const uint8_t *perm = vm->direct.permissions;
		uint64_t first = addr >> 12, last = (addr + len - 1) >> 12;
		bool ok = true;
		if (write_guest) {
			for (uint64_t pg = first; pg <= last; ++pg) {
				if ((perm[pg] & (C64_PERM_WRITE | C64_PERM_EXEC)) != C64_PERM_WRITE) {
					ok = false;
					break;
				}
			}
			if (ok && vm->has_aliased) {
				size_t pos = c64_page_position(vm, first);
				for (uint64_t pg = first; pg <= last; ++pg, ++pos) {
					if (pos >= vm->count || vm->pages[pos]->number != pg ||
						c64_page_aliased(vm->pages[pos])) {
						ok = false;
						break;
					}
				}
			}
		} else {
			for (uint64_t pg = first; pg <= last; ++pg) {
				if (!(perm[pg] & C64_PERM_READ)) {
					ok = false;
					break;
				}
			}
		}
		if (ok)
			result = (void *)(vm->direct.bias + addr);
	}
	if (gated)
		c64_gate_leave_shared(t);
	else
		c64_vm_rdunlock(vm);
	return result;
}

void c64_desktop_direct_io_finish_write(c64_process *p) {
	c64_vm *vm = p->vm;
	if (!__atomic_load_n(&vm->threaded, __ATOMIC_ACQUIRE) && vm->monitor)
		c64_reservation_clear(vm->monitor);
}

/* Prepare up to 16 Direct-VA host iovecs without heap allocation or copying. */
bool c64_desktop_direct_iov_prepare(c64_process *p, uint64_t iov_addr, uint64_t iov_cnt, bool write_guest,
								struct iovec out[16], size_t *out_cnt) {
	if (!iov_cnt || iov_cnt > 16)
		return false;
	c64_guest_iov g[16];
	if (!c64_desktop_read(p, iov_addr, g, (size_t)iov_cnt * sizeof(*g)))
		return false;
	size_t total = 0, used = 0;
	for (size_t i = 0; i < (size_t)iov_cnt; ++i) {
		if (!g[i].size)
			continue;
		if (g[i].size > C64_IO_LIMIT - total)
			return false;
		void *ptr = c64_desktop_direct_io_span(p, g[i].address, (size_t)g[i].size, write_guest);
		if (!ptr)
			return false;
		out[used++] = (struct iovec){.iov_base = ptr, .iov_len = (size_t)g[i].size};
		total += (size_t)g[i].size;
	}
	*out_cnt = used;
	return true;
}

/* A guest buffer may span independently allocated VM pages. Gather/scatter
	once so a vectored datagram or pipe write remains a single host operation. */
int c64_desktop_gather(c64_process *p, c64_ipc_payload *io, uint64_t addr, uint64_t len, bool vector, bool input,
					bool clamp) {
	if (vector) {
		if (len > 1024)
			return -EINVAL;
		io->count = len;
		if (!c64_desktop_read(p, addr, io->entries, io->count * sizeof(c64_guest_iov)))
			return -EFAULT;
	} else {
		io->count = 1;
		io->entries[0] = (c64_guest_iov){addr, len};
	}
	for (size_t i = 0; i < io->count; ++i) {
		c64_guest_iov v = io->entries[i];
		if (v.size > C64_IO_LIMIT - io->size) {
			if (!clamp)
				return -EMSGSIZE;
			v.size = C64_IO_LIMIT - io->size;
			io->entries[i].size = v.size;
			io->count = i + 1;
		}
		c64_access acc = input ? C64_ACCESS_READ : C64_ACCESS_WRITE;
		if (c64_vm_probe(p->vm, v.address, v.size, acc, 1, nullptr) != C64_OK &&
			(!c64_sparse_materialize_range(p, v.address, v.size, acc) ||
			c64_vm_probe(p->vm, v.address, v.size, acc, 1, nullptr) != C64_OK))
			return -EFAULT;
		io->size += v.size;
	}
	io->data = malloc(io->size ? io->size : 1);
	if (!io->data)
		return -ENOMEM;
	size_t pos = 0;
	for (size_t i = 0; input && i < io->count; ++i) {
		c64_guest_iov v = io->entries[i];
		if (!c64_desktop_read(p, v.address, io->data + pos, v.size)) {
			free(io->data);
			return -EFAULT;
		}
		pos += v.size;
	}
	return 0;
}

int c64_desktop_scatter(c64_process *p, const c64_ipc_payload *io, size_t size) {
	size_t pos = 0;
	for (size_t i = 0; pos < size && i < io->count; ++i) {
		c64_guest_iov v = io->entries[i];
		size_t n = v.size < size - pos ? v.size : size - pos;
		if (c64_copyout(p, v.address, io->data + pos, n))
			return -EFAULT;
		pos += n;
	}
	return 0;
}

int64_t c64_desktop_fd_pair(c64_process *p, int fds[2], uint64_t addr, bool cloexec) {
	c64_file *files[2] = {c64_desktop_make_file(fds[0]), c64_desktop_make_file(fds[1])};
	if (!files[0] || !files[1]) {
		free(files[0]);
		free(files[1]);
		close(fds[0]);
		close(fds[1]);
		return -ENOMEM;
	}
	int slots[2] = {-1, -1};
	pthread_mutex_lock(&p->fd_lock);
	slots[0] = c64_fd_reserve(p, 0);
	if (slots[0] >= 0)
		slots[1] = c64_fd_reserve(p, 0);
	int64_t ret = slots[0] < 0 ? slots[0] : slots[1] < 0 ? slots[1] : 0;
	if (ret < 0) {
		for (unsigned i = 0; i < 2; ++i)
			if (slots[i] >= 0)
				c64_fd_cancel(p, (unsigned)slots[i]);
	}
	pthread_mutex_unlock(&p->fd_lock);
	if (ret < 0) {
		free(files[0]);
		free(files[1]);
		close(fds[0]);
		close(fds[1]);
		return ret;
	}
	if (c64_copyout(p, addr, slots, sizeof(slots))) {
		pthread_mutex_lock(&p->fd_lock);
		for (unsigned i = 0; i < 2; ++i)
			c64_fd_cancel(p, (unsigned)slots[i]);
		pthread_mutex_unlock(&p->fd_lock);
		free(files[0]);
		free(files[1]);
		close(fds[0]);
		close(fds[1]);
		return -EFAULT;
	}
	pthread_mutex_lock(&p->fd_lock);
	for (unsigned i = 0; i < 2; ++i)
		c64_fd_commit(p, (unsigned)slots[i], files[i], cloexec);
	pthread_mutex_unlock(&p->fd_lock);
	return 0;
}




typedef struct {
	uint32_t events, pad;
	uint64_t data;
} guest_event;

/* Lazily split a shared dup/fcntl c64_file into an independent host fd only
	when registered with epoll_ctl(EPOLL_CTL_ADD). This preserves zero-syscall
	dup/close throughput while matching Linux's per-(file, fd) epoll keys. */
static bool epoll_split_shared_fd(c64_process *p, uint64_t guest_fd, bool force_split) {
	if (guest_fd >= C64_FD_LIMIT)
		return false;
	c64_file *old = nullptr;
	pthread_mutex_lock(&p->fd_lock);
	c64_fd_slot *slot = &c64_fd_slots(p)[guest_fd];
	c64_file *f = slot->file;
	if (f && f->host >= 0 && !f->pipe && !f->directory && !f->proc_maps_kind) {
		unsigned refs = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
		uint32_t owner = __atomic_load_n(&f->epoll_gfd_plus1, __ATOMIC_ACQUIRE);
		if (refs > 1 || (force_split && owner != 0 && owner != (uint32_t)guest_fd + 1u)) {
			int dup_host = fcntl(f->host, F_DUPFD_CLOEXEC, 3);
			if (dup_host >= 0) {
				c64_file *copy = calloc(1, sizeof(*copy));
				if (copy) {
					copy->host = dup_host;
					copy->kind = f->kind;
					copy->refs = 1;
					copy->flags = f->flags;
					copy->proc_fd_dir = f->proc_fd_dir;
					copy->fanotify_fd = f->fanotify_fd;
					copy->mount = f->mount;
					__atomic_store_n(&slot->file, copy, __ATOMIC_RELEASE);
					old = f;
				} else {
					close(dup_host);
				}
			}
		}
	}
	pthread_mutex_unlock(&p->fd_lock);
	if (old) {
		c64_file_release(p, old);
		return true;
	}
	return false;
}

static int64_t epoll_call(c64_desktop_call *c, uint64_t nr, int fd, const uint64_t a[6]) {
	c64_process *p = c->p;
	if (nr == 21) {
		struct epoll_event ev = {0};
		if (a[1] != EPOLL_CTL_DEL) {
			guest_event g;
			if (!c64_desktop_read(p, a[3], &g, sizeof(g)))
				return -EFAULT;
			ev.events = g.events;
			ev.data.u64 = g.data;
		}
		if (a[1] == EPOLL_CTL_ADD)
			(void)epoll_split_shared_fd(p, a[2], false);
		int tfd = c64_desktop_fd(c, a[2]);
		c64_file *tf = (tfd >= 0 && c->count > 0) ? c->files[c->count - 1] : nullptr;
		int64_t rc = c64_host_result(epoll_ctl(fd, (int)a[1], tfd, &ev));
		if (a[1] == EPOLL_CTL_ADD && rc == -EEXIST && tf) {
			uint32_t owner = __atomic_load_n(&tf->epoll_gfd_plus1, __ATOMIC_ACQUIRE);
			if (owner != 0 && owner != (uint32_t)a[2] + 1u && epoll_split_shared_fd(p, a[2], true)) {
				tfd = c64_desktop_fd(c, a[2]);
				tf = (tfd >= 0 && c->count > 0) ? c->files[c->count - 1] : nullptr;
				rc = c64_host_result(epoll_ctl(fd, EPOLL_CTL_ADD, tfd, &ev));
			}
		}
		if (a[1] == EPOLL_CTL_ADD && rc == 0 && tf) {
			uint32_t zero = 0;
			(void)__atomic_compare_exchange_n(&tf->epoll_gfd_plus1, &zero, (uint32_t)a[2] + 1u,
											false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		} else if (a[1] == EPOLL_CTL_DEL && rc == 0 && tf) {
			uint32_t expect = (uint32_t)a[2] + 1u;
			(void)__atomic_compare_exchange_n(&tf->epoll_gfd_plus1, &expect, 0u, false,
											__ATOMIC_RELEASE, __ATOMIC_RELAXED);
		}
		return rc;
	}
	if ((int)a[2] <= 0 || a[2] > C64_IO_LIMIT / sizeof(guest_event))
		return -EINVAL;
	if (c64_vm_probe(p->vm, a[1], sizeof(guest_event), C64_ACCESS_WRITE, 1, nullptr) != C64_OK &&
		!(p->desktop && p->sparse_count &&
		c64_sparse_materialize_range(p, a[1], sizeof(guest_event), C64_ACCESS_WRITE) &&
		c64_vm_probe(p->vm, a[1], sizeof(guest_event), C64_ACCESS_WRITE, 1, nullptr) == C64_OK))
		return -EFAULT;
#ifndef SYS_epoll_pwait2
	if (nr == 441)
		return -ENOSYS;
#endif
	struct timespec timeout;
	uint64_t mask = 0;
	if (a[4] && a[5] != sizeof(mask))
		return -EINVAL;
	if ((nr == 441 && a[3] && !c64_desktop_read(p, a[3], &timeout, sizeof(timeout))) ||
		(a[4] && !c64_desktop_read(p, a[4], &mask, sizeof(mask))))
		return -EFAULT;
	struct epoll_event stack_events[64];
	struct epoll_event *events = a[2] <= 64 ? stack_events : calloc(a[2], sizeof(*events));
	if (!events)
		return -ENOMEM;
	c64_thread *t = c64_current_thread;
	bool use_mask = a[4] != 0 && t != nullptr;
	uint64_t saved_guest = 0, saved_host = 0, host_mask = mask;
	bool skip_wait = false;
	if (use_mask) {
		skip_wait = c64_desktop_temp_mask_enter(t, mask, &saved_guest, &saved_host, &host_mask);
	} else if (a[4]) {
		host_mask &= ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
						(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
	}
	int64_t rc;
	if (skip_wait) {
		rc = -EINTR;
	} else {
		if ((nr == 22 && ((int)a[3] < 0 || (int)a[3] >= 200)) ||
			(nr == 441 && (!a[3] || timeout.tv_sec > 0 || timeout.tv_nsec >= 200000000L)))
			c64_desktop_maybe_trim_idle(p);
#ifdef SYS_epoll_pwait2
		if (nr == 441)
			rc = c64_host_result(syscall(SYS_epoll_pwait2, fd, events, (int)a[2],
										a[3] ? &timeout : nullptr,
										a[4] ? &host_mask : nullptr, a[5]));
		else
#endif
			rc = c64_host_result(syscall(SYS_epoll_pwait, fd, events, (int)a[2], (int)a[3],
										a[4] ? &host_mask : nullptr, a[5]));
	}
	if (rc > 0) {
		if ((size_t)rc <= 64) {
			guest_event g[64];
			for (int i = 0; i < rc; ++i)
				g[i] = (guest_event){.events = events[i].events, .data = events[i].data.u64};
			if (c64_copyout(p, a[1], g, (size_t)rc * sizeof(*g)))
				rc = -EFAULT;
		} else {
			for (int i = 0; i < rc; ++i) {
				guest_event g = {.events = events[i].events, .data = events[i].data.u64};
				if (c64_copyout(p, a[1] + (unsigned)i * sizeof(g), &g, sizeof(g)))
					rc = -EFAULT;
			}
		}
	}
	if (events != stack_events)
		free(events);
	if (use_mask)
		return c64_desktop_temp_mask_leave(t, mask, saved_guest, saved_host, rc);
	return rc;
}

static int64_t poll_call(c64_desktop_call *c, const uint64_t a[6], bool select) {
	c64_process *p = c->p;
	uint64_t nfds = a[select ? 0 : 1], timeaddr = a[select ? 4 : 2];
	if (nfds > C64_FD_LIMIT)
		return -EINVAL;
	struct timespec timeout;
	if (timeaddr && !c64_desktop_read(p, timeaddr, &timeout, sizeof(timeout)))
		return -EFAULT;
	uint64_t sig[2] = {a[3], a[4]}, mask = 0;
	if (select) {
		sig[0] = 0;
		if (a[5] && !c64_desktop_read(p, a[5], sig, sizeof(sig)))
			return -EFAULT;
	}
	if (sig[0] && sig[1] != sizeof(mask))
		return -EINVAL;
	if (sig[0] && !c64_desktop_read(p, sig[0], &mask, sizeof(mask)))
		return -EFAULT;
	uint64_t sets[3][C64_FD_LIMIT / 64] = {{0}};
	size_t bytes = ((nfds + 63) / 64) * 8;
	struct pollfd guest_inline[64], host_inline[64];
	struct pollfd *heap_pfds = nullptr;
	struct pollfd *guest = guest_inline, *host = host_inline;
	if (nfds > 64) {
		heap_pfds = malloc((size_t)nfds * 2u * sizeof(*heap_pfds));
		if (!heap_pfds)
			return -ENOMEM;
		guest = heap_pfds;
		host = heap_pfds + nfds;
	}
	if (select) {
		for (unsigned k = 0; k < 3; ++k)
			if (a[k + 1] && !c64_desktop_read(p, a[k + 1], sets[k], bytes)) {
				free(heap_pfds);
				return -EFAULT;
			}
	} else if (nfds && !c64_desktop_read(p, a[0], guest, nfds * sizeof(*guest))) {
		free(heap_pfds);
		return -EFAULT;
	}
	bool invalid = false;
	for (unsigned i = 0; i < nfds; ++i) {
		if (select) {
			short events = 0;
			uint64_t bit = UINT64_C(1) << (i % 64);
			if (sets[0][i / 64] & bit)
				events |= POLLIN;
			if (sets[1][i / 64] & bit)
				events |= POLLOUT;
			if (sets[2][i / 64] & bit)
				events |= POLLPRI;
			guest[i] = (struct pollfd){events ? (int)i : -1, events, 0};
		}
		host[i] = guest[i];
		if (guest[i].fd < 0)
			continue;
		host[i].fd = c64_desktop_fd(c, (unsigned)guest[i].fd);
		if (host[i].fd < 0) {
			if (select) {
				free(heap_pfds);
				return -EBADF;
			}
			invalid = true;
		}
	}
	c64_thread *t = c64_current_thread;
	bool use_mask = sig[0] != 0 && t != nullptr;
	uint64_t saved_guest = 0, saved_host = 0, host_mask = mask;
	bool skip_wait = false;
	if (use_mask) {
		skip_wait = c64_desktop_temp_mask_enter(t, mask, &saved_guest, &saved_host, &host_mask);
	} else if (sig[0]) {
		host_mask &= ~((UINT64_C(1) << (SIGURG - 1)) | (UINT64_C(1) << (SIGSEGV - 1)) |
						(UINT64_C(1) << (SIGBUS - 1)) | (UINT64_C(3) << 31));
	}
	struct timespec zero = {0};
	if (!skip_wait && !invalid && (!timeaddr || timeout.tv_sec > 0 || timeout.tv_nsec >= 200000000L))
		c64_desktop_maybe_trim_idle(p);
	int64_t ret = skip_wait ? -EINTR
							: c64_host_result(syscall(SYS_ppoll, host, nfds,
														invalid    ? &zero
														: timeaddr ? &timeout
																: nullptr,
														sig[0] ? &host_mask : nullptr,
														sig[0] ? sig[1] : 0));
	if (!invalid && timeaddr && (ret >= 0 || ret == -EINTR) && !(p->personality & 0x04000000u)) {
		if (select) {
			if (c64_copyout(p, timeaddr, &timeout, sizeof(timeout)))
				ret = -EFAULT;
		} else if (c64_vm_probe(p->vm, timeaddr, sizeof(timeout), C64_ACCESS_WRITE, 1, nullptr) == C64_OK) {
			(void)c64_copyout(p, timeaddr, &timeout, sizeof(timeout));
		}
	}
	if (ret >= 0) {
		memset(sets, 0, sizeof(sets));
		ret = 0;
		for (unsigned i = 0; i < nfds; ++i) {
			short ev = guest[i].fd >= 0 && host[i].fd < 0 ? POLLNVAL : host[i].revents;
			guest[i].revents = ev;
			if (!select) {
				ret += ev != 0;
				continue;
			}
			const short modes[] = {POLLIN | POLLHUP | POLLERR, POLLOUT | POLLERR, POLLPRI};
			const short requests[] = {POLLIN, POLLOUT, POLLPRI};
			for (unsigned k = 0; k < 3; ++k)
				if ((ev & modes[k]) && (guest[i].events & requests[k])) {
					sets[k][i / 64] |= UINT64_C(1) << (i % 64);
					++ret;
				}
		}
		if (select) {
			for (unsigned k = 0; k < 3; ++k)
				if (a[k + 1] && c64_copyout(p, a[k + 1], sets[k], bytes)) {
					ret = -EFAULT;
					break;
				}
		} else if (nfds && c64_copyout(p, a[0], guest, nfds * sizeof(*guest))) {
			ret = -EFAULT;
		}
	}
	free(heap_pfds);
	if (use_mask)
		return c64_desktop_temp_mask_leave(t, mask, saved_guest, saved_host, ret);
	return ret;
}


int64_t c64_desktop_ipc(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	int fd;
	switch (nr) {
	case 19:
		return c64_desktop_install(p, eventfd((unsigned)a[0], (int)a[1] | EFD_CLOEXEC),
									(a[1] & EFD_CLOEXEC) != 0, 0);
	case 20:
		return c64_desktop_install(p, epoll_create1((int)a[0] | EPOLL_CLOEXEC), (a[0] & EPOLL_CLOEXEC) != 0,
									0);
	case 59: {
		uint32_t gflags = (uint32_t)a[1];
		/* Linux pipe2 only permits O_CLOEXEC, O_NONBLOCK, O_DIRECT (AArch64 0x10000), O_NOTIFICATION_PIPE (0x80). */
		if (gflags & ~(uint32_t)(C64_O_CLOEXEC | C64_O_NONBLOCK | 0x10000u | 0x80u))
			return -EINVAL;
		int fds[2];
		if (pipe2(fds, c64_open_flags(gflags) | O_CLOEXEC) < 0)
			return -errno;
		return c64_desktop_fd_pair(p, fds, a[0], (gflags & C64_O_CLOEXEC) != 0);
	}
	case 72:
	case 73:
		return poll_call(c, a, nr == 72);
	case 74: {
		uint64_t mask;
		if (a[2] != sizeof(mask))
			return -EINVAL;
		if (!c64_desktop_read(p, a[1], &mask, sizeof(mask)))
			return -EFAULT;
		mask &= ~(UINT64_C(1) << (SIGURG - 1));
		fd = (int)a[0] == -1 ? -1 : c64_desktop_fd(c, a[0]);
		if (fd < 0 && (int)a[0] != -1)
			return -EBADF;
		int r = (int)syscall(SYS_signalfd4, fd, &mask, a[2], a[3] | O_CLOEXEC);
		if (r < 0)
			return -errno;
		return fd < 0 ? c64_desktop_install(p, r, (a[3] & O_CLOEXEC) != 0, 0) : (int)a[0];
	}
	case 85:
		return c64_desktop_install(p, timerfd_create((int)a[0], (int)a[1] | TFD_CLOEXEC),
									(a[1] & TFD_CLOEXEC) != 0, 0);
	case 279: {
		char name[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], name);
		return err ? -err
					: c64_desktop_install(p, memfd_create(name, (unsigned)a[1] | MFD_CLOEXEC),
										(a[1] & MFD_CLOEXEC) != 0, 0);
	}
	case 436: {
		uint32_t first = (uint32_t)a[0], last = (uint32_t)a[1], flags = (uint32_t)a[2];
		if (first > last || (flags & ~UINT32_C(6)))
			return -EINVAL;
		pthread_mutex_lock(&p->fd_lock);
		c64_thread *t = c64_current_thread;
		if ((flags & 2u) && t && t->files && t->files->users > 1) {
			c64_fd_table *copy = c64_fd_table_copy(t->files);
			if (!copy) {
				pthread_mutex_unlock(&p->fd_lock);
				return -ENOMEM;
			}
			c64_fd_table_release(p, t->files);
			t->files = copy;
		}
		for (uint64_t i = first; i < C64_FD_LIMIT && i <= last; ++i) {
			if (flags & 4u) {
				if (c64_fd_slots(p)[i].file)
					c64_fd_slots(p)[i].cloexec = true;
			} else {
				(void)c64_fd_close(p, i);
			}
		}
		pthread_mutex_unlock(&p->fd_lock);
		return 0;
	}
	case 272: /* kcmp */ {
#ifdef SYS_kcmp
		pid_t p1 = (pid_t)a[0], p2 = (pid_t)a[1];
		int type = (int)a[2];
		uint64_t idx1 = a[3], idx2 = a[4];
		if (type == 0) { /* KCMP_FILE */
			pid_t self = getpid();
			if (p1 == self) {
				int h1 = c64_desktop_fd(c, idx1);
				if (h1 < 0)
					return -EBADF;
				idx1 = (uint64_t)(unsigned)h1;
			}
			if (p2 == self) {
				int h2 = c64_desktop_fd(c, idx2);
				if (h2 < 0)
					return -EBADF;
				idx2 = (uint64_t)(unsigned)h2;
			}
		}
		return c64_host_result(syscall(SYS_kcmp, p1, p2, type, idx1, idx2));
#else
		return -ENOSYS;
#endif
	}
	case 180: { /* mq_open(name, oflag, mode, attr) */
#ifdef SYS_mq_open
		char name[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], name);
		if (err)
			return -err;
		int flags = c64_open_flags((unsigned)a[1]);
		int64_t attr[8] = {0};
		void *attr_ptr = nullptr;
		if ((flags & O_CREAT) && a[3]) {
			if (!c64_desktop_read(p, a[3], attr, sizeof(attr)))
				return -EFAULT;
			attr_ptr = attr;
		}
		int host_fd = (int)syscall(SYS_mq_open, name, flags | O_CLOEXEC, (mode_t)a[2], attr_ptr);
		return c64_desktop_install(p, host_fd, (flags & O_CLOEXEC) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 181: { /* mq_unlink(name) */
#ifdef SYS_mq_unlink
		char name[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], name);
		if (err)
			return -err;
		return c64_host_result(syscall(SYS_mq_unlink, name));
#else
		return -ENOSYS;
#endif
	}
	case 21:
	case 22:
	case 63:
	case 64:
	case 65:
	case 66:
	case 67:
	case 68:
	case 69:
	case 70:
	case 71:
	case 75:
	case 76:
	case 77:
	case 86:
	case 87:
	case 182:
	case 183:
	case 184:
	case 185:
	case 285:
	case 286:
	case 287:
	case 441:
		fd = c64_desktop_fd(c, a[0]);
		break;
	default:
		*handled = false;
		return 0;
	}
	if (fd < 0) {
		if ((p->services.output || p->run.loader_repeat > 1) && (nr == 64 || nr == 66))
			*handled = false;
		return -EBADF;
	}
	switch (nr) {
	case 21:
	case 22:
	case 441:
		return epoll_call(c, nr, fd, a);
	case 63:
	case 64:
	case 65:
	case 66:
	case 67:
	case 68: {
		if (c->count > 0 && c->files[c->count - 1]->fanotify_fd)
			return c64_desktop_fanotify_io(c, fd, nr, a);
		if (c->count > 0 && c->files[c->count - 1]->proc_maps_kind && nr == 67 && a[3] == 0)
			c64_proc_maps_refresh(p, c->files[c->count - 1]);
		bool input = !(nr & 1);
		bool vector = nr == 65 || nr == 66;
		if (vector) {
			struct iovec direct_iov[16];
			size_t direct_cnt = 0;
			if (c64_desktop_direct_iov_prepare(p, a[1], a[2], !input, direct_iov, &direct_cnt)) {
				if (!direct_cnt)
					return 0;
				int64_t ret;
				C64_RETRY_INTR(ret, p,
								input ? writev(fd, direct_iov, (int)direct_cnt)
									: readv(fd, direct_iov, (int)direct_cnt));
				if (!input && ret > 0)
					c64_desktop_direct_io_finish_write(p);
				return ret;
			}
		}
		if (!vector) {
			if (!a[2]) {
				uint8_t dummy = 0;
				int64_t ret;
				if (nr == 67)
					C64_RETRY_INTR(ret, p, pread(fd, &dummy, 0, (off_t)a[3]));
				else if (nr == 68)
					C64_RETRY_INTR(ret, p, pwrite(fd, &dummy, 0, (off_t)a[3]));
				else
					C64_RETRY_INTR(ret, p, input ? write(fd, &dummy, 0) : read(fd, &dummy, 0));
				return ret;
			}
			size_t direct_len = a[2] > C64_IO_LIMIT ? C64_IO_LIMIT : (size_t)a[2];
			if (a[2] > C64_IO_LIMIT) {
				struct stat st;
				if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
					direct_len = (size_t)(a[2] > 0x7ffff000u ? 0x7ffff000u : a[2]);
			}
			void *direct = c64_desktop_direct_io_span(p, a[1], direct_len, !input);
			if (direct) {
				int64_t ret;
				if (nr == 67)
					C64_RETRY_INTR(ret, p, pread(fd, direct, direct_len, (off_t)a[3]));
				else if (nr == 68)
					C64_RETRY_INTR(ret, p, pwrite(fd, direct, direct_len, (off_t)a[3]));
				else if (input)
					C64_RETRY_INTR(ret, p, write(fd, direct, direct_len));
				else
					C64_RETRY_INTR(ret, p, read(fd, direct, direct_len));
				if (!input && ret > 0)
					c64_desktop_direct_io_finish_write(p);
				return ret;
			}
		}
		if (!vector && a[2] > C64_IO_LIMIT) {
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
				uint64_t want = a[2] > 0x7ffff000u ? 0x7ffff000u : a[2];
				size_t chunk_cap = 4u * 1024u * 1024u;
				char *buf = malloc(chunk_cap);
				if (!buf)
					return -ENOMEM;
				uint64_t done = 0;
				int64_t err = 0;
				while (done < want) {
					size_t step = (size_t)(want - done < chunk_cap ? want - done : chunk_cap);
					if (input && !c64_desktop_read(p, a[1] + done, buf, step)) {
						err = -EFAULT;
						break;
					}
					int64_t n;
					if (nr == 67)
						C64_RETRY_INTR(n, p, pread(fd, buf, step, (off_t)(a[3] + done)));
					else if (nr == 68)
						C64_RETRY_INTR(n, p, pwrite(fd, buf, step, (off_t)(a[3] + done)));
					else if (input)
						C64_RETRY_INTR(n, p, write(fd, buf, step));
					else
						C64_RETRY_INTR(n, p, read(fd, buf, step));
					if (n < 0) {
						err = n;
						break;
					}
					if (!n)
						break;
					if (!input && c64_copyout(p, a[1] + done, buf, (size_t)n)) {
						err = -EFAULT;
						break;
					}
					done += (uint64_t)n;
					if ((size_t)n < step)
						break;
				}
				free(buf);
				return done ? (int64_t)done : err;
			}
		}
		c64_ipc_payload io = {0};
		int64_t ret = c64_desktop_gather(p, &io, a[1], a[2], vector, input, true);
		if (ret)
			return ret;
		if (nr == 67)
			C64_RETRY_INTR(ret, p, pread(fd, io.data, io.size, (off_t)a[3]));
		else if (nr == 68)
			C64_RETRY_INTR(ret, p, pwrite(fd, io.data, io.size, (off_t)a[3]));
		else if (input)
			C64_RETRY_INTR(ret, p, write(fd, io.data, io.size));
		else
			C64_RETRY_INTR(ret, p, read(fd, io.data, io.size));
		if (!input && ret > 0 && c64_desktop_scatter(p, &io, (size_t)ret))
			ret = -EFAULT;
		free(io.data);
		return ret;
	}
	case 69:
	case 70:
	case 286:
	case 287: {
		bool input = nr == 70 || nr == 287;
		bool v2 = nr == 286 || nr == 287;
		struct iovec direct_iov[16];
		size_t direct_cnt = 0;
		if (c64_desktop_direct_iov_prepare(p, a[1], a[2], !input, direct_iov, &direct_cnt)) {
			if (!direct_cnt)
				return 0;
			int64_t ret;
			if (v2)
				C64_RETRY_INTR(ret, p,
								syscall(input ? SYS_pwritev2 : SYS_preadv2, fd, direct_iov,
										direct_cnt, a[3], a[4], a[5]));
			else
				C64_RETRY_INTR(ret, p,
								syscall(input ? SYS_pwritev : SYS_preadv, fd, direct_iov,
										direct_cnt, a[3], a[4]));
			if (!input && ret > 0)
				c64_desktop_direct_io_finish_write(p);
			return ret;
		}
		c64_ipc_payload io;
		io.data = nullptr;
		io.size = 0;
		io.count = 0;
		int64_t ret = c64_desktop_gather(p, &io, a[1], a[2], true, input, true);
		if (ret)
			return ret;
		struct iovec iov = {io.data, io.size};
		if (v2)
			C64_RETRY_INTR(ret, p,
							syscall(input ? SYS_pwritev2 : SYS_preadv2, fd, &iov, (size_t)1, a[3],
									a[4], a[5]));
		else
			C64_RETRY_INTR(ret, p,
							syscall(input ? SYS_pwritev : SYS_preadv, fd, &iov, (size_t)1, a[3],
									a[4]));
		if (!input && ret > 0 && c64_desktop_scatter(p, &io, (size_t)ret))
			ret = -EFAULT;
		free(io.data);
		return ret;
	}
	case 77: /* tee */ {
		int other = c64_desktop_fd(c, a[1]);
		if (other < 0)
			return -EBADF;
		int64_t ret;
		C64_RETRY_INTR(ret, p, tee(fd, other, (size_t)a[2], (unsigned)a[3]));
		return ret;
	}
	case 71:
	case 76:
	case 285: {
		off_t in = 0, out = 0;
		uint64_t ip = a[nr == 71 ? 2 : 1], op = nr == 71 ? 0 : a[3];
		if ((ip && !c64_desktop_read(p, ip, &in, sizeof(in))) ||
			(op && !c64_desktop_read(p, op, &out, sizeof(out))))
			return -EFAULT;
		int other = c64_desktop_fd(c, a[nr == 71 ? 1 : 2]);
		int64_t ret;
		if (nr == 71)
			C64_RETRY_INTR(ret, p, sendfile(fd, other, ip ? &in : nullptr, a[3]));
		else
			C64_RETRY_INTR(ret, p,
							syscall(nr == 76 ? SYS_splice : SYS_copy_file_range, fd,
									ip ? &in : nullptr, other, op ? &out : nullptr, a[4], a[5]));
		if (ret >= 0 &&
			((ip && c64_copyout(p, ip, &in, sizeof(in))) || (op && c64_copyout(p, op, &out, sizeof(out)))))
			return -EFAULT;
		return ret;
	}
	case 75: { /* vmsplice(fd, iov, nr_segs, flags) */
		struct stat st;
		if (fstat(fd, &st) < 0)
			return -errno;
		if (!S_ISFIFO(st.st_mode))
			return -EBADF;
		int fl = fcntl(fd, F_GETFL);
		if (fl < 0)
			return -errno;
		bool read_pipe = (fl & O_ACCMODE) == O_RDONLY;
		c64_ipc_payload io = {0};
		int err = c64_desktop_gather(p, &io, a[1], a[2], true, !read_pipe, true);
		if (err)
			return err;
		int64_t rc = 0;
		if (io.size) {
			unsigned sflags = (unsigned)a[3] & ~(unsigned)SPLICE_F_GIFT;
			if (read_pipe) {
				struct iovec iov = {.iov_base = io.data, .iov_len = io.size};
				C64_RETRY_INTR(rc, p, vmsplice(fd, &iov, 1, sflags));
				if (rc > 0 && c64_desktop_scatter(p, &io, (size_t)rc))
					rc = -EFAULT;
			} else {
				/* Copying into the pipe with write() avoids Linux pinning freed heap pages
					in the pipe ring buffer (which vmsplice_to_pipe does even without SPLICE_F_GIFT).
					When SPLICE_F_NONBLOCK is set on a blocking fd, cap each write to the pipe's
					currently free buffer space so write() never blocks past pipe capacity. */
				if ((sflags & SPLICE_F_NONBLOCK) && !(fl & O_NONBLOCK)) {
					size_t done = 0;
					while (done < io.size) {
						struct pollfd pfd = {.fd = fd, .events = POLLOUT};
						int pr = poll(&pfd, 1, 0);
						if (pr < 0) {
							rc = done ? (int64_t)done : -errno;
							break;
						}
						if (pr == 0) {
							rc = done ? (int64_t)done : -EAGAIN;
							break;
						}
						if (pfd.revents & POLLERR) {
							rc = done ? (int64_t)done : -EPIPE;
							break;
						}
						int cap = fcntl(fd, F_GETPIPE_SZ);
						int queued = 0;
						if (cap <= 0 || ioctl(fd, FIONREAD, &queued) < 0) {
							rc = done ? (int64_t)done : -EAGAIN;
							break;
						}
						int avail = cap - queued;
						if (avail <= 0) {
							rc = done ? (int64_t)done : -EAGAIN;
							break;
						}
						size_t step = io.size - done;
						if (step > (size_t)avail)
							step = (size_t)avail;
						if (step > 4096u)
							step = 4096u;
						int64_t w;
						C64_RETRY_INTR(w, p, write(fd, io.data + done, step));
						if (w <= 0) {
							rc = done ? (int64_t)done : (w < 0 ? w : -EAGAIN);
							break;
						}
						done += (size_t)w;
						rc = (int64_t)done;
						if ((size_t)w < step)
							break;
					}
				} else {
					C64_RETRY_INTR(rc, p, write(fd, io.data, io.size));
				}
			}
		}
		free(io.data);
		return rc;
	}
	case 86:
	case 87: {
		struct itimerspec next, old;
		if (nr == 86 && !c64_desktop_read(p, a[2], &next, sizeof(next)))
			return -EFAULT;
		if ((nr == 86 ? timerfd_settime(fd, (int)a[1], &next, &old) : timerfd_gettime(fd, &old)) < 0)
			return -errno;
		uint64_t dest = a[nr == 86 ? 3 : 1];
		return dest || nr == 87 ? c64_copyout(p, dest, &old, sizeof(old)) : 0;
	}
	case 182: { /* mq_timedsend(mqdes, msg_ptr, msg_len, msg_prio, abs_timeout) */
#ifdef SYS_mq_timedsend
		if (a[2] > C64_IO_LIMIT)
			return -EMSGSIZE;
		size_t len = (size_t)a[2];
		struct timespec ts = {0};
		if (a[4] && !c64_desktop_read(p, a[4], &ts, sizeof(ts)))
			return -EFAULT;
		char *buf = len ? malloc(len) : nullptr;
		if (len && !buf)
			return -ENOMEM;
		if (len && !c64_desktop_read(p, a[1], buf, len)) {
			free(buf);
			return -EFAULT;
		}
		int64_t rc;
		char dummy = 0;
		C64_RETRY_INTR(rc, p,
						syscall(SYS_mq_timedsend, fd, len ? buf : &dummy, len, (unsigned)a[3],
								a[4] ? &ts : nullptr));
		free(buf);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	case 183: { /* mq_timedreceive(mqdes, msg_ptr, msg_len, msg_prio, abs_timeout) */
#ifdef SYS_mq_timedreceive
		if (a[2] > C64_IO_LIMIT)
			return -EINVAL;
		size_t len = (size_t)a[2];
		struct timespec ts = {0};
		if (a[4] && !c64_desktop_read(p, a[4], &ts, sizeof(ts)))
			return -EFAULT;
		char *buf = len ? malloc(len) : nullptr;
		if (len && !buf)
			return -ENOMEM;
		unsigned prio = 0;
		int64_t rc;
		char dummy = 0;
		C64_RETRY_INTR(rc, p,
						syscall(SYS_mq_timedreceive, fd, len ? buf : &dummy, len,
								a[3] ? &prio : nullptr, a[4] ? &ts : nullptr));
		if (rc >= 0) {
			if ((rc > 0 && c64_copyout(p, a[1], buf, (size_t)rc)) ||
				(a[3] && c64_copyout(p, a[3], &prio, sizeof(prio))))
				rc = -EFAULT;
		}
		free(buf);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	case 184: { /* mq_notify(mqdes, sevp) */
#ifdef SYS_mq_notify
		struct sigevent sev = {0};
		if (a[1]) {
			if (!c64_desktop_read(p, a[1], &sev, sizeof(sev)))
				return -EFAULT;
			if (sev.sigev_notify == SIGEV_THREAD)
				return -ENOSYS;
		}
		return c64_host_result(syscall(SYS_mq_notify, fd, a[1] ? &sev : nullptr));
#else
		return -ENOSYS;
#endif
	}
	case 185: { /* mq_getsetattr(mqdes, newattr, oldattr) */
#ifdef SYS_mq_getsetattr
		int64_t na[8] = {0}, oa[8] = {0};
		if (a[1] && !c64_desktop_read(p, a[1], na, sizeof(na)))
			return -EFAULT;
		if (syscall(SYS_mq_getsetattr, fd, a[1] ? na : nullptr, a[2] ? oa : nullptr) < 0)
			return -errno;
		return a[2] ? c64_copyout(p, a[2], oa, sizeof(oa)) : 0;
#else
		return -ENOSYS;
#endif
	}
	default:
		*handled = false;
		return 0;
	}
}
#endif
