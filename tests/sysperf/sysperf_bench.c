#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_quick = 0;
static volatile sig_atomic_t g_sigusr1_seen = 0;

static void sigusr1_handler(int sig) {
    (void)sig;
    g_sigusr1_seen++;
}

static double now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) abort();
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint32_t fnv1a32_sampled(const uint8_t *buf, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i += 997) {
        h ^= buf[i];
        h *= 16777619u;
    }
    if (len > 0) {
        h ^= buf[len - 1];
        h *= 16777619u;
    }
    return h;
}

static void fill_pattern(uint8_t *buf, size_t len) {
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < len; i++) {
        if ((i & 31) < 16) {
            buf[i] = (uint8_t)((i >> 4) ^ (i & 15));
        } else {
            x = x * 1664525u + 1013904223u;
            buf[i] = (uint8_t)(x >> 24);
        }
    }
}

static void read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) abort();
        off += (size_t)n;
    }
}

static void write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) abort();
        off += (size_t)n;
    }
}

/* 1. Forked child libc thunks under biased Direct-VA. */
static void bench_fork_child_libc(void) {
    const size_t sz = 256 * 1024;
    const int iters = g_quick ? 80 : 1000;
    uint8_t *src = malloc(sz);
    uint8_t *dst = malloc(sz);
    if (!src || !dst) abort();
    fill_pattern(src, sz);
    src[sz - 1] = 0;
    for (size_t i = 0; i < sz - 1; i++) {
        if (src[i] == 0) src[i] = 1;
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) abort();
    pid_t pid = fork();
    if (pid < 0) abort();
    if (pid == 0) {
        close(pipefd[0]);
        double t0 = now_ms();
        uint64_t acc = 0;
        for (int i = 0; i < iters; i++) {
            memcpy(dst, src, sz);
            acc += (uint64_t)memcmp(dst, src, sz);
            memset(dst, (i & 0x7f) + 1, 64 * 1024);
            acc += strlen((const char *)src);
        }
        double ms = now_ms() - t0;
        struct { double ms; uint64_t acc; } res = { ms, acc };
        write_exact(pipefd[1], &res, sizeof(res));
        close(pipefd[1]);
        _exit(0);
    }
    close(pipefd[1]);
    struct { double ms; uint64_t acc; } res = {0.0, 0};
    read_exact(pipefd[0], &res, sizeof(res));
    close(pipefd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) abort();
    printf("fork_child_libc       %8.2f ms  chk=%llu\n", res.ms, (unsigned long long)res.acc);
    free(src);
    free(dst);
}

/* 2. Multithreaded bounded-budget libc memcpy with installed signal handler. */
struct mt_memcpy_arg {
    uint8_t *src;
    uint8_t *dst;
    size_t sz;
    int iters;
    double ms;
    uint32_t chk;
};

static void *mt_memcpy_worker(void *p) {
    struct mt_memcpy_arg *a = (struct mt_memcpy_arg *)p;
    double t0 = now_ms();
    for (int i = 0; i < a->iters; i++) {
        memcpy(a->dst, a->src, a->sz);
        if (memcmp(a->dst, a->src, 4096) != 0) abort();
        a->dst[0] = (uint8_t)i;
    }
    a->ms = now_ms() - t0;
    a->chk = fnv1a32_sampled(a->dst, a->sz);
    return NULL;
}

static void bench_mt_memcpy_bounded(void) {
    const size_t sz = 256 * 1024;
    struct mt_memcpy_arg arg = {
        .src = malloc(sz),
        .dst = malloc(sz),
        .sz = sz,
        .iters = g_quick ? 80 : 1000,
        .ms = 0.0,
        .chk = 0,
    };
    if (!arg.src || !arg.dst) abort();
    fill_pattern(arg.src, sz);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) abort();

    pthread_t th;
    if (pthread_create(&th, NULL, mt_memcpy_worker, &arg) != 0) abort();
    if (pthread_join(th, NULL) != 0) abort();
    printf("mt_memcpy_bounded     %8.2f ms  chk=%08x\n", arg.ms, arg.chk);
    free(arg.src);
    free(arg.dst);
}

/* 3. Direct-VA native SYS_futex 2-thread ping-pong. */
struct futex_state {
    _Atomic uint32_t turn;
    int rounds;
};

static void *futex_peer(void *p) {
    struct futex_state *s = (struct futex_state *)p;
    for (int i = 0; i < s->rounds; i++) {
        while (__atomic_load_n(&s->turn, __ATOMIC_ACQUIRE) != 1) {
            syscall(SYS_futex, &s->turn, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
        }
        __atomic_store_n(&s->turn, 0, __ATOMIC_RELEASE);
        syscall(SYS_futex, &s->turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
    return NULL;
}

static void bench_mt_futex_pingpong(void) {
    struct futex_state s = { .turn = 0, .rounds = g_quick ? 1000 : 10000 };
    pthread_t th;
    if (pthread_create(&th, NULL, futex_peer, &s) != 0) abort();
    double t0 = now_ms();
    for (int i = 0; i < s.rounds; i++) {
        __atomic_store_n(&s.turn, 1, __ATOMIC_RELEASE);
        syscall(SYS_futex, &s.turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        while (__atomic_load_n(&s.turn, __ATOMIC_ACQUIRE) != 0) {
            syscall(SYS_futex, &s.turn, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0);
        }
    }
    double ms = now_ms() - t0;
    if (pthread_join(th, NULL) != 0) abort();
    printf("mt_futex_pingpong     %8.2f ms  chk=%d\n", ms, s.rounds);
}

/* 4. 4-thread contended futex + condvar + SIGUSR1 + clock_gettime stress. */
struct contend_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t ready;
    uint32_t epoch;
    uint32_t target_epochs;
    uint32_t threads;
    _Atomic uint64_t work_sum;
    _Atomic uint64_t clock_ok;
};

static void *contend_worker(void *p) {
    struct contend_state *s = (struct contend_state *)p;
    struct timespec ts;
    for (uint32_t e = 1; e <= s->target_epochs; e++) {
        if (pthread_mutex_lock(&s->mu) != 0) abort();
        s->ready++;
        if (s->ready == s->threads) {
            s->ready = 0;
            s->epoch = e;
            pthread_cond_broadcast(&s->cv);
        } else {
            while (s->epoch < e) {
                pthread_cond_wait(&s->cv, &s->mu);
            }
        }
        if (pthread_mutex_unlock(&s->mu) != 0) abort();
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_nsec < 1000000000L) {
            __atomic_fetch_add(&s->clock_ok, 1, __ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&s->work_sum, e, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void bench_mt_futex_sig_contend(void) {
    const uint32_t nthreads = 4;
    const uint32_t epochs = g_quick ? 150 : 1500;
    struct contend_state s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.mu, NULL);
    pthread_cond_init(&s.cv, NULL);
    s.target_epochs = epochs;
    s.threads = nthreads;

    g_sigusr1_seen = 0;
    pthread_t th[4];
    double t0 = now_ms();
    for (uint32_t i = 0; i < nthreads; i++) {
        if (pthread_create(&th[i], NULL, contend_worker, &s) != 0) abort();
    }
    for (int i = 0; i < 8; i++) {
        pthread_kill(th[i & 3], SIGUSR1);
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 500000 };
        nanosleep(&nap, NULL);
    }
    for (uint32_t i = 0; i < nthreads; i++) {
        if (pthread_join(th[i], NULL) != 0) abort();
    }
    double ms = now_ms() - t0;
    pthread_cond_destroy(&s.cv);
    pthread_mutex_destroy(&s.mu);

    uint64_t expected = (uint64_t)nthreads * ((uint64_t)epochs * (epochs + 1) / 2);
    if (__atomic_load_n(&s.work_sum, __ATOMIC_ACQUIRE) != expected) abort();
    if (__atomic_load_n(&s.clock_ok, __ATOMIC_ACQUIRE) != (uint64_t)nthreads * epochs) abort();
    printf("mt_futex_sig_contend  %8.2f ms  chk=%llu:%d\n",
           ms, (unsigned long long)expected, g_sigusr1_seen > 0 ? 1 : 0);
}

/* 5. Multi-process fork + memfd MAP_SHARED + socketpair + epoll + eventfd IPC. */
static void bench_fork_shm_epoll_ipc(void) {
    const int rounds = g_quick ? 250 : 2000;
    const size_t shm_sz = 16384;
    int mfd = memfd_create("c64-sysperf-shm", MFD_CLOEXEC);
    if (mfd < 0 || ftruncate(mfd, (off_t)shm_sz) != 0) abort();
    uint8_t *shm = mmap(NULL, shm_sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    close(mfd);
    if (shm == MAP_FAILED) abort();

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) abort();
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) abort();

    pid_t pid = fork();
    if (pid < 0) abort();
    if (pid == 0) {
        close(sv[0]);
        int ep = epoll_create1(EPOLL_CLOEXEC);
        if (ep < 0) _exit(2);
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = sv[1] };
        if (epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &ev) != 0) _exit(3);
        for (int i = 0; i < rounds; i++) {
            struct epoll_event out;
            int n;
            do {
                n = epoll_pwait(ep, &out, 1, 5000, NULL);
            } while (n < 0 && errno == EINTR);
            if (n != 1 || out.data.fd != sv[1]) _exit(4);
            uint32_t seq = 0;
            read_exact(sv[1], &seq, sizeof(seq));
            uint32_t sum = fnv1a32_sampled(shm, shm_sz) ^ seq;
            memcpy(shm + shm_sz - 4, &sum, 4);
            write_exact(sv[1], &sum, sizeof(sum));
        }
        uint64_t done = 1;
        write_exact(efd, &done, sizeof(done));
        close(ep);
        close(sv[1]);
        close(efd);
        _exit(0);
    }

    close(sv[1]);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) abort();
    struct epoll_event ev_sock = { .events = EPOLLIN, .data.fd = sv[0] };
    struct epoll_event ev_efd = { .events = EPOLLIN, .data.fd = efd };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev_sock) != 0) abort();
    if (epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev_efd) != 0) abort();

    double t0 = now_ms();
    uint32_t acc = 0;
    for (int i = 0; i < rounds; i++) {
        uint32_t seq = (uint32_t)(i + 1);
        memset(shm, (int)(seq & 0xff), 4096);
        memcpy(shm + 4096, &seq, 4);
        write_exact(sv[0], &seq, sizeof(seq));

        struct epoll_event out;
        int n;
        do {
            n = epoll_pwait(ep, &out, 1, 5000, NULL);
        } while (n < 0 && errno == EINTR);
        if (n != 1 || out.data.fd != sv[0]) abort();
        uint32_t reply = 0;
        read_exact(sv[0], &reply, sizeof(reply));
        uint32_t echoed = 0;
        memcpy(&echoed, shm + shm_sz - 4, 4);
        if (echoed != reply) abort();
        acc ^= reply;
    }
    struct epoll_event out;
    int n;
    do {
        n = epoll_pwait(ep, &out, 1, 5000, NULL);
    } while (n < 0 && errno == EINTR);
    if (n != 1 || out.data.fd != efd) abort();
    uint64_t done = 0;
    read_exact(efd, &done, sizeof(done));
    if (done != 1) abort();
    double ms = now_ms() - t0;

    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) abort();
    close(ep);
    close(sv[0]);
    close(efd);
    munmap(shm, shm_sz);
    printf("fork_shm_epoll_ipc    %8.2f ms  chk=%08x\n", ms, acc);
}

/* 6 & 7. clock_gettime via libc vDSO thunk and raw syscall. */
static void bench_clock_gettime(void) {
    struct timespec ts;
    int (*volatile fn)(clockid_t, struct timespec *) = clock_gettime;
    const int n_libc = g_quick ? 20000 : 200000;
    const int n_sys = g_quick ? 10000 : 100000;

    double t0 = now_ms();
    uint64_t ok = 0;
    for (int i = 0; i < n_libc; i++) {
        if (fn(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_nsec < 1000000000L) ok++;
    }
    double ms_libc = now_ms() - t0;
    printf("clock_gettime_libc    %8.2f ms  chk=%llu\n", ms_libc, (unsigned long long)ok);

    t0 = now_ms();
    ok = 0;
    for (int i = 0; i < n_sys; i++) {
        if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) == 0 && ts.tv_nsec < 1000000000L) ok++;
    }
    double ms_sys = now_ms() - t0;
    printf("clock_gettime_sys     %8.2f ms  chk=%llu\n", ms_sys, (unsigned long long)ok);
}

/* 8. Zero-copy Direct-VA file pwrite/pread. */
static void bench_file_io(void) {
    const size_t sz = 256 * 1024;
    const int iters = g_quick ? 64 : 512;
    uint8_t *wbuf = malloc(sz);
    uint8_t *rbuf = malloc(sz);
    if (!wbuf || !rbuf) abort();
    fill_pattern(wbuf, sz);
    char path[] = "/tmp/craft64_sysperf_io_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) abort();
    unlink(path);

    double t0 = now_ms();
    for (int i = 0; i < iters; i++) {
        if (pwrite(fd, wbuf, sz, 0) != (ssize_t)sz) abort();
        if (pread(fd, rbuf, sz, 0) != (ssize_t)sz) abort();
    }
    double ms = now_ms() - t0;
    close(fd);
    int eq = (memcmp(wbuf, rbuf, sz) == 0);
    if (!eq) abort();
    printf("file_io_zero_copy     %8.2f ms  chk=%d:%08x\n", ms, eq, fnv1a32_sampled(rbuf, sz));
    free(wbuf);
    free(rbuf);
}

/* 9 & 10. libz crc32 + compress2 + uncompress. */
static void bench_libz(void) {
    void *h = dlopen("libz.so.1", RTLD_LAZY);
    if (!h) { printf("libz_crc32            SKIP\nlibz_comp_uncomp      SKIP\n"); return; }
    unsigned long (*p_crc32)(unsigned long, const uint8_t *, unsigned int) = dlsym(h, "crc32");
    unsigned long (*p_bound)(unsigned long) = dlsym(h, "compressBound");
    int (*p_comp2)(uint8_t *, unsigned long *, const uint8_t *, unsigned long, int) = dlsym(h, "compress2");
    int (*p_uncomp)(uint8_t *, unsigned long *, const uint8_t *, unsigned long) = dlsym(h, "uncompress");
    if (!p_crc32 || !p_bound || !p_comp2 || !p_uncomp) abort();

    const size_t sz = 512 * 1024;
    const int crc_rounds = g_quick ? 4 : 32;
    const int cmp_rounds = g_quick ? 2 : 12;
    uint8_t *src = malloc(sz);
    unsigned long cap = p_bound(sz);
    uint8_t *cmp = malloc(cap);
    uint8_t *out = malloc(sz);
    if (!src || !cmp || !out) abort();
    fill_pattern(src, sz);

    double t0 = now_ms();
    unsigned long crc = 0;
    for (int i = 0; i < crc_rounds; i++) {
        crc = p_crc32(crc, src, (unsigned int)sz);
    }
    double ms_crc = now_ms() - t0;

    t0 = now_ms();
    for (int i = 0; i < cmp_rounds; i++) {
        unsigned long clen = cap;
        if (p_comp2(cmp, &clen, src, sz, 6) != 0) abort();
        unsigned long ulen = sz;
        if (p_uncomp(out, &ulen, cmp, clen) != 0 || ulen != sz) abort();
    }
    double ms_comp = now_ms() - t0;
    int eq = (memcmp(src, out, sz) == 0);
    if (!eq) abort();
    printf("libz_crc32            %8.2f ms  chk=%08lx\n", ms_crc, crc);
    printf("libz_comp_uncomp      %8.2f ms  chk=%d:%08x\n", ms_comp, eq, fnv1a32_sampled(out, sz));
    free(src); free(cmp); free(out);
    dlclose(h);
}

/* 11. libzstd ZSTD_compress + ZSTD_decompress. */
static void bench_libzstd(void) {
    void *h = dlopen("libzstd.so.1", RTLD_LAZY);
    if (!h) { printf("libzstd_comp_dec      SKIP\n"); return; }
    size_t (*p_bound)(size_t) = dlsym(h, "ZSTD_compressBound");
    size_t (*p_comp)(void *, size_t, const void *, size_t, int) = dlsym(h, "ZSTD_compress");
    size_t (*p_decomp)(void *, size_t, const void *, size_t) = dlsym(h, "ZSTD_decompress");
    if (!p_bound || !p_comp || !p_decomp) abort();

    const size_t sz = 512 * 1024;
    const int rounds = g_quick ? 4 : 20;
    uint8_t *src = malloc(sz);
    size_t cap = p_bound(sz);
    uint8_t *cmp = malloc(cap);
    uint8_t *out = malloc(sz);
    if (!src || !cmp || !out) abort();
    fill_pattern(src, sz);

    double t0 = now_ms();
    for (int i = 0; i < rounds; i++) {
        size_t clen = p_comp(cmp, cap, src, sz, 3);
        if (clen == 0 || clen > cap) abort();
        size_t ulen = p_decomp(out, sz, cmp, clen);
        if (ulen != sz) abort();
    }
    double ms = now_ms() - t0;
    int eq = (memcmp(src, out, sz) == 0);
    if (!eq) abort();
    printf("libzstd_comp_dec      %8.2f ms  chk=%d:%08x\n", ms, eq, fnv1a32_sampled(out, sz));
    free(src); free(cmp); free(out);
    dlclose(h);
}

/* 12 & 13. libcrypto SHA256 + AES-256-CBC. */
static void bench_libcrypto(void) {
    void *h = dlopen("libcrypto.so.3", RTLD_LAZY);
    if (!h) { printf("libcrypto_sha256      SKIP\nlibcrypto_aes256      SKIP\n"); return; }
    uint8_t *(*p_sha256)(const uint8_t *, size_t, uint8_t *) = dlsym(h, "SHA256");
    int (*p_set_enc)(const uint8_t *, int, void *) = dlsym(h, "AES_set_encrypt_key");
    int (*p_set_dec)(const uint8_t *, int, void *) = dlsym(h, "AES_set_decrypt_key");
    void (*p_cbc)(const uint8_t *, uint8_t *, size_t, const void *, uint8_t *, int) = dlsym(h, "AES_cbc_encrypt");
    if (!p_sha256 || !p_set_enc || !p_set_dec || !p_cbc) abort();

    const size_t sz = 512 * 1024;
    const int sha_rounds = g_quick ? 4 : 32;
    const int aes_rounds = g_quick ? 2 : 8;
    uint8_t *src = malloc(sz);
    uint8_t *enc = malloc(sz);
    uint8_t *dec = malloc(sz);
    if (!src || !enc || !dec) abort();
    fill_pattern(src, sz);

    uint8_t digest[32];
    double t0 = now_ms();
    for (int i = 0; i < sha_rounds; i++) {
        if (!p_sha256(src, sz, digest)) abort();
    }
    double ms_sha = now_ms() - t0;

    uint8_t key_bytes[32];
    for (int i = 0; i < 32; i++) key_bytes[i] = (uint8_t)(i * 7 + 3);
    uint8_t enc_key[256] = {0}, dec_key[256] = {0};
    if (p_set_enc(key_bytes, 256, enc_key) != 0) abort();
    if (p_set_dec(key_bytes, 256, dec_key) != 0) abort();

    t0 = now_ms();
    for (int i = 0; i < aes_rounds; i++) {
        uint8_t iv1[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        uint8_t iv2[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        p_cbc(src, enc, sz, enc_key, iv1, 1);
        p_cbc(enc, dec, sz, dec_key, iv2, 0);
    }
    double ms_aes = now_ms() - t0;
    int eq = (memcmp(src, dec, sz) == 0);
    if (!eq) abort();
    printf("libcrypto_sha256      %8.2f ms  chk=%02x%02x%02x%02x\n",
           ms_sha, digest[0], digest[1], digest[2], digest[3]);
    printf("libcrypto_aes256      %8.2f ms  chk=%d:%08x\n",
           ms_aes, eq, fnv1a32_sampled(dec, sz));
    free(src); free(enc); free(dec);
    dlclose(h);
}

/* 14. libpixman 1080p fill + blt. */
static void bench_libpixman(void) {
    void *h = dlopen("libpixman-1.so.0", RTLD_LAZY);
    if (!h) { printf("libpixman_fill_blt    SKIP\n"); return; }
    int (*p_fill)(uint32_t *, int, int, int, int, int, int, uint32_t) = dlsym(h, "pixman_fill");
    int (*p_blt)(uint32_t *, uint32_t *, int, int, int, int, int, int, int, int, int, int) = dlsym(h, "pixman_blt");
    if (!p_fill || !p_blt) abort();

    const int w = 1920, h_px = 1080;
    const int rounds = g_quick ? 10 : 80;
    size_t bytes = (size_t)w * (size_t)h_px * 4;
    uint32_t *fb_a = calloc(1, bytes);
    uint32_t *fb_b = calloc(1, bytes);
    if (!fb_a || !fb_b) abort();

    double t0 = now_ms();
    int blt_ok = 0;
    for (int i = 0; i < rounds; i++) {
        if (!p_fill(fb_a, w, 32, 0, 0, w, h_px, 0xff112233u ^ (uint32_t)i)) abort();
        if (p_blt(fb_a, fb_b, w, w, 32, 32, 0, 0, 0, 0, w, h_px)) {
            blt_ok++;
        } else {
            memcpy(fb_b, fb_a, bytes);
        }
    }
    double ms = now_ms() - t0;
    printf("libpixman_fill_blt    %8.2f ms  chk=%08x blt_ok=%d\n",
           ms, fnv1a32_sampled((const uint8_t *)fb_b, bytes), blt_ok);
    free(fb_a); free(fb_b);
    dlclose(h);
}

/* 15. libm transcendentals (sin/cos/exp/log/pow). */
static void bench_libm(void) {
    const int iters = g_quick ? 10000 : 100000;
    double (*volatile p_sin)(double) = sin;
    double (*volatile p_cos)(double) = cos;
    double (*volatile p_exp)(double) = exp;
    double (*volatile p_log)(double) = log;
    double (*volatile p_pow)(double, double) = pow;
    double t0 = now_ms();
    double acc = 0.0;
    for (int i = 1; i <= iters; i++) {
        double x = (double)(i & 1023) * 0.003 + 0.1;
        acc += p_sin(x) + p_cos(x) + p_exp(x * 0.25) + p_log(x + 1.0) + p_pow(x + 1.0, 1.35);
    }
    double ms = now_ms() - t0;
    printf("libm_transcendental   %8.2f ms  chk=%.4f\n", ms, acc);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quick") == 0) {
            g_quick = 1;
        }
    }
    bench_fork_child_libc();
    bench_mt_memcpy_bounded();
    bench_mt_futex_pingpong();
    bench_mt_futex_sig_contend();
    bench_fork_shm_epoll_ipc();
    bench_clock_gettime();
    bench_file_io();
    bench_libz();
    bench_libzstd();
    bench_libcrypto();
    bench_libpixman();
    bench_libm();
    return 0;
}
