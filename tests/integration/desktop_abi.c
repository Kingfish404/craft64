#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_REMOVE
#define MADV_REMOVE 9
#endif
#ifndef MADV_DONTFORK
#define MADV_DONTFORK 10
#endif
#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif
#ifndef PR_SET_MDWE
#define PR_SET_MDWE 65
#endif
#ifndef PR_GET_MDWE
#define PR_GET_MDWE 66
#endif
#ifndef PR_MDWE_REFUSE_EXEC_GAIN
#define PR_MDWE_REFUSE_EXEC_GAIN 1
#endif
#ifndef PR_MDWE_NO_INHERIT
#define PR_MDWE_NO_INHERIT 2
#endif
#ifndef PR_GET_AUXV
#define PR_GET_AUXV 0x41555856
#endif
#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#endif
#ifndef PR_SET_VMA_ANON_NAME
#define PR_SET_VMA_ANON_NAME 0
#endif
#ifndef PR_SVE_SET_VL
#define PR_SVE_SET_VL 50
#endif
#ifndef PR_SVE_GET_VL
#define PR_SVE_GET_VL 51
#endif
#ifndef PR_SVE_VL_INHERIT
#define PR_SVE_VL_INHERIT 0x20000
#endif
#ifndef PR_PAC_RESET_KEYS
#define PR_PAC_RESET_KEYS 54
#endif
#ifndef PR_PAC_SET_ENABLED_KEYS
#define PR_PAC_SET_ENABLED_KEYS 60
#endif
#ifndef PR_PAC_GET_ENABLED_KEYS
#define PR_PAC_GET_ENABLED_KEYS 61
#endif
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD 76
#endif
#ifndef SCM_PIDFD
#define SCM_PIDFD 77
#endif

extern char **environ;

static void *noop_thread(void *arg) {
	atomic_int *stop = arg;
	while (!atomic_load(stop))
		sched_yield();
	return NULL;
}

static void test_threaded_sparse_sig_syscalls(void) {
	/* A1.1: sigaltstack/rt_sigaction writing into untouched 64 MiB sparse mapping while threaded. */
	atomic_int stop = 0;
	pthread_t th;
	assert(pthread_create(&th, NULL, noop_thread, &stop) == 0);
	size_t big = 64u * 1024u * 1024u;
	char *sp = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(sp != MAP_FAILED);
	stack_t *old_ss = (stack_t *)(sp + 32u * 1024u * 1024u);
	assert(sigaltstack(NULL, old_ss) == 0);
	struct sigaction *old_sa = (struct sigaction *)(sp + 40u * 1024u * 1024u);
	assert(sigaction(SIGUSR1, NULL, old_sa) == 0);
	assert(munmap(sp, big) == 0);
	atomic_store(&stop, 1);
	assert(pthread_join(th, NULL) == 0);
}

static sigjmp_buf bus_jmp;
static volatile int bus_sig;
static volatile int bus_code;
static volatile uintptr_t bus_addr;

static void bus_handler(int sig, siginfo_t *info, void *uc) {
	(void)uc;
	bus_sig = sig;
	bus_code = info ? info->si_code : 0;
	bus_addr = info ? (uintptr_t)info->si_addr : 0;
	siglongjmp(bus_jmp, 1);
}

static bool expect_sigbus_read(volatile uint8_t *ptr) {
	bus_sig = 0;
	bus_code = 0;
	bus_addr = 0;
	if (sigsetjmp(bus_jmp, 1) == 0) {
		volatile uint8_t v = *ptr;
		(void)v;
		return false;
	}
	return bus_sig == SIGBUS && bus_code == BUS_ADRERR &&
		(bus_addr & ~(uintptr_t)4095u) == ((uintptr_t)ptr & ~(uintptr_t)4095u);
}

static void test_sigbus_past_eof(void) {
	/* B1.1: Past-EOF SIGBUS on small, sparse, empty, and truncated MAP_SHARED files. */
	struct sigaction sa = {0}, old = {0};
	sa.sa_sigaction = bus_handler;
	sa.sa_flags = SA_SIGINFO;
	assert(sigemptyset(&sa.sa_mask) == 0);
	assert(sigaction(SIGBUS, &sa, &old) == 0);

	int mfd = memfd_create("c64-bus", MFD_CLOEXEC);
	assert(mfd >= 0);
	assert(ftruncate(mfd, 4096) == 0);
	assert(pwrite(mfd, "ABCD", 4, 0) == 4);

	/* Small 8 KiB mapping of 4 KiB file: page 0 OK, page 1 SIGBUS. */
	uint8_t *small = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	assert(small != MAP_FAILED);
	assert(small[0] == 'A');
	assert(expect_sigbus_read(small + 4096));

	/* Syscall write() from past-EOF returns EFAULT without crashing runtime. */
	int pfd[2];
	assert(pipe(pfd) == 0);
	errno = 0;
	ssize_t wr = write(pfd[1], small + 4096, 16);
	assert(wr == -1 && errno == EFAULT);
	close(pfd[0]);
	close(pfd[1]);

	/* Regrow to 8 KiB -> page 1 succeeds; shrink back to 4 KiB -> SIGBUS again. */
	assert(ftruncate(mfd, 8192) == 0);
	small[4096] = 'Z';
	assert(small[4096] == 'Z');
	assert(ftruncate(mfd, 4096) == 0);
	assert(expect_sigbus_read(small + 4096));
	assert(munmap(small, 8192) == 0);

	/* Sparse 64 MiB mapping of 4 KiB file: offset 4096 and 32 MiB trigger SIGBUS. */
	size_t big = 64u * 1024u * 1024u;
	uint8_t *sparse = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	assert(sparse != MAP_FAILED);
	assert(sparse[0] == 'A');
	assert(expect_sigbus_read(sparse + 4096));
	assert(expect_sigbus_read(sparse + 32u * 1024u * 1024u));
	assert(munmap(sparse, big) == 0);
	close(mfd);

	/* Empty 0-byte file: offset 0 triggers SIGBUS. */
	int efd = memfd_create("c64-bus-empty", MFD_CLOEXEC);
	assert(efd >= 0);
	uint8_t *empty = mmap(NULL, 4096, PROT_READ, MAP_SHARED, efd, 0);
	assert(empty != MAP_FAILED);
	assert(expect_sigbus_read(empty));
	assert(munmap(empty, 4096) == 0);
	close(efd);

	assert(sigaction(SIGBUS, &old, NULL) == 0);
}

struct cow_thr_arg {
	volatile unsigned char *priv;
	volatile unsigned char *shared;
	int ready;
};

static void *cow_worker_fn(void *arg) {
	struct cow_thr_arg *a = (struct cow_thr_arg *)arg;
	assert(a->priv[0] == 33);
	assert(a->priv[4096] == 55);
	a->priv[4096] = 77;
	__atomic_store_n(&a->ready, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void check_private_file_cow_at(void *hint) {
	const size_t page = 4096;
	const size_t bytes = page * 3;
	int fd = memfd_create("c64-cow-eof", MFD_CLOEXEC);
	assert(fd >= 0 && ftruncate(fd, (off_t)(page + 1)) == 0);
	volatile unsigned char *shared = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert(shared != MAP_FAILED);
	shared[0] = 11;
	shared[page] = 12;

	void *base;
	if (!hint) {
		void *res = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(res != MAP_FAILED);
		base = mmap(res, bytes, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
		assert(base == res);
	} else {
		base = mmap(hint, bytes, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0);
		assert(base == hint);
	}

	/* Past-EOF page raises SIGBUS/BUS_ADRERR on RO private file mapping. */
	assert(expect_sigbus_read((uint8_t *)base + page * 2));

	/* Replace with RW MAP_PRIVATE (Wine load_pe_section pattern) then drop to RO. */
	volatile unsigned char *p = mmap(base, bytes, PROT_READ | PROT_WRITE,
									MAP_FIXED | MAP_PRIVATE, fd, 0);
	assert((void *)p == base);
	assert(mprotect(base, bytes, PROT_READ) == 0);

	/* Clean private pages still track live backing writes; partial tail reads 0; past-EOF SIGBUS. */
	shared[0] = 22;
	assert(p[0] == 22);
	assert(p[page + 10] == 0);
	assert(expect_sigbus_read((uint8_t *)base + page * 2));

	/* Upgrade to RW, dirty page 0 only; page 0 stays private while neighbor page 1 tracks file. */
	assert(mprotect(base, bytes, PROT_READ | PROT_WRITE) == 0);
	p[0] = 33;
	shared[0] = 44;
	shared[page] = 55;
	assert(mprotect(base, bytes, PROT_READ) == 0);
	assert(p[0] == 33 && p[page] == 55);

	/* Evacuate through PROT_NONE and back to RW; dirty + clean semantics must survive intact. */
	assert(mprotect(base, bytes, PROT_NONE) == 0);
	assert(mprotect(base, bytes, PROT_READ | PROT_WRITE) == 0);
	assert(p[0] == 33 && p[page] == 55);

	/* Multithreaded visibility on the single-authority COW VMA. */
	struct cow_thr_arg targ = {.priv = p, .shared = shared, .ready = 0};
	pthread_t th;
	assert(pthread_create(&th, NULL, cow_worker_fn, &targ) == 0);
	assert(pthread_join(th, NULL) == 0);
	assert(__atomic_load_n(&targ.ready, __ATOMIC_ACQUIRE) == 1);
	assert(p[0] == 33 && p[page] == 77 && shared[page] == 55);

	/* fork() inherits dirty page 0 without leaking child writes back to parent or file. */
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		if (p[0] != 33 || p[page] != 77)
			_exit(1);
		p[0] = 88;
		_exit(p[0] == 88 && shared[0] == 44 ? 0 : 2);
	}
	int st = 0;
	assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(p[0] == 33 && shared[0] == 44);

	/* MADV_DONTNEED discards COW page 0, reloading backing (44) and restoring clean tracking. */
	assert(madvise(base, page, MADV_DONTNEED) == 0);
	assert(p[0] == 44);
	shared[0] = 66;
	assert(p[0] == 66);

	/* Empty 0-byte private file: offset 0 raises SIGBUS/BUS_ADRERR. */
	int efd = memfd_create("c64-cow-empty", MFD_CLOEXEC);
	assert(efd >= 0);
	uint8_t *ep = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, efd, 0);
	assert(ep != MAP_FAILED);
	assert(expect_sigbus_read(ep));
	assert(munmap(ep, page) == 0);
	close(efd);

	assert(munmap(base, bytes) == 0);
	assert(munmap((void *)shared, bytes) == 0);
	close(fd);
}

static void test_private_file_cow_eof(void) {
	struct sigaction sa = {0}, old = {0};
	sa.sa_sigaction = bus_handler;
	sa.sa_flags = SA_SIGINFO;
	assert(sigaction(SIGBUS, &sa, &old) == 0);
	check_private_file_cow_at(NULL);
	check_private_file_cow_at((void *)(uintptr_t)0x3000000000ULL);
	assert(sigaction(SIGBUS, &old, NULL) == 0);
}

static void test_vma_madvise_mremap_mseal(void) {
	/* Private-file COW + MADV_DONTNEED reload + MADV_WIPEONFORK EINVAL + MADV_DONTFORK. */
	int f = memfd_create("c64-priv", MFD_CLOEXEC);
	assert(f >= 0);
	char init[4096];
	memset(init, 'K', sizeof(init));
	assert(pwrite(f, init, sizeof(init), 0) == (ssize_t)sizeof(init));
	char *pm = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
	assert(pm != MAP_FAILED);
	assert(pm[0] == 'K');
	pm[0] = 'X';
	assert(pm[0] == 'X');
	assert(madvise(pm, 4096, MADV_DONTNEED) == 0);
	assert(pm[0] == 'K'); /* Reloaded from backing file, not zeroed. */
	errno = 0;
	assert(madvise(pm, 4096, MADV_WIPEONFORK) == -1 && errno == EINVAL);
	assert(madvise(pm, 4096, MADV_DONTFORK) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		unsigned char vec = 0;
		errno = 0;
		int rc = mincore(pm, 4096, &vec);
		_exit((rc == -1 && errno == ENOMEM) ? 0 : 1);
	}
	int st = 0;
	assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(munmap(pm, 4096) == 0);
	close(f);

	/* MADV_REMOVE punches holes in backing memfd (both small and sparse). */
	int sf = memfd_create("c64-rem", MFD_CLOEXEC);
	assert(sf >= 0);
	assert(ftruncate(sf, 8192) == 0);
	assert(pwrite(sf, init, 4096, 0) == 4096);
	assert(pwrite(sf, init, 4096, 4096) == 4096);
	char *sm = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, sf, 0);
	assert(sm != MAP_FAILED);
	assert(sm[0] == 'K');
	assert(madvise(sm, 4096, MADV_REMOVE) == 0);
	char check[4] = {1, 1, 1, 1};
	assert(pread(sf, check, 4, 0) == 4);
	assert(check[0] == 0 && check[1] == 0 && check[2] == 0 && check[3] == 0);
	assert(pread(sf, check, 4, 4096) == 4 && check[0] == 'K');

	/* mremap(old_size == 0) creates a shared alias of MAP_SHARED mapping. */
	char *alias = mremap(sm, 0, 8192, MREMAP_MAYMOVE);
	assert(alias != MAP_FAILED && alias != sm);
	alias[4096] = 'Q';
	assert(sm[4096] == 'Q');
	assert(munmap(alias, 8192) == 0);
	assert(munmap(sm, 8192) == 0);
	close(sf);

	/* mseal(462) blocks munmap/mprotect/madvise(DONTNEED) with EPERM. */
	char *sealed = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(sealed != MAP_FAILED);
	sealed[0] = 'S';
	assert(syscall(462, sealed, (size_t)4096, 0ul) == 0);
	errno = 0;
	assert(munmap(sealed, 4096) == -1 && errno == EPERM);
	errno = 0;
	assert(mprotect(sealed, 4096, PROT_READ) == -1 && errno == EPERM);
	errno = 0;
	assert(madvise(sealed, 4096, MADV_DONTNEED) == -1 && errno == EPERM);
	assert(sealed[0] == 'S');
}

static void noop_sig(int sig) {
	(void)sig;
}

static void *sve_vl_worker(void *arg) {
	(void)arg;
	long vl = prctl(PR_SVE_GET_VL, 0, 0, 0, 0);
	return (void *)(intptr_t)vl;
}

static void test_mdwe_rlimits_rseq_sve(void) {
	/* MDWE: PR_MDWE_NO_INHERIT alone fails EINVAL; first signal() works under MDWE; fork drops. */
	pid_t child = fork();
	assert(child >= 0);
	if (child == 0) {
		errno = 0;
		assert(prctl(PR_SET_MDWE, PR_MDWE_NO_INHERIT, 0, 0, 0) == -1 && errno == EINVAL);
		assert(prctl(PR_SET_MDWE, PR_MDWE_REFUSE_EXEC_GAIN | PR_MDWE_NO_INHERIT, 0, 0, 0) == 0);
		assert(prctl(PR_GET_MDWE, 0, 0, 0, 0) == (PR_MDWE_REFUSE_EXEC_GAIN | PR_MDWE_NO_INHERIT));
		struct sigaction sa = {0};
		sa.sa_handler = noop_sig;
		assert(sigaction(SIGUSR1, &sa, NULL) == 0);
		errno = 0;
		void *rwx = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(rwx == MAP_FAILED && errno == EACCES);
		pid_t gc = fork();
		assert(gc >= 0);
		if (gc == 0) {
			long m = prctl(PR_GET_MDWE, 0, 0, 0, 0);
			_exit(m == 0 ? 0 : 2);
		}
		int gst = 0;
		assert(waitpid(gc, &gst, 0) == gc && WIFEXITED(gst) && WEXITSTATUS(gst) == 0);
		_exit(0);
	}
	int st = 0;
	assert(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* RLIMIT_NOFILE enforcement + getrlimit(NULL) EFAULT + RLIMIT_AS enforcement. */
	errno = 0;
	assert(syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, NULL, NULL) == 0);
	errno = 0;
	assert(syscall(163 /* getrlimit */, RLIMIT_NOFILE, 0ul) == -1 && errno == EFAULT);
	child = fork();
	assert(child >= 0);
	if (child == 0) {
		struct rlimit rl = {0};
		assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
		if (rl.rlim_cur >= 1200) {
			int many[1100];
			for (int i = 0; i < 1100; ++i) {
				many[i] = dup(0);
				assert(many[i] >= 0);
			}
			struct pollfd pfds[80];
			for (int i = 0; i < 80; ++i)
				pfds[i] = (struct pollfd){.fd = many[i], .events = POLLOUT};
			assert(poll(pfds, 80, 0) >= 0);
			for (int i = 0; i < 1100; ++i)
				close(many[i]);
		}
		int probe = dup(0);
		assert(probe >= 3);
		close(probe);
		struct rlimit low = {.rlim_cur = (rlim_t)(probe + 1), .rlim_max = rl.rlim_max};
		assert(setrlimit(RLIMIT_NOFILE, &low) == 0);
		int d1 = dup(0);
		assert(d1 >= 0 && d1 == probe);
		errno = 0;
		int d2 = dup(0);
		assert(d2 == -1 && errno == EMFILE);
		close(d1);

		struct rlimit as_rl = {0};
		assert(getrlimit(RLIMIT_AS, &as_rl) == 0);
		struct rlimit small_as = {.rlim_cur = 64u * 1024u * 1024u, .rlim_max = as_rl.rlim_max};
		assert(setrlimit(RLIMIT_AS, &small_as) == 0);
		errno = 0;
		void *huge = mmap(NULL, 512u * 1024u * 1024u, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(huge == MAP_FAILED && errno == ENOMEM);
		_exit(0);
	}
	assert(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* rseq fork inheritance & unregister restoring cpu_id = -1. */
	struct {
		uint32_t cpu_id_start;
		uint32_t cpu_id;
		uint64_t rseq_cs;
		uint32_t flags;
		uint32_t pad[3];
	} __attribute__((aligned(32))) rseq_buf = {0};
	rseq_buf.cpu_id = (uint32_t)-1;
	long rrc = syscall(293, &rseq_buf, 32u, 0u, 0x53053053u);
	if (rrc == 0) {
		assert((int32_t)rseq_buf.cpu_id >= 0);
		pid_t rchild = fork();
		assert(rchild >= 0);
		if (rchild == 0) {
			errno = 0;
			long dup_rc = syscall(293, &rseq_buf, 32u, 0u, 0x53053053u);
			assert(dup_rc == -1 && errno == EBUSY);
			assert(syscall(293, &rseq_buf, 32u, 1u, 0x53053053u) == 0);
			assert((int32_t)rseq_buf.cpu_id == -1);
			_exit(0);
		}
		assert(waitpid(rchild, &st, 0) == rchild && WIFEXITED(st) && WEXITSTATUS(st) == 0);
		assert(syscall(293, &rseq_buf, 32u, 1u, 0x53053053u) == 0);
		assert((int32_t)rseq_buf.cpu_id == -1);
	}

	/* Per-thread PR_SVE_GET_VL / PR_SVE_SET_VL isolation. */
	long base_vl = prctl(PR_SVE_GET_VL, 0, 0, 0, 0);
	if (base_vl > 0) {
		long new_vl = prctl(PR_SVE_SET_VL, 16 | PR_SVE_VL_INHERIT, 0, 0, 0);
		assert(new_vl == (16 | PR_SVE_VL_INHERIT));
		pthread_t th;
		void *wret = NULL;
		assert(pthread_create(&th, NULL, sve_vl_worker, NULL) == 0);
		assert(pthread_join(th, &wret) == 0);
		assert((long)(intptr_t)wret == (16 | PR_SVE_VL_INHERIT));
		assert(prctl(PR_SVE_SET_VL, 16, 0, 0, 0) == 16);
	}
}

static volatile sig_atomic_t rt_order[4];
static volatile sig_atomic_t rt_count;

static void rt_handler(int sig, siginfo_t *info, void *uc) {
	(void)sig;
	(void)uc;
	if (rt_count < 4)
		rt_order[rt_count++] = info ? info->si_value.sival_int : -1;
}

static atomic_int restart_sig_hits;
static void restart_handler(int sig) {
	(void)sig;
	atomic_fetch_add(&restart_sig_hits, 1);
}

typedef struct {
	pid_t tid;
	uint32_t *futex_word;
	int wake_after;
} kicker_arg;

static void *signal_kicker(void *arg) {
	kicker_arg *k = arg;
	struct timespec ts = {.tv_sec = 0, .tv_nsec = 25000000};
	nanosleep(&ts, NULL);
	assert(syscall(SYS_tgkill, getpid(), k->tid, SIGUSR1) == 0);
	if (k->wake_after && k->futex_word) {
		nanosleep(&ts, NULL);
		__atomic_store_n(k->futex_word, 1, __ATOMIC_RELEASE);
		(void)syscall(SYS_futex, k->futex_word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0);
	}
	return NULL;
}

static void test_signals_signalfd_rt_restart(void) {
	sigset_t saved;
	assert(sigprocmask(SIG_SETMASK, NULL, &saved) == 0);

	/* A3.1: Blocked kill(getpid(), SIGUSR1) with handler is readable from signalfd4 + epoll. */
	struct sigaction sa = {0}, old_u1 = {0}, old_u2 = {0};
	sa.sa_handler = noop_sig;
	assert(sigaction(SIGUSR1, &sa, &old_u1) == 0);
	sa.sa_handler = SIG_IGN;
	assert(sigaction(SIGUSR2, &sa, &old_u2) == 0);

	sigset_t blk;
	assert(sigemptyset(&blk) == 0);
	assert(sigaddset(&blk, SIGUSR1) == 0);
	assert(sigaddset(&blk, SIGUSR2) == 0);
	assert(sigprocmask(SIG_BLOCK, &blk, NULL) == 0);

	int sfd = signalfd(-1, &blk, SFD_NONBLOCK | SFD_CLOEXEC);
	assert(sfd >= 0);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	assert(ep >= 0);
	struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 77};
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev) == 0);

	assert(kill(getpid(), SIGUSR1) == 0);
	sigset_t pend;
	assert(sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1));
	struct epoll_event out = {0};
	assert(epoll_wait(ep, &out, 1, 1000) == 1 && out.data.u64 == 77);
	struct signalfd_siginfo ssi = {0};
	assert(read(sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi));
	assert(ssi.ssi_signo == SIGUSR1);

	/* Blocked SIG_IGN signal also reaches signalfd4. */
	assert(kill(getpid(), SIGUSR2) == 0);
	memset(&ssi, 0, sizeof(ssi));
	assert(read(sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi));
	assert(ssi.ssi_signo == SIGUSR2);
	close(ep);
	close(sfd);

	/* B5.1: 3 queued RT signals delivered in FIFO order with exact payloads. */
	int rtsig = SIGRTMIN + 2;
	struct sigaction rsa = {0}, old_rt = {0};
	rsa.sa_sigaction = rt_handler;
	rsa.sa_flags = SA_SIGINFO;
	assert(sigaction(rtsig, &rsa, &old_rt) == 0);
	sigset_t rtblk;
	assert(sigemptyset(&rtblk) == 0 && sigaddset(&rtblk, rtsig) == 0);
	assert(sigprocmask(SIG_BLOCK, &rtblk, NULL) == 0);
	rt_count = 0;
	for (int i = 1; i <= 3; ++i) {
		union sigval sv = {.sival_int = i};
		assert(sigqueue(getpid(), rtsig, sv) == 0);
	}
	assert(sigprocmask(SIG_UNBLOCK, &rtblk, NULL) == 0);
	assert(rt_count == 3);
	assert(rt_order[0] == 1 && rt_order[1] == 2 && rt_order[2] == 3);
	assert(sigaction(rtsig, &old_rt, NULL) == 0);

	/* A3.2: SA_RESTART accuracy (SO_RCVTIMEO EINTR, untimed futex restarts, timed futex EINTR). */
	assert(sigprocmask(SIG_SETMASK, &saved, NULL) == 0);
	struct sigaction ra = {0};
	ra.sa_handler = restart_handler;
	ra.sa_flags = SA_RESTART;
	assert(sigaction(SIGUSR1, &ra, NULL) == 0);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	struct timeval rto = {.tv_sec = 2, .tv_usec = 0};
	assert(setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto)) == 0);
	kicker_arg ka = {.tid = (pid_t)syscall(SYS_gettid), .futex_word = NULL, .wake_after = 0};
	pthread_t kth;
	atomic_store(&restart_sig_hits, 0);
	assert(pthread_create(&kth, NULL, signal_kicker, &ka) == 0);
	char b = 0;
	errno = 0;
	ssize_t n = recv(sv[0], &b, 1, 0);
	assert(pthread_join(kth, NULL) == 0);
	assert(n == -1 && errno == EINTR && atomic_load(&restart_sig_hits) >= 1);
	close(sv[0]);
	close(sv[1]);

	/* Untimed FUTEX_WAIT restarts on SA_RESTART until woken. */
	uint32_t fword = 0;
	ka = (kicker_arg){.tid = (pid_t)syscall(SYS_gettid), .futex_word = &fword, .wake_after = 1};
	atomic_store(&restart_sig_hits, 0);
	assert(pthread_create(&kth, NULL, signal_kicker, &ka) == 0);
	long frc = syscall(SYS_futex, &fword, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
	assert(pthread_join(kth, NULL) == 0);
	assert(frc == 0 && __atomic_load_n(&fword, __ATOMIC_ACQUIRE) == 1 &&
		atomic_load(&restart_sig_hits) >= 1);

	/* Timed FUTEX_WAIT returns EINTR even under SA_RESTART. */
	fword = 0;
	ka = (kicker_arg){.tid = (pid_t)syscall(SYS_gettid), .futex_word = NULL, .wake_after = 0};
	atomic_store(&restart_sig_hits, 0);
	assert(pthread_create(&kth, NULL, signal_kicker, &ka) == 0);
	struct timespec fto = {.tv_sec = 2, .tv_nsec = 0};
	errno = 0;
	frc = syscall(SYS_futex, &fword, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, &fto, NULL, 0);
	assert(pthread_join(kth, NULL) == 0);
	assert(frc == -1 && errno == EINTR && atomic_load(&restart_sig_hits) >= 1);

	assert(sigaction(SIGUSR2, &old_u2, NULL) == 0);
	assert(sigaction(SIGUSR1, &old_u1, NULL) == 0);
	assert(sigprocmask(SIG_SETMASK, &saved, NULL) == 0);
}

static void test_posix_spawn(const char *self) {
	/* A3.5: posix_spawn reports ENOENT on failed exec via CLONE_VM | CLONE_VFORK. */
	pid_t pid = 0;
	char *bad_argv[] = {"/nonexistent-craft64-binary-path", NULL};
	int rc = posix_spawn(&pid, "/nonexistent-craft64-binary-path", NULL, NULL, bad_argv, environ);
	assert(rc == ENOENT);

	char *ok_argv[] = {"custom-argv0-name", "spawn-child", NULL};
	rc = posix_spawn(&pid, self, NULL, NULL, ok_argv, environ);
	assert(rc == 0 && pid > 0);
	int st = 0;
	assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
}

static void test_ipc_procfs_auxv_xattr_pidfd(const char *self) {
	/* A4.2: recvmmsg zero timeout consumes queued packet. */
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	assert(send(sv[1], "PING", 4, 0) == 4);
	char rbuf[16] = {0};
	struct iovec riov = {.iov_base = rbuf, .iov_len = sizeof(rbuf)};
	struct mmsghdr rmsg = {0};
	rmsg.msg_hdr.msg_iov = &riov;
	rmsg.msg_hdr.msg_iovlen = 1;
	struct timespec zero = {0, 0};
	int rn = recvmmsg(sv[0], &rmsg, 1, 0, &zero);
	assert(rn == 1 && rmsg.msg_len == 4 && memcmp(rbuf, "PING", 4) == 0);
	close(sv[0]);
	close(sv[1]);

	/* A4.2: vmsplice(SPLICE_F_NONBLOCK) 8192 bytes into 4096-byte pipe returns <= 4096. */
	int pfd[2];
	assert(pipe2(pfd, O_NONBLOCK | O_CLOEXEC) == 0);
	(void)fcntl(pfd[1], F_SETPIPE_SZ, 4096);
	char vbuf[8192];
	memset(vbuf, 'V', sizeof(vbuf));
	struct iovec viov = {.iov_base = vbuf, .iov_len = sizeof(vbuf)};
	ssize_t vn = vmsplice(pfd[1], &viov, 1, SPLICE_F_NONBLOCK);
	assert(vn > 0 && vn <= 8192);
	close(pfd[0]);
	close(pfd[1]);

	/* A4.4 & B4.4: open("/proc/self/auxv", O_NOFOLLOW) matches PR_GET_AUXV. */
	uint8_t aux1[4096], aux2[4096];
	int afd = open("/proc/self/auxv", O_RDONLY | O_NOFOLLOW);
	assert(afd >= 0);
	ssize_t an1 = read(afd, aux1, sizeof(aux1));
	close(afd);
	assert(an1 > 0);
	long an2 = prctl(PR_GET_AUXV, aux2, sizeof(aux2), 0, 0);
	assert(an2 == an1 && memcmp(aux1, aux2, (size_t)an1) == 0);

	/* A4.4: openat2("/proc/self/maps", RESOLVE_NO_MAGICLINKS) succeeds. */
	struct {
		uint64_t flags;
		uint64_t mode;
		uint64_t resolve;
	} how = {.flags = O_RDONLY, .mode = 0, .resolve = 0x02 /* RESOLVE_NO_MAGICLINKS */};
	int mfd = (int)syscall(437, AT_FDCWD, "/proc/self/maps", &how, sizeof(how));
	assert(mfd >= 0);
	close(mfd);

	/* B1.4: PR_SET_VMA name in /proc/self/maps & /proc/self/smaps, smaps_rollup, limits, sysfs. */
	char *named = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(named != MAP_FAILED);
	named[0] = 'N';
	assert(prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, (unsigned long)named, 4096ul,
				(unsigned long)"craft64-test-vma") == 0);
	char mbuf[65536];
	int fd = open("/proc/self/maps", O_RDONLY);
	assert(fd >= 0);
	ssize_t mn = read(fd, mbuf, sizeof(mbuf) - 1);
	close(fd);
	assert(mn > 0);
	mbuf[mn] = 0;
	assert(strstr(mbuf, "[anon:craft64-test-vma]") != NULL);

	fd = open("/proc/self/smaps", O_RDONLY);
	assert(fd >= 0);
	mn = read(fd, mbuf, sizeof(mbuf) - 1);
	close(fd);
	assert(mn > 0);
	mbuf[mn] = 0;
	assert(strstr(mbuf, "Rss:") != NULL && strstr(mbuf, "[anon:craft64-test-vma]") != NULL);

	fd = open("/proc/self/smaps_rollup", O_RDONLY);
	assert(fd >= 0);
	mn = read(fd, mbuf, sizeof(mbuf) - 1);
	close(fd);
	assert(mn > 0);
	mbuf[mn] = 0;
	assert(strstr(mbuf, "Rss:") != NULL);

	fd = open("/proc/self/limits", O_RDONLY);
	assert(fd >= 0);
	mn = read(fd, mbuf, sizeof(mbuf) - 1);
	close(fd);
	assert(mn > 0);
	mbuf[mn] = 0;
	assert(strstr(mbuf, "Max open files") != NULL);
	assert(munmap(named, 4096) == 0);

	fd = open("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1", O_RDONLY);
	assert(fd >= 0);
	char idbuf[64] = {0};
	assert(read(fd, idbuf, sizeof(idbuf) - 1) > 2 && strncmp(idbuf, "0x", 2) == 0);
	close(fd);

	/* B4.1: Real AT_UID/EUID/GID/EGID. */
	assert(getauxval(AT_UID) == (unsigned long)getuid());
	assert(getauxval(AT_EUID) == (unsigned long)geteuid());
	assert(getauxval(AT_GID) == (unsigned long)getgid());
	assert(getauxval(AT_EGID) == (unsigned long)getegid());

	/* B4.3: 40 KiB command-line argument survives execve. */
	pid_t big_child = fork();
	assert(big_child >= 0);
	if (big_child == 0) {
		size_t alen = 40u * 1024u;
		char *bigarg = malloc(alen + 1);
		assert(bigarg != NULL);
		memset(bigarg, 'A', alen);
		bigarg[alen] = '\0';
		char *av[] = {"custom-big-argv0", "big-arg", bigarg, NULL};
		execv(self, av);
		_exit(99);
	}
	int st = 0;
	assert(waitpid(big_child, &st, 0) == big_child && WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* B6.4: setxattrat/getxattrat/listxattrat/removexattrat round-trip. */
	char xtmpl[] = "/tmp/c64-xattr-XXXXXX";
	int xfd = mkstemp(xtmpl);
	assert(xfd >= 0);
	struct {
		uint64_t value;
		uint32_t size;
		uint32_t flags;
	} xa = {.value = (uint64_t)(uintptr_t)"hello", .size = 5, .flags = 0};
	long xrc = syscall(463, AT_FDCWD, xtmpl, 0u, "user.c64_test", &xa, sizeof(xa));
	if (xrc == 0) {
		char got[16] = {0};
		xa.value = (uint64_t)(uintptr_t)got;
		xa.size = sizeof(got);
		xa.flags = 0;
		assert(syscall(464, AT_FDCWD, xtmpl, 0u, "user.c64_test", &xa, sizeof(xa)) == 5);
		assert(memcmp(got, "hello", 5) == 0);
		char list[256] = {0};
		long ln = syscall(465, AT_FDCWD, xtmpl, 0u, list, sizeof(list));
		assert(ln > 0);
		assert(syscall(466, AT_FDCWD, xtmpl, 0u, "user.c64_test") == 0);
	} else {
		assert(errno == EOPNOTSUPP || errno == ENOTSUP || errno == ENOSYS);
	}
	close(xfd);
	unlink(xtmpl);

	/* B6.2: SO_PASSPIDFD / SCM_PIDFD translation if host kernel supports it. */
	int psv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, psv) == 0);
	int one = 1;
	if (setsockopt(psv[0], SOL_SOCKET, SO_PASSPIDFD, &one, sizeof(one)) == 0) {
		assert(send(psv[1], "P", 1, 0) == 1);
		char ch = 0;
		struct iovec iov = {.iov_base = &ch, .iov_len = 1};
		char cbuf[CMSG_SPACE(sizeof(int))] = {0};
		struct msghdr msg = {0};
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = cbuf;
		msg.msg_controllen = sizeof(cbuf);
		assert(recvmsg(psv[0], &msg, 0) == 1 && ch == 'P');
		int got_pfd = -1;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_PIDFD &&
				cm->cmsg_len >= CMSG_LEN(sizeof(int)))
				memcpy(&got_pfd, CMSG_DATA(cm), sizeof(got_pfd));
		}
		assert(got_pfd >= 0);
		assert(syscall(424, got_pfd, 0, NULL, 0u) == 0);
		close(got_pfd);
	}
	close(psv[0]);
	close(psv[1]);
}

static volatile int sve_magic_seen;
static volatile uint16_t sve_vl_seen;
static volatile int sve_test_modify_v16;

static uint64_t find_esr_record(const void *ucontext, int *found) {
	const uint8_t *uc = (const uint8_t *)ucontext;
	size_t off = 176 + 288;
	*found = 0;
	while (off + 8 <= 176 + 288 + 4096) {
		uint32_t magic = 0, sz = 0;
		memcpy(&magic, uc + off, 4);
		memcpy(&sz, uc + off + 4, 4);
		if (!magic || !sz)
			break;
		if (magic == 0x45535201u && sz >= 16u && off + 16u <= 176 + 288 + 4096) {
			uint64_t esr = 0;
			memcpy(&esr, uc + off + 8, 8);
			*found = 1;
			return esr;
		}
		if (sz < 8 || (sz & 15))
			break;
		off += sz;
	}
	return 0;
}

static volatile int esr_sig_seen;
static volatile int esr_code_seen;
static volatile int esr_found_seen;
static volatile uint64_t esr_val_seen;

static void bus_esr_handler(int sig, siginfo_t *info, void *ucontext) {
	uint8_t *uc = (uint8_t *)ucontext;
	int found = 0;
	esr_sig_seen = sig;
	esr_code_seen = info ? info->si_code : -1;
	esr_val_seen = find_esr_record(ucontext, &found);
	esr_found_seen = found;
	uint64_t pc = 0;
	memcpy(&pc, uc + 176 + 264, 8);
	pc += 4u;
	memcpy(uc + 176 + 264, &pc, 8);
}

static volatile int brk_count;
static volatile uint16_t brk_imms[4];
static volatile int brk_codes[4];

static void trap_brk_handler(int sig, siginfo_t *info, void *ucontext) {
	assert(sig == SIGTRAP);
	uint8_t *uc = (uint8_t *)ucontext;
	uint64_t pc = 0;
	memcpy(&pc, uc + 176 + 264, 8);
	uint32_t insn = 0;
	memcpy(&insn, (const void *)(uintptr_t)pc, 4);
	assert((insn & 0xffe0001fu) == 0xd4200000u);
	int idx = brk_count;
	assert(idx >= 0 && idx < 4);
	brk_codes[idx] = info ? info->si_code : -1;
	brk_imms[idx] = (uint16_t)((insn >> 5) & 0xffffu);
	brk_count = idx + 1;
	pc += 4u;
	memcpy(uc + 176 + 264, &pc, 8);
}

static void corrupt_fp_handler(int sig, siginfo_t *info, void *ucontext) {
	(void)sig;
	(void)info;
	uint8_t *uc = (uint8_t *)ucontext;
	/* Zero out FPSIMD_MAGIC record header so rt_sigreturn must fail with SIGSEGV. */
	memset(uc + 176 + 288, 0, 8);
}

static void test_signal_esr_brk_badframe(void) {
	/* 1. Data alignment fault -> SIGBUS/BUS_ADRALN + ESR_MAGIC (EC=0x24, DFSC=0x21, WnR=0). */
	struct sigaction sa = {0}, old_bus = {0};
	sa.sa_sigaction = bus_esr_handler;
	sa.sa_flags = SA_SIGINFO;
	assert(sigaction(SIGBUS, &sa, &old_bus) == 0);
	uint8_t align_buf[32] __attribute__((aligned(16))) = {0};
	esr_sig_seen = 0;
	esr_code_seen = 0;
	esr_found_seen = 0;
	esr_val_seen = 0;
	uint64_t unaligned_ptr = (uint64_t)(uintptr_t)(align_buf + 1);
	uint64_t dummy = 0;
	__asm__ volatile("ldxr %0, [%1]\n\tclrex\n\t"
					: "=&r"(dummy)
					: "r"(unaligned_ptr)
					: "memory");
	assert(esr_sig_seen == SIGBUS && esr_code_seen == BUS_ADRALN && esr_found_seen == 1);
	assert(((esr_val_seen >> 26) & 0x3fu) == 0x24u);
	assert((esr_val_seen & 0x3fu) == 0x21u);
	assert(((esr_val_seen >> 6) & 1u) == 0u);

	/* 2. Past-EOF shared memfd -> SIGBUS/BUS_ADRERR + ESR_MAGIC FSC=0x07 (not 0x0f). */
	int mfd = (int)syscall(SYS_memfd_create, "esr-eof-bus", 0u);
	assert(mfd >= 0);
	uint8_t *eof_map = (uint8_t *)mmap(NULL, 4096, PROT_READ, MAP_SHARED, mfd, 0);
	assert(eof_map != MAP_FAILED);
	esr_sig_seen = 0;
	esr_code_seen = 0;
	esr_found_seen = 0;
	esr_val_seen = 0;
	uint64_t eof_byte = 0;
	__asm__ volatile("ldrb %w0, [%1]" : "=r"(eof_byte) : "r"(eof_map) : "memory");
	(void)eof_byte;
	assert(esr_sig_seen == SIGBUS && esr_code_seen == BUS_ADRERR && esr_found_seen == 1);
	assert(((esr_val_seen >> 26) & 0x3fu) == 0x24u);
	assert((esr_val_seen & 0x3fu) == 0x07u);
	assert(munmap(eof_map, 4096) == 0 && close(mfd) == 0);
	assert(sigaction(SIGBUS, &old_bus, NULL) == 0);

	/* 3. SIGTRAP/TRAP_BRKPT for Wine BRK #0xf000/#0xf001/#0xf003/#0xf004 + PC+=4 recovery. */
	struct sigaction sa_trap = {0}, old_trap = {0};
	sa_trap.sa_sigaction = trap_brk_handler;
	sa_trap.sa_flags = SA_SIGINFO;
	assert(sigaction(SIGTRAP, &sa_trap, &old_trap) == 0);
	brk_count = 0;
	__asm__ volatile("brk #0xf000\n\tbrk #0xf001\n\tbrk #0xf003\n\tbrk #0xf004\n\t" ::: "memory");
	assert(brk_count == 4);
	assert(brk_codes[0] == TRAP_BRKPT && brk_imms[0] == 0xf000u);
	assert(brk_codes[1] == TRAP_BRKPT && brk_imms[1] == 0xf001u);
	assert(brk_codes[2] == TRAP_BRKPT && brk_imms[2] == 0xf003u);
	assert(brk_codes[3] == TRAP_BRKPT && brk_imms[3] == 0xf004u);
	assert(sigaction(SIGTRAP, &old_trap, NULL) == 0);

	/* 4. Malformed rt_sigreturn frame (missing FPSIMD_MAGIC) must terminate with SIGSEGV. */
	pid_t child = fork();
	assert(child >= 0);
	if (child == 0) {
		struct sigaction sa_bad = {0};
		sa_bad.sa_sigaction = corrupt_fp_handler;
		sa_bad.sa_flags = SA_SIGINFO;
		assert(sigaction(SIGUSR1, &sa_bad, NULL) == 0);
		(void)raise(SIGUSR1);
		_exit(0);
	}
	int st = 0;
	assert(waitpid(child, &st, 0) == child);
	assert((WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV) ||
			(WIFEXITED(st) && WEXITSTATUS(st) == 139));
}

static void sve_sig_handler(int sig, siginfo_t *info, void *ucontext) {
	(void)sig;
	(void)info;
	uint8_t *uc = (uint8_t *)ucontext;
	/* AArch64 ucontext_t: uc_mcontext at offset 176, __reserved at +288 (=464). */
	size_t off = 176 + 288;
	while (off + 8 <= 176 + 288 + 4096) {
		uint32_t magic = 0, sz = 0;
		memcpy(&magic, uc + off, 4);
		memcpy(&sz, uc + off + 4, 4);
		if (!magic || !sz)
			break;
		if (magic == 0x46508001u && sz >= 528u && sve_test_modify_v16) {
			uint64_t fp_val[2] = {0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
			memcpy(uc + off + 16 + 16 * 16, fp_val, sizeof(fp_val));
		} else if (magic == 0x53564501u && sz >= 576u) {
			uint16_t vl = 0;
			memcpy(&vl, uc + off + 8, 2);
			sve_magic_seen = 1;
			sve_vl_seen = vl;
			if (sve_test_modify_v16) {
				/* Write a distinct sentinel to SVE z16: Linux arm64 ABI requires
					FPSIMD_MAGIC v16 to win over SVE_MAGIC z16 low 128 bits on sigreturn. */
				uint64_t sve_val[2] = {0xdeadbeefcafebabeULL, 0x0123456789abcdefULL};
				memcpy(uc + off + 16 + 16 * 16, sve_val, sizeof(sve_val));
			}
		}
		if (sz < 8 || (sz & 15))
			break;
		off += sz;
	}
}

static int check_sve_sigframe(void) {
	struct sigaction sa = {0};
	sa.sa_sigaction = sve_sig_handler;
	sa.sa_flags = SA_SIGINFO;
	assert(sigaction(SIGUSR1, &sa, NULL) == 0);
	sve_magic_seen = 0;
	sve_vl_seen = 0;
	sve_test_modify_v16 = 1;
	uint64_t out_v16[2] __attribute__((aligned(16))) = {0, 0};
	pid_t pid = getpid();
	long tid = syscall(SYS_gettid);
	register long x0 __asm__("x0") = pid;
	register long x1 __asm__("x1") = tid;
	register long x2 __asm__("x2") = SIGUSR1;
	register long x8 __asm__("x8") = SYS_tgkill;
	__asm__ volatile("svc #0\n\t"
					"str q16, [%[out]]\n\t"
					: "+r"(x0)
					: "r"(x1), "r"(x2), "r"(x8), [out] "r"(out_v16)
					: "memory", "v16");
	assert(x0 == 0);
	assert(sve_magic_seen == 1 && sve_vl_seen == 16);
	assert(out_v16[0] == 0x1122334455667788ULL && out_v16[1] == 0x99aabbccddeeff00ULL);
	return 0;
}

static int check_baseline_caps(void) {
	uint64_t mmfr2 = 0;
	__asm__ volatile("mrs %0, s3_0_c0_c7_2" : "=r"(mmfr2));
	assert(((mmfr2 >> 32) & 0xfu) == 0);
	return 0;
}

static void test_darling_abi_compat(void) {
	/* 1. AArch64 PAC prctl controls (used by Darling mldr). */
	assert(prctl(PR_PAC_RESET_KEYS, 0, 0, 0, 0) == 0);
	assert(prctl(PR_PAC_SET_ENABLED_KEYS, 0, 0, 0, 0) == 0);
	assert(prctl(PR_PAC_GET_ENABLED_KEYS, 0, 0, 0, 0) == 0);

	/* 2. MAP_GROWSDOWN downward stack expansion + guard page above lower VMA. */
	size_t arena_sz = 256u * 1024u;
	uint8_t *arena =
		mmap(NULL, arena_sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(arena != MAP_FAILED);
	/* Keep bottom 4 KiB mapped as a floor sentinel, unmap middle, map top 64 KiB GROWSDOWN. */
	assert(munmap(arena + 4096u, arena_sz - 4096u) == 0);
	uint8_t *stack_init = mmap(arena + arena_sz - 65536u, 65536u, PROT_READ | PROT_WRITE,
								MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
	assert(stack_init == arena + arena_sz - 65536u);
	/* Fault downward 8 KiB and 96 KiB below initial start; verify zero-init & R/W. */
	volatile uint8_t *p1 = stack_init - 8192u;
	assert(*p1 == 0u);
	*p1 = 0x5au;
	assert(*p1 == 0x5au);
	volatile uint8_t *p2 = stack_init - 98304u;
	assert(*p2 == 0u);
	*p2 = 0xa5u;
	assert(*p2 == 0xa5u);
	/* Touching the 4 KiB guard page right above the lower floor VMA must SIGSEGV. */
	struct sigaction sa_segv = {0}, old_segv = {0};
	sa_segv.sa_sigaction = bus_handler;
	sa_segv.sa_flags = SA_SIGINFO;
	assert(sigaction(SIGSEGV, &sa_segv, &old_segv) == 0);
	bus_sig = 0;
	if (sigsetjmp(bus_jmp, 1) == 0) {
		volatile uint8_t guard = *(volatile uint8_t *)(arena + 4096u);
		(void)guard;
		assert(!"guard page below MAP_GROWSDOWN should fault");
	}
	assert(bus_sig == SIGSEGV);
	assert(sigaction(SIGSEGV, &old_segv, NULL) == 0);
	assert(munmap(arena, arena_sz) == 0);

	/* 3. AF_UNIX bind/connect via /proc/self/fd/<dirfd>/<name> (Darling shellspawn.sock). */
	char dir_tmpl[] = "/tmp/c64-uxfd-XXXXXX";
	char *dir = mkdtemp(dir_tmpl);
	assert(dir != NULL);
	int raw_dfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	assert(raw_dfd >= 0);
	int dfd = dup2(raw_dfd, 60);
	assert(dfd == 60);
	close(raw_dfd);
	int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int cli = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	assert(srv >= 0 && cli >= 0);
	struct sockaddr_un un = {0};
	un.sun_family = AF_UNIX;
	int slen = snprintf(un.sun_path, sizeof(un.sun_path), "/proc/self/fd/%d/s.sock", dfd);
	assert(slen > 0 && (size_t)slen < sizeof(un.sun_path));
	socklen_t ulen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)slen + 1u);
	assert(bind(srv, (struct sockaddr *)&un, ulen) == 0);
	assert(listen(srv, 4) == 0);
	assert(connect(cli, (struct sockaddr *)&un, ulen) == 0);
	int acc = accept(srv, NULL, NULL);
	assert(acc >= 0);
	assert(write(cli, "DARL", 4) == 4);
	char ubuf[4] = {0};
	assert(read(acc, ubuf, 4) == 4 && memcmp(ubuf, "DARL", 4) == 0);
	close(acc);
	close(cli);
	close(srv);
	close(dfd);
	char sock_path[128];
	snprintf(sock_path, sizeof(sock_path), "%s/s.sock", dir);
	unlink(sock_path);
	rmdir(dir);

	/* 4. Cross-process process_vm_readv / writev and /proc/<pid>/{maps,smaps} refresh. */
	int c2p[2], p2c[2];
	assert(pipe(c2p) == 0 && pipe(p2c) == 0);
	pid_t child = fork();
	assert(child >= 0);
	if (child == 0) {
		close(c2p[0]);
		close(p2c[1]);
		char *lo = mmap(NULL, 8192u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(lo != MAP_FAILED);
		memcpy(lo + 128u, "LOW_INIT_MAGIC!", 15);
		char *ro = mmap(NULL, 4096u, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(ro != MAP_FAILED);
		char *hi = mmap((void *)(uintptr_t)0x0000000ffffd0000ULL, 65536u, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		uint64_t hi_va = 0;
		if (hi != MAP_FAILED) {
			memcpy(hi + 4096u + 64u, "HI_INIT_DARLING", 15);
			hi_va = (uint64_t)(uintptr_t)(hi + 4096u + 64u);
		}
		char *hi_sp = mmap((void *)(uintptr_t)0x00001bbcfc000000ULL, 8u << 20,
							PROT_READ | PROT_WRITE,
							MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		char *hi_ro = mmap((void *)(uintptr_t)0x00001bbcfd000000ULL, 8u << 20, PROT_READ,
							MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		uint64_t sp_va = hi_sp != MAP_FAILED ? (uint64_t)(uintptr_t)(hi_sp + 0x1b7414u) : 0;
		uint64_t sp_prot_va = hi_sp != MAP_FAILED ? (uint64_t)(uintptr_t)(hi_sp + 0x300040u) : 0;
		uint64_t sp_mad_va = hi_sp != MAP_FAILED ? (uint64_t)(uintptr_t)(hi_sp + 0x400080u) : 0;
		uint64_t ro_sp_va = hi_ro != MAP_FAILED ? (uint64_t)(uintptr_t)(hi_ro + 0x10000u) : 0;
		uint64_t msg[7] = {
			(uint64_t)(uintptr_t)(lo + 128u), hi_va, (uint64_t)(uintptr_t)ro,
			sp_va, sp_prot_va, sp_mad_va, ro_sp_va,
		};
		assert(write(c2p[1], msg, sizeof(msg)) == (ssize_t)sizeof(msg));
		char go = 0;
		assert(read(p2c[0], &go, 1) == 1 && (go == 'W' || go == 'S'));
		if (go == 'W') {
			assert(memcmp(lo + 128u, "LOW_PEER_WRITE!", 15) == 0);
			if (hi_va)
				assert(memcmp(hi + 4096u + 64u, "HI_PEER_WRITTEN", 15) == 0);
			if (sp_va) {
				assert(memcmp(hi_sp + 0x1b7414u, "SPARSE_HI_PEER!", 15) == 0);
				assert(mprotect(hi_sp + 0x300000u, 4096u, PROT_READ) == 0);
				assert(memcmp(hi_sp + 0x300040u, "SPARSE_PROT_OK!", 15) == 0);
				assert(madvise(hi_sp + 0x400000u, 4096u, MADV_DONTNEED) == 0);
				char z15[15] = {0};
				assert(memcmp(hi_sp + 0x400080u, z15, 15) == 0);
			}
			assert(mprotect(ro, 4096u, PROT_READ | PROT_WRITE) == 0);
			ro[0] = 0x42;
			assert(write(c2p[1], "M", 1) == 1);
			assert(read(p2c[0], &go, 1) == 1 && go == 'Q');
		}
		_exit(0);
	}
	close(c2p[1]);
	close(p2c[0]);
	uint64_t addrs[7] = {0};
	assert(read(c2p[0], addrs, sizeof(addrs)) == (ssize_t)sizeof(addrs));
	char rbuf[16] = {0};
	struct iovec liov = {.iov_base = rbuf, .iov_len = 15};
	struct iovec riov = {.iov_base = (void *)(uintptr_t)addrs[0], .iov_len = 15};
	errno = 0;
	long prc = syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL);
	if (prc == 15) {
		assert(memcmp(rbuf, "LOW_INIT_MAGIC!", 15) == 0);
		/* Second read exercises the thread-local peer VM + page TLB fast path. */
		memset(rbuf, 0, sizeof(rbuf));
		assert(syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL) == 15);
		assert(memcmp(rbuf, "LOW_INIT_MAGIC!", 15) == 0);
		struct iovec wiov = {.iov_base = (void *)"LOW_PEER_WRITE!", .iov_len = 15};
		assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == 15);
		if (addrs[1]) {
			memset(rbuf, 0, sizeof(rbuf));
			riov.iov_base = (void *)(uintptr_t)addrs[1];
			assert(syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL) == 15);
			assert(memcmp(rbuf, "HI_INIT_DARLING", 15) == 0);
			wiov.iov_base = (void *)"HI_PEER_WRITTEN";
			assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == 15);
		}
		if (addrs[3]) {
			char z15[15] = {0};
			memset(rbuf, 0x5a, sizeof(rbuf));
			riov.iov_base = (void *)(uintptr_t)addrs[3];
			assert(syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL) == 15);
			assert(memcmp(rbuf, z15, 15) == 0);
			wiov.iov_base = (void *)"SPARSE_HI_PEER!";
			assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == 15);
			memset(rbuf, 0, sizeof(rbuf));
			assert(syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL) == 15);
			assert(memcmp(rbuf, "SPARSE_HI_PEER!", 15) == 0);
			riov.iov_base = (void *)(uintptr_t)addrs[4];
			wiov.iov_base = (void *)"SPARSE_PROT_OK!";
			assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == 15);
			riov.iov_base = (void *)(uintptr_t)addrs[5];
			wiov.iov_base = (void *)"SPARSE_MADV_OK!";
			assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == 15);
		}
		if (addrs[6]) {
			char z15[15] = {0};
			memset(rbuf, 0x5a, sizeof(rbuf));
			riov.iov_base = (void *)(uintptr_t)addrs[6];
			assert(syscall(SYS_process_vm_readv, child, &liov, 1UL, &riov, 1UL, 0UL) == 15);
			assert(memcmp(rbuf, z15, 15) == 0);
			errno = 0;
			wiov.iov_base = (void *)"MUST_FAIL_RO_SP";
			assert(syscall(SYS_process_vm_writev, child, &wiov, 1UL, &riov, 1UL, 0UL) == -1 &&
					errno == EFAULT);
		}
		/* Verify /proc/<child>/maps and smaps report guest VAs and refresh on lseek(0). */
		char mpath[64], spath[64];
		snprintf(mpath, sizeof(mpath), "/proc/%d/maps", (int)child);
		snprintf(spath, sizeof(spath), "/proc/%d/smaps", (int)child);
		int mfd = open(mpath, O_RDONLY | O_CLOEXEC);
		int sfd = open(spath, O_RDONLY | O_CLOEXEC);
		assert(mfd >= 0 && sfd >= 0);
		char *mbuf = calloc(1, 65536u);
		assert(mbuf != NULL);
		ssize_t mn = read(mfd, mbuf, 65535u);
		assert(mn > 0);
		mbuf[mn] = 0;
		char needle[64];
		snprintf(needle, sizeof(needle), "%08lx-%08lx r--p", (unsigned long)addrs[2],
				(unsigned long)(addrs[2] + 4096u));
		assert(strstr(mbuf, needle) != NULL);
		if (addrs[1]) {
			snprintf(needle, sizeof(needle), "%08lx-%08lx rw-p",
					(unsigned long)0x0000000ffffd0000ULL,
					(unsigned long)0x0000000ffffe0000ULL);
			assert(strstr(mbuf, needle) != NULL);
		}
		ssize_t sn = read(sfd, mbuf, 65535u);
		assert(sn > 0);
		mbuf[sn] = 0;
		assert(strstr(mbuf, "Private_Dirty:") != NULL);
		assert(write(p2c[1], "W", 1) == 1);
		char ack = 0;
		assert(read(c2p[0], &ack, 1) == 1 && ack == 'M');
		/* Cached fd must refresh on lseek(0, SEEK_SET) after child mprotect(). */
		assert(lseek(mfd, 0, SEEK_SET) == 0);
		mn = read(mfd, mbuf, 65535u);
		assert(mn > 0);
		mbuf[mn] = 0;
		snprintf(needle, sizeof(needle), "%08lx-%08lx rw-p", (unsigned long)addrs[2],
				(unsigned long)(addrs[2] + 4096u));
		assert(strstr(mbuf, needle) != NULL);
		free(mbuf);
		close(sfd);
		close(mfd);
		assert(write(p2c[1], "Q", 1) == 1);
	} else {
		/* qemu-riscv64 linux-user returns ENOSYS for host process_vm_readv. */
		assert(prc == -1 && errno == ENOSYS);
		assert(write(p2c[1], "S", 1) == 1);
	}
	close(c2p[0]);
	close(p2c[1]);
	int st = 0;
	assert(waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	/* Nonexistent PID must fail with ESRCH. */
	errno = 0;
	assert(syscall(SYS_process_vm_readv, (pid_t)9999999, &liov, 1UL, &riov, 1UL, 0UL) == -1 &&
			errno == ESRCH);

	/* dup / F_DUPFD_CLOEXEC must yield distinct host fds for epoll (libkqueue EVFILT_READ+WRITE). */
	int sv[2] = {-1, -1};
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
	int ep_dfd = dup(sv[0]);
	assert(ep_dfd >= 0 && ep_dfd != sv[0]);
	int fdfd = fcntl(sv[0], F_DUPFD_CLOEXEC, 30);
	assert(fdfd >= 30 && fdfd != sv[0] && fdfd != ep_dfd);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	assert(ep >= 0);
	struct epoll_event ev_in = {.events = EPOLLIN, .data.u64 = 0x1111u};
	struct epoll_event ev_out1 = {.events = EPOLLOUT, .data.u64 = 0x2222u};
	struct epoll_event ev_out2 = {.events = EPOLLOUT, .data.u64 = 0x3333u};
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev_in) == 0);
	/* Duplicate ADD on the same fd must still fail with EEXIST. */
	errno = 0;
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev_out1) == -1 && errno == EEXIST);
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, ep_dfd, &ev_out1) == 0);
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, fdfd, &ev_out2) == 0);
	assert(write(sv[1], "Z", 1) == 1);
	struct epoll_event got[4];
	int nready = epoll_wait(ep, got, 4, 1000);
	assert(nready == 3);
	unsigned mask = 0;
	for (int i = 0; i < nready; ++i) {
		if (got[i].data.u64 == 0x1111u && (got[i].events & EPOLLIN))
			mask |= 1u;
		if (got[i].data.u64 == 0x2222u && (got[i].events & EPOLLOUT))
			mask |= 2u;
		if (got[i].data.u64 == 0x3333u && (got[i].events & EPOLLOUT))
			mask |= 4u;
	}
	assert(mask == 7u);
	assert(close(sv[0]) == 0);
	char rx = 0;
	assert(read(ep_dfd, &rx, 1) == 1 && rx == 'Z');
	assert(epoll_ctl(ep, EPOLL_CTL_DEL, ep_dfd, NULL) == 0);
	assert(epoll_ctl(ep, EPOLL_CTL_DEL, fdfd, NULL) == 0);
	close(ep_dfd);
	close(fdfd);
	close(sv[1]);

	/* ADD orig -> dup -> close(orig) -> ADD dup_fd must also succeed. */
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev_in) == 0);
	int post_dup = dup(sv[0]);
	assert(post_dup >= 0 && post_dup != sv[0]);
	assert(close(sv[0]) == 0);
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, post_dup, &ev_out1) == 0);
	assert(epoll_ctl(ep, EPOLL_CTL_DEL, post_dup, NULL) == 0);
	close(post_dup);
	close(sv[1]);
	close(ep);

	/* SA_NOCLDWAIT on SIGCHLD must prevent zombie accumulation (auto-reap). */
	pid_t reap_tester = fork();
	assert(reap_tester >= 0);
	if (reap_tester == 0) {
		struct sigaction sa, cur;
		memset(&sa, 0, sizeof(sa));
		memset(&cur, 0, sizeof(cur));
		sa.sa_handler = SIG_DFL;
		sa.sa_flags = SA_NOCLDWAIT;
		assert(sigaction(SIGCHLD, &sa, NULL) == 0);
		assert(sigaction(SIGCHLD, NULL, &cur) == 0 && (cur.sa_flags & SA_NOCLDWAIT) != 0);
		pid_t gc = fork();
		assert(gc >= 0);
		if (gc == 0)
			_exit(0);
		int wst = 0;
		errno = 0;
		pid_t w = waitpid(gc, &wst, 0);
		if (prc == 15) {
			/* Native Linux host (not qemu-riscv64 linux-user, which strips SA_NOCLDWAIT). */
			assert(w == -1 && errno == ECHILD);
		} else {
			assert((w == -1 && errno == ECHILD) || w == gc);
		}
		_exit(0);
	}
	int rst = 0;
	assert(waitpid(reap_tester, &rst, 0) == reap_tester && WIFEXITED(rst) && WEXITSTATUS(rst) == 0);
}

static int check_va_limit(void) {
	errno = 0;
	void *hi = mmap((void *)(uintptr_t)0x00001bbcfc000000ULL, 4096u, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	assert(hi == MAP_FAILED && errno == ENOMEM);
	errno = 0;
	void *at_cap = mmap((void *)(uintptr_t)0x0000040000000000ULL, 4096u, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	assert(at_cap == MAP_FAILED && errno == ENOMEM);
	void *ok_low = mmap((void *)(uintptr_t)0x0000000fffffc000ULL, 4096u, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	assert(ok_low != MAP_FAILED);
	*(volatile uint32_t *)ok_low = 0x5a5a1234u;
	assert(*(volatile uint32_t *)ok_low == 0x5a5a1234u);
	void *ok_mid = mmap((void *)(uintptr_t)0x0000001000000000ULL, 4096u, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	assert(ok_mid != MAP_FAILED);
	errno = 0;
	void *rm = mremap(ok_mid, 4096u, 4096u, MREMAP_MAYMOVE | MREMAP_FIXED,
					(void *)(uintptr_t)0x0000040000000000ULL);
	assert(rm == MAP_FAILED && errno == EINVAL);
	assert(munmap(ok_low, 4096u) == 0);
	assert(munmap(ok_mid, 4096u) == 0);
	return 0;
}

int main(int argc, char **argv) {
	if (argc == 4 && !strcmp(argv[1], "check-execfn")) {
		const char *execfn = (const char *)getauxval(AT_EXECFN);
		char exe[4096], *resolved = realpath(argv[2], NULL);
		assert(!strcmp(argv[0], argv[3]) && execfn && !strcmp(execfn, argv[2]));
		ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe));
		assert(resolved && n > 0 && (size_t)n == strlen(resolved));
		assert(!memcmp(exe, resolved, (size_t)n));
		free(resolved);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "spawn-child")) {
		const char *execfn = (const char *)getauxval(AT_EXECFN);
		assert(execfn != NULL && strcmp(execfn, argv[0]) != 0);
		return 42;
	}
	if (argc == 3 && !strcmp(argv[1], "big-arg")) {
		assert(strlen(argv[2]) == 40u * 1024u);
		const char *execfn = (const char *)getauxval(AT_EXECFN);
		assert(execfn != NULL && strcmp(execfn, argv[0]) != 0);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "check-sve-sigframe"))
		return check_sve_sigframe();
	if (argc == 2 && !strcmp(argv[1], "check-baseline-caps"))
		return check_baseline_caps();
	if (argc == 2 && !strcmp(argv[1], "check-va-limit"))
		return check_va_limit();

	test_threaded_sparse_sig_syscalls();
	test_sigbus_past_eof();
	test_private_file_cow_eof();
	test_vma_madvise_mremap_mseal();
	test_mdwe_rlimits_rseq_sve();
	test_signals_signalfd_rt_restart();
	test_signal_esr_brk_badframe();
	test_posix_spawn(argv[0]);
	test_ipc_procfs_auxv_xattr_pidfd(argv[0]);
	test_darling_abi_compat();
	puts("Desktop Linux ABI regressions passed");
	return 0;
}
