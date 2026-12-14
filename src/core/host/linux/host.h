#ifndef C64_HOST_H
#define C64_HOST_H
#include "craft64/types.h"

typedef struct {
	uint32_t available_cpus, scalar_isa, probed_isa, ext_isa, vlenb;
	bool fast_lui_mem;
} c64_host_caps;

c64_host_caps c64_host_capabilities(void);
bool c64_host_sha256(const c64_byte_span *parts, size_t count, c64_digest *out);
uint64_t c64_host_memory_available(void);
bool c64_host_memory_fits(uint64_t bytes);
enum { C64_RANDOM_NONBLOCK = 1, C64_RANDOM_STRONG = 2, C64_RANDOM_INSECURE = 4 };
/* Returns a byte count or -1 with host errno. */
int64_t c64_host_entropy(uint8_t *data, size_t size, unsigned flags);
bool c64_host_time(unsigned id, int64_t *seconds, uint32_t *nanoseconds);
bool c64_host_membarrier_init(void);
bool c64_host_membarrier_ready(void);
void c64_host_membarrier_private_expedited(void);
#endif
