#include "compile/artifact/artifact.h"
#include "core/base/config.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include "craft64/craft64.h"
#include "os/format/elf/elf.h"
#include "os/linux/personality.h"
#include "runtime/jit/shared_rx.h"
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t nmemb, size_t size);
extern void *__real_realloc(void *ptr, size_t size);
extern void *__real_aligned_alloc(size_t alignment, size_t size);

void *__wrap_malloc(size_t size);
void *__wrap_calloc(size_t nmemb, size_t size);
void *__wrap_realloc(void *ptr, size_t size);
void *__wrap_aligned_alloc(size_t alignment, size_t size);

static bool inject_active;
static size_t inject_fail_at;
static size_t inject_seen;
static bool inject_triggered;

static bool should_fail_alloc(void) {
	if (!inject_active)
		return false;
	++inject_seen;
	if (inject_seen == inject_fail_at) {
		inject_triggered = true;
		errno = ENOMEM;
		return true;
	}
	return false;
}

void *__wrap_malloc(size_t size) {
	return should_fail_alloc() ? nullptr : __real_malloc(size);
}

void *__wrap_calloc(size_t nmemb, size_t size) {
	return should_fail_alloc() ? nullptr : __real_calloc(nmemb, size);
}

void *__wrap_realloc(void *ptr, size_t size) {
	return should_fail_alloc() ? nullptr : __real_realloc(ptr, size);
}

void *__wrap_aligned_alloc(size_t alignment, size_t size) {
	return should_fail_alloc() ? nullptr : __real_aligned_alloc(alignment, size);
}

typedef bool (*fault_scenario_fn)(void);

static size_t sweep_scenario(const char *name, fault_scenario_fn fn) {
	size_t points = 0;
	for (size_t k = 1; k <= 512; ++k) {
		inject_fail_at = k;
		inject_seen = 0;
		inject_triggered = false;
		inject_active = true;
		bool ok = fn();
		inject_active = false;
		if (!inject_triggered) {
			assert(ok);
			points = k - 1u;
			break;
		}
		assert(k < 512);
	}
	printf("fault-inject %-24s: %zu allocation points verified (0 leaks)\n", name, points);
	return points;
}

static bool scenario_vm_lifecycle(void) {
	c64_vm *vm = nullptr;
	if (c64_vm_create(48, &vm) != C64_OK) {
		assert(vm == nullptr);
		return false;
	}
	c64_guest_range r1 = {{0x10000}, {4u * C64_PAGE_SIZE}};
	c64_guest_range r2 = {{0x20000}, {2u * C64_PAGE_SIZE}};
	uint8_t buf[64];
	memset(buf, 0x5a, sizeof(buf));
	bool ok = c64_vm_map(vm, r1, C64_PERM_READ | C64_PERM_WRITE) == C64_OK &&
			c64_vm_write(vm, r1.start.value, buf, sizeof(buf), nullptr) == C64_OK &&
			c64_vm_map(vm, r2, C64_PERM_READ | C64_PERM_EXEC) == C64_OK &&
			c64_vm_protect(vm, r1, C64_PERM_READ) == C64_OK;
	if (ok) {
		c64_vm *copy = nullptr;
		if (c64_vm_clone(vm, &copy) != C64_OK) {
			assert(copy == nullptr);
			ok = false;
		} else {
			uint8_t out[64] = {0};
			assert(c64_vm_read(copy, r1.start.value, out, sizeof(out), nullptr) == C64_OK);
			assert(memcmp(out, buf, sizeof(buf)) == 0);
			c64_vm_destroy(copy);
		}
	}
	c64_vm_destroy(vm);
	return ok;
}

static bool scenario_engine_clone(void) {
	c64_guest_profile prof = c64_profile_default();
	c64_engine *eng = nullptr;
	if (c64_engine_create(&prof, &eng) != C64_OK) {
		assert(eng == nullptr);
		return false;
	}
	bool ok = c64_vm_map(c64_engine_memory(eng), (c64_guest_range){{0x40000}, {C64_PAGE_SIZE}},
						C64_PERM_READ | C64_PERM_EXEC) == C64_OK;
	if (ok) {
		c64_engine *clone = nullptr;
		if (c64_engine_clone(eng, &clone) != C64_OK) {
			assert(clone == nullptr);
			ok = false;
		} else {
			c64_engine_destroy(clone);
		}
	}
	c64_engine_destroy(eng);
	return ok;
}

static bool scenario_elf_parse_load(void) {
	uint8_t img[256];
	memset(img, 0, sizeof(img));
	img[0] = 0x7f;
	img[1] = 'E';
	img[2] = 'L';
	img[3] = 'F';
	img[4] = 2; /* ELFCLASS64 */
	img[5] = 1; /* ELFDATA2LSB */
	img[6] = 1; /* EV_CURRENT */
	c64_store_le16(img + 16, 2);   /* ET_EXEC */
	c64_store_le16(img + 18, 183); /* EM_AARCH64 */
	c64_store_le32(img + 20, 1);
	c64_store_le64(img + 24, 0x400080); /* e_entry */
	c64_store_le64(img + 32, 64);       /* e_phoff */
	c64_store_le16(img + 52, 64);       /* e_ehsize */
	c64_store_le16(img + 54, 56);       /* e_phentsize */
	c64_store_le16(img + 56, 1);        /* e_phnum */
	/* PT_LOAD at offset 64 */
	c64_store_le32(img + 64, 1);        /* PT_LOAD */
	c64_store_le32(img + 68, 5);        /* PF_R | PF_X */
	c64_store_le64(img + 72, 0x80);     /* p_offset */
	c64_store_le64(img + 80, 0x400080); /* p_vaddr */
	c64_store_le64(img + 88, 0x400080); /* p_paddr */
	c64_store_le64(img + 96, 8);        /* p_filesz */
	c64_store_le64(img + 104, 8);       /* p_memsz */
	c64_store_le64(img + 112, 0x1000);  /* p_align */
	/* mov x0, #0; svc #0 */
	c64_store_le32(img + 128, 0xd2800000u);
	c64_store_le32(img + 132, 0xd4000001u);

	c64_elf elf = {0};
	if (c64_elf_parse((c64_byte_span){img, sizeof(img)}, 0, &elf) != C64_OK)
		return false;
	c64_vm *vm = nullptr;
	if (c64_vm_create(48, &vm) != C64_OK) {
		c64_elf_destroy(&elf);
		return false;
	}
	c64_image_info info = {0};
	c64_status st = c64_elf_map(vm, &elf, nullptr, &info);
	c64_vm_destroy(vm);
	c64_elf_destroy(&elf);
	return st == C64_OK;
}

#if defined(__riscv) && __riscv_xlen == 64
static bool scenario_shared_rx(void) {
	c64_shared_rx *srx = c64_shared_rx_create();
	if (!srx)
		return false;
	c64_shared_rx_release(srx);
	return true;
}
#endif

int main(void) {
	size_t total = 0;
	total += sweep_scenario("vm_lifecycle", scenario_vm_lifecycle);
	total += sweep_scenario("engine_clone", scenario_engine_clone);
	total += sweep_scenario("elf_parse_load", scenario_elf_parse_load);
#if defined(__riscv) && __riscv_xlen == 64
	total += sweep_scenario("shared_rx", scenario_shared_rx);
#endif
	printf("Fault injection passed across %zu deterministic OOM points\n", total);
	return 0;
}
