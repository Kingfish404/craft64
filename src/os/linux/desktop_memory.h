#ifndef C64_DESKTOP_MEMORY_H
#define C64_DESKTOP_MEMORY_H
#include "os/linux/personality.h"

bool c64_free_range(const c64_process *p, uint64_t start, uint64_t size, uint64_t *out);
bool c64_backing_fits(const c64_vm *vm, uint64_t size, size_t replaced);
size_t c64_sparse_next(const c64_process *p, uint64_t addr);
bool c64_sparse_room(c64_process *p);
void c64_sparse_edit(c64_process *p, uint64_t start, uint64_t end, bool insert);
void c64_sparse_set(c64_process *p, uint64_t start, uint64_t end, uint8_t perm);
void c64_sparse_protect(c64_process *p, uint64_t start, uint64_t end, uint8_t perm);
bool c64_sparse_set_fork_flags(c64_process *p, uint64_t start, uint64_t end, uint8_t set_mask,
								uint8_t clear_mask);
bool c64_sparse_set_shared_file(c64_process *p, uint64_t start, uint64_t end, uint8_t perm,
								int host_fd, uint64_t file_offset);
void c64_sparse_madvise_dontneed(c64_process *p, uint64_t start, uint64_t end);
bool c64_sparse_materialize_slice(c64_process *p, uint64_t start, uint64_t end, uint8_t perm);
bool c64_sparse_move(c64_process *p, uint64_t old_addr, uint64_t old_size, uint64_t dst,
					uint64_t new_size, uint8_t perm, uint8_t fork_flags, bool dontunmap);
void c64_vm_apply_fork_advice(c64_process *p);
void c64_sparse_destroy(c64_process *p);
bool c64_sparse_demand_fault(c64_process *p, uint64_t addr, c64_access access, bool *prot_fault,
							bool *bus_fault);
bool c64_sparse_materialize_range(c64_process *p, uint64_t addr, size_t size, c64_access access);
#endif
