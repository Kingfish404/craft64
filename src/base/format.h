#ifndef C64_FORMAT_H
#define C64_FORMAT_H

#include <stddef.h>

#if defined(__GNUC__) || defined(__clang__)
#define C64_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define C64_PRINTF(fmt, args)
#endif

/* True when the complete string, including its terminator, fits. */
[[nodiscard]] bool c64_format(char *buffer, size_t size, const char *format, ...) C64_PRINTF(3, 4);
/* Write one prefixed, newline-terminated record to stderr. */
void c64_diagnostic(const char *format, ...) C64_PRINTF(1, 2);

#endif
