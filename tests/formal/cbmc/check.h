#ifndef C64_FORMAL_CHECK_H
#define C64_FORMAL_CHECK_H

#include <assert.h>
#include <stdint.h>

#ifdef __CPROVER__
/* C23 spellings used by the production headers, for CBMC's C11 parser. */
#include <stdalign.h>
#include <stdbool.h>
#define nullptr NULL
#undef static_assert
#define static_assert(expr) _Static_assert(expr, #expr)
extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);
extern bool nondet_bool(void);
#else
#include <stdio.h>
#endif

#endif
