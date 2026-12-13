#ifndef C64_ENGINE_H
#define C64_ENGINE_H

#include "craft64/context.h"
#include "craft64/memory.h"
#include "craft64/profile.h"

typedef struct c64_engine c64_engine;
typedef struct c64_run_report c64_run_report;

typedef enum { C64_ENGINE_AUTO, C64_ENGINE_INTERP, C64_ENGINE_JIT } c64_engine_mode;
typedef enum { C64_COMPILER_LOCAL, C64_COMPILER_PROCESS } c64_compiler_mode;
typedef enum { C64_EXECUTOR_LOCAL, C64_EXECUTOR_PROCESS } c64_executor_mode;
typedef enum { C64_PRETRANSLATE_OFF, C64_PRETRANSLATE_ENTRY, C64_PRETRANSLATE_AOT }
	c64_pretranslate_mode;
typedef enum { C64_CACHE_DEFAULT, C64_CACHE_OFF, C64_CACHE_DIRECTORY } c64_cache_mode;

typedef struct {
	bool present;
	uint64_t instructions;
} c64_budget;

/* Hooks borrow opaque for the lifetime of the loader. The clock supplies
	guest seconds/nanoseconds for realtime (0) or elapsed monotonic (1).
	Entropy fills the supplied span on success. The output hook returns the
	number accepted, including a short write. Zero reports an I/O error.
	A null output hook captures both streams in the report. */
typedef struct {
	void *opaque;
	bool (*clock)(void *opaque, unsigned id, int64_t *seconds, uint32_t *nanoseconds);
	bool (*entropy)(void *opaque, uint8_t *data, size_t size);
	size_t (*output)(void *opaque, unsigned fd, c64_byte_span bytes);
	bool replay_entropy;
} c64_process_services;

typedef enum { C64_VA_AUTO, C64_VA_EXACT, C64_VA_BIASED, C64_VA_NO_GUARD, C64_VA_PORTABLE } c64_va_mode;

typedef struct {
	c64_engine_mode engine;
	c64_compiler_mode compiler;
	c64_executor_mode executor;
	c64_pretranslate_mode pretranslate;
	c64_budget budget;
	uint32_t compiler_workers;       /* Zero requests automatic sizing. */
	const char *compiler_worker;     /* Null selects the sibling executable. */
	const char *launcher_path;       /* Null resolves /proc/self/exe. */
	const char *x86_64_runner;       /* Optional native runner for EM_X86_64 binaries. */
	const char *i386_runner;         /* Optional native runner for EM_386 binaries. */
	c64_cache_mode cache_mode;
	const char *cache_directory;     /* Null requests selection at cache open. */
	uint64_t cache_bytes;
	uint64_t loader_repeat;
	bool loader_timing;
	bool jit_stats;
	bool region_diagnostics;
	bool hot_mesh_diagnostics;
	bool perf_map;
	bool perf_dump;
	bool syscall_trace;
	bool desktop;
	bool replace_fex;                /* Delegate FEX/FEXInterpreter launches to x86_64_runner. */
	c64_process_services services;
	c64_va_mode va_mode;
} c64_run_config;

typedef enum {
	C64_EXIT_BLOCK, C64_EXIT_BRANCH, C64_EXIT_SYSCALL, C64_EXIT_EXCEPTION,
	C64_EXIT_FAULT, C64_EXIT_UNSUPPORTED, C64_EXIT_PROCESS, C64_EXIT_LIMIT,
	C64_EXIT_INTERNAL, C64_EXIT_BREAKPOINT
} c64_exit_kind;

/* Output spans are valid for the lifetime of the owning run report. */
typedef struct {
	c64_exit_kind kind;
	c64_guest_pc pc;
	c64_guest_pc origin_pc;    /* Faulting or terminating instruction, when fetched. */
	uint32_t encoding;
	bool has_instruction;
	uint64_t instructions;
	uint8_t process_status;
	uint16_t svc_immediate;
	c64_fault fault;
	c64_byte_span stdout_bytes, stderr_bytes;
} c64_report_view;

[[nodiscard]] c64_run_config c64_run_config_default(void);
[[nodiscard]] c64_status c64_run_config_validate(const c64_run_config *config);
[[nodiscard]] uint32_t c64_worker_count(c64_pretranslate_mode mode, uint32_t available);

typedef struct {
	uint64_t compiled_blocks, pretranslated_blocks, cache_hits, cache_misses, negative_hits;
	uint64_t unsupported_blocks, invalidations, executed_blocks, native_instructions;
	uint64_t fallbacks, fallback_instructions, tlb_hits, tlb_misses;
	uint64_t code_bytes, fault_points, loads, stores, branches, jumps;
	uint64_t native_faults, syscall_exits, instruction_helper_calls;
	uint64_t guest_code_instructions, frame_spills, frame_reloads;
	uint64_t body_host_instructions, measured_host_instructions, trampoline_calls;
	uint64_t direct_loads, direct_stores, direct_faults, direct_slow, chain_hits, chain_misses;
	uint64_t ras_hits, ras_mismatches, ras_overflows, ras_underflows;
	uint64_t compile_requests, pack_hits, pack_writes, aot_requests, aot_index_hits, aot_installs;
	uint64_t vector_instructions, vector_configs, aot_prepare_ns;
	uint64_t resident_blocks, resident_code_bytes, aot_index_entries, artifact_cache_bytes;
} c64_jit_stats;

bool c64_native_available(void);
c64_status c64_engine_configure(c64_engine *engine, const c64_run_config *config);
c64_jit_stats c64_engine_jit_stats(const c64_engine *engine);
c64_jit_stats c64_run_report_jit_stats(const c64_run_report *report);

/* Single-task execution. The engine owns its address space and canonical
	state. Their borrowed handles remain valid until the engine is destroyed. */
c64_status c64_engine_create(const c64_guest_profile *profile, c64_engine **out);
c64_status c64_engine_clone(const c64_engine *source, c64_engine **out);
/* Attach a sibling thread engine sharing parent's VM with its own canonical
	context and private JIT. Destroy it before destroying the owning parent. */
c64_status c64_engine_attach_thread(c64_engine *parent, c64_engine **out);
void c64_engine_destroy(c64_engine *engine);
c64_vm *c64_engine_memory(c64_engine *engine);
c64_guest_context *c64_engine_context(c64_engine *engine);
/* Zero prohibits ZVA (the default). Enabled blocks contain 4..2048 bytes. */
c64_status c64_engine_set_zva(c64_engine *engine, unsigned block_bytes);
void c64_engine_process_exit(c64_engine *engine, uint8_t status);
c64_report_view c64_engine_step(c64_engine *engine);
c64_report_view c64_engine_run(c64_engine *engine, c64_budget budget);

/* Re-entrant Host -> Guest AAPCS64 call primitive. Saves/restores caller
	context and exclusive reservation, passes x[0..8], v[0..7] and optional
	stack arguments, sets LR to sentinel_pc, and loops until guest returns to
	sentinel_pc or on_exit declines to continue. */
typedef bool c64_call_exit_fn(void *opaque, c64_engine *engine, const c64_report_view *exit);
typedef struct {
	uint64_t x[9];
	c64_vector128 v[8];
	const void *stack_args;
	size_t stack_bytes;
	uint64_t sentinel_pc;
	c64_budget budget;
	c64_call_exit_fn *on_exit;
	void *opaque;
} c64_call_frame;
c64_status c64_engine_call(c64_engine *engine, c64_guest_pc target, c64_call_frame *frame,
							c64_report_view *out_exit);

c64_report_view c64_run_report_view(const c64_run_report *report);
void c64_run_report_destroy(c64_run_report *report);

void c64_set_host_argv(int argc, char **argv);
#endif
