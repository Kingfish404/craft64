#include "runtime/interpreter/interpreter.h"
#include "core/base/arena.h"
#include "core/host/linux/host.h"
#include "runtime/jit/hi_tlb.h"
#include "runtime/jit/shared_rx.h"
#include "compile/backend/rv64/rv64.h"
#include "core/base/monotonic.h"
#include "compile/pool/compiler.h"
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static c64_report_view jit_internal_exit(c64_engine *e, uint64_t retired, const char *site,
										uint64_t a, uint64_t b, uint64_t c) {
	const char *t = getenv("CRAFT64_TRACE_CRASH");
	if (t && t[0] && t[0] != '0') {
		int fd = STDERR_FILENO;
		bool close_fd = false;
		if (t[0] == '/') {
			fd = open(t, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
			if (fd >= 0)
				close_fd = true;
			else
				fd = STDERR_FILENO;
		}
		(void)dprintf(fd,
						"craft64-internal: pid=%d site=%s pc=0x%" PRIx64 " a=0x%" PRIx64
						" b=0x%" PRIx64 " c=0x%" PRIx64 "\n",
						(int)getpid(), site, e->context.pc.value, a, b, c);
		if (close_fd)
			close(fd);
	}
	return c64_boundary(e, C64_EXIT_INTERNAL, retired);
}

void c64_jit_fp_modes(const c64_jit *j, const c64_vm *vm, uint32_t fpcr, bool exact,
					bool *fast_fp_out, bool *fp_fz_out) {
	bool fz_only = !exact && (fpcr & ~UINT32_C(0x03000000)) == 0;
	bool fast_fp = j->desktop && !exact && !j->exact && fz_only && !c64_vm_strict_fp(vm);
	*fast_fp_out = fast_fp;
	*fp_fz_out = !fast_fp && fz_only && fpcr != 0;
}

static int helper_profile_enabled(void) {
	static int state = -1;
	int s = __atomic_load_n(&state, __ATOMIC_RELAXED);
	if (s < 0) {
		const char *env = getenv("CRAFT64_PROFILE_HELPERS");
		s = (env && env[0] && env[0] != '0') ? 1 : 0;
		__atomic_store_n(&state, s, __ATOMIC_RELAXED);
	}
	return s;
}

static void helper_profile_record(c64_helper_id kind) {
	static uint64_t counts[C64_HELPER_COUNT];
	static uint64_t total;
	if ((unsigned)kind < C64_HELPER_COUNT)
		__atomic_fetch_add(&counts[(unsigned)kind], 1, __ATOMIC_RELAXED);
	uint64_t n = __atomic_add_fetch(&total, 1, __ATOMIC_RELAXED);
	if ((n & 0x7ffffu) != 0)
		return;
	char path[96];
	snprintf(path, sizeof(path), "/tmp/craft64_helpers.%d.txt", (int)getpid());
	FILE *fp = fopen(path, "w");
	if (!fp)
		return;
	fprintf(fp, "total %llu\n", (unsigned long long)n);
	for (unsigned i = 0; i < C64_HELPER_COUNT; ++i) {
		uint64_t c = __atomic_load_n(&counts[i], __ATOMIC_RELAXED);
		if (c)
			fprintf(fp, "%12llu %s\n", (unsigned long long)c, c64_helper_name((c64_helper_id)i));
	}
	fclose(fp);
}

static pthread_once_t shared_tramp_once = PTHREAD_ONCE_INIT;
static c64_executable shared_tramp;
static size_t shared_exit_off, shared_ras_off, shared_slow_off;
static c64_status shared_tramp_status = C64_ERR_ENGINE_UNAVAILABLE;

static void init_shared_trampoline(void) {
	size_t amark = 0;
	c64_artifact *a = c64_host_scratch_push(sizeof(*a), &amark);
	if (!a) {
		shared_tramp_status = C64_ERR_NOMEM;
		return;
	}
	shared_tramp_status =
		rv_trampoline_emit(a, &shared_exit_off, &shared_ras_off, &shared_slow_off);
	if (shared_tramp_status == C64_OK)
		shared_tramp_status = c64_publish_words(a->words, a->word_count, &shared_tramp);
	c64_host_scratch_pop(a, amark);
}

static c64_status acquire_trampoline(c64_jit *j) {
	pthread_once(&shared_tramp_once, init_shared_trampoline);
	if (shared_tramp_status != C64_OK)
		return shared_tramp_status;
	j->trampoline = shared_tramp;
	j->exit_offset = shared_exit_off;
	j->ras_offset = shared_ras_off;
	j->slow_offset = shared_slow_off;
	j->borrowed_trampoline = true;
	return C64_OK;
}

static uint64_t next_jit_instance_id(void) {
	static uint64_t seq = 1;
	return __atomic_fetch_add(&seq, 1, __ATOMIC_RELAXED);
}

static bool alloc_cache(c64_jit *j, unsigned sets, unsigned ways) {
	size_t total = (size_t)sets * ways;
	j->set_count = sets;
	j->way_count = ways;
	j->blocks = c64_jit_blocks_alloc(total);
	j->set_next = calloc(sets, sizeof(*j->set_next));
	j->set_ref = calloc(sets, sizeof(*j->set_ref));
	j->set_tags = calloc(total, sizeof(*j->set_tags));
	j->incoming = calloc((size_t)sets * C64_INCOMING_SCALE, sizeof(*j->incoming));
	j->pic_log = malloc(C64_PIC_LOG_CAP * sizeof(*j->pic_log));
	return j->blocks && j->set_next && j->set_ref && j->set_tags && j->incoming && j->pic_log;
}

c64_status c64_jit_enable(c64_engine *e, const c64_run_config *run, const c64_digest *image) {
	if (!e || c64_run_config_validate(run) != C64_OK)
		return C64_ERR_ARGUMENT;
	if (run->engine == C64_ENGINE_JIT && !c64_native_available())
		return C64_ERR_ENGINE_UNAVAILABLE;
	if (run->engine == C64_ENGINE_INTERP || !c64_native_available()) {
		c64_jit_destroy(e->jit);
		e->jit = nullptr;
		if (!c64_native_available() && run->va_mode != C64_VA_PORTABLE && !e->vm->remote) {
			if (run->desktop)
				e->vm->prefer_wide_aperture = true;
			c64_direct_open(e->vm, run->va_mode);
		} else {
			c64_direct_close(e->vm, true);
		}
		return C64_OK;
	}
	c64_jit *j = calloc(1, sizeof(*j));
	if (!j || !alloc_cache(j, C64_CACHE_INIT_SETS, C64_CACHE_WAYS)) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->instance_id = next_jit_instance_id();
	uint64_t avail = c64_host_memory_available();
	j->max_sets = avail >= (UINT64_C(12) << 30) ? C64_CACHE_SETS * 4u
				: avail >= (UINT64_C(4) << 30)  ? C64_CACHE_SETS * 2u
												: C64_CACHE_SETS;
	j->is_worker = false;
	j->exact = run->jit_stats;
	j->arena_limit = C64_ARENA_LIMIT;
	j->arena_slot_cap = j->arena_limit + 16u;
	j->arena_slots = calloc(j->arena_slot_cap, sizeof(*j->arena_slots));
	if (!j->arena_slots) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->region_diagnostics = run->region_diagnostics;
	j->mesh_diagnostics = run->hot_mesh_diagnostics;
	j->perf_map = run->perf_map;
	j->perf_dump = run->perf_dump && run->perf_map;
	j->perf_fd = -1;
	bool want_open = image && !run->budget.present;
	bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE);
	j->desktop = run->desktop;
	if (run->desktop)
		e->vm->prefer_wide_aperture = true;
	if (j->desktop && !j->exact && run->pretranslate == C64_PRETRANSLATE_ENTRY &&
		!run->region_diagnostics && !run->hot_mesh_diagnostics && !run->perf_map &&
		run->cache_mode != C64_CACHE_DIRECTORY) {
		unsigned thresh = 32u;
		bool fixed = false;
		const char *ct = getenv("CRAFT64_COLD_THRESHOLD");
		if (ct && ct[0]) {
			char *end = nullptr;
			unsigned long v = strtoul(ct, &end, 10);
			if (end && *end == '\0' && v <= 255ul) {
				thresh = (unsigned)v;
				fixed = true;
			}
		}
		j->cold_threshold = thresh;
		j->cold_threshold_fixed = fixed;
	}
	j->async_irq = want_open && !j->exact && threaded;
	j->open_budget = want_open && !j->async_irq;
	j->use_memo = run->cache_mode != C64_CACHE_OFF;
	j->va_mode = run->va_mode;
	c64_host_caps caps = c64_host_capabilities();
	c64_interp_set_fp_caps(caps.vlenb >= C64_RVV_MIN_VLENB, caps.zvfh);
	j->isa = caps.scalar_isa | caps.ext_isa | (caps.vlenb ? C64_RVV : 0u) |
			(caps.fast_lui_mem ? C64_FAST_LUI_MEM : 0u);
	if (!c64_signals_enable())
		j->va_mode = C64_VA_PORTABLE;
	j->table = c64_chain_table_create();
	if (!j->table) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	c64_status tramp = acquire_trampoline(j);
	if (tramp != C64_OK) {
		c64_jit_destroy(j);
		return tramp;
	}
	if (image)
		j->image = *image;
	c64_status st = c64_profile_identity(&e->profile, &j->profile);
	j->backend = calloc(1, sizeof(*j->backend));
	if (!j->backend) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->backend->disk.dir = -1;
	j->backend->process = run->compiler == C64_COMPILER_PROCESS;
	if (!j->exact) {
		j->shared = c64_shared_rx_create();
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
		if (j->shared && !j->tier_counts) {
			j->tier_counts = calloc(C64_TIER_SLOTS, sizeof(*j->tier_counts));
			if (j->tier_counts)
				j->tier_counts_mid = j->tier_counts + C64_TIER_SLOTS / 2u;
		}
	}
	bool want_shm = run->cache_mode == C64_CACHE_DEFAULT && !j->exact &&
					run->pretranslate != C64_PRETRANSLATE_AOT;
	j->use_shm = c64_shm_enable(want_shm);
	if (run->cache_mode == C64_CACHE_DIRECTORY ||
		(image && run->pretranslate == C64_PRETRANSLATE_AOT &&
		run->cache_mode != C64_CACHE_OFF))
		c64_storage_open(&j->backend->disk, run);
	unsigned workers = run->compiler_workers ? run->compiler_workers :
						c64_worker_count(run->pretranslate, caps.available_cpus);
	/* The planner has finished before a process executor forks. Its demand
		batch contains just one request, so no compiler threads are needed in
		the child. Keep process compilation isolated via a lazy worker. */
	bool serial = image && run->executor == C64_EXECUTOR_PROCESS &&
				run->pretranslate == C64_PRETRANSLATE_AOT;
	if (serial && j->backend->process && st == C64_OK) {
		j->backend->demand_worker_path =
			strdup(run->compiler_worker ? run->compiler_worker : "craft64-compiler-worker");
		if (!j->backend->demand_worker_path)
			st = C64_ERR_NOMEM;
		else
			j->backend->demand_worker = (c64_worker){.fd = -1, .path = j->backend->demand_worker_path};
	}
	if (!serial && (j->backend->process || (!image && workers > 1)) && st == C64_OK)
		st = c64_pool_open(run, &j->backend->pool);
	c64_jit *old = e->jit;
	e->jit = j;
	c64_direct_close(e->vm, true);
	c64_chain_sync(e);
	if (st == C64_OK && run->pretranslate == C64_PRETRANSLATE_ENTRY)
		st = c64_jit_seed(e);
	if (st != C64_OK) {
		e->jit = old;
		c64_jit_destroy(j);
	} else
		c64_jit_destroy(old);
	return st;
}

/* A guest thread created by clone gets a JIT of its own. Translation caches,
	chain tables, direct links and code slabs are then only ever read and
	written by one host thread, which keeps every single-thread invariant of
	the translator. The guest VM is shared. Secondary threads compile on demand
	in their own host thread, so they also translate in parallel. */
c64_status c64_jit_enable_thread(c64_engine *e, const c64_jit *parent) {
	if (!e || !parent)
		return C64_ERR_ARGUMENT;
	uint64_t avail = c64_host_memory_available();
	unsigned sets = C64_THREAD_CACHE_SETS * 2u;
	unsigned arena_limit = C64_THREAD_ARENA_LIMIT;
	if (avail >= (UINT64_C(6) << 30)) {
		sets = C64_THREAD_CACHE_SETS * 16u;
		arena_limit = C64_THREAD_ARENA_LIMIT * 4u;
	} else if (avail >= (UINT64_C(4) << 30)) {
		sets = C64_THREAD_CACHE_SETS * 8u;
		arena_limit = C64_THREAD_ARENA_LIMIT * 3u;
	} else if (avail >= (UINT64_C(2) << 30)) {
		sets = C64_THREAD_CACHE_SETS * 8u;
		arena_limit = C64_THREAD_ARENA_LIMIT * 2u;
	}
	c64_jit *j = calloc(1, sizeof(*j));
	if (!j || !alloc_cache(j, C64_CACHE_INIT_SETS, C64_THREAD_CACHE_WAYS)) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->instance_id = next_jit_instance_id();
	j->max_sets = sets;
	j->is_worker = true;
	j->exact = parent->exact;
	j->arena_limit = arena_limit;
	j->arena_slot_cap = j->arena_limit + 16u;
	j->arena_slots = calloc(j->arena_slot_cap, sizeof(*j->arena_slots));
	if (!j->arena_slots) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->region_diagnostics = parent->region_diagnostics;
	j->mesh_diagnostics = parent->mesh_diagnostics;
	j->perf_map = parent->perf_map;
	j->perf_dump = parent->perf_dump;
	j->perf_fd = -1;
	j->va_mode = parent->va_mode;
	j->desktop = parent->desktop;
	j->cold_threshold = parent->cold_threshold;
	j->cold_threshold_fixed = parent->cold_threshold_fixed;
	j->use_memo = parent->use_memo;
	j->use_shm = parent->use_shm;
	j->isa = parent->isa;
	j->profile = parent->profile;
	j->image = parent->image;
	j->table = c64_chain_table_create();
	j->backend = calloc(1, sizeof(*j->backend));
	if (!j->table || !j->backend) {
		c64_jit_destroy(j);
		return C64_ERR_NOMEM;
	}
	j->backend->disk.dir = -1;
	if (parent->shared) {
		c64_shared_rx_flush_global(parent->shared);
		j->shared = c64_shared_rx_retain(parent->shared);
		j->shared_inval_epoch = c64_shared_rx_inval_epoch(j->shared);
		if (j->shared && !j->tier_counts) {
			j->tier_counts = calloc(C64_TIER_SLOTS, sizeof(*j->tier_counts));
			if (j->tier_counts)
				j->tier_counts_mid = j->tier_counts + C64_TIER_SLOTS / 2u;
		}
	}
	c64_status st = acquire_trampoline(j);
	if (st != C64_OK) {
		c64_jit_destroy(j);
		return st;
	}
	e->jit = j;
	c64_chain_sync(e);
	return C64_OK;
}

c64_jit_block *c64_chain_source(c64_jit *j, uint64_t pc) {
	c64_jit_block *local = c64_jit_resident(j, pc);
	if (local)
		return local;
	if (j->shared && c64_shared_rx_source(j->shared, pc, j->flags, &j->shared_scratch))
		return &j->shared_scratch;
	return nullptr;
}

c64_status c64_chain_prefix(c64_engine *e, c64_jit_block *b, unsigned count, c64_jit_block **out) {
	if (!count || count > C64_BLOCK_INSNS)
		return C64_ERR_ARGUMENT;
	c64_frozen r = {
		.key = {.pc = b->key.pc,
				.mapping_epoch = e->vm->mapping_epoch,
				.generation = b->key.generation,
				.profile = e->jit->profile,
				.image = e->jit->image,
				.abi = C64_NATIVE_ABI,
				.exact = e->jit->exact,
				.count = count,
				.flags = b->key.flags},
		.profile = e->profile,
		.unguarded = b->unguarded,
	};
	c64_guest_pc pc = b->key.pc;
	uint64_t lr = 0;
	for (unsigned k = 0; k < count; ++k) {
		uint32_t word;
		c64_status fst = c64_vm_fetch(e->vm, pc.value, &word, nullptr);
		if (fst != C64_OK)
			return fst;
		r.key.source[k] = word;
		pc = c64_trace_step(pc, word, &lr);
	}
	c64_block_meta meta = c64_block_meta_from_key(&r.key);
	c64_jit_block *p = &e->jit->prefix;
	if (p->rx.base && !memcmp(&meta, &p->key, sizeof(meta))) {
		*out = p;
		return C64_OK;
	}
	c64_chain_discard_slab(e->jit, p);
	size_t amark = 0;
	c64_artifact *a = c64_host_scratch_push(sizeof(*a), &amark);
	if (!a)
		return C64_ERR_NOMEM;
	c64_status st = c64_jit_compile_local(e, &r, a, p);
	c64_host_scratch_pop(a, amark);
	if (st == C64_OK) {
		p->unguarded = r.unguarded;
		if (e->jit->perf_map)
			c64_profile_block(e->jit, p);
		c64_chain_publish(e, p);
		*out = p;
	}
	return st;
}

static bool burst_step_scalar(c64_engine *e, uint64_t pc) {
	c64_vm *vm = e->vm;
	if (!vm->direct.mapping || !vm->direct.permissions || (pc & 3u) != 0 ||
		pc >= c64_vm_aperture(vm))
		return false;
	if ((__atomic_load_n(&vm->direct.permissions[pc >> 12], __ATOMIC_ACQUIRE) &
		(C64_PERM_EXEC | C64_PERM_READ)) != (C64_PERM_EXEC | C64_PERM_READ))
		return false;
	uint32_t w;
	memcpy(&w, (const void *)(vm->direct.bias + pc), sizeof(w));
	c64_guest_context *c = &e->context;
	if ((w & 0xff800000u) == 0x91000000u) { /* ADD Xd, Xn, #imm12{, LSL #12} */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		if (rd >= 31u || rn >= 31u)
			return false;
		uint64_t imm = (uint64_t)((w >> 10) & 0xfffu) << (((w >> 22) & 1u) ? 12u : 0u);
		c->x[rd] = c->x[rn] + imm;
		c->pc.value = pc + 4u;
		return true;
	}
	if ((w & 0xff800000u) == 0xd1000000u) { /* SUB Xd, Xn, #imm12{, LSL #12} */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		if (rd >= 31u || rn >= 31u)
			return false;
		uint64_t imm = (uint64_t)((w >> 10) & 0xfffu) << (((w >> 22) & 1u) ? 12u : 0u);
		c->x[rd] = c->x[rn] - imm;
		c->pc.value = pc + 4u;
		return true;
	}
	if ((w & 0xffe00000u) == 0x8b000000u) { /* ADD Xd, Xn, Xm{, LSL #imm6} */
		unsigned rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
		unsigned imm6 = (w >> 10) & 63u;
		if (rd >= 31u || rn >= 31u || rm >= 31u)
			return false;
		c->x[rd] = c->x[rn] + (c->x[rm] << imm6);
		c->pc.value = pc + 4u;
		return true;
	}
	if ((w & 0xffe00000u) == 0xeb000000u || (w & 0xff800000u) == 0xf1000000u) { /* SUBS / CMP */
		bool is_imm = (w & 0xff800000u) == 0xf1000000u;
		unsigned rd = w & 31u, rn = (w >> 5) & 31u;
		if (rn >= 31u)
			return false;
		uint64_t a = c->x[rn], b;
		if (is_imm) {
			b = (uint64_t)((w >> 10) & 0xfffu) << (((w >> 22) & 1u) ? 12u : 0u);
		} else {
			unsigned rm = (w >> 16) & 31u;
			if (rm >= 31u)
				return false;
			b = c->x[rm] << ((w >> 10) & 63u);
		}
		uint64_t r = a - b;
		uint32_t nzcv = 0;
		if (r >> 63)
			nzcv |= 0x80000000u;
		if (!r)
			nzcv |= 0x40000000u;
		if (a >= b)
			nzcv |= 0x20000000u;
		if (((a ^ b) & (a ^ r)) >> 63)
			nzcv |= 0x10000000u;
		c->nzcv = nzcv;
		if (rd < 31u)
			c->x[rd] = r;
		c->pc.value = pc + 4u;
		return true;
	}
	if ((w & 0xff000010u) == 0x54000000u) { /* B.cond */
		c64_condition cond = (c64_condition)(w & 15u);
		int64_t off = (int64_t)c64_sign_extend((w >> 5) & 0x7ffffu, 19u) * 4;
		if (c64_condition_holds(cond, c->nzcv)) {
			if (off < -4096 || off > 4096)
				return false;
			c->pc.value = pc + (uint64_t)off;
		} else {
			c->pc.value = pc + 4u;
		}
		return true;
	}
	return false;
}

static c64_report_view fallback(c64_jit *j, c64_report_view v, bool helper) {
	if (j->exact) {
		++j->stats.fallbacks;
		if (helper)
			++j->stats.instruction_helper_calls;
		j->stats.fallback_instructions += v.instructions;
	}
	return v;
}

static void c64_native_ivau(c64_native_frame *f, uint64_t addr) {
	++f->ctx->invalidation_epoch;
	uint64_t pg = addr / C64_PAGE_SIZE;
	c64_page *p = c64_translate_page(f->vm, pg);
	if (p && __atomic_exchange_n(&p->translated, false, __ATOMIC_SEQ_CST))
		c64_vm_bump_code_epoch_kind(f->vm, pg, pg, p->static_code);
	if (f->jit)
		f->jit->last_ivau_page = pg;
}

static void jit_warm_atomic_page(void *opaque, struct c64_page *page, bool threaded) {
	c64_engine *e = opaque;
	if (!e || !e->jit || e->jit->exact || !page)
		return;
	c64_hi_tlb_access(e->jit, e->vm, page, threaded);
}

void c64_jit_bind_exec_hooks(c64_exec_state *s, c64_engine *e) {
	s->on_hi_tlb_fill = jit_warm_atomic_page;
	s->host_entropy = c64_host_entropy;
	s->host_time = c64_host_time;
	s->hook_opaque = e;
}

/* Only register-only crypto forms validated at translation reach this
	entry. Reconstruct their operands without another decoder pass. */
static void native_crypto(c64_native_frame *f, uint32_t word, c64_helper_id id) {
	c64_interp_crypto(f->jit->engine, word, id);
}

static uint64_t c64_native_cntvct(c64_native_frame *f) {
	c64_engine *e = f->jit ? f->jit->engine : nullptr;
	if (!e)
		return 0;
	if (e->wall_clock_counter) {
		int64_t seconds;
		uint32_t ns;
		if (c64_host_time(1, &seconds, &ns))
			return (uint64_t)seconds * UINT64_C(1000000000) + ns;
	}
	return ++e->virtual_counter;
}

static uint64_t c64_native_fast_syscall(c64_native_frame *f) {
	c64_jit *j = f->jit;
	c64_engine *e = j->engine;
	j->fast_syscall_declined = false;
	if (!e->fast_syscall || c64_interrupt_pending())
		return 0;
	if ((f->exact & 4u) && f->saved[1] == 0)
		return 0;
	e->fast_syscall_yield = false;
	if (!e->fast_syscall(e->fast_syscall_opaque, e, 0)) {
		j->fast_syscall_declined = true;
		return 0;
	}
	if (e->fast_syscall_yield || c64_interrupt_pending() ||
		((f->exact & 4u) && f->saved[1] == 0))
		return 2;
	return 1;
}

static void init_native_frame(c64_native_frame *f, c64_engine *e, c64_jit *j, bool exact,
								bool real_open, bool async_irq) {
	memset(f, 0, offsetof(c64_native_frame, saved));
	f->direct_faults = 0;
	f->direct_slow = 0;
	f->ctx = &e->context;
	f->vm = e->vm;
	f->slow = c64_native_memory;
	f->vector_address = c64_native_vector_address;
	f->reservation = &e->reservation;
	const c64_thunk_hooks *th = __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE);
	f->libc_thunk = th ? th->native_libc : nullptr;
	f->libm_table = (!c64_vm_strict_fp(e->vm) && th && th->native_libm_table) ? th->native_libm_table() : nullptr;
	f->resolve_flags = c64_native_resolve_flags;
	j->engine = e;
	j->ic_ivau = c64_native_ivau;
	j->cntvct = c64_native_cntvct;
	j->crypto = native_crypto;
	j->fast_syscall = (!exact && e->fast_syscall) ? c64_native_fast_syscall : nullptr;
	j->last_ivau_page = UINT64_MAX;
	f->exact = (uint64_t)(exact ? 1u : 0u) | (real_open ? 0u : (async_irq ? 4u : 2u));
	f->jit = j;
	f->exit = (uint8_t *)j->trampoline.base + j->exit_offset;
	f->ras_exit = (uint8_t *)j->trampoline.base + j->ras_offset;
	f->memory_slow = (uint8_t *)j->trampoline.base + j->slow_offset;
	f->table = j->table;
	f->slots[RV_TIER_COUNTS_SLOT] = (uintptr_t)j->tier_counts_mid;
	f->slots[RV_GM_FAST_SLOT] = 0u;
}

c64_report_view c64_jit_dispatch(c64_engine *e, uint64_t limit, bool open_budget) {
	if (!limit)
		return c64_boundary(e, C64_EXIT_LIMIT, 0);
	c64_jit *j = e->jit;
	bool exact = j->exact;
	c64_jit_stats *stats = &j->stats;
	int prof = helper_profile_enabled();
	c64_native_frame f;
	bool frame_ready = false;
	const c64_libm_fn *cached_libm = nullptr;
	bool libm_checked = false;
	uint64_t total_retired = 0;
	bool came_from_rx = false;
	uint64_t pic_fill_src = 0, pic_fill_tgt = 0;

	for (;;) {
		bool threaded = __atomic_load_n(&e->vm->threaded, __ATOMIC_RELAXED);
		bool async_sig = __builtin_expect(threaded, 0)
							? __atomic_load_n(&e->vm->async_signals, __ATOMIC_ACQUIRE)
							: __atomic_load_n(&e->vm->async_signals, __ATOMIC_RELAXED);
		bool async_irq = open_budget && !exact && (threaded || async_sig || j->keep_async_irq);
		bool real_open = open_budget && !async_irq;
		j->open_budget = real_open;
		j->async_irq = async_irq;
		uint64_t remaining = open_budget ? UINT64_MAX : limit - total_retired;
		if (!remaining)
			return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
		if (!real_open && c64_interrupt_pending())
			return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
		if (!exact && (open_budget || (threaded && remaining >= 65536)) &&
			e->vm->direct.permissions &&
			c64_vm_maybe_pending_ifunc(e->vm, e->context.pc.value)) {
			bool is_ifunc = false;
			uint64_t resolver_pc = e->context.pc.value;
			const c64_thunk_hooks *th = __builtin_expect(threaded, 0)
											? __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE)
											: __atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_RELAXED);
			if (c64_thunk_lookup(th, e->vm, resolver_pc, &is_ifunc) && is_ifunc) {
				uint64_t ret_pc = e->context.x[30];
				c64_report_view v = c64_interp_run_until(e, ret_pc, 4096u);
				if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
					v.instructions += total_retired;
					return v;
				}
				total_retired += v.instructions;
				if (e->context.pc.value == ret_pc) {
					c64_thunk_resolve_ifunc(th, e->vm, resolver_pc, e->context.x[0]);
					if (!open_budget && total_retired >= limit)
						return c64_boundary(e, C64_EXIT_BRANCH, total_retired);
					goto next_iter;
				}
				c64_thunk_resolve_ifunc(th, e->vm, resolver_pc, 0);
				if (!open_budget && total_retired >= limit)
					return c64_boundary(e, C64_EXIT_BLOCK, total_retired);
				goto next_iter;
			}
		}
		uint64_t admitted = open_budget ? INT64_MAX : remaining > INT32_MAX ? INT32_MAX : remaining;
		c64_jit_block *b = nullptr;
		void *entry = nullptr;
		bool fast_stores = !exact && (open_budget || threaded);
		bool single_pic = async_irq && !threaded &&
						!(j->keep_async_irq && !(j->flags & C64_SINGLE_PIC));
		bool hi_va = !exact && (__builtin_expect(threaded, 0)
									? __atomic_load_n(&e->vm->has_high_va, __ATOMIC_ACQUIRE)
									: __atomic_load_n(&e->vm->has_high_va, __ATOMIC_RELAXED));
		uint32_t sfp = __atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_RELAXED);
		if (sfp)
			__atomic_compare_exchange_n(&e->vm->strict_fp_budget, &sfp, sfp - 1u, true,
										__ATOMIC_RELAXED, __ATOMIC_RELAXED);
		bool fp_fz = false, fast_fp = false;
		c64_jit_fp_modes(j, e->vm, e->context.fpcr, exact, &fast_fp, &fp_fz);
		static thread_local struct {
			uint64_t jit_id, pc, mapping_epoch, code_epoch, shared_inval_epoch;
			unsigned flags;
			c64_helper h;
		} neg_cache[512];
		uint64_t vm_map_epoch = e->vm->mapping_epoch;
		bool no_fault_sig = __builtin_expect(threaded, 0)
								? __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_ACQUIRE)
								: __atomic_load_n(&e->vm->no_fault_sig, __ATOMIC_RELAXED);
		uint64_t vm_code_epoch = __builtin_expect(threaded, 0)
									? __atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE)
									: __atomic_load_n(&e->vm->code_epoch, __ATOMIC_RELAXED);
		bool fast_synced =
			!exact &&
			((j->flags & C64_OPEN_BUDGET) != 0) == real_open &&
			((j->flags & C64_ASYNC_IRQ) != 0) == async_irq &&
			((j->flags & C64_SINGLE_PIC) != 0) == single_pic &&
			((j->flags & C64_FAST_STORES) != 0) == fast_stores &&
			((j->flags & C64_HI_VA) != 0) == hi_va &&
			((j->flags & C64_FP_FZ) != 0) == fp_fz &&
			((j->flags & C64_FAST_FP) != 0) == fast_fp &&
			j->no_fault_sig == no_fault_sig &&
			(j->flags & C64_DIRECT_FLAGS) == e->vm->direct.flags &&
			(j->mapping_epoch == vm_map_epoch ||
			(j->mapping_epoch != 0 &&
			!(j->has_suspended && j->exec_map_epoch != e->vm->exec_map_epoch) &&
			(j->va_mode == C64_VA_PORTABLE || e->vm->direct.mapping != nullptr || threaded))) &&
			j->code_epoch == vm_code_epoch &&
			(!j->shared || j->shared_inval_epoch == c64_shared_rx_inval_epoch(j->shared));
		if (fast_synced) {
			if (j->mapping_epoch != vm_map_epoch)
				j->mapping_epoch = vm_map_epoch;
			uint64_t pc = e->context.pc.value;
			const c64_chain_entry *ce = c64_jit_table_find(j, pc);
			if (ce) {
				unsigned bcount = rv_chain_meta_const(j->table)[ce - j->table].count;
				if (admitted >= C64_BLOCK_INSNS || admitted >= bcount) {
					entry = ce->entry;
					if (c64_shared_rx_has_pending(j->shared))
						c64_shared_rx_flush_pending(j->shared);
				} else {
					/* Tail of a finite slice (< block length): step in interpreter
						instead of compiling and leaking a throwaway RX prefix block. */
					while (total_retired < limit && !c64_interrupt_pending()) {
						c64_report_view v = fallback(j, c64_interp_step(e), false);
						total_retired += v.instructions;
						if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
							total_retired >= limit) {
							v.instructions = total_retired;
							return v;
						}
						if (v.kind == C64_EXIT_BRANCH)
							break;
					}
					if (c64_interrupt_pending())
						return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
					continue;
				}
			} else if (!ce && !prof) {
				unsigned nslot = (unsigned)((pc >> 2) & 511u);
				if (neg_cache[nslot].jit_id == j->instance_id && neg_cache[nslot].pc == pc &&
					neg_cache[nslot].mapping_epoch == j->mapping_epoch &&
					neg_cache[nslot].code_epoch == j->code_epoch &&
					neg_cache[nslot].shared_inval_epoch == j->shared_inval_epoch &&
					neg_cache[nslot].flags == j->flags) {
					unsigned scalar_streak = 0;
					for (unsigned burst = 0; burst < 256u; ++burst) {
						c64_guest_pc hpc = e->context.pc;
						c64_fault hfault = {0};
						c64_exit_kind hk =
							c64_execute_helper_fast(e, &neg_cache[nslot].h, &hfault);
						if (hk == C64_EXIT_BLOCK) {
							++total_retired;
							if (!open_budget && total_retired >= limit)
								return c64_instruction_exit(c64_boundary(e, hk, total_retired),
															hpc, neg_cache[nslot].h.word);
						} else if (hk == C64_EXIT_BRANCH) {
							++total_retired;
							if (!open_budget && total_retired >= limit)
								return c64_instruction_exit(c64_boundary(e, hk, total_retired),
															hpc, neg_cache[nslot].h.word);
							break;
						} else {
							c64_report_view v = c64_boundary(e, hk, total_retired);
							v.fault = hfault;
							return c64_instruction_exit(v, hpc, neg_cache[nslot].h.word);
						}
						if (__atomic_load_n(&e->vm->code_epoch, __ATOMIC_ACQUIRE) != j->code_epoch)
							break;
						scalar_streak = 0;
						uint64_t npc = e->context.pc.value;
						for (;;) {
							nslot = (unsigned)((npc >> 2) & 511u);
							if (neg_cache[nslot].jit_id == j->instance_id &&
								neg_cache[nslot].pc == npc &&
								neg_cache[nslot].mapping_epoch == j->mapping_epoch &&
								neg_cache[nslot].code_epoch == j->code_epoch &&
								neg_cache[nslot].shared_inval_epoch == j->shared_inval_epoch &&
								neg_cache[nslot].flags == j->flags)
								break;
							if (scalar_streak >= 8u || c64_interrupt_pending() ||
								(!open_budget && total_retired >= limit) ||
								!burst_step_scalar(e, npc)) {
								burst = 256u;
								break;
							}
							++total_retired;
							++scalar_streak;
							npc = e->context.pc.value;
							if (!open_budget && total_retired >= limit) {
								burst = 256u;
								break;
							}
						}
					}
					continue;
				}
			}
		}
		unsigned eff_thresh = (!entry && !exact && !j->exact && !j->fork_cold_filter &&
							e->vm->direct.mapping)
								? c64_jit_eff_cold_threshold(j, threaded)
								: 0u;
		if (!entry && !exact && !j->exact && (j->fork_cold_filter || eff_thresh > 0u)) {
			if (!fast_synced)
				c64_chain_sync(e);
			c64_jit_block *hit = c64_jit_find(e, e->context.pc, nullptr);
			if (!hit && j->shared && __atomic_load_n(&e->vm->threaded, __ATOMIC_ACQUIRE)) {
				uint64_t fpc = e->context.pc.value;
				uint64_t gen = c64_jit_page_generation(e->vm, fpc);
				unsigned flags = c64_jit_pc_flags(e, fpc);
				c64_jit_block shared_blk = {0};
				if (gen && c64_shared_rx_lookup(e, e->context.pc, gen, flags, &shared_blk))
					hit = c64_jit_install_slot(e, &shared_blk);
			}
			if (hit && !hit->negative && hit->rx.base &&
				(admitted >= C64_BLOCK_INSNS || admitted >= hit->key.count)) {
				/* Re-insert into j->table and re-patch incoming links after table
					eviction, probation, or c64_chain_sync so hot blocks stay chained
					in native code instead of repeatedly exiting to c64_jit_dispatch. */
				c64_chain_publish(e, hit);
				b = hit;
				entry = hit->rx.base;
			} else if (!hit) {
				uint64_t fpc = e->context.pc.value;
				if (eff_thresh > 0u) {
					if (eff_thresh > C64_COLD_COUNT_MASK)
						eff_thresh = C64_COLD_COUNT_MASK;
					if (!j->cold_counts) {
						j->cold_counts = calloc(C64_COLD_SLOTS, sizeof(*j->cold_counts));
						if (j->cold_counts && j->table) {
							for (unsigned pw = 0; pw < RV_CHAIN_PAGE_WORDS; ++pw) {
								uint64_t bits = j->table_pages[pw];
								while (bits) {
									unsigned bit = (unsigned)__builtin_ctzll(bits);
									bits &= bits - 1u;
									size_t pg = (size_t)pw * 64u + bit;
									size_t start = (pg << 12) / sizeof(c64_chain_entry);
									size_t end = start + (4096u / sizeof(c64_chain_entry));
									for (size_t ti = start; ti < end; ++ti)
										if (j->table[ti].entry)
											j->cold_counts[c64_jit_cold_slot(j->table[ti].pc)] |=
												C64_COLD_TABLE_BIT;
								}
							}
						}
					}
					if (j->cold_counts) {
						unsigned slot = c64_jit_cold_slot(fpc);
						uint8_t cur = j->cold_counts[slot];
						unsigned bump = (came_from_rx && eff_thresh >= 16u) ? 4u : 1u;
						unsigned hits = (unsigned)(cur & C64_COLD_COUNT_MASK) + bump;
						if (hits < eff_thresh) {
							j->cold_counts[slot] =
								(uint8_t)((cur & C64_COLD_TABLE_BIT) | hits);
							came_from_rx = false;
							unsigned max_steps = 8192u;
							if (!open_budget && limit - total_retired < max_steps)
								max_steps = (unsigned)(limit - total_retired);
							bool promote = false;
							c64_report_view v = c64_interp_run_cold_tier(
								e, max_steps, j->table, j->cold_counts, C64_COLD_MASK,
								eff_thresh, &promote);
							total_retired += v.instructions;
							if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
								v.instructions = total_retired;
								return v;
							}
							if (!open_budget && total_retired >= limit)
								return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
							if (!promote)
								continue;
						} else {
							j->cold_counts[slot] =
								(uint8_t)((cur & C64_COLD_TABLE_BIT) | eff_thresh);
						}
					}
				} else if (j->fork_cold_filter) {
					uint64_t ftag = fpc | UINT64_C(1);
					unsigned fslot = (unsigned)(((fpc >> 2) ^ (fpc >> 9)) & 127u);
					if (j->fork_seen[fslot] != ftag) {
						j->fork_seen[fslot] = ftag;
						j->fork_hits[fslot] = 1u;
					} else if (j->fork_hits[fslot] < 255u) {
						++j->fork_hits[fslot];
					}
					if (j->fork_hits[fslot] < 8u && j->fork_cold_steps < 8192u) {
						++j->fork_cold_steps;
						unsigned max_steps = 2048u;
						if (!open_budget && limit - total_retired < max_steps)
							max_steps = (unsigned)(limit - total_retired);
						c64_report_view v = c64_interp_run_cold_ex(e, max_steps, j->table);
						total_retired += v.instructions;
						if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
							v.instructions = total_retired;
							return v;
						}
						if (!open_budget && total_retired >= limit)
							return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
						continue;
					}
					if (j->fork_cold_steps >= 8192u || ++j->fork_repeats >= 64u)
						j->fork_cold_filter = false;
				}
			}
		}
		if (!entry) {
			c64_status st = c64_jit_lookup(e, e->context.pc, false, &b);
			if (st != C64_OK) {
				if (st == C64_ERR_NOT_FOUND || st == C64_ERR_PERMISSION ||
					st == C64_ERR_ALIGNMENT || st == C64_ERR_BUS ||
					st == C64_ERR_FORMAT || st == C64_ERR_CAPACITY) {
					if (pic_fill_src) {
						(void)c64_shared_rx_fill_pic(j->shared, pic_fill_src, j->flags, pic_fill_tgt,
													true);
						pic_fill_src = 0;
					}
					c64_report_view v = c64_interp_step(e);
					total_retired += v.instructions;
					if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
						(!open_budget && total_retired >= limit)) {
						v.instructions = total_retired;
						return v;
					}
					continue;
				}
				return jit_internal_exit(e, total_retired, "lookup", (uint64_t)st, 0, 0);
			}
			if (b->negative) {
				if (pic_fill_src) {
					(void)c64_shared_rx_fill_pic(j->shared, pic_fill_src, j->flags, pic_fill_tgt,
												true);
					pic_fill_src = 0;
				}
				c64_helper dh;
				bool use_helper = false;
				if (b->helper) {
					static thread_local struct {
						uint32_t word;
						bool valid;
						c64_helper h;
					} hcache[256];
					uint32_t w = (uint32_t)b->key.source_hash;
					unsigned slot = (w ^ (w >> 11) ^ (w >> 21)) & 255u;
					if (hcache[slot].valid && hcache[slot].word == w) {
						dh = hcache[slot].h;
						use_helper = true;
					} else if (c64_helper_classify(w, &dh)) {
						hcache[slot].word = w;
						hcache[slot].h = dh;
						hcache[slot].valid = true;
						use_helper = true;
					}
				}
				if (use_helper && prof)
					helper_profile_record(dh.id);
				if (use_helper && !exact && !prof && dh.id != C64_H_WRITE_FPCR &&
					dh.id != C64_H_WRITE_FPSR && dh.id != C64_H_READ_FPSR &&
					!(dh.effects.write_state & C64_H_FPCR) && dh.id != C64_H_IVAU &&
					dh.id != C64_H_CVAU && dh.id != C64_H_CVAC && dh.id != C64_H_CIVAC) {
					uint64_t hpc = e->context.pc.value;
					unsigned nslot = (unsigned)((hpc >> 2) & 511u);
					neg_cache[nslot].jit_id = j->instance_id;
					neg_cache[nslot].pc = hpc;
					neg_cache[nslot].mapping_epoch = j->mapping_epoch;
					neg_cache[nslot].code_epoch = j->code_epoch;
					neg_cache[nslot].shared_inval_epoch = j->shared_inval_epoch;
					neg_cache[nslot].flags = j->flags;
					neg_cache[nslot].h = dh;
				}
				c64_report_view v =
					fallback(j, use_helper ? c64_execute_helper(e, &dh) : c64_interp_step(e),
							use_helper);
				total_retired += v.instructions;
				if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
					(!open_budget && total_retired >= limit)) {
					v.instructions = total_retired;
					return v;
				}
				continue;
			}
			if (admitted < b->key.count) {
				if (!exact) {
					while (total_retired < limit && !c64_interrupt_pending()) {
						c64_report_view v = fallback(j, c64_interp_step(e), false);
						total_retired += v.instructions;
						if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
							total_retired >= limit) {
							v.instructions = total_retired;
							return v;
						}
						if (v.kind == C64_EXIT_BRANCH)
							break;
					}
					if (c64_interrupt_pending())
						return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
					continue;
				}
				c64_status pst = c64_chain_prefix(e, b, (unsigned)admitted, &b);
				if (pst != C64_OK) {
					if (pst == C64_ERR_FORMAT || pst == C64_ERR_CAPACITY) {
						c64_report_view v = fallback(j, c64_interp_step(e), false);
						total_retired += v.instructions;
						if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
							(!open_budget && total_retired >= limit)) {
							v.instructions = total_retired;
							return v;
						}
						continue;
					}
					return jit_internal_exit(e, total_retired, "prefix", (uint64_t)pst, admitted, b->key.count);
				}
			}
			entry = b->rx.base;
		}
		if (!open_budget && (j->flags & C64_DIRECT_VA) &&
			__atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED) > UINT64_MAX - 2 * admitted) {
			/* A scalar instruction commits at most two stores. Leave overflow
				classification to checked memory when a full chain lacks headroom. */
			c64_report_view v = fallback(j, c64_interp_step(e), false);
			total_retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				total_retired >= limit) {
				v.instructions = total_retired;
				return v;
			}
			continue;
		}
		if (!exact && (j->flags & (C64_DIRECT_VA | C64_GUARD | C64_FAST_STORES)) ==
				(C64_DIRECT_VA | C64_GUARD | C64_FAST_STORES) &&
			!(j->flags & C64_BIASED) && e->context.sp >= c64_vm_aperture(e->vm)) {
			/* Guarded blocks assume guest SP < aperture on entry and maintain it across
				chaining; if guest SP leaves the aperture, step in the interpreter. */
			c64_report_view v = fallback(j, c64_interp_step(e), false);
			total_retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				(!open_budget && total_retired >= limit)) {
				v.instructions = total_retired;
				return v;
			}
			continue;
		}
		if (exact || !frame_ready) {
			init_native_frame(&f, e, j, exact, real_open, async_irq);
			frame_ready = true;
			cached_libm = f.libm_table;
			libm_checked = (f.libc_thunk != nullptr && sfp == 0u);
		} else {
			f.exact = (uint64_t)(exact ? 1u : 0u) | (real_open ? 0u : (async_irq ? 4u : 2u));
			f.status = C64_OK;
			f.replay_exit = 0;
			f.stop = 0;
			f.flag_kind = 0;
			if (__builtin_expect(!f.libc_thunk || sfp != 0u || (!cached_libm && !libm_checked), 0)) {
				const c64_thunk_hooks *th =
					__atomic_load_n(&e->vm->thunk_hooks, __ATOMIC_ACQUIRE);
				if (th) {
					if (!f.libc_thunk)
						f.libc_thunk = th->native_libc;
					if (!sfp && th->native_libm_table && !c64_vm_strict_fp(e->vm))
						cached_libm = th->native_libm_table();
					if (!sfp)
						libm_checked = true;
				}
				f.libm_table = (!sfp && !c64_vm_strict_fp(e->vm)) ? cached_libm : nullptr;
			} else {
				f.libm_table = cached_libm;
			}
			j->fast_syscall = (!exact && e->fast_syscall) ? c64_native_fast_syscall : nullptr;
		}
		if (pic_fill_src) {
			(void)c64_shared_rx_fill_pic(j->shared, pic_fill_src, j->flags, pic_fill_tgt, true);
			pic_fill_src = 0;
		}
		f.entry = entry;
		f.bias = e->vm->direct.bias;
		j->last_ivau_page = UINT64_MAX;
		j->fast_syscall_declined = false;
		f.mutation = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
		f.generations = e->vm->direct.generations;
		f.permissions = e->vm->direct.permissions;
		f.hi_tlb = exact ? nullptr : c64_hi_tlb_sync(j, e->vm->hi_tlb_epoch, fast_stores);
		const int64_t *hi_win_tab = nullptr;
		if (__builtin_expect(!exact && hi_va, 0)) {
			hi_win_tab = __atomic_load_n(&e->vm->hi_win_bias, __ATOMIC_ACQUIRE);
			if (!hi_win_tab && e->vm->direct.mapping) {
				c64_hi_win_prepare(e->vm);
				hi_win_tab = __atomic_load_n(&e->vm->hi_win_bias, __ATOMIC_ACQUIRE);
			}
			if (!hi_win_tab)
				hi_win_tab = c64_hi_win_empty_table();
		}
		f.hi_win_bias = (uintptr_t)hi_win_tab;
		f.slots[RV_A7_INIT_SLOT] =
			(!exact && hi_win_tab && (j->flags & C64_ZBA)) ? (uintptr_t)hi_win_tab : 0u;
		f.slots[RV_TIER_COUNTS_SLOT] = (uintptr_t)j->tier_counts_mid;
		uintptr_t gm_slot = 0u;
		if (!exact && e->vm->direct.bias == 0) {
			void *gm = __builtin_expect(threaded, 0)
							? __atomic_load_n(&e->vm->gmalloc, __ATOMIC_ACQUIRE)
							: __atomic_load_n(&e->vm->gmalloc, __ATOMIC_RELAXED);
			if (gm) {
				if (__builtin_expect(j->gm_owner != gm, 0)) {
					const c64_gm_fast_cache *proto = (const c64_gm_fast_cache *)gm;
					memset(&j->gm_cache, 0, sizeof(j->gm_cache));
					j->gm_cache.magic = proto->magic;
					j->gm_cache.slab_bits = proto->slab_bits;
					j->gm_owner = gm;
				}
				gm_slot = (uintptr_t)&j->gm_cache;
			}
		}
		f.slots[RV_GM_FAST_SLOT] = gm_slot;
		/* An interrupt that arrived before the frame became visible to the signal
			handler could not shorten the budget. Leave before entering native code. */
		c64_signal_frame(&f);
		if (c64_interrupt_pending()) {
			c64_signal_frame(nullptr);
			return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
		}
		if (j->exec_ready_time) {
			j->exec_dispatch_ns = c64_monotonic_ns() - j->exec_ready_time;
			j->exec_ready_time = 0;
		}
		uint64_t result = c64_native_call(&j->trampoline, &f, admitted);
		came_from_rx = true;
		c64_signal_frame(nullptr);
		result = c64_native_result(&f, result);
		if (j->flags & C64_DIRECT_VA) {
			if (!threaded && e->vm->mutation != f.mutation)
				c64_native_commit_stores(&f);
			if (threaded && e->reservation.size)
				e->reservation.epoch = __atomic_load_n(&e->vm->mutation, __ATOMIC_RELAXED);
		}
		if ((int64_t)f.flag_kind != RV_FLAGS_PACKED)
			c64_native_resolve_flags(&f);
		bool replay = result == C64_GUARD_EXIT || result == C64_REPLAY_EXIT ||
					result == C64_TIER_UP_EXIT || result == C64_GMALLOC_GROW_EXIT;
		uint64_t retired = 0;
		if (!open_budget || exact) {
			if (f.remaining > admitted)
				return jit_internal_exit(e, total_retired, "remaining", f.remaining, admitted, result);
			retired = admitted - f.remaining;
		} else if (!replay) {
			retired = (result >> 8) & 255;
		}
		total_retired += retired;
		if (retired >= 4096u) {
			uint32_t sfp_rem = __atomic_load_n(&e->vm->strict_fp_budget, __ATOMIC_RELAXED);
			if (sfp_rem) {
				uint64_t step = retired >> 12;
				uint32_t next = step >= sfp_rem ? 0u : (uint32_t)(sfp_rem - step);
				__atomic_compare_exchange_n(&e->vm->strict_fp_budget, &sfp_rem, next, true,
											__ATOMIC_RELAXED, __ATOMIC_RELAXED);
			}
		}
		if (exact) {
			++stats->trampoline_calls;
			stats->body_host_instructions += f.body_words + j->trampoline.size / 4;
			stats->measured_host_instructions += f.measured_words + j->trampoline.size / 4;
			stats->frame_spills += f.spill_writes + 13;
			stats->frame_reloads += f.spill_reads + 13;
			stats->executed_blocks += f.blocks;
			stats->native_instructions += retired;
			stats->tlb_hits += f.hits;
			stats->tlb_misses += f.misses;
			stats->direct_loads += f.direct_loads;
			stats->direct_stores += f.direct_stores;
			stats->direct_slow += f.direct_slow;
			stats->direct_faults += f.direct_faults;
			stats->chain_hits += f.chain_hits;
			stats->chain_misses += f.chain_misses;
			stats->ras_hits += f.ras_hits;
			stats->ras_mismatches += f.ras_mismatches;
			stats->ras_overflows += f.ras_overflows;
			stats->ras_underflows += f.ras_underflows;
		}
		if (replay) {
			if (result == C64_GMALLOC_GROW_EXIT)
				return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
			if (!exact && result == C64_TIER_UP_EXIT) {
				if (j->tier_counts) {
					unsigned tslot =
						(unsigned)(((f.source_pc >> 2) ^ (f.source_pc >> 12) ^ (f.source_pc >> 19)) &
									2047u);
					j->tier_counts[tslot] = 0;
				}
				if (c64_jit_promote_tier2(e, f.source_pc) && e->context.pc.value == f.source_pc)
					continue;
				if (j->tier_counts && e->context.pc.value == f.source_pc)
					continue;
			}
			if (!exact && result == C64_GUARD_EXIT) {
				if (c64_jit_unguard(e, f.source_pc) && e->context.pc.value == f.source_pc)
					continue;
			}
			c64_report_view v = fallback(j, c64_interp_step(e), false);
			total_retired += v.instructions;
			if ((v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) ||
				(!open_budget && total_retired >= limit)) {
				v.instructions = total_retired;
				return v;
			}
			/* When a hoisted block-entry guard exits before unguarding (guard_fails == 1),
				finish the current straight-line basic block in the interpreter instead of
				compiling O(L) throwaway suffix blocks at pc+4, pc+8, pc+12... that immediately
				re-trigger the same hoisted guard. */
			if (!exact && result == C64_GUARD_EXIT) {
				for (unsigned steps = 1;
					steps < C64_BLOCK_INSNS && v.kind == C64_EXIT_BLOCK &&
					(open_budget || total_retired < limit) && !c64_interrupt_pending();
					++steps) {
					v = fallback(j, c64_interp_step(e), false);
					total_retired += v.instructions;
				}
				if (v.kind != C64_EXIT_BLOCK && v.kind != C64_EXIT_BRANCH) {
					v.instructions = total_retired;
					return v;
				}
				if (!open_budget && total_retired >= limit)
					return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
			}
			continue;
		}
		if (!exact && (result & 255u) == C64_PIC_MEGA_EXIT) {
			if (j->shared && !(j->flags & (C64_OPEN_BUDGET | C64_SINGLE_PIC))) {
				if (!c64_shared_rx_fill_pic(j->shared, f.source_pc, j->flags, e->context.pc.value,
											false)) {
					pic_fill_src = f.source_pc;
					pic_fill_tgt = e->context.pc.value;
				}
			} else {
				c64_jit_patch_pic_mega(e, f.source_pc);
			}
			result = (result & ~UINT64_C(255)) | C64_EXIT_BRANCH;
		}
		c64_exit_kind kind = (c64_exit_kind)(result & 255);
		if (kind == C64_EXIT_BLOCK || kind == C64_EXIT_BRANCH) {
			if (async_irq && (f.remaining == 0 || c64_interrupt_pending()))
				return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
			if (open_budget || total_retired < limit) {
				unsigned local = (unsigned)(result >> 8) & 255;
				if (!local || !retired || ((!open_budget || exact) && local > retired))
					return jit_internal_exit(e, total_retired, "branch_ret", local, retired, result);
				continue;
			}
			if (!exact && !f.source_pc)
				return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
		}
		if (kind == C64_EXIT_SYSCALL && !exact && j->fast_syscall_declined) {
			j->fast_syscall_declined = false;
			c64_report_view v = c64_boundary(e, kind, total_retired);
			v.svc_immediate = 0;
			return c64_instruction_exit(v, (c64_guest_pc){e->context.pc.value - 4},
										UINT32_C(0xd4000001));
		}
		if (kind == C64_EXIT_SYSCALL && !exact && e->fast_syscall && !c64_interrupt_pending() &&
			!(async_irq && f.remaining == 0)) {
			uint64_t svc_pc = e->context.pc.value - 4;
			if (e->vm->direct.mapping && e->vm->direct.permissions &&
				svc_pc < c64_vm_aperture(e->vm) &&
				(svc_pc & 3) == 0 && (e->vm->direct.permissions[svc_pc >> 12] & C64_PERM_READ)) {
				uint32_t svc_word;
				memcpy(&svc_word, (const void *)(e->vm->direct.bias + svc_pc), sizeof(svc_word));
				e->fast_syscall_yield = false;
				if (svc_word == 0xd4000001u && e->fast_syscall(e->fast_syscall_opaque, e, 0)) {
					if (!e->fast_syscall_yield && !c64_interrupt_pending() &&
						!(async_irq && f.remaining == 0) && (open_budget || total_retired < limit))
						continue;
					return c64_boundary(e, C64_EXIT_LIMIT, total_retired);
				}
			}
		}
		if (!b || b->key.pc.value != f.source_pc)
			b = c64_chain_source(j, f.source_pc);
		if (!b)
			return jit_internal_exit(e, total_retired, "no_src", f.source_pc, result, retired);
		if (kind == C64_EXIT_FAULT) {
			if (exact && c64_memory_exit(f.status) == C64_EXIT_FAULT)
				++stats->native_faults;
			c64_report_view v = c64_jit_recover(e, b, &f, result);
			v.instructions = total_retired;
			return v;
		}
		unsigned local = (unsigned)(result >> 8) & 255;
		if (!local || local > b->key.count || local > retired)
			return jit_internal_exit(e, total_retired, "local_oob", local, b->key.count, retired);
		c64_guest_pc origin = b->key.pc;
		uint64_t lr = 0;
		uint32_t word = 0;
		for (unsigned step = 0; step < local; ++step) {
			if (c64_vm_fetch(e->vm, origin.value, &word, nullptr) != C64_OK)
				return jit_internal_exit(e, total_retired, "fetch", origin.value, local, step);
			if (step + 1 < local)
				origin = c64_trace_step(origin, word, &lr);
		}
		if (kind == C64_EXIT_SYSCALL) {
			if (exact)
				++stats->syscall_exits;
			c64_report_view v = c64_boundary(e, kind, total_retired);
			v.svc_immediate = (uint16_t)(word >> 5);
			return c64_instruction_exit(v, origin, word);
		}
		c64_report_view v = c64_boundary(e, kind, total_retired);
		return c64_instruction_exit(v, origin, word);
	next_iter:;
	}
}
