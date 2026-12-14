#ifndef C64_MACHO_INTERNAL_H
#define C64_MACHO_INTERNAL_H

#include "craft64/darwin.h"

#define C64_MH_MAGIC_64 UINT32_C(0xfeedfacf)
#define C64_FAT_MAGIC UINT32_C(0xcafebabe)
#define C64_FAT_CIGAM UINT32_C(0xbebafeca)
#define C64_FAT_MAGIC_64 UINT32_C(0xcafebabf)
#define C64_FAT_CIGAM_64 UINT32_C(0xbfbafeca)
#define C64_LC_REQ_DYLD UINT32_C(0x80000000)
#define C64_LC_DYLD_INFO_ONLY (UINT32_C(0x22) | C64_LC_REQ_DYLD)
#define C64_LC_MAIN (UINT32_C(0x28) | C64_LC_REQ_DYLD)
#define C64_LC_LOAD_WEAK_DYLIB (UINT32_C(0x18) | C64_LC_REQ_DYLD)
#define C64_LC_RPATH (UINT32_C(0x1c) | C64_LC_REQ_DYLD)
#define C64_LC_DYLD_EXPORTS_TRIE (UINT32_C(0x33) | C64_LC_REQ_DYLD)
#define C64_LC_DYLD_CHAINED_FIXUPS (UINT32_C(0x34) | C64_LC_REQ_DYLD)

enum {
	C64_CPU_TYPE_ARM64 = 0x0100000cu,
	C64_CPU_SUBTYPE_MASK = 0x00ffffffu,
	C64_CPU_SUBTYPE_ARM64_ALL = 0u,
	C64_CPU_SUBTYPE_ARM64E = 2u,

	C64_MH_EXECUTE = 2u,

	C64_LC_SYMTAB = 0x02u,
	C64_LC_DYSYMTAB = 0x0bu,
	C64_LC_LOAD_DYLIB = 0x0cu,
	C64_LC_LOAD_DYLINKER = 0x0eu,
	C64_LC_SEGMENT_64 = 0x19u,
	C64_LC_UUID = 0x1bu,
	C64_LC_CODE_SIGNATURE = 0x1du,
	C64_LC_FUNCTION_STARTS = 0x26u,
	C64_LC_DATA_IN_CODE = 0x29u,
	C64_LC_SOURCE_VERSION = 0x2au,
	C64_LC_ENCRYPTION_INFO_64 = 0x2cu,
	C64_LC_BUILD_VERSION = 0x32u,

	C64_MACHO_MAX_SEGMENTS = 32u
};

typedef struct {
	char name[17];
	uint64_t vmaddr;
	uint64_t vmsize;
	uint64_t fileoff;
	uint64_t filesize;
	uint32_t maxprot;
	uint32_t initprot;
	bool is_pagezero;
	bool is_text;
	bool is_linkedit;
} c64_macho_segment;

typedef struct {
	c64_byte_span slice;
	c64_macho_segment segments[C64_MACHO_MAX_SEGMENTS];
	size_t segment_count;
	bool has_main;
	uint64_t entryoff;
	uint64_t stacksize;
	c64_darwin_platform platform;
	uint32_t minos;
	uint32_t sdk;
	bool has_dylinker;
	bool has_chained_fixups;
	bool has_code_signature;
	bool is_arm64e;
	bool uses_libsystem;
	uint32_t fixups_off;
	uint32_t fixups_size;
} c64_macho_plan;

typedef struct c64_macho_hooks {
	c64_status (*prepare_runtime_pages)(c64_vm *vm);
	c64_status (*bind_symbol)(c64_vm *vm, const char *name, uint64_t *out_addr);
} c64_macho_hooks;

[[nodiscard]] c64_status c64_macho_parse(c64_byte_span file, c64_macho_plan *out);
void c64_macho_set_default_hooks(const c64_macho_hooks *hooks);
[[nodiscard]] c64_status c64_macho_load_with_hooks(c64_vm *vm, c64_byte_span file,
												const c64_macho_hooks *hooks, c64_macho_info *out);

#endif
