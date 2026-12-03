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
#include <stdint.h>
#include "lib/format.h"


void kputc(char c);

/* Write raw text (may contain any bytes) as one piece. */
void console_write(const char *text, size_t length);
void kprintf(const char *format, ...) KPRINTF_FORMAT(1, 2);

/* The mouse pointer moved to pixel (x, y): draw it there as soon as the
 * console is free. Safe in interrupt handlers. */
void console_pointer_moved(int64_t x, int64_t y);
void kvprintf(const char *format, va_list args);

/*
 * Raw output, used only by panic(): no locking, so it works even if the
 * crash happened while someone else was printing.
 */
void kprintf_unlocked(const char *format, ...) KPRINTF_FORMAT(1, 2);

#endif
