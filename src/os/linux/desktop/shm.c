#define _GNU_SOURCE
#include "os/linux/desktop.h"
#include "os/linux/desktop_memory.h"
#include "core/base/monotonic.h"
#ifdef __linux__
#include <stdlib.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>

/* The host attachment supplies the actual bytes used by X11 MIT-SHM. Linux
	permits partial munmap of a shmat mapping, so the existing per-page release
	path also handles MAP_FIXED replacement and retained futex references. */
static int64_t attach(c64_process *p, int id, uint64_t hint, int flags) {
	if ((flags & ~(SHM_RDONLY | SHM_RND | SHM_REMAP | SHM_EXEC)) || (!hint && (flags & SHM_REMAP)))
		return -EINVAL;
	if (flags & SHM_RND)
		hint &= ~(uint64_t)(C64_PAGE_SIZE - 1);
	if (hint % C64_PAGE_SIZE)
		return -EINVAL;
	struct shmid_ds ds;
	if (shmctl(id, IPC_STAT, &ds) < 0)
		return -errno;
	uint64_t size = (ds.shm_segsz + C64_PAGE_SIZE - 1) & ~(uint64_t)(C64_PAGE_SIZE - 1);
	if (!size || size < ds.shm_segsz || size > p->vm->limit)
		return -ENOMEM;
	uint64_t ap = c64_vm_aperture(p->vm);
	uint64_t addr = hint;
	bool replace = (flags & SHM_REMAP) != 0;
	if (replace) {
		if (addr > p->vm->limit - size)
			return -EINVAL;
		if (p->sparse_count && !c64_sparse_room(p))
			return -ENOMEM;
	} else if (!c64_free_range(p, hint ? hint : ap, size, &addr) || (hint && addr != hint))
		return hint ? -EINVAL : -ENOMEM;
	size_t replaced = c64_page_position(p->vm, (addr + size) / C64_PAGE_SIZE) -
						c64_page_position(p->vm, addr / C64_PAGE_SIZE);
	if (!c64_backing_fits(p->vm, size, replaced))
		return -ENOMEM;
	uint8_t *host = shmat(id, nullptr, flags & SHM_RDONLY);
	if (host == (void *)-1)
		return -errno;
	unsigned perm = C64_PERM_READ;
	if (!(flags & SHM_RDONLY))
		perm |= C64_PERM_WRITE;
	if (flags & SHM_EXEC)
		perm |= C64_PERM_EXEC;
	c64_vm *stage = nullptr;
	c64_status st = c64_vm_create(48, &stage);
	if (st == C64_OK)
		st = c64_vm_map(stage, (c64_guest_range){{addr}, {size}}, perm);
	if (st == C64_OK) {
		for (size_t i = 0; i < stage->count; ++i) {
			stage->pages[i]->shared_host = host + i * C64_PAGE_SIZE;
			stage->pages[i]->shared_writable = (perm & C64_PERM_WRITE) != 0;
			stage->pages[i]->shm_base = addr;
		}
		if (addr < ap) {
			c64_vm_wrlock(p->vm);
			c64_direct_close(p->vm, true);
			c64_vm_unlock(p->vm);
		}
		st = c64_vm_install(p->vm, stage, replace);
	} else
		(void)shmdt(host);
	c64_vm_destroy(stage);
	if (st != C64_OK)
		return -ENOMEM;
	if (replace)
		c64_sparse_edit(p, addr, addr + size, false);
	if (!hint && addr + size <= ap)
		p->mmap_cursor = addr + size;
	return (int64_t)addr;
}

static int64_t detach(c64_process *p, uint64_t base) {
	if (!base || base % C64_PAGE_SIZE)
		return -EINVAL;
	bool found = false;
	size_t pos = c64_page_position(p->vm, base / C64_PAGE_SIZE);
	while (pos < p->vm->count) {
		c64_page *first = p->vm->pages[pos];
		if (first->private_file || first->shm_base != base) {
			if (found)
				break;
			++pos;
			continue;
		}
		size_t end = pos + 1;
		while (end < p->vm->count && !p->vm->pages[end]->private_file &&
				p->vm->pages[end]->shm_base == base &&
				p->vm->pages[end]->number == first->number + end - pos)
			++end;
		c64_guest_range range = {{first->number * C64_PAGE_SIZE}, {(end - pos) * C64_PAGE_SIZE}};
		if (c64_vm_unmap(p->vm, range) != C64_OK)
			return -EINVAL;
		c64_vm_unregister_libc_range(p->vm, range.start.value, range.size.value);
		found = true;
	}
	return found ? 0 : -EINVAL;
}

/* AArch64 (asm-generic/sembuf.h) struct semid_ds is 88 bytes, whereas x86_64 is 104 bytes. */
typedef struct {
	struct ipc_perm sem_perm;
	int64_t sem_otime;
	int64_t sem_ctime;
	uint64_t sem_nsems;
	uint64_t unused[2];
} guest_semid_ds;
static_assert(sizeof(struct ipc_perm) == 48 && sizeof(guest_semid_ds) == 88 &&
				offsetof(guest_semid_ds, sem_otime) == 48 &&
				offsetof(guest_semid_ds, sem_ctime) == 56 &&
				offsetof(guest_semid_ds, sem_nsems) == 64);

static void semid_to_guest(const struct semid_ds *host, guest_semid_ds *guest) {
	*guest = (guest_semid_ds){
		.sem_perm = host->sem_perm,
		.sem_otime = (int64_t)host->sem_otime,
		.sem_ctime = (int64_t)host->sem_ctime,
		.sem_nsems = (uint64_t)host->sem_nsems,
	};
}

static void semid_from_guest(const guest_semid_ds *guest, struct semid_ds *host) {
	*host = (struct semid_ds){
		.sem_perm = guest->sem_perm,
		.sem_otime = (time_t)guest->sem_otime,
		.sem_ctime = (time_t)guest->sem_ctime,
		.sem_nsems = (unsigned long)guest->sem_nsems,
	};
}

int64_t c64_desktop_shm(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
	int id = (int)a[0];
	switch (nr) {
	case 186: /* msgget */
		return c64_host_result(msgget((key_t)a[0], (int)a[1]));
	case 187: { /* msgctl */
		int cmd = (int)a[1] & ~0x100; /* Strip IPC_64. */
		struct msqid_ds ds = {0};
		static_assert(sizeof(ds) == 120);
		switch (cmd) {
		case IPC_RMID:
			return c64_host_result(msgctl(id, cmd, nullptr));
		case IPC_SET:
			if (!c64_desktop_read(c->p, a[2], &ds, sizeof(ds)))
				return -EFAULT;
			return c64_host_result(msgctl(id, cmd, &ds));
		case IPC_STAT:
		case MSG_STAT:
		case MSG_STAT_ANY: {
			int rc = msgctl(id, cmd, &ds);
			return rc < 0 ? -errno : c64_copyout(c->p, a[2], &ds, sizeof(ds)) ? -EFAULT : rc;
		}
		case IPC_INFO:
		case MSG_INFO: {
			struct msginfo info = {0};
			static_assert(sizeof(info) == 32);
			int rc = msgctl(id, cmd, (struct msqid_ds *)(void *)&info);
			return rc < 0 ? -errno : c64_copyout(c->p, a[2], &info, sizeof(info)) ? -EFAULT : rc;
		}
		default:
			return -EINVAL;
		}
	}
	case 188: { /* msgrcv(msqid, msgp, msgsz, msgtyp, msgflg) */
		size_t sz = (size_t)a[2];
		if (sz > C64_IO_LIMIT)
			return -EINVAL;
		size_t total = sizeof(long) + sz;
		void *buf = malloc(total);
		if (!buf)
			return -ENOMEM;
		int64_t rc;
		C64_RETRY_INTR(rc, c->p, msgrcv(id, buf, sz, (long)a[3], (int)a[4]));
		int64_t ret = rc;
		if (rc >= 0 && c64_copyout(c->p, a[1], buf, sizeof(long) + (size_t)rc))
			ret = -EFAULT;
		free(buf);
		return ret;
	}
	case 189: { /* msgsnd(msqid, msgp, msgsz, msgflg) */
		size_t sz = (size_t)a[2];
		if (sz > C64_IO_LIMIT)
			return -EINVAL;
		size_t total = sizeof(long) + sz;
		void *buf = malloc(total);
		if (!buf)
			return -ENOMEM;
		int64_t ret = -EFAULT;
		if (c64_desktop_read(c->p, a[1], buf, total))
			C64_RETRY_INTR(ret, c->p, msgsnd(id, buf, sz, (int)a[3]));
		free(buf);
		return ret;
	}
	case 190:
		return c64_host_result(semget((key_t)a[0], (int)a[1], (int)a[2]));
	case 191: {
		int num = (int)a[1], cmd = (int)a[2] & ~0x100; /* Strip IPC_64. */
		switch (cmd) {
		case IPC_RMID:
		case GETPID:
		case GETVAL:
		case GETNCNT:
		case GETZCNT:
			return c64_host_result(semctl(id, num, cmd));
		case SETVAL:
			return c64_host_result(semctl(id, num, cmd, (int)a[3]));
		case IPC_SET: {
			guest_semid_ds gds = {0};
			if (!c64_desktop_read(c->p, a[3], &gds, sizeof(gds)))
				return -EFAULT;
			struct semid_ds ds = {0};
			semid_from_guest(&gds, &ds);
			return c64_host_result(semctl(id, num, cmd, &ds));
		}
		case IPC_STAT:
		case SEM_STAT:
		case SEM_STAT_ANY: {
			struct semid_ds ds = {0};
			int rc = semctl(id, num, cmd, &ds);
			if (rc < 0)
				return -errno;
			guest_semid_ds gds;
			semid_to_guest(&ds, &gds);
			return c64_copyout(c->p, a[3], &gds, sizeof(gds)) ? -EFAULT : rc;
		}
		case IPC_INFO:
		case SEM_INFO: {
			struct seminfo info = {0};
			static_assert(sizeof(info) == 40);
			int rc = semctl(id, num, cmd, &info);
			return rc < 0 ? -errno : c64_copyout(c->p, a[3], &info, sizeof(info)) ? -EFAULT : rc;
		}
		case GETALL:
		case SETALL: {
			struct semid_ds ds = {0};
			if (semctl(id, 0, IPC_STAT, &ds) < 0)
				return -errno;
			size_t count = (size_t)ds.sem_nsems;
			if (!count || count > 65536)
				return -EINVAL;
			unsigned short *vals = calloc(count, sizeof(*vals));
			if (!vals)
				return -ENOMEM;
			int64_t ret;
			if (cmd == SETALL) {
				if (!c64_desktop_read(c->p, a[3], vals, count * sizeof(*vals)))
					ret = -EFAULT;
				else
					ret = c64_host_result(semctl(id, 0, SETALL, vals));
			} else {
				int rc = semctl(id, 0, GETALL, vals);
				ret = rc < 0 ? -errno
							: c64_copyout(c->p, a[3], vals, count * sizeof(*vals)) ? -EFAULT : rc;
			}
			free(vals);
			return ret;
		}
		default:
			return -EINVAL;
		}
	}
	case 192:
	case 193: {
		size_t nsops = a[2];
		if (!nsops || nsops > 4096)
			return -EINVAL;
		struct sembuf sops[64];
		static_assert(sizeof(struct sembuf) == 6);
		struct sembuf *ops = nsops <= 64 ? sops : malloc(nsops * sizeof(*ops));
		if (!ops)
			return -ENOMEM;
		int64_t ret = -EFAULT;
		if (c64_desktop_read(c->p, a[1], ops, nsops * sizeof(*ops))) {
			if (nr == 192 && a[3]) {
				struct timespec ts;
				if (c64_desktop_read(c->p, a[3], &ts, sizeof(ts))) {
					if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
						ret = -EINVAL;
					} else {
						struct timespec cur = ts;
						uint64_t start_ns = c64_monotonic_ns();
						uint64_t total_ns = (uint64_t)ts.tv_sec * UINT64_C(1000000000) +
											(uint64_t)ts.tv_nsec;
						for (;;) {
							ret = c64_host_result(semtimedop(id, ops, nsops, &cur));
							if (ret != -EINTR || c64_interrupt_requested(c->p))
								break;
							uint64_t elapsed = c64_monotonic_ns() - start_ns;
							if (elapsed >= total_ns) {
								ret = -EAGAIN;
								break;
							}
							uint64_t rem = total_ns - elapsed;
							cur.tv_sec = (time_t)(rem / UINT64_C(1000000000));
							cur.tv_nsec = (long)(rem % UINT64_C(1000000000));
						}
					}
				}
			} else {
				C64_RETRY_INTR(ret, c->p, semop(id, ops, nsops));
			}
		}
		if (ops != sops)
			free(ops);
		return ret;
	}
	case 194:
		return c64_host_result(shmget((key_t)a[0], a[1], (int)a[2]));
	case 195: {
		int cmd = (int)a[1] & ~0x100; /* Strip IPC_64. */
		struct shmid_ds ds = {0};
		static_assert(sizeof(ds) == 112 && offsetof(struct shmid_ds, shm_nattch) == 88);
		switch (cmd) {
		case IPC_RMID:
		case SHM_LOCK:
		case SHM_UNLOCK:
			return c64_host_result(shmctl(id, cmd, nullptr));
		case IPC_SET:
			if (!c64_desktop_read(c->p, a[2], &ds, sizeof(ds)))
				return -EFAULT;
			return c64_host_result(shmctl(id, cmd, &ds));
		case IPC_STAT:
		case SHM_STAT:
		case SHM_STAT_ANY: {
			int rc = shmctl(id, cmd, &ds);
			return rc < 0 ? -errno : c64_copyout(c->p, a[2], &ds, sizeof(ds)) ? -EFAULT : rc;
		}
		case IPC_INFO: {
			struct shminfo info = {0};
			static_assert(sizeof(info) == 72);
			int rc = shmctl(id, cmd, (struct shmid_ds *)(void *)&info);
			return rc < 0 ? -errno : c64_copyout(c->p, a[2], &info, sizeof(info)) ? -EFAULT : rc;
		}
		case SHM_INFO: {
			struct shm_info info = {0};
			static_assert(sizeof(info) == 48);
			int rc = shmctl(id, cmd, (struct shmid_ds *)(void *)&info);
			return rc < 0 ? -errno : c64_copyout(c->p, a[2], &info, sizeof(info)) ? -EFAULT : rc;
		}
		default:
			return -EINVAL;
		}
	}
	case 196:
	case 197: {
		c64_gate_exclusive(c->p);
		int64_t rc = nr == 196 ? attach(c->p, id, a[1], (int)a[2]) : detach(c->p, a[0]);
		c64_gate_release(c->p);
		return rc;
	}
	default:
		*handled = false;
		return 0;
	}
}
#endif
