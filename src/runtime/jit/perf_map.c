#define _GNU_SOURCE
#include "runtime/jit/arena.h"
#if C64_NATIVE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if C64_NATIVE
static int perf_map_open(void) {
	char path[64];
	snprintf(path, sizeof(path), "/tmp/perf-%jd.map", (intmax_t)getpid());
	int fd = open(path, O_CREAT | O_APPEND | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
	if (fd >= 0) {
		struct stat st;
		if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
			st.st_uid == geteuid() && (st.st_mode & 0777) == 0600)
			return fd;
		close(fd);
	}
	return -1;
}

static bool perf_write(int fd, const uint8_t *bytes, size_t size) {
	while (size) {
		ssize_t n = write(fd, bytes, size);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		bytes += (size_t)n;
		size -= (size_t)n;
	}
	return true;
}
#endif

void c64_profile_block(c64_jit *j, const c64_jit_block *block) {
#if C64_NATIVE
	if (j->perf_fd < 0)
		j->perf_fd = perf_map_open();
	if (j->perf_fd < 0)
		return;
	const c64_executable *rx = &block->rx;
	uintptr_t start = (uintptr_t)rx->base;
	char line[128];
	int n = snprintf(line, sizeof(line), "%" PRIxPTR " %zx craft64_%" PRIx64 "\n",
					start, (size_t)rx->size, block->key.pc.value);
	if (n <= 0 || (size_t)n >= sizeof(line) || !perf_write(j->perf_fd, (const uint8_t *)line, (size_t)n))
		return;
	if (rx->cold_base && rx->cold_size) {
		int cn = snprintf(line, sizeof(line), "%" PRIxPTR " %zx craft64_cold_%" PRIx64 "\n",
						(uintptr_t)rx->cold_base, (size_t)rx->cold_size, block->key.pc.value);
		if (cn > 0 && (size_t)cn < sizeof(line))
			(void)perf_write(j->perf_fd, (const uint8_t *)line, (size_t)cn);
	}
	if (rx->slab && !rx->slab->profiled) {
		++rx->slab->references;
		rx->slab->profiled = true;
		rx->slab->profile_next = j->profiled_slabs;
		j->profiled_slabs = rx->slab;
	}
	if (j->perf_dump) {
		char path[96];
		snprintf(path, sizeof(path), "/tmp/perf-%jd-%" PRIxPTR ".bin", (intmax_t)getpid(), start);
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd >= 0) {
			if (!perf_write(fd, rx->base, rx->size))
				unlink(path);
			close(fd);
		}
		if (rx->cold_base && rx->cold_size) {
			snprintf(path, sizeof(path), "/tmp/perf-%jd-%" PRIxPTR ".bin", (intmax_t)getpid(),
					(uintptr_t)rx->cold_base);
			int cfd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
			if (cfd >= 0) {
				if (!perf_write(cfd, rx->cold_base, rx->cold_size))
					unlink(path);
				close(cfd);
			}
		}
	}
#else
	(void)j;
	(void)block;
#endif
}

void c64_profile_close(c64_jit *j) {
#if C64_NATIVE
	if (j->perf_map && j->perf_fd >= 0)
		close(j->perf_fd);
	while (j->profiled_slabs) {
		c64_rx_slab *slab = j->profiled_slabs;
		j->profiled_slabs = slab->profile_next;
		c64_slab_release(slab);
	}
#else
	(void)j;
#endif
}
