#define _GNU_SOURCE
#include "os/linux/desktop.h"
#include "runtime/executor/executor.h"
#include "core/base/endian.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

c64_fd_slot *c64_fd_slots(c64_process *p) {
#ifdef __linux__
	if (p->desktop && c64_current_thread && c64_current_thread->process == p && c64_current_thread->files)
		return c64_current_thread->files->slots;
#endif
	return p->fd_table ? p->fd_table->slots : nullptr;
}

c64_file *c64_fd_get(c64_process *p, uint64_t guest) {
	c64_fd_slot *slots = c64_fd_slots(p);
	return slots && guest < C64_FD_LIMIT ? slots[guest].file : nullptr;
}

unsigned c64_fd_limit(const c64_process *p) {
	if (__atomic_load_n(&p->rlimit_nofile_set, __ATOMIC_ACQUIRE)) {
		uint64_t cur = __atomic_load_n(&p->rlimit_nofile_cur, __ATOMIC_ACQUIRE);
		return cur < C64_FD_LIMIT ? (unsigned)cur : C64_FD_LIMIT;
	}
	return C64_FD_LIMIT;
}

int c64_fd_reserve(c64_process *p, unsigned minimum) {
	c64_fd_slot *slots = c64_fd_slots(p);
	if (!slots)
		return -C64_ENOMEM;
	unsigned limit = c64_fd_limit(p);
	for (unsigned i = minimum; i < limit; ++i) {
		if (!slots[i].file && !slots[i].reserved) {
			slots[i].reserved = true;
			return (int)i;
		}
	}
	return -C64_EMFILE;
}

void c64_fd_commit(c64_process *p, unsigned slot, c64_file *file, bool cloexec) {
	c64_fd_slot *slots = c64_fd_slots(p);
	__atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
	slots[slot].cloexec = cloexec;
	slots[slot].reserved = false;
	__atomic_store_n(&slots[slot].file, file, __ATOMIC_RELEASE);
}

void c64_fd_cancel(c64_process *p, unsigned slot) {
	c64_fd_slots(p)[slot].reserved = false;
}

int c64_fd_install(c64_process *p, c64_file *file, unsigned minimum, bool cloexec) {
	int slot = c64_fd_reserve(p, minimum);
	if (slot < 0)
		return slot;
	c64_fd_commit(p, (unsigned)slot, file, cloexec);
	return slot;
}

int64_t c64_fd_close(c64_process *p, uint64_t guest) {
	c64_file *f = c64_fd_get(p, guest);
	if (!f)
		return -C64_EBADF;
	c64_fd_slot *slots = c64_fd_slots(p);
	slots[guest].cloexec = false;
	__atomic_store_n(&slots[guest].file, nullptr, __ATOMIC_RELEASE);
	c64_file_release(p, f);
	return 0;
}

void c64_files_drain_retired(c64_process *p) {
	c64_file *head = __atomic_exchange_n(&p->retired_files, nullptr, __ATOMIC_ACQ_REL);
	__atomic_store_n(&p->retired_file_count, 0u, __ATOMIC_RELAXED);
	while (head) {
		c64_file *next = head->retire_next;
		free(head);
		head = next;
	}
}

void c64_file_release(c64_process *p, c64_file *f) {
	if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL))
		return;
	if (p->desktop && !p->destroying_fds) {
		for (int i = 0; i < 3; ++i) {
			if (f == p->initial_stdio[i]) {
				p->initial_stdio[i] = nullptr;
				int dn = open("/dev/null", i == 0 ? (O_RDONLY | O_CLOEXEC) : (O_WRONLY | O_CLOEXEC));
				if (dn >= 0) {
					(void)dup2(dn, i);
					close(dn);
				}
			}
		}
	}
	if (f->directory)
		closedir(f->directory);
	if (f->host >= 0) {
		close(f->host);
		__atomic_store_n(&f->host, -1, __ATOMIC_RELEASE);
	}
	if (f->pipe && !--f->pipe->ends)
		free(f->pipe);
	if (f != &p->stdio[0] && f != &p->stdio[1] && f != &p->stdio[2]) {
		if (p->desktop && !p->destroying_fds &&
			__atomic_load_n(&p->live_threads, __ATOMIC_ACQUIRE) > 1) {
			c64_file *head = __atomic_load_n(&p->retired_files, __ATOMIC_RELAXED);
			do {
				f->retire_next = head;
			} while (!__atomic_compare_exchange_n(&p->retired_files, &head, f, true,
												__ATOMIC_RELEASE, __ATOMIC_RELAXED));
			__atomic_fetch_add(&p->retired_file_count, 1u, __ATOMIC_RELAXED);
			return;
		}
		free(f);
	}
}

void c64_fds_destroy(c64_process *p) {
	p->destroying_fds = true;
	c64_fd_slot *slots = c64_fd_slots(p);
	if (slots) {
		for (unsigned i = 0; i < C64_FD_LIMIT; ++i)
			if (slots[i].file)
				(void)c64_fd_close(p, i);
	}
	c64_files_drain_retired(p);
	if (p->scratch)
		for (unsigned i = 0; i < C64_SCRATCH_LIMIT; ++i)
			if (p->scratch[i].name[0])
				close(p->scratch[i].host);
	free(p->scratch);
}

int64_t c64_openat(c64_process *p, const uint64_t a[6], bool access_only) {
	if (p->root < 0 && !(p->extensions && p->extensions->mount_count))
		return -C64_ENOENT;
	if (access_only && a[2] > 7)
		return -C64_EINVAL;
	if (!access_only && (a[2] > UINT_MAX || (a[2] & C64_STAT_LINK)))
		return -C64_EACCES;
	char path[C64_PATH_LIMIT];
	int err = c64_guest_path(p->vm, a[1], path);
	if (err)
		return -err;
	unsigned flags = access_only ? 0 : (unsigned)a[2];
	bool writable = false;
	if (*path != '/' && (uint32_t)a[0] != (uint32_t)C64_AT_FDCWD && !c64_fd_get(p, a[0]))
		return -C64_EBADF;
	c64_file *f = nullptr;
	if (!access_only) {
		f = calloc(1, sizeof(*f));
		if (!f)
			return -C64_ENOMEM;
	}
	int slot = -1;
	if (f) {
		f->host = -1;
		slot = c64_fd_install(p, f, 0, (flags & C64_O_CLOEXEC) != 0);
		if (slot < 0) {
			free(f);
			return slot;
		}
	}
	int host = c64_path_open(p, a[0], path, flags, f, &writable);
	if (host < 0) {
		int error = c64_guest_errno(errno);
		if (f)
			(void)c64_fd_close(p, (unsigned)slot);
		return -error;
	}
	if (access_only) {
		struct stat st;
		int64_t result = 0;
		if ((a[2] & 2) && !writable)
			result = -C64_EACCES;
		if ((a[2] & 1) && (fstat(host, &st) < 0 || !(st.st_mode & 0111)))
			result = -C64_EACCES;
		close(host);
		return result;
	}
	__atomic_store_n(&f->host, host, __ATOMIC_RELEASE);
	f->flags = (flags & (3u | 0x400u | C64_O_NONBLOCK | C64_O_DIRECTORY | C64_O_NOFOLLOW)) |
				C64_O_LARGEFILE;
	return slot;
}

static size_t pipe_copy(c64_pipe *pipe, uint8_t *buf, size_t size, bool write_end) {
	size_t pos = write_end ? (pipe->head + pipe->size) % C64_PIPE_SIZE : pipe->head;
	size_t first = C64_PIPE_SIZE - pos;
	if (first > size)
		first = size;
	if (write_end) {
		memcpy(pipe->data + pos, buf, first);
		memcpy(pipe->data, buf + first, size - first);
		pipe->size += size;
	} else {
		memcpy(buf, pipe->data + pos, first);
		memcpy(buf + first, pipe->data, size - first);
	}
	return size;
}

int64_t c64_fd_read(c64_process *p, const uint64_t a[6], bool positioned) {
	c64_file *f = c64_fd_get(p, a[0]);
	if (!f || (f->flags & 3) == 1)
		return -C64_EBADF;
	if (positioned && f->kind != C64_REGULAR)
		return -C64_ESPIPE;
	uint64_t off = positioned ? a[3] : f->offset;
	if (a[2] > C64_IO_LIMIT || off > INT64_MAX)
		return -C64_EINVAL;
	if (!a[2] || f->kind == C64_INPUT)
		return 0;
	size_t size = (size_t)a[2];
	if (f->pipe) {
		if (!f->pipe->size)
			return f->pipe->ends == 1 ? 0 : -C64_EAGAIN;
		if (size > f->pipe->size)
			size = f->pipe->size;
	}
	uint8_t *buf = malloc(size);
	if (!buf)
		return -C64_ENOMEM;
	ssize_t n;
	if (f->pipe)
		n = (ssize_t)pipe_copy(f->pipe, buf, size, false);
	else {
		do
			n = pread(f->host, buf, size, (off_t)off);
		while (n < 0 && errno == EINTR);
	}
	int64_t result = n;
	if (n < 0)
		result = -c64_guest_errno(errno);
	else if (c64_copyout(p, a[1], buf, (size_t)n))
		result = -C64_EFAULT;
	else if (f->pipe) {
		f->pipe->size -= (size_t)n;
		f->pipe->head = (f->pipe->head + (size_t)n) % C64_PIPE_SIZE;
	} else if (!positioned)
		f->offset += (uint64_t)n;
	free(buf);
	return result;
}

int64_t c64_fd_readv(c64_process *p, const uint64_t a[6]) {
	c64_file *f = c64_fd_get(p, a[0]);
	if (!f || (f->flags & 3) == 1)
		return -C64_EBADF;
	if (a[2] > 1024)
		return -C64_EINVAL;
	uint8_t iov[1024 * 16];
	size_t count = (size_t)a[2];
	if (count && c64_exec_read(p->vm, a[1], iov, count * 16, nullptr) != C64_OK)
		return -C64_EFAULT;
	size_t size = 0;
	for (size_t i = 0; i < count; ++i) {
		uint64_t n = c64_load_le64(iov + 16 * i + 8);
		if (n > C64_IO_LIMIT - size)
			return -C64_EINVAL;
		size += (size_t)n;
	}
	if (!size || f->kind == C64_INPUT)
		return 0;
	if (f->offset > INT64_MAX)
		return -C64_EINVAL;
	if (f->pipe) {
		if (!f->pipe->size)
			return f->pipe->ends == 1 ? 0 : -C64_EAGAIN;
		if (size > f->pipe->size)
			size = f->pipe->size;
	}
	uint8_t *buf = malloc(size);
	if (!buf)
		return -C64_ENOMEM;
	ssize_t n;
	if (f->pipe)
		n = (ssize_t)pipe_copy(f->pipe, buf, size, false);
	else {
		do
			n = pread(f->host, buf, size, (off_t)f->offset);
		while (n < 0 && errno == EINTR);
	}
	int64_t result = n;
	if (n < 0) {
		result = -c64_guest_errno(errno);
	} else {
		size_t pos = 0, rem = (size_t)n;
		for (size_t i = 0; i < count && rem; ++i) {
			size_t len = (size_t)c64_load_le64(iov + 16 * i + 8);
			if (len > rem)
				len = rem;
			if (len && c64_copyout(p, c64_load_le64(iov + 16 * i), buf + pos, len)) {
				result = -C64_EFAULT;
				break;
			}
			pos += len;
			rem -= len;
		}
		if (result >= 0) {
			if (f->pipe) {
				f->pipe->size -= (size_t)n;
				f->pipe->head = (f->pipe->head + (size_t)n) % C64_PIPE_SIZE;
			} else {
				f->offset += (uint64_t)n;
			}
		}
	}
	free(buf);
	return result;
}

static int64_t append(c64_process *p, unsigned fd, c64_byte_span bytes) {
	if (!bytes.size)
		return 0;
	if (p->services.output) {
		size_t n = p->services.output(p->services.opaque, fd, bytes);
		return n && n <= bytes.size ? (int64_t)n : -C64_EIO;
	}
	c64_buffer *stream = &p->streams[fd - 1];
	if (bytes.size > C64_CAPTURE_LIMIT - stream->size)
		return -C64_EFBIG;
	size_t total = stream->size + bytes.size;
	if (total > stream->capacity) {
		size_t cap = stream->capacity <= C64_CAPTURE_LIMIT / 2 ? stream->capacity * 2 : C64_CAPTURE_LIMIT;
		if (cap < total)
			cap = total;
		uint8_t *buf = realloc(stream->data, cap);
		if (!buf)
			return -C64_ENOMEM;
		stream->data = buf;
		stream->capacity = cap;
	}
	memcpy(stream->data + stream->size, bytes.data, bytes.size);
	stream->size = total;
	return (int64_t)bytes.size;
}

static int64_t write_bytes(c64_process *p, c64_file *f, uint8_t *buf, size_t size,
							bool positioned, uint64_t offset) {
	if (f->kind == C64_OUTPUT || f->kind == C64_ERROR)
		return append(p, f->kind == C64_OUTPUT ? 1u : 2u, (c64_byte_span){buf, size});
	if (f->pipe) {
		if (f->pipe->ends == 1)
			return -C64_EPIPE;
		size_t space = C64_PIPE_SIZE - f->pipe->size;
		if (!space || (size <= C64_PIPE_SIZE && size > space))
			return -C64_EAGAIN;
		return (int64_t)pipe_copy(f->pipe, buf, size < space ? size : space, true);
	}
	if (f->flags & 0x400) {
		struct stat st;
		if (fstat(f->host, &st) < 0)
			return -c64_guest_errno(errno);
		offset = (uint64_t)st.st_size;
	}
	if (offset > C64_IO_LIMIT || size > C64_IO_LIMIT - offset)
		return -C64_EFBIG;
	ssize_t n = pwrite(f->host, buf, size, (off_t)offset);
	if (n < 0)
		return -c64_guest_errno(errno);
	if (!positioned)
		f->offset = offset + (uint64_t)n;
	return n;
}

static int64_t write_call(c64_process *p, const uint64_t a[6], bool vector, bool positioned) {
	c64_file *f = c64_fd_get(p, a[0]);
	if (!f || !(f->flags & 3))
		return -C64_EBADF;
	if (positioned && f->kind != C64_REGULAR)
		return -C64_ESPIPE;
	if (positioned && a[3] > INT64_MAX)
		return -C64_EINVAL;
	uint8_t iov[1024 * 16];
	size_t count = 1;
	if (vector) {
		if (a[2] > 1024)
			return -C64_EINVAL;
		count = (size_t)a[2];
		if (c64_exec_read(p->vm, a[1], iov, count * 16, nullptr) != C64_OK)
			return -C64_EFAULT;
	} else {
		c64_store_le64(iov, a[1]);
		c64_store_le64(iov + 8, a[2]);
	}
	size_t size = 0;
	for (size_t i = 0; i < count; ++i) {
		uint64_t n = c64_load_le64(iov + 16 * i + 8);
		if (n > C64_IO_LIMIT - size)
			return -C64_EINVAL;
		size += (size_t)n;
	}
	if (!size)
		return 0;
	uint8_t *buf = malloc(size);
	if (!buf)
		return -C64_ENOMEM;
	size_t pos = 0;
	int64_t result = -C64_EFAULT;
	for (size_t i = 0; i < count; ++i) {
		size_t n = (size_t)c64_load_le64(iov + 16 * i + 8);
		if (c64_exec_read(p->vm, c64_load_le64(iov + 16 * i), buf + pos, n, nullptr) != C64_OK)
			goto done;
		pos += n;
	}
	result = write_bytes(p, f, buf, size, positioned, positioned ? a[3] : f->offset);
done:
	free(buf);
	return result;
}

int64_t c64_fd_write(c64_process *p, const uint64_t a[6], bool vector) {
	return write_call(p, a, vector, false);
}

int64_t c64_pwrite64(c64_process *p, const uint64_t a[6]) {
	return write_call(p, a, false, true);
}
