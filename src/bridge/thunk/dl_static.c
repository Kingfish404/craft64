#include "bridge/thunk/host_thunk.h"

void *c64_dlopen(const char *path) {
	(void)path;
	return nullptr;
}

void *c64_dlsym(void *handle, const char *name) {
	(void)handle;
	(void)name;
	return nullptr;
}

void c64_dlclose(void *handle) {
	(void)handle;
}
