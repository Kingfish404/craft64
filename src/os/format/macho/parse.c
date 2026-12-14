#include "os/format/macho/macho.h"
#include "core/base/checked.h"
#include "core/base/endian.h"
#include <string.h>

static uint32_t load_be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
		(uint32_t)p[3];
}

static uint64_t load_be64(const uint8_t *p) {
	return ((uint64_t)load_be32(p) << 32) | (uint64_t)load_be32(p + 4);
}

bool c64_macho_is_file(c64_byte_span bytes) {
	if (!bytes.data || bytes.size < 4)
		return false;
	uint32_t le = c64_load_le32(bytes.data);
	uint32_t be = load_be32(bytes.data);
	return le == C64_MH_MAGIC_64 || be == C64_FAT_MAGIC || be == C64_FAT_MAGIC_64;
}

static c64_status select_fat_slice(c64_byte_span file, c64_byte_span *out_slice) {
	if (file.size < 8)
		return C64_ERR_FORMAT;
	uint32_t magic = load_be32(file.data);
	bool is64 = magic == C64_FAT_MAGIC_64;
	if (magic != C64_FAT_MAGIC && !is64)
		return C64_ERR_FORMAT;
	uint32_t nfat = load_be32(file.data + 4);
	if (nfat == 0 || nfat > 64)
		return C64_ERR_FORMAT;
	size_t ent_sz = is64 ? 32u : 20u;
	if (8u + (size_t)nfat * ent_sz > file.size)
		return C64_ERR_FORMAT;

	bool found_all = false, found_any = false;
	uint64_t best_off = 0, best_sz = 0;
	for (uint32_t i = 0; i < nfat; ++i) {
		const uint8_t *e = file.data + 8u + (size_t)i * ent_sz;
		uint32_t cputype = load_be32(e);
		uint32_t subtype = load_be32(e + 4) & C64_CPU_SUBTYPE_MASK;
		uint64_t off = is64 ? load_be64(e + 8) : (uint64_t)load_be32(e + 8);
		uint64_t sz = is64 ? load_be64(e + 16) : (uint64_t)load_be32(e + 12);
		if (off > file.size || sz > file.size - off || sz < 32)
			return C64_ERR_FORMAT;
		if (cputype != C64_CPU_TYPE_ARM64)
			continue;
		if (subtype == C64_CPU_SUBTYPE_ARM64_ALL && !found_all) {
			best_off = off;
			best_sz = sz;
			found_all = true;
			found_any = true;
		} else if (!found_any) {
			best_off = off;
			best_sz = sz;
			found_any = true;
		}
	}
	if (!found_any)
		return C64_ERR_UNSUPPORTED;
	*out_slice = (c64_byte_span){file.data + best_off, (size_t)best_sz};
	return C64_OK;
}

static bool chained_fixups_valid(c64_byte_span slice, uint32_t dataoff, uint32_t datasize) {
	if (datasize == 0)
		return true;
	if (datasize < 28 || (size_t)dataoff > slice.size || (size_t)datasize > slice.size - dataoff)
		return false;
	const uint8_t *p = slice.data + dataoff;
	uint32_t version = c64_load_le32(p + 0);
	uint32_t starts_off = c64_load_le32(p + 4);
	uint32_t imports_off = c64_load_le32(p + 8);
	uint32_t syms_off = c64_load_le32(p + 12);
	uint32_t imports_count = c64_load_le32(p + 16);
	uint32_t imports_fmt = c64_load_le32(p + 20);
	uint32_t syms_fmt = c64_load_le32(p + 24);
	if (version != 0 || syms_fmt != 0)
		return false;
	if (imports_count > 0) {
		if (imports_fmt < 1u || imports_fmt > 3u || imports_off >= datasize || syms_off >= datasize)
			return false;
		uint64_t ent = imports_fmt == 1u ? 4u : (imports_fmt == 2u ? 8u : 16u);
		if ((uint64_t)imports_count * ent > (uint64_t)(datasize - imports_off))
			return false;
	}
	if (starts_off) {
		if (starts_off + 4u > datasize)
			return false;
		uint32_t seg_count = c64_load_le32(p + starts_off);
		if (seg_count > 64 || starts_off + 4u + (uint64_t)seg_count * 4u > datasize)
			return false;
	}
	return true;
}

static bool segments_overlap(const c64_macho_segment *a, const c64_macho_segment *b) {
	if (!a->vmsize || !b->vmsize)
		return false;
	uint64_t a_end = a->vmaddr + a->vmsize;
	uint64_t b_end = b->vmaddr + b->vmsize;
	return a->vmaddr < b_end && b->vmaddr < a_end;
}

c64_status c64_macho_parse(c64_byte_span file, c64_macho_plan *out) {
	if (!file.data || file.size < 32 || !out)
		return C64_ERR_ARGUMENT;
	memset(out, 0, sizeof(*out));
	c64_byte_span slice = file;
	uint32_t be_magic = load_be32(file.data);
	if (be_magic == C64_FAT_MAGIC || be_magic == C64_FAT_MAGIC_64) {
		c64_status st = select_fat_slice(file, &slice);
		if (st != C64_OK)
			return st;
	}
	if (slice.size < 32 || c64_load_le32(slice.data) != C64_MH_MAGIC_64)
		return C64_ERR_FORMAT;
	uint32_t cputype = c64_load_le32(slice.data + 4);
	uint32_t cpusubtype = c64_load_le32(slice.data + 8) & C64_CPU_SUBTYPE_MASK;
	uint32_t filetype = c64_load_le32(slice.data + 12);
	uint32_t ncmds = c64_load_le32(slice.data + 16);
	uint32_t sizeofcmds = c64_load_le32(slice.data + 20);
	if (cputype != C64_CPU_TYPE_ARM64 || filetype != C64_MH_EXECUTE)
		return C64_ERR_UNSUPPORTED;
	if (ncmds == 0 || ncmds > 512 || (uint64_t)sizeofcmds > slice.size - 32u)
		return C64_ERR_FORMAT;

	out->slice = slice;
	out->is_arm64e = cpusubtype == C64_CPU_SUBTYPE_ARM64E;

	size_t off = 32u;
	size_t end_cmds = 32u + (size_t)sizeofcmds;
	for (uint32_t i = 0; i < ncmds; ++i) {
		if (off + 8u > end_cmds)
			return C64_ERR_FORMAT;
		uint32_t cmd = c64_load_le32(slice.data + off);
		uint32_t cmdsize = c64_load_le32(slice.data + off + 4);
		if (cmdsize < 8u || (cmdsize & 7u) != 0 || (size_t)cmdsize > end_cmds - off)
			return C64_ERR_FORMAT;
		const uint8_t *p = slice.data + off;

		switch (cmd) {
		case C64_LC_SEGMENT_64: {
			if (cmdsize < 72u || out->segment_count >= C64_MACHO_MAX_SEGMENTS)
				return C64_ERR_FORMAT;
			c64_macho_segment seg = {0};
			memcpy(seg.name, p + 8, 16);
			seg.name[16] = '\0';
			seg.vmaddr = c64_load_le64(p + 24);
			seg.vmsize = c64_load_le64(p + 32);
			seg.fileoff = c64_load_le64(p + 40);
			seg.filesize = c64_load_le64(p + 48);
			seg.maxprot = c64_load_le32(p + 56);
			seg.initprot = c64_load_le32(p + 60);
			uint32_t nsects = c64_load_le32(p + 64);
			if (72u + (uint64_t)nsects * 80u > cmdsize)
				return C64_ERR_FORMAT;
			uint64_t vm_end = 0;
			if (!c64_add_u64(seg.vmaddr, seg.vmsize, &vm_end))
				return C64_ERR_OVERFLOW;
			if (seg.filesize > seg.vmsize)
				return C64_ERR_FORMAT;
			if (seg.filesize > 0 &&
				(seg.fileoff > slice.size || seg.filesize > slice.size - seg.fileoff))
				return C64_ERR_FORMAT;
			if ((seg.maxprot & ~7u) != 0 || (seg.initprot & ~7u) != 0)
				return C64_ERR_FORMAT;
			seg.is_pagezero = strcmp(seg.name, "__PAGEZERO") == 0;
			seg.is_text = strcmp(seg.name, "__TEXT") == 0;
			seg.is_linkedit = strcmp(seg.name, "__LINKEDIT") == 0;
			for (size_t j = 0; j < out->segment_count; ++j) {
				if (segments_overlap(&out->segments[j], &seg))
					return C64_ERR_FORMAT;
			}
			out->segments[out->segment_count++] = seg;
			break;
		}
		case C64_LC_MAIN: {
			if (cmdsize != 24u || out->has_main)
				return C64_ERR_FORMAT;
			out->has_main = true;
			out->entryoff = c64_load_le64(p + 8);
			out->stacksize = c64_load_le64(p + 16);
			break;
		}
		case C64_LC_BUILD_VERSION: {
			if (cmdsize < 24u)
				return C64_ERR_FORMAT;
			uint32_t plat = c64_load_le32(p + 8);
			out->minos = c64_load_le32(p + 12);
			out->sdk = c64_load_le32(p + 16);
			if (plat == 1u)
				out->platform = C64_DARWIN_PLATFORM_MACOS;
			else if (plat == 2u)
				out->platform = C64_DARWIN_PLATFORM_IOS;
			break;
		}
		case C64_LC_ENCRYPTION_INFO_64: {
			if (cmdsize != 24u)
				return C64_ERR_FORMAT;
			uint32_t cryptid = c64_load_le32(p + 16);
			if (cryptid != 0)
				return C64_ERR_UNSUPPORTED;
			break;
		}
		case C64_LC_CODE_SIGNATURE: {
			if (cmdsize != 16u)
				return C64_ERR_FORMAT;
			uint32_t dataoff = c64_load_le32(p + 8);
			uint32_t datasize = c64_load_le32(p + 12);
			if ((size_t)dataoff > slice.size || (size_t)datasize > slice.size - dataoff)
				return C64_ERR_FORMAT;
			out->has_code_signature = true;
			break;
		}
		case C64_LC_DYLD_INFO_ONLY: {
			if (cmdsize != 48u)
				return C64_ERR_FORMAT;
			uint32_t rebase_sz = c64_load_le32(p + 12);
			uint32_t bind_sz = c64_load_le32(p + 20);
			uint32_t weak_sz = c64_load_le32(p + 28);
			uint32_t lazy_sz = c64_load_le32(p + 36);
			if (rebase_sz || bind_sz || weak_sz || lazy_sz)
				return C64_ERR_UNSUPPORTED;
			break;
		}
		case C64_LC_DYLD_CHAINED_FIXUPS: {
			if (cmdsize != 16u)
				return C64_ERR_FORMAT;
			uint32_t dataoff = c64_load_le32(p + 8);
			uint32_t datasize = c64_load_le32(p + 12);
			if (!chained_fixups_valid(slice, dataoff, datasize))
				return C64_ERR_UNSUPPORTED;
			out->has_chained_fixups = true;
			out->fixups_off = dataoff;
			out->fixups_size = datasize;
			break;
		}
		case C64_LC_LOAD_DYLINKER:
			out->has_dylinker = true;
			break;
		case C64_LC_LOAD_DYLIB:
		case C64_LC_LOAD_WEAK_DYLIB: {
			if (cmdsize < 24u)
				return C64_ERR_FORMAT;
			uint32_t name_off = c64_load_le32(p + 8);
			if (name_off < 24u || name_off >= cmdsize)
				return C64_ERR_UNSUPPORTED;
			size_t max_len = (size_t)(cmdsize - name_off);
			const char *dname = (const char *)(p + name_off);
			size_t nlen = strnlen(dname, max_len);
			if (nlen == 0 || nlen == max_len)
				return C64_ERR_UNSUPPORTED;
			if (!strcmp(dname, "/usr/lib/libSystem.B.dylib") ||
				!strcmp(dname, "/usr/lib/libncurses.5.4.dylib")) {
				out->uses_libsystem = true;
				break;
			}
			if (cmd == C64_LC_LOAD_WEAK_DYLIB)
				break;
			return C64_ERR_UNSUPPORTED;
		}
		case C64_LC_RPATH:
		case C64_LC_SYMTAB:
		case C64_LC_DYSYMTAB:
		case C64_LC_UUID:
		case C64_LC_FUNCTION_STARTS:
		case C64_LC_DATA_IN_CODE:
		case C64_LC_SOURCE_VERSION:
		case C64_LC_DYLD_EXPORTS_TRIE:
			break;
		default:
			if (cmd & C64_LC_REQ_DYLD)
				return C64_ERR_UNSUPPORTED;
			break;
		}
		off += cmdsize;
	}
	if (off != end_cmds || !out->has_main || out->segment_count == 0)
		return C64_ERR_FORMAT;
	return C64_OK;
}
