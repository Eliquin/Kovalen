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

/*
 * Run draw(context) while holding the console: nothing else prints, and
 * the mouse pointer is hidden. For code that draws pictures with the
 * screen_* functions (the boot screen). Not in interrupt handlers.
 */
void console_draw(void (*draw)(void *context), void *context);

/*
 * Print one complete line (or several, for a wrapped message), with the
 * screen and the serial port getting different versions: colours for the
 * screen, plain text for the serial log. Starts on a fresh line. Safe in
 * interrupt handlers. Used by klog (lib/klog.h).
 */
void console_write_line(const char *screen_text, size_t screen_length,
                        const char *serial_text, size_t serial_length);

/* The mouse pointer moved to pixel (x, y): draw it there as soon as the
 * console is free. Safe in interrupt handlers. */
void console_pointer_moved(int64_t x, int64_t y);
void kvprintf(const char *format, va_list args);

/*
 * Raw output, used only by panic(): no locking, so it works even if the
 * crash happened while someone else was printing.
 */
void kprintf_unlocked(const char *format, ...) KPRINTF_FORMAT(1, 2);

/*
 * For tests that check what a command says: from now on, what the
 * CALLING thread prints with kprintf or console_write is also kept in
 * `text` (always NUL-terminated; what doesn't fit is left out). It is
 * still printed as usual. kprintf_capture(NULL, 0) stops. One capture at
 * a time.
 */
void kprintf_capture(char *text, size_t size);

#endif
