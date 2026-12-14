#include "bridge/thunk/host_thunk.h"
#include <dlfcn.h>

void *c64_dlopen(const char *path) {
	return dlopen(path, RTLD_LAZY | RTLD_LOCAL);
}

void *c64_dlsym(void *handle, const char *name) {
	return dlsym(handle, name);
}

void c64_dlclose(void *handle) {
	if (handle)
		(void)dlclose(handle);
}
