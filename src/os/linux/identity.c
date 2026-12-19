#include "os/linux/calls.h"
#include "core/base/endian.h"
#include "runtime/executor/executor.h"
#include "os/format/elf/elf.h"
#include <string.h>

int64_t c64_exit_task(c64_process *p, const uint64_t a[6]) {
	p->exited = true;
	p->exit_status = (uint8_t)a[0];
	c64_engine_process_exit(p->engine, p->exit_status);
	return 0;
}

int64_t c64_uname(c64_process *p, const uint64_t a[6]) {
	static const char uts[6][65] = {"Linux", "craft64", "6.12.0", "#1 craft64", "aarch64", "localdomain"};
	return c64_copyout(p, a[0], uts, sizeof(uts));
}

int64_t c64_prlimit(c64_process *p, const uint64_t a[6]) {
	if (a[0] || a[1] != 3 || a[2])
		return -C64_ENOSYS;
	uint8_t limits[16];
	c64_store_le64(limits, C64_STACK_SIZE);
	c64_store_le64(limits + 8, UINT64_MAX);
	return a[3] ? c64_copyout(p, a[3], limits, sizeof(limits)) : 0;
}

int64_t c64_sysinfo(c64_process *p, const uint64_t a[6]) {
	uint8_t info[112] = {0};
	/* One task, one CPU, memory reported in guest pages. */
	uint64_t pages = C64_VM_LIMIT_PAGES;
	c64_store_le64(info + 32, pages);
	c64_store_le64(info + 40, p->vm->count < pages ? pages - p->vm->count : 0);
	c64_store_le16(info + 80, 1);
	c64_store_le32(info + 104, C64_PAGE_SIZE);
	return c64_copyout(p, a[0], info, sizeof(info));
}

int64_t c64_affinity(c64_process *p, const uint64_t a[6]) {
	if (a[0] > 1)
		return -C64_ESRCH;
	if (a[1] < 8 || a[1] % 8)
		return -C64_EINVAL;
	const uint8_t cpu[8] = {1};
	return c64_copyout(p, a[2], cpu, sizeof(cpu)) ? -C64_EFAULT : 8;
}

int64_t c64_prctl(c64_process *p, const uint64_t a[6]) {
	if (a[0] == 51) /* PR_SVE_GET_VL */
		return (int64_t)(16u | (p->sandbox_sve_vl_inherit ? 0x20000u : 0u));
	if (a[0] == 50) { /* PR_SVE_SET_VL */
		uint64_t vl = a[1] & 0xffffu;
		uint64_t flags = a[1] & ~UINT64_C(0xffff);
		if ((flags & ~UINT64_C(0x60000)) || vl < 16 || (vl & 15))
			return -C64_EINVAL;
		p->sandbox_sve_vl_inherit = (flags & 0x20000u) != 0;
		return (int64_t)(16u | (p->sandbox_sve_vl_inherit ? 0x20000u : 0u));
	}
	if (a[0] == 0x41555856u) { /* PR_GET_AUXV */
		if (a[3] || a[4])
			return -C64_EINVAL;
		size_t copy = p->auxv_size;
		if (a[2] < copy)
			copy = (size_t)a[2];
		if (copy && c64_copyout(p, a[1], p->auxv_data, copy))
			return -C64_EFAULT;
		return (int64_t)p->auxv_size;
	}
	if (a[0] == 16)
		return c64_copyout(p, a[1], p->name, sizeof(p->name));
	if (a[0] != 15)
		return -C64_EINVAL;
	char name[16] = {0};
	for (unsigned i = 0; i < sizeof(name) - 1; ++i) {
		if (a[1] > UINT64_MAX - i ||
			c64_exec_read(p->vm, a[1] + i, name + i, 1, nullptr) != C64_OK)
			return -C64_EFAULT;
		if (!name[i])
			break;
	}
	memcpy(p->name, name, sizeof(name));
	return 0;
}
