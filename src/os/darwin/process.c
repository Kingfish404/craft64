#include "os/darwin/internal.h"
#include "core/base/endian.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	uint64_t sp;
	uint64_t argc;
	uint64_t argv_va;
	uint64_t envp_va;
	uint64_t apple_va;
} darwin_stack_info;

static c64_status setup_darwin_stack(c64_vm *vm, const c64_darwin_config *cfg,
									darwin_stack_info *out) {
	uint64_t bottom = C64_DARWIN_STACK_TOP - C64_DARWIN_STACK_SIZE;
	c64_status st = c64_darwin_vm_map(vm, bottom, C64_DARWIN_STACK_SIZE,
									C64_PERM_READ | C64_PERM_WRITE);
	if (st != C64_OK)
		return st;
	size_t argc = cfg->argc;
	size_t envc = cfg->envc;
	const char *default_argv[1] = {"darwin-probe"};
	const char *const *argv = cfg->argv;
	if (argc == 0 || !argv) {
		argv = default_argv;
		argc = 1;
	}
	uint64_t sp = C64_DARWIN_STACK_TOP - 16u;
	uint64_t *argv_ptrs = calloc(argc + 1u, sizeof(uint64_t));
	uint64_t *env_ptrs = calloc(envc + 1u, sizeof(uint64_t));
	if (!argv_ptrs || !env_ptrs) {
		free(argv_ptrs);
		free(env_ptrs);
		return C64_ERR_NOMEM;
	}
	for (size_t i = argc; i > 0; --i) {
		const char *s = argv[i - 1] ? argv[i - 1] : "";
		size_t len = strlen(s) + 1u;
		sp -= len;
		st = c64_vm_write(vm, sp, s, len, nullptr);
		if (st != C64_OK)
			goto done;
		argv_ptrs[i - 1] = sp;
	}
	for (size_t i = envc; i > 0; --i) {
		const char *s = cfg->envp && cfg->envp[i - 1] ? cfg->envp[i - 1] : "";
		size_t len = strlen(s) + 1u;
		sp -= len;
		st = c64_vm_write(vm, sp, s, len, nullptr);
		if (st != C64_OK)
			goto done;
		env_ptrs[i - 1] = sp;
	}
	size_t words = 1u + (argc + 1u) + (envc + 1u) + 2u; /* argc, argv, 0, envp, 0, apple[0]=0 */
	sp = (sp - words * 8u) & ~UINT64_C(15);
	uint8_t *vec = calloc(words, 8u);
	if (!vec) {
		st = C64_ERR_NOMEM;
		goto done;
	}
	size_t k = 0;
	c64_store_le64(vec + 8u * k++, (uint64_t)argc);
	uint64_t argv_va = sp + 8u * k;
	for (size_t i = 0; i < argc; ++i)
		c64_store_le64(vec + 8u * k++, argv_ptrs[i]);
	c64_store_le64(vec + 8u * k++, 0);
	uint64_t envp_va = sp + 8u * k;
	for (size_t i = 0; i < envc; ++i)
		c64_store_le64(vec + 8u * k++, env_ptrs[i]);
	c64_store_le64(vec + 8u * k++, 0);
	uint64_t apple_va = sp + 8u * k;
	c64_store_le64(vec + 8u * k++, argv_ptrs[0]); /* apple[0] = executable_path */
	c64_store_le64(vec + 8u * k++, 0);
	st = c64_vm_write(vm, sp, vec, words * 8u, nullptr);
	free(vec);
	if (st == C64_OK) {
		*out = (darwin_stack_info){
			.sp = sp,
			.argc = (uint64_t)argc,
			.argv_va = argv_va,
			.envp_va = envp_va,
			.apple_va = apple_va,
		};
	}
done:
	free(argv_ptrs);
	free(env_ptrs);
	return st;
}

c64_status c64_darwin_run(c64_engine *engine, const c64_macho_info *info,
							const c64_darwin_config *config, c64_report_view *out) {
	if (!engine || !info || !out)
		return C64_ERR_ARGUMENT;
	c64_darwin_config cfg = config ? *config : (c64_darwin_config){0};
	c64_vm *vm = c64_engine_memory(engine);
	vm->prefer_wide_aperture = true;
	vm->prefer_64g_aperture = true;
	darwin_stack_info stk = {0};
	c64_status st = setup_darwin_stack(vm, &cfg, &stk);
	if (st != C64_OK)
		return st;
	st = c64_darwin_map_commpage(vm);
	if (st != C64_OK)
		return st;
	st = c64_darwin_vm_map(vm, C64_DARWIN_TSD_ADDR, C64_DARWIN_PAGE_SIZE,
							C64_PERM_READ | C64_PERM_WRITE);
	if (st != C64_OK)
		return st;

	c64_guest_context *ctx = c64_engine_context(engine);
	st = c64_context_init(ctx, (c64_guest_pc){info->entry_pc});
	if (st != C64_OK)
		return st;
	ctx->sp = stk.sp;
	ctx->x[0] = stk.argc;
	ctx->x[1] = stk.argv_va;
	ctx->x[2] = stk.envp_va;
	ctx->x[3] = stk.apple_va;
	ctx->tpidrro_el0 = C64_DARWIN_TSD_ADDR;
	uint32_t probe_insn = 0;
	if (c64_vm_read(vm, C64_DARWIN_EXIT_TRAMPOLINE, &probe_insn, sizeof(probe_insn), nullptr) ==
		C64_OK)
		ctx->x[30] = C64_DARWIN_EXIT_TRAMPOLINE;

	c64_darwin_process proc = {
		.engine = engine,
		.vm = vm,
		.config = cfg,
		.mmap_cursor = C64_DARWIN_MMAP_BASE,
		.pid = cfg.pid ? cfg.pid : (uint32_t)getpid(),
		.next_port = 0x1000u,
	};
	for (unsigned i = 0; i < C64_DARWIN_FD_LIMIT; ++i)
		proc.host_fds[i] = -1;
	if (cfg.desktop) {
		proc.host_fds[0] = STDIN_FILENO;
		proc.host_fds[1] = STDOUT_FILENO;
		proc.host_fds[2] = STDERR_FILENO;
	}
	(void)c64_darwin_libsystem_init(&proc, stk.envp_va);

	c64_budget budget = cfg.budget;
	uint64_t total = 0;
	c64_report_view view = {0};
	for (;;) {
		view = c64_engine_run(engine, budget);
		total += view.instructions;
		if (budget.present)
			budget.instructions = budget.instructions > view.instructions
									? budget.instructions - view.instructions
									: 0;
		if (view.kind != C64_EXIT_SYSCALL)
			break;
		if (!c64_darwin_dispatch_svc(&proc, view.svc_immediate))
			break;
		if (proc.exited) {
			view.kind = C64_EXIT_PROCESS;
			view.process_status = proc.exit_status;
			break;
		}
		if (budget.present && budget.instructions == 0) {
			view = c64_boundary(engine, C64_EXIT_LIMIT, total);
			break;
		}
	}
	view.instructions = total;
	for (unsigned i = 0; i < C64_DARWIN_FD_LIMIT; ++i)
		if (proc.fd_owned[i] && proc.host_fds[i] >= 0)
			close(proc.host_fds[i]);
	c64_darwin_libsystem_destroy(&proc);
	c64_darwin_display_destroy(&proc);
	free(proc.streams[0]);
	free(proc.streams[1]);
	*out = view;
	return C64_OK;
}
