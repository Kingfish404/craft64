#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "isa/aarch64/decode/helpers.h"
#include "compile/artifact/artifact.h"
#include "core/base/endian.h"
#include "runtime/state/session.h"
#include "craft64/engine.h"
#include "os/format/elf/elf.h"
#include "fuzz_gen.h"
#include "core/host/linux/host.h"
#include "runtime/jit/jit.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <fcntl.h>
#include <sched.h>
#include <threads.h>
#include <ucontext.h>
#endif

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
	(void)sig;
	g_stop = 1;
}

static _Atomic uint64_t g_irq_signals = 0;

#if defined(__linux__)
static void on_async_irq(int sig, siginfo_t *info, void *opaque) {
	(void)sig;
	(void)info;
	atomic_fetch_add_explicit(&g_irq_signals, 1, memory_order_relaxed);
	c64_signal_interrupt(opaque);
}
#endif

static uint64_t g_base_seed = 0;

#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
static bool g_has_rvv = false;
static thread_local const fuzz_case *g_tls_case = NULL;
static thread_local uint64_t g_tls_iter = 0;
static thread_local uint64_t g_tls_rng = 0;
static thread_local unsigned g_tls_tid = 0;
static size_t crash_put_str(char *buf, size_t cap, size_t pos, const char *s) {
	while (*s && pos + 1u < cap)
		buf[pos++] = *s++;
	return pos;
}

static size_t crash_put_hex(char *buf, size_t cap, size_t pos, uint64_t v) {
	static const char hex[] = "0123456789abcdef";
	pos = crash_put_str(buf, cap, pos, "0x");
	bool started = false;
	for (int shift = 60; shift >= 0; shift -= 4) {
		unsigned d = (unsigned)((v >> shift) & 0xfu);
		if (d || started || shift == 0) {
			started = true;
			if (pos + 1u < cap)
				buf[pos++] = hex[d];
		}
	}
	return pos;
}

static void on_host_crash(int sig, siginfo_t *info, void *opaque) {
	ucontext_t *u = (ucontext_t *)opaque;
	uintptr_t pc = u ? (uintptr_t)u->uc_mcontext.__gregs[REG_PC] : 0u;
	uintptr_t addr = (uintptr_t)(info ? info->si_addr : NULL);
	bool readable_pc = pc >= 0x10000u && (pc & 3u) == 0 && (sig != SIGSEGV || addr != pc);
	uint32_t insn = readable_pc ? *(const uint32_t *)pc : 0u;
	uint32_t prev = (readable_pc && (pc & 0xfffu) >= 4u) ? *(const uint32_t *)(pc - 4u) : 0u;
	uint32_t next = (readable_pc && (pc & 0xfffu) <= 0xff8u) ? *(const uint32_t *)(pc + 4u) : 0u;
	uint64_t vt = 0, vl = 0;
	if (g_has_rvv)
		__asm__ volatile("csrr %0, 0xc21\n csrr %1, 0xc20" : "=r"(vt), "=r"(vl));
	const char *path = getenv("CRAFT64_TRACE_CRASH");
	int fd = (path && path[0]) ? open(path, O_WRONLY | O_CREAT | O_APPEND, 0644) : 2;
	if (fd >= 0) {
		char buf[1024];
		size_t n = 0;
		n = crash_put_str(buf, sizeof(buf), n, "HOST_CRASH sig=");
		n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)(uint32_t)sig);
		n = crash_put_str(buf, sizeof(buf), n, " code=");
		n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)(uint32_t)(info ? info->si_code : 0));
		n = crash_put_str(buf, sizeof(buf), n, " si_addr=");
		n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)addr);
		n = crash_put_str(buf, sizeof(buf), n, " pc=");
		n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)pc);
		n = crash_put_str(buf, sizeof(buf), n, " insn=");
		n = crash_put_hex(buf, sizeof(buf), n, insn);
		n = crash_put_str(buf, sizeof(buf), n, " prev=");
		n = crash_put_hex(buf, sizeof(buf), n, prev);
		n = crash_put_str(buf, sizeof(buf), n, " next=");
		n = crash_put_hex(buf, sizeof(buf), n, next);
		if (u) {
			n = crash_put_str(buf, sizeof(buf), n, " ra=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[1]);
			n = crash_put_str(buf, sizeof(buf), n, " sp=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[2]);
			n = crash_put_str(buf, sizeof(buf), n, " t0=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[5]);
			n = crash_put_str(buf, sizeof(buf), n, " s0=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[8]);
			n = crash_put_str(buf, sizeof(buf), n, " a0=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[10]);
			n = crash_put_str(buf, sizeof(buf), n, " a1=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[11]);
			n = crash_put_str(buf, sizeof(buf), n, " t3=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[28]);
			n = crash_put_str(buf, sizeof(buf), n, " t4=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[29]);
			n = crash_put_str(buf, sizeof(buf), n, " t5=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[30]);
			n = crash_put_str(buf, sizeof(buf), n, " t6=");
			n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)u->uc_mcontext.__gregs[31]);
		}
		n = crash_put_str(buf, sizeof(buf), n, " cpu=");
		n = crash_put_hex(buf, sizeof(buf), n, (uint64_t)(uint32_t)sched_getcpu());
		n = crash_put_str(buf, sizeof(buf), n, " vtype=");
		n = crash_put_hex(buf, sizeof(buf), n, vt);
		n = crash_put_str(buf, sizeof(buf), n, " vl=");
		n = crash_put_hex(buf, sizeof(buf), n, vl);
		n = crash_put_str(buf, sizeof(buf), n, " base_seed=");
		n = crash_put_hex(buf, sizeof(buf), n, g_base_seed);
		n = crash_put_str(buf, sizeof(buf), n, " tid=");
		n = crash_put_hex(buf, sizeof(buf), n, g_tls_tid);
		n = crash_put_str(buf, sizeof(buf), n, " iter=");
		n = crash_put_hex(buf, sizeof(buf), n, g_tls_iter);
		n = crash_put_str(buf, sizeof(buf), n, " rng=");
		n = crash_put_hex(buf, sizeof(buf), n, g_tls_rng);
		const fuzz_case *fc = g_tls_case;
		if (fc && fc->magic == FUZZ_REPRO_MAGIC && fc->ninsns <= FUZZ_MAX_INSNS) {
			n = crash_put_str(buf, sizeof(buf), n, " seed=");
			n = crash_put_hex(buf, sizeof(buf), n, fc->state_seed);
			n = crash_put_str(buf, sizeof(buf), n, " va=");
			n = crash_put_hex(buf, sizeof(buf), n, fc->va_mode);
			n = crash_put_str(buf, sizeof(buf), n, " n=");
			n = crash_put_hex(buf, sizeof(buf), n, fc->ninsns);
			if (path && path[0]) {
				char rpath[640];
				size_t rn = crash_put_str(rpath, sizeof(rpath), 0, path);
				rn = crash_put_str(rpath, sizeof(rpath), rn, ".repro");
				rpath[rn] = '\0';
				int rfd = open(rpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (rfd >= 0) {
					ssize_t rw = write(rfd, fc, sizeof(*fc));
					(void)rw;
					(void)fsync(rfd);
					close(rfd);
				}
			}
		}
		n = crash_put_str(buf, sizeof(buf), n, "\n");
		ssize_t wr = write(fd, buf, n);
		(void)wr;
		if (fd != 2) {
			(void)fsync(fd);
			close(fd);
		}
	}
	struct sigaction dfl = {.sa_handler = SIG_DFL};
	sigemptyset(&dfl.sa_mask);
	sigaction(sig, &dfl, NULL);
	raise(sig);
}
#endif

/* Global lock-free statistics and coverage bitmaps. */
static _Atomic uint64_t g_execs = 0;
static _Atomic uint64_t g_jit_execs = 0;
static _Atomic uint64_t g_cfg_execs = 0;
static _Atomic uint64_t g_mt_execs = 0;
static _Atomic uint64_t g_exc_execs = 0;
static _Atomic uint64_t g_exc_recoveries = 0;
static _Atomic uint64_t g_irq_execs = 0;
static _Atomic uint64_t g_irq_deliveries = 0;
static _Atomic uint64_t g_elf_execs = 0;
static _Atomic uint64_t g_art_execs = 0;
static _Atomic uint64_t g_mismatches = 0;
static _Atomic uint64_t g_saved_crashes = 0;
static _Atomic uint64_t g_scalar_cov[2] = {0, 0};
static _Atomic uint64_t g_helper_cov[8] = {0, 0, 0, 0, 0, 0, 0, 0};
static _Atomic uint64_t g_exit_cov = 0;
static _Atomic uint64_t g_seen_hashes[FUZZ_MAX_CRASHES];

static pthread_t g_worker_tids[16];
static _Atomic uint32_t g_worker_irq_armed[16];
static _Atomic uint64_t g_worker_iters[16];
static _Atomic uint64_t g_worker_rng[16];

static pthread_mutex_t g_crash_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_workdir[512] = "./fuzz-work";
static fuzz_mode g_mode = MODE_MIXED;
static unsigned g_threads = 2;
static uint64_t g_duration_sec = 0;
static uint64_t g_report_sec = 10;
static time_t g_start_time = 0;
static bool g_portable_only = false;
static bool g_replay_mode = false;
static unsigned g_replay_tid = 0;
static uint64_t g_replay_start = 0;
static uint64_t g_replay_rng = 0;
static uint64_t g_replay_count = 0;

static void cov_mark_scalar(unsigned op) {
	if (op < 128u)
		atomic_fetch_or_explicit(&g_scalar_cov[op >> 6], UINT64_C(1) << (op & 63u),
			memory_order_relaxed);
}

static void cov_mark_helper(unsigned id) {
	if (id < 512u)
		atomic_fetch_or_explicit(&g_helper_cov[id >> 6], UINT64_C(1) << (id & 63u),
			memory_order_relaxed);
}

static void cov_mark_exit(unsigned k) {
	if (k < 64u)
		atomic_fetch_or_explicit(&g_exit_cov, UINT64_C(1) << k, memory_order_relaxed);
}

static unsigned popcount64(uint64_t x) {
	return (unsigned)__builtin_popcountll(x);
}

static unsigned count_scalar_cov(void) {
	return popcount64(atomic_load_explicit(&g_scalar_cov[0], memory_order_relaxed)) +
		popcount64(atomic_load_explicit(&g_scalar_cov[1], memory_order_relaxed));
}

static unsigned count_helper_cov(void) {
	unsigned total = 0;
	for (unsigned i = 0; i < 8; ++i)
		total += popcount64(atomic_load_explicit(&g_helper_cov[i], memory_order_relaxed));
	return total;
}

static unsigned count_exit_cov(void) {
	return popcount64(atomic_load_explicit(&g_exit_cov, memory_order_relaxed));
}

static void init_guest_state(c64_engine *eng, const fuzz_case *fc,
							uint8_t data_init[FUZZ_DATA_SIZE]) {
	rng_t r = {fc->state_seed};
	c64_guest_context *ctx = c64_engine_context(eng);
	memset(ctx, 0, sizeof(*ctx));
	ctx->pc.value = FUZZ_CODE_ADDR;
	ctx->sp = FUZZ_DATA_ADDR + 0x1800u;
	ctx->nzcv = (rng_u32(&r) & 0xfu) << 28;
	ctx->tpidr_el0 = rng_next(&r);
	ctx->fpcr = 0;
	ctx->fpsr = 0;

	static const uint64_t edges[] = {
		0, 1, UINT64_MAX, UINT64_C(0x7fffffff), UINT64_C(0x80000000),
		UINT64_C(0xffffffff), UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000),
	};
	for (unsigned i = 0; i < 31u; ++i) {
		if ((i & 3u) == 0 && i <= 20u) {
			/* Valid data pointer (aligned or occasionally unaligned/edge). */
			uint64_t off = (rng_u32(&r) & 7u) == 0 ? (rng_u32(&r) & 0x1ff0u)
												: (rng_u32(&r) & 0x1e00u);
			if ((rng_u32(&r) & 31u) == 0)
				ctx->x[i] = UINT64_C(0xdead0000) + off; /* Occasional faulting pointer */
			else
				ctx->x[i] = FUZZ_DATA_ADDR + off;
		} else if ((rng_u32(&r) & 3u) == 0) {
			ctx->x[i] = edges[rng_range(&r, 8u)];
		} else {
			ctx->x[i] = rng_next(&r);
		}
	}
	static const uint64_t fp_edges[] = {
		UINT64_C(0x0000000000000000), UINT64_C(0x8000000000000000),
		UINT64_C(0x3ff0000000000000), UINT64_C(0xbff0000000000000),
		UINT64_C(0x4029000000000000), UINT64_C(0x7ff0000000000000),
		UINT64_C(0x7ff8000000000000), UINT64_C(0x3f800000bf800000),
	};
	for (unsigned i = 0; i < 32u; ++i) {
		if ((rng_u32(&r) & 3u) == 0) {
			ctx->v[i].lo = fp_edges[rng_range(&r, 8u)];
			ctx->v[i].hi = fp_edges[rng_range(&r, 8u)];
		} else {
			ctx->v[i].lo = rng_next(&r);
			ctx->v[i].hi = rng_next(&r);
		}
	}
	for (unsigned i = 0; i < FUZZ_DATA_SIZE; i += 8u) {
		uint64_t v = rng_next(&r);
		c64_store_le64(data_init + i, v);
	}
	/* Seed active SVE predicates so predicated SVE/SVE2 ops compute real lanes. */
	eng->sve_p[0] = 0xffffu;
	for (unsigned p = 1; p < 16u; ++p)
		eng->sve_p[p] = (uint16_t)(rng_u32(&r) & 0xffffu);
	eng->sve_ffr = 0xffffu;
	eng->dit = (rng_u32(&r) & 1u) != 0;
}

static bool setup_engine(c64_engine **out, c64_engine_mode emode, c64_va_mode vmode) {
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	if (c64_engine_create(&prof, out) != C64_OK)
		return false;
	c64_run_config cfg = c64_run_config_default();
	cfg.engine = emode;
	cfg.va_mode = vmode;
	cfg.cache_mode = C64_CACHE_OFF;
	cfg.compiler = C64_COMPILER_LOCAL;
	cfg.executor = C64_EXECUTOR_LOCAL;
	if (c64_engine_configure(*out, &cfg) != C64_OK) {
		c64_engine_destroy(*out);
		*out = NULL;
		return false;
	}
	(void)c64_engine_set_zva(*out, 64u);
	c64_vm *vm = c64_engine_memory(*out);
	c64_guest_range cr = {{FUZZ_CODE_ADDR}, {C64_PAGE_SIZE}};
	c64_guest_range dr = {{FUZZ_DATA_ADDR}, {FUZZ_DATA_SIZE}};
	c64_guest_range rr = {{FUZZ_RO_ADDR}, {FUZZ_RO_SIZE}};
	if (c64_vm_map(vm, cr, C64_PERM_READ | C64_PERM_EXEC) != C64_OK ||
		c64_vm_map(vm, dr, C64_PERM_READ | C64_PERM_WRITE) != C64_OK ||
		c64_vm_map(vm, rr, C64_PERM_READ | C64_PERM_WRITE) != C64_OK) {
		c64_engine_destroy(*out);
		*out = NULL;
		return false;
	}
	/* Populate deterministic RO page once and drop write permission to test RO write faults. */
	uint8_t ro_init[FUZZ_RO_SIZE];
	for (size_t i = 0; i < sizeof(ro_init); ++i)
		ro_init[i] = (uint8_t)((i * 37u) ^ 0xa5u);
	c64_fault fault = {0};
	if (c64_vm_write(vm, FUZZ_RO_ADDR, ro_init, sizeof(ro_init), &fault) != C64_OK ||
		c64_vm_protect(vm, rr, C64_PERM_READ) != C64_OK) {
		c64_engine_destroy(*out);
		*out = NULL;
		return false;
	}
	return true;
}

static bool load_case_into(c64_engine *eng, const fuzz_case *fc,
							const uint8_t data_init[FUZZ_DATA_SIZE]) {
	c64_vm *vm = c64_engine_memory(eng);
	c64_guest_range cr = {{FUZZ_CODE_ADDR}, {C64_PAGE_SIZE}};
	c64_fault fault = {0};
	if (c64_vm_protect(vm, cr, C64_PERM_READ | C64_PERM_WRITE) != C64_OK)
		return false;
	uint8_t code_buf[C64_PAGE_SIZE];
	memset(code_buf, 0, sizeof(code_buf));
	for (uint32_t i = 0; i < fc->ninsns; ++i)
		c64_store_le32(code_buf + i * 4u, fc->insns[i]);
	if (c64_vm_write(vm, FUZZ_CODE_ADDR, code_buf, sizeof(code_buf), &fault) != C64_OK)
		return false;
	if (c64_vm_protect(vm, cr, C64_PERM_READ | C64_PERM_EXEC) != C64_OK)
		return false;
	if (c64_vm_write(vm, FUZZ_DATA_ADDR, data_init, FUZZ_DATA_SIZE, &fault) != C64_OK)
		return false;
	return true;
}

static void record_coverage(const fuzz_case *fc, c64_exit_kind exit_k) {
	c64_guest_profile prof = c64_profile_default();
	prof.features |= C64_FEATURE_FP | C64_FEATURE_NEON;
	for (uint32_t i = 0; i < fc->ninsns; ++i) {
		c64_decoded d = {0};
		if (c64_decode((c64_guest_pc){FUZZ_CODE_ADDR + i * 4u}, fc->insns[i], &prof, &d) ==
			C64_DECODED && d.info)
			cov_mark_scalar((unsigned)d.info->opcode);
		c64_helper h = {0};
		if (c64_helper_classify(fc->insns[i], &h))
			cov_mark_helper((unsigned)h.id);
	}
	cov_mark_exit((unsigned)exit_k);
}

static void mkdir_parents(const char *path) {
	char tmp[640];
	size_t n = strlen(path);
	if (n == 0 || n >= sizeof(tmp))
		return;
	memcpy(tmp, path, n + 1u);
	for (char *p = tmp + 1; *p; ++p) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static void sync_dir(const char *dir) {
#if defined(__linux__)
	int dfd = open(dir, O_RDONLY | O_DIRECTORY);
	if (dfd >= 0) {
		(void)fsync(dfd);
		close(dfd);
	}
#else
	(void)dir;
#endif
}

static bool save_mismatch(const fuzz_case *fc, const char *reason, const c64_report_view *ref_r,
							const c64_report_view *jit_r, const c64_guest_context *ref_c,
							const c64_guest_context *jit_c) {
	uint64_t h = UINT64_C(14695981039346656037);
	for (const char *p = reason; *p; ++p)
		h = (h ^ (uint8_t)*p) * UINT64_C(1099511628211);
	h = (h ^ (uint64_t)ref_r->kind ^ ((uint64_t)jit_r->kind << 8)) * UINT64_C(1099511628211);
	if (fc->ninsns > 0)
		h = (h ^ (fc->insns[0] >> 20)) * UINT64_C(1099511628211);

	pthread_mutex_lock(&g_crash_lock);
	uint64_t saved = atomic_load_explicit(&g_saved_crashes, memory_order_relaxed);
	bool dup = false;
	for (uint64_t i = 0; i < saved && i < FUZZ_MAX_CRASHES; ++i) {
		if (atomic_load_explicit(&g_seen_hashes[i], memory_order_relaxed) == h) {
			dup = true;
			break;
		}
	}
	if (!dup && saved < FUZZ_MAX_CRASHES) {
		atomic_store_explicit(&g_seen_hashes[saved], h, memory_order_relaxed);
		atomic_store_explicit(&g_saved_crashes, saved + 1, memory_order_relaxed);
		char dir[600], p_bin[680], p_txt[680], p_bin_tmp[700], p_txt_tmp[700];
		snprintf(dir, sizeof(dir), "%s/crashes", g_workdir);
		mkdir_parents(dir);
		snprintf(p_bin, sizeof(p_bin), "%s/mismatch-%016" PRIx64 ".repro", dir, h);
		snprintf(p_txt, sizeof(p_txt), "%s/mismatch-%016" PRIx64 ".txt", dir, h);
		snprintf(p_bin_tmp, sizeof(p_bin_tmp), "%s.tmp", p_bin);
		snprintf(p_txt_tmp, sizeof(p_txt_tmp), "%s.tmp", p_txt);
		FILE *fb = fopen(p_bin_tmp, "wb");
		if (fb) {
			(void)fwrite(fc, sizeof(*fc), 1, fb);
			(void)fflush(fb);
			(void)fsync(fileno(fb));
			fclose(fb);
			(void)rename(p_bin_tmp, p_bin);
		}
		FILE *ft = fopen(p_txt_tmp, "w");
		if (ft) {
			fprintf(ft, "reason: %s\nva_mode: %u\nseed: 0x%016" PRIx64 "\nbase_seed: 0x%016" PRIx64 "\n",
				reason, fc->va_mode, fc->state_seed, g_base_seed);
			fprintf(ft, "ref: exit=%d pc=0x%" PRIx64 " insns=%" PRIu64 " fault=(%d,%d,0x%" PRIx64 ")\n",
				(int)ref_r->kind, ref_r->pc.value, ref_r->instructions, (int)ref_r->fault.kind,
				(int)ref_r->fault.access, ref_r->fault.address.value);
			fprintf(ft, "jit: exit=%d pc=0x%" PRIx64 " insns=%" PRIu64 " fault=(%d,%d,0x%" PRIx64 ")\n",
				(int)jit_r->kind, jit_r->pc.value, jit_r->instructions, (int)jit_r->fault.kind,
				(int)jit_r->fault.access, jit_r->fault.address.value);
			fprintf(ft, "nzcv: ref=0x%08x jit=0x%08x  sp: ref=0x%" PRIx64 " jit=0x%" PRIx64 "\n",
				ref_c->nzcv, jit_c->nzcv, ref_c->sp, jit_c->sp);
			fprintf(ft, "fpcr: ref=0x%08x jit=0x%08x  fpsr: ref=0x%08x jit=0x%08x\n",
				ref_c->fpcr, jit_c->fpcr, ref_c->fpsr, jit_c->fpsr);
			for (unsigned i = 0; i < 31u; ++i) {
				if (ref_c->x[i] != jit_c->x[i])
					fprintf(ft, "x%-2u: ref=0x%016" PRIx64 " jit=0x%016" PRIx64 "\n", i,
						ref_c->x[i], jit_c->x[i]);
			}
			for (unsigned i = 0; i < 32u; ++i) {
				if (ref_c->v[i].lo != jit_c->v[i].lo || ref_c->v[i].hi != jit_c->v[i].hi)
					fprintf(ft, "v%-2u: ref=%016" PRIx64 ":%016" PRIx64 " jit=%016" PRIx64 ":%016" PRIx64 "\n",
						i, ref_c->v[i].hi, ref_c->v[i].lo, jit_c->v[i].hi, jit_c->v[i].lo);
			}
			fprintf(ft, "insns (%u):\n", fc->ninsns);
			for (uint32_t i = 0; i < fc->ninsns; ++i)
				fprintf(ft, "  [%02u] 0x%08x\n", i, fc->insns[i]);
			(void)fflush(ft);
			(void)fsync(fileno(ft));
			fclose(ft);
			(void)rename(p_txt_tmp, p_txt);
		}
		sync_dir(dir);
		fprintf(stderr, "[MISMATCH] %s (saved %s)\n", reason, p_txt);
	}
	pthread_mutex_unlock(&g_crash_lock);
	return true;
}

static bool compare_results(const c64_report_view *rr, const c64_report_view *jr,
							const c64_engine *re, const c64_engine *je,
							char reason[128]) {
	const c64_guest_context *rc = &re->context;
	const c64_guest_context *jc = &je->context;
	reason[0] = '\0';
	if (rr->kind != jr->kind)
		snprintf(reason, 128, "exit_kind ref=%d jit=%d", (int)rr->kind, (int)jr->kind);
	else if (rr->pc.value != jr->pc.value)
		snprintf(reason, 128, "pc ref=0x%" PRIx64 " jit=0x%" PRIx64, rr->pc.value, jr->pc.value);
	else if (rr->kind == C64_EXIT_SYSCALL && rr->svc_immediate != jr->svc_immediate)
		snprintf(reason, 128, "svc_imm ref=0x%x jit=0x%x", rr->svc_immediate, jr->svc_immediate);
	else if ((rr->kind == C64_EXIT_FAULT || rr->kind == C64_EXIT_BREAKPOINT ||
			rr->kind == C64_EXIT_SYSCALL || rr->kind == C64_EXIT_UNSUPPORTED ||
			rr->kind == C64_EXIT_EXCEPTION) &&
			rr->has_instruction && jr->has_instruction &&
			rr->origin_pc.value != jr->origin_pc.value)
		snprintf(reason, 128, "origin_pc ref=0x%" PRIx64 " jit=0x%" PRIx64,
			rr->origin_pc.value, jr->origin_pc.value);
	else if (rr->kind == C64_EXIT_FAULT &&
			(rr->fault.kind != jr->fault.kind || rr->fault.access != jr->fault.access ||
			rr->fault.address.value != jr->fault.address.value))
		snprintf(reason, 128, "fault ref=(%d,%d,0x%" PRIx64 ") jit=(%d,%d,0x%" PRIx64 ")",
			(int)rr->fault.kind, (int)rr->fault.access, rr->fault.address.value,
			(int)jr->fault.kind, (int)jr->fault.access, jr->fault.address.value);
	else if (rc->sp != jc->sp)
		snprintf(reason, 128, "sp mismatch");
	else if (rc->nzcv != jc->nzcv)
		snprintf(reason, 128, "nzcv ref=0x%08x jit=0x%08x", rc->nzcv, jc->nzcv);
	else if (rc->tpidr_el0 != jc->tpidr_el0)
		snprintf(reason, 128, "tpidr_el0 mismatch");
	else if (rc->fpcr != jc->fpcr)
		snprintf(reason, 128, "fpcr ref=0x%08x jit=0x%08x", rc->fpcr, jc->fpcr);
	else if (re->dit != je->dit)
		snprintf(reason, 128, "dit ref=%d jit=%d", (int)re->dit, (int)je->dit);
	else if (re->sve_ffr != je->sve_ffr)
		snprintf(reason, 128, "sve_ffr ref=0x%04x jit=0x%04x", re->sve_ffr, je->sve_ffr);
	else {
		for (unsigned i = 0; i < 31u && !reason[0]; ++i) {
			if (rc->x[i] != jc->x[i])
				snprintf(reason, 128, "x%u mismatch", i);
		}
		for (unsigned i = 0; i < 32u && !reason[0]; ++i) {
			if (rc->v[i].lo != jc->v[i].lo || rc->v[i].hi != jc->v[i].hi)
				snprintf(reason, 128, "v%u mismatch", i);
		}
		for (unsigned i = 0; i < 16u && !reason[0]; ++i) {
			if (re->sve_p[i] != je->sve_p[i])
				snprintf(reason, 128, "sve_p%u ref=0x%04x jit=0x%04x", i, re->sve_p[i], je->sve_p[i]);
		}
	}
	return reason[0] == '\0';
}

static bool apply_exc_handler(c64_engine *eng, const c64_report_view *rep, const fuzz_case *fc) {
	/* Simulate deterministic guest trap/signal handler recovery so post-exception
		continuation is differentially verified across interpreter and JIT. */
	c64_guest_context *c = c64_engine_context(eng);
	uint64_t code_end = FUZZ_CODE_ADDR + (uint64_t)fc->ninsns * 4u;
	c64_clear_monitor(eng);
	if (rep->kind == C64_EXIT_SYSCALL) {
		c->x[0] = UINT64_C(0x12340000) ^ rep->svc_immediate;
		return c->pc.value >= FUZZ_CODE_ADDR && c->pc.value < code_end;
	}
	if (rep->kind == C64_EXIT_BREAKPOINT || rep->kind == C64_EXIT_UNSUPPORTED ||
		rep->kind == C64_EXIT_EXCEPTION) {
		if (c->pc.value + 4u >= code_end)
			return false;
		c->pc.value += 4u;
		return true;
	}
	if (rep->kind == C64_EXIT_FAULT) {
		if (rep->fault.access == C64_ACCESS_FETCH) {
			if (fc->ninsns < 2u)
				return false;
			c->pc.value = code_end - 4u; /* Resume at terminal BRK #0 */
			return true;
		}
		/* Data fault: repair X12 if it holds the faulting address, or step past fault. */
		if (c->x[12] < FUZZ_DATA_ADDR || c->x[12] >= FUZZ_DATA_ADDR + FUZZ_DATA_SIZE - 64u)
			c->x[12] = FUZZ_DATA_ADDR + 0x100u;
		else if (c->pc.value + 4u < code_end)
			c->pc.value += 4u;
		else
			return false;
		return true;
	}
	return false;
}

static bool diff_one(c64_engine *ref, c64_engine *jit, const fuzz_case *fc, bool verbose,
					bool recover_exc) {
	uint8_t data_init[FUZZ_DATA_SIZE];
	init_guest_state(ref, fc, data_init);
	*c64_engine_context(jit) = *c64_engine_context(ref);
	memcpy(jit->sve_p, ref->sve_p, sizeof(jit->sve_p));
	jit->sve_ffr = ref->sve_ffr;
	jit->dit = ref->dit;
	c64_clear_monitor(ref);
	c64_clear_monitor(jit);
	c64_interrupt_clear();

	if (!load_case_into(ref, fc, data_init) || !load_case_into(jit, fc, data_init))
		return true;

#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_tls_case = fc;
#endif
	c64_budget b = {.present = true, .instructions = FUZZ_BUDGET};
	c64_report_view rr = c64_engine_run(ref, b);
	c64_report_view jr = c64_engine_run(jit, b);

	record_coverage(fc, rr.kind);
	if (c64_native_available())
		atomic_fetch_add_explicit(&g_jit_execs, 1, memory_order_relaxed);

	const c64_guest_context *rc = c64_engine_context(ref);
	const c64_guest_context *jc = c64_engine_context(jit);

	char reason[128] = {0};
	bool fast_stores = __atomic_load_n(&jit->vm->threaded, __ATOMIC_ACQUIRE);
	if (compare_results(&rr, &jr, ref, jit, reason)) {
		uint8_t rmem[FUZZ_DATA_SIZE], jmem[FUZZ_DATA_SIZE];
		c64_fault f1 = {0}, f2 = {0};
		if (c64_vm_read(c64_engine_memory(ref), FUZZ_DATA_ADDR, rmem, sizeof(rmem), &f1) == C64_OK &&
			c64_vm_read(c64_engine_memory(jit), FUZZ_DATA_ADDR, jmem, sizeof(jmem), &f2) == C64_OK) {
			/* Under C64_FAST_STORES (skip_gen), a single Direct-VA store straddling
				a page boundary whose second page faults may leave partial bytes on
				the mapped page (ARM ARM B2.7.2/D1.14 CONSTRAINED UNPREDICTABLE). */
			bool xpage_store_fault = fast_stores && rr.kind == C64_EXIT_FAULT &&
									rr.fault.access == C64_ACCESS_WRITE &&
									(rr.fault.address.value & 0xfffu) == 0 &&
									rr.fault.address.value > FUZZ_DATA_ADDR &&
									rr.fault.address.value <= FUZZ_DATA_ADDR + FUZZ_DATA_SIZE;
			if (xpage_store_fault) {
				size_t end = (size_t)(rr.fault.address.value - FUZZ_DATA_ADDR);
				size_t start = end > 64u ? end - 64u : 0u;
				if ((start > 0 && memcmp(rmem, jmem, start) != 0) ||
					(end < sizeof(rmem) && memcmp(rmem + end, jmem + end, sizeof(rmem) - end) != 0)) {
					snprintf(reason, sizeof(reason), "guest_memory mismatch");
				} else if (memcmp(rmem + start, jmem + start, end - start) != 0) {
					(void)c64_vm_write(c64_engine_memory(ref), FUZZ_DATA_ADDR + start,
									jmem + start, end - start, &f1);
				}
			} else if (memcmp(rmem, jmem, sizeof(rmem)) != 0) {
				snprintf(reason, sizeof(reason), "guest_memory mismatch");
			}
		}
	}

	/* Optional synchronous exception recovery & continuation check. */
	if (!reason[0] && recover_exc &&
		(rr.kind == C64_EXIT_FAULT || rr.kind == C64_EXIT_SYSCALL ||
		rr.kind == C64_EXIT_BREAKPOINT || rr.kind == C64_EXIT_UNSUPPORTED ||
		rr.kind == C64_EXIT_EXCEPTION)) {
		bool r_cont = apply_exc_handler(ref, &rr, fc);
		bool j_cont = apply_exc_handler(jit, &jr, fc);
		if (r_cont && j_cont) {
			c64_budget rb = {.present = true, .instructions = 128u};
			c64_report_view rr2 = c64_engine_run(ref, rb);
			c64_report_view jr2 = c64_engine_run(jit, rb);
			atomic_fetch_add_explicit(&g_exc_recoveries, 1, memory_order_relaxed);
			if (!compare_results(&rr2, &jr2, ref, jit, reason)) {
				char wrapped[128];
				snprintf(wrapped, sizeof(wrapped), "exc_resume: %.108s", reason);
				snprintf(reason, sizeof(reason), "%s", wrapped);
				rr = rr2;
				jr = jr2;
			} else {
				uint8_t rmem[FUZZ_DATA_SIZE], jmem[FUZZ_DATA_SIZE];
				c64_fault f1 = {0}, f2 = {0};
				if (c64_vm_read(c64_engine_memory(ref), FUZZ_DATA_ADDR, rmem, sizeof(rmem), &f1) ==
						C64_OK &&
					c64_vm_read(c64_engine_memory(jit), FUZZ_DATA_ADDR, jmem, sizeof(jmem), &f2) ==
						C64_OK) {
					bool xpage2 = fast_stores && rr2.kind == C64_EXIT_FAULT &&
								rr2.fault.access == C64_ACCESS_WRITE &&
								(rr2.fault.address.value & 0xfffu) == 0 &&
								rr2.fault.address.value > FUZZ_DATA_ADDR &&
								rr2.fault.address.value <= FUZZ_DATA_ADDR + FUZZ_DATA_SIZE;
					bool bad_mem = false;
					if (xpage2) {
						size_t end = (size_t)(rr2.fault.address.value - FUZZ_DATA_ADDR);
						size_t start = end > 64u ? end - 64u : 0u;
						bad_mem = (start > 0 && memcmp(rmem, jmem, start) != 0) ||
								(end < sizeof(rmem) &&
								memcmp(rmem + end, jmem + end, sizeof(rmem) - end) != 0);
					} else {
						bad_mem = memcmp(rmem, jmem, sizeof(rmem)) != 0;
					}
					if (bad_mem) {
						snprintf(reason, sizeof(reason), "exc_resume: guest_memory mismatch");
						rr = rr2;
						jr = jr2;
					}
				}
			}
		}
	}
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_tls_case = NULL;
#endif

	if (reason[0]) {
		atomic_fetch_add_explicit(&g_mismatches, 1, memory_order_relaxed);
		if (verbose)
			fprintf(stderr, "REPRO MISMATCH: %s\n", reason);
		else
			(void)save_mismatch(fc, reason, &rr, &jr, rc, jc);
		return false;
	}
	return true;
}

typedef struct {
	c64_engine *eng;
	pthread_barrier_t *gate;
	c64_budget budget;
	c64_report_view rep;
} mt_guest_arg;

static void *mt_guest_runner(void *arg) {
	mt_guest_arg *a = (mt_guest_arg *)arg;
	(void)pthread_barrier_wait(a->gate);
	a->rep = c64_engine_run(a->eng, a->budget);
	return NULL;
}

static void fuzz_mt_shared_jit(rng_t *r) {
	/* Multi-threaded shared-VM + shared-JIT differential & atomic concurrency test:
		spawns 2..4 concurrent guest threads via c64_engine_create_thread_with_jit
		synchronized at a start barrier to stress concurrent JIT compilation,
		superblock chaining, Direct-VA thread safety, and shared atomic counters. */
	static const uint32_t va_modes[] = {C64_VA_AUTO, C64_VA_BIASED, C64_VA_PORTABLE};
	c64_va_mode vmode = (c64_va_mode)va_modes[rng_range(r, 3u)];
	if (g_portable_only)
		vmode = C64_VA_PORTABLE;
	unsigned nt = 2u + rng_range(r, 3u); /* 2, 3, or 4 guest threads */
	bool atomic_mode = (rng_u32(r) & 1u) != 0;

	c64_engine *parent = NULL;
	if (!setup_engine(&parent, C64_ENGINE_JIT, vmode))
		return;
	__atomic_store_n(&parent->vm->threaded, true, __ATOMIC_RELEASE);

	fuzz_case fc;
	memset(&fc, 0, sizeof(fc));
	fc.magic = FUZZ_REPRO_MAGIC;
	fc.va_mode = (uint32_t)vmode;
	fc.state_seed = rng_next(r);

	uint8_t data_init[FUZZ_DATA_SIZE];
	memset(data_init, 0, sizeof(data_init));
	uint32_t iters = 16u;
	uint64_t init_counter = rng_u32(r) & 0xffffu;
	uint32_t atomic_kind = rng_range(r, 4u);

	if (atomic_mode) {
		/* Sub-mode B: all threads hammer shared counter at [X0] with LSE or LL/SC atomics. */
		c64_store_le64(data_init, init_counter);
		unsigned idx = 0;
		fc.insns[idx++] = 0xd2800007u | (iters << 5); /* MOV X7, #iters */
		fc.insns[idx++] = 0xd2800021u; /* MOV X1, #1 */
		unsigned loop = idx;
		if (atomic_kind == 0) {
			fc.insns[idx++] = 0xf8e1001fu; /* LDADDAL X1, XZR, [X0] */
		} else if (atomic_kind == 1) {
			fc.insns[idx++] = 0xb8e1001fu; /* LDADDAL W1, WZR, [X0] */
		} else if (atomic_kind == 2) {
			/* CASAL 64-bit retry loop */
			unsigned cas_retry = idx;
			fc.insns[idx++] = 0xf9400002u; /* LDR X2, [X0] */
			fc.insns[idx++] = 0xaa0203e4u; /* MOV X4, X2 */
			fc.insns[idx++] = 0x91000443u; /* ADD X3, X2, #1 */
			fc.insns[idx++] = 0xc8e2fc03u; /* CASAL X2, X3, [X0] */
			fc.insns[idx++] = 0xeb04005fu; /* CMP X2, X4 */
			int32_t crel = (int32_t)cas_retry - (int32_t)idx;
			fc.insns[idx++] = 0x54000001u | (((uint32_t)crel & 0x7ffffu) << 5); /* B.NE cas_retry */
		} else {
			/* LDAXR + ADD + STLXR 64-bit retry loop */
			unsigned ll_retry = idx;
			fc.insns[idx++] = 0xc85ffc02u; /* LDAXR X2, [X0] */
			fc.insns[idx++] = 0x91000442u; /* ADD X2, X2, #1 */
			fc.insns[idx++] = 0xc803fc02u; /* STLXR W3, X2, [X0] */
			int32_t lrel = (int32_t)ll_retry - (int32_t)idx;
			fc.insns[idx++] = 0x35000003u | (((uint32_t)lrel & 0x7ffffu) << 5); /* CBNZ W3, ll_retry */
		}
		fc.insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
		int32_t rel = (int32_t)loop - (int32_t)idx;
		fc.insns[idx++] = 0x54000001u | (((uint32_t)rel & 0x7ffffu) << 5); /* B.NE loop */
		fc.insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
		fc.ninsns = idx;
	} else {
		/* Sub-mode A: disjoint-slice parallel differential on shared hot multi-block code.
			Only ALU + Vector + local [SP, #imm] loads/stores so slices cannot overlap. */
		unsigned idx = 0;
		uint32_t cnt = 2u + rng_range(r, 4u);
		fc.insns[idx++] = 0xd2800007u | (cnt << 5); /* MOV X7, #cnt */
		unsigned loop = idx;
		for (unsigned b = 0; b < 6u; ++b) {
			uint32_t pick = rng_range(r, 10u);
			uint32_t w;
			if (pick < 4u)
				w = gen_scalar_alu(r);
			else if (pick < 8u) {
				/* Keep vector ops register-only so threads cannot touch sibling slices. */
				w = gen_vector_fp(r);
				c64_helper vh = {0};
				if (c64_helper_classify(w, &vh) &&
					(vh.count || (vh.effects.read_state & C64_H_MEM) ||
					(vh.effects.write_state & C64_H_MEM)))
					w = gen_scalar_alu(r);
			} else {
				/* Bounded [SP, #imm] 64-bit load/store within thread's private 2 KiB slice. */
				uint32_t load = rng_u32(r) & 1u;
				uint32_t rt = pick_gpr_no_sp(r);
				w = 0xf90003e0u | (load << 22) | ((rng_u32(r) & 0x1fu) << 10) | rt;
			}
			/* Keep X7 (loop counter) and SP intact. */
			if ((w & 31u) == 7u || (w & 31u) == 31u)
				w = (w & ~31u) | 6u;
			fc.insns[idx++] = w;
		}
		fc.insns[idx++] = 0xf10004e7u; /* SUBS X7, X7, #1 */
		int32_t rel = (int32_t)loop - (int32_t)idx;
		fc.insns[idx++] = 0x54000001u | (((uint32_t)rel & 0x7ffffu) << 5); /* B.NE loop */
		fc.insns[idx++] = UINT32_C(0xd4200000); /* BRK #0 */
		fc.ninsns = idx;
		for (unsigned i = 0; i < FUZZ_DATA_SIZE; i += 8u)
			c64_store_le64(data_init + i, rng_next(r));
	}

	if (!load_case_into(parent, &fc, data_init)) {
		c64_engine_destroy(parent);
		return;
	}

	c64_engine *threads[4] = {0};
	c64_guest_context init_ctxs[4];
	threads[0] = parent;
	bool ok_create = true;
	for (unsigned t = 1; t < nt; ++t) {
		if (c64_engine_create_thread_with_jit(parent, NULL, &threads[t]) != C64_OK) {
			ok_create = false;
			break;
		}
	}
	if (!ok_create) {
		for (unsigned t = 1; t < nt; ++t)
			if (threads[t])
				c64_engine_destroy(threads[t]);
		c64_engine_destroy(parent);
		return;
	}

	for (unsigned t = 0; t < nt; ++t) {
		c64_guest_context *ctx = c64_engine_context(threads[t]);
		memset(ctx, 0, sizeof(*ctx));
		ctx->pc.value = FUZZ_CODE_ADDR;
		ctx->sp = FUZZ_DATA_ADDR + t * 0x800u + 0x200u;
		ctx->nzcv = (rng_u32(r) & 0xfu) << 28;
		ctx->tpidr_el0 = rng_next(r);
		if (atomic_mode) {
			ctx->x[0] = FUZZ_DATA_ADDR;
		} else {
			for (unsigned g = 0; g < 31u; ++g)
				ctx->x[g] = ((g & 3u) == 0 && g <= 20u)
								? (FUZZ_DATA_ADDR + t * 0x800u + 0x100u)
								: rng_next(r);
			for (unsigned v = 0; v < 32u; ++v) {
				ctx->v[v].lo = rng_next(r);
				ctx->v[v].hi = rng_next(r);
			}
		}
		init_ctxs[t] = *ctx;
	}

	pthread_barrier_t gate;
	pthread_barrier_init(&gate, NULL, nt);
	pthread_t tids[4];
	mt_guest_arg args[4];
	c64_budget bud = {.present = true, .instructions = atomic_mode ? 4096u : FUZZ_BUDGET};
	for (unsigned t = 0; t < nt; ++t) {
		args[t] = (mt_guest_arg){.eng = threads[t], .gate = &gate, .budget = bud};
		if (pthread_create(&tids[t], NULL, mt_guest_runner, &args[t]) != 0) {
			/* Unlikely; clean up cleanly if pthread_create fails. */
			for (unsigned j = 0; j < t; ++j)
				pthread_join(tids[j], NULL);
			pthread_barrier_destroy(&gate);
			for (unsigned j = 1; j < nt; ++j)
				c64_engine_destroy(threads[j]);
			c64_engine_destroy(parent);
			return;
		}
	}
	for (unsigned t = 0; t < nt; ++t)
		pthread_join(tids[t], NULL);
	pthread_barrier_destroy(&gate);

	if (atomic_mode) {
		uint8_t out_mem[8] = {0};
		c64_fault flt = {0};
		bool all_brk = true;
		for (unsigned t = 0; t < nt; ++t)
			if (args[t].rep.kind != C64_EXIT_BREAKPOINT)
				all_brk = false;
		if (all_brk &&
			c64_vm_read(c64_engine_memory(parent), FUZZ_DATA_ADDR, out_mem, 8, &flt) == C64_OK) {
			uint64_t got = c64_load_le64(out_mem);
			uint64_t exp = (atomic_kind == 1)
								? ((init_counter + (uint64_t)nt * iters) & UINT32_MAX)
								: (init_counter + (uint64_t)nt * iters);
			uint64_t cmp_got = (atomic_kind == 1) ? (got & UINT32_MAX) : got;
			if (cmp_got != exp) {
				char reason[128];
				snprintf(reason, sizeof(reason),
					"mt_atomic(kind=%u,nt=%u) got=%" PRIu64 " exp=%" PRIu64,
					atomic_kind, nt, cmp_got, exp);
				atomic_fetch_add_explicit(&g_mismatches, 1, memory_order_relaxed);
				(void)save_mismatch(&fc, reason, &args[0].rep, &args[0].rep,
					&init_ctxs[0], c64_engine_context(threads[0]));
			}
		}
	} else {
		/* Verify each thread's final registers + private 2 KiB slice against reference interpreter. */
		c64_engine *ref = NULL;
		if (setup_engine(&ref, C64_ENGINE_INTERP, C64_VA_PORTABLE)) {
			uint8_t jmem[FUZZ_DATA_SIZE];
			c64_fault f1 = {0}, f2 = {0};
			bool have_jmem = c64_vm_read(c64_engine_memory(parent), FUZZ_DATA_ADDR, jmem,
								sizeof(jmem), &f1) == C64_OK;
			for (unsigned t = 0; t < nt; ++t) {
				if (!load_case_into(ref, &fc, data_init))
					break;
				*c64_engine_context(ref) = init_ctxs[t];
				memset(ref->sve_p, 0, sizeof(ref->sve_p));
				ref->sve_ffr = 0;
				ref->dit = false;
				c64_clear_monitor(ref);
				c64_report_view rr = c64_engine_run(ref, bud);
				char reason[128] = {0};
				if (compare_results(&rr, &args[t].rep, ref, threads[t], reason) && have_jmem) {
					uint8_t rslice[0x800u];
					if (c64_vm_read(c64_engine_memory(ref), FUZZ_DATA_ADDR + t * 0x800u,
							rslice, sizeof(rslice), &f2) == C64_OK &&
						memcmp(rslice, jmem + t * 0x800u, sizeof(rslice)) != 0)
						snprintf(reason, sizeof(reason), "mt_slice(t=%u) memory mismatch", t);
				}
				if (reason[0]) {
					char full[128];
					snprintf(full, sizeof(full), "mt(t=%u/%u): %.96s", t, nt, reason);
					atomic_fetch_add_explicit(&g_mismatches, 1, memory_order_relaxed);
					(void)save_mismatch(&fc, full, &rr, &args[t].rep,
						c64_engine_context(ref), c64_engine_context(threads[t]));
					break;
				}
			}
			c64_engine_destroy(ref);
		}
	}

	record_coverage(&fc, args[0].rep.kind);
	atomic_fetch_add_explicit(&g_mt_execs, 1, memory_order_relaxed);
	if (c64_native_available())
		atomic_fetch_add_explicit(&g_jit_execs, 1, memory_order_relaxed);

	/* Destroy all child thread engines before parent (which owns VM + shared JIT backend). */
	for (unsigned t = 1; t < nt; ++t)
		c64_engine_destroy(threads[t]);
	c64_engine_destroy(parent);
}

static void fuzz_elf_and_artifact(rng_t *r) {
	/* 1. Mutated ELF64 header fuzzing */
	uint8_t buf[512];
	for (size_t i = 0; i < sizeof(buf); i += 8u)
		c64_store_le64(buf + i, rng_next(r));
	buf[0] = 0x7f;
	buf[1] = 'E';
	buf[2] = 'L';
	buf[3] = 'F';
	buf[4] = 2; /* ELF64 */
	buf[5] = 1; /* Little-endian */
	buf[6] = 1; /* Version */
	buf[18] = 183; /* EM_AARCH64 */
	buf[19] = 0;
	c64_elf elf = {0};
	if (c64_elf_parse((c64_byte_span){buf, sizeof(buf)}, C64_PIE_BASE, &elf) == C64_OK) {
		c64_functions funcs = {0};
		c64_elf_functions(&elf, &funcs);
		c64_elf_destroy(&elf);
	}
	atomic_fetch_add_explicit(&g_elf_execs, 1, memory_order_relaxed);

	/* 2. Mutated wire artifact decode + validate fuzzing */
	c64_artifact art;
	if (c64_artifact_decode((c64_byte_span){buf, sizeof(buf)}, &art) == C64_OK)
		(void)c64_artifact_validate(&art);
	atomic_fetch_add_explicit(&g_art_execs, 1, memory_order_relaxed);
}

static void fuzz_async_interrupt(unsigned tid, rng_t *r, c64_engine *ref, c64_engine *jit) {
	/* Asynchronous host signal (SIGUSR1 -> c64_signal_interrupt) differential test:
		arms the background IRQ pacer while JIT executes multi-block loops under both
		budgeted (exact=2) and open-budget threaded async_irq (exact=4) regimes,
		resuming on each C64_EXIT_LIMIT preemption and verifying bit-exact state
		and memory against the un-interrupted interpreter oracle. */
	fuzz_case fc;
	generate_irq_case(r, &fc);
	uint8_t data_init[FUZZ_DATA_SIZE];
	init_guest_state(ref, &fc, data_init);
	*c64_engine_context(jit) = *c64_engine_context(ref);
	memcpy(jit->sve_p, ref->sve_p, sizeof(jit->sve_p));
	jit->sve_ffr = ref->sve_ffr;
	jit->dit = ref->dit;
	c64_clear_monitor(ref);
	c64_clear_monitor(jit);
	c64_interrupt_clear();

	if (!load_case_into(ref, &fc, data_init) || !load_case_into(jit, &fc, data_init))
		return;

	/* Reference oracle runs uninterrupted to completion. */
	c64_budget total_bud = {.present = true, .instructions = 4096u};
	c64_report_view rr = c64_engine_run(ref, total_bud);
	if (rr.kind == C64_EXIT_LIMIT)
		return;

	bool open_async = (rng_u32(r) & 1u) != 0;
	bool prev_threaded = __atomic_load_n(&jit->vm->threaded, __ATOMIC_RELAXED);
	if (open_async)
		__atomic_store_n(&jit->vm->threaded, true, __ATOMIC_RELEASE);

#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_tls_case = &fc;
#endif
#if defined(__linux__)
	sigset_t usr1_set;
	sigemptyset(&usr1_set);
	sigaddset(&usr1_set, SIGUSR1);
	(void)pthread_sigmask(SIG_UNBLOCK, &usr1_set, NULL);
#endif
	atomic_store_explicit(&g_worker_irq_armed[tid], 1u, memory_order_release);

	c64_report_view jr = {0};
	unsigned slices = 0;
	unsigned zero_progress = 0;
	for (; slices < 512u; ++slices) {
		/* c64_signal_interrupt() intentionally clamps regs[R_T3] to force an early
			C64_EXIT_LIMIT preemption, so resume with a fresh slice budget just like
			the desktop scheduler while capping total slices and zero-progress streaks
			to guarantee termination under both native RV64 and slower QEMU TCG. */
		c64_budget step_bud = open_async
			? (c64_budget){.present = false, .instructions = 0}
			: total_bud;
		jr = c64_engine_run(jit, step_bud);
		if (jr.kind == C64_EXIT_LIMIT && c64_interrupt_pending()) {
			c64_interrupt_clear();
			atomic_fetch_add_explicit(&g_irq_deliveries, 1, memory_order_relaxed);
			if (jr.instructions == 0) {
				if (++zero_progress >= 64u)
					break;
			} else {
				zero_progress = 0;
			}
			continue;
		}
		break;
	}

	atomic_store_explicit(&g_worker_irq_armed[tid], 0u, memory_order_release);
#if defined(__linux__)
	(void)pthread_sigmask(SIG_BLOCK, &usr1_set, NULL);
	struct timespec zero_ts = {0, 0};
	while (sigtimedwait(&usr1_set, NULL, &zero_ts) == SIGUSR1)
		;
#endif
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_tls_case = NULL;
#endif
	c64_interrupt_clear();
	if (open_async)
		__atomic_store_n(&jit->vm->threaded, prev_threaded, __ATOMIC_RELEASE);

	record_coverage(&fc, rr.kind);
	atomic_fetch_add_explicit(&g_irq_execs, 1, memory_order_relaxed);
	if (c64_native_available())
		atomic_fetch_add_explicit(&g_jit_execs, 1, memory_order_relaxed);

	char reason[128] = {0};
	if (compare_results(&rr, &jr, ref, jit, reason)) {
		uint8_t rmem[FUZZ_DATA_SIZE], jmem[FUZZ_DATA_SIZE];
		c64_fault f1 = {0}, f2 = {0};
		if (c64_vm_read(c64_engine_memory(ref), FUZZ_DATA_ADDR, rmem, sizeof(rmem), &f1) == C64_OK &&
			c64_vm_read(c64_engine_memory(jit), FUZZ_DATA_ADDR, jmem, sizeof(jmem), &f2) == C64_OK &&
			memcmp(rmem, jmem, sizeof(rmem)) != 0)
			snprintf(reason, sizeof(reason), "irq guest_memory mismatch");
	}
	if (reason[0]) {
		char full[128];
		snprintf(full, sizeof(full), "irq(open=%d,slices=%u): %.88s", (int)open_async, slices, reason);
		atomic_fetch_add_explicit(&g_mismatches, 1, memory_order_relaxed);
		(void)save_mismatch(&fc, full, &rr, &jr, c64_engine_context(ref), c64_engine_context(jit));
	}
}

#if defined(__linux__)
static void *irq_pacer_main(void *arg) {
	(void)arg;
	rng_t r = {g_base_seed ^ UINT64_C(0x517cc1b727220a95)};
	while (!g_stop) {
		struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)(80000u + rng_range(&r, 160000u))};
		(void)nanosleep(&ts, NULL);
		for (unsigned t = 0; t < g_threads; ++t) {
			if (atomic_load_explicit(&g_worker_irq_armed[t], memory_order_acquire) != 0)
				(void)pthread_kill(g_worker_tids[t], SIGUSR1);
		}
	}
	return NULL;
}
#endif

static void *worker_main(void *arg) {
	unsigned slot = (unsigned)(uintptr_t)arg;
	unsigned tid = g_replay_mode ? g_replay_tid : slot;
	g_worker_tids[slot] = pthread_self();
#if defined(__linux__)
	/* Keep SIGUSR1 blocked except inside the armed JIT window of fuzz_async_interrupt. */
	sigset_t usr1_blk;
	sigemptyset(&usr1_blk);
	sigaddset(&usr1_blk, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &usr1_blk, NULL);
#endif
	rng_t r = {g_replay_mode
				? g_replay_rng
				: (g_base_seed ^ ((uint64_t)(tid + 1u) * UINT64_C(0x9e3779b97f4a7c15)))};
	c64_engine *ref = NULL;
	c64_engine *jit_direct = NULL, *jit_port = NULL;
	c64_va_mode direct_mode = (tid & 1u) ? C64_VA_BIASED : C64_VA_AUTO;
	bool fast_epoch = (tid & 2u) != 0;
	uint64_t local_iters = g_replay_mode ? g_replay_start : 0;
	if (g_replay_mode && ((local_iters / FUZZ_RESET_INTERVAL) & 1u) != 0) {
		direct_mode = (direct_mode == C64_VA_AUTO) ? C64_VA_BIASED : C64_VA_AUTO;
		fast_epoch = !fast_epoch;
	}
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_tls_tid = tid;
#endif

	while (!g_stop) {
		if (g_replay_mode && local_iters - g_replay_start >= g_replay_count) {
			g_stop = 1;
			break;
		}
		atomic_store_explicit(&g_worker_iters[slot], local_iters, memory_order_relaxed);
		atomic_store_explicit(&g_worker_rng[slot], r.s, memory_order_relaxed);
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
		g_tls_iter = local_iters;
		g_tls_rng = r.s;
#endif
		if (g_mode == MODE_ELF) {
			fuzz_elf_and_artifact(&r);
			++local_iters;
			atomic_fetch_add_explicit(&g_execs, 1, memory_order_relaxed);
			continue;
		}
		if (g_mode == MODE_MT) {
			fuzz_mt_shared_jit(&r);
			++local_iters;
			atomic_fetch_add_explicit(&g_execs, 1, memory_order_relaxed);
			continue;
		}
		if (!ref || (local_iters % FUZZ_RESET_INTERVAL) == 0) {
			if (ref)
				c64_engine_destroy(ref);
			if (jit_direct)
				c64_engine_destroy(jit_direct);
			if (jit_port)
				c64_engine_destroy(jit_port);
			ref = jit_direct = jit_port = NULL;
			/* Keep at most one 32 GiB Direct-VA aperture per worker thread so
				multi-threaded campaigns stay comfortably inside RV64 Sv39 VA space,
				alternating C64_VA_AUTO and C64_VA_BIASED across reset epochs. */
			direct_mode = (direct_mode == C64_VA_AUTO) ? C64_VA_BIASED : C64_VA_AUTO;
			fast_epoch = !fast_epoch;
			if (!setup_engine(&ref, C64_ENGINE_INTERP, C64_VA_PORTABLE) ||
				!setup_engine(&jit_port, C64_ENGINE_JIT, C64_VA_PORTABLE))
				break;
			if (!g_portable_only && !setup_engine(&jit_direct, C64_ENGINE_JIT, direct_mode))
				jit_direct = NULL;
			/* Alternate C64_FAST_STORES (superblocks, vector-loop pinning, diamonds) per epoch.
				Keep ref->vm->threaded in sync so exclusive-monitor semantics match. */
			if (fast_epoch) {
				__atomic_store_n(&ref->vm->threaded, true, __ATOMIC_RELEASE);
				__atomic_store_n(&jit_port->vm->threaded, true, __ATOMIC_RELEASE);
				if (jit_direct)
					__atomic_store_n(&jit_direct->vm->threaded, true, __ATOMIC_RELEASE);
			}
		}
		if (g_mode == MODE_IRQ) {
			c64_engine *jit = ((local_iters & 3u) == 0 || !jit_direct) ? jit_port : jit_direct;
			fuzz_async_interrupt(slot, &r, ref, jit);
			++local_iters;
			atomic_fetch_add_explicit(&g_execs, 1, memory_order_relaxed);
			continue;
		}
		fuzz_case fc;
		generate_case(&r, g_mode, &fc);
		if (g_mode == MODE_CFG)
			atomic_fetch_add_explicit(&g_cfg_execs, 1, memory_order_relaxed);
		if (g_mode == MODE_EXC)
			atomic_fetch_add_explicit(&g_exc_execs, 1, memory_order_relaxed);
		c64_engine *jit;
		if (fc.va_mode == C64_VA_PORTABLE || !jit_direct) {
			fc.va_mode = C64_VA_PORTABLE;
			jit = jit_port;
		} else {
			fc.va_mode = (uint32_t)direct_mode;
			jit = jit_direct;
		}
		bool recover_exc = (g_mode == MODE_EXC) || ((local_iters & 3u) == 0);
		(void)diff_one(ref, jit, &fc, g_replay_mode, recover_exc);
		if ((local_iters & 63u) == 0)
			fuzz_elf_and_artifact(&r);
		if (g_mode == MODE_MIXED && (local_iters & 127u) == 64u)
			fuzz_async_interrupt(slot, &r, ref, jit_direct ? jit_direct : jit_port);
		if (g_mode == MODE_MIXED && (local_iters & 255u) == 128u)
			fuzz_mt_shared_jit(&r);
		++local_iters;
		atomic_fetch_add_explicit(&g_execs, 1, memory_order_relaxed);
	}

	atomic_store_explicit(&g_worker_irq_armed[slot], 0u, memory_order_release);
	if (ref)
		c64_engine_destroy(ref);
	if (jit_direct)
		c64_engine_destroy(jit_direct);
	if (jit_port)
		c64_engine_destroy(jit_port);
	return NULL;
}

static const char *mode_name(fuzz_mode m) {
	switch (m) {
	case MODE_SCALAR: return "scalar";
	case MODE_VECTOR: return "vector";
	case MODE_MEM: return "mem";
	case MODE_ELF: return "elf";
	case MODE_CFG: return "cfg";
	case MODE_MT: return "mt";
	case MODE_EXC: return "exc";
	case MODE_IRQ: return "irq";
	case MODE_SVE: return "sve";
	default: return "mixed";
	}
}

static void write_status(void) {
	time_t now = time(NULL);
	double elapsed = (double)(now - g_start_time);
	if (elapsed < 1.0)
		elapsed = 1.0;
	uint64_t execs = atomic_load_explicit(&g_execs, memory_order_relaxed);
	uint64_t jits = atomic_load_explicit(&g_jit_execs, memory_order_relaxed);
	uint64_t cfgs = atomic_load_explicit(&g_cfg_execs, memory_order_relaxed);
	uint64_t mts = atomic_load_explicit(&g_mt_execs, memory_order_relaxed);
	uint64_t excs = atomic_load_explicit(&g_exc_execs, memory_order_relaxed);
	uint64_t exc_rec = atomic_load_explicit(&g_exc_recoveries, memory_order_relaxed);
	uint64_t irqs = atomic_load_explicit(&g_irq_execs, memory_order_relaxed);
	uint64_t irq_del = atomic_load_explicit(&g_irq_deliveries, memory_order_relaxed);
	uint64_t elfs = atomic_load_explicit(&g_elf_execs, memory_order_relaxed);
	uint64_t arts = atomic_load_explicit(&g_art_execs, memory_order_relaxed);
	uint64_t mism = atomic_load_explicit(&g_mismatches, memory_order_relaxed);
	uint64_t saved = atomic_load_explicit(&g_saved_crashes, memory_order_relaxed);
	unsigned scov = count_scalar_cov();
	unsigned hcov = count_helper_cov();
	unsigned ecov = count_exit_cov();
	double eps = (double)execs / elapsed;

	mkdir_parents(g_workdir);
	char tmp[600], dst[600];
	snprintf(tmp, sizeof(tmp), "%s/status.json.tmp", g_workdir);
	snprintf(dst, sizeof(dst), "%s/status.json", g_workdir);
	FILE *f = fopen(tmp, "w");
	if (f) {
		fprintf(f,
			"{\n"
			"  \"pid\": %ld,\n"
			"  \"mode\": \"%s\",\n"
			"  \"base_seed\": \"0x%016" PRIx64 "\",\n"
			"  \"portable_va\": %s,\n"
			"  \"native_jit\": %s,\n"
			"  \"threads\": %u,\n"
			"  \"uptime_sec\": %" PRIu64 ",\n"
			"  \"execs\": %" PRIu64 ",\n"
			"  \"execs_per_sec\": %.1f,\n"
			"  \"jit_execs\": %" PRIu64 ",\n"
			"  \"cfg_execs\": %" PRIu64 ",\n"
			"  \"mt_execs\": %" PRIu64 ",\n"
			"  \"exc_execs\": %" PRIu64 ",\n"
			"  \"exc_recoveries\": %" PRIu64 ",\n"
			"  \"irq_execs\": %" PRIu64 ",\n"
			"  \"irq_deliveries\": %" PRIu64 ",\n"
			"  \"elf_execs\": %" PRIu64 ",\n"
			"  \"artifact_execs\": %" PRIu64 ",\n"
			"  \"mismatches\": %" PRIu64 ",\n"
			"  \"saved_crashes\": %" PRIu64 ",\n"
			"  \"scalar_opcodes_covered\": %u,\n"
			"  \"helper_forms_covered\": %u,\n"
			"  \"exit_kinds_covered\": %u,\n"
			"  \"worker_iters\": [",
			(long)getpid(), mode_name(g_mode), g_base_seed,
			g_portable_only ? "true" : "false",
			c64_native_available() ? "true" : "false",
			g_threads, (uint64_t)(now - g_start_time), execs, eps, jits, cfgs, mts, excs, exc_rec,
			irqs, irq_del, elfs, arts, mism, saved, scov, hcov, ecov);
		for (unsigned t = 0; t < g_threads; ++t) {
			uint64_t it = atomic_load_explicit(&g_worker_iters[t], memory_order_relaxed);
			fprintf(f, "%s%" PRIu64, t ? ", " : "", it);
		}
		fprintf(f, "],\n  \"worker_rng\": [");
		for (unsigned t = 0; t < g_threads; ++t) {
			uint64_t rs = atomic_load_explicit(&g_worker_rng[t], memory_order_relaxed);
			fprintf(f, "%s\"0x%016" PRIx64 "\"", t ? ", " : "", rs);
		}
		fprintf(f, "],\n  \"updated_epoch\": %ld\n}\n", (long)now);
		(void)fflush(f);
		(void)fsync(fileno(f));
		fclose(f);
		(void)rename(tmp, dst);
	}
	printf("[fuzz] uptime=%" PRIu64 "s mode=%s jit=%s execs=%" PRIu64 " (%.1f/s) "
		"mt=%" PRIu64 " exc_rec=%" PRIu64 " irq=%" PRIu64 "/%" PRIu64
		" cov(scalar=%u/73 helper=%u/%u exit=%u) mismatches=%" PRIu64 " saved=%" PRIu64 "\n",
		(uint64_t)(now - g_start_time), mode_name(g_mode), c64_native_available() ? "on" : "off",
		execs, eps, mts, exc_rec, irqs, irq_del, scov, hcov, (unsigned)C64_HELPER_COUNT, ecov,
		mism, saved);
	fflush(stdout);
}

static int run_repro(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open repro %s: %s\n", path, strerror(errno));
		return 2;
	}
	fuzz_case fc;
	if (fread(&fc, sizeof(fc), 1, f) != 1 || fc.magic != FUZZ_REPRO_MAGIC ||
		fc.ninsns == 0 || fc.ninsns > FUZZ_MAX_INSNS) {
		fclose(f);
		fprintf(stderr, "invalid repro file: %s\n", path);
		return 2;
	}
	fclose(f);
	c64_engine *ref = NULL, *jit = NULL;
	if (!setup_engine(&ref, C64_ENGINE_INTERP, C64_VA_PORTABLE) ||
		!setup_engine(&jit, C64_ENGINE_JIT, (c64_va_mode)fc.va_mode)) {
		fprintf(stderr, "engine setup failed\n");
		return 2;
	}
	/* Run both standard and fast-stores (superblock/vector-loop) passes on cold & hot blocks. */
	bool ok = true;
	for (unsigned pass = 0; pass < 6u && ok; ++pass) {
		__atomic_store_n(&ref->vm->threaded, pass >= 3u, __ATOMIC_RELEASE);
		__atomic_store_n(&jit->vm->threaded, pass >= 3u, __ATOMIC_RELEASE);
		ok = diff_one(ref, jit, &fc, true, true);
	}
	c64_engine_destroy(ref);
	c64_engine_destroy(jit);
	printf("repro %s: %s\n", path, ok ? "PASS (no mismatch)" : "FAIL (mismatch reproduced)");
	return ok ? 0 : 1;
}

int main(int argc, char **argv) {
	const char *repro_path = NULL;
	for (int i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
			g_threads = (unsigned)strtoul(argv[++i], NULL, 10);
		else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
			snprintf(g_workdir, sizeof(g_workdir), "%s", argv[++i]);
		else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
			g_base_seed = strtoull(argv[++i], NULL, 0);
		else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
			const char *m = argv[++i];
			if (strcmp(m, "scalar") == 0)
				g_mode = MODE_SCALAR;
			else if (strcmp(m, "vector") == 0)
				g_mode = MODE_VECTOR;
			else if (strcmp(m, "mem") == 0)
				g_mode = MODE_MEM;
			else if (strcmp(m, "elf") == 0)
				g_mode = MODE_ELF;
			else if (strcmp(m, "cfg") == 0)
				g_mode = MODE_CFG;
			else if (strcmp(m, "mt") == 0)
				g_mode = MODE_MT;
			else if (strcmp(m, "exc") == 0)
				g_mode = MODE_EXC;
			else if (strcmp(m, "irq") == 0)
				g_mode = MODE_IRQ;
			else if (strcmp(m, "sve") == 0)
				g_mode = MODE_SVE;
			else
				g_mode = MODE_MIXED;
		} else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
			g_duration_sec = strtoull(argv[++i], NULL, 10);
		else if (strcmp(argv[i], "--report-sec") == 0 && i + 1 < argc)
			g_report_sec = strtoull(argv[++i], NULL, 10);
		else if (strcmp(argv[i], "--portable-va") == 0)
			g_portable_only = true;
		else if (strcmp(argv[i], "--replay-rng") == 0 && i + 1 < argc) {
			unsigned rtid = 0;
			unsigned long long riter = 0, rrng = 0, rcnt = 0;
			if (sscanf(argv[++i], "%u:%llu:%llx:%llu", &rtid, &riter, &rrng, &rcnt) != 4 ||
				rtid >= 16u || rrng == 0 || rcnt == 0) {
				fprintf(stderr, "invalid --replay-rng (expected tid:iter:rng_hex:count)\n");
				return 2;
			}
			g_replay_mode = true;
			g_replay_tid = rtid;
			g_replay_start = (uint64_t)riter;
			g_replay_rng = (uint64_t)rrng;
			g_replay_count = (uint64_t)rcnt;
		} else if (strcmp(argv[i], "--repro") == 0 && i + 1 < argc)
			repro_path = argv[++i];
		else {
			fprintf(stderr,
				"Usage: %s [-t threads] [-d workdir] [-s seed] "
				"[-m mixed|scalar|vector|mem|cfg|mt|exc|irq|sve|elf] "
				"[--seconds N] [--report-sec N] [--portable-va] "
				"[--replay-rng tid:iter:rng_hex:count] [--repro file]\n",
				argv[0]);
			return 2;
		}
	}
	if (repro_path)
		return run_repro(repro_path);
	if (g_replay_mode)
		g_threads = 1;
	if (g_threads == 0)
		g_threads = 1;
	if (g_threads > 16)
		g_threads = 16;
	if (g_report_sec == 0)
		g_report_sec = 5;
	if (g_base_seed == 0)
		g_base_seed = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)getpid() * UINT64_C(0x9e3779b9));

	struct sigaction sa = {.sa_handler = on_signal};
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
#if defined(__linux__)
	struct sigaction irq = {.sa_sigaction = on_async_irq, .sa_flags = SA_SIGINFO | SA_RESTART};
	sigemptyset(&irq.sa_mask);
	sigaction(SIGUSR1, &irq, NULL);
#endif
#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
	g_has_rvv = c64_host_capabilities().vlenb != 0;
	/* Install crash capture BEFORE any c64_engine_create so CRaft64's Direct-VA
		SIGSEGV/SIGBUS handler saves and chains to us ONLY on unexpected host crashes. */
	struct sigaction crash = {.sa_sigaction = on_host_crash, .sa_flags = SA_SIGINFO};
	sigemptyset(&crash.sa_mask);
	sigaction(SIGILL, &crash, NULL);
	sigaction(SIGFPE, &crash, NULL);
	sigaction(SIGABRT, &crash, NULL);
	sigaction(SIGSEGV, &crash, NULL);
	sigaction(SIGBUS, &crash, NULL);
#endif

	g_start_time = time(NULL);
	pthread_t tids[16];
	for (unsigned t = 0; t < g_threads; ++t) {
		if (pthread_create(&tids[t], NULL, worker_main, (void *)(uintptr_t)t) != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return 1;
		}
	}
#if defined(__linux__)
	pthread_t pacer_tid;
	bool pacer_started = false;
	if (g_mode == MODE_IRQ || g_mode == MODE_MIXED)
		pacer_started = (pthread_create(&pacer_tid, NULL, irq_pacer_main, NULL) == 0);
#endif

	uint64_t next_report = g_replay_mode ? g_report_sec : 1;
	while (!g_stop) {
		sleep(1);
		uint64_t up = (uint64_t)(time(NULL) - g_start_time);
		if (up >= next_report) {
			write_status();
			next_report = up + g_report_sec;
		}
		if (g_duration_sec > 0 && up >= g_duration_sec) {
			g_stop = 1;
			break;
		}
	}

	for (unsigned t = 0; t < g_threads; ++t)
		pthread_join(tids[t], NULL);
#if defined(__linux__)
	if (pacer_started)
		pthread_join(pacer_tid, NULL);
#endif
	write_status();
	return atomic_load_explicit(&g_mismatches, memory_order_relaxed) == 0 ? 0 : 1;
}
