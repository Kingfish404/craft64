#include "os/darwin/darwin.h"

void c64_darwin_register_macho_hooks(void) {}

c64_status c64_darwin_vm_map(c64_vm *vm, uint64_t addr, uint64_t size, unsigned permissions) {
	(void)vm;
	(void)addr;
	(void)size;
	(void)permissions;
	return C64_ERR_UNSUPPORTED;
}

c64_status c64_darwin_vm_protect(c64_vm *vm, uint64_t addr, uint64_t size, unsigned permissions) {
	(void)vm;
	(void)addr;
	(void)size;
	(void)permissions;
	return C64_ERR_UNSUPPORTED;
}

c64_status c64_darwin_vm_unmap(c64_vm *vm, uint64_t addr, uint64_t size) {
	(void)vm;
	(void)addr;
	(void)size;
	return C64_ERR_UNSUPPORTED;
}

c64_status c64_darwin_map_commpage(c64_vm *vm) {
	(void)vm;
	return C64_ERR_UNSUPPORTED;
}

c64_status c64_darwin_run(c64_engine *engine, const c64_macho_info *info,
							const c64_darwin_config *config, c64_report_view *out) {
	(void)engine;
	(void)info;
	(void)config;
	(void)out;
	return C64_ERR_UNSUPPORTED;
}
