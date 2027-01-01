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

/*
 * The same engine handing out RUNS (K468): `run` gets the text in order,
 * a piece at a time - the literal text between two conversions, a whole
 * %s, a number's digits, padding in pieces - never with length 0. For an
 * output that takes a piece at once: ksnprintf copies each with one
 * memcpy. No buffer of its own (safe in interrupt context: no more stack
 * than kvformat). Returns the same count.
 */
typedef void (*format_run_fn)(const char *text, size_t length, void *context);
size_t kvformat_runs(format_run_fn run, void *context, const char *format, va_list args);

/* The same, with the text of each %s and %c handed to `argument` instead
 * of `run` (padding and everything else still to `run`): for an output
 * that treats what the caller passed differently from the format's own
 * text (lib/safe_name.h, safe_vformat: names in a message). */
size_t kvformat_args(format_run_fn run, format_run_fn argument, void *context,
                     const char *format, va_list args);

#endif
