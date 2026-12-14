#include "os/format/elf/elf.h"
#include "core/vm/vm.h"
#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
	if (size == 0 || size > 256u * 1024u)
		return 0;
	c64_byte_span span = {data, size};
	c64_elf elf = {0};
	if (c64_elf_parse(span, C64_PIE_BASE, &elf) != C64_OK)
		return 0;

	c64_functions funcs = {0};
	c64_elf_functions(&elf, &funcs);

	if (elf.pages <= 128) {
		c64_vm *vm = NULL;
		if (c64_vm_create(48, &vm) == C64_OK) {
			c64_image_info img = {0};
			if (c64_elf_map(vm, &elf, NULL, &img) == C64_OK) {
				const uint8_t argv0[] = "fuzz";
				c64_byte_span args[1] = {{argv0, sizeof(argv0) - 1}};
				uint8_t rnd[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
				uint64_t sp = 0, raddr = 0;
				(void)c64_elf_stack(vm, &img, args, 1, NULL, 0, rnd, &sp, &raddr);
			}
			c64_vm_destroy(vm);
		}
	}
	c64_elf_destroy(&elf);
	return 0;
}
