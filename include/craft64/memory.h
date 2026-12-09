#ifndef C64_MEMORY_H
#define C64_MEMORY_H

#include "craft64/types.h"

typedef struct c64_vm c64_vm;

typedef enum {
    C64_PERM_NONE = 0, C64_PERM_READ = 1, C64_PERM_WRITE = 2, C64_PERM_EXEC = 4
} c64_permission;

typedef enum { C64_ACCESS_FETCH, C64_ACCESS_READ, C64_ACCESS_WRITE } c64_access;
typedef enum { C64_FAULT_UNMAPPED, C64_FAULT_PROTECTION, C64_FAULT_ALIGNMENT } c64_fault_kind;

typedef struct {
    c64_guest_address address;
    c64_access access;
    c64_fault_kind kind;
    c64_byte_count size;
} c64_fault;

/* Map/protect/unmap take complete pages. A transfer checks the whole byte
   interval before changing memory or the output buffer. A fault identifies
   the first inaccessible byte and the original transfer size. */
c64_status c64_vm_create(uint8_t va_bits, c64_vm **out);
c64_status c64_vm_clone(const c64_vm *source, c64_vm **out);
void c64_vm_destroy(c64_vm *vm);
c64_status c64_vm_map(c64_vm *vm, c64_guest_range range, unsigned permissions);
c64_status c64_vm_protect(c64_vm *vm, c64_guest_range range, unsigned permissions);
c64_status c64_vm_unmap(c64_vm *vm, c64_guest_range range);
c64_status c64_vm_read(c64_vm *vm, uint64_t address, void *out, size_t size, c64_fault *fault);
c64_status c64_vm_fetch(c64_vm *vm, uint64_t address, uint32_t *word, c64_fault *fault);
c64_status c64_vm_write(c64_vm *vm, uint64_t address, const void *data, size_t size, c64_fault *fault);
uint64_t c64_vm_mapping_epoch(const c64_vm *vm);
uint64_t c64_vm_page_generation(c64_vm *vm, uint64_t address);

#endif
