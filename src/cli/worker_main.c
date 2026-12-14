#include "compile/pool/compiler.h"
#include "core/base/checked.h"
#include <limits.h>
#include <stdlib.h>

int main(void) {
	uint64_t fd;
	return c64_decimal(getenv("CRAFT64_COMPILER_FD"), 0, INT_MAX, &fd) ? c64_worker_serve((int)fd) : 2;
}
