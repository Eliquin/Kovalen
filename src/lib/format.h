/*
 * format.h - printf-style formatting into a buffer, or to any output.
 * Shared by the kernel and the user C library. The format language is
 * described in kprintf.h.
 */
#ifndef LIB_FORMAT_H
#define LIB_FORMAT_H

#include <stdarg.h>
#include <stddef.h>

/* The compiler checks our format strings like it does for printf. */
#define KPRINTF_FORMAT(fmt_index, args_index) \
    __attribute__((format(printf, fmt_index, args_index)))

/*
 * Format into `buffer` (which holds `size` bytes). The result is always
 * '\0'-terminated if size > 0. Returns the length the full text WOULD have,
 * so `if (ksnprintf(...) >= size)` means it was cut off.
 */
size_t ksnprintf(char *buffer, size_t size, const char *format, ...) KPRINTF_FORMAT(3, 4);
size_t kvsnprintf(char *buffer, size_t size, const char *format, va_list args);

/*
 * The engine underneath: formats text and hands each character to `emit`.
 * Returns the number of characters produced.
 */
typedef void (*format_emit_fn)(char c, void *context);
size_t kvformat(format_emit_fn emit, void *context, const char *format, va_list args);

#endif
