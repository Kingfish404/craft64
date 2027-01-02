#define _GNU_SOURCE
#include "os/linux/vma.h"
#include "os/format/elf/elf.h"
#include "core/vm/vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static char *dup_str(const char *s) {
	if (!s)
		return nullptr;
	size_t n = strlen(s) + 1;
	char *out = malloc(n);
	if (out)
		memcpy(out, s, n);
	return out;
}

c64_vma_backing *c64_vma_backing_create(int host_fd, bool shared, bool is_file, bool writable,
										const char *path_hint) {
	c64_vma_backing *b = calloc(1, sizeof(*b));
	if (!b)
		return nullptr;
	b->fd = -1;
	b->refs = 1;
	b->shared = shared;
	b->is_file = is_file;
	b->writable = writable;
#ifdef __linux__
	if (host_fd >= 0) {
		int dup_fd = fcntl(host_fd, F_DUPFD_CLOEXEC, C64_FD_LIMIT);
		if (dup_fd < 0)
			dup_fd = fcntl(host_fd, F_DUPFD_CLOEXEC, 3);
		if (dup_fd < 0) {
			free(b);
			return nullptr;
		}
		b->fd = dup_fd;
		struct stat st;
		if (fstat(dup_fd, &st) == 0) {
			b->dev = (uint64_t)st.st_dev;
			b->ino = (uint64_t)st.st_ino;
		}
		if (path_hint) {
			b->path = dup_str(path_hint);
		} else {
			char proc[64], target[C64_PATH_LIMIT];
			snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dup_fd);
			ssize_t n = readlink(proc, target, sizeof(target) - 1);
			if (n > 0) {
				target[n] = 0;
				b->path = dup_str(target);
			}
		}
	} else if (path_hint) {
		b->path = dup_str(path_hint);
	}
#else
	(void)host_fd;
	if (path_hint)
		b->path = dup_str(path_hint);
#endif
	return b;
}

c64_vma_backing *c64_vma_backing_retain(c64_vma_backing *b) {
	if (b)
		++b->refs;
	return b;
}

void c64_vma_backing_release(c64_vma_backing *b) {
	if (!b || --b->refs)
		return;
#ifdef __linux__
	if (b->fd >= 0)
		close(b->fd);
#endif
	free(b->path);
	free(b);
}

static void vma_clear_fields(c64_vma *v) {
	c64_vma_backing_release(v->backing);
	free(v->anon_name);
	v->backing = nullptr;
	v->anon_name = nullptr;
}

static bool vma_ensure_room(c64_process *p, size_t extra) {
	if (p->vma_capacity - p->vma_count >= extra)
		return true;
	size_t next = p->vma_capacity ? p->vma_capacity * 2 : 32;
	while (next - p->vma_count < extra)
		next *= 2;
	c64_vma *grown = realloc(p->vmas, next * sizeof(*grown));
	if (!grown)
		return false;
	p->vmas = grown;
	p->vma_capacity = next;
	return true;
}

uint64_t c64_vma_alloc_id(c64_process *p) {
	if (!p->vma_next_id)
		p->vma_next_id = 1;
	return ++p->vma_next_id;
}

static inline void vma_seq_begin(c64_process *p) {
	__atomic_fetch_add(&p->vma_epoch, 1u, __ATOMIC_RELEASE);
}

static inline void vma_seq_end(c64_process *p) {
	__atomic_fetch_add(&p->vma_epoch, 1u, __ATOMIC_RELEASE);
}

void c64_vma_destroy_all(c64_process *p) {
	if (!p)
		return;
	vma_seq_begin(p);
	for (size_t i = 0; i < p->vma_count; ++i)
		vma_clear_fields(&p->vmas[i]);
	free(p->vmas);
	p->vmas = nullptr;
	p->vma_count = p->vma_capacity = 0;
	p->vma_total_bytes = 0;
	vma_seq_end(p);
}

size_t c64_vma_find(const c64_process *p, uint64_t addr) {
	size_t lo = 0, hi = p->vma_count;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (p->vmas[mid].end <= addr)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

const c64_vma *c64_vma_at(const c64_process *p, uint64_t addr) {
	size_t i = c64_vma_find(p, addr);
	if (i < p->vma_count && p->vmas[i].start <= addr && addr < p->vmas[i].end)
		return &p->vmas[i];
	return nullptr;
}

uint64_t c64_vma_overlap_bytes(const c64_process *p, uint64_t start, uint64_t end) {
	uint64_t total = 0;
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		uint64_t lo = p->vmas[i].start > start ? p->vmas[i].start : start;
		uint64_t hi = p->vmas[i].end < end ? p->vmas[i].end : end;
		if (hi > lo)
			total += hi - lo;
	}
	return total;
}

bool c64_vma_range_covered(const c64_process *p, uint64_t start, uint64_t end) {
	uint64_t cur = start;
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && cur < end; ++i) {
		if (p->vmas[i].start > cur)
			return false;
		if (p->vmas[i].end > cur)
			cur = p->vmas[i].end;
	}
	return cur >= end;
}

bool c64_vma_range_sealed(const c64_process *p, uint64_t start, uint64_t end) {
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		if (p->vmas[i].sealed)
			return true;
	}
	return false;
}

bool c64_vma_range_has_file_or_shared(const c64_process *p, uint64_t start, uint64_t end) {
	for (size_t i = c64_vma_find(p, start); i < p->vma_count && p->vmas[i].start < end; ++i) {
		const c64_vma_backing *b = p->vmas[i].backing;
		if (b && (b->is_file || b->shared))
			return true;
	}
	return false;
}

static bool vma_can_merge(const c64_vma *a, const c64_vma *b) {
	if (a->end != b->start || a->mapping_id != b->mapping_id || a->perm != b->perm ||
		a->max_perm != b->max_perm || a->fork_flags != b->fork_flags || a->sealed != b->sealed ||
		a->backing != b->backing)
		return false;
	if (a->backing && b->file_offset != a->file_offset + (a->end - a->start))
		return false;
	if (!a->anon_name != !b->anon_name)
		return false;
	if (a->anon_name && strcmp(a->anon_name, b->anon_name) != 0)
		return false;
	return true;
}

static void vma_coalesce_around(c64_process *p, size_t idx) {
	if (idx > 0 && idx < p->vma_count && vma_can_merge(&p->vmas[idx - 1], &p->vmas[idx])) {
		p->vmas[idx - 1].end = p->vmas[idx].end;
		vma_clear_fields(&p->vmas[idx]);
		memmove(p->vmas + idx, p->vmas + idx + 1, (p->vma_count - idx - 1) * sizeof(*p->vmas));
		--p->vma_count;
		--idx;
	}
	if (idx + 1 < p->vma_count && vma_can_merge(&p->vmas[idx], &p->vmas[idx + 1])) {
		p->vmas[idx].end = p->vmas[idx + 1].end;
		vma_clear_fields(&p->vmas[idx + 1]);
		memmove(p->vmas + idx + 1, p->vmas + idx + 2,
				(p->vma_count - idx - 2) * sizeof(*p->vmas));
		--p->vma_count;
	}
}

static bool vma_split_at(c64_process *p, uint64_t addr) {
	size_t i = c64_vma_find(p, addr);
	if (i >= p->vma_count || p->vmas[i].start >= addr || p->vmas[i].end <= addr)
		return true;
	if (!vma_ensure_room(p, 1))
		return false;
	c64_vma right = p->vmas[i];
	right.start = addr;
	if (right.backing) {
		right.file_offset += addr - p->vmas[i].start;
		c64_vma_backing_retain(right.backing);
	}
	if (right.anon_name) {
		right.anon_name = dup_str(right.anon_name);
		if (!right.anon_name) {
			c64_vma_backing_release(right.backing);
			return false;
		}
	}
	p->vmas[i].end = addr;
	memmove(p->vmas + i + 2, p->vmas + i + 1, (p->vma_count - i - 1) * sizeof(*p->vmas));
	p->vmas[i + 1] = right;
	++p->vma_count;
	return true;
}

static bool vma_remove_unlocked(c64_process *p, uint64_t start, uint64_t end) {
	if (start >= end || !p->vma_count)
		return true;
	if (!vma_split_at(p, start) || !vma_split_at(p, end))
		return false;
	size_t i = c64_vma_find(p, start);
	size_t j = i;
	while (j < p->vma_count && p->vmas[j].end <= end) {
		p->vma_total_bytes -= p->vmas[j].end - p->vmas[j].start;
		vma_clear_fields(&p->vmas[j]);
		++j;
	}
	if (j > i) {
		memmove(p->vmas + i, p->vmas + j, (p->vma_count - j) * sizeof(*p->vmas));
		p->vma_count -= (j - i);
	}
	return true;
}

bool c64_vma_remove(c64_process *p, uint64_t start, uint64_t end) {
	if (start >= end || !p->vma_count)
		return true;
	vma_seq_begin(p);
	bool ok = vma_remove_unlocked(p, start, end);
	vma_seq_end(p);
	return ok;
}

bool c64_vma_insert(c64_process *p, uint64_t start, uint64_t end, uint8_t perm, uint8_t max_perm,
					uint8_t fork_flags, uint64_t mapping_id, c64_vma_backing *backing,
					uint64_t file_offset, const char *anon_name, bool sealed) {
	if (start >= end)
		return true;
	char *name_copy = anon_name ? dup_str(anon_name) : nullptr;
	if (anon_name && !name_copy)
		return false;
	vma_seq_begin(p);
	if (!vma_ensure_room(p, 3) || !vma_remove_unlocked(p, start, end)) {
		vma_seq_end(p);
		free(name_copy);
		return false;
	}
	size_t i = c64_vma_find(p, start);
	memmove(p->vmas + i + 1, p->vmas + i, (p->vma_count - i) * sizeof(*p->vmas));
	p->vmas[i] = (c64_vma){
		.start = start,
		.end = end,
		.mapping_id = mapping_id ? mapping_id : c64_vma_alloc_id(p),
		.file_offset = file_offset,
		.backing = c64_vma_backing_retain(backing),
		.anon_name = name_copy,
		.perm = perm,
		.max_perm = max_perm,
		.fork_flags = fork_flags,
		.sealed = sealed,
	};
	++p->vma_count;
	p->vma_total_bytes += end - start;
	vma_coalesce_around(p, i);
	vma_seq_end(p);
	return true;
}

bool c64_vma_set_perm(c64_process *p, uint64_t start, uint64_t end, uint8_t perm) {
	if (start >= end || !p->vma_count)
		return true;
	vma_seq_begin(p);
	if (!vma_split_at(p, start) || !vma_split_at(p, end)) {
		vma_seq_end(p);
		return false;
	}
	size_t first = c64_vma_find(p, start);
	for (size_t i = first; i < p->vma_count && p->vmas[i].start < end; ++i)
		p->vmas[i].perm = perm;
	if (first < p->vma_count)
		vma_coalesce_around(p, first);
	vma_seq_end(p);
	return true;
}

bool c64_vma_set_fork_flags(c64_process *p, uint64_t start, uint64_t end, uint8_t set_mask,
							uint8_t clear_mask) {
	if (start >= end || !p->vma_count)
		return true;
	vma_seq_begin(p);
	if (!vma_split_at(p, start) || !vma_split_at(p, end)) {
		vma_seq_end(p);
		return false;
	}
	size_t first = c64_vma_find(p, start);
	for (size_t i = first; i < p->vma_count && p->vmas[i].start < end; ++i)
		p->vmas[i].fork_flags = (uint8_t)((p->vmas[i].fork_flags & ~clear_mask) | set_mask);
	if (first < p->vma_count)
		vma_coalesce_around(p, first);
	vma_seq_end(p);
	return true;
}

bool c64_vma_set_name(c64_process *p, uint64_t start, uint64_t end, const char *name) {
	if (start >= end || !p->vma_count)
		return true;
	vma_seq_begin(p);
	if (!vma_split_at(p, start) || !vma_split_at(p, end)) {
		vma_seq_end(p);
		return false;
	}
	size_t first = c64_vma_find(p, start);
	for (size_t i = first; i < p->vma_count && p->vmas[i].start < end; ++i) {
		if (p->vmas[i].backing && p->vmas[i].backing->is_file)
			continue;
		char *copy = name ? dup_str(name) : nullptr;
		if (name && !copy) {
			vma_seq_end(p);
			return false;
		}
		free(p->vmas[i].anon_name);
		p->vmas[i].anon_name = copy;
	}
	if (first < p->vma_count)
		vma_coalesce_around(p, first);
	vma_seq_end(p);
	return true;
}

int64_t c64_mseal(c64_process *p, const uint64_t a[6]) {
	if (a[2] != 0 || (a[0] & (C64_PAGE_SIZE - 1)))
		return -C64_EINVAL;
	if (!a[1])
		return 0;
	if (a[1] > UINT64_MAX - (C64_PAGE_SIZE - 1))
		return -C64_ENOMEM;
	uint64_t len = (a[1] + C64_PAGE_SIZE - 1) & ~UINT64_C(4095);
	if (a[0] >= p->vm->limit || len > p->vm->limit - a[0])
		return -C64_ENOMEM;
	uint64_t end = a[0] + len;
	if (!c64_vma_range_covered(p, a[0], end))
		return -C64_ENOMEM;
	vma_seq_begin(p);
	if (!vma_split_at(p, a[0]) || !vma_split_at(p, end)) {
		vma_seq_end(p);
		return -C64_ENOMEM;
	}
	for (size_t i = c64_vma_find(p, a[0]); i < p->vma_count && p->vmas[i].start < end; ++i)
		p->vmas[i].sealed = true;
	vma_seq_end(p);
	return 0;
}

void c64_vma_apply_fork(c64_process *p) {
	vma_seq_begin(p);
	size_t dst = 0;
	uint64_t total = 0;
	for (size_t i = 0; i < p->vma_count; ++i) {
		if (p->vmas[i].fork_flags & C64_FORK_DONTFORK) {
			vma_clear_fields(&p->vmas[i]);
			continue;
		}
		total += p->vmas[i].end - p->vmas[i].start;
		if (dst != i)
			p->vmas[dst] = p->vmas[i];
		++dst;
	}
	p->vma_count = dst;
	p->vma_total_bytes = total;
	vma_seq_end(p);
}

void c64_vma_seed_from_vm(c64_process *p) {
	c64_vma_destroy_all(p);
	if (!p || !p->vm)
		return;
	c64_vm *vm = p->vm;
	c64_vm_rdlock(vm);
	size_t i = 0;
	while (i < vm->count) {
		const c64_page *first = vm->pages[i];
		bool shared = c64_page_shared(first);
		size_t j = i + 1;
		while (j < vm->count && vm->pages[j]->number == first->number + (j - i) &&
				vm->pages[j]->permissions == first->permissions &&
				c64_page_shared(vm->pages[j]) == shared &&
				vm->pages[j]->anon_id == first->anon_id)
			++j;
		uint64_t start = first->number * C64_PAGE_SIZE;
		uint64_t end = (first->number + (j - i)) * C64_PAGE_SIZE;
		const char *name = nullptr;
		uint8_t fork_flags = 0;
		if (end == C64_STACK_TOP) {
			name = "[stack]";
			fork_flags = C64_VMA_GROWSDOWN;
		} else if (start == C64_VDSO_BASE && end == C64_VDSO_BASE + C64_PAGE_SIZE)
			name = "[vdso]";
		(void)c64_vma_insert(p, start, end, (uint8_t)first->permissions, 7, fork_flags,
							first->anon_id ? first->anon_id : c64_vma_alloc_id(p), nullptr, 0,
							name, false);
		i = j;
	}
	c64_vm_rdunlock(vm);
}
