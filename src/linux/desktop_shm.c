#define _GNU_SOURCE
#include "linux/desktop.h"
#include "linux/desktop_memory.h"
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
    uint64_t addr = hint;
    bool replace = (flags & SHM_REMAP) != 0;
    if (replace) {
        if (addr > p->vm->limit - size)
            return -EINVAL;
        if (p->sparse_count && !c64_sparse_room(p))
            return -ENOMEM;
    } else if (!c64_free_range(p, hint ? hint : C64_APERTURE, size, &addr) || (hint && addr != hint))
        return hint ? -EINVAL : -ENOMEM;
    size_t replaced = c64_page_position(p->vm, (addr + size) / C64_PAGE_SIZE) -
                      c64_page_position(p->vm, addr / C64_PAGE_SIZE);
    if (!c64_backing_fits(p->vm, size, replaced))
        return -ENOMEM;
    uint8_t *host = shmat(id, nullptr, flags & (SHM_RDONLY | SHM_EXEC));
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
        if (addr < C64_APERTURE) {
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
    if (!hint && addr + size <= C64_APERTURE)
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
        if (first->shm_base != base) {
            if (found)
                break;
            ++pos;
            continue;
        }
        size_t end = pos + 1;
        while (end < p->vm->count && p->vm->pages[end]->shm_base == base &&
               p->vm->pages[end]->number == first->number + end - pos)
            ++end;
        c64_guest_range range = {{first->number * C64_PAGE_SIZE}, {(end - pos) * C64_PAGE_SIZE}};
        if (c64_vm_unmap(p->vm, range) != C64_OK)
            return -EINVAL;
        found = true;
    }
    return found ? 0 : -EINVAL;
}

int64_t c64_desktop_shm(c64_desktop_call *c, uint64_t nr, const uint64_t a[6], bool *handled) {
    int id = (int)a[0];
    switch (nr) {
    case 186: /* msgget */
        return c64_host_result(msgget((key_t)a[0], (int)a[1]));
    case 187: { /* msgctl */
        int cmd = (int)a[1];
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
        ssize_t rc = msgrcv(id, buf, sz, (long)a[3], (int)a[4]);
        int64_t ret = c64_host_result(rc);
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
            ret = c64_host_result(msgsnd(id, buf, sz, (int)a[3]));
        free(buf);
        return ret;
    }
    case 190:
        return c64_host_result(semget((key_t)a[0], (int)a[1], (int)a[2]));
    case 191: {
        int num = (int)a[1], cmd = (int)a[2];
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
            struct semid_ds ds = {0};
            if (!c64_desktop_read(c->p, a[3], &ds, sizeof(ds)))
                return -EFAULT;
            return c64_host_result(semctl(id, num, cmd, &ds));
        }
        case IPC_STAT:
        case SEM_STAT:
        case SEM_STAT_ANY: {
            struct semid_ds ds = {0};
            int rc = semctl(id, num, cmd, &ds);
            return rc < 0 ? -errno : c64_copyout(c->p, a[3], &ds, sizeof(ds)) ? -EFAULT : rc;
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
        if (!nsops || nsops > 64)
            return -EINVAL;
        struct sembuf ops[64];
        static_assert(sizeof(struct sembuf) == 6);
        if (!c64_desktop_read(c->p, a[1], ops, nsops * sizeof(*ops)))
            return -EFAULT;
        if (nr == 192 && a[3]) {
            struct timespec ts;
            if (!c64_desktop_read(c->p, a[3], &ts, sizeof(ts)))
                return -EFAULT;
            return c64_host_result(semtimedop(id, ops, nsops, &ts));
        }
        return c64_host_result(semop(id, ops, nsops));
    }
    case 194:
        return c64_host_result(shmget((key_t)a[0], a[1], (int)a[2]));
    case 195: {
        int cmd = (int)a[1];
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
