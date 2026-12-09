#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    void *module = dlopen("./libplugin.so", RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    void *symbol = dlsym(module, "plugin_sample");
    int (*sample)(int);
    static_assert(sizeof(symbol) == sizeof(sample));
    memcpy(&sample, &symbol, sizeof(sample));
    if (!sample || dlerror())
        return 2;
    int first = sample(7), second = sample(9);
    printf("plugin=%d,%d\n", first, second);
    return dlclose(module) != 0 || first != 32 || second != 39;
}
