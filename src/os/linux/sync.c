#include "os/linux/calls.h"
#include "core/base/endian.h"
#include "runtime/executor/executor.h"
#include "core/vm/vm.h"
#include <string.h>

int64_t c64_robust_list(c64_process *p, const uint64_t a[6]) {
	if (a[1] != 24)
		return -C64_EINVAL;
	if (a[0] && c64_exec_probe(p->vm, a[0], 24, C64_ACCESS_READ, 1, nullptr) != C64_OK)
		return -C64_EFAULT;
	p->robust_head = a[0];
	return 0;
}

int64_t c64_get_robust_list(c64_process *p, const uint64_t a[6]) {
	if (a[0] && a[0] != 1)
		return -C64_ESRCH;
	if (!a[1] || !a[2])
		return -C64_EFAULT;
	uint8_t head[8], len[8];
	c64_store_le64(head, p->robust_head);
	c64_store_le64(len, 24);
	if (c64_copyout(p, a[1], head, sizeof(head)) || c64_copyout(p, a[2], len, sizeof(len)))
		return -C64_EFAULT;
	return 0;
}

int64_t c64_futex(c64_process *p, const uint64_t a[6]) {
	uint64_t op = a[1] & ~UINT64_C(128);
	if (op > 1)
		return -C64_ENOSYS;
	if (a[0] % 4)
		return -C64_EINVAL;
	uint8_t word[4];
	if (c64_exec_read(p->vm, a[0], word, sizeof(word), nullptr) != C64_OK)
		return -C64_EFAULT;
	if (op == 1)
		return 0;
	if (c64_load_le32(word) != (uint32_t)a[2])
		return -C64_EAGAIN;
	if (a[3]) {
		uint8_t time[16];
		if (c64_exec_read(p->vm, a[3], time, 16, nullptr) != C64_OK)
			return -C64_EFAULT;
		if (c64_load_le64(time) > INT64_MAX || c64_load_le64(time + 8) >= 1000000000)
			return -C64_EINVAL;
		return -C64_ETIMEDOUT;
	}
	/* No second guest task can wake this waiter. */
	return -C64_EAGAIN;
}

int64_t c64_sigaction(c64_process *p, const uint64_t a[6]) {
	if (!a[0] || a[0] > 64 || a[3] != 8 || (a[1] && (a[0] == 9 || a[0] == 19)))
		return -C64_EINVAL;
	uint8_t next[32];
	if (a[1] && c64_exec_read(p->vm, a[1], next, sizeof(next), nullptr) != C64_OK)
		return -C64_EFAULT;
	uint8_t *current = p->actions[a[0] - 1];
	if (a[2] && c64_copyout(p, a[2], current, sizeof(next)))
		return -C64_EFAULT;
	if (a[1]) {
		uint64_t mask = c64_load_le64(next + 24);
		mask &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18)); /* Strip SIGKILL(9), SIGSTOP(19). */
		c64_store_le64(next + 24, mask);
		memcpy(current, next, sizeof(next));
	}
	return 0;
}

int64_t c64_sigmask(c64_process *p, const uint64_t a[6]) {
	if (a[3] != 8 || (a[1] && a[0] > 2))
		return -C64_EINVAL;
	uint8_t data[8];
	uint64_t next = p->sigmask;
	if (a[1]) {
		if (c64_exec_read(p->vm, a[1], data, sizeof(data), nullptr) != C64_OK)
			return -C64_EFAULT;
		uint64_t mask = c64_load_le64(data);
		next = a[0] == 0 ? next | mask : a[0] == 1 ? next & ~mask : mask;
		next &= ~UINT64_C(0x40100); /* SIGKILL and SIGSTOP */
	}
	c64_store_le64(data, p->sigmask);
	if (a[2] && c64_copyout(p, a[2], data, sizeof(data)))
		return -C64_EFAULT;
	p->sigmask = next;
	return 0;
}

int64_t c64_altstack_at(c64_process *p, const uint64_t a[6], uint64_t sp) {
	uint64_t cur_base = c64_load_le64(p->altstack);
	uint32_t cur_flags = c64_load_le32(p->altstack + 8);
	uint64_t cur_size = c64_load_le64(p->altstack + 16);
	bool on_stack = sp && !(cur_flags & 2u) && cur_size && sp > cur_base && sp - cur_base <= cur_size;
	uint8_t next[24];
	if (a[0]) {
		if (c64_exec_read(p->vm, a[0], next, sizeof(next), nullptr) != C64_OK)
			return -C64_EFAULT;
		uint32_t flags = c64_load_le32(next + 8);
		uint32_t mode = flags & ~UINT32_C(0x80000000); /* Strip SS_AUTODISARM. */
		if (on_stack)
			return -C64_EPERM;
		if (mode == 2u) {
			if (flags & UINT32_C(0x80000000))
				return -C64_EINVAL;
			memset(next, 0, sizeof(next));
			next[8] = 2;
		} else {
			if (mode)
				return -C64_EINVAL;
			uint64_t size = c64_load_le64(next + 16);
			if (size < 5120)
				return -C64_ENOMEM;
			uint64_t base = c64_load_le64(next);
			if (base >= p->vm->limit || size > p->vm->limit - base)
				return -C64_EFAULT;
		}
	}
	if (a[1]) {
		uint8_t old[24];
		memcpy(old, p->altstack, sizeof(old));
		if (on_stack)
			c64_store_le32(old + 8, (cur_flags & ~UINT32_C(3)) | 1u);
		if (c64_copyout(p, a[1], old, sizeof(old)))
			return -C64_EFAULT;
	}
	if (a[0])
		memcpy(p->altstack, next, sizeof(next));
	return 0;
}

int64_t c64_altstack(c64_process *p, const uint64_t a[6]) {
	return c64_altstack_at(p, a, 0);
}

int64_t c64_tgkill(c64_process *p, const uint64_t a[6]) {
	if (a[2] > 64 || !a[0] || !a[1])
		return -C64_EINVAL;
	if (a[0] != 1 || a[1] != 1)
		return -C64_ESRCH;
	if (!a[2])
		return 0;
	if (a[2] == 6 || a[2] == 9)
		return c64_exit_task(p, (uint64_t[6]){128 + a[2]});
	if (c64_load_le64(p->actions[a[2] - 1]) == 1)
		return 0;
	return -C64_ENOSYS;
}
