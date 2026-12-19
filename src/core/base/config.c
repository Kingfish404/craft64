#include "core/base/config.h"

c64_run_config c64_run_config_default(void) {
	return (c64_run_config){
		.engine = C64_ENGINE_AUTO, .compiler = C64_COMPILER_LOCAL,
		.executor = C64_EXECUTOR_LOCAL, .pretranslate = C64_PRETRANSLATE_ENTRY,
		.cache_mode = C64_CACHE_DEFAULT, .cache_bytes = UINT64_C(268435456), .loader_repeat = 1
	};
}

uint32_t c64_worker_count(c64_pretranslate_mode mode, uint32_t available) {
	if (available == 0)
		return 1;
	if (mode == C64_PRETRANSLATE_AOT)
		return available < 8 ? available : 8;
	if (available <= 3)
		return 1;
	return available < 6 ? available - 2 : 4;
}

c64_status c64_run_config_validate(const c64_run_config *config) {
	if (config == nullptr || (unsigned)config->va_mode > C64_VA_PORTABLE ||
		(unsigned)config->engine > C64_ENGINE_JIT ||
		(unsigned)config->compiler > C64_COMPILER_PROCESS ||
		(unsigned)config->executor > C64_EXECUTOR_PROCESS ||
		(unsigned)config->pretranslate > C64_PRETRANSLATE_AOT ||
		(unsigned)config->cache_mode > C64_CACHE_DIRECTORY || config->compiler_workers > 64 ||
		config->loader_repeat == 0)
		return C64_ERR_ARGUMENT;
	if (config->compiler_worker != nullptr &&
		(config->compiler != C64_COMPILER_PROCESS || *config->compiler_worker == '\0'))
		return C64_ERR_ARGUMENT;
	if (config->cache_mode == C64_CACHE_DIRECTORY &&
		(config->cache_directory == nullptr || *config->cache_directory == '\0'))
		return C64_ERR_ARGUMENT;
	return C64_OK;
}

c64_exit_kind c64_memory_exit(c64_status status) {
	return status == C64_ERR_PERMISSION || status == C64_ERR_NOT_FOUND ||
				status == C64_ERR_ALIGNMENT || status == C64_ERR_BUS
				? C64_EXIT_FAULT
				: C64_EXIT_INTERNAL;
}
