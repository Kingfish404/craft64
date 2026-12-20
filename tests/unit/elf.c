#include "test.h"
#include "core/base/endian.h"
#include "os/format/elf/elf.h"
#include "core/vm/vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void c64_test_elf_header(uint8_t *file, uint16_t type, uint64_t entry, uint16_t phnum) {
	memcpy(file, "\177ELF\2\1\1", 7);
	c64_store_le16(file + 16, type);
	c64_store_le16(file + 18, 183);
	c64_store_le32(file + 20, 1);
	c64_store_le64(file + 24, entry);
	c64_store_le64(file + 32, 64);
	c64_store_le16(file + 52, 64);
	c64_store_le16(file + 54, 56);
	c64_store_le16(file + 56, phnum);
}

void c64_test_phdr(uint8_t *ph, uint32_t type, uint32_t flags, uint64_t offset, uint64_t addr,
					uint64_t filesz, uint64_t memsz, uint64_t align) {
	c64_store_le32(ph, type);
	c64_store_le32(ph + 4, flags);
	c64_store_le64(ph + 8, offset);
	c64_store_le64(ph + 16, addr);
	c64_store_le64(ph + 32, filesz);
	c64_store_le64(ph + 40, memsz);
	c64_store_le64(ph + 48, align);
}

static void rejected(void) {
	c64_test_begin("ELF identification, table, load bounds, alignment and executable entry");
	uint8_t original[512] = {0}, raw[512];
	c64_test_elf_header(original, 2, 0x40100, 1);
	c64_test_phdr(original + 64, 1, 5, 0, 0x40000, 512, 512, 4096);
	c64_elf elf;
	for (size_t n = 0; n < sizeof(original); ++n)
		C64_CHECK(c64_elf_parse((c64_byte_span){original, n}, 0, &elf) == C64_ERR_FORMAT &&
					!elf.loads);
	const struct {
		size_t pos;
		unsigned width;
		uint64_t value;
	} bad[] = {{0, 1, 0},
				{4, 1, 1},
				{5, 1, 2},
				{6, 1, 0},
				{16, 2, 1},
				{18, 2, 62},
				{20, 4, 2},
				{52, 2, 63},
				{54, 2, 55},
				{56, 2, 0},
				{56, 2, 9},
				{32, 8, UINT64_MAX},
				{32, 8, 32},
				{68, 4, 8},
				{68, 4, 4},
				{96, 8, 513},
				{104, 8, 511},
				{72, 8, UINT64_MAX},
				{80, 8, UINT64_MAX - 255},
				{80, 8, UINT64_C(1) << 48},
				{112, 8, 3},
				{80, 8, 0x40001},
				{104, 8, (uint64_t)(C64_IMAGE_PAGES + 1u) * C64_PAGE_SIZE},
				{24, 8, 0x40200},
				{24, 8, 0x40101},
				{64, 4, 0}};
	for (size_t i = 0; i < C64_COUNT(bad); ++i) {
		memcpy(raw, original, sizeof(raw));
		uint8_t *p = raw + bad[i].pos;
		for (unsigned j = 0; j < bad[i].width; ++j)
			p[j] = (uint8_t)(bad[i].value >> (8 * j));
		C64_CHECK(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &elf) == C64_ERR_FORMAT);
		C64_CHECK(!elf.count && !elf.loads);
	}
	original[16] = 3;
	C64_CHECK(c64_elf_parse((c64_byte_span){original, sizeof(raw)}, UINT64_MAX, &elf) ==
				C64_ERR_FORMAT);
}

static void headers_in_memory(void) {
	c64_test_begin("declared program-header address must identify the readable on-disk table");
	uint8_t raw[512] = {0};
	c64_test_elf_header(raw, 2, 0x40100, 3);
	c64_test_phdr(raw + 64, 6, 4, 64, 0x40040, 168, 168, 8);
	c64_test_phdr(raw + 120, 1, 5, 0, 0x40000, 512, 512, 4096);
	c64_elf elf;
	c64_byte_span file = {raw, sizeof(raw)};
	C64_REQUIRE(c64_elf_parse(file, 0, &elf) == C64_OK);
	C64_CHECK(elf.phdr == 0x40040);
	c64_elf_destroy(&elf);
	memcpy(raw + 176, raw + 64, 56);
	C64_CHECK(c64_elf_parse(file, 0, &elf) == C64_ERR_FORMAT);
	memset(raw + 176, 0, 56);
	c64_store_le64(raw + 80, 0x40100);
	C64_CHECK(c64_elf_parse(file, 0, &elf) == C64_ERR_FORMAT);
	c64_store_le64(raw + 80, 0x40040);
	raw[124] = 1;
	C64_CHECK(c64_elf_parse(file, 0, &elf) == C64_ERR_FORMAT);
	raw[124] = 5;
	raw[96] = 56;
	C64_CHECK(c64_elf_parse(file, 0, &elf) == C64_ERR_FORMAT);
}

static void boundaries(void) {
	c64_test_begin("ELF shared boundary page, zero BSS, legal page zero and atomic install");
	uint8_t raw[512] = {0};
	c64_test_elf_header(raw, 2, 0, 2);
	c64_test_phdr(raw + 64, 1, 5, 256, 0, 4, 208, 1);
	c64_test_phdr(raw + 120, 1, 6, 320, 208, 4, 4000, 1);
	c64_store_le32(raw + 256, 0xd503201f);
	c64_store_le32(raw + 320, 0x89abcdef);
	c64_elf elf;
	c64_byte_span file = {raw, sizeof(raw)};
	raw[120 + 16] = 207;
	C64_CHECK(c64_elf_parse(file, 0, &elf) == C64_ERR_FORMAT);
	raw[120 + 16] = 208;
	C64_REQUIRE(c64_elf_parse(file, 0, &elf) == C64_OK);
	C64_CHECK(elf.pages == 2 && elf.phdr == 0 && elf.end == 8192);
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	c64_image_info info;
	C64_REQUIRE(c64_vm_map(vm, (c64_guest_range){{4096}, {4096}}, 3) == C64_OK);
	uint64_t epoch = vm->mapping_epoch;
	C64_CHECK(c64_elf_map(vm, &elf, nullptr, &info) != C64_OK);
	C64_CHECK(vm->mapping_epoch == epoch && vm->count == 1 && !c64_vm_page_generation(vm, 0));
	C64_REQUIRE(c64_vm_unmap(vm, (c64_guest_range){{4096}, {4096}}) == C64_OK);
	C64_REQUIRE(c64_elf_map(vm, &elf, nullptr, &info) == C64_OK);
	uint32_t insn;
	uint8_t bytes[8192] = {0};
	C64_CHECK(c64_vm_fetch(vm, 0, &insn, nullptr) == C64_OK && insn == 0xd503201f);
	C64_CHECK(c64_vm_fetch(vm, 4096, &insn, nullptr) == C64_ERR_PERMISSION);
	C64_CHECK(c64_vm_read(vm, 0, bytes, sizeof(bytes), nullptr) == C64_OK);
	C64_CHECK(c64_load_le32(bytes + 208) == 0x89abcdef && bytes[207] == 0);
	bool zero = true;
	for (size_t i = 212; i < sizeof(bytes); ++i)
		if (bytes[i])
			zero = false;
	C64_CHECK(zero);
	C64_CHECK(c64_vm_write(vm, 200, "w", 1, nullptr) == C64_OK);
	C64_CHECK(info.pc == 0 && info.phdr == 0 && info.heap == 8192);
	c64_vm_destroy(vm);
	c64_elf_destroy(&elf);
}

static void dynamic(void) {
	c64_test_begin("PIE interpreter pairing, bounded path and distinct entry and heap addresses");
	uint8_t raw[512] = {0}, linker[192] = {0};
	c64_test_elf_header(raw, 3, 256, 3);
	c64_test_phdr(raw + 64, 1, 5, 0, 0, 512, 4096, 4096);
	c64_test_phdr(raw + 120, 3, 4, 300, 300, 7, 7, 1);
	memcpy(raw + 300, "/ld.so", 7);
	c64_test_elf_header(linker, 3, 128, 1);
	c64_test_phdr(linker + 64, 1, 5, 0, 0, 192, 192, 1);
	c64_byte_span file = {raw, sizeof(raw)};
	c64_elf exe, ld;
	C64_REQUIRE(c64_elf_parse((c64_byte_span){linker, sizeof(linker)}, C64_INTERP_BASE, &ld) ==
				C64_OK);
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	c64_image_info info;
	C64_REQUIRE(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_OK);
	C64_CHECK(c64_elf_map(vm, &exe, nullptr, &info) != C64_OK);
	C64_CHECK(c64_elf_map(vm, &exe, &exe, &info) != C64_OK);
	ld.type = 2;
	C64_CHECK(c64_elf_map(vm, &exe, &ld, &info) != C64_OK);
	ld.type = 3;
	ld.loads[0].address = C64_PIE_BASE;
	C64_CHECK(c64_elf_map(vm, &exe, &ld, &info) != C64_OK && vm->count == 0);
	ld.loads[0].address = C64_INTERP_BASE;
	C64_REQUIRE(c64_elf_map(vm, &exe, &ld, &info) == C64_OK);
	C64_CHECK(info.entry == C64_PIE_BASE + 256 && info.pc == C64_INTERP_BASE + 128);
	C64_CHECK(info.base == C64_INTERP_BASE && info.phdr == C64_PIE_BASE + 64 && info.phnum == 3 &&
				info.heap == C64_PIE_BASE + 4096);
	c64_vm_destroy(vm);
	c64_elf_destroy(&exe);
	memcpy(raw + 176, raw + 120, 56);
	C64_CHECK(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_ERR_FORMAT);
	memset(raw + 176, 0, 56);
	raw[306] = 'x';
	C64_CHECK(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_ERR_FORMAT);
	raw[306] = 0;
	raw[300] = 0;
	C64_CHECK(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_ERR_FORMAT);
	raw[300] = '/';
	/* patchelf --set-interpreter leaves trailing bytes after the first NUL. */
	raw[302] = 0;
	C64_REQUIRE(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_OK);
	C64_CHECK(strcmp(exe.interpreter, "/l") == 0);
	c64_elf_destroy(&exe);
	raw[302] = 'd';
	/* appimage-builder uses a relative PT_INTERP resolved against cwd in desktop mode. */
	raw[300] = 'r';
	C64_REQUIRE(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_OK);
	C64_CHECK(strcmp(exe.interpreter, "rld.so") == 0);
	c64_elf_destroy(&exe);
	raw[300] = '/';
	c64_store_le64(raw + 128, UINT64_MAX - 2);
	C64_CHECK(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_ERR_FORMAT);
	c64_test_phdr(raw + 120, 3, 4, 300, 300, 7, 7, 1);
	c64_test_phdr(raw + 64, 1, 5, 256, 256, 128, 256, 1);
	C64_CHECK(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_ERR_FORMAT);
	c64_test_phdr(raw + 120, 2, 4, 320, 320, 32, 32, 8);
	c64_store_le64(raw + 320, 1);
	C64_REQUIRE(c64_elf_parse(file, C64_PIE_BASE, &exe) == C64_OK);
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_CHECK(c64_elf_map(vm, &exe, nullptr, &info) == C64_ERR_FORMAT && vm->count == 0);
	c64_vm_destroy(vm);
	c64_elf_destroy(&exe);
	c64_elf_destroy(&ld);
}

static void initial_stack(void) {
	c64_test_begin("golden 416-byte stack vector, pointers, padding, raw arguments and auxv");
	const uint64_t top = UINT64_C(0x1fffff000);
	c64_image_info info = {.entry = 0x40000100, .phdr = 0x40000040, .phnum = 7, .base = 0x60000000};
	const uint8_t arg[] = {'A', 255};
	c64_byte_span args[] = {{(const uint8_t *)"prog", 4}, {arg, 2}};
	c64_byte_span env[] = {{(const uint8_t *)"K=V", 3}};
	const uint8_t random[16] = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
	uint64_t sp = 1, random_ptr = 1;
	c64_vm *vm;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_CHECK(c64_elf_stack(vm, &info, args, 0, env, 1, random, &sp, &random_ptr) != C64_OK);
	C64_CHECK(c64_elf_stack(vm, &info, args, SIZE_MAX, env, 1, random, &sp, &random_ptr) != C64_OK);
	const c64_byte_span embedded = {(const uint8_t *)"a\0b", 3}, huge = {arg, C64_STACK_SIZE};
	C64_CHECK(c64_elf_stack(vm, &info, args, 2, &embedded, 1, random, &sp, &random_ptr) ==
				C64_ERR_ARGUMENT);
	C64_CHECK(c64_elf_stack(vm, &info, &huge, 1, nullptr, 0, random, &sp, &random_ptr) != C64_OK);
	C64_CHECK(vm->count == 0 && sp == 1 && random_ptr == 1);
	C64_REQUIRE(c64_elf_stack(vm, &info, args, 2, env, 1, random, &sp, &random_ptr) == C64_OK);
	const uint64_t words[] = {
		2,  top - 8, top - 3, 0,          top - 12, 0,       3,  0x40000040, 4,  56, 5,  7,
		6,  4096,    7,       0x60000000, 8,        0,       9,  0x40000100, 11, 0,  12, 0,
		13, 0,       14,      0,          16,       UINT64_C(0x2f52f9fb), 17, 100, 23, 0, 25, top - 36,
		26, UINT64_C(0x180000017382), 15, top - 20, 31, top - 8, 33, 0, 0, 0};
	uint8_t golden[416] = {0}, actual[416];
	for (size_t i = 0; i < C64_COUNT(words); ++i)
		c64_store_le64(golden + 8 * i, words[i]);
	memcpy(golden + 380, random, 16);
	memcpy(golden + 396, "aarch64\0K=V\0prog\0A\xff", 20);
	C64_CHECK(sp == top - sizeof(actual) && random_ptr == top - 36);
	C64_REQUIRE(c64_vm_read(vm, sp, actual, sizeof(actual), nullptr) == C64_OK);
	C64_CHECK(!memcmp(golden, actual, sizeof(actual)));
	C64_CHECK(vm->count == C64_STACK_SIZE / C64_PAGE_SIZE && vm->pages[0]->permissions == 3);
	const uint64_t bottom = top - 8u * 1024u * 1024u;
	C64_CHECK(c64_vm_write(vm, bottom, arg, sizeof(arg), nullptr) == C64_OK);
	C64_CHECK(c64_vm_write(vm, bottom - 1, arg, 1, nullptr) != C64_OK);
	uint64_t epoch = vm->mapping_epoch;
	C64_CHECK(c64_elf_stack(vm, &info, args, 2, env, 1, random, &sp, &random_ptr) != C64_OK);
	C64_CHECK(vm->mapping_epoch == epoch);
	c64_vm_destroy(vm);
}

static void discovery(void) {
	c64_test_begin("bounded, rebased symbol, CIE/FDE and stripped unwind-header discovery");
	uint8_t raw[1024] = {0};
	c64_test_elf_header(raw, 3, 256, 2);
	c64_test_phdr(raw + 64, 1, 5, 0, 0, 1024, 4096, 4096);
	c64_test_phdr(raw + 120, 0x6474e550, 4, 384, 384, 20, 20, 4);
	memcpy(raw + 384, "\1\33\3\73", 4);
	c64_store_le32(raw + 392, 1);
	c64_store_le32(raw + 396, (uint32_t)(288 - 384));
	c64_store_le64(raw + 40, 640);
	c64_store_le16(raw + 58, 64);
	c64_store_le16(raw + 60, 4);
	c64_store_le16(raw + 62, 1);
	uint8_t *names = raw + 704, *sym = raw + 768, *unwind = raw + 832;
	c64_store_le32(names + 4, 3);
	c64_store_le64(names + 24, 424);
	c64_store_le64(names + 32, 11);
	memcpy(raw + 424, "\0.eh_frame", 11);
	c64_store_le32(sym + 4, 2);
	c64_store_le64(sym + 24, 448);
	c64_store_le64(sym + 32, 48);
	c64_store_le64(sym + 56, 24);
	raw[452] = 2;
	c64_store_le16(raw + 454, 1);
	c64_store_le64(raw + 456, 272);
	raw[476] = 10;
	c64_store_le16(raw + 478, 1);
	c64_store_le64(raw + 480, 2048); /* Executable zero-fill has no candidate bytes. */
	c64_store_le32(unwind, 1);
	c64_store_le32(unwind + 4, 1);
	c64_store_le64(unwind + 16, 512);
	c64_store_le64(unwind + 24, 512);
	c64_store_le64(unwind + 32, 33);
	const uint8_t cie[] = {13, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'R', 0, 4, 0x78, 30, 1, 0x1b};
	memcpy(raw + 512, cie, sizeof(cie));
	c64_store_le32(raw + 529, 12);
	c64_store_le32(raw + 533, 21);
	c64_store_le32(raw + 537, (uint32_t)(280 - 537));
	c64_store_le32(raw + 541, 24);
	c64_elf elf;
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, C64_PIE_BASE, &elf) == C64_OK);
	c64_functions functions = {0};
	c64_elf_functions(&elf, &functions);
	const uint64_t expected[] = {0x40000100, 0x40000110, 0x40000118, 0x40000120};
	C64_CHECK(functions.count == 4 && !memcmp(expected, functions.addresses, sizeof(expected)));
	c64_store_le64(raw + 40, UINT64_MAX);
	functions.count = 0;
	c64_elf_functions(&elf, &functions);
	C64_CHECK(functions.count == 2 && functions.addresses[1] == C64_PIE_BASE + 288);
	for (size_t n = 0; n < 33; ++n) {
		functions.count = 0;
		c64_elf_unwind(&elf, &functions, (c64_byte_span){raw + 512, n}, 512, false);
		C64_CHECK(functions.count == 0);
	}
	c64_elf_destroy(&elf);
}

static void large_images(void) {
	c64_test_begin("large ELF images (up to 4 GiB), dynamic interp/mmap layout, lazy BSS and RO files");
	uint8_t raw[512] = {0}, linker[192] = {0};
	c64_test_elf_header(raw, 2, 0x400100, 1);
	c64_test_phdr(raw + 64, 1, 5, 0, 0x400000, 512, UINT64_C(80106) * C64_PAGE_SIZE, 0x10000);
	c64_elf elf;
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &elf) == C64_OK);
	C64_CHECK(elf.pages == 80106u);
	c64_elf_destroy(&elf);
	c64_test_phdr(raw + 64, 1, 5, 0, 0x400000, 512, (uint64_t)C64_IMAGE_PAGES * C64_PAGE_SIZE,
				0x10000);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &elf) == C64_OK);
	C64_CHECK(elf.pages == C64_IMAGE_PAGES);
	c64_elf_destroy(&elf);
	c64_test_phdr(raw + 64, 1, 5, 0, 0x400000, 512, (uint64_t)(C64_IMAGE_PAGES + 1u) * C64_PAGE_SIZE,
				0x10000);
	C64_CHECK(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &elf) == C64_ERR_FORMAT);

	/* Dynamic interp and mmap_base relocation for large PIE (>512 MiB / 3 GiB)
		and high ET_EXEC near vDSO/stack. */
	c64_test_elf_header(linker, 3, 128, 1);
	c64_test_phdr(linker + 64, 1, 5, 0, 0, sizeof(linker), sizeof(linker), 1);
	memset(raw, 0, sizeof(raw));
	c64_test_elf_header(raw, 3, 256, 3);
	c64_test_phdr(raw + 64, 1, 5, 0, 0, sizeof(raw), C64_PAGE_SIZE, C64_PAGE_SIZE);
	c64_test_phdr(raw + 120, 1, 6, 0, UINT64_C(600) << 20, 0, C64_PAGE_SIZE, C64_PAGE_SIZE);
	c64_test_phdr(raw + 176, 3, 4, 300, 300, 7, 7, 1);
	memcpy(raw + 300, "/ld.so", 7);
	c64_elf exe = {0}, ld = {0};
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, C64_PIE_BASE, &exe) == C64_OK);
	uint64_t ibias = c64_elf_interp_bias(&exe);
	C64_CHECK(ibias > exe.end && ibias < C64_VDSO_BASE && (ibias & ((UINT64_C(2) << 20) - 1u)) == 0);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){linker, sizeof(linker)}, ibias, &ld) == C64_OK);
	c64_vm *vm = nullptr;
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	c64_image_info info = {0};
	C64_REQUIRE(c64_elf_map(vm, &exe, &ld, &info) == C64_OK);
	C64_CHECK(info.base == ibias && info.pc == ibias + 128 && info.mmap_base == C64_MMAP_BASE);
	c64_vm_destroy(vm);
	c64_elf_destroy(&ld);
	c64_elf_destroy(&exe);

	/* 3 GiB PIE span: relocates both interp and mmap_base above main->end. */
	c64_test_phdr(raw + 120, 1, 6, 0, UINT64_C(3) << 30, 0, C64_PAGE_SIZE, C64_PAGE_SIZE);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, C64_PIE_BASE, &exe) == C64_OK);
	ibias = c64_elf_interp_bias(&exe);
	C64_CHECK(ibias >= exe.end + (UINT64_C(64) << 20) && ibias < C64_VDSO_BASE);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){linker, sizeof(linker)}, ibias, &ld) == C64_OK);
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_elf_map(vm, &exe, &ld, &info) == C64_OK);
	C64_CHECK(info.base == ibias && info.mmap_base >= ld.end && info.mmap_base < C64_VDSO_BASE);
	c64_vm_destroy(vm);
	c64_elf_destroy(&ld);
	c64_elf_destroy(&exe);

	/* ET_EXEC extending close to C64_VDSO_BASE skips above C64_STACK_TOP. */
	memset(raw, 0, sizeof(raw));
	c64_test_elf_header(raw, 2, 0x400100, 3);
	c64_test_phdr(raw + 64, 1, 5, 0, 0x400000, sizeof(raw), C64_PAGE_SIZE, C64_PAGE_SIZE);
	c64_test_phdr(raw + 120, 1, 6, 0, C64_INTERP_BASE, 0, C64_PAGE_SIZE, C64_PAGE_SIZE);
	c64_test_phdr(raw + 176, 1, 6, 0, C64_VDSO_BASE - (UINT64_C(32) << 20), 0, C64_PAGE_SIZE,
				C64_PAGE_SIZE);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &exe) == C64_OK);
	ibias = c64_elf_interp_bias(&exe);
	uint64_t mbase = c64_elf_mmap_base(exe.end, ibias + C64_PAGE_SIZE);
	C64_CHECK(ibias > C64_STACK_TOP && mbase > C64_STACK_TOP);
	c64_elf_destroy(&exe);

	/* Lazy slim-zero BSS pages + shared boundary promotion. */
	memset(raw, 0, sizeof(raw));
	c64_test_elf_header(raw, 2, 0x400100, 3);
	c64_test_phdr(raw + 64, 1, 5, 0, 0x400000, sizeof(raw), C64_PAGE_SIZE, 1);
	c64_test_phdr(raw + 120, 1, 6, 256, 0x410000, 4, (UINT64_C(64) << 20) + 128u, 1);
	c64_test_phdr(raw + 176, 1, 4, 260, 0x410000 + (UINT64_C(64) << 20) + 128u, 4, 4, 1);
	c64_store_le32(raw + 256, 0x11223344u);
	c64_store_le32(raw + 260, 0x55667788u);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){raw, sizeof(raw)}, 0, &exe) == C64_OK);
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_elf_map(vm, &exe, nullptr, &info) == C64_OK);
	c64_page *bss_mid = c64_translate_page(vm, (0x410000 + (UINT64_C(32) << 20)) / C64_PAGE_SIZE);
	c64_page *bss_adj = c64_translate_page(vm, (0x410000 + (UINT64_C(32) << 20)) / C64_PAGE_SIZE + 1);
	C64_REQUIRE(bss_mid != nullptr && bss_adj != nullptr);
	C64_CHECK(bss_mid->direct_only && bss_mid->zero_clean && !bss_mid->shared_host);
	uint32_t word = 1u;
	C64_CHECK(c64_vm_read(vm, 0x410000 + (UINT64_C(32) << 20), &word, sizeof(word), nullptr) ==
				C64_OK &&
			word == 0u);
	const uint32_t marker = 0xdeadbeefu;
	C64_CHECK(c64_vm_write(vm, 0x410000 + (UINT64_C(32) << 20), &marker, sizeof(marker), nullptr) ==
			C64_OK);
	C64_CHECK(c64_vm_read(vm, 0x410000 + (UINT64_C(32) << 20), &word, sizeof(word), nullptr) ==
				C64_OK &&
			word == marker);
	C64_CHECK(bss_mid->heap_data && !bss_adj->shared_host && bss_adj->zero_clean);
	C64_CHECK(c64_vm_read(vm, 0x410000 + (UINT64_C(64) << 20) + 128u, &word, sizeof(word), nullptr) ==
				C64_OK &&
			word == 0x55667788u);
	c64_vm_destroy(vm);
	c64_elf_destroy(&exe);

	enum { SEG_COUNT = 12 };
	size_t img_size = SEG_COUNT * C64_PAGE_SIZE;
	uint8_t *img = calloc(1, img_size);
	C64_REQUIRE(img != nullptr);
	c64_test_elf_header(img, 2, 0x200100, SEG_COUNT);
	for (unsigned i = 0; i < SEG_COUNT; ++i) {
		uint64_t off = (uint64_t)i * C64_PAGE_SIZE;
		uint64_t va = UINT64_C(0x200000) + (uint64_t)i * 0x10000u + off;
		c64_test_phdr(img + 64 + i * 56, 1, i == 0 ? 5u : 4u, off, va, C64_PAGE_SIZE, C64_PAGE_SIZE,
					0x10000);
	}
	FILE *fp = tmpfile();
	C64_REQUIRE(fp != nullptr);
	C64_REQUIRE(fwrite(img, 1, img_size, fp) == img_size && fflush(fp) == 0);
	C64_REQUIRE(c64_elf_parse((c64_byte_span){img, img_size}, 0, &elf) == C64_OK);
	C64_REQUIRE(c64_vm_create(48, &vm) == C64_OK);
	C64_REQUIRE(c64_elf_map_fd(vm, &elf, fileno(fp), nullptr, -1, &info) == C64_OK);
	unsigned priv_segs = 0;
	for (unsigned i = 0; i < SEG_COUNT; ++i) {
		uint64_t off = (uint64_t)i * C64_PAGE_SIZE;
		uint64_t va = UINT64_C(0x200000) + (uint64_t)i * 0x10000u + off;
		c64_page *pg = c64_translate_page(vm, va / C64_PAGE_SIZE);
		if (pg && pg->private_file && pg->shared_host)
			++priv_segs;
	}
	C64_CHECK(priv_segs == SEG_COUNT);
	c64_direct_open(vm, C64_VA_AUTO);
	if (vm->direct.mapping) {
		unsigned borrowed_segs = 0;
		for (unsigned i = 0; i < SEG_COUNT; ++i) {
			uint64_t off = (uint64_t)i * C64_PAGE_SIZE;
			uint64_t va = UINT64_C(0x200000) + (uint64_t)i * 0x10000u + off;
			c64_page *pg = c64_translate_page(vm, va / C64_PAGE_SIZE);
			if (pg && pg->private_file && pg->direct_borrowed)
				++borrowed_segs;
		}
		C64_CHECK(borrowed_segs == SEG_COUNT);
	}
	c64_vm_destroy(vm);
	c64_elf_destroy(&elf);
	fclose(fp);
	free(img);
}

void c64_test_elf(void) {
	rejected();
	headers_in_memory();
	boundaries();
	dynamic();
	initial_stack();
	discovery();
	large_images();
}
