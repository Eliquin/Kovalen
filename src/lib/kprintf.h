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
#include <stdbool.h>
#include "lib/format.h"


void kputc(char c);

/* Write raw text (may contain any bytes) as one piece. */
void console_write(const char *text, size_t length);
/* `text` on the screen (and a capture or redirected terminal) but NOT the
 * serial port, which gets `serial_note` instead (may be NULL): for a
 * secret shown to the person once, the recovery key (audit 13). */
void console_write_screen_only(const char *text, size_t length, const char *serial_note);
/* The same for a PROGRAM's text (SYS_CONSOLE_WRITE, the echo of what it
 * reads): decoded apart from the kernel's, and unable to wipe a kernel
 * message without the scrollback keeping it (drivers/screen.c, KERNEL
 * MESSAGES SURVIVE, K1072). */
void console_write_program(const char *text, size_t length);
/* A program's text for the screen only (SYS_CONSOLE_WRITE with
 * CONSOLE_WRITE_SCREEN_ONLY, review r3 finding 2: /bin/homes' recovery
 * key): as console_write_program, but the serial port gets `serial_note`
 * (may be NULL) instead of the text, as console_write_screen_only. */
void console_write_program_screen_only(const char *text, size_t length,
                                       const char *serial_note);
/* Wipe what console_write_screen_only showed (K1220): its rows still on the
 * screen are blanked and its lines in the scrollback removed, their memory
 * zeroed (drivers/screen.c, SECRETS ARE FORGOTTEN). After the person says
 * the recovery key is written down, when a program that wrote screen-only
 * text ends, and at every logout. Not from an interrupt. Returns the rows
 * and lines wiped. */
uint64_t console_forget_secrets(void);
void kprintf(const char *format, ...) KPRINTF_FORMAT(1, 2);

/*
 * Run draw(context) while holding the console: nothing else prints, and
 * the mouse pointer is hidden. For code that draws pictures with the
 * screen_* functions (the boot screen). Not in interrupt handlers.
 */
void console_draw(void (*draw)(void *context), void *context);

/* Run fn(context) while holding the console, for a change to the
 * screen's state that no printing may see half done (a back buffer or
 * the scrollback attached). Same lock as console_draw; the name says why
 * it is taken. Not in interrupt handlers. */
void console_locked(void (*fn)(void *context), void *context);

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

/* Scroll the screen's text `lines` back (> 0) or forward (< 0) through
 * the scrollback (screen_scroll_view: INT64_MAX = the oldest line,
 * INT64_MIN = the live screen). For the console's keys (input/tty.c),
 * which run under the input lock: this only notes it down; it is drawn
 * by console_catch_up, or by whoever next lets go of the console. Safe
 * in interrupt handlers. */
void console_scroll(int64_t lines);
/* Draw what interrupt handlers noted down (messages, the pointer, a
 * scroll), if the console is free right now. Safe in interrupt handlers;
 * not with the input lock held. */
void console_catch_up(void);

/* K1067: start the console worker, a kernel thread that prints what
 * interrupt handlers park (kprintf.c, NOT IN INTERRUPT CONTEXT): from
 * then on a handler never prints to the screen or the serial port itself
 * (except in a panic, or when the worker is starved). Once, when threads
 * can run. */
void console_worker_start(void);
bool console_worker_runs(void);
/* Tests only: hold the worker back (true) or let it go on; the old
 * setting. And the starved limit in ms; the old one. */
bool console_worker_pause_for_tests(bool paused);
uint64_t console_starved_ms_for_tests(uint64_t ms);
/* How many times the console worker has woken to look for work. */
uint64_t console_worker_passes_for_tests(void);
/* How many times handlers found the worker starved (and printed). */
uint64_t console_starved_count_for_tests(void);
/* Tests: bytes parked now, not yet printed. */
size_t console_parked_bytes(void);

/* Is a scroll of the console waiting (console_scroll)? The input path
 * calls console_catch_up only then: a key press must stay quick, and
 * leave other waiting output to the next print. */
bool console_scroll_pending(void);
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
 * still printed as usual. kprintf_capture(NULL, 0) stops.
 *
 * Only the capturing thread's own output is kept: other threads, other
 * CPUs, interrupt handlers and a panic never write into `text`. One
 * capture at a time, system-wide (K443): while another thread captures,
 * a start is refused (false, `text` left empty, the other capture
 * untouched); the owner starting again moves its capture to the new
 * buffer. A stop by a thread that is not capturing is refused (false) and
 * changes nothing. A thread that ends while capturing frees the capture
 * (kprintf_capture_thread_exit), so its buffer is never written again.
 * Not in interrupt handlers. Returns true when it started or stopped.
 */
bool kprintf_capture(char *text, size_t size);

/* Called by thread_exit with the ending thread's id: if it was
 * capturing, the capture is freed. Safe with interrupts off. */
void kprintf_capture_thread_exit(uint64_t thread_id);

#endif
