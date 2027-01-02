#ifndef C64_HOST_LINUX_RX_MEM_H
#define C64_HOST_LINUX_RX_MEM_H

#include <stddef.h>
#include <stdint.h>

#if defined(__linux__) && defined(__riscv) && __riscv_xlen == 64 &&                                    \
	__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define C64_NATIVE 1
#else
#define C64_NATIVE 0
#endif

bool c64_icache_fast(void);
bool c64_icache_patch_coherent(void);
bool c64_icache_syscall_blocked(void);
int c64_icache_syscall_errno(void);
int c64_icache_flush_global(void *start, void *end);
int c64_icache_flush_thread(void);

bool c64_rx_mem_dual_alloc_ex(size_t link_bytes, size_t code_bytes, bool prefer_huge,
							uint8_t **out_base, uint8_t **out_rx, uint8_t **out_rw);
bool c64_rx_mem_dual_alloc(size_t link_bytes, size_t code_bytes, uint8_t **out_base,
						uint8_t **out_rx, uint8_t **out_rw);
bool c64_rx_mem_collapse_huge(void *rx, size_t code_bytes);
void *c64_rx_mem_map_rw(size_t bytes, bool noreserve);
void c64_rx_mem_unmap(void *p, size_t bytes);
bool c64_rx_mem_protect_rx(void *p, size_t bytes);
void c64_rx_mem_dontneed(void *p, size_t bytes);

#endif
