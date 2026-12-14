#ifndef C64_ELF_H
#define C64_ELF_H
#include "core/vm/vm.h"

#define C64_STACK_TOP UINT64_C(0x1fffff000)
#define C64_STACK_SIZE (8u * 1024u * 1024u)
#define C64_VDSO_BASE (C64_STACK_TOP - C64_STACK_SIZE - 2u * C64_PAGE_SIZE)
#define C64_VDSO_CLOCK_GETTIME_OFF 0x800u
#define C64_VDSO_GETTIMEOFDAY_OFF 0x820u
#define C64_VDSO_CLOCK_GETRES_OFF 0x840u
#define C64_VDSO_RT_SIGRETURN_OFF 0x860u
#define C64_STACK_ARGS (8u * C64_PAGE_SIZE)
#define C64_PIE_BASE UINT64_C(0x40000000)
#define C64_INTERP_BASE UINT64_C(0x60000000)
#define C64_IMAGE_PAGES 65536u
#define C64_FUNCTION_LIMIT 4096u

/* Guest addresses in this plan include the load bias. File spans and the
	interpreter path borrow the original file until the plan is destroyed. */
typedef struct {
	c64_byte_span file, unwind_header;
	uint64_t unwind_address, entry, phdr, bias, end;
	uint16_t type, phnum;
	const char *interpreter;
	bool needs_libraries;
	c64_file_segment *loads;
	size_t count, pages;
} c64_elf;

typedef struct {
	uint64_t pc, entry, base, phdr, heap, vdso;
	uint16_t phnum;
} c64_image_info;

typedef struct {
	uint64_t addresses[C64_FUNCTION_LIMIT];
	size_t count;
} c64_functions;

c64_status c64_elf_parse(c64_byte_span file, uint64_t dynamic_bias, c64_elf *out);
void c64_elf_destroy(c64_elf *elf);
c64_status c64_elf_map(c64_vm *vm, const c64_elf *main, const c64_elf *interp, c64_image_info *out);
c64_status c64_elf_map_fd(c64_vm *vm, const c64_elf *main, int main_fd, const c64_elf *interp,
						int interp_fd, c64_image_info *out);
c64_status c64_elf_stack(c64_vm *vm, const c64_image_info *image, const c64_byte_span *args,
						size_t argc, const c64_byte_span *env, size_t envc,
						const uint8_t random[16], uint64_t *sp, uint64_t *random_address);
void c64_elf_functions(const c64_elf *elf, c64_functions *functions);
void c64_function_add(const c64_elf *elf, c64_functions *functions, uint64_t relative_pc);
void c64_elf_unwind(const c64_elf *elf, c64_functions *functions, c64_byte_span bytes,
					uint64_t section_address, bool header);

static inline bool c64_file_span(c64_byte_span file, uint64_t offset, uint64_t size,
								c64_byte_span *out) {
	if (offset > file.size || size > file.size - offset)
		return false;
	*out = (c64_byte_span){file.data + offset, (size_t)size};
	return true;
}
#endif
