#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>

int main(int argc, char **argv) {
    if (argc != 3 || strcmp(argv[1], "--engine") || strcmp(argv[2], "two words"))
        return 1;
    const char *env = getenv("CRAFT64_FIXTURE");
    if (!env || strcmp(env, "stack bytes"))
        return 2;
    if (!getauxval(AT_RANDOM) || !getauxval(AT_BASE) || !getauxval(AT_ENTRY) ||
        getauxval(AT_PAGESZ) != 4096 || getauxval(AT_PHENT) != sizeof(Elf64_Phdr) ||
        getauxval(AT_CLKTCK) != 100 || strcmp((const char *)getauxval(AT_PLATFORM), "aarch64") ||
        strcmp((const char *)getauxval(AT_EXECFN), argv[0]))
        return 3;
    const Elf64_Phdr *headers = (const Elf64_Phdr *)getauxval(AT_PHDR);
    size_t count = getauxval(AT_PHNUM);
    if (!headers || !count)
        return 4;
    for (size_t i = 0; i < count; ++i) {
        if (headers[i].p_type == PT_INTERP) {
            puts("auxv ok");
            return 0;
        }
    }
    return 5;
}
