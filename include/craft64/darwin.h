#ifndef C64_DARWIN_H
#define C64_DARWIN_H

#include "craft64/engine.h"

enum {
	C64_DARWIN_PAGE_SIZE = 16384u
};

#define C64_DARWIN_COMMPAGE UINT64_C(0x0000000fffffc000)

typedef enum {
	C64_DARWIN_PLATFORM_UNKNOWN = 0,
	C64_DARWIN_PLATFORM_MACOS = 1,
	C64_DARWIN_PLATFORM_IOS = 2
} c64_darwin_platform;

typedef struct {
	uint64_t entry_pc;
	uint64_t text_base;
	uint64_t commpage;
	c64_darwin_platform platform;
	uint32_t minos;
	uint32_t sdk;
	bool has_dylinker;
	bool has_chained_fixups;
	bool has_code_signature;
	bool is_arm64e;
} c64_macho_info;

typedef struct {
	uint32_t pid;
	c64_budget budget;
	bool desktop;
	c64_process_services services;
	const char *const *argv;
	size_t argc;
	const char *const *envp;
	size_t envc;
} c64_darwin_config;

bool c64_macho_is_file(c64_byte_span bytes);
[[nodiscard]] c64_status c64_macho_load(c64_vm *vm, c64_byte_span file, c64_macho_info *out);

/* Darwin 16 KiB logical page wrappers over CRaft64's 4 KiB VM pages. */
[[nodiscard]] c64_status c64_darwin_vm_map(c64_vm *vm, uint64_t addr, uint64_t size,
											unsigned permissions);
[[nodiscard]] c64_status c64_darwin_vm_protect(c64_vm *vm, uint64_t addr, uint64_t size,
												unsigned permissions);
[[nodiscard]] c64_status c64_darwin_vm_unmap(c64_vm *vm, uint64_t addr, uint64_t size);
[[nodiscard]] c64_status c64_darwin_map_commpage(c64_vm *vm);

[[nodiscard]] c64_status c64_darwin_run(c64_engine *engine, const c64_macho_info *info,
										const c64_darwin_config *config, c64_report_view *out);

#endif
