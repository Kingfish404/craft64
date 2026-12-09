#include "boardsupport.h"
#include "math.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void initialise_board(void) {}
void start_trigger(void) {}
void stop_trigger(void) {}

/* Hosted scalar routines keep the benchmark's embedded C library contract. */
void *memcpy(void *restrict dest, const void *restrict source, size_t n) {
    unsigned char *d = dest;
    const unsigned char *s = source;
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dest;
}
void *memmove(void *dest, const void *source, size_t n) {
    unsigned char *d = dest;
    const unsigned char *s = source;
    if ((uintptr_t)d - (uintptr_t)s >= n) {
        for (size_t i = 0; i < n; ++i)
            d[i] = s[i];
    } else {
        while (n) {
            --n;
            d[n] = s[n];
        }
    }
    return dest;
}
void *memset(void *dest, int byte, size_t n) {
    unsigned char *d = dest;
    for (size_t i = 0; i < n; ++i)
        d[i] = (unsigned char)byte;
    return dest;
}
int memcmp(const void *left, const void *right, size_t n) {
    const unsigned char *a = left, *b = right;
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return (int)a[i] - (int)b[i];
    return 0;
}
size_t strlen(const char *s) {
    size_t i = 0;
    while (s[i])
        ++i;
    return i;
}
char *strchr(const char *s, int c) {
    while ((unsigned char)*s != (unsigned char)c) {
        if (!*s)
            return NULL;
        ++s;
    }
    return (char *)s;
}

long c64_floor_sqrt(long value) {
    unsigned long left = value > 0 ? (unsigned long)value : 0, root = 0;
    unsigned long bit = 1;
    while (bit <= left / 4)
        bit *= 4;
    for (; bit; bit >>= 2) {
        if (left >= root + bit) {
            left -= root + bit;
            root = (root >> 1) + bit;
        } else
            root >>= 1;
    }
    return (long)root;
}
