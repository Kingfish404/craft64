#ifndef C64_SESSION_H
#define C64_SESSION_H
#include "core/base/config.h"
#include "core/base/interrupt.h"
#include "core/abi/exec_state.h"
#include "core/vm/vm.h"

struct c64_jit;
struct c64_interp_cache;

struct c64_engine {
	union {
		c64_exec_state exec;
		struct {
			C64_EXEC_STATE_FIELDS
		};
	};
	struct c64_jit *jit;
	struct c64_interp_cache *interp_cache;
	bool exited;
	bool shared_vm;
	uint8_t exit_code;
	bool (*fast_syscall)(void *opaque, c64_engine *e, uint16_t svc);
	void *fast_syscall_opaque;
	bool fast_syscall_yield;
	bool interp_fast_stores;
	bool interp_had_store;
};
static_assert(offsetof(c64_engine, exec) == 0);

c64_status c64_engine_create_thread_with_jit(c64_engine *parent, struct c64_jit *pooled,
											c64_engine **out);
void c64_engine_reset_interp_cache(c64_engine *e);
void c64_clear_monitor(c64_engine *engine);
c64_report_view c64_boundary(c64_engine *engine, c64_exit_kind kind, uint64_t retired);
c64_report_view c64_instruction_exit(c64_report_view exit, c64_guest_pc pc, uint32_t word);
#endif
