#define _GNU_SOURCE
#include "os/linux/desktop/internal.h"
#include "os/linux/vma.h"
#include "os/format/elf/elf.h"
#ifdef __linux__
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static void format_vma_name(const c64_process *p, const c64_vma *v, char buf[C64_PATH_LIMIT]) {
	buf[0] = 0;
	if (v->backing && v->backing->path && v->backing->path[0]) {
		snprintf(buf, C64_PATH_LIMIT, "%s", v->backing->path);
		return;
	}
	if (v->anon_name && v->anon_name[0]) {
		if (v->anon_name[0] == '[')
			snprintf(buf, C64_PATH_LIMIT, "%s", v->anon_name);
		else
			snprintf(buf, C64_PATH_LIMIT, "[anon:%s]", v->anon_name);
		return;
	}
	if (v->start < p->brk && v->end > p->heap_floor && v->start >= p->heap_floor) {
		strcpy(buf, "[heap]");
	} else if (v->end == C64_STACK_TOP) {
		strcpy(buf, "[stack]");
	} else if (v->start == C64_VDSO_BASE && v->end == C64_VDSO_BASE + C64_PAGE_SIZE) {
		strcpy(buf, "[vdso]");
	}
}

static uint64_t count_vma_resident_kb(const c64_process *p, const c64_vma *v) {
	const c64_vm *vm = p->vm;
	uint64_t first_pg = v->start / C64_PAGE_SIZE;
	uint64_t end_pg = v->end / C64_PAGE_SIZE;
	size_t idx = c64_page_position(vm, first_pg);
	uint64_t pages = 0;
	for (; idx < vm->count && vm->pages[idx]->number < end_pg; ++idx) {
		if (!vm->pages[idx]->zero_clean)
			++pages;
	}
	return pages * (C64_PAGE_SIZE / 1024u);
}

static int guest_maps_fill_fd(c64_process *p, int fd, uint64_t *epoch_out) {
	int dup_fd = dup(fd);
	if (dup_fd < 0)
		return -errno;
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		return -ENOMEM;
	}
	c64_thread *t = c64_current_thread;
	bool entered = t && t->process == p && !c64_vm_gate_held;
	if (entered)
		c64_gate_enter_shared(p, t);
	c64_vm_rdlock(p->vm);
	uint64_t epoch = __atomic_load_n(&p->vma_epoch, __ATOMIC_ACQUIRE);
	char name[C64_PATH_LIMIT];
	for (size_t i = 0; i < p->vma_count; ++i) {
		const c64_vma *v = &p->vmas[i];
		bool shared = v->backing && v->backing->shared;
		uint64_t off = v->backing ? v->file_offset : 0;
		unsigned maj = v->backing ? major(v->backing->dev) : 0;
		unsigned min = v->backing ? minor(v->backing->dev) : 0;
		uint64_t ino = v->backing ? v->backing->ino : 0;
		format_vma_name(p, v, name);
		fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c %08" PRIx64 " %02x:%02x %" PRIu64,
				v->start, v->end, v->perm & C64_PERM_READ ? 'r' : '-',
				v->perm & C64_PERM_WRITE ? 'w' : '-', v->perm & C64_PERM_EXEC ? 'x' : '-',
				shared ? 's' : 'p', off, maj, min, ino);
		if (name[0])
			fprintf(f, "%*s%s\n", 8, "", name);
		else
			fputc('\n', f);
	}
	c64_vm_rdunlock(p->vm);
	if (entered)
		c64_gate_leave_shared(t);
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok)
		return -EIO;
	(void)lseek(fd, 0, SEEK_SET);
	if (epoch_out)
		*epoch_out = epoch;
	return 0;
}

int c64_guest_maps_fd(c64_process *p, uint64_t *epoch_out) {
	int fd = memfd_create("maps", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int rc = guest_maps_fill_fd(p, fd, epoch_out);
	if (rc < 0) {
		close(fd);
		return rc;
	}
	return fd;
}

static int guest_smaps_fill_fd(c64_process *p, bool rollup, int fd, uint64_t *epoch_out) {
	int dup_fd = dup(fd);
	if (dup_fd < 0)
		return -errno;
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		return -ENOMEM;
	}
	c64_thread *t = c64_current_thread;
	bool entered = t && t->process == p && !c64_vm_gate_held;
	if (entered)
		c64_gate_enter_shared(p, t);
	c64_vm_rdlock(p->vm);
	uint64_t epoch = __atomic_load_n(&p->vma_epoch, __ATOMIC_ACQUIRE);
	uint64_t total_rss = 0, total_anon = 0, total_shared = 0, total_priv = 0;
	uint64_t lo_addr = p->vma_count ? p->vmas[0].start : 0;
	uint64_t hi_addr = p->vma_count ? p->vmas[p->vma_count - 1].end : 0;
	char name[C64_PATH_LIMIT];
	for (size_t i = 0; i < p->vma_count; ++i) {
		const c64_vma *v = &p->vmas[i];
		bool shared = v->backing && v->backing->shared;
		uint64_t size_kb = (v->end - v->start) / 1024u;
		uint64_t rss_kb = count_vma_resident_kb(p, v);
		uint64_t anon_kb = (!v->backing || !v->backing->is_file) && !shared ? rss_kb : 0;
		uint64_t sh_kb = shared ? rss_kb : 0;
		uint64_t pr_kb = shared ? 0 : rss_kb;
		total_rss += rss_kb;
		total_anon += anon_kb;
		total_shared += sh_kb;
		total_priv += pr_kb;
		if (rollup)
			continue;
		uint64_t off = v->backing ? v->file_offset : 0;
		unsigned maj = v->backing ? major(v->backing->dev) : 0;
		unsigned min = v->backing ? minor(v->backing->dev) : 0;
		uint64_t ino = v->backing ? v->backing->ino : 0;
		format_vma_name(p, v, name);
		fprintf(f, "%08" PRIx64 "-%08" PRIx64 " %c%c%c%c %08" PRIx64 " %02x:%02x %" PRIu64,
				v->start, v->end, v->perm & C64_PERM_READ ? 'r' : '-',
				v->perm & C64_PERM_WRITE ? 'w' : '-', v->perm & C64_PERM_EXEC ? 'x' : '-',
				shared ? 's' : 'p', off, maj, min, ino);
		if (name[0])
			fprintf(f, "%*s%s\n", 8, "", name);
		else
			fputc('\n', f);
		fprintf(f,
				"Size:           %8" PRIu64 " kB\n"
				"KernelPageSize:        4 kB\n"
				"MMUPageSize:           4 kB\n"
				"Rss:            %8" PRIu64 " kB\n"
				"Pss:            %8" PRIu64 " kB\n"
				"Shared_Clean:   %8" PRIu64 " kB\n"
				"Shared_Dirty:          0 kB\n"
				"Private_Clean:         0 kB\n"
				"Private_Dirty:  %8" PRIu64 " kB\n"
				"Referenced:     %8" PRIu64 " kB\n"
				"Anonymous:      %8" PRIu64 " kB\n"
				"VmFlags:%s%s%s%s%s\n",
				size_kb, rss_kb, rss_kb, sh_kb, pr_kb, rss_kb, anon_kb,
				v->perm & C64_PERM_READ ? " rd" : "", v->perm & C64_PERM_WRITE ? " wr" : "",
				v->perm & C64_PERM_EXEC ? " ex" : "", shared ? " sh" : "",
				v->sealed ? " sl" : "");
	}
	if (rollup) {
		fprintf(f,
				"%08" PRIx64 "-%08" PRIx64 " ---p 00000000 00:00 0          [rollup]\n"
				"Rss:            %8" PRIu64 " kB\n"
				"Pss:            %8" PRIu64 " kB\n"
				"Pss_Anon:       %8" PRIu64 " kB\n"
				"Pss_File:       %8" PRIu64 " kB\n"
				"Pss_Shmem:      %8" PRIu64 " kB\n"
				"Shared_Clean:   %8" PRIu64 " kB\n"
				"Shared_Dirty:          0 kB\n"
				"Private_Clean:         0 kB\n"
				"Private_Dirty:  %8" PRIu64 " kB\n"
				"Referenced:     %8" PRIu64 " kB\n"
				"Anonymous:      %8" PRIu64 " kB\n",
				lo_addr, hi_addr, total_rss, total_rss, total_anon,
				total_rss >= total_anon + total_shared ? total_rss - total_anon - total_shared : 0,
				total_shared, total_shared, total_priv, total_rss, total_anon);
	}
	c64_vm_rdunlock(p->vm);
	if (entered)
		c64_gate_leave_shared(t);
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok)
		return -EIO;
	(void)lseek(fd, 0, SEEK_SET);
	if (epoch_out)
		*epoch_out = epoch;
	return 0;
}

int c64_guest_smaps_fd(c64_process *p, bool rollup, uint64_t *epoch_out) {
	int fd = memfd_create(rollup ? "smaps_rollup" : "smaps", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int rc = guest_smaps_fill_fd(p, rollup, fd, epoch_out);
	if (rc < 0) {
		close(fd);
		return rc;
	}
	return fd;
}

void c64_proc_maps_refresh(c64_process *p, c64_file *f) {
	if (!f || f->proc_maps_kind < C64_PROC_MAPS || f->proc_maps_kind > C64_PROC_SMAPS_ROLLUP ||
		f->host < 0)
		return;
	uint64_t cur_epoch = __atomic_load_n(&f->proc_maps_epoch, __ATOMIC_ACQUIRE);
	if (f->proc_maps_kind == C64_PROC_MAPS) {
		if (f->proc_maps_pid == 0) {
			uint64_t pe = __atomic_load_n(&p->vma_epoch, __ATOMIC_ACQUIRE);
			if ((pe & 1u) == 0 && pe == cur_epoch)
				return;
		} else if (c64_peer_vma_epoch_matches(f->proc_maps_pid, cur_epoch)) {
			return;
		}
	}
	char proc_path[64], target[64];
	snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", f->host);
	ssize_t tlen = readlink(proc_path, target, sizeof(target) - 1u);
	if (tlen < 7 || strncmp(target, "/memfd:", 7) != 0)
		return;
	int wfd = open(proc_path, O_RDWR | O_CLOEXEC);
	if (wfd < 0)
		return;
	if (ftruncate(wfd, 0) == 0 && lseek(wfd, 0, SEEK_SET) == 0) {
		uint64_t next_epoch = cur_epoch;
		int rc;
		if (f->proc_maps_pid == 0) {
			if (f->proc_maps_kind == C64_PROC_MAPS)
				rc = guest_maps_fill_fd(p, wfd, &next_epoch);
			else
				rc = guest_smaps_fill_fd(p, f->proc_maps_kind == C64_PROC_SMAPS_ROLLUP, wfd,
										&next_epoch);
		} else {
			rc = c64_peer_maps_fill_fd(f->proc_maps_pid, f->proc_maps_kind, wfd, &next_epoch);
		}
		if (rc == 0)
			__atomic_store_n(&f->proc_maps_epoch, next_epoch, __ATOMIC_RELEASE);
	}
	close(wfd);
}

static void fmt_rlim(uint64_t val, char out[32]) {
	if (val == UINT64_MAX)
		strcpy(out, "unlimited");
	else
		snprintf(out, 32, "%" PRIu64, val);
}

int c64_guest_limits_fd(c64_process *p) {
	static const struct {
		int res;
		const char *name;
		const char *units;
	} table[] = {
		{RLIMIT_CPU, "Max cpu time", "seconds"},
		{RLIMIT_FSIZE, "Max file size", "bytes"},
		{RLIMIT_DATA, "Max data size", "bytes"},
		{RLIMIT_STACK, "Max stack size", "bytes"},
		{RLIMIT_CORE, "Max core file size", "bytes"},
		{RLIMIT_RSS, "Max resident set", "bytes"},
		{RLIMIT_NPROC, "Max processes", "processes"},
		{RLIMIT_NOFILE, "Max open files", "files"},
		{RLIMIT_MEMLOCK, "Max locked memory", "bytes"},
		{RLIMIT_AS, "Max address space", "bytes"},
		{RLIMIT_LOCKS, "Max file locks", "locks"},
		{RLIMIT_SIGPENDING, "Max pending signals", "signals"},
		{RLIMIT_MSGQUEUE, "Max msgqueue size", "bytes"},
		{RLIMIT_NICE, "Max nice priority", ""},
		{RLIMIT_RTPRIO, "Max realtime priority", ""},
		{RLIMIT_RTTIME, "Max realtime timeout", "us"},
	};
	int fd = memfd_create("limits", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	int dup_fd = dup(fd);
	if (dup_fd < 0) {
		close(fd);
		return -errno;
	}
	FILE *f = fdopen(dup_fd, "w");
	if (!f) {
		close(dup_fd);
		close(fd);
		return -ENOMEM;
	}
	fprintf(f, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
	for (size_t i = 0; i < sizeof(table) / sizeof(*table); ++i) {
		uint64_t lim[2] = {UINT64_MAX, UINT64_MAX};
		if (syscall(SYS_prlimit64, 0, table[i].res, nullptr, lim) < 0)
			continue;
		if (table[i].res == RLIMIT_NOFILE) {
			if (__atomic_load_n(&p->rlimit_nofile_set, __ATOMIC_ACQUIRE)) {
				lim[0] = __atomic_load_n(&p->rlimit_nofile_cur, __ATOMIC_ACQUIRE);
				lim[1] = __atomic_load_n(&p->rlimit_nofile_max, __ATOMIC_ACQUIRE);
			} else {
				if (lim[0] > C64_FD_LIMIT)
					lim[0] = C64_FD_LIMIT;
				if (lim[1] > C64_FD_LIMIT)
					lim[1] = C64_FD_LIMIT;
			}
		} else if (table[i].res == RLIMIT_AS &&
					__atomic_load_n(&p->rlimit_as_set, __ATOMIC_ACQUIRE)) {
			lim[0] = __atomic_load_n(&p->rlimit_as_cur, __ATOMIC_ACQUIRE);
			lim[1] = __atomic_load_n(&p->rlimit_as_max, __ATOMIC_ACQUIRE);
		}
		char sbuf[32], hbuf[32];
		fmt_rlim(lim[0], sbuf);
		fmt_rlim(lim[1], hbuf);
		fprintf(f, "%-25s %-20s %-20s %-10s\n", table[i].name, sbuf, hbuf, table[i].units);
	}
	bool ok = fflush(f) == 0;
	fclose(f);
	if (!ok) {
		close(fd);
		return -EIO;
	}
	(void)lseek(fd, 0, SEEK_SET);
	return fd;
}
#endif
