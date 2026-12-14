#ifndef C64_RV64_ABI_H
#define C64_RV64_ABI_H
#include "core/abi/native_frame.h"

extern const uint8_t rv_core[32];

uint8_t *c64_native_vector_address(c64_native_frame *f, uint64_t address, unsigned desc);
uint64_t c64_native_libc_thunk(c64_native_frame *f, uint64_t x0, uint64_t x1, uint64_t x2,
								uint64_t kind);
const c64_libm_fn *c64_native_libm_table(void);
void c64_native_resolve_flags(c64_native_frame *f);
c64_status c64_publish_words(const uint32_t *words, size_t count, c64_executable *out);
void c64_native_commit_stores(c64_native_frame *f);
uint64_t c64_native_memory(c64_native_frame *f, uint64_t address, uint64_t value, uint64_t desc);
uint64_t c64_native_call(const c64_executable *rx, c64_native_frame *f, uint64_t limit);
#endif
