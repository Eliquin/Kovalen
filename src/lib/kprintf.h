/*
 * kprintf.h - formatted text output.
 *
 *   kprintf(fmt, ...)                 print to the screen AND the serial port
 *   ksnprintf(buf, size, fmt, ...)    format into a buffer (never overflows)
 *
 * Format: %[flags][width][.precision][size]letter
 *
 *   letters:  %s  string            %c  character
 *             %d  signed decimal    %u  unsigned decimal
 *             %x  hex (lowercase)   %X  hex (uppercase)
 *             %p  pointer (0x...)   %%  a percent sign
 *   size:     (none) = int, l or ll = 64-bit (long, uint64_t), z = size_t
 *   flags:    -   left-align inside the width
 *             0   pad numbers with zeros instead of spaces
 *   width:    minimum number of characters, e.g. %8x, or * to take it
 *             from the argument list
 *   precision: for %s, the maximum number of characters to print (%.10s)
 *
 * Examples:   kprintf("%-10s|", "ab")        ->  "ab        |"
 *             kprintf("%08lx", 0xBEEFul)     ->  "0000beef"
 */
#ifndef LIB_KPRINTF_H
#define LIB_KPRINTF_H

#include <stdarg.h>
#include <stddef.h>

/* The compiler checks our format strings like it does for printf. */
#define KPRINTF_FORMAT(fmt_index, args_index) \
    __attribute__((format(printf, fmt_index, args_index)))

void kputc(char c);
void kprintf(const char *format, ...) KPRINTF_FORMAT(1, 2);
void kvprintf(const char *format, va_list args);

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

/*
 * Raw output, used only by panic(): no locking, so it works even if the
 * crash happened while someone else was printing.
 */
void kprintf_unlocked(const char *format, ...) KPRINTF_FORMAT(1, 2);

#endif
