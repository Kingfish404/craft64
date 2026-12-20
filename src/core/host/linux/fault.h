#ifndef C64_HOST_FAULT_H
#define C64_HOST_FAULT_H

#include <signal.h>
#include <stddef.h>

typedef bool (*c64_host_bus_hook)(int sig, siginfo_t *info, void *ucontext);

bool c64_host_bus_enable(void);
bool c64_host_bus_register(c64_host_bus_hook hook);
bool c64_host_bus_copy(void *dst, const void *src, size_t size, const void *hazard,
						size_t hazard_size, bool atomic_scalar, bool write_hazard);
bool c64_host_bus_memmove(void *dst, const void *src, size_t size, bool overlap);
bool c64_host_bus_memset(void *dst, int byte, size_t size);
bool c64_host_bus_memcmp(const void *a, const void *b, size_t size, int *out);
bool c64_host_bus_probe(const void *hazard);

#endif
