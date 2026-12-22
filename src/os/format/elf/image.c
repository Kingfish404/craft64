#include "os/format/elf/elf.h"
#include "core/base/endian.h"
#include <stdlib.h>
#include <string.h>

static void elf_check_custom_malloc(c64_vm *vm, c64_byte_span file) {
	if (!vm || !file.data || file.size < 64u || vm->custom_malloc)
		return;
	const uint8_t *b = file.data;
	uint64_t shoff = c64_load_le64(b + 40);
	unsigned shent = c64_load_le16(b + 58), shnum = c64_load_le16(b + 60);
	if (!shoff || shent < 64u || !shnum || shnum > 4096u || shoff > file.size ||
		(uint64_t)shent * shnum > file.size - shoff)
		return;
	for (unsigned i = 0; i < shnum; ++i) {
		const uint8_t *sh = b + shoff + (size_t)i * shent;
		if (c64_load_le32(sh + 4) != 11u) /* SHT_DYNSYM */
			continue;
		uint32_t link = c64_load_le32(sh + 40);
		uint64_t soff = c64_load_le64(sh + 24), ssz = c64_load_le64(sh + 32),
				sent = c64_load_le64(sh + 56);
		if (link >= shnum || sent < 24u || soff > file.size || ssz > file.size - soff)
			return;
		const uint8_t *lsh = b + shoff + (size_t)link * shent;
		if (c64_load_le32(lsh + 4) != 3u)
			return;
		uint64_t troff = c64_load_le64(lsh + 24), trsz = c64_load_le64(lsh + 32);
		if (troff > file.size || trsz > file.size - troff)
			return;
		const char *strs = (const char *)(b + troff);
		for (uint64_t off = 0; off + sent <= ssz; off += sent) {
			const uint8_t *sym = b + soff + off;
			uint16_t shndx = c64_load_le16(sym + 6);
			uint8_t info = sym[4];
			unsigned bind = info >> 4, type = info & 15u;
			uint32_t name = c64_load_le32(sym);
			if (!shndx || (bind != 1u && bind != 2u) || (type != 2u && type != 10u) ||
				name >= trsz)
				continue;
			size_t rem = (size_t)(trsz - name);
			const char *nm = strs + name;
			if ((rem > 6 && !strncmp(nm, "malloc", 7)) ||
				(rem > 4 && !strncmp(nm, "free", 5)) ||
				(rem > 6 && !strncmp(nm, "calloc", 7)) ||
				(rem > 7 && !strncmp(nm, "realloc", 8)) ||
				(rem > 5 && !strncmp(nm, "_Znwm", 6)) ||
				(rem > 6 && !strncmp(nm, "_ZdlPv", 7))) {
				vm->custom_malloc = true;
				return;
			}
		}
		return;
	}
}

static bool elf_seg_ro_eligible(const c64_elf *elf, size_t idx, int fd) {
	if (fd < 0)
		return false;
	const c64_file_segment *s = &elf->loads[idx];
	if ((s->permissions & (C64_PERM_READ | C64_PERM_WRITE)) != C64_PERM_READ || !s->filesz ||
		s->filesz != s->memsz || (s->address & (C64_PAGE_SIZE - 1u)) != (s->offset & (C64_PAGE_SIZE - 1u)))
		return false;
	uint64_t p_start = s->address & ~UINT64_C(4095);
	uint64_t p_end = (s->address + s->memsz + 4095u) & ~UINT64_C(4095);
	if (p_start < C64_APERTURE_HEAD || p_end <= p_start || p_end > C64_APERTURE)
		return false;
	for (size_t k = 0; k < elf->count; ++k) {
		if (k == idx)
			continue;
		uint64_t os = elf->loads[k].address & ~UINT64_C(4095);
		uint64_t oe = (elf->loads[k].address + elf->loads[k].memsz + 4095u) & ~UINT64_C(4095);
		if (p_start < oe && os < p_end)
			return false;
	}
	return true;
}

static c64_status elf_map_one(c64_vm *vm, const c64_elf *elf, int fd) {
	c64_file_segment *rem = nullptr;
	size_t rem_count = 0;
	size_t rem_pages = 0;
	c64_status st = C64_OK;
	for (size_t i = 0; i < elf->count; ++i) {
		const c64_file_segment *s = &elf->loads[i];
		if (elf_seg_ro_eligible(elf, i, fd)) {
			uint64_t p_start = s->address & ~UINT64_C(4095);
			uint64_t p_end = (s->address + s->memsz + 4095u) & ~UINT64_C(4095);
			uint64_t f_start = s->offset & ~UINT64_C(4095);
			c64_status mst = c64_vm_map_private_file(
				vm, (c64_guest_range){{p_start}, {p_end - p_start}}, s->permissions, fd, f_start,
				false);
			if (mst == C64_OK)
				continue;
			if (mst != C64_ERR_UNSUPPORTED) {
				free(rem);
				return mst;
			}
		}
		if (!rem) {
			rem = malloc(elf->count * sizeof(*rem));
			if (!rem)
				return C64_ERR_NOMEM;
		}
		rem[rem_count++] = *s;
		uint64_t p_start = s->address & ~UINT64_C(4095);
		uint64_t p_end = (s->address + s->memsz + 4095u) & ~UINT64_C(4095);
		rem_pages += (size_t)((p_end - p_start) / C64_PAGE_SIZE);
	}
	if (rem_count) {
		c64_vm *staged = nullptr;
		if (rem_pages > elf->pages)
			rem_pages = elf->pages;
		st = c64_vm_stage_file(48, elf->file, rem, rem_count, rem_pages ? rem_pages : 1u, &staged);
		if (st == C64_OK)
			st = c64_vm_install(vm, staged, false);
		c64_vm_destroy(staged);
	}
	free(rem);
	return st;
}

c64_status c64_elf_map_fd(c64_vm *vm, const c64_elf *main, int main_fd, const c64_elf *interp,
						int interp_fd, c64_image_info *out) {
	if (!vm || !main || !out || !main->count)
		return C64_ERR_ARGUMENT;
	elf_check_custom_malloc(vm, main->file);
	if ((main->interpreter != nullptr) != (interp != nullptr) ||
		(main->needs_libraries && !interp) ||
		(interp && (interp->type != 3 || interp->interpreter || !interp->count ||
					interp->pages > C64_IMAGE_PAGES - main->pages)))
		return C64_ERR_FORMAT;
	if (main_fd < 0 && interp_fd < 0) {
		c64_vm *staged = nullptr, *linker = nullptr;
		c64_status st =
			c64_vm_stage_file(48, main->file, main->loads, main->count, main->pages, &staged);
		if (st == C64_OK && interp) {
			st = c64_vm_stage_file(48, interp->file, interp->loads, interp->count, interp->pages,
									&linker);
			if (st == C64_OK)
				st = c64_vm_install(staged, linker, false);
		}
		if (st == C64_OK)
			st = c64_vm_install(vm, staged, false);
		c64_vm_destroy(linker);
		c64_vm_destroy(staged);
		if (st == C64_OK)
			*out = (c64_image_info){.pc = interp ? interp->entry : main->entry,
									.entry = main->entry,
									.base = interp ? interp->bias : 0,
									.phdr = main->phdr,
									.heap = main->end,
									.mmap_base = c64_elf_mmap_base(main->end, interp ? interp->end : 0),
									.phnum = main->phnum,
									.stack_exec = main->stack_exec};
		return st;
	}
	c64_status st = elf_map_one(vm, main, main_fd);
	if (st == C64_OK && interp)
		st = elf_map_one(vm, interp, interp_fd);
	if (st == C64_OK)
		*out = (c64_image_info){.pc = interp ? interp->entry : main->entry,
								.entry = main->entry,
								.base = interp ? interp->bias : 0,
								.phdr = main->phdr,
								.heap = main->end,
								.mmap_base = c64_elf_mmap_base(main->end, interp ? interp->end : 0),
								.phnum = main->phnum,
								.stack_exec = main->stack_exec};
	return st;
}

c64_status c64_elf_map(c64_vm *vm, const c64_elf *main, const c64_elf *interp,
						c64_image_info *out) {
	return c64_elf_map_fd(vm, main, -1, interp, -1, out);
}
