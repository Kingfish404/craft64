#ifndef C64_RUNTIME_ENGINE_H
#define C64_RUNTIME_ENGINE_H

#include "core/abi/native_frame.h"

void c64_engine_hi_tlb_fill(c64_native_frame *f, uint64_t page_num, const uint8_t *host_page,
							bool writable);

#endif
