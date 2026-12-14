#define _GNU_SOURCE
#include "core/host/linux/host.h"
#ifdef __linux__
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>

static int membarrier_state; /* 0 = uninit, 1 = supported, -1 = unsupported */

bool c64_host_membarrier_init(void) {
	int s = __atomic_load_n(&membarrier_state, __ATOMIC_ACQUIRE);
	if (s != 0)
		return s == 1;
	long cmds = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
	bool ok = cmds > 0 &&
			(cmds & MEMBARRIER_CMD_PRIVATE_EXPEDITED) &&
			(cmds & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED) &&
			syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
	__atomic_store_n(&membarrier_state, ok ? 1 : -1, __ATOMIC_RELEASE);
	return ok;
}

bool c64_host_membarrier_ready(void) {
	return __atomic_load_n(&membarrier_state, __ATOMIC_ACQUIRE) == 1;
}

void c64_host_membarrier_private_expedited(void) {
	if (__atomic_load_n(&membarrier_state, __ATOMIC_ACQUIRE) == 1)
		(void)syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0);
}
#else
bool c64_host_membarrier_init(void) {
	return false;
}
bool c64_host_membarrier_ready(void) {
	return false;
}
void c64_host_membarrier_private_expedited(void) {}
#endif
