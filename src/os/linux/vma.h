#ifndef C64_LINUX_VMA_H
#define C64_LINUX_VMA_H

#include "os/linux/personality.h"

typedef struct c64_vma_backing {
	int fd;
	uint64_t dev, ino;
	uint32_t refs;
	bool shared;
	bool is_file;
	bool writable;
	char *path;
} c64_vma_backing;

typedef struct c64_vma {
	uint64_t start, end;
	uint64_t mapping_id;
	uint64_t file_offset;
	c64_vma_backing *backing;
	char *anon_name;
	uint8_t perm;
	uint8_t max_perm;
	uint8_t fork_flags;
	bool sealed;
} c64_vma;

c64_vma_backing *c64_vma_backing_create(int host_fd, bool shared, bool is_file, bool writable,
										const char *path_hint);
c64_vma_backing *c64_vma_backing_retain(c64_vma_backing *b);
void c64_vma_backing_release(c64_vma_backing *b);

void c64_vma_destroy_all(c64_process *p);
void c64_vma_seed_from_vm(c64_process *p);
size_t c64_vma_find(const c64_process *p, uint64_t addr);
const c64_vma *c64_vma_at(const c64_process *p, uint64_t addr);
uint64_t c64_vma_overlap_bytes(const c64_process *p, uint64_t start, uint64_t end);
bool c64_vma_range_covered(const c64_process *p, uint64_t start, uint64_t end);
bool c64_vma_range_sealed(const c64_process *p, uint64_t start, uint64_t end);
bool c64_vma_range_has_file_or_shared(const c64_process *p, uint64_t start, uint64_t end);
uint64_t c64_vma_alloc_id(c64_process *p);

bool c64_vma_insert(c64_process *p, uint64_t start, uint64_t end, uint8_t perm, uint8_t max_perm,
					uint8_t fork_flags, uint64_t mapping_id, c64_vma_backing *backing,
					uint64_t file_offset, const char *anon_name, bool sealed);
bool c64_vma_remove(c64_process *p, uint64_t start, uint64_t end);
bool c64_vma_set_perm(c64_process *p, uint64_t start, uint64_t end, uint8_t perm);
bool c64_vma_set_fork_flags(c64_process *p, uint64_t start, uint64_t end, uint8_t set_mask,
							uint8_t clear_mask);
bool c64_vma_set_name(c64_process *p, uint64_t start, uint64_t end, const char *name);
int64_t c64_mseal(c64_process *p, const uint64_t a[6]);
void c64_vma_apply_fork(c64_process *p);
int64_t c64_vma_madvise_remove(c64_process *p, uint64_t start, uint64_t end);
int64_t c64_vma_madvise_reload_private_file(c64_process *p, uint64_t start, uint64_t end);
int64_t c64_vma_mremap_special(c64_process *p, const uint64_t a[6], uint64_t old_size,
								uint64_t new_size, bool *handled);

#endif
