#include "os/format/macho/macho.h"
#include "core/base/checked.h"
#include "core/base/endian.h"
#include "core/vm/vm.h"
#include <stdlib.h>
#include <string.h>

static unsigned macho_prot(uint32_t p) {
	unsigned out = 0;
	if (p & 1u)
		out |= C64_PERM_READ;
	if (p & 2u)
		out |= C64_PERM_WRITE;
	if (p & 4u)
		out |= C64_PERM_EXEC;
	return out;
}

static const c64_macho_hooks *default_macho_hooks;

void c64_macho_set_default_hooks(const c64_macho_hooks *hooks) {
	__atomic_store_n(&default_macho_hooks, hooks, __ATOMIC_RELEASE);
}

static c64_status apply_chained_fixups(c64_vm *staged, const c64_macho_plan *plan,
										uint64_t text_base, const c64_macho_hooks *hooks) {
	if (!plan->has_chained_fixups || plan->fixups_size < 28u)
		return C64_OK;
	const uint8_t *base = plan->slice.data + plan->fixups_off;
	uint32_t fsz = plan->fixups_size;
	uint32_t starts_off = c64_load_le32(base + 4);
	uint32_t imports_off = c64_load_le32(base + 8);
	uint32_t syms_off = c64_load_le32(base + 12);
	uint32_t imports_count = c64_load_le32(base + 16);
	uint32_t imports_fmt = c64_load_le32(base + 20);
	if (!starts_off)
		return C64_OK;

	uint64_t *import_addrs = nullptr;
	int64_t *import_addends = nullptr;
	if (imports_count > 0) {
		import_addrs = calloc(imports_count, sizeof(uint64_t));
		import_addends = calloc(imports_count, sizeof(int64_t));
		if (!import_addrs || !import_addends) {
			free(import_addrs);
			free(import_addends);
			return C64_ERR_NOMEM;
		}
		for (uint32_t i = 0; i < imports_count; ++i) {
			uint32_t name_off = 0;
			int64_t addend = 0;
			if (imports_fmt == 1u) {
				uint32_t w = c64_load_le32(base + imports_off + i * 4u);
				name_off = w >> 9;
			} else if (imports_fmt == 2u) {
				uint32_t w = c64_load_le32(base + imports_off + i * 8u);
				name_off = w >> 9;
				addend = (int32_t)c64_load_le32(base + imports_off + i * 8u + 4u);
			} else {
				uint64_t w = c64_load_le64(base + imports_off + i * 16u);
				name_off = (uint32_t)((w >> 32) & 0xffffffffu);
				addend = (int64_t)c64_load_le64(base + imports_off + i * 16u + 8u);
			}
			if (syms_off + name_off >= fsz) {
				free(import_addrs);
				free(import_addends);
				return C64_ERR_FORMAT;
			}
			const char *sym = (const char *)(base + syms_off + name_off);
			size_t max_len = (size_t)(fsz - (syms_off + name_off));
			if (strnlen(sym, max_len) == max_len) {
				free(import_addrs);
				free(import_addends);
				return C64_ERR_FORMAT;
			}
			uint64_t bound = 0;
			c64_status bst = hooks->bind_symbol(staged, sym, &bound);
			if (bst != C64_OK) {
				free(import_addrs);
				free(import_addends);
				return bst;
			}
			import_addrs[i] = bound;
			import_addends[i] = addend;
		}
	}

	c64_status st = C64_OK;
	uint32_t seg_count = c64_load_le32(base + starts_off);
	for (uint32_t si = 0; si < seg_count && st == C64_OK; ++si) {
		uint32_t seg_rel = c64_load_le32(base + starts_off + 4u + si * 4u);
		if (!seg_rel)
			continue;
		if ((uint64_t)starts_off + seg_rel + 22u > fsz) {
			st = C64_ERR_FORMAT;
			break;
		}
		const uint8_t *sp = base + starts_off + seg_rel;
		uint16_t page_size = c64_load_le16(sp + 4);
		uint16_t ptr_fmt = c64_load_le16(sp + 6);
		uint64_t seg_off = c64_load_le64(sp + 8);
		uint16_t page_count = c64_load_le16(sp + 20);
		if (!page_size || (uint64_t)starts_off + seg_rel + 22u + (uint64_t)page_count * 2u > fsz) {
			st = C64_ERR_FORMAT;
			break;
		}
		uint64_t stride = (ptr_fmt == 1u) ? 8u : 4u;
		for (uint16_t pi = 0; pi < page_count && st == C64_OK; ++pi) {
			uint16_t pstart = c64_load_le16(sp + 22u + (size_t)pi * 2u);
			if (pstart == 0xffffu)
				continue;
			uint64_t cur_va = text_base + seg_off + (uint64_t)pi * page_size + pstart;
			for (unsigned steps = 0; steps < 65536u; ++steps) {
				uint8_t raw_bytes[8];
				if (c64_vm_read(staged, cur_va, raw_bytes, 8, nullptr) != C64_OK) {
					st = C64_ERR_FORMAT;
					break;
				}
				uint64_t raw = c64_load_le64(raw_bytes);
				uint64_t next = 0;
				uint64_t patched = 0;
				if (ptr_fmt == 2u || ptr_fmt == 6u) {
					/* DYLD_CHAINED_PTR_64 / DYLD_CHAINED_PTR_64_OFFSET */
					bool bind = (raw >> 63) != 0;
					next = (raw >> 51) & 0xfffu;
					if (bind) {
						uint32_t ord = (uint32_t)(raw & 0xffffffu);
						int64_t add = (int8_t)((raw >> 24) & 0xffu);
						if (ord >= imports_count) {
							st = C64_ERR_FORMAT;
							break;
						}
						patched = (uint64_t)((int64_t)import_addrs[ord] + import_addends[ord] + add);
					} else {
						uint64_t target = raw & UINT64_C(0xfffffffff);
						uint64_t high8 = (raw >> 36) & 0xffu;
						patched = (ptr_fmt == 6u ? (text_base + target) : target) | (high8 << 56);
					}
				} else if (ptr_fmt == 1u || ptr_fmt == 7u || ptr_fmt == 12u) {
					/* DYLD_CHAINED_PTR_ARM64E / USERLAND / USERLAND24 */
					bool auth = (raw >> 63) != 0;
					bool bind = ((raw >> 62) & 1u) != 0;
					next = (raw >> 51) & 0x7ffu;
					if (bind) {
						uint32_t ord =
							(ptr_fmt == 12u) ? (uint32_t)(raw & 0xffffffu) : (uint32_t)(raw & 0xffffu);
						int64_t add = 0;
						if (!auth && ptr_fmt != 12u) {
							int32_t s19 = (int32_t)((raw >> 32) & 0x7ffffu);
							if (s19 & 0x40000)
								s19 |= ~0x7ffff;
							add = s19;
						}
						if (ord >= imports_count) {
							st = C64_ERR_FORMAT;
							break;
						}
						patched = (uint64_t)((int64_t)import_addrs[ord] + import_addends[ord] + add);
					} else {
						uint64_t target =
							auth ? (raw & 0xffffffffu) : (raw & UINT64_C(0x7ffffffffff));
						uint64_t high8 = auth ? 0u : ((raw >> 43) & 0xffu);
						patched =
							((auth || ptr_fmt == 7u || ptr_fmt == 12u) ? (text_base + target) : target) |
							(high8 << 56);
					}
				} else {
					st = C64_ERR_UNSUPPORTED;
					break;
				}
				c64_store_le64(raw_bytes, patched);
				if (c64_vm_write(staged, cur_va, raw_bytes, 8, nullptr) != C64_OK) {
					st = C64_ERR_FORMAT;
					break;
				}
				if (!next)
					break;
				cur_va += next * stride;
			}
		}
	}
	free(import_addrs);
	free(import_addends);
	return st;
}

c64_status c64_macho_load_with_hooks(c64_vm *vm, c64_byte_span file, const c64_macho_hooks *hooks,
									c64_macho_info *out) {
	if (!vm || !out)
		return C64_ERR_ARGUMENT;
	c64_macho_plan plan;
	c64_status st = c64_macho_parse(file, &plan);
	if (st != C64_OK)
		return st;

	bool have_text = false;
	uint64_t text_vmaddr = 0, text_fileoff = 0, text_filesize = 0;
	for (size_t i = 0; i < plan.segment_count; ++i) {
		const c64_macho_segment *s = &plan.segments[i];
		if (s->is_text) {
			if (have_text)
				return C64_ERR_FORMAT;
			have_text = true;
			text_vmaddr = s->vmaddr;
			text_fileoff = s->fileoff;
			text_filesize = s->filesize;
		}
	}
	if (!have_text)
		return C64_ERR_FORMAT;
	if (plan.entryoff < text_fileoff || plan.entryoff - text_fileoff >= text_filesize)
		return C64_ERR_FORMAT;
	uint64_t entry_pc = text_vmaddr + (plan.entryoff - text_fileoff);
	if ((entry_pc & 3u) != 0)
		return C64_ERR_ALIGNMENT;

	bool entry_executable = false;
	c64_vm *staged = nullptr;
	st = c64_vm_create(48, &staged);
	if (st != C64_OK)
		return st;

	for (size_t i = 0; i < plan.segment_count; ++i) {
		const c64_macho_segment *s = &plan.segments[i];
		if (s->is_pagezero || s->vmsize == 0) {
			if (entry_pc >= s->vmaddr && entry_pc < s->vmaddr + s->vmsize) {
				st = C64_ERR_FORMAT;
				goto done;
			}
			continue;
		}
		if ((s->vmaddr % C64_PAGE_SIZE) != 0) {
			st = C64_ERR_ALIGNMENT;
			goto done;
		}
		uint64_t map_size = 0;
		if (!c64_add_u64(s->vmsize, C64_PAGE_SIZE - 1u, &map_size)) {
			st = C64_ERR_OVERFLOW;
			goto done;
		}
		map_size &= ~(uint64_t)(C64_PAGE_SIZE - 1u);
		c64_guest_range r = {{s->vmaddr}, {map_size}};
		st = c64_vm_map(staged, r, C64_PERM_READ | C64_PERM_WRITE);
		if (st != C64_OK)
			goto done;
		if (s->filesize > 0) {
			st = c64_vm_write(staged, s->vmaddr, plan.slice.data + s->fileoff, (size_t)s->filesize,
								nullptr);
			if (st != C64_OK)
				goto done;
		}
	}

	if (plan.uses_libsystem || plan.has_chained_fixups) {
		if (!hooks || !hooks->prepare_runtime_pages || !hooks->bind_symbol) {
			st = C64_ERR_UNSUPPORTED;
			goto done;
		}
		st = hooks->prepare_runtime_pages(staged);
		if (st != C64_OK)
			goto done;
		st = apply_chained_fixups(staged, &plan, text_vmaddr, hooks);
		if (st != C64_OK)
			goto done;
	}

	for (size_t i = 0; i < plan.segment_count; ++i) {
		const c64_macho_segment *s = &plan.segments[i];
		if (s->is_pagezero || s->vmsize == 0)
			continue;
		uint64_t map_size = (s->vmsize + C64_PAGE_SIZE - 1u) & ~(uint64_t)(C64_PAGE_SIZE - 1u);
		c64_guest_range r = {{s->vmaddr}, {map_size}};
		unsigned perm = macho_prot(s->initprot);
		st = c64_vm_protect(staged, r, perm);
		if (st != C64_OK)
			goto done;
		if ((perm & C64_PERM_EXEC) && entry_pc >= s->vmaddr &&
			entry_pc + 4u <= s->vmaddr + s->filesize)
			entry_executable = true;
	}
	if (!entry_executable) {
		st = C64_ERR_FORMAT;
		goto done;
	}
	st = c64_vm_install(vm, staged, false);
	if (st == C64_OK) {
		*out = (c64_macho_info){
			.entry_pc = entry_pc,
			.text_base = text_vmaddr,
			.commpage = C64_DARWIN_COMMPAGE,
			.platform = plan.platform,
			.minos = plan.minos,
			.sdk = plan.sdk,
			.has_dylinker = plan.has_dylinker,
			.has_chained_fixups = plan.has_chained_fixups,
			.has_code_signature = plan.has_code_signature,
			.is_arm64e = plan.is_arm64e,
		};
	}
done:
	c64_vm_destroy(staged);
	return st;
}

c64_status c64_macho_load(c64_vm *vm, c64_byte_span file, c64_macho_info *out) {
	return c64_macho_load_with_hooks(
		vm, file, __atomic_load_n(&default_macho_hooks, __ATOMIC_ACQUIRE), out);
}
