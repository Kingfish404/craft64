#ifndef C64_CORE_ABI_JIT_LAYOUT_H
#define C64_CORE_ABI_JIT_LAYOUT_H

#include "core/abi/native_frame.h"
#include "core/abi/va.h"
#include "craft64/types.h"
#include <stddef.h>
#include <stdint.h>

/* Machine-code-visible prefix of struct c64_jit. Offsets are verified by
	static_assert against struct c64_jit in runtime/jit so RV64 codegen never
	depends on runtime/jit headers. */
typedef struct c64_jit_hot {
	void *pic_log;
	uint64_t pic_log_len;
	c64_digest profile, image;
	bool exact;
	unsigned isa, flags;
	c64_va_mode va_mode;
	uint64_t mapping_epoch, code_epoch, exec_map_epoch, rebind_epoch, incoming_epoch;
	c64_hi_tlb_entry *hi_tlb;
	uint64_t hi_tlb_mapping_epoch, hi_tlb_dirty;
	bool hi_tlb_fast_stores;
	uint64_t last_ivau_page;
	void (*ic_ivau)(c64_native_frame *, uint64_t);
	uint64_t (*cntvct)(c64_native_frame *);
	void (*crypto)(c64_native_frame *, uint32_t, unsigned);
	uint64_t (*fast_syscall)(c64_native_frame *);
} c64_jit_hot;

static_assert(offsetof(c64_jit_hot, pic_log) == 0);
static_assert(offsetof(c64_jit_hot, pic_log_len) == 8);
static_assert(offsetof(c64_jit_hot, code_epoch) == 104);
static_assert(offsetof(c64_jit_hot, last_ivau_page) == 168);
static_assert(offsetof(c64_jit_hot, ic_ivau) == 176);
static_assert(offsetof(c64_jit_hot, cntvct) == 184);
static_assert(offsetof(c64_jit_hot, crypto) == 192);
static_assert(offsetof(c64_jit_hot, fast_syscall) == 200);

#endif
