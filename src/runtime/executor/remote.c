#include "runtime/jit/jit.h"
#include "runtime/executor/executor.h"
#include "compile/pool/compiler.h"
#include "core/base/endian.h"
#include <stdatomic.h>
#include <unistd.h>

static const c64_mem_ops remote_mem_ops = {
	.read = c64_exec_read,
	.write = c64_exec_write,
};

c64_status c64_remote_poison(c64_remote *r) {
	r->poisoned = true;
	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
	return C64_ERR_INTERNAL;
}
void c64_remote_close(c64_remote *r) {
	if (r->vm && r->vm->remote == r) {
		__atomic_store_n(&r->vm->mem_ops, nullptr, __ATOMIC_RELEASE);
		r->vm->remote = nullptr;
		r->vm = nullptr;
	}
	if (r->fd >= 0)
		close(r->fd);
	c64_child_reap(r->pid, !r->finalized);
	r->fd = -1;
	r->pid = 0;
}
c64_status c64_exchange(c64_remote *r, c64_channel channel, unsigned op, c64_byte_span request,
						uint8_t *reply, size_t capacity, size_t *length) {
	if (r->poisoned || r->finalized || r->id == UINT64_MAX)
		return c64_remote_poison(r);
	c64_control c = {channel, op, r->generation, ++r->id, C64_OK, false}, answer;
	if (!c64_send(r->fd, &c, request, -1, r->timeout) ||
		!c64_receive(r->fd, &answer, reply, capacity, length, nullptr, r->timeout) || !answer.reply ||
		answer.id != c.id || answer.generation != c.generation || answer.channel != channel ||
		answer.op != op)
		return c64_remote_poison(r);
	return answer.status;
}
c64_status c64_executor_start(c64_remote *r, c64_engine *e, const c64_run_config *cfg,
								const c64_digest *image, const c64_bundle *bundle) {
	static _Atomic uint64_t generation = 1;
	*r = (c64_remote){.fd = -1, .timeout = C64_IPC_TIMEOUT, .generation = atomic_fetch_add(&generation, 1)};
	int pair[2];
	if (!r->generation || !c64_ipc_pair(pair, false))
		return C64_ERR_INTERNAL;
	r->pid = fork();
	if (r->pid == 0) {
		close(pair[0]);
		/* c64_child_channel closes all fds >= 4; clear pre-open RO file fds
			first so c64_direct_open copies from shared_host instead of EBADF. */
		c64_vm_close_ro_files(e->vm);
		if (!c64_child_channel(pair[1]))
			_exit(125);
		pair[1] = 3;
		c64_status st = c64_jit_enable(e, cfg, image);
		if (st == C64_OK && e->jit && bundle) {
			e->jit->backend->bundle = *bundle;
			e->jit->backend->bundle.borrowed = true;
		}
		c64_control boot = {C64_BOOT, 1, r->generation, 1, st, true};
		uint8_t pid[8];
		c64_store_le64(pid, (uint64_t)getpid());
		bool ok = c64_send(pair[1], &boot, (c64_byte_span){pid, 8}, -1, r->timeout);
		int code = ok && st == C64_OK ? c64_executor_serve(pair[1], r->generation, e) : 125;
		c64_engine_destroy(e);
		close(pair[1]);
		_exit(code);
	}
	close(pair[1]);
	r->fd = pair[0];
	uint8_t data[8];
	size_t n;
	c64_control reply;
	if (r->pid < 0 || !c64_receive(r->fd, &reply, data, 8, &n, nullptr, r->timeout) || n != 8 ||
		c64_load_le64(data) != (uint64_t)r->pid || !reply.reply || reply.id != 1 || reply.op != 1 ||
		reply.generation != r->generation || reply.channel != C64_BOOT || reply.status) {
		c64_remote_close(r);
		return C64_ERR_INTERNAL;
	}
	r->id = 1;
	r->vm = e->vm;
	e->vm->remote = r;
	__atomic_store_n(&e->vm->mem_ops, &remote_mem_ops, __ATOMIC_RELEASE);
	return C64_OK;
}
c64_report_view c64_remote_run(c64_remote *r, c64_engine *e, c64_budget budget) {
	uint8_t data[C64_RUN_BYTES];
	size_t n;
	c64_report_view v;
	c64_guest_context ctx;
	if (c64_run_encode(budget, &e->context, data) &&
		c64_exchange(r, C64_RUN, 1, (c64_byte_span){data, 16 + C64_CONTEXT_WIRE_SIZE}, data, sizeof(data),
					&n) == C64_OK &&
		c64_event_decode((c64_byte_span){data, n}, &v, &ctx) &&
		(!budget.present || v.instructions <= budget.instructions)) {
		e->context = ctx;
		return v;
	}
	c64_remote_poison(r);
	return c64_boundary(e, C64_EXIT_INTERNAL, 0);
}
c64_status c64_remote_finalize(c64_remote *r, c64_jit_totals *stats) {
	uint8_t bytes[4096];
	size_t n;
	if (c64_exchange(r, C64_FINALIZE, 1, (c64_byte_span){0}, bytes, sizeof(bytes), &n) != C64_OK ||
		!c64_stats_decode((c64_byte_span){bytes, n}, stats))
		return c64_remote_poison(r);
	r->finalized = true;
	return C64_OK;
}
