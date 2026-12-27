#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/openat2.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/rseq.h>
#include <sys/sem.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/select.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sendfile.h>
#include <sys/wait.h>
#include <unistd.h>

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static unsigned ready;
static int go;
static atomic_int counter;
static volatile sig_atomic_t delivered;
static volatile sig_atomic_t delivered_pid;
static volatile sig_atomic_t delivered_code;

static void signal_handler(int sig) {
	delivered = sig;
}

static void siginfo_handler(int sig, siginfo_t *info, void *ucontext) {
	(void)ucontext;
	delivered = sig;
	delivered_pid = info ? (sig_atomic_t)info->si_pid : -1;
	delivered_code = info ? (sig_atomic_t)info->si_code : -1;
}

static void mask_poison_handler(int sig) {
	sigset_t b;
	sigemptyset(&b);
	sigaddset(&b, SIGUSR1);
	(void)sigprocmask(SIG_BLOCK, &b, NULL);
	delivered = sig;
}

static void *sigwait_worker(void *arg) {
	atomic_int *ready_flag = arg;
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	siginfo_t si;
	memset(&si, 0, sizeof(si));
	atomic_store(ready_flag, 1);
	int rc = sigwaitinfo(&set, &si);
	assert(rc == SIGUSR1 && si.si_signo == SIGUSR1);
	return (void *)(intptr_t)rc;
}

static void *work(void *arg) {
	pthread_mutex_lock(&mutex);
	++ready;
	pthread_cond_broadcast(&cond);
	while (!go)
		pthread_cond_wait(&cond, &mutex);
	pthread_mutex_unlock(&mutex);
	for (int i = 0; i < 500; ++i)
		atomic_fetch_add(&counter, 1);
	return arg;
}

static void threads(void) {
	pthread_t workers[4];
	int tokens[4];
	for (unsigned i = 0; i < 4; ++i)
		assert(!pthread_create(&workers[i], NULL, work, &tokens[i]));
	pthread_mutex_lock(&mutex);
	while (ready < 4)
		pthread_cond_wait(&cond, &mutex);
	go = 1;
	pthread_cond_broadcast(&cond);
	pthread_mutex_unlock(&mutex);
	for (unsigned i = 0; i < 4; ++i) {
		void *value;
		assert(!pthread_join(workers[i], &value) && value == &tokens[i]);
	}
	assert(atomic_load(&counter) == 2000);
}

static void ipc(void) {
	int pair[2];
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
	struct sock_filter accept[] = {BPF_STMT(BPF_RET | BPF_K, UINT32_MAX)};
	struct sock_fprog program = {.len = 1, .filter = accept};
	assert(setsockopt(pair[1], SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof(program)) == 0);
	int mem = memfd_create("desktop", MFD_ALLOW_SEALING);
	assert(mem >= 0 && ftruncate(mem, 4096) == 0);
	int *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
	assert(map != MAP_FAILED);
	*map = 0x12345;
	char b = 'a';
	union {
		struct cmsghdr align;
		char buf[CMSG_SPACE(sizeof(int))];
	} control;
	struct iovec iov = {&b, 1};
	struct msghdr msg = {.msg_iov = &iov,
						.msg_iovlen = 1,
						.msg_control = control.buf,
						.msg_controllen = sizeof(control.buf)};
	struct cmsghdr *h = CMSG_FIRSTHDR(&msg);
	h->cmsg_level = SOL_SOCKET;
	h->cmsg_type = SCM_RIGHTS;
	h->cmsg_len = CMSG_LEN(sizeof(mem));
	memcpy(CMSG_DATA(h), &mem, sizeof(mem));
	/* An empty read must leave the header, payload and pending SCM_RIGHTS
		control buffer intact, including when O_NONBLOCK is set on the fd. */
	for (int i = 0; i < 2; ++i) {
		int fl = fcntl(pair[1], F_GETFL);
		assert(fl >= 0);
		if (i)
			assert(fcntl(pair[1], F_SETFL, fl | O_NONBLOCK) == 0);
		struct msghdr before;
		memcpy(&before, &msg, sizeof(msg));
		unsigned char saved[sizeof(control.buf)];
		memcpy(saved, control.buf, sizeof(saved));
		assert(recvmsg(pair[1], &msg, i ? 0 : MSG_DONTWAIT) == -1 && errno == EAGAIN);
		assert(memcmp(&before, &msg, sizeof(msg)) == 0 && b == 'a');
		assert(memcmp(saved, control.buf, sizeof(saved)) == 0);
		assert(fcntl(pair[1], F_SETFL, fl) == 0);
	}
	assert(sendmsg(pair[0], &msg, 0) == 1);
	assert(close(mem) == 0);
	assert(recvmsg(pair[1], &msg, MSG_CMSG_CLOEXEC) == 1);
	memcpy(&mem, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(mem));
	int value;
	assert(fcntl(mem, F_GETFD) == FD_CLOEXEC);
	assert(pread(mem, &value, sizeof(value), 0) == sizeof(value) && value == *map);
	value = 987;
	assert(pwrite(mem, &value, sizeof(value), 0) == sizeof(value) && *map == 987);
	assert(munmap(map, 4096) == 0);
	assert(fcntl(mem, F_ADD_SEALS, F_SEAL_WRITE) == 0);
	assert((fcntl(mem, F_GET_SEALS) & F_SEAL_WRITE) != 0);
	errno = 0;
	map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mem, 0);
	if (map == MAP_FAILED) {
		/* Linux < 6.7 rejects MAP_SHARED PROT_READ on an F_SEAL_WRITE memfd with EPERM. */
		assert(errno == EPERM || errno == EACCES);
		map = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, mem, 0);
		assert(map != MAP_FAILED && *map == 987);
		assert(munmap(map, 4096) == 0);
	} else {
		assert(*map == 987);
		assert(mprotect(map, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
		assert(munmap(map, 4096) == 0);
	}
	int efd = eventfd(1, EFD_CLOEXEC), ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 0xabcdef0012345678ULL};
	assert(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0);
	ev.data.u64 = 0;
	assert(epoll_pwait(ep, &ev, 1, 1000, NULL) == 1 && ev.data.u64 == 0xabcdef0012345678ULL);
	eventfd_t count;
	assert(eventfd_read(efd, &count) == 0 && count == 1);
	close(mem);
	close(ep);
	close(efd);
	close(pair[0]);
	close(pair[1]);
}

static void overlay(void) {
	const char *link = "/usr/share/craft64-test/link";
	errno = 0;
	assert(open(link, O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
	int fd = open(link, O_RDONLY);
	char text[7];
	assert(fd >= 0 && read(fd, text, sizeof(text)) == sizeof(text));
	assert(!memcmp(text, "overlay", sizeof(text)));
	close(fd);
	struct stat st;
	assert(lstat(link, &st) == 0 && S_ISLNK(st.st_mode));
	assert(stat(link, &st) == 0 && st.st_size == 7);
}

static void loader_reservations(void) {
	/* An unrelated mapping advances the ordinary cursor between DSO loads.
		The next unhinted reservation should still reuse the first gap. */
	const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_DENYWRITE;
	const size_t len = 3u * 65536u;
	void *first = mmap(NULL, len, PROT_NONE, flags, -1, 0);
	void *second = mmap(NULL, len, PROT_NONE, flags, -1, 0);
	assert(first != MAP_FAILED && second != MAP_FAILED && first != second);
	unsigned char *guard =
		mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(guard != MAP_FAILED);
	guard[0] = 73;
	assert(munmap(first, len) == 0);
	assert(munmap(second, len) == 0);
	assert(mmap(second, len, PROT_NONE, flags, -1, 0) == second);
	assert(mmap(NULL, len, PROT_NONE, flags, -1, 0) == first);
	assert(guard[0] == 73);
	assert(munmap(first, len) == 0 && munmap(second, len) == 0);
	assert(munmap(guard, 4096) == 0);
}

static void sparse_gaps(void) {
	const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
	const size_t page = 4096;
	char *base = mmap(NULL, 14 * page, PROT_NONE, flags, -1, 0);
	assert(base != MAP_FAILED);
	/* Leave gaps of two, one, three and three pages. A resident page
		inside the first three-page gap must still block placement. */
	assert(munmap(base + page, 2 * page) == 0);
	assert(munmap(base + 4 * page, page) == 0);
	assert(munmap(base + 6 * page, 3 * page) == 0);
	assert(munmap(base + 10 * page, 3 * page) == 0);
	char *guard = mmap(base + 7 * page, page, PROT_READ | PROT_WRITE, flags, -1, 0);
	assert(guard == base + 7 * page);
	guard[0] = 31;
	assert(mmap(base, 3 * page, PROT_NONE, flags, -1, 0) == base + 10 * page);
	assert(guard[0] == 31);
	assert(munmap(guard, page) == 0);
	assert(mmap(base, 3 * page, PROT_NONE, flags, -1, 0) == base + 6 * page);
	assert(munmap(base, 14 * page) == 0);
}

static void sparse_memory(void) {
	size_t size = (size_t)16 << 30;
	char *base = mmap(NULL, size, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert(base != MAP_FAILED);
	char *middle = base + size / 2;
	assert(mprotect(middle, 8192, PROT_READ | PROT_WRITE) == 0);
	middle[0] = 42;
	assert(mprotect(middle, 8192, PROT_NONE) == 0);
	assert(mprotect(middle - 4096, 16384, PROT_READ | PROT_WRITE) == 0);
	assert(middle[0] == 42 && middle[-1] == 0);
	assert(madvise(middle - 8192, 24576, MADV_DONTNEED) == 0 && middle[0] == 0);
	assert(mremap(base, 8192, 4096, 0) == base);
	assert(mprotect(base + 4096, 4096, PROT_READ) == -1 && errno == ENOMEM);
	assert(munmap(base + 4096, 4096) == 0);
	assert(mprotect(base + 4096, 4096, PROT_READ) == -1 && errno == ENOMEM);
	assert(munmap(base, size) == 0);
}

static void proc_descriptors(void) {
	int fd = open("proc-file", O_RDWR | O_CREAT | O_EXCL, 0600);
	assert(fd >= 0 && dup2(fd, 190) == 190 && close(fd) == 0);
	DIR *dir = opendir("/proc/self/fd");
	assert(dir);
	struct dirent *entry;
	int found = 0;
	while ((entry = readdir(dir))) {
		if (entry->d_name[0] == '.')
			continue;
		int slot = atoi(entry->d_name);
		assert(fcntl(slot, F_GETFD) >= 0);
		found += slot == 190;
	}
	assert(found == 1);
	char path[256];
	assert(readlinkat(dirfd(dir), "190", path, sizeof(path)) > 0);
	assert(readlink("/proc/self/fd/190", path, sizeof(path)) > 0);
	struct stat st, target;
	assert(fstat(190, &st) == 0 && fstatat(dirfd(dir), "190", &target, 0) == 0);
	assert(st.st_dev == target.st_dev && st.st_ino == target.st_ino);
#ifdef SYS_openat2
	/* Only the final symlink may be opened. An absolute rewrite through
		/proc/self would introduce an extra symlink and fail with ELOOP. */
	struct open_how how = {.flags = O_PATH | O_NOFOLLOW, .resolve = RESOLVE_NO_SYMLINKS};
	int link = (int)syscall(SYS_openat2, dirfd(dir), "190", &how, sizeof(how));
	if (link < 0)
		assert(errno == ENOSYS);
	else {
		assert(fstat(link, &st) == 0 && S_ISLNK(st.st_mode));
		assert(close(link) == 0);
	}
#endif
	assert(closedir(dir) == 0 && close(190) == 0);
}

static void restartable_sequence(void) {
	struct rseq *area = (struct rseq *)((char *)__builtin_thread_pointer() + __rseq_offset);
	assert(__rseq_size && area->cpu_id < (uint32_t)INT32_MAX);
	assert(syscall(SYS_rseq, area, sizeof(*area), 0, RSEQ_SIG) == -1 && errno == EBUSY);
	struct rseq_cs cs = {0};
	unsigned aborted;
	/* craft64 preempts a guest thread only at scheduling-slice boundaries,
		every 2^22 instructions. Eight million iterations span a boundary. */
	__asm__ volatile(
		"adr x9, 1f\n"
		"adr x10, 3f\n"
		"sub x10, x10, x9\n"
		"stp x9, x10, [%[cs], #8]\n"
		"adr x9, 4f\n"
		"str x9, [%[cs], #24]\n"
		"mov w9, #0x1200\n"
		"movk w9, #0x7a, lsl #16\n"
		"1: str %[cs], [%[area], #8]\n"
		"2: subs w9, w9, #1\n"
		"b.ne 2b\n"
		"3: mov %w[out], #0\n"
		"b 5f\n"
		".word 0xd428bc00\n"
		"4: mov %w[out], #1\n"
		"5:" : [out] "=r"(aborted) : [cs] "r"(&cs), [area] "r"(area) : "x9", "x10", "cc", "memory");
	assert(aborted && area->rseq_cs == 0);
}

static void notifications(void) {
	int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0 && errno == EMFILE) {
		/* The host per-user watch-instance quota can be exhausted. */
		assert(inotify_rm_watch(-1, 0) == -1 && errno == EBADF);
		return;
	}
	assert(fd >= 0);
	int wd = inotify_add_watch(fd, ".", IN_CREATE);
	assert(wd >= 0);
	int file = open("notification", O_CREAT | O_EXCL | O_WRONLY, 0600);
	assert(file >= 0 && close(file) == 0);
	_Alignas(struct inotify_event) char bytes[256];
	assert(read(fd, bytes, sizeof(bytes)) >= (ssize_t)sizeof(struct inotify_event));
	const struct inotify_event *event = (const struct inotify_event *)bytes;
	assert(event->wd == wd && (event->mask & IN_CREATE) && !strcmp(event->name, "notification"));
	assert(inotify_rm_watch(fd, wd) == 0 && close(fd) == 0);
}

static void sysv_memory(void) {
	int id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
	assert(id >= 0);
	char *first = shmat(id, NULL, 0);
	const char *second = shmat(id, NULL, SHM_RDONLY);
	assert(first != (void *)-1 && second != (void *)-1);
	assert(shmctl(id, IPC_RMID, NULL) == 0);
	first[4096] = 42;
	assert(second[4096] == 42);
	assert(munmap(first, 4096) == 0);
	assert(shmdt(first) == 0 && shmdt(second) == 0);
}

static void breakpoint(int sig, siginfo_t *info, void *opaque) {
	ucontext_t *context = opaque;
	assert(sig == SIGTRAP && info->si_code == TRAP_BRKPT);
	assert((uintptr_t)info->si_addr == context->uc_mcontext.pc);
	context->uc_mcontext.pc += 4;
	delivered = sig;
}

static void signal_info(void) {
	struct sigaction trap = {.sa_sigaction = breakpoint, .sa_flags = SA_SIGINFO};
	sigemptyset(&trap.sa_mask);
	assert(sigaction(SIGTRAP, &trap, NULL) == 0);
	__asm__ volatile("brk #7");
	assert(delivered == SIGTRAP);

	sigset_t set, old;
	sigemptyset(&set);
	sigaddset(&set, SIGRTMIN);
	assert(pthread_sigmask(SIG_BLOCK, &set, &old) == 0);
	siginfo_t info = {.si_signo = SIGRTMIN, .si_code = SI_QUEUE};
	for (int i = 0; i < 2; ++i) {
		info.si_value.sival_int = i + 123;
		assert(syscall(SYS_rt_tgsigqueueinfo, getpid(), gettid(), SIGRTMIN, &info) == 0);
	}
	for (int i = 0; i < 2; ++i) {
		struct timespec zero = {0};
		assert(sigtimedwait(&set, &info, &zero) == SIGRTMIN);
		assert(info.si_code == SI_QUEUE && info.si_value.sival_int == i + 123);
	}
	assert(pthread_sigmask(SIG_SETMASK, &old, NULL) == 0);
}

static void exec_by_fd(void) {
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		int src = open("/proc/self/exe", O_RDONLY);
		int dst = memfd_create("guest-image", MFD_CLOEXEC);
		struct stat st;
		assert(src >= 0 && dst >= 0 && fstat(src, &st) == 0);
		assert(sendfile(dst, src, NULL, (size_t)st.st_size) == st.st_size);
		char *args[] = {"guest-memfd", "fd-child", NULL};
		execveat(dst, "", args, environ, AT_EMPTY_PATH);
		_exit(111);
	}
	int status;
	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 17);
}

static void exec_shebang_by_fd(void) {
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		char exe[240];
		ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
		assert(n > 0 && (size_t)n < sizeof(exe));
		exe[n] = '\0';
		char script[320];
		int len = snprintf(script, sizeof(script), "#!%s fd-shebang\n# trigger body\n", exe);
		assert(len > 0 && (size_t)len < sizeof(script));
		int dst = memfd_create("guest-trigger", MFD_CLOEXEC);
		assert(dst >= 0);
		assert(write(dst, script, (size_t)len) == len);
		assert(fchmod(dst, 0755) == 0);
		char *args[] = {"trigger-arg0", "trigger-arg1", NULL};
		execveat(dst, "", args, environ, AT_EMPTY_PATH);
		_exit(112);
	}
	int status;
	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 19);
}

struct map_stress {
	_Atomic int stop;
	uint64_t acc;
};

static void *map_spinner(void *arg) {
	struct map_stress *s = arg;
	uint64_t x = 1;
	while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
		for (int i = 0; i < 4096; ++i)
			x = x * UINT64_C(6364136223846793005) + 1;
	}
	s->acc = x;
	return NULL;
}

struct smc_state {
	uint32_t (*fn)(void);
	_Atomic int stage;
	uint32_t first, second;
};

static void *smc_runner(void *arg) {
	struct smc_state *s = arg;
	while (atomic_load_explicit(&s->stage, memory_order_acquire) < 1) {
	}
	__asm__ volatile("isb" ::: "memory");
	s->first = s->fn();
	atomic_store_explicit(&s->stage, 2, memory_order_release);
	while (atomic_load_explicit(&s->stage, memory_order_acquire) < 3) {
	}
	__asm__ volatile("isb" ::: "memory");
	s->second = s->fn();
	return NULL;
}

static void parallel_stress(void) {
	/* 1. Exercise concurrent mmap/mprotect/munmap while workers execute native loops. */
	struct map_stress st[2] = {{0}, {0}};
	pthread_t workers[2];
	for (int i = 0; i < 2; ++i)
		assert(pthread_create(&workers[i], NULL, map_spinner, &st[i]) == 0);
	for (int round = 0; round < 32; ++round) {
		void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(p != MAP_FAILED);
		((unsigned char *)p)[0] = (unsigned char)round;
		assert(mprotect(p, 8192, PROT_READ) == 0);
		assert(((unsigned char *)p)[0] == (unsigned char)round);
		assert(munmap(p, 8192) == 0);
	}
	for (int i = 0; i < 2; ++i)
		atomic_store_explicit(&st[i].stop, 1, memory_order_release);
	for (int i = 0; i < 2; ++i) {
		assert(pthread_join(workers[i], NULL) == 0);
		assert(st[i].acc != 0);
	}

	/* 2. Cross-thread code publication via dual RW/RX memfd aliases + cache maintenance. */
	int fd = memfd_create("smc-alias", MFD_CLOEXEC);
	assert(fd >= 0 && ftruncate(fd, 4096) == 0);
	uint32_t *rw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	uint32_t *rx = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
	assert(rw != MAP_FAILED && rx != MAP_FAILED);
	rw[0] = 0x52800220u; /* mov w0, #17 */
	rw[1] = 0xd65f03c0u; /* ret */
	__asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %1\n dsb ish\n isb" :: "r"(rw), "r"(rx) : "memory");
	struct smc_state smc = {.fn = (uint32_t (*)(void))(uintptr_t)rx};
	pthread_t runner;
	assert(pthread_create(&runner, NULL, smc_runner, &smc) == 0);
	atomic_store_explicit(&smc.stage, 1, memory_order_release);
	while (atomic_load_explicit(&smc.stage, memory_order_acquire) < 2) {
	}
	rw[0] = 0x52800540u; /* mov w0, #42 */
	__asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %1\n dsb ish\n isb" :: "r"(rw), "r"(rx) : "memory");
	atomic_store_explicit(&smc.stage, 3, memory_order_release);
	assert(pthread_join(runner, NULL) == 0);
	assert(smc.first == 17 && smc.second == 42);
	assert(munmap(rx, 4096) == 0 && munmap(rw, 4096) == 0 && close(fd) == 0);
}

static void proc_identity(const char *argv0) {
	char comm[32] = {0};
	int fd = open("/proc/self/comm", O_RDONLY);
	assert(fd >= 0);
	ssize_t n = read(fd, comm, sizeof(comm) - 1);
	close(fd);
	assert(n > 0 && strncmp(comm, "desktop", 7) == 0);
	assert(prctl(PR_SET_NAME, "guest-comm", 0, 0, 0) == 0);
	char got[16] = {0};
	assert(prctl(PR_GET_NAME, got, 0, 0, 0) == 0 && strcmp(got, "guest-comm") == 0);
	assert(prctl(PR_SET_NAME, "desktop", 0, 0, 0) == 0);

	char cmd[512] = {0};
	fd = open("/proc/self/cmdline", O_RDONLY);
	assert(fd >= 0);
	n = read(fd, cmd, sizeof(cmd) - 1);
	close(fd);
	assert(n > 0 && strcmp(cmd, argv0) == 0);

	struct sched_param sp = {.sched_priority = -1};
	assert(sched_getscheduler(0) >= 0);
	assert(sched_getparam(0, &sp) == 0 && sp.sched_priority >= 0);

	int ready_pipe[2], done_pipe[2];
	assert(pipe2(ready_pipe, O_CLOEXEC) == 0 && pipe2(done_pipe, O_CLOEXEC) == 0);
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		assert(dup2(ready_pipe[1], 20) == 20 && dup2(done_pipe[0], 21) == 21);
		char *args[] = {"proc-peer-arg0", "peer-child", NULL};
		execve("/proc/self/exe", args, environ);
		_exit(112);
	}
	close(ready_pipe[1]);
	close(done_pipe[0]);
	char sig = 0;
	assert(read(ready_pipe[0], &sig, 1) == 1 && sig == 'R');
	char ppath[64], self_exe[512] = {0}, child_exe[512] = {0};
	ssize_t sn = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
	snprintf(ppath, sizeof(ppath), "/proc/%d/exe", (int)child);
	ssize_t cn = readlink(ppath, child_exe, sizeof(child_exe) - 1);
	assert(sn > 0 && cn == sn && memcmp(self_exe, child_exe, (size_t)sn) == 0);
	snprintf(ppath, sizeof(ppath), "/proc/%d/cmdline", (int)child);
	fd = open(ppath, O_RDONLY);
	assert(fd >= 0);
	memset(cmd, 0, sizeof(cmd));
	n = read(fd, cmd, sizeof(cmd) - 1);
	close(fd);
	assert(n > 0 && strcmp(cmd, "proc-peer-arg0") == 0);
	assert(strcmp(cmd + strlen(cmd) + 1, "peer-child") == 0);
	assert(write(done_pipe[1], "G", 1) == 1);
	close(ready_pipe[0]);
	close(done_pipe[1]);
	int status = 0;
	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 29);
}

static void futex_permissions(void) {
	int *word = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(word != MAP_FAILED);
	int first = 0;
	int op = FUTEX_OP(FUTEX_OP_SET, 7, FUTEX_OP_CMP_EQ, 0);
	assert(syscall(SYS_futex, &first, FUTEX_WAKE_OP_PRIVATE, 1, 1, word, op) == -1 && errno == EFAULT);
	assert(syscall(SYS_futex, word, FUTEX_TRYLOCK_PI_PRIVATE, 0, 0, NULL, 0) == -1 && errno == EFAULT);
	assert(*word == 0);
	assert(mprotect(word, 4096, PROT_READ | PROT_WRITE) == 0);
	assert(syscall(SYS_futex, &first, FUTEX_WAKE_OP_PRIVATE, 1, 1, word, op) == 0 && *word == 7);
	assert(munmap(word, 4096) == 0);
}

static void demand_private_and_vdso(void) {
	/* Verify AArch64 vDSO ELF is advertised via AT_SYSINFO_EHDR and listed in /proc/self/maps. */
	unsigned long ehdr = getauxval(AT_SYSINFO_EHDR);
	assert(ehdr != 0);
	assert(memcmp((const void *)ehdr, "\x7f" "ELF", 4) == 0);
	struct timespec t0, t1;
	assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
	assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);
	assert(t1.tv_sec > t0.tv_sec || (t1.tv_sec == t0.tv_sec && t1.tv_nsec >= t0.tv_nsec));
	int mfd = open("/proc/self/maps", O_RDONLY);
	assert(mfd >= 0);
	char mbuf[8192] = {0};
	ssize_t mn = read(mfd, mbuf, sizeof(mbuf) - 1);
	close(mfd);
	assert(mn > 0 && strstr(mbuf, "[vdso]") != NULL);

	/* Verify /proc/cpuinfo reports AArch64 CPU identity & features rather than host ISA. */
	int cfd = open("/proc/cpuinfo", O_RDONLY);
	assert(cfd >= 0);
	char cbuf[4096] = {0};
	ssize_t cn = read(cfd, cbuf, sizeof(cbuf) - 1);
	close(cfd);
	assert(cn > 0 && strstr(cbuf, "CPU implementer\t: 0x41") != NULL);
	assert(strstr(cbuf, "CPU architecture: 8") != NULL);
	assert(strstr(cbuf, "CPU part\t: 0xd40") != NULL);
	assert(strstr(cbuf, "Features\t: fp asimd") != NULL);
	assert(strstr(cbuf, "rv64") == NULL);
	int pdir = open("/proc", O_RDONLY | O_DIRECTORY);
	assert(pdir >= 0);
	int cfd2 = openat(pdir, "cpuinfo", O_RDONLY);
	assert(cfd2 >= 0);
	char cbuf2[512] = {0};
	ssize_t cn2 = read(cfd2, cbuf2, sizeof(cbuf2) - 1);
	close(cfd2);
	close(pdir);
	assert(cn2 > 0 && strstr(cbuf2, "CPU implementer\t: 0x41") != NULL);

	/* Verify DCZID_EL0 advertises 64-byte DC ZVA (BS=4, DZP=0) and DC ZVA zeroes 64 bytes. */
	uint64_t dczid = 0;
	__asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
	assert((dczid & 0x1fu) == 4u);
	_Alignas(64) uint8_t zva_buf[192];
	memset(zva_buf, 0xa5, sizeof(zva_buf));
	__asm__ volatile("dc zva, %0" :: "r"(zva_buf + 64) : "memory");
	for (size_t i = 0; i < 64; ++i)
		assert(zva_buf[i] == 0xa5 && zva_buf[128 + i] == 0xa5);
	for (size_t i = 0; i < 64; ++i)
		assert(zva_buf[64 + i] == 0);

	/* Verify waitid(P_PIDFD, guest_pidfd, ...) translates the guest pidfd to its host fd. */
	pid_t wchild = fork();
	assert(wchild >= 0);
	if (!wchild)
		_exit(53);
	int pfd = (int)syscall(SYS_pidfd_open, wchild, 0);
	if (pfd >= 0) {
		/* Move pidfd to a high guest fd unlikely to collide with the host fd number. */
		int hpfd = dup2(pfd, 47);
		assert(hpfd == 47);
		close(pfd);
		siginfo_t si;
		memset(&si, 0, sizeof(si));
		int wrc = (int)syscall(SYS_waitid, 3 /* P_PIDFD */, hpfd, &si, WEXITED, NULL);
		assert(wrc == 0 && si.si_pid == wchild && si.si_status == 53);
		close(hpfd);
	} else {
		int wst = 0;
		assert(waitpid(wchild, &wst, 0) == wchild && WIFEXITED(wst) && WEXITSTATUS(wst) == 53);
	}

	/* Demand-paged MAP_PRIVATE file mapping + fork() preservation + mprotect(PROT_WRITE) COW. */
	int fd = memfd_create("priv-file", MFD_CLOEXEC);
	assert(fd >= 0);
	char pattern[8192];
	for (size_t i = 0; i < sizeof(pattern); ++i)
		pattern[i] = (char)((i * 37u + 11u) & 0xffu);
	assert(pwrite(fd, pattern, sizeof(pattern), 0) == (ssize_t)sizeof(pattern));
	char readback[8192];
	assert(pread(fd, readback, sizeof(readback), 0) == (ssize_t)sizeof(readback));
	assert(memcmp(readback, pattern, sizeof(pattern)) == 0);
	uint8_t *map = mmap(NULL, sizeof(pattern), PROT_READ, MAP_PRIVATE, fd, 0);
	assert(map != MAP_FAILED);
	assert(memcmp(map, pattern, sizeof(pattern)) == 0);
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		assert(memcmp(map, pattern, sizeof(pattern)) == 0);
		assert(mprotect(map, 4096, PROT_READ | PROT_WRITE) == 0);
		map[0] ^= 0xffu;
		_exit(map[0] == (uint8_t)(pattern[0] ^ 0xffu) ? 41 : 1);
	}
	int status = 0;
	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 41);
	/* Parent mapping and backing file remain untouched after child COW write. */
	assert(map[0] == (uint8_t)pattern[0]);
	assert(mprotect(map, 4096, PROT_READ | PROT_WRITE) == 0);
	map[1] ^= 0x5au;
	assert(map[1] == (uint8_t)(pattern[1] ^ 0x5au));
	char byte1 = 0;
	assert(pread(fd, &byte1, 1, 1) == 1 && byte1 == pattern[1]);
	assert(munmap(map, sizeof(pattern)) == 0);
	close(fd);
}

static volatile uint64_t abi_fault_esr;
static void *volatile abi_fault_page;
static volatile int abi_altstack_flags_in_handler;

static void esr_segv_handler(int sig, siginfo_t *info, void *uctx) {
	(void)sig;
	(void)info;
	stack_t cur_ss = {0};
	if (sigaltstack(NULL, &cur_ss) == 0)
		abi_altstack_flags_in_handler = cur_ss.ss_flags;
	ucontext_t *uc = (ucontext_t *)uctx;
	const uint8_t *p = uc->uc_mcontext.__reserved;
	const uint8_t *end = p + sizeof(uc->uc_mcontext.__reserved);
	while (p + 8 <= end) {
		uint32_t magic = 0, sz = 0;
		memcpy(&magic, p, 4);
		memcpy(&sz, p + 4, 4);
		if (!magic || !sz)
			break;
		if (magic == 0x45535201u && sz >= 16u && p + 16 <= end) {
			uint64_t esr = 0;
			memcpy(&esr, p + 8, 8);
			abi_fault_esr = esr;
			break;
		}
		if (sz < 8u || (sz & 15u) || p + sz > end)
			break;
		p += sz;
	}
	if (abi_fault_page)
		(void)mprotect((void *)abi_fault_page, 4096, PROT_READ | PROT_WRITE);
}

struct abi_robust_node {
	struct robust_list_head head;
	struct robust_list list;
	_Atomic uint32_t futex;
};

static void *robust_owner_worker(void *arg) {
	struct abi_robust_node *node = (struct abi_robust_node *)arg;
	node->head = (struct robust_list_head){
		.list = {.next = &node->list},
		.futex_offset = (long)(offsetof(struct abi_robust_node, futex) -
								offsetof(struct abi_robust_node, list)),
		.list_op_pending = NULL,
	};
	node->list.next = &node->head.list;
	pid_t tid = (pid_t)syscall(SYS_gettid);
	atomic_store(&node->futex, (uint32_t)tid);
	assert(syscall(SYS_set_robust_list, &node->head, sizeof(node->head)) == 0);
	return NULL;
}

static void linux_abi_regressions(void) {
	/* 1. mmap: MAP_SHARED|MAP_ANONYMOUS across fork, MAP_SHARED_VALIDATE, PROT_BTI, PROT_SEM, MAP_HUGETLB. */
	uint32_t *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	assert(sh != MAP_FAILED);
	*sh = 0x11223344u;
	pid_t fp = fork();
	assert(fp >= 0);
	if (fp == 0) {
		assert(*sh == 0x11223344u);
		*sh = 0x55667788u;
		_exit(0);
	}
	int st = 0;
	assert(waitpid(fp, &st, 0) == fp && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(*sh == 0x55667788u);
	assert(madvise(sh, 4096, MADV_DONTNEED) == 0);
	assert(*sh == 0x55667788u);
	assert(munmap(sh, 4096) == 0);

	errno = 0;
	long anon_sv = syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
							0x03 /* MAP_SHARED_VALIDATE */ | MAP_ANONYMOUS, -1, 0);
	assert(anon_sv == -1 && errno == EINVAL);
	int sv_fd = (int)syscall(SYS_memfd_create, "sv-test", MFD_CLOEXEC);
	assert(sv_fd >= 0 && ftruncate(sv_fd, 4096) == 0);
	void *sv = (void *)syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE | 0x08 | 0x10,
								0x03 /* MAP_SHARED_VALIDATE */, sv_fd, 0);
	assert(sv != MAP_FAILED);
	assert(munmap(sv, 4096) == 0);
	errno = 0;
	long bad_sv = syscall(SYS_mmap, NULL, 4096, PROT_READ, 0x03 | 0x200000, sv_fd, 0);
	assert(bad_sv == -1 && errno == EOPNOTSUPP);
	errno = 0;
	long sync_sv = syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE, 0x03 | 0x80000 /* MAP_SYNC */, sv_fd, 0);
	assert(sync_sv == -1 && errno == EOPNOTSUPP);
	close(sv_fd);
	errno = 0;
	long huge = syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
	assert(huge == -1 && errno == ENOMEM);

	/* 2. madvise: MADV_DONTNEED_LOCKED (24), MADV_WIPEONFORK (18), MADV_DONTFORK (10), brk heap. */
	uint8_t *mp = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(mp != MAP_FAILED);
	memset(mp, 0x5a, 8192);
	assert(madvise(mp, 4096, 24 /* MADV_DONTNEED_LOCKED */) == 0);
	assert(mp[0] == 0 && mp[4095] == 0 && mp[4096] == 0x5a);
	memset(mp, 0xaa, 4096);
	assert(madvise(mp, 4096, 18 /* MADV_WIPEONFORK */) == 0);
	assert(madvise(mp + 4096, 4096, 10 /* MADV_DONTFORK */) == 0);
	fp = fork();
	assert(fp >= 0);
	if (fp == 0) {
		assert(mp[0] == 0 && mp[4095] == 0);
		unsigned char vec = 0;
		errno = 0;
		assert(mincore(mp + 4096, 4096, &vec) == -1 && errno == ENOMEM);
		_exit(0);
	}
	assert(waitpid(fp, &st, 0) == fp && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(mp[0] == 0xaa && mp[4096] == 0x5a);
	assert(munmap(mp, 8192) == 0);

	/* 3. mremap MREMAP_DONTUNMAP + PROT_NONE + pkey_mprotect(-1). */
	uint8_t *mr = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(mr != MAP_FAILED);
	memcpy(mr, "MREMAP!", 7);
	uint8_t *mr2 = (uint8_t *)syscall(SYS_mremap, mr, 4096, 4096, MREMAP_MAYMOVE | 4 /* MREMAP_DONTUNMAP */);
	assert(mr2 != MAP_FAILED && mr2 != mr);
	assert(memcmp(mr2, "MREMAP!", 7) == 0 && mr[0] == 0);
	assert(mprotect(mr2, 4096, PROT_NONE) == 0);
	uint8_t *mr3 = (uint8_t *)syscall(SYS_mremap, mr2, 4096, 8192, MREMAP_MAYMOVE);
	assert(mr3 != MAP_FAILED);
	assert(syscall(288 /* pkey_mprotect */, mr3, 8192, PROT_READ | PROT_WRITE, -1) == 0);
	assert(memcmp(mr3, "MREMAP!", 7) == 0);
	assert(munmap(mr, 4096) == 0 && munmap(mr3, 8192) == 0);

	/* 4. semctl struct semid_ds (88B ABI, no overflow) + IPC_INFO + IPC_64. */
	int semid = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600);
	assert(semid >= 0);
	struct {
		struct semid_ds ds;
		uint64_t canary[4];
	} sem_box;
	memset(&sem_box, 0, sizeof(sem_box));
	for (int i = 0; i < 4; ++i)
		sem_box.canary[i] = UINT64_C(0xdeadbeefcafebabe);
	assert(semctl(semid, 0, IPC_STAT, &sem_box.ds) == 0);
	assert(sem_box.ds.sem_nsems == 3);
	for (int i = 0; i < 4; ++i)
		assert(sem_box.canary[i] == UINT64_C(0xdeadbeefcafebabe));
	struct seminfo sinfo = {0};
	assert(semctl(semid, 0, IPC_INFO, &sinfo) >= 0);
	assert(semctl(semid, 0, IPC_RMID) == 0);

	/* 5. vmsplice write-end & read-end (zero UAF corruption). */
	int vpipe[2];
	assert(pipe2(vpipe, O_CLOEXEC) == 0);
	char vtx[64] = "vmsplice-integrity-payload-0123456789";
	struct iovec viov_w = {.iov_base = vtx, .iov_len = strlen(vtx)};
	assert(vmsplice(vpipe[1], &viov_w, 1, 0) == (ssize_t)strlen(vtx));
	char vrx[64] = {0};
	struct iovec viov_r = {.iov_base = vrx, .iov_len = strlen(vtx)};
	assert(vmsplice(vpipe[0], &viov_r, 1, 0) == (ssize_t)strlen(vtx));
	assert(strcmp(vrx, vtx) == 0);

	/* 6. ppoll multi-fd with invalid fd must return immediately with POLLNVAL (never hang). */
	struct pollfd pfds[2] = {
		{.fd = vpipe[0], .events = POLLIN},
		{.fd = 777, .events = POLLIN},
	};
	assert(ppoll(pfds, 2, NULL, NULL) == 1);
	assert(pfds[0].revents == 0 && pfds[1].revents == POLLNVAL);
	close(vpipe[0]);
	close(vpipe[1]);

	/* 7. /proc/self/auxv & prctl(PR_GET_AUXV) match AArch64 AT_PAGESZ == 4096. */
	uint64_t aux_file[64] = {0}, aux_prctl[64] = {0};
	int afd = open("/proc/self/auxv", O_RDONLY | O_CLOEXEC);
	assert(afd >= 0);
	ssize_t an = read(afd, aux_file, sizeof(aux_file));
	close(afd);
	assert(an >= 16 && (an % 16) == 0);
	long pn = prctl(0x41555856 /* PR_GET_AUXV */, aux_prctl, sizeof(aux_prctl), 0, 0);
	assert(pn == an && memcmp(aux_file, aux_prctl, (size_t)an) == 0);
	int saw_pagesz = 0;
	for (ssize_t i = 0; i + 16 <= an; i += 16) {
		if (aux_file[i / 8] == AT_PAGESZ) {
			assert(aux_file[i / 8 + 1] == 4096u);
			saw_pagesz = 1;
		}
	}
	assert(saw_pagesz);

	/* 8. /proc/self/fd works after fork(), pipe2 rejects AArch64 O_LARGEFILE, vfs bad fd returns EBADF,
		fanotify_mark(NULL) does not crash, capget(NULL) fills version, PR_SET_MDWE emulated. */
	int bad_pipe[2] = {-1, -1};
	errno = 0;
	assert(syscall(SYS_pipe2, bad_pipe, 0x20000 /* AArch64 O_LARGEFILE */) == -1 && errno == EINVAL);
	errno = 0;
	assert(ioctl(999, 0xdeadbeefUL, 0) == -1 && errno == EBADF);
	errno = 0;
	assert(fcntl(999, 999, 0) == -1 && errno == EBADF);
	errno = 0;
	assert(syscall(SYS_fanotify_mark, 999, 1, 1, AT_FDCWD, NULL) == -1 && errno == EBADF);

	struct __user_cap_header_struct ch = {.version = 0, .pid = 0};
	assert(syscall(SYS_capget, &ch, NULL) == 0);
	assert(ch.version == _LINUX_CAPABILITY_VERSION_3);

	fp = fork();
	assert(fp >= 0);
	if (fp == 0) {
		int pfd_dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		assert(pfd_dir >= 0);
		int probe_pipe[2];
		assert(pipe2(probe_pipe, O_CLOEXEC) == 0);
		char num[16];
		snprintf(num, sizeof(num), "%d", probe_pipe[1]);
		int duped = openat(pfd_dir, num, O_WRONLY | O_CLOEXEC);
		assert(duped >= 0);
		assert(write(duped, "Z", 1) == 1);
		char ch_rx = 0;
		assert(read(probe_pipe[0], &ch_rx, 1) == 1 && ch_rx == 'Z');
		close(duped);
		close(probe_pipe[0]);
		close(probe_pipe[1]);
		close(pfd_dir);
		/* Emulated PR_SET_MDWE must refuse RWX mmap without breaking JIT execution. */
		assert(prctl(65 /* PR_SET_MDWE */, 1, 0, 0, 0) == 0);
		assert(prctl(66 /* PR_GET_MDWE */, 0, 0, 0, 0) == 1);
		errno = 0;
		assert(mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED &&
				errno == EACCES);
		_exit(0);
	}
	assert(waitpid(fp, &st, 0) == fp && WIFEXITED(st) && WEXITSTATUS(st) == 0);

	/* 9. Sparse futex (untouched 8 MiB private anonymous mapping) must not EFAULT. */
	uint32_t *sp_futex = mmap(NULL, 8u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(sp_futex != MAP_FAILED);
	assert(syscall(SYS_futex, sp_futex + 1024, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0) == 0);
	assert(munmap(sp_futex, 8u << 20) == 0);

	/* 10. Robust list exit processing sets FUTEX_OWNER_DIED. */
	struct abi_robust_node rnode = {0};
	pthread_t rth;
	assert(pthread_create(&rth, NULL, robust_owner_worker, &rnode) == 0);
	assert(pthread_join(rth, NULL) == 0);
	assert((atomic_load(&rnode.futex) & FUTEX_OWNER_DIED) != 0);

	/* 11. SA_RESTART transparently restarts read() interrupted by a signal. */
	int rpipe[2];
	assert(pipe2(rpipe, O_CLOEXEC) == 0);
	struct sigaction sa_rst = {0}, old_rst = {0};
	sa_rst.sa_handler = signal_handler;
	sa_rst.sa_flags = SA_RESTART;
	assert(sigemptyset(&sa_rst.sa_mask) == 0);
	assert(sigaction(SIGUSR1, &sa_rst, &old_rst) == 0);
	delivered = 0;
	fp = fork();
	assert(fp >= 0);
	if (fp == 0) {
		close(rpipe[0]);
		struct timespec d = {.tv_sec = 0, .tv_nsec = 20000000};
		nanosleep(&d, NULL);
		(void)kill(getppid(), SIGUSR1);
		nanosleep(&d, NULL);
		assert(write(rpipe[1], "OK", 2) == 2);
		close(rpipe[1]);
		_exit(0);
	}
	close(rpipe[1]);
	char rok[2] = {0};
	assert(read(rpipe[0], rok, 2) == 2 && rok[0] == 'O' && rok[1] == 'K');
	assert(delivered == SIGUSR1);
	close(rpipe[0]);
	assert(waitpid(fp, &st, 0) == fp && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	assert(sigaction(SIGUSR1, &old_rst, NULL) == 0);

	/* 12. esr_context (ESR_MAGIC + WnR bit 6) & sigaltstack(SS_AUTODISARM). */
	void *alt_mem = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *ro_page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(alt_mem != MAP_FAILED && ro_page != MAP_FAILED);
	stack_t ss_new = {.ss_sp = alt_mem, .ss_size = 65536, .ss_flags = (int)0x80000000u /* SS_AUTODISARM */};
	stack_t ss_old = {0};
	assert(sigaltstack(&ss_new, &ss_old) == 0);
	struct sigaction sa_esr = {0}, old_segv = {0};
	sa_esr.sa_sigaction = esr_segv_handler;
	sa_esr.sa_flags = SA_SIGINFO | SA_ONSTACK;
	assert(sigemptyset(&sa_esr.sa_mask) == 0);
	assert(sigaction(SIGSEGV, &sa_esr, &old_segv) == 0);
	abi_fault_esr = 0;
	abi_fault_page = ro_page;
	abi_altstack_flags_in_handler = 0;
	*(volatile uint32_t *)ro_page = 0x12345678u;
	assert(*(volatile uint32_t *)ro_page == 0x12345678u);
	assert((abi_fault_esr & (UINT64_C(1) << 6)) != 0); /* WnR == 1 for write fault */
	assert((abi_altstack_flags_in_handler & SS_DISABLE) != 0); /* disarmed inside handler */
	stack_t ss_after = {0};
	assert(sigaltstack(NULL, &ss_after) == 0);
	assert(ss_after.ss_sp == alt_mem && !(ss_after.ss_flags & SS_DISABLE)); /* re-armed on sigreturn */
	assert(sigaction(SIGSEGV, &old_segv, NULL) == 0);
	assert(sigaltstack(&ss_old, NULL) == 0);
	assert(munmap(ro_page, 4096) == 0 && munmap(alt_mem, 65536) == 0);
}

int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "peer-child")) {
		char b = 0;
		assert(write(20, "R", 1) == 1);
		assert(read(21, &b, 1) == 1 && b == 'G');
		return 29;
	}
	if (argc == 2 && !strcmp(argv[1], "child")) {
		assert(!strcmp(argv[0], "desktop-child"));
		assert(write(19, "x", 1) == 1);
		return 37;
	}
	if (argc == 2 && !strcmp(argv[1], "fd-child"))
		return strcmp(argv[0], "guest-memfd") ? 1 : 17;
	if (argc == 4 && !strcmp(argv[1], "fd-shebang")) {
		assert(!strcmp(argv[3], "trigger-arg1"));
		int sfd = open(argv[2], O_RDONLY);
		assert(sfd >= 0);
		char body[320] = {0};
		ssize_t rn = read(sfd, body, sizeof(body) - 1);
		close(sfd);
		assert(rn > 0 && strstr(body, "# trigger body") != NULL);
		return 19;
	}
	if (argc == 2 && !strcmp(argv[1], "overlay"))
		overlay();
	uint64_t before, after;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(before));
	struct timespec delay = {.tv_nsec = 1000000};
	assert(nanosleep(&delay, NULL) == 0);
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(after));
	assert(after - before >= 1000000);
	proc_descriptors();
	proc_identity(argv[0]);
	futex_permissions();
	demand_private_and_vdso();
	loader_reservations();
	sparse_gaps();
	sparse_memory();
	notifications();
	sysv_memory();
	signal_info();
	exec_by_fd();
	exec_shebang_by_fd();
	struct sigaction action = {.sa_handler = signal_handler};
	sigemptyset(&action.sa_mask);
	assert(sigaction(SIGUSR1, &action, NULL) == 0);
	assert(raise(SIGUSR1) == 0 && delivered == SIGUSR1);
	threads();
	parallel_stress();
	restartable_sequence();
	ipc();
	int pipefd[2];
	assert(pipe2(pipefd, O_CLOEXEC) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) {
		assert(dup2(pipefd[1], 19) == 19);
		char *args[] = {"desktop-child", "child", NULL};
		execve("/proc/self/exe", args, environ);
		_exit(111);
	}
	int status;
	assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 37);
	char b;
	assert(read(pipefd[0], &b, 1) == 1 && b == 'x');
#ifdef SYS_openat2
	{
		int rfd = open("root", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		assert(rfd >= 0);
		struct open_how how = {.flags = O_RDONLY | O_CLOEXEC, .resolve = RESOLVE_IN_ROOT};
		errno = 0;
		int fd1 = (int)syscall(SYS_openat2, rfd, "/usr/share/craft64-test/link", &how, sizeof(how));
		if (fd1 >= 0) {
			char buf[16] = {0};
			assert(read(fd1, buf, sizeof(buf)) == 7 && memcmp(buf, "overlay", 7) == 0);
			close(fd1);
			struct open_how beneath = {.flags = O_RDONLY | O_CLOEXEC, .resolve = RESOLVE_BENEATH};
			errno = 0;
			assert(syscall(SYS_openat2, rfd, "../desktop", &beneath, sizeof(beneath)) == -1 && errno == EXDEV);
			struct {
				struct open_how base;
				uint64_t extra;
			} big = {.base = how, .extra = 1};
			errno = 0;
			assert(syscall(SYS_openat2, rfd, "/lib/desktop-data", &big, sizeof(big)) == -1 && errno == E2BIG);
		} else {
			assert(errno == ENOSYS);
		}
		close(rfd);
	}
#endif
	{
		/* Untouched high-VA sparse demand-zero buffer (> 32 GiB) must materialize
			on recvmsg/read instead of failing with EFAULT in gather(). */
		size_t span = 16u * 1024u * 1024u;
		char *hi = mmap((void *)0x1000000000ULL, span, PROT_READ | PROT_WRITE,
						MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		assert(hi != MAP_FAILED);
		int sv[2];
		assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
		const char msg_in[] = "sparse-hi-va-mojo";
		assert(write(sv[0], msg_in, sizeof(msg_in) - 1) == (ssize_t)(sizeof(msg_in) - 1));
		struct iovec iov = {.iov_base = hi + 4096, .iov_len = sizeof(msg_in) - 1};
		struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};
		ssize_t rn = recvmsg(sv[1], &mh, 0);
		assert(rn == (ssize_t)(sizeof(msg_in) - 1));
		assert(memcmp(hi + 4096, msg_in, sizeof(msg_in) - 1) == 0);
		close(sv[0]);
		close(sv[1]);
		assert(munmap(hi, span) == 0);
	}
	{
		/* SIOCGIFCONF must enumerate host network interfaces (including lo)
			and support both length-query (ifc_buf == NULL) and buffer fill. */
		int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		assert(s >= 0);
		struct ifconf q = {.ifc_len = 0, .ifc_buf = NULL};
		assert(ioctl(s, SIOCGIFCONF, &q) == 0);
		assert(q.ifc_len >= (int)sizeof(struct ifreq));
		struct ifreq reqs[32];
		memset(reqs, 0, sizeof(reqs));
		struct ifconf z = {.ifc_len = 0, .ifc_req = reqs};
		assert(ioctl(s, SIOCGIFCONF, &z) == 0 && z.ifc_len == 0);
		struct ifconf ifc = {.ifc_len = (int)sizeof(reqs), .ifc_req = reqs};
		assert(ioctl(s, SIOCGIFCONF, &ifc) == 0);
		assert(ifc.ifc_len >= (int)sizeof(struct ifreq));
		int count = ifc.ifc_len / (int)sizeof(struct ifreq);
		int found_lo = 0;
		for (int i = 0; i < count; ++i) {
			if (strcmp(reqs[i].ifr_name, "lo") == 0) {
				found_lo = 1;
				struct ifreq hw;
				memset(&hw, 0, sizeof(hw));
				memcpy(hw.ifr_name, reqs[i].ifr_name, IFNAMSIZ);
				assert(ioctl(s, SIOCGIFHWADDR, &hw) == 0);
			}
		}
		assert(found_lo);
		/* SIOCSIF* ioctls must be forwarded to the kernel rather than rejected with ENOTTY. */
		struct ifreq bad;
		memset(&bad, 0, sizeof(bad));
		strcpy(bad.ifr_name, "c64_nosuchif0");
		bad.ifr_mtu = 1500;
		errno = 0;
		assert(ioctl(s, SIOCSIFMTU, &bad) == -1 && errno != ENOTTY);
		errno = 0;
		assert(ioctl(s, SIOCSIFFLAGS, &bad) == -1 && errno != ENOTTY);
		close(s);
		int s6 = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (s6 >= 0) {
			/* AF_INET6 SIOCSIFADDR takes 24-byte struct in6_ifreq; must not read 40 bytes. */
			char *pg = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			assert(pg != MAP_FAILED);
			assert(mprotect(pg + 4096, 4096, PROT_NONE) == 0);
			char *in6_req = pg + 4096 - 24;
			memset(in6_req, 0, 24);
			errno = 0;
			assert(ioctl(s6, SIOCSIFADDR, in6_req) == -1 && errno != EFAULT && errno != ENOTTY);
			assert(munmap(pg, 8192) == 0);
			close(s6);
		}
		int tun_fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
		if (tun_fd >= 0) {
			unsigned int features = 0;
			assert(ioctl(tun_fd, _IOR('T', 207, unsigned int), &features) == 0);
			close(tun_fd);
		}
	}
	{
		/* rt_sigsuspend must deliver signals unblocked by the temporary mask
			before restoring the caller's saved mask, without clobbering handler
			argument x0 (sig) and without livelocking on blocked SIGCHLD. */
		sigset_t saved_mask, block_usr1, block_chld, empty_mask, cur_mask;
		assert(sigemptyset(&empty_mask) == 0);
		assert(sigemptyset(&block_usr1) == 0 && sigaddset(&block_usr1, SIGUSR1) == 0);
		assert(sigemptyset(&block_chld) == 0 && sigaddset(&block_chld, SIGCHLD) == 0);
		assert(sigprocmask(SIG_SETMASK, NULL, &saved_mask) == 0);

		struct sigaction sa, old_usr1, old_chld;
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = signal_handler;
		assert(sigemptyset(&sa.sa_mask) == 0);
		assert(sigaction(SIGUSR1, &sa, &old_usr1) == 0);
		assert(sigaction(SIGCHLD, &sa, &old_chld) == 0);

		/* 1. Already-pending blocked SIGUSR1 unblocked by sigsuspend. */
		delivered = 0;
		assert(sigprocmask(SIG_BLOCK, &block_usr1, NULL) == 0);
		assert(raise(SIGUSR1) == 0);
		assert(delivered == 0);
		errno = 0;
		assert(sigsuspend(&empty_mask) == -1 && errno == EINTR);
		assert(delivered == SIGUSR1);
		assert(sigprocmask(SIG_SETMASK, NULL, &cur_mask) == 0);
		assert(sigismember(&cur_mask, SIGUSR1) == 1);

		/* 2. Blocked SIGCHLD from forked child (busybox sh 'true & wait' pattern). */
		delivered = 0;
		assert(sigprocmask(SIG_BLOCK, &block_chld, NULL) == 0);
		pid_t cpid = fork();
		assert(cpid >= 0);
		if (cpid == 0)
			_exit(0);
		alarm(5);
		errno = 0;
		assert(sigsuspend(&empty_mask) == -1 && errno == EINTR);
		alarm(0);
		assert(delivered == SIGCHLD);
		assert(sigprocmask(SIG_SETMASK, NULL, &cur_mask) == 0);
		assert(sigismember(&cur_mask, SIGCHLD) == 1);
		int cst = 0;
		assert(waitpid(cpid, &cst, 0) == cpid && WIFEXITED(cst) && WEXITSTATUS(cst) == 0);

		/* 3. ppoll / pselect / epoll_pwait with temporary sigmask + SA_SIGINFO preservation. */
		struct sigaction sa_info, old_usr2;
		memset(&sa_info, 0, sizeof(sa_info));
		sa_info.sa_sigaction = siginfo_handler;
		sa_info.sa_flags = SA_SIGINFO;
		assert(sigemptyset(&sa_info.sa_mask) == 0);
		assert(sigaction(SIGCHLD, &sa_info, NULL) == 0);
		delivered = 0;
		delivered_pid = 0;
		delivered_code = 0;
		pid_t cpid2 = fork();
		assert(cpid2 >= 0);
		if (cpid2 == 0)
			_exit(0);
		struct timespec ts5 = {.tv_sec = 5, .tv_nsec = 0};
		errno = 0;
		assert(ppoll(NULL, 0, &ts5, &empty_mask) == -1 && errno == EINTR);
		assert(delivered == SIGCHLD && delivered_pid == (sig_atomic_t)cpid2 &&
				delivered_code == CLD_EXITED);
		assert(sigprocmask(SIG_SETMASK, NULL, &cur_mask) == 0 && sigismember(&cur_mask, SIGCHLD) == 1);
		assert(waitpid(cpid2, &cst, 0) == cpid2 && WIFEXITED(cst) && WEXITSTATUS(cst) == 0);

		delivered = 0;
		assert(sigprocmask(SIG_BLOCK, &block_usr1, NULL) == 0);
		assert(raise(SIGUSR1) == 0);
		errno = 0;
		assert(pselect(0, NULL, NULL, NULL, &ts5, &empty_mask) == -1 && errno == EINTR);
		assert(delivered == SIGUSR1);
		assert(sigprocmask(SIG_SETMASK, NULL, &cur_mask) == 0 && sigismember(&cur_mask, SIGUSR1) == 1);

		int epfd = epoll_create1(EPOLL_CLOEXEC);
		assert(epfd >= 0);
		struct epoll_event eev;
		delivered = 0;
		assert(raise(SIGUSR1) == 0);
		errno = 0;
		assert(epoll_pwait(epfd, &eev, 1, 5000, &empty_mask) == -1 && errno == EINTR);
		assert(delivered == SIGUSR1);
		assert(sigprocmask(SIG_SETMASK, NULL, &cur_mask) == 0 && sigismember(&cur_mask, SIGUSR1) == 1);
		close(epfd);

		/* 4. rt_sigprocmask inside handler + rt_sigreturn must not leave host sigmask stale,
			and a single-threaded fork child's tight CPU loop must be interruptible by SIGALRM. */
		struct sigaction sa_poison;
		memset(&sa_poison, 0, sizeof(sa_poison));
		sa_poison.sa_handler = mask_poison_handler;
		assert(sigemptyset(&sa_poison.sa_mask) == 0);
		assert(sigaction(SIGUSR2, &sa_poison, &old_usr2) == 0);
		assert(sigprocmask(SIG_UNBLOCK, &block_usr1, NULL) == 0);
		delivered = 0;
		assert(raise(SIGUSR2) == 0);
		assert(delivered == SIGUSR2);
		delivered = 0;
		pid_t sender = fork();
		assert(sender >= 0);
		if (sender == 0) {
			(void)kill(getppid(), SIGUSR1);
			_exit(0);
		}
		alarm(5);
		while (delivered != SIGUSR1)
			sched_yield();
		alarm(0);
		assert(waitpid(sender, &cst, 0) == sender && WIFEXITED(cst) && WEXITSTATUS(cst) == 0);

		pid_t loop_child = fork();
		assert(loop_child >= 0);
		if (loop_child == 0) {
			struct sigaction sa_alrm;
			memset(&sa_alrm, 0, sizeof(sa_alrm));
			sa_alrm.sa_handler = signal_handler;
			assert(sigemptyset(&sa_alrm.sa_mask) == 0);
			assert(sigaction(SIGALRM, &sa_alrm, NULL) == 0);
			delivered = 0;
			alarm(1);
			while (delivered != SIGALRM) {
				__asm__ volatile("" ::: "memory");
			}
			_exit(0);
		}
		assert(waitpid(loop_child, &cst, 0) == loop_child && WIFEXITED(cst) && WEXITSTATUS(cst) == 0);

		/* 5. rt_sigtimedwait consumes external signal with real si_pid. */
		assert(sigprocmask(SIG_BLOCK, &block_usr1, NULL) == 0);
		pid_t tw_sender = fork();
		assert(tw_sender >= 0);
		if (tw_sender == 0) {
			(void)kill(getppid(), SIGUSR1);
			_exit(0);
		}
		siginfo_t tw_info;
		memset(&tw_info, 0, sizeof(tw_info));
		assert(sigtimedwait(&block_usr1, &tw_info, &ts5) == SIGUSR1);
		assert(tw_info.si_signo == SIGUSR1 && tw_info.si_pid == tw_sender);
		assert(waitpid(tw_sender, &cst, 0) == tw_sender && WIFEXITED(cst) && WEXITSTATUS(cst) == 0);

		/* 6. Multi-threaded kill(getpid(), SIGUSR1) wakes a worker thread in sigwaitinfo. */
		atomic_int sw_ready = 0;
		pthread_t sw_th;
		assert(pthread_create(&sw_th, NULL, sigwait_worker, &sw_ready) == 0);
		while (!atomic_load(&sw_ready))
			sched_yield();
		struct timespec tiny = {.tv_sec = 0, .tv_nsec = 10000000};
		nanosleep(&tiny, NULL);
		assert(kill(getpid(), SIGUSR1) == 0);
		void *sw_ret = NULL;
		assert(pthread_join(sw_th, &sw_ret) == 0 && (intptr_t)sw_ret == SIGUSR1);

		/* 7. signalfd4 with full signal mask (including SIGURG) works cleanly. */
		sigset_t all_sigs;
		assert(sigfillset(&all_sigs) == 0);
		int sfd = signalfd(-1, &all_sigs, SFD_NONBLOCK | SFD_CLOEXEC);
		assert(sfd >= 0);
		close(sfd);

		assert(sigaction(SIGUSR2, &old_usr2, NULL) == 0);
		assert(sigaction(SIGUSR1, &old_usr1, NULL) == 0);
		assert(sigaction(SIGCHLD, &old_chld, NULL) == 0);
		assert(sigprocmask(SIG_SETMASK, &saved_mask, NULL) == 0);
	}
	linux_abi_regressions();
	puts("Desktop threads, fork/exec, descriptor passing, shared mappings and epoll passed");
	return 0;
}
