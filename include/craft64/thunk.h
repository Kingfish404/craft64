#ifndef C64_THUNK_H
#define C64_THUNK_H

#include "craft64/context.h"
#include "craft64/memory.h"

/* Guest shims put a one-based table selector in X8 and issue this SVC.
   The callback can inspect argument registers, set vector results and return X0.
   Copy guest buffers through the accessors below for either executor mode. */
enum { C64_THUNK_SVC = 0xc64 };
typedef uint64_t c64_thunk_fn(void *opaque, c64_guest_context *context, c64_vm *vm);
typedef struct {
    const char *soname, *symbol, *version; /* Null version selects an unversioned symbol. */
    c64_thunk_fn *invoke;
    void *opaque;
} c64_thunk;
typedef struct {
    const c64_thunk *entries;
    size_t count;
} c64_thunk_table;

c64_status c64_thunk_validate(const c64_thunk_table *table);
/* Resolve a validated, immutable table. A failed lookup clears the selector. */
c64_status c64_thunk_resolve(const c64_thunk_table *table, const char *soname, const char *symbol,
                             const char *version, uint64_t *selector);
c64_status c64_thunk_read(c64_vm *vm, uint64_t address, void *out, size_t size);
c64_status c64_thunk_write(c64_vm *vm, uint64_t address, const void *data, size_t size);
#endif
