#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/vma.h"
#ifdef __linux__
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/timex.h>
#include <sys/utsname.h>
#include <unistd.h>

static int64_t virtual_prlimit(c64_process *p, pid_t pid, unsigned resource, uint64_t new_addr,
								uint64_t old_addr) {
	uint64_t next[2] = {0}, old[2] = {0};
	if (new_addr && !c64_desktop_read(p, new_addr, next, sizeof(next)))
		return -EFAULT;
	bool is_self = !pid || pid == getpid();
	if (is_self && (resource == RLIMIT_NOFILE || resource == RLIMIT_AS)) {
		if (syscall(SYS_prlimit64, 0, resource, nullptr, old) < 0)
			return -errno;
		pthread_mutex_lock(&p->fd_lock);
		if (resource == RLIMIT_NOFILE) {
			if (__atomic_load_n(&p->rlimit_nofile_set, __ATOMIC_ACQUIRE)) {
				old[0] = __atomic_load_n(&p->rlimit_nofile_cur, __ATOMIC_ACQUIRE);
				old[1] = __atomic_load_n(&p->rlimit_nofile_max, __ATOMIC_ACQUIRE);
			} else {
				if (old[0] > C64_FD_LIMIT)
					old[0] = C64_FD_LIMIT;
				if (old[1] > C64_FD_LIMIT)
					old[1] = C64_FD_LIMIT;
			}
			if (new_addr) {
				if (next[0] > next[1]) {
					pthread_mutex_unlock(&p->fd_lock);
					return -EINVAL;
				}
				if (next[1] > old[1] && geteuid() != 0) {
					pthread_mutex_unlock(&p->fd_lock);
					return -EPERM;
				}
				uint64_t cur = next[0] > C64_FD_LIMIT ? C64_FD_LIMIT : next[0];
				uint64_t max = next[1] > C64_FD_LIMIT ? C64_FD_LIMIT : next[1];
				__atomic_store_n(&p->rlimit_nofile_cur, cur, __ATOMIC_RELEASE);
				__atomic_store_n(&p->rlimit_nofile_max, max, __ATOMIC_RELEASE);
				__atomic_store_n(&p->rlimit_nofile_set, true, __ATOMIC_RELEASE);
				c64_desktop_raise_host_nofile(cur + 1024u);
			}
		} else {
			if (__atomic_load_n(&p->rlimit_as_set, __ATOMIC_ACQUIRE)) {
				old[0] = __atomic_load_n(&p->rlimit_as_cur, __ATOMIC_ACQUIRE);
				old[1] = __atomic_load_n(&p->rlimit_as_max, __ATOMIC_ACQUIRE);
			}
			if (new_addr) {
				if (next[0] > next[1]) {
					pthread_mutex_unlock(&p->fd_lock);
					return -EINVAL;
				}
				if (next[1] > old[1] && geteuid() != 0) {
					pthread_mutex_unlock(&p->fd_lock);
					return -EPERM;
				}
				__atomic_store_n(&p->rlimit_as_cur, next[0], __ATOMIC_RELEASE);
				__atomic_store_n(&p->rlimit_as_max, next[1], __ATOMIC_RELEASE);
				__atomic_store_n(&p->rlimit_as_set, true, __ATOMIC_RELEASE);
			}
		}
		pthread_mutex_unlock(&p->fd_lock);
		return old_addr ? c64_copyout(p, old_addr, old, sizeof(old)) : 0;
	}
	if (syscall(SYS_prlimit64, pid, resource, new_addr ? next : nullptr, old_addr ? old : nullptr) < 0)
		return -errno;
	return old_addr ? c64_copyout(p, old_addr, old, sizeof(old)) : 0;
}

static bool pidfd_is_self(int pfd) {
	char path[64], buf[512];
	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pfd);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = 0;
	const char *line = strstr(buf, "Pid:");
	if (!line)
		return false;
	long pid = strtol(line + 4, nullptr, 10);
	return pid > 0 && (pid_t)pid == getpid();
}

static int64_t identity(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	switch (nr) {
	case 101:
	case 115: {
		unsigned i = nr == 101 ? 0 : 2;
		struct timespec req, rem = {0};
		if (!c64_desktop_read(p, a[i], &req, sizeof(req)))
			return -EFAULT;
		clockid_t clk = CLOCK_MONOTONIC;
		if (nr == 115 && !c64_translate_clockid(c, (clockid_t)a[0], &clk))
			return -EINVAL;
		int cflags = nr == 101 ? 0 : (int)a[1];
		int64_t rc;
		for (;;) {
			rc = c64_host_result(syscall(SYS_clock_nanosleep, clk, cflags, &req, &rem));
			if (rc != -EINTR || c64_interrupt_requested(p))
				break;
			if (!(cflags & TIMER_ABSTIME))
				req = rem;
		}
		if (rc == -EINTR && a[i + 1] && (nr == 101 || !(a[1] & TIMER_ABSTIME)) &&
			c64_copyout(p, a[i + 1], &rem, sizeof(rem)))
			return -EFAULT;
		return rc;
	}
	case 113:
	case 114: {
		if (p->services.clock && nr == 113)
			return c64_clock_gettime(p, a);
		clockid_t clk;
		if (!c64_translate_clockid(c, (clockid_t)a[0], &clk))
			return -EINVAL;
		struct timespec ts;
		int rc = nr == 113 ? clock_gettime(clk, &ts) : clock_getres(clk, &ts);
		if (rc < 0)
			return -errno;
		return nr == 114 && !a[1] ? 0 : c64_copyout(p, a[1], &ts, sizeof(ts));
	}
	case 90: {
		struct __user_cap_header_struct h;
		struct __user_cap_data_struct data[2] = {0};
		if (!c64_desktop_read(p, a[0], &h, sizeof(h)))
			return -EFAULT;
		int64_t ret = c64_host_result(syscall(SYS_capget, &h, a[1] ? data : nullptr));
		if ((ret == -EINVAL || (ret == 0 && !a[1])) && c64_copyout(p, a[0], &h, sizeof(h)))
			return -EFAULT;
		size_t size = h.version == _LINUX_CAPABILITY_VERSION_1 ? sizeof(data[0]) : sizeof(data);
		return ret || !a[1] ? ret : c64_copyout(p, a[1], data, size);
	}
	case 91: {
		struct __user_cap_header_struct h;
		struct __user_cap_data_struct data[2] = {0};
		if (!c64_desktop_read(p, a[0], &h, sizeof(h)))
			return -EFAULT;
		size_t size = h.version == _LINUX_CAPABILITY_VERSION_1 ? sizeof(data[0]) : sizeof(data);
		if (a[1] && !c64_desktop_read(p, a[1], data, size))
			return -EFAULT;
		int64_t ret = c64_host_result(syscall(SYS_capset, &h, a[1] ? data : nullptr));
		if (ret == -EINVAL && c64_copyout(p, a[0], &h, sizeof(h)))
			return -EFAULT;
		return ret;
	}
	case 97: {
		uint64_t flags = a[0];
		const uint64_t allowed_ns = CLONE_FS | CLONE_SYSVSEM | CLONE_FILES |
									0x80u /* CLONE_NEWTIME */ |
									CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET |
									CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWCGROUP;
		if (flags & ~allowed_ns)
			return -EINVAL;
		if (flags & CLONE_FILES) {
			pthread_mutex_lock(&p->fd_lock);
			c64_thread *t = c64_current_thread;
			if (t && t->files && t->files->users > 1) {
				c64_fd_table *copy = c64_fd_table_copy(t->files);
				if (!copy) {
					pthread_mutex_unlock(&p->fd_lock);
					return -ENOMEM;
				}
				c64_fd_table_release(p, t->files);
				t->files = copy;
			}
			pthread_mutex_unlock(&p->fd_lock);
			flags &= ~(uint64_t)CLONE_FILES;
		}
		return flags ? c64_host_result(unshare((int)flags)) : 0;
	}
	case 118:
	case 119: {
		struct sched_param param;
		static_assert(sizeof(param) == 4);
		if (!c64_desktop_read(p, a[nr == 118 ? 1 : 2], &param, sizeof(param)))
			return -EFAULT;
		return c64_host_result(nr == 118 ? syscall(SYS_sched_setparam, (pid_t)a[0], &param)
										: syscall(SYS_sched_setscheduler, (pid_t)a[0], (int)a[1], &param));
	}
	case 120:
		return c64_host_result(syscall(SYS_sched_getscheduler, (pid_t)a[0]));
	case 121: {
		struct sched_param param = {0};
		if (syscall(SYS_sched_getparam, (pid_t)a[0], &param) < 0)
			return -errno;
		return c64_copyout(p, a[1], &param, sizeof(param));
	}
	case 122: {
		if (a[1] > 65536)
			return -EINVAL;
		size_t n = (size_t)a[1];
		alignas(8) uint8_t sbuf[256];
		void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
		if (!buf)
			return -ENOMEM;
		int64_t ret = n && !c64_desktop_read(p, a[2], buf, n)
							? -EFAULT
							: c64_host_result(syscall(SYS_sched_setaffinity, a[0], n, buf));
		if (buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	case 123:
	case 158: {
		if (a[nr == 123 ? 1 : 0] > 65536)
			return -EINVAL;
		size_t n = nr == 123 ? (size_t)a[1] : (size_t)a[0] * sizeof(gid_t);
		alignas(8) uint8_t sbuf[256];
		void *buf = n <= sizeof(sbuf) ? (void *)sbuf : malloc(n ? n : 1);
		if (!buf)
			return -ENOMEM;
		long rc = nr == 123 ? syscall(SYS_sched_getaffinity, a[0], n, buf) : getgroups((int)a[0], buf);
		int64_t ret = c64_host_result(rc);
		if (rc > 0 && n &&
			c64_copyout(p, a[nr == 123 ? 2 : 1], buf, (size_t)rc * (nr == 123 ? 1 : sizeof(gid_t))))
			ret = -EFAULT;
		if (buf != (void *)sbuf)
			free(buf);
		return ret;
	}
	case 124:
		return c64_host_result(sched_yield());
	case 125:
		return c64_host_result(sched_get_priority_max((int)a[0]));
	case 126:
		return c64_host_result(sched_get_priority_min((int)a[0]));
	case 127: {
		struct timespec ts = {0};
		if (sched_rr_get_interval((pid_t)a[0], &ts) < 0)
			return -errno;
		return c64_copyout(p, a[1], &ts, sizeof(ts));
	}
	case 140:
		return c64_host_result(syscall(SYS_setpriority, a[0], a[1], a[2]));
	case 141:
		return c64_host_result(syscall(SYS_getpriority, a[0], a[1]));
	case 167:
		switch (a[0]) {
		case PR_SET_NAME: {
			char name[16] = {0};
			for (unsigned i = 0; i < sizeof(name) - 1; ++i) {
				if (a[1] > UINT64_MAX - i || !c64_desktop_read(p, a[1] + i, name + i, 1))
					return -EFAULT;
				if (!name[i])
					break;
			}
			if (prctl(PR_SET_NAME, name, 0, 0, 0) < 0)
				return -errno;
			if (!c64_current_thread || c64_current_thread->tid == getpid()) {
				pthread_mutex_lock(&p->thread_lock);
				memcpy(p->name, name, sizeof(p->name));
				pthread_mutex_unlock(&p->thread_lock);
			}
			return 0;
		}
		case PR_GET_NAME: {
			char name[16] = {0};
			if (prctl(PR_GET_NAME, name, 0, 0, 0) < 0)
				return -errno;
			return c64_copyout(p, a[1], name, sizeof(name));
		}
		case PR_GET_PDEATHSIG:
		case PR_GET_CHILD_SUBREAPER: {
			int val = 0;
			if (prctl((int)a[0], &val, 0, 0, 0) < 0)
				return -errno;
			return c64_copyout(p, a[1], &val, sizeof(val));
		}
		case 51: { /* PR_SVE_GET_VL */
			bool inh = c64_current_thread && c64_current_thread->sve_vl_inherit;
			return (int64_t)(16u | (inh ? 0x20000u : 0u));
		}
		case 50: { /* PR_SVE_SET_VL */
			uint64_t vl = a[1] & 0xffffu;
			uint64_t flags = a[1] & ~UINT64_C(0xffff);
			if ((flags & ~UINT64_C(0x60000)) || vl < 16 || (vl & 15))
				return -EINVAL;
			bool inh = (flags & 0x20000u) != 0;
			bool onexec = (flags & 0x40000u) != 0;
			if (c64_current_thread) {
				c64_current_thread->sve_vl_onexec = onexec;
				c64_current_thread->sve_vl_inherit = inh;
			}
			return (int64_t)(16u | (inh ? 0x20000u : 0u));
		}
		case 0x41555856u: { /* PR_GET_AUXV */
			if (a[3] || a[4])
				return -EINVAL;
			size_t copy = p->auxv_size;
			if (a[2] < copy)
				copy = (size_t)a[2];
			if (copy && c64_copyout(p, a[1], p->auxv_data, copy))
				return -EFAULT;
			return (int64_t)p->auxv_size;
		}
		case 65: { /* PR_SET_MDWE (emulated per-process so host W^X JIT is never blocked) */
			if (a[2] || a[3] || a[4] || (a[1] & ~UINT64_C(3)))
				return -EINVAL;
			/* Linux rejects PR_MDWE_NO_INHERIT without PR_MDWE_REFUSE_EXEC_GAIN. */
			if ((a[1] & 2u) && !(a[1] & 1u))
				return -EINVAL;
			uint64_t cur = __atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE);
			if (cur & ~a[1])
				return -EPERM;
			__atomic_store_n(&p->mdwe_flags, cur | a[1], __ATOMIC_RELEASE);
			return 0;
		}
		case 66: /* PR_GET_MDWE */
			if (a[1] || a[2] || a[3] || a[4])
				return -EINVAL;
			return (int64_t)__atomic_load_n(&p->mdwe_flags, __ATOMIC_ACQUIRE);
		case 54: /* PR_PAC_RESET_KEYS */
		case 60: /* PR_PAC_SET_ENABLED_KEYS */
		case 61: /* PR_PAC_GET_ENABLED_KEYS */
			return 0;
		case 56: /* PR_GET_TAGGED_ADDR_CTRL */
			return 0;
		case 55: /* PR_SET_TAGGED_ADDR_CTRL */
			return a[1] == 0 ? 0 : -EINVAL;
		case 40: { /* PR_GET_TID_ADDRESS */
			uint64_t addr = c64_current_thread ? c64_current_thread->clear_child_tid : 0;
			return c64_copyout(p, a[1], &addr, sizeof(addr));
		}
		case PR_GET_SECCOMP:
			return 0;
		case 0x53564d41: { /* PR_SET_VMA (PR_SET_VMA_ANON_NAME = 0) */
			if (a[1] != 0 || (a[2] % C64_PAGE_SIZE))
				return -EINVAL;
			if (!a[3])
				return 0;
			if (a[3] > UINT64_MAX - (C64_PAGE_SIZE - 1))
				return -ENOMEM;
			uint64_t len = (a[3] + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
			if (a[2] >= p->vm->limit || len > p->vm->limit - a[2])
				return -ENOMEM;
			char name[81] = {0};
			bool has_name = false;
			if (a[4]) {
				has_name = true;
				for (size_t i = 0; i < 80u; ++i) {
					char ch = 0;
					if (!c64_desktop_read(p, a[4] + i, &ch, 1))
						return -EFAULT;
					if (!ch)
						break;
					if ((unsigned char)ch <= 0x1fu || (unsigned char)ch >= 0x7fu ||
						ch == '\\' || ch == '`' || ch == '$' || ch == '[' || ch == ']')
						return -EINVAL;
					name[i] = ch;
					if (i == 79u)
						return -EINVAL;
				}
			}
			c64_gate_exclusive(p);
			bool ok = c64_vma_set_name(p, a[2], a[2] + len, has_name ? name : nullptr);
			c64_gate_release(p);
			return ok ? 0 : -ENOMEM;
		}
		case PR_GET_TIMING:
		case PR_SET_TIMING:
		case PR_SET_DUMPABLE:
		case PR_SET_PDEATHSIG:
		case PR_GET_KEEPCAPS:
		case PR_SET_KEEPCAPS:
		case PR_CAPBSET_READ:
		case PR_CAPBSET_DROP:
		case PR_CAP_AMBIENT:
		case PR_GET_SECUREBITS:
		case PR_SET_SECUREBITS:
		case PR_GET_DUMPABLE:
		case PR_SET_TIMERSLACK:
		case PR_GET_TIMERSLACK:
		case PR_SET_CHILD_SUBREAPER:
		case PR_SET_PTRACER:
		case PR_SET_NO_NEW_PRIVS:
		case PR_GET_NO_NEW_PRIVS:
		case PR_SET_THP_DISABLE:
		case PR_GET_THP_DISABLE:
		case 31: /* PR_TASK_PERF_EVENTS_DISABLE */
		case 32: /* PR_TASK_PERF_EVENTS_ENABLE */
		case 33: /* PR_MCE_KILL */
		case 34: /* PR_MCE_KILL_GET */
		case 52: /* PR_GET_SPECULATION_CTRL */
		case 53: /* PR_SET_SPECULATION_CTRL */
		case 57: /* PR_SET_IO_FLUSHER */
		case 58: /* PR_GET_IO_FLUSHER */
		case 67: /* PR_SET_MEMORY_MERGE */
		case 68: /* PR_GET_MEMORY_MERGE */
			return c64_host_result(prctl((int)a[0], a[1], a[2], a[3], a[4]));
		default:
			*handled = false;
			return 0;
		}
	case 143:
		return c64_host_result(syscall(SYS_setregid, (gid_t)a[0], (gid_t)a[1]));
	case 144:
		return c64_host_result(syscall(SYS_setgid, (gid_t)a[0]));
	case 145:
		return c64_host_result(syscall(SYS_setreuid, (uid_t)a[0], (uid_t)a[1]));
	case 146:
		return c64_host_result(syscall(SYS_setuid, (uid_t)a[0]));
	case 147:
		return c64_host_result(syscall(SYS_setresuid, (uid_t)a[0], (uid_t)a[1], (uid_t)a[2]));
	case 149:
		return c64_host_result(syscall(SYS_setresgid, (gid_t)a[0], (gid_t)a[1], (gid_t)a[2]));
	case 151:
		return c64_host_result(syscall(SYS_setfsuid, (uid_t)a[0]));
	case 152:
		return c64_host_result(syscall(SYS_setfsgid, (gid_t)a[0]));
	case 159: {
		if (a[0] > 65536)
			return -EINVAL;
		size_t n = (size_t)a[0];
		gid_t sgids[64];
		gid_t *gids = n <= 64 ? sgids : malloc(n * sizeof(*gids));
		if (n && !gids)
			return -ENOMEM;
		int64_t ret = n && !c64_desktop_read(p, a[1], gids, n * sizeof(*gids))
							? -EFAULT
							: c64_host_result(syscall(SYS_setgroups, n, gids));
		if (gids != sgids)
			free(gids);
		return ret;
	}
	case 161:
	case 162: {
		if (a[1] > 256)
			return -EINVAL;
		char buf[256];
		if (a[1] && !c64_desktop_read(p, a[0], buf, (size_t)a[1]))
			return -EFAULT;
		return c64_host_result(nr == 161 ? sethostname(buf, (size_t)a[1])
										: setdomainname(buf, (size_t)a[1]));
	}
	case 148:
	case 150: {
		unsigned ids[3];
		if (syscall(nr == 148 ? SYS_getresuid : SYS_getresgid, ids, ids + 1, ids + 2) < 0)
			return -errno;
		for (unsigned i = 0; i < 3; ++i)
			if (c64_copyout(p, a[i], ids + i, 4))
				return -EFAULT;
		return 0;
	}
	case 153: { /* times */
		struct tms t = {0};
		static_assert(sizeof(t) == 32);
		clock_t rc = times(&t);
		if (rc == (clock_t)-1)
			return -errno;
		if (a[0] && c64_copyout(p, a[0], &t, sizeof(t)))
			return -EFAULT;
		return (int64_t)rc;
	}
	case 154:
		return c64_host_result(setpgid((pid_t)a[0], (pid_t)a[1]));
	case 155:
		return c64_host_result(getpgid((pid_t)a[0]));
	case 156:
		return c64_host_result(getsid((pid_t)a[0]));
	case 157:
		return c64_host_result(setsid());
	case 160: {
		struct utsname uts;
		static_assert(sizeof(uts) == 6 * 65);
		if (uname(&uts) < 0)
			return -errno;
		memset(uts.machine, 0, sizeof(uts.machine));
		memcpy(uts.machine, "aarch64", sizeof("aarch64"));
		return c64_copyout(p, a[0], &uts, sizeof(uts));
	}
	case 30: /* ioprio_set */
		return c64_host_result(syscall(SYS_ioprio_set, (int)a[0], (int)a[1], (int)a[2]));
	case 31: /* ioprio_get */
		return c64_host_result(syscall(SYS_ioprio_get, (int)a[0], (int)a[1]));
	case 163: /* getrlimit */
	case 164: /* setrlimit */
		if (!a[1])
			return -EFAULT;
		return virtual_prlimit(p, 0, (unsigned)a[0], nr == 164 ? a[1] : 0, nr == 163 ? a[1] : 0);
	case 274: /* sched_setattr */
	case 275: /* sched_getattr */ {
#if defined(SYS_sched_setattr) && defined(SYS_sched_getattr)
		uint32_t sz = nr == 275 ? (uint32_t)a[2] : 0;
		if (nr == 274) {
			if (!c64_desktop_read(p, a[1], &sz, sizeof(sz)))
				return -EFAULT;
			if (!sz)
				sz = 48u; /* SCHED_ATTR_SIZE_VER0 */
		}
		if (sz < 48 || sz > 256)
			return -EINVAL;
		alignas(8) uint8_t buf[256] = {0};
		if (nr == 274 && !c64_desktop_read(p, a[1], buf, sz))
			return -EFAULT;
		long rc = nr == 274 ? syscall(SYS_sched_setattr, (pid_t)a[0], buf, (unsigned)a[2])
							: syscall(SYS_sched_getattr, (pid_t)a[0], buf, sz, (unsigned)a[3]);
		if (rc < 0)
			return -errno;
		return nr == 275 ? c64_copyout(p, a[1], buf, sz) : 0;
#else
		return -ENOSYS;
#endif
	}
	case 165: { /* getrusage */
		struct rusage ru = {0};
		static_assert(sizeof(ru) == 144);
		if (getrusage((int)a[0], &ru) < 0)
			return -errno;
		return c64_copyout(p, a[1], &ru, sizeof(ru));
	}
	case 166:
		return umask((mode_t)a[0]);
	case 168: { /* getcpu */
		unsigned cpu = 0, node = 0;
		if (syscall(SYS_getcpu, a[0] ? &cpu : nullptr, a[1] ? &node : nullptr, nullptr) < 0)
			return -errno;
		if ((a[0] && c64_copyout(p, a[0], &cpu, sizeof(cpu))) ||
			(a[1] && c64_copyout(p, a[1], &node, sizeof(node))))
			return -EFAULT;
		return 0;
	}
	case 283: /* membarrier */
#ifdef SYS_membarrier
		return c64_host_result(syscall(SYS_membarrier, (int)a[0], (unsigned)a[1], (int)a[2]));
#else
		return -ENOSYS;
#endif
	case 81: /* sync */
		sync();
		return 0;
	case 172:
		return getpid();
	case 173:
		return getppid();
	case 174:
		return getuid();
	case 175:
		return geteuid();
	case 176:
		return getgid();
	case 177:
		return getegid();
	case 178:
		return syscall(SYS_gettid);
	case 179: {
		struct sysinfo info = {0};
		static_assert(sizeof(info) == 112 && offsetof(struct sysinfo, mem_unit) == 104);
		if (sysinfo(&info) < 0)
			return -errno;
		return c64_copyout(p, a[0], &info, sizeof(info));
	}
	case 261:
		return virtual_prlimit(p, (pid_t)a[0], (unsigned)a[1], a[2], a[3]);
	default:
		*handled = false;
		return 0;
	}
}


int64_t c64_desktop_sys_misc(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	c64_process *p = c->p;
	switch (nr) {
	case 434: /* pidfd_open */ {
#ifdef SYS_pidfd_open
		int pfd = (int)syscall(SYS_pidfd_open, (pid_t)a[0], (unsigned)a[1]);
		return c64_desktop_install(p, pfd, true, 0);
#else
		return -ENOSYS;
#endif
	}
	case 424: /* pidfd_send_signal */ {
#ifdef SYS_pidfd_send_signal
		int pfd = c64_desktop_fd(c, a[0]);
		if (pfd < 0)
			return -EBADF;
		siginfo_t info;
		if (a[2] && !c64_desktop_read(p, a[2], &info, sizeof(info)))
			return -EFAULT;
		if (!a[3] && a[1] && pidfd_is_self(pfd)) {
			if (syscall(SYS_pidfd_send_signal, pfd, 0, nullptr, 0) < 0)
				return -errno;
			bool sig_handled = true;
			uint64_t sa[6] = {(uint64_t)(int64_t)getpid(), a[1], a[2], 0, 0, 0};
			int64_t r = c64_desktop_signal(c, a[2] ? 138 : 129, sa, &sig_handled);
			if (sig_handled)
				return r;
		}
		return c64_host_result(
			syscall(SYS_pidfd_send_signal, pfd, (int)a[1], a[2] ? &info : nullptr, (unsigned)a[3]));
#else
		return -ENOSYS;
#endif
	}
	case 438: /* pidfd_getfd */ {
#ifdef SYS_pidfd_getfd
		int pfd = c64_desktop_fd(c, a[0]);
		if (pfd < 0)
			return -EBADF;
		int target = (int)a[1];
		if (pidfd_is_self(pfd)) {
			target = c64_desktop_fd(c, a[1]);
			if (target < 0)
				return -EBADF;
		}
		int nfd = (int)syscall(SYS_pidfd_getfd, pfd, target, (unsigned)a[2]);
		return c64_desktop_install(p, nfd, true, 0);
#else
		return -ENOSYS;
#endif
	}
	case 102: { /* getitimer */
		struct itimerval cur = {0};
		if (syscall(SYS_getitimer, (int)a[0], &cur) < 0)
			return -errno;
		return c64_copyout(p, a[1], &cur, sizeof(cur));
	}
	case 103: { /* setitimer */
		struct itimerval next = {0}, old = {0};
		if (a[1] && !c64_desktop_read(p, a[1], &next, sizeof(next)))
			return -EFAULT;
		if (syscall(SYS_setitimer, (int)a[0], a[1] ? &next : nullptr, a[2] ? &old : nullptr) < 0)
			return -errno;
		return a[2] ? c64_copyout(p, a[2], &old, sizeof(old)) : 0;
	}
	case 107: { /* timer_create */
		clockid_t clk;
		if (!c64_translate_clockid(c, (clockid_t)a[0], &clk))
			return -EINVAL;
		struct sigevent sev = {0};
		if (a[1]) {
			if (!c64_desktop_read(p, a[1], &sev, sizeof(sev)))
				return -EFAULT;
			if (sev.sigev_notify == SIGEV_THREAD)
				return -ENOSYS;
		}
		int tid = 0;
		long rc = syscall(SYS_timer_create, clk, a[1] ? &sev : nullptr, &tid);
		if (rc < 0)
			return -errno;
		if (c64_copyout(p, a[2], &tid, sizeof(tid))) {
			(void)syscall(SYS_timer_delete, tid);
			return -EFAULT;
		}
		return 0;
	}
	case 108: { /* timer_gettime */
		struct itimerspec cur = {0};
		if (syscall(SYS_timer_gettime, (int)a[0], &cur) < 0)
			return -errno;
		return c64_copyout(p, a[1], &cur, sizeof(cur));
	}
	case 109: /* timer_getoverrun */
		return c64_host_result(syscall(SYS_timer_getoverrun, (int)a[0]));
	case 110: { /* timer_settime */
		if (!a[2])
			return -EINVAL;
		struct itimerspec next = {0}, old = {0};
		if (!c64_desktop_read(p, a[2], &next, sizeof(next)))
			return -EFAULT;
		if (syscall(SYS_timer_settime, (int)a[0], (int)a[1], &next, a[3] ? &old : nullptr) < 0)
			return -errno;
		return a[3] ? c64_copyout(p, a[3], &old, sizeof(old)) : 0;
	}
	case 111: /* timer_delete */
		return c64_host_result(syscall(SYS_timer_delete, (int)a[0]));
	case 235: /* mbind */
	case 237: /* set_mempolicy */
	case 450: /* set_mempolicy_home_node */
		return 0;
	case 236: { /* get_mempolicy */
		int mode = 0;
		if (a[0] && c64_copyout(p, a[0], &mode, sizeof(mode)))
			return -EFAULT;
		if (a[1] && a[2]) {
			uint64_t mask = 1;
			size_t bytes = (size_t)((a[2] + 63u) / 64u) * 8u;
			if (bytes > 128)
				bytes = 128;
			uint8_t zero[128] = {0};
			memcpy(zero, &mask, sizeof(mask));
			if (c64_copyout(p, a[1], zero, bytes))
				return -EFAULT;
		}
		return 0;
	}
	case 277: { /* seccomp */
		unsigned op = (unsigned)a[0];
		if (op == 2) { /* SECCOMP_GET_ACTION_AVAIL */
			uint32_t act = 0;
			if (!c64_desktop_read(p, a[2], &act, sizeof(act)))
				return -EFAULT;
			return c64_host_result(syscall(SYS_seccomp, op, (unsigned)a[1], &act));
		}
		if (op == 3) { /* SECCOMP_GET_NOTIF_SIZES */
			uint16_t sizes[3] = {0};
			if (syscall(SYS_seccomp, op, (unsigned)a[1], sizes) < 0)
				return -errno;
			return c64_copyout(p, a[2], sizes, sizeof(sizes));
		}
		/* Guest BPF filters inspect AArch64 syscall numbers / AUDIT_ARCH_AARCH64;
			installing them on an RV64 host kernel would SIGSYS the runtime. */
		return -ENOSYS;
	}
	case 444: { /* landlock_create_ruleset */
#ifdef SYS_landlock_create_ruleset
		uint8_t attr[64] = {0};
		size_t sz = (size_t)a[1];
		if (a[0] && (sz == 0 || sz > sizeof(attr)))
			return -EINVAL;
		if (a[0] && !c64_desktop_read(p, a[0], attr, sz))
			return -EFAULT;
		long rc = syscall(SYS_landlock_create_ruleset, a[0] ? attr : nullptr, sz, (uint32_t)a[2]);
		if (rc < 0)
			return -errno;
		if (!a[0] && (a[2] & 1u)) /* LANDLOCK_CREATE_RULESET_VERSION */
			return (int64_t)rc;
		return c64_desktop_install(p, (int)rc, true, 0);
#else
		return -ENOSYS;
#endif
	}
	case 445: { /* landlock_add_rule */
#ifdef SYS_landlock_add_rule
		int rfd = c64_desktop_fd(c, a[0]);
		if (rfd < 0)
			return -EBADF;
		uint32_t rule_type = (uint32_t)a[1];
		if (rule_type == 1) { /* LANDLOCK_RULE_PATH_BENEATH */
			struct {
				uint64_t allowed_access;
				int32_t parent_fd;
			} __attribute__((packed)) attr = {0};
			if (!c64_desktop_read(p, a[2], &attr, sizeof(attr)))
				return -EFAULT;
			int host_pfd = c64_desktop_fd(c, (uint64_t)(unsigned)attr.parent_fd);
			if (host_pfd < 0)
				return -EBADF;
			attr.parent_fd = host_pfd;
			return c64_host_result(
				syscall(SYS_landlock_add_rule, rfd, rule_type, &attr, (uint32_t)a[3]));
		}
		if (rule_type == 2) { /* LANDLOCK_RULE_NET_PORT */
			struct {
				uint64_t allowed_access;
				uint64_t port;
			} attr = {0};
			if (!c64_desktop_read(p, a[2], &attr, sizeof(attr)))
				return -EFAULT;
			return c64_host_result(
				syscall(SYS_landlock_add_rule, rfd, rule_type, &attr, (uint32_t)a[3]));
		}
		return -EINVAL;
#else
		return -ENOSYS;
#endif
	}
	case 446: /* landlock_restrict_self */ {
#ifdef SYS_landlock_restrict_self
		int rfd = c64_desktop_fd(c, a[0]);
		if (rfd < 0)
			return -EBADF;
		return c64_host_result(syscall(SYS_landlock_restrict_self, rfd, (uint32_t)a[1]));
#else
		return -ENOSYS;
#endif
	}
	case 112: { /* clock_settime */
		clockid_t clk;
		if (!c64_translate_clockid(c, (clockid_t)a[0], &clk))
			return -EINVAL;
		struct timespec ts = {0};
		if (!c64_desktop_read(p, a[1], &ts, sizeof(ts)))
			return -EFAULT;
		return c64_host_result(syscall(SYS_clock_settime, clk, &ts));
	}
	case 116: { /* syslog(type, bufp, len) */
		int type = (int)a[0], len = (int)a[2];
		if ((type == 2 || type == 3 || type == 4) && a[1] && len > 0) {
			if (len > (int)C64_IO_LIMIT)
				len = (int)C64_IO_LIMIT;
			char *buf = malloc((size_t)len);
			if (!buf)
				return -ENOMEM;
			long rc = syscall(SYS_syslog, type, buf, len);
			int64_t out = c64_host_result(rc);
			if (out > 0 && c64_copyout(p, a[1], buf, (size_t)out))
				out = -EFAULT;
			free(buf);
			return out;
		}
		return c64_host_result(syscall(SYS_syslog, type, nullptr, len));
	}
	case 128: /* restart_syscall */
		return -EINTR;
	case 170: { /* settimeofday */
		struct timeval tv = {0};
		struct timezone tz = {0};
		if (a[0] && !c64_desktop_read(p, a[0], &tv, sizeof(tv)))
			return -EFAULT;
		if (a[1] && !c64_desktop_read(p, a[1], &tz, sizeof(tz)))
			return -EFAULT;
		return c64_host_result(
			syscall(SYS_settimeofday, a[0] ? &tv : nullptr, a[1] ? &tz : nullptr));
	}
	case 171: /* adjtimex */
	case 266: { /* clock_adjtime */
		clockid_t clk = 0;
		if (nr == 266 && !c64_translate_clockid(c, (clockid_t)a[0], &clk))
			return -EINVAL;
		struct timex tx = {0};
		uint64_t ptr = nr == 171 ? a[0] : a[1];
		if (!c64_desktop_read(p, ptr, &tx, sizeof(tx)))
			return -EFAULT;
		long rc = nr == 171 ? syscall(SYS_adjtimex, &tx)
							: syscall(SYS_clock_adjtime, clk, &tx);
		if (rc < 0)
			return -errno;
		return c64_copyout(p, ptr, &tx, sizeof(tx)) ? -EFAULT : (int64_t)rc;
	}
	case 217: { /* add_key(type, description, payload, plen, ringid) */
#ifdef SYS_add_key
		char type[C64_PATH_LIMIT], desc[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], type);
		if (err)
			return -err;
		err = c64_guest_path(p->vm, a[1], desc);
		if (err)
			return -err;
		size_t plen = (size_t)a[3];
		if (plen > 1024u * 1024u)
			return -EINVAL;
		void *pay = nullptr;
		if (a[2] && plen) {
			pay = malloc(plen);
			if (!pay)
				return -ENOMEM;
			if (!c64_desktop_read(p, a[2], pay, plen)) {
				free(pay);
				return -EFAULT;
			}
		}
		int64_t rc = c64_host_result(syscall(SYS_add_key, type, desc, pay, plen, (int32_t)a[4]));
		free(pay);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	case 218: { /* request_key(type, description, callout_info, dest_keyring) */
#ifdef SYS_request_key
		char type[C64_PATH_LIMIT], desc[C64_PATH_LIMIT], callout[C64_PATH_LIMIT];
		int err = c64_guest_path(p->vm, a[0], type);
		if (err)
			return -err;
		err = c64_guest_path(p->vm, a[1], desc);
		if (err)
			return -err;
		if (a[2]) {
			err = c64_guest_path(p->vm, a[2], callout);
			if (err)
				return -err;
		}
		return c64_host_result(
			syscall(SYS_request_key, type, desc, a[2] ? callout : nullptr, (int32_t)a[3]));
#else
		return -ENOSYS;
#endif
	}
	case 219: { /* keyctl(cmd, arg2, arg3, arg4, arg5) */
#ifdef SYS_keyctl
		int cmd = (int)a[0];
		switch (cmd) {
		case 0:  /* KEYCTL_GET_KEYRING_ID */
		case 3:  /* KEYCTL_REVOKE */
		case 4:  /* KEYCTL_CHOWN */
		case 5:  /* KEYCTL_SETPERM */
		case 7:  /* KEYCTL_CLEAR */
		case 8:  /* KEYCTL_LINK */
		case 9:  /* KEYCTL_UNLINK */
		case 13: /* KEYCTL_NEGATE */
		case 14: /* KEYCTL_SET_REQKEY_KEYRING */
		case 15: /* KEYCTL_SET_TIMEOUT */
		case 16: /* KEYCTL_ASSUME_AUTHORITY */
		case 18: /* KEYCTL_SESSION_TO_PARENT */
		case 19: /* KEYCTL_REJECT */
		case 21: /* KEYCTL_INVALIDATE */
		case 22: /* KEYCTL_GET_PERSISTENT */
			return c64_host_result(syscall(SYS_keyctl, cmd, a[1], a[2], a[3], a[4]));
		case 1: { /* KEYCTL_JOIN_SESSION_KEYRING */
			char name[C64_PATH_LIMIT];
			if (a[1]) {
				int err = c64_guest_path(p->vm, a[1], name);
				if (err)
					return -err;
			}
			return c64_host_result(syscall(SYS_keyctl, cmd, a[1] ? name : nullptr, 0, 0, 0));
		}
		case 2:  /* KEYCTL_UPDATE */
		case 12: /* KEYCTL_INSTANTIATE */ {
			size_t plen = (size_t)a[3];
			if (plen > 1024u * 1024u)
				return -EINVAL;
			void *pay = nullptr;
			if (a[2] && plen) {
				pay = malloc(plen);
				if (!pay)
					return -ENOMEM;
				if (!c64_desktop_read(p, a[2], pay, plen)) {
					free(pay);
					return -EFAULT;
				}
			}
			int64_t rc = c64_host_result(syscall(SYS_keyctl, cmd, a[1], pay, plen, a[4]));
			free(pay);
			return rc;
		}
		case 6:  /* KEYCTL_DESCRIBE */
		case 11: /* KEYCTL_READ */
		case 17: /* KEYCTL_GET_SECURITY */ {
			size_t buflen = a[2] ? (size_t)a[3] : 0;
			if (buflen > 1024u * 1024u)
				buflen = 1024u * 1024u;
			void *buf = buflen ? malloc(buflen) : nullptr;
			if (buflen && !buf)
				return -ENOMEM;
			int64_t rc = c64_host_result(syscall(SYS_keyctl, cmd, a[1], buf, buflen, 0));
			if (rc > 0 && buf) {
				size_t copy = (size_t)rc < buflen ? (size_t)rc : buflen;
				if (c64_copyout(p, a[2], buf, copy))
					rc = -EFAULT;
			}
			free(buf);
			return rc;
		}
		case 10: { /* KEYCTL_SEARCH */
			char type[C64_PATH_LIMIT], desc[C64_PATH_LIMIT];
			int err = c64_guest_path(p->vm, a[2], type);
			if (err)
				return -err;
			err = c64_guest_path(p->vm, a[3], desc);
			if (err)
				return -err;
			return c64_host_result(syscall(SYS_keyctl, cmd, a[1], type, desc, a[4]));
		}
		case 29: { /* KEYCTL_RESTRICT_KEYRING */
			char type[C64_PATH_LIMIT], restr[C64_PATH_LIMIT];
			if (a[2]) {
				int err = c64_guest_path(p->vm, a[2], type);
				if (err)
					return -err;
			}
			if (a[3]) {
				int err = c64_guest_path(p->vm, a[3], restr);
				if (err)
					return -err;
			}
			return c64_host_result(
				syscall(SYS_keyctl, cmd, a[1], a[2] ? type : nullptr, a[3] ? restr : nullptr, 0));
		}
		default:
			return -EOPNOTSUPP;
		}
#else
		return -ENOSYS;
#endif
	}
	case 241: { /* perf_event_open(attr, pid, cpu, group_fd, flags) */
#ifdef SYS_perf_event_open
		uint32_t hdr[2] = {0};
		if (!c64_desktop_read(p, a[0], hdr, sizeof(hdr)))
			return -EFAULT;
		uint32_t sz = hdr[1];
		if (sz < 64 || sz > 512)
			return -EINVAL;
		alignas(8) uint8_t attr[512] = {0};
		if (!c64_desktop_read(p, a[0], attr, sz))
			return -EFAULT;
		int gfd = (int)a[3] == -1 ? -1 : c64_desktop_fd(c, a[3]);
		if ((int)a[3] != -1 && gfd < 0)
			return -EBADF;
		unsigned long flags = a[4];
		int host_fd = (int)syscall(SYS_perf_event_open, attr, (pid_t)a[1], (int)a[2], gfd,
									flags | 8ul /* PERF_FLAG_FD_CLOEXEC */);
		return c64_desktop_install(p, host_fd, (flags & 8ul) != 0, 0);
#else
		return -ENOSYS;
#endif
	}
	case 459: { /* lsm_get_self_attr(attr, ctx, size, flags) */
#ifdef SYS_lsm_get_self_attr
		uint32_t sz = 0;
		if (!c64_desktop_read(p, a[2], &sz, sizeof(sz)))
			return -EFAULT;
		if (sz > 1024u * 1024u)
			sz = 1024u * 1024u;
		void *buf = (a[1] && sz) ? malloc(sz) : nullptr;
		if (a[1] && sz && !buf)
			return -ENOMEM;
		long rc =
			syscall(SYS_lsm_get_self_attr, (unsigned)a[0], a[1] ? buf : nullptr, &sz, (uint32_t)a[3]);
		int serr = rc < 0 ? errno : 0;
		int64_t out = rc < 0 ? -serr : (int64_t)rc;
		if (rc >= 0 || serr == E2BIG) {
			if (c64_copyout(p, a[2], &sz, sizeof(sz)))
				out = -EFAULT;
		}
		if (out >= 0 && buf && sz && c64_copyout(p, a[1], buf, sz))
			out = -EFAULT;
		free(buf);
		return out;
#else
		return -ENOSYS;
#endif
	}
	case 460: { /* lsm_set_self_attr(attr, ctx, size, flags) */
#ifdef SYS_lsm_set_self_attr
		uint32_t sz = (uint32_t)a[2];
		if (sz > 1024u * 1024u)
			return -EINVAL;
		void *buf = sz ? malloc(sz) : nullptr;
		if (sz && !buf)
			return -ENOMEM;
		if (sz && !c64_desktop_read(p, a[1], buf, sz)) {
			free(buf);
			return -EFAULT;
		}
		int64_t rc = c64_host_result(
			syscall(SYS_lsm_set_self_attr, (unsigned)a[0], buf, sz, (uint32_t)a[3]));
		free(buf);
		return rc;
#else
		return -ENOSYS;
#endif
	}
	case 461: { /* lsm_list_modules(ids, size, flags) */
#ifdef SYS_lsm_list_modules
		uint32_t sz = 0;
		if (!c64_desktop_read(p, a[1], &sz, sizeof(sz)))
			return -EFAULT;
		if (sz > 65536u)
			sz = 65536u;
		void *buf = (a[0] && sz) ? malloc(sz) : nullptr;
		if (a[0] && sz && !buf)
			return -ENOMEM;
		long rc = syscall(SYS_lsm_list_modules, a[0] ? buf : nullptr, &sz, (uint32_t)a[2]);
		int serr = rc < 0 ? errno : 0;
		int64_t out = rc < 0 ? -serr : (int64_t)rc;
		if (rc >= 0 || serr == E2BIG) {
			if (c64_copyout(p, a[1], &sz, sizeof(sz)))
				out = -EFAULT;
		}
		if (out >= 0 && buf && sz && c64_copyout(p, a[0], buf, sz))
			out = -EFAULT;
		free(buf);
		return out;
#else
		return -ENOSYS;
#endif
	}
	default:
		return identity(c, nr, a, handled);
	}
}
#endif
