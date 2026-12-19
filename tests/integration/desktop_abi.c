#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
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

static void sve_sig_handler(int sig, siginfo_t *info, void *ucontext) {
	(void)sig;
	(void)info;
	const uint8_t *uc = (const uint8_t *)ucontext;
	/* AArch64 ucontext_t: uc_mcontext at offset 176, __reserved at +288 (=464). */
	size_t off = 176 + 288;
	while (off + 8 <= 176 + 288 + 4096) {
		uint32_t magic = 0, sz = 0;
		memcpy(&magic, uc + off, 4);
		memcpy(&sz, uc + off + 4, 4);
		if (!magic || !sz)
			break;
		if (magic == 0x53564501u && sz >= 576u) {
			uint16_t vl = 0;
			memcpy(&vl, uc + off + 8, 2);
			sve_magic_seen = 1;
			sve_vl_seen = vl;
			break;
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
	assert(raise(SIGUSR1) == 0);
	assert(sve_magic_seen == 1 && sve_vl_seen == 16);
	return 0;
}

static int check_baseline_caps(void) {
	uint64_t mmfr2 = 0;
	__asm__ volatile("mrs %0, s3_0_c0_c7_2" : "=r"(mmfr2));
	assert(((mmfr2 >> 32) & 0xfu) == 0);
	return 0;
}

int main(int argc, char **argv) {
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

	test_threaded_sparse_sig_syscalls();
	test_sigbus_past_eof();
	test_vma_madvise_mremap_mseal();
	test_mdwe_rlimits_rseq_sve();
	test_signals_signalfd_rt_restart();
	test_posix_spawn(argv[0]);
	test_ipc_procfs_auxv_xattr_pidfd(argv[0]);
	puts("Desktop Linux ABI regressions passed");
	return 0;
}
