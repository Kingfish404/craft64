#define _POSIX_C_SOURCE 200809L
#include "base/format.h"
#include <stdarg.h>
#include <stdio.h>

bool c64_format(char *buffer, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, size, format, args);
    va_end(args);
    return n >= 0 && (size_t)n < size;
}

void c64_diagnostic(const char *format, ...) {
    va_list args;
    va_start(args, format);
    flockfile(stderr);
    fputs("craft64: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    funlockfile(stderr);
    va_end(args);
}
