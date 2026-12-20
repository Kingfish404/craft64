#ifndef C64_COMPILER_H
#define C64_COMPILER_H
#include "compile/cache/storage.h"
#include <sys/types.h>

enum { C64_COMPILER_KEYS = 4096, C64_COMPILER_TICKETS = 16384 };
typedef enum { C64_P0, C64_P1, C64_P2, C64_P3 } c64_priority;
typedef enum { C64_POOL_MIXED, C64_POOL_PLANNER } c64_pool_role;
typedef struct c64_pool c64_pool;
typedef struct c64_ticket c64_ticket;

c64_status c64_pool_open(const c64_run_config *config, c64_pool **out);
typedef c64_status (*c64_compile_fn)(void *, const c64_frozen *, c64_artifact *);
c64_status c64_pool_create(const c64_run_config *config, c64_pool_role role, c64_compile_fn compile,
							void *opaque, c64_pool **out);
void c64_pool_close(c64_pool *pool);
bool c64_pool_prefork(c64_pool *pool);
void c64_pool_postfork(c64_pool *pool, bool child);
c64_status c64_submit(c64_pool *pool, const c64_frozen *request, c64_priority priority, c64_ticket **out);
c64_status c64_ticket_wait(c64_ticket *ticket, int timeout_ms, const c64_artifact **out);
void c64_ticket_cancel(c64_ticket *ticket);
void c64_ticket_release(c64_ticket *ticket);

typedef struct {
	int fd;
	pid_t pid;
	uint64_t id;
	const char *path;
} c64_worker;
c64_status c64_worker_compile(c64_worker *worker, const c64_frozen *request, c64_artifact *out);
c64_status c64_worker_compile_retry(c64_worker *worker, const c64_frozen *request, c64_artifact *out);
void c64_worker_close(c64_worker *worker);
int c64_worker_serve(int fd);
c64_status c64_compile_local(const c64_frozen *request, c64_artifact *out);
enum { C64_FROZEN_MAX = 144 + 4 * C64_BLOCK_INSNS };
size_t c64_freeze_encode(const c64_frozen *r, uint8_t out[static C64_FROZEN_MAX]);
bool c64_freeze_decode(c64_byte_span wire, c64_frozen *out);

typedef struct c64_backend {
	/* Without a pool, demand compilation runs synchronously. A forked AOT
		executor can still use a single external compiler via demand_worker. */
	c64_pool *pool;
	c64_worker demand_worker;
	char *demand_worker_path;
	c64_storage disk;
	c64_bundle bundle;
	bool process;
} c64_backend;
#endif
