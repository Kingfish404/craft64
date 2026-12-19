#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/desktop_memory.h"
#ifdef __linux__
#include <errno.h>
#include <string.h>
#include <unistd.h>

typedef struct {
	uint64_t guest_va;
	uint8_t data[C64_PAGE_SIZE];
} c64_vfork_page_rec;

static bool write_all(int fd, const void *buf, size_t len) {
	const uint8_t *p = buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (!n)
			return false;
		done += (size_t)n;
	}
	return true;
}

static ssize_t read_full(int fd, void *buf, size_t len) {
	uint8_t *p = buf;
	size_t done = 0;
	while (done < len) {
		ssize_t n = read(fd, p + done, len - done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (!n)
			return (ssize_t)done;
		done += (size_t)n;
	}
	return (ssize_t)done;
}

void c64_vfork_flush_exit(c64_process *p) {
	if (!p || !p->vfork_share_vm || p->vfork_pipe_fd < 0)
		return;
	int fd = p->vfork_pipe_fd;
	p->vfork_pipe_fd = -1;
	p->vfork_share_vm = false;
	c64_vm *vm = p->vm;
	if (vm) {
		c64_vm_rdlock(vm);
		for (size_t i = 0; i < vm->count; ++i) {
			c64_page *pg = vm->pages[i];
			if (!(pg->permissions & C64_PERM_WRITE) || c64_page_shared(pg))
				continue;
			/* In-aperture anonymous pages share the parent's Direct-VA memfd directly. */
			if (vm->direct.alias && c64_vm_in_aperture(vm, pg->number) && !pg->shared_host)
				continue;
			if (c64_page_version(vm, pg) <= p->vfork_base_mut)
				continue;
			c64_vfork_page_rec rec;
			rec.guest_va = pg->number * C64_PAGE_SIZE;
			memcpy(rec.data, c64_page_data(vm, pg), C64_PAGE_SIZE);
			if (!write_all(fd, &rec, sizeof(rec)))
				break;
		}
		c64_vm_rdunlock(vm);
	}
	close(fd);
}

void c64_vfork_wait_parent(c64_process *p, int read_fd, bool share_vm) {
	if (read_fd < 0)
		return;
	if (!share_vm) {
		char done;
		while (read(read_fd, &done, 1) < 0 && errno == EINTR) {
		}
		close(read_fd);
		return;
	}
	c64_vfork_page_rec rec;
	for (;;) {
		ssize_t n = read_full(read_fd, &rec, sizeof(rec));
		if (n != (ssize_t)sizeof(rec))
			break;
		if (c64_vm_write(p->vm, rec.guest_va, rec.data, C64_PAGE_SIZE, nullptr) != C64_OK &&
			__atomic_load_n(&p->sparse_count, __ATOMIC_ACQUIRE) &&
			c64_sparse_materialize_range(p, rec.guest_va, C64_PAGE_SIZE, C64_ACCESS_WRITE))
			(void)c64_vm_write(p->vm, rec.guest_va, rec.data, C64_PAGE_SIZE, nullptr);
	}
	close(read_fd);
}
#endif
