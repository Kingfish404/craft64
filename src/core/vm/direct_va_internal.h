#ifndef C64_VM_DIRECT_VA_INTERNAL_H
#define C64_VM_DIRECT_VA_INTERNAL_H

#include "core/vm/vm.h"

#if defined(__linux__) && UINTPTR_MAX == UINT64_MAX
enum { C64_AP_STD = 0, C64_AP_MID = 1, C64_AP_WIDE = 2 };

unsigned c64_direct_desired_tier(const c64_vm *vm);
unsigned c64_direct_current_tier(const c64_direct_va *d);
bool c64_direct_perm_borrow_ok(unsigned permissions);
int c64_direct_host_protection(unsigned permissions);
bool c64_direct_ensure_memfd(c64_vm *vm);
void c64_direct_evacuate_all_borrowed(c64_vm *vm);
void c64_direct_shrink_pages(c64_vm *vm);
void c64_direct_install_private_run(c64_vm *vm, size_t first, size_t end);
#endif

#endif
